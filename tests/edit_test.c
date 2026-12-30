#include "assert_death.h"
#include "support/edit_fixture.h"
#include "piece/piece_test.h"
#include "edit/edit_test.h"

/* ---- faults ---- */
static size_t base_calls, refuse_call, base_live;
void __real_os_vm_release(void *p, size_t len);
void __wrap_os_vm_release(void *p, size_t len);
void __wrap_os_vm_release(void *p, size_t len)
{
    base_live--;
    __real_os_vm_release(p, len);
}
os_err __real_os_vm_reserve(void **out, size_t len);
os_err __wrap_os_vm_reserve(void **out, size_t len);
os_err __wrap_os_vm_reserve(void **out, size_t len)
{
    if (refuse_call && ++base_calls == refuse_call) return OS_E_NOMEM;
    os_err e = __real_os_vm_reserve(out, len);
    if (e == OS_OK) base_live++;
    return e;
}

static bool refuse_snapshot;
piece_err __real_piece_snapshot_take(piece_tree *tree, piece_snapshot **out);
piece_err __wrap_piece_snapshot_take(piece_tree *tree, piece_snapshot **out);
piece_err __wrap_piece_snapshot_take(piece_tree *tree, piece_snapshot **out)
{
    if (refuse_snapshot) {
        refuse_snapshot = false;
        *out = NULL;
        return PIECE_ERR_NOMEM;
    }
    return __real_piece_snapshot_take(tree, out);
}

/* The mapped file passes this many looks at it, then it has changed. */
static size_t looks = SIZE_MAX;
static bool valid(void *ctx, const piece_backing *b)
{
    ECHECK(ctx == NULL && ((edit_map *)b->ctx)->owners == 1);
    if (looks == SIZE_MAX) return true;
    if (looks == 0) return false;
    looks--;
    return true;
}

/* ---- what a refused command must leave alone ---- */
typedef struct state {
    edit_boundary at;
    undo_stats history;
    uint64_t add;
} state;

static state look(const edit_fixture *f)
{
    return (state){edit_read(f->edit), edit_test_undo_stats(f->edit), piece_add_length(f->tree)};
}

static bool same(edit_selection a, edit_selection b) { return a.cursor == b.cursor && a.anchor == b.anchor; }

static void unchanged(const edit_fixture *f, state old)
{
    state now = look(f);
    ECHECK(now.at.snapshot == old.at.snapshot && now.at.content_id == old.at.content_id &&
           now.at.revision == old.at.revision);
    ECHECK(same(now.at.selection.active, old.at.selection.active) &&
           same(now.at.selection.mark, old.at.selection.mark) &&
           now.at.selection.mark_kind == old.at.selection.mark_kind);
    ECHECK(now.history.records == old.history.records && now.history.history_bytes == old.history.history_bytes);
    ECHECK(now.add == old.add);
}

/* A command that answers r without changing the text says so. */
static const edit_change poison = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
static void silent(edit_result got, edit_result want, edit_change c)
{
    ECHECK(got == want);
    ECHECK(!c.off && !c.old_len && !c.new_len && !c.revision);
}

static void refused_plan(edit_fixture *f, edit_result want, const edit_splice *s, size_t n, edit_selection after)
{
    state old = look(f);
    edit_change c = poison;
    edit_result r = edit_apply_plan(f->edit, s, n, after, &c);
    silent(r, want, c);
    unchanged(f, old);
}

static void refused_key(edit_fixture *f, edit_result want, edit_kind kind, edit_splice s)
{
    state old = look(f);
    edit_change c = poison;
    edit_result r = edit_replace(f->edit, kind, s, 0, &c);
    silent(r, want, c);
    unchanged(f, old);
}

static void refused_replay(edit_fixture *f, edit_result want, undo_replay_direction direction)
{
    state old = look(f);
    edit_change c = poison;
    edit_result r = edit_replay(f->edit, direction, &c);
    silent(r, want, c);
    unchanged(f, old);
}

static const uint8_t seed[] = "ab";
static const uint8_t key[] = "XY";
static const edit_splice compound[] = {{0, 1, key, 1}, {2, 0, key + 1, 1}};
static const edit_selection compound_after = {3, 3};

static void do_compound(edit_fixture *f)
{
    edit_change c = ef_plan(f->edit, compound, 2, compound_after);
    ECHECK(c.off == 0 && c.old_len == 2 && c.new_len == 3);
    ef_text(f->edit, "XbY", 3);
}

