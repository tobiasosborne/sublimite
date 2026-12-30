#include "edit/edit.h"

#include <string.h>

#include "base/base.h"

#ifdef EDIT_TEST_HOOKS
#include "edit_test.h"
#endif

/* (G) v1 UNDO_BURST_NS, src/undo/undo.h:67. */
#define EDIT_BURST_NS UINT64_C(300000000)

/* The last ordinary key, as long as another may join it. */
typedef struct edit_burst {
    uint64_t off, extent; /* extent 0: none may */
    uint64_t receipt;
    edit_kind kind;
} edit_burst;

/* A text with a number of its own, and its place in the history: how many
 * steps, evicted ones included, were applied there. */
typedef struct edit_bookmark {
    uint64_t id; /* 0: no such text */
    uint64_t position;
    bool reachable; /* undo or redo can still arrive there */
} edit_bookmark;

struct edit_buffer {
    base_arena mem;
    piece_tree *tree;
    undo_log *undo;
    uint64_t thread;
    /* The highest number given to a text. It and revision go up by one a
     * command at most, so they do not wrap: at one command a nanosecond that
     * takes 584 years (P). */
    uint64_t high_id;
    edit_boundary now;
    edit_bookmark saved, saving;
    edit_burst burst;
};

/* What an open command has made of the text so far. */
typedef struct edit_draft {
    uint64_t old_len, len;
    uint64_t prefix, suffix; /* untouched at either end */
    edit_selection_state selection;
    bool changed;
} edit_draft;

static void require(const edit_buffer *b)
{
    ASSERT(b && b->thread == os_thread_self());
}

static uint64_t position(undo_history h)
{
    return h.evicted_groups + h.undo_groups;
}

static edit_result undo_result(undo_err e)
{
    switch (e) {
    case UNDO_OK: return EDIT_OK;
    case UNDO_ERR_NOMEM: return EDIT_NOMEM;
    case UNDO_ERR_RANGE: return EDIT_RANGE;
    case UNDO_ERR_CONFLICT: return EDIT_CONFLICT;
    }
    ASSERT(false);
    return EDIT_RANGE;
}

edit_result edit_create(edit_buffer **out, piece_tree *tree, size_t history_cap_bytes,
                        piece_validate_fn validate)
{
    ASSERT(out && tree && history_cap_bytes);
    *out = NULL;
    base_arena mem;
    if (base_arena_init(&mem, sizeof(edit_buffer)) != 0) return EDIT_NOMEM;
    edit_buffer *b = (edit_buffer *)mem.base;
    *b = (edit_buffer){.mem = mem, .tree = tree, .thread = os_thread_self(), .high_id = 1,
                       .now.content_id = 1, .saved = {.id = 1, .reachable = true}};
    undo_err e = undo_create(&b->undo, tree, history_cap_bytes, validate, NULL);
    if (e != UNDO_OK) {
        base_arena_free(&mem);
        return undo_result(e);
    }
    if (piece_snapshot_take(tree, &b->now.snapshot) != PIECE_OK) {
        undo_destroy(b->undo);
        base_arena_free(&mem);
        return EDIT_NOMEM;
    }
    *out = b;
    return EDIT_OK;
}

void edit_destroy(edit_buffer *b)
{
    require(b);
    ASSERT(!b->saving.id);
    undo_destroy(b->undo);
    piece_snapshot_release(b->now.snapshot);
    piece_close(b->tree);
    base_arena mem = b->mem;
    base_arena_free(&mem);
}

edit_boundary edit_read(const edit_buffer *b)
{
    require(b);
    return b->now;
}

static bool fits(edit_selection s, uint64_t len)
{
    return s.cursor <= len && s.anchor <= len;
}

static bool same(edit_selection a, edit_selection b)
{
    return a.cursor == b.cursor && a.anchor == b.anchor;
}

edit_result edit_select(edit_buffer *b, edit_selection_state s)
{
    require(b);
    ASSERT(s.mark_kind == EDIT_MARK_ABSENT || s.mark_kind == EDIT_MARK_SET);
    const uint64_t len = piece_length(piece_tree_view(b->tree));
    const bool marked = s.mark_kind == EDIT_MARK_SET;
    if (!fits(s.active, len) || (marked && !fits(s.mark, len))) return EDIT_RANGE;
    const edit_selection_state old = b->now.selection;
    if (!same(old.active, s.active) || old.mark_kind != s.mark_kind || (marked && !same(old.mark, s.mark)))
        b->burst.extent = 0;
    b->now.selection = s;
    return EDIT_OK;
}

/* Undo keeps the selection as opaque bytes. */
static undo_state encode(edit_selection s)
{
    _Static_assert(sizeof s.cursor + sizeof s.anchor == UNDO_STATE_BYTES, "a selection fills the slot");
    undo_state out;
    memcpy(out.bytes, &s.cursor, sizeof s.cursor);
    memcpy(out.bytes + sizeof s.cursor, &s.anchor, sizeof s.anchor);
    return out;
}