static void t_ranges(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes());
    do_compound(&f); /* "XbY" */
    const edit_selection top = {0};
    const edit_splice bad[] = {
        {4, 0, key, 1}, {UINT64_MAX, 0, key, 1}, {0, 4, NULL, 0}, {3, 1, NULL, 0}, {1, UINT64_MAX, NULL, 0},
        {0, 0, key, PIECE_MAX_LENGTH}, {0, 0, key, SIZE_MAX}, {3, 0, key, (size_t)PIECE_SPAN_ADD - 1},
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        refused_plan(&f, EDIT_RANGE, &bad[i], 1, top);
        refused_key(&f, EDIT_RANGE, bad[i].remove ? EDIT_DELETE_FORWARD : EDIT_TYPE, bad[i]);
        /* After one that is good, each offset is one in the text so far. */
        const edit_splice two[] = {{0, 0, key, 1}, {bad[i].off == 4 ? 5 : bad[i].off, bad[i].remove == 4 ? 5 : bad[i].remove, bad[i].bytes, bad[i].length}};
        if (i != 3) refused_plan(&f, EDIT_RANGE, two, 2, top);
    }
    /* A selection must fit the text that the plan makes. */
    refused_plan(&f, EDIT_RANGE, compound, 2, (edit_selection){5, 0});
    refused_plan(&f, EDIT_RANGE, compound, 2, (edit_selection){0, 5});
    refused_plan(&f, EDIT_RANGE, NULL, 0, (edit_selection){4, 4});
    state old = look(&f);
    ECHECK(edit_select(f.edit, (edit_selection_state){.active = {4, 0}}) == EDIT_RANGE);
    ECHECK(edit_select(f.edit, (edit_selection_state){.active = {0, 4}}) == EDIT_RANGE);
    ECHECK(edit_select(f.edit, (edit_selection_state){.mark = {4, 0}, .mark_kind = EDIT_MARK_SET}) == EDIT_RANGE);
    unchanged(&f, old);
    ECHECK(edit_select(f.edit, (edit_selection_state){.mark = {4, 0}}) == EDIT_OK); /* no mark, not looked at */
    ef_undo(f.edit);
    ef_text(f.edit, seed, 2);
    ef_close(&f);
}

static void t_nothing(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes());
    refused_replay(&f, EDIT_OK, UNDO_REPLAY_UNDO);
    refused_replay(&f, EDIT_OK, UNDO_REPLAY_REDO);
    refused_key(&f, EDIT_OK, EDIT_TYPE, (edit_splice){0});
    refused_plan(&f, EDIT_OK, NULL, 0, (edit_selection){0});
    const edit_splice empty[] = {{1, 0, NULL, 0}, {2, 0, key, 0}};
    edit_change c = poison;
    edit_result r = edit_apply_plan(f.edit, empty, 2, (edit_selection){2, 1}, &c);
    silent(r, EDIT_OK, c);
    edit_boundary at = edit_read(f.edit);
    ECHECK(at.revision == 0 && at.content_id == 1 && at.selection.active.cursor == 2 && at.selection.active.anchor == 1);
    ef_close(&f);

    /* A plan that undoes itself is still a step. */
    const edit_splice round[] = {{0, 0, key, 2}, {0, 2, NULL, 0}};
    ef_open(&f, NULL, 0, undo_default_cap_bytes());
    c = ef_plan(f.edit, round, 2, (edit_selection){0});
    ECHECK(c.revision == 1 && !c.off && !c.old_len && !c.new_len);
    ef_undo(f.edit);
    ef_redo(f.edit);
    ef_text(f.edit, NULL, 0);
    ef_close(&f);
}

/* Refuses each claim of memory that a command makes in turn. The first number
 * past them must succeed. The plan has enough cuts that its undo needs nodes
 * beyond those at hand. */
static void t_base(void)
{
    enum { cuts = 600, every = 64, cut = 40 }; /* a cut run is kept as a span: past 16 B */
    static uint8_t text[cuts * every], left[cuts * (every - cut)];
    static edit_splice plan[cuts];
    for (size_t i = 0; i < sizeof text; i++) text[i] = (uint8_t)(i * 7 + i / 251);
    for (size_t i = 0; i < cuts; i++) {
        plan[i] = (edit_splice){i * (every - cut), cut, NULL, 0};
        memcpy(left + i * (every - cut), text + i * every + cut, every - cut);
    }
    for (size_t undo = 0; undo <= 1; undo++) {
        for (size_t fail = 1;; fail++) {
            edit_fixture f;
            ef_open(&f, text, sizeof text, undo_default_cap_bytes());
            if (undo) ef_plan(f.edit, plan, cuts, (edit_selection){0});
            state old = look(&f);
            edit_change c = poison;
            base_calls = 0;
            refuse_call = fail;
            edit_result r = undo ? edit_replay(f.edit, UNDO_REPLAY_UNDO, &c) :
                                   edit_apply_plan(f.edit, plan, cuts, (edit_selection){0}, &c);
            refuse_call = 0;
            if (r != EDIT_OK) {
                ECHECK(base_calls >= fail);
                silent(r, EDIT_NOMEM, c);
                unchanged(&f, old);
                ef_text(f.edit, undo ? left : text, undo ? sizeof left : sizeof text);
                if (undo) ef_undo(f.edit);
                else ef_plan(f.edit, plan, cuts, (edit_selection){0});
            }
            ef_text(f.edit, undo ? text : left, undo ? sizeof text : sizeof left);
            ef_close(&f);
            if (r != EDIT_OK) continue;
            ECHECK(fail > 1 && base_calls < fail);
            printf("edit_test: %zu refused claims (%s)\n", fail - 1, undo ? "undo" : "forward");
            break;
        }
    }
}

/* The snapshot is the last thing that can be refused: the text has changed. */
static void t_snapshot(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes());
    ECHECK(edit_select(f.edit, (edit_selection_state){.active = {1, 2}, .mark = {2, 0},
                                                      .mark_kind = EDIT_MARK_SET}) == EDIT_OK);
    refuse_snapshot = true;
    refused_plan(&f, EDIT_NOMEM, compound, 2, compound_after);
    do_compound(&f);
    refuse_snapshot = true;
    refused_replay(&f, EDIT_NOMEM, UNDO_REPLAY_UNDO);
    ef_undo(f.edit);
    ECHECK(same(edit_read(f.edit).selection.active, (edit_selection){1, 2}));
    ef_text(f.edit, seed, 2);
    refuse_snapshot = true;
    refused_replay(&f, EDIT_NOMEM, UNDO_REPLAY_REDO);
    ef_redo(f.edit);
    ef_text(f.edit, "XbY", 3);
    ECHECK(!refuse_snapshot);
    ef_close(&f);

    refuse_snapshot = true;
    ECHECK(piece_reserve_create(&f.reserve) == PIECE_OK && piece_open_copy(f.reserve, seed, 2, &f.tree) == PIECE_OK);
    ECHECK(edit_create(&f.edit, f.tree, undo_default_cap_bytes(), NULL) == EDIT_NOMEM && !f.edit);
    piece_close(f.tree); /* still the caller's */
    piece_reserve_destroy(f.reserve);
}

/* The file changes after each look that a command takes at it. */
static void t_conflict(void)
{
    edit_map m;
    em_map(&m, seed, 2);
    for (size_t undo = 0; undo <= 1; undo++) {
        size_t n = 0;
        for (edit_result r = EDIT_CONFLICT; r != EDIT_OK; n++) {
            edit_fixture f;
            em_edit(&f, &m, valid);
            if (undo) do_compound(&f);
            state old = look(&f);
            edit_change c = poison;
            looks = n;
            r = undo ? edit_replay(f.edit, UNDO_REPLAY_UNDO, &c) :
                       edit_apply_plan(f.edit, compound, 2, compound_after, &c);
            looks = SIZE_MAX;
            if (r != EDIT_OK) {
                silent(r, EDIT_CONFLICT, c);
                unchanged(&f, old);
                if (undo) ef_undo(f.edit);
                else do_compound(&f);
            }
            ef_text(f.edit, undo ? (const uint8_t *)"ab" : (const uint8_t *)"XbY", undo ? 2 : 3);
            ef_close(&f);
        }
        ECHECK(n > 1);
    }
    em_unmap(&m);
}

/* ---- maintenance ---- */
static size_t maintenance_step;
static bool maintenance_window, refuse_topup, refuse_resolve, last_more;
/* What each call reports is replaced when its slot is set. */
typedef enum forced { AS_IS, FORCE_NO, FORCE_YES } forced;
static forced say_reclaim, say_resolve;
bool __real_piece_reclaim(piece_tree *t, size_t n);
bool __wrap_piece_reclaim(piece_tree *t, size_t n);
bool __wrap_piece_reclaim(piece_tree *t, size_t n)
{
    ECHECK(maintenance_window && maintenance_step++ == 0);
    bool more = __real_piece_reclaim(t, n);
    return say_reclaim == AS_IS ? more : say_reclaim == FORCE_YES;
}
piece_err __real_piece_lines_resolve(piece_tree *t, size_t n, bool *more);
piece_err __wrap_piece_lines_resolve(piece_tree *t, size_t n, bool *more);
piece_err __wrap_piece_lines_resolve(piece_tree *t, size_t n, bool *more)
{
    ECHECK(maintenance_window && maintenance_step++ == 1);
    if (refuse_resolve) return PIECE_ERR_NOMEM; /* leaves *more alone, as piece does */
    piece_err e = __real_piece_lines_resolve(t, n, more);
    if (say_resolve != AS_IS) *more = say_resolve == FORCE_YES;
    return e;
}
piece_err __real_piece_replenish(piece_tree *t);
piece_err __wrap_piece_replenish(piece_tree *t);
piece_err __wrap_piece_replenish(piece_tree *t)
{
    ECHECK(maintenance_window && maintenance_step++ == 2);
    return refuse_topup ? PIECE_ERR_NOMEM : __real_piece_replenish(t);
}
size_t __real_undo_maintain(undo_log *u, size_t n);
size_t __wrap_undo_maintain(undo_log *u, size_t n);
size_t __wrap_undo_maintain(undo_log *u, size_t n)
{
    ECHECK(maintenance_window && maintenance_step++ == 3);
    return __real_undo_maintain(u, n);
}