static edit_selection decode(const undo_state *s)
{
    edit_selection out;
    memcpy(&out.cursor, s->bytes, sizeof out.cursor);
    memcpy(&out.anchor, s->bytes + sizeof out.cursor, sizeof out.anchor);
    return out;
}

static edit_draft draft(const edit_buffer *b)
{
    const uint64_t len = piece_length(piece_tree_view(b->tree));
    return (edit_draft){.old_len = len, .len = len, .prefix = len, .suffix = len, .selection = b->now.selection};
}

/* A place inside or at the end of what a splice removes, or at its offset,
 * goes behind what it inserts. */
static void move(uint64_t *place, uint64_t off, uint64_t removed, uint64_t added)
{
    if (*place < off) return;
    *place = *place - off <= removed ? off + added : *place - removed + added;
}

static void add_splice(edit_draft *d, uint64_t off, uint64_t removed, uint64_t added)
{
    const uint64_t behind = d->len - off - removed;
    if (off < d->prefix) d->prefix = off;
    if (behind < d->suffix) d->suffix = behind;
    d->len = d->len - removed + added;
    d->changed = true;
    if (d->selection.mark_kind == EDIT_MARK_SET) {
        move(&d->selection.mark.cursor, off, removed, added);
        move(&d->selection.mark.anchor, off, removed, added);
    }
}

static uint64_t bookmarked(const edit_buffer *b, uint64_t place)
{
    if (b->saved.reachable && b->saved.position == place) return b->saved.id;
    if (b->saving.reachable && b->saving.position == place) return b->saving.id;
    return 0;
}

/* Ends the open command: the draft becomes the text, or everything goes back.
 * The snapshot comes first, because after the commit nothing may fail; and it
 * goes before the abort, which wants no holder of the text it takes back.
 * id 0 asks for a fresh number. */
static edit_result close_command(edit_buffer *b, const edit_draft *d, const undo_state *after, uint64_t id,
                                 edit_change *change)
{
    piece_snapshot *snapshot;
    if (piece_snapshot_take(b->tree, &snapshot) != PIECE_OK) {
        undo_abort(b->undo);
        return EDIT_NOMEM;
    }
    undo_err e = undo_commit(b->undo, after);
    if (e != UNDO_OK) {
        piece_snapshot_release(snapshot);
        undo_abort(b->undo);
        return undo_result(e);
    }
    piece_snapshot_release(b->now.snapshot);
    b->now = (edit_boundary){snapshot, d->selection, id ? id : ++b->high_id, b->now.revision + 1};
    const uint64_t outside = d->prefix + d->suffix;
    *change = (edit_change){d->prefix, d->old_len - outside, d->len - outside, b->now.revision};
    return EDIT_OK;
}

static bool joins(edit_burst last, edit_burst next)
{
    if (!next.extent || !last.extent || next.kind != last.kind || next.receipt < last.receipt ||
        next.receipt - last.receipt > EDIT_BURST_NS) return false;
    switch (next.kind) {
    case EDIT_TYPE: return next.off == last.off + last.extent;
    case EDIT_DELETE_FORWARD: return next.off == last.off;
    case EDIT_BACKSPACE: return next.off + next.extent == last.off;
    }
    ASSERT(false);
    return false;
}

/* Checks a plan against the text as it goes along and foretells the outcome. */
static bool plan_fits(const edit_buffer *b, const edit_splice *s, size_t n, edit_draft *d)
{
    uint64_t room = PIECE_SPAN_ADD - 1 - piece_add_length(b->tree);
    for (size_t i = 0; i < n; i++) {
        ASSERT(s[i].bytes || !s[i].length);
        if (s[i].off > d->len || s[i].remove > d->len - s[i].off ||
            s[i].length > PIECE_MAX_LENGTH - (d->len - s[i].remove) || s[i].length > room) return false;
        if (!s[i].remove && !s[i].length) continue;
        room -= s[i].length;
        add_splice(d, s[i].off, s[i].remove, s[i].length);
    }
    return fits(d->selection.active, d->len);
}

static edit_result forward(edit_buffer *b, const edit_splice *s, size_t n, edit_selection after,
                           edit_burst burst, edit_change *change)
{
    edit_draft d = draft(b);
    d.selection.active = after;
    if (!plan_fits(b, s, n, &d)) return EDIT_RANGE;
    if (!d.changed) {
        if (!same(after, b->now.selection.active)) b->burst.extent = 0;
        b->now.selection.active = after;
        return EDIT_OK;
    }

    const uint64_t place = position(undo_get_history(b->undo));
    const undo_state first = encode(b->now.selection.active), last = encode(after);
    const bool join = joins(b->burst, burst);
    /* The start of a save ends the burst, so the text of a bookmark is never
     * the middle of a step. */
    ASSERT(!join || !bookmarked(b, place));
    undo_err e = undo_begin(b->undo, &first, join);
    for (size_t i = 0; e == UNDO_OK && i < n; i++) {
        /* Undo may have put short removed runs there as well. */
        if (s[i].length >= PIECE_SPAN_ADD - piece_add_length(b->tree)) e = UNDO_ERR_RANGE;
        else e = undo_replace(b->undo, s[i].off, s[i].remove, s[i].bytes, s[i].length);
    }
    if (e != UNDO_OK) {
        undo_abort(b->undo);
        return undo_result(e);
    }
    edit_result r = close_command(b, &d, &last, 0, change);
    if (r != EDIT_OK) return r;
    b->burst = burst;
    /* Gone are the steps evicted and the redo that this command discarded. */
    edit_bookmark *marks[] = {&b->saved, &b->saving};
    for (size_t i = 0; i < sizeof marks / sizeof *marks; i++)
        if (marks[i]->position < undo_get_history(b->undo).evicted_groups || marks[i]->position > place)
            marks[i]->reachable = false;
    return EDIT_OK;
}