static edit_result maintain(edit_buffer *b, size_t reclaim, size_t resolve, size_t undo)
{
    maintenance_step = 0;
    maintenance_window = true;
    edit_result r = edit_maintain(b, reclaim, resolve, undo, &last_more);
    maintenance_window = false;
    ECHECK(maintenance_step == 4); /* a refused part does not keep the others from work */
    return r;
}

/* Slices until none can progress. Returns their number. */
static size_t drain(edit_buffer *b, size_t reclaim, size_t resolve, size_t undo)
{
    size_t slices = 0;
    do {
        ECHECK(maintain(b, reclaim, resolve, undo) == EDIT_OK);
        ECHECK(++slices < 10000); /* (G) a stop for a report that never settles */
    } while (last_more);
    return slices;
}

static void t_maintenance(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes());
    drain(f.edit, SIZE_MAX, SIZE_MAX, SIZE_MAX);
    ECHECK(maintain(f.edit, 0, 0, 0) == EDIT_OK && !last_more);
    /* Each source of work alone, on an otherwise settled tree. */
    say_reclaim = FORCE_YES;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_OK && last_more);
    refuse_resolve = true; /* its refusal waits, the reclaim does not */
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_NOMEM && last_more);
    say_reclaim = FORCE_NO;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_NOMEM && !last_more);
    refuse_resolve = false;
    say_resolve = FORCE_YES;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_OK && last_more);
    refuse_topup = true;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_NOMEM && last_more);
    refuse_topup = false;
    say_reclaim = say_resolve = FORCE_NO;
    state old = look(&f);
    refuse_snapshot = true;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_NOMEM);
    unchanged(&f, old);

    /* Undo retires a discarded branch of many groups: a full budget asks
     * for another slice, a part of one does not. */
    enum { groups = 40 };
    for (size_t i = 0; i < groups; i++) ef_key(f.edit, EDIT_TYPE, (edit_splice){0, 0, key, 1}, 0);
    for (size_t i = 0; i < groups; i++) ef_undo(f.edit);
    ef_key(f.edit, EDIT_TYPE, (edit_splice){0, 0, key, 1}, 0);
    say_reclaim = say_resolve = AS_IS;
    ECHECK(maintain(f.edit, SIZE_MAX, SIZE_MAX, 0) == EDIT_OK); /* the pins of the old text */
    say_reclaim = say_resolve = FORCE_NO;
    ECHECK(maintain(f.edit, SIZE_MAX, SIZE_MAX, 1) == EDIT_OK && last_more);
    ECHECK(maintain(f.edit, SIZE_MAX, SIZE_MAX, SIZE_MAX) == EDIT_OK && !last_more);
    say_reclaim = say_resolve = AS_IS;
    ef_close(&f);

    /* Mapped text, all of it pinned by the snapshot, resolved one path at a
     * time. The last slice releases a snapshot whose storage only the next
     * one can reclaim: the work has settled when nothing is queued. */
    enum { chunks = 40 };
    uint8_t *bytes = calloc(chunks, PIECE_CHUNK);
    ECHECK(bytes);
    edit_map m;
    em_map(&m, bytes, (size_t)chunks * PIECE_CHUNK);
    em_edit(&f, &m, valid);
    uint32_t counts[chunks] = {0};
    ECHECK(piece_lines_adopt(f.tree, m.fault, 0, counts, chunks));
    ECHECK(drain(f.edit, 1, PIECE_MAX_HEIGHT + 1, 1) > 1);
    ECHECK(!__real_piece_reclaim(f.tree, 0));
    uint64_t count;
    ECHECK(piece_lines_before(piece_snapshot_view(edit_read(f.edit).snapshot), (size_t)chunks * PIECE_CHUNK, &count));
    ef_close(&f);
    em_unmap(&m);
    free(bytes);
}

/* ---- line counts across a large delete ---- */
static void check_lines(edit_fixture *f, size_t len, size_t newlines, size_t first_line)
{
    const piece_view *view = piece_snapshot_view(edit_read(f->edit).snapshot);
    uint64_t count, off, before;
    piece_test_reset_reads(f->tree);
    ECHECK(piece_lines_before(view, len, &count) && count == newlines);
    ECHECK(piece_lines_start(view, 1, &off, &before) && off == first_line && before == 1);
    piece_test_stats stats = piece_test_measure(f->tree);
    /* Two queries, each descending at most one root-to-leaf path. */
    ECHECK(stats.query_visits <= 2 * (stats.height + 1));
}

static void t_counted(void)
{
    /* Delete 513 chunks, from the middle of the first of 514 to the middle
     * of the last. One LF at each end of every chunk makes the cuts scan. */
    enum { removed_chunks = 513, chunks = removed_chunks + 1 };
    const size_t len = (size_t)chunks * PIECE_CHUNK;
    uint8_t *bytes = calloc(len, 1);
    uint32_t *counts = malloc(chunks * sizeof *counts);
    ECHECK(bytes && counts);
    for (size_t i = 0; i < len; i += PIECE_CHUNK) bytes[i] = bytes[i + PIECE_CHUNK - 1] = '\n';
    edit_fixture f;
    edit_map m;
    em_map(&m, bytes, len);
    em_edit(&f, &m, valid);
    ECHECK(piece_lines_count(&m.backing, 0, counts, chunks));
    ECHECK(piece_lines_adopt(f.tree, m.fault, 0, counts, chunks));
    free(counts);
    /* One visit per open node suffices on the packed fixture, bounded by
     * the sum of its leaf/chunk count and all its ancestors. */
    ECHECK(maintain(f.edit, 0, chunks * (PIECE_MAX_HEIGHT + 1), 0) == EDIT_OK);
    check_lines(&f, len, 2 * chunks, 1);
    piece_test_reset_reads(f.tree);
    const size_t removed = (size_t)removed_chunks * PIECE_CHUNK;
    ef_key(f.edit, EDIT_DELETE_FORWARD, (edit_splice){PIECE_CHUNK / 2, removed, NULL, 0}, 0);
    size_t reads = piece_test_measure(f.tree).mapped_reads;
    undo_stats inverse = edit_test_undo_stats(f.edit);
    /* The one-span inverse fits the inline slot of its only record. */
    ECHECK(inverse.records == 1 && inverse.span_payload_bytes == 0 && piece_add_length(f.tree) == 0);
    check_lines(&f, len - removed, 2, 1);
    piece_test_reset_reads(f.tree);
    ef_undo(f.edit);
    reads += piece_test_measure(f.tree).mapped_reads;
    ECHECK(reads <= 4 * (PIECE_CHUNK / 2) && piece_add_length(f.tree) == 0);
    check_lines(&f, len, 2 * chunks, 1);
    ef_text(f.edit, bytes, len);
    printf("edit_test: %d chunks removed and restored, mapped reads=%zu\n", removed_chunks, reads);
    ef_close(&f);
    em_unmap(&m);
    free(bytes);
}

/* ---- a failed command lets go of its snapshot before undo rolls back ---- */
static char abort_trace[8];
static size_t aborted;
static bool abort_window, keep_candidate;
void __real_piece_snapshot_release(piece_snapshot *s);
void __wrap_piece_snapshot_release(piece_snapshot *s);
void __wrap_piece_snapshot_release(piece_snapshot *s)
{
    if (abort_window && aborted < sizeof abort_trace - 1) abort_trace[aborted++] = 'S';
    if (!(abort_window && keep_candidate)) __real_piece_snapshot_release(s);
}
void __real_undo_abort(undo_log *u);
void __wrap_undo_abort(undo_log *u);
void __wrap_undo_abort(undo_log *u)
{
    if (abort_window && aborted < sizeof abort_trace - 1) abort_trace[aborted++] = 'U';
    abort_window = false;
    __real_undo_abort(u);
}

static void refuse_at_closing(void)
{
    edit_fixture f;
    edit_map m;
    em_map(&m, seed, 2);
    em_edit(&f, &m, valid);
    looks = 0;
    abort_window = true;
    aborted = 0;
    refused_plan(&f, EDIT_CONFLICT, compound, 2, compound_after);
    ECHECK(!abort_window);
    looks = SIZE_MAX;
    ef_close(&f);
    em_unmap(&m);
}

static void abort_with_live_candidate(void)
{
    keep_candidate = true;
    refuse_at_closing();
}

static void t_abort_order(void)
{
    refuse_at_closing();
    ECHECK(strcmp(abort_trace, "SU") == 0);
    ECHECK(assert_death(abort_with_live_candidate, "src/piece/piece.c", "piece_cell_live(t->checkpoint) == 0"));
}

/* A refused command gives its ADD bytes back; the next one writes over them.
 * Undo and redo of the second must bring its bytes, not the first's. Both for
 * a removed run kept as a span and for one short enough to be copied. */