edit_result edit_apply_plan(edit_buffer *b, const edit_splice *splices, size_t count,
                            edit_selection after, edit_change *change)
{
    require(b);
    ASSERT((splices || !count) && change);
    *change = (edit_change){0};
    edit_result r = forward(b, splices, count, after, (edit_burst){0}, change);
    if (r == EDIT_OK) b->burst.extent = 0;
    return r;
}

edit_result edit_replace(edit_buffer *b, edit_kind kind, edit_splice s, uint64_t receipt_ns,
                         edit_change *change)
{
    require(b);
    ASSERT((s.bytes || !s.length) && change);
    *change = (edit_change){0};
    if (s.length > UINT64_MAX - s.off) return EDIT_RANGE;
    bool ordinary = b->now.selection.active.cursor == b->now.selection.active.anchor;
    switch (kind) {
    case EDIT_TYPE: ordinary &= !s.remove; break;
    case EDIT_DELETE_FORWARD:
    case EDIT_BACKSPACE: ordinary &= !s.length; break;
    }
    const uint64_t caret = s.off + s.length;
    const edit_burst burst = {.off = s.off, .extent = ordinary ? s.remove + s.length : 0,
                              .receipt = receipt_ns, .kind = kind};
    return forward(b, &s, 1, (edit_selection){caret, caret}, burst, change);
}

edit_result edit_replay(edit_buffer *b, undo_replay_direction direction, edit_change *change)
{
    require(b);
    ASSERT(change);
    *change = (edit_change){0};
    const uint64_t place = position(undo_get_history(b->undo));
    edit_draft d = draft(b);
    const undo_state *target;
    undo_err e = undo_replay_prepare(b->undo, direction, &target);
    if (e != UNDO_OK) {
        undo_abort(b->undo);
        return undo_result(e);
    }
    if (target) {
        undo_splice_iter it;
        undo_prepared_splice s;
        undo_splice_iter_init(&it, b->undo);
        while (undo_splice_iter_next(&it, &s)) add_splice(&d, s.off, s.removed, s.added);
        d.selection.active = decode(target);
        const uint64_t id = bookmarked(b, direction == UNDO_REPLAY_UNDO ? place - 1 : place + 1);
        edit_result r = close_command(b, &d, target, id, change);
        if (r != EDIT_OK) return r;
    }
    b->burst.extent = 0;
    return EDIT_OK;
}

void edit_save_boundary(edit_buffer *b, edit_save_event event)
{
    require(b);
    switch (event) {
    case EDIT_SAVE_CAPTURED:
        ASSERT(!b->saving.id);
        b->burst.extent = 0;
        b->saving = (edit_bookmark){b->now.content_id, position(undo_get_history(b->undo)), true};
        return;
    case EDIT_SAVE_INSTALLED:
        ASSERT(b->saving.id);
        b->saved = b->saving;
        break;
    case EDIT_SAVE_RELEASED:
        ASSERT(b->saving.id);
        break;
    }
    b->saving = (edit_bookmark){0};
}

edit_result edit_maintain(edit_buffer *b, size_t reclaim_steps, size_t resolve_visits,
                          size_t undo_records, bool *more)
{
    require(b);
    ASSERT(more);
    bool queued = piece_reclaim(b->tree, reclaim_steps), unresolved = false;
    const piece_err resolve = piece_lines_resolve(b->tree, resolve_visits, &unresolved);
    piece_snapshot *snapshot;
    const piece_err take = piece_snapshot_take(b->tree, &snapshot);
    if (take == PIECE_OK) {
        /* The storage of the old one, if this was its last holder, waits for
         * the next slice. */
        queued |= snapshot != b->now.snapshot;
        piece_snapshot_release(b->now.snapshot);
        b->now.snapshot = snapshot;
    }
    const piece_err topup = piece_replenish(b->tree);
    const size_t retired = undo_maintain(b->undo, undo_records);
    /* A resolve that was refused memory waits for some. */
    *more = queued || (resolve == PIECE_OK && unresolved) || (undo_records && retired == undo_records);
    return resolve == PIECE_OK && take == PIECE_OK && topup == PIECE_OK ? EDIT_OK : EDIT_NOMEM;
}

#ifdef EDIT_TEST_HOOKS
undo_stats edit_test_undo_stats(const edit_buffer *b)
{
    require(b);
    return undo_get_stats(b->undo);
}
#endif