static void t_reused_bytes(void)
{
    uint8_t lower[sizeof(piece_span)], upper[sizeof(piece_span)], want[2 * sizeof lower];
    memset(lower, 'a', sizeof lower);
    memset(upper, 'B', sizeof upper);
    memset(want, 'a', sizeof want);
    for (size_t len = sizeof upper - 1; len <= sizeof upper; len++) {
        edit_fixture f;
        ef_open(&f, lower, sizeof lower, undo_default_cap_bytes());
        edit_splice plan[] = {{sizeof lower, 0, upper, len}, {sizeof lower, len, NULL, 0}};
        refuse_snapshot = true;
        refused_plan(&f, EDIT_NOMEM, plan, 2, (edit_selection){0});
        ECHECK(piece_add_length(f.tree) == 0);
        refused_replay(&f, EDIT_OK, UNDO_REPLAY_UNDO);

        plan[0].bytes = lower;
        ef_plan(f.edit, plan, 1, (edit_selection){0});
        ef_key(f.edit, EDIT_DELETE_FORWARD, (edit_splice){sizeof lower, len, NULL, 0}, 0);
        ef_undo(f.edit);
        ef_text(f.edit, want, sizeof lower + len);
        ef_redo(f.edit);
        ef_text(f.edit, lower, sizeof lower);
        ef_close(&f);
    }
}

static uint64_t type(edit_buffer *b, uint64_t off, uint64_t time)
{
    ef_key(b, EDIT_TYPE, (edit_splice){off, 0, key, 1}, time);
    return edit_read(b).content_id;
}

static uint64_t id_after_undo(edit_buffer *b) { ef_undo(b); return edit_read(b).content_id; }
static uint64_t id_after_redo(edit_buffer *b) { ef_redo(b); return edit_read(b).content_id; }

static void t_bookmarks(void)
{
    edit_fixture f;
    ef_open(&f, NULL, 0, undo_default_cap_bytes());
    uint64_t saved = type(f.edit, 0, 0);
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    ECHECK(type(f.edit, 1, 0) != saved); /* a key during the save is a step of its own */
    edit_save_boundary(f.edit, EDIT_SAVE_INSTALLED);
    ECHECK(id_after_undo(f.edit) == saved);
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    edit_save_boundary(f.edit, EDIT_SAVE_RELEASED);
    ef_redo(f.edit);
    ECHECK(id_after_undo(f.edit) == saved);
    /* While a save is under way both texts have their numbers. */
    uint64_t flying = id_after_redo(f.edit);
    ECHECK(flying != saved);
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    ECHECK(id_after_undo(f.edit) == saved);
    ECHECK(id_after_redo(f.edit) == flying);
    type(f.edit, 2, 0);
    ECHECK(id_after_undo(f.edit) == flying);
    /* Once it has come to nothing, only the saved one does. */
    edit_save_boundary(f.edit, EDIT_SAVE_RELEASED);
    ECHECK(id_after_undo(f.edit) == saved);
    ECHECK(id_after_redo(f.edit) != flying);
    ECHECK(id_after_undo(f.edit) == saved);
    /* The first text was the saved one until the save. */
    ECHECK(id_after_undo(f.edit) != 1);
    ef_close(&f);

    ef_open(&f, seed, 2, undo_default_cap_bytes());
    type(f.edit, 0, 0);
    ECHECK(id_after_undo(f.edit) == 1);
    ef_close(&f);
}

/* Two commands of one kind, then one undo: 1 step when they join. */
static void burst(edit_kind kind, edit_splice first, edit_splice second, uint64_t apart, bool joins)
{
    edit_fixture f;
    ef_open(&f, "abcdefgh", 8, undo_default_cap_bytes());
    ef_key(f.edit, kind, first, 5);
    ef_key(f.edit, kind, second, 5 + apart);
    ECHECK((id_after_undo(f.edit) == 1) == joins);
    if (joins) ef_text(f.edit, "abcdefgh", 8);
    ef_close(&f);
}

static void t_bursts(void)
{
    const uint64_t window = UINT64_C(300000000); /* edit.h */
    for (uint64_t late = 0; late <= 1; late++) {
        burst(EDIT_TYPE, (edit_splice){3, 0, key, 2}, (edit_splice){5, 0, key, 1}, window + late, !late);
        burst(EDIT_DELETE_FORWARD, (edit_splice){3, 2, NULL, 0}, (edit_splice){3, 1, NULL, 0}, window + late, !late);
        burst(EDIT_BACKSPACE, (edit_splice){3, 2, NULL, 0}, (edit_splice){2, 1, NULL, 0}, window + late, !late);
    }
    burst(EDIT_TYPE, (edit_splice){3, 0, key, 1}, (edit_splice){4, 0, key, 1}, UINT64_MAX, false); /* the clock went back */
    burst(EDIT_TYPE, (edit_splice){3, 0, key, 2}, (edit_splice){3, 0, key, 1}, 0, false);
    burst(EDIT_DELETE_FORWARD, (edit_splice){3, 2, NULL, 0}, (edit_splice){2, 1, NULL, 0}, 0, false);
    burst(EDIT_BACKSPACE, (edit_splice){3, 2, NULL, 0}, (edit_splice){3, 1, NULL, 0}, 0, false);
    /* Typing over a selection is a step of its own. */
    burst(EDIT_TYPE, (edit_splice){3, 2, key, 1}, (edit_splice){4, 0, key, 1}, 0, false);

    /* What ends a step: each of these between two adjacent keys. */
    for (int between = 0; between < 7; between++) {
        edit_fixture f;
        ef_open(&f, NULL, 0, undo_default_cap_bytes());
        type(f.edit, 0, 0);
        edit_change c;
        bool joins = false;
        switch (between) {
        case 0: joins = true; break;
        case 1: /* the same selection again */
            ECHECK(edit_select(f.edit, edit_read(f.edit).selection) == EDIT_OK);
            joins = true;
            break;
        case 2:
            ECHECK(edit_select(f.edit, (edit_selection_state){.active = {0, 0}}) == EDIT_OK);
            ECHECK(edit_select(f.edit, (edit_selection_state){.active = {1, 1}}) == EDIT_OK);
            break;
        case 3:
            ECHECK(edit_select(f.edit, (edit_selection_state){.active = {1, 1}, .mark_kind = EDIT_MARK_SET}) == EDIT_OK);
            break;
        case 4: ECHECK(edit_apply_plan(f.edit, NULL, 0, (edit_selection){1, 1}, &c) == EDIT_OK); break;
        case 5: ECHECK(edit_replay(f.edit, UNDO_REPLAY_REDO, &c) == EDIT_OK); break; /* nothing to redo */
        case 6: edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED); break;
        }
        type(f.edit, 1, 0);
        ef_undo(f.edit);
        ef_text(f.edit, key, joins ? 0 : 1);
        if (between == 6) edit_save_boundary(f.edit, EDIT_SAVE_RELEASED);
        ef_close(&f);
    }
    /* A key that was refused is typed again and joins. */
    edit_fixture f;
    ef_open(&f, NULL, 0, undo_default_cap_bytes());
    type(f.edit, 0, 0);
    refuse_snapshot = true;
    refused_key(&f, EDIT_NOMEM, EDIT_TYPE, (edit_splice){1, 0, key, 1});
    type(f.edit, 1, 0);
    ef_undo(f.edit);
    ef_text(f.edit, NULL, 0);
    ef_close(&f);
}

static void t_selection_and_branch(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes());
    ECHECK(edit_select(f.edit, (edit_selection_state){.active = {2, 0}, .mark = {0, 2},
                                                      .mark_kind = EDIT_MARK_SET}) == EDIT_OK);
    do_compound(&f);
    edit_boundary at = edit_read(f.edit);
    ECHECK(same(at.selection.active, compound_after) && same(at.selection.mark, (edit_selection){1, 3}));
    uint64_t saved = at.content_id;
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    edit_save_boundary(f.edit, EDIT_SAVE_INSTALLED);
    ef_undo(f.edit);
    at = edit_read(f.edit);
    ECHECK(same(at.selection.active, (edit_selection){2, 0}) && same(at.selection.mark, (edit_selection){1, 2}));
    /* Another branch, as deep as the saved text was. */
    uint64_t branch = type(f.edit, 0, 0);
    ef_undo(f.edit);
    uint64_t again = id_after_redo(f.edit);
    ECHECK(again != branch && again != saved);
    ef_text(f.edit, "Xab", 3);
    ef_close(&f);

    /* Two cuts, one inside the mark and one at its edge, and back. */
    uint8_t bytes[128];
    for (size_t i = 0; i < sizeof bytes; i++) bytes[i] = (uint8_t)i;
    const edit_splice cut[] = {{60, 20, NULL, 0}, {10, 20, NULL, 0}};
    ef_open(&f, bytes, sizeof bytes, undo_default_cap_bytes());
    ECHECK(edit_select(f.edit, (edit_selection_state){.active = {3, 4}, .mark = {12, 90},
                                                      .mark_kind = EDIT_MARK_SET}) == EDIT_OK);
    edit_change c = ef_plan(f.edit, cut, 2, (edit_selection){5, 2});
    ECHECK(c.off == 10 && c.old_len == 70 && c.new_len == 30);
    ECHECK(same(edit_read(f.edit).selection.mark, (edit_selection){10, 50}));
    c = ef_undo(f.edit);
    ECHECK(c.off == 10 && c.old_len == 30 && c.new_len == 70);
    ECHECK(same(edit_read(f.edit).selection.active, (edit_selection){3, 4}));
    ECHECK(same(edit_read(f.edit).selection.mark, (edit_selection){30, 90}));
    ef_text(f.edit, bytes, sizeof bytes);
    c = ef_redo(f.edit);
    ECHECK(c.off == 10 && c.old_len == 70 && c.new_len == 30);
    ECHECK(same(edit_read(f.edit).selection.active, (edit_selection){5, 2}));
    ef_close(&f);
}

/* Undo branches across saves (v1 editor_undo_branch_test). */
static void stands(const edit_fixture *f, uint64_t saved, bool clean, const char *want)
{
    ef_text(f->edit, want, strlen(want));
    ECHECK((edit_read(f->edit).content_id == saved) == clean);
}

/* during: a key typed while the save is under way. */
static uint64_t save(edit_fixture *f, bool during)
{
    uint64_t id = edit_read(f->edit).content_id;
    edit_save_boundary(f->edit, EDIT_SAVE_CAPTURED);
    if (during) ef_key(f->edit, EDIT_TYPE, (edit_splice){0, 0, (const uint8_t *)"k", 1}, 0);
    edit_save_boundary(f->edit, EDIT_SAVE_INSTALLED);
    return id;
}

static void t_branch_saves(void)
{
    const uint64_t separate = 1000000000; /* (P) past the 0.3 s window */
    const uint8_t *letters = (const uint8_t *)"bxy";
    for (int discard = 0; discard <= 1; discard++)
    for (int during = 0; during <= 1; during++) {
        edit_fixture f;
        ef_open(&f, NULL, 0, undo_default_cap_bytes());
        ef_key(f.edit, EDIT_TYPE, (edit_splice){0, 0, letters, 1}, 0);
        ef_key(f.edit, EDIT_TYPE, (edit_splice){0, 0, letters + 1, 1}, separate);
        uint64_t id = save(&f, during);
        if (during) {
            stands(&f, id, false, "kxb");
            ef_undo(f.edit);
        }
        stands(&f, id, true, "xb");
        if (!discard) ef_key(f.edit, EDIT_TYPE, (edit_splice){0, 0, letters + 2, 1}, 2 * separate);
        ef_undo(f.edit);
        ef_key(f.edit, EDIT_TYPE, (edit_splice){0, 0, letters + 2, 1}, 3 * separate);
        if (discard) {
            /* The saved text was in the discarded redo. As deep as it, on
             * another branch, nothing is clean again. */
            stands(&f, id, false, "yb");
            ef_undo(f.edit);
            stands(&f, id, false, "b");
            ef_redo(f.edit);
            stands(&f, id, false, "yb");
            stands(&f, save(&f, false), true, "yb");
        } else {
            stands(&f, id, false, "yxb");
            ef_undo(f.edit);
            stands(&f, id, true, "xb");
            ef_redo(f.edit);
            stands(&f, id, false, "yxb");
        }
        ef_close(&f);
    }
}

static void t_eviction(void)
{
    edit_fixture f;
    /* One one-byte typing step, from the default of 32,768 of them. */
    size_t one = undo_default_cap_bytes() / 32768u;
    ef_open(&f, NULL, 0, one);
    uint64_t saved = type(f.edit, 0, 0);
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    type(f.edit, 1, 0);
    type(f.edit, 2, UINT64_C(300000001)); /* one ns past the window */
    edit_save_boundary(f.edit, EDIT_SAVE_INSTALLED);
    /* The step back to the saved text is gone. */
    ECHECK(id_after_undo(f.edit) != saved);
    ef_text(f.edit, "XX", 2);
    refused_replay(&f, EDIT_OK, UNDO_REPLAY_UNDO);
    ef_close(&f);
}

int main(int argc, char **argv)
{
    const struct { const char *name; void (*run)(void); } cases[] = {
        {"ranges", t_ranges}, {"nothing", t_nothing}, {"base", t_base},
        {"snapshot", t_snapshot}, {"conflict", t_conflict}, {"maintenance", t_maintenance},
        {"counted", t_counted}, {"abort-order", t_abort_order}, {"reused-bytes", t_reused_bytes},
        {"bookmarks", t_bookmarks}, {"bursts", t_bursts}, {"selection-branch", t_selection_and_branch},
        {"branch-saves", t_branch_saves}, {"eviction", t_eviction},
    };
    ECHECK(argc <= 2);
    size_t ran = 0;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        if (argc > 1 && strcmp(argv[1], cases[i].name) != 0) continue;
        cases[i].run();
        ECHECK(base_live == 0); /* every claim went back to base */
        printf("edit_test: %s passed\n", cases[i].name);
        ran++;
    }
    ECHECK(ran > 0);
    return EXIT_SUCCESS;
}
