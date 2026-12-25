/* What the last run left in the journal, made into entries of this session:
 * unsaved text goes on where it was, a clean one is read from its file
 * again, and text that cannot be rebuilt stays in the journal as a draft
 * (docs/decisions/v2-0fv.34.md, Recovery). */
#include "app/private.h"

#include <string.h>

/* What the controls of one owner said last. */
typedef struct found {
    app_buffer *b;
    uint64_t owner, current_id, saved_id;
    piece_tree *tree;
    journal_cutoff *pending;
    journal_err reason;         /* of an unresolved text */
    uint64_t base_id, key;      /* the newest BASE or FINISHED */
    bool on_disk;               /* target names a file, as `path` */
    bool present;
    journal_wire_identity expected;
    const uint8_t *path;        /* borrows the request */
    size_t path_len;
    journal_save prepared;
    edit_selection view;
    bool placed;                /* in the order of TABS */
} found;

typedef struct declared { uint64_t key; journal_wire_identity identity; const uint8_t *path; size_t path_len; } declared;

/* One turn's staging; every borrowed byte is copied out by its end. */
typedef struct staging {
    app *a;
    base_arena memory;
    found *found;
    size_t count;
    declared *declared;
    size_t declarations;
    journal_frame tabs;         /* the last one; type 0: none */
} staging;

/* (P) journal.h bounds neither by itself: one BUFFER needs a record of its
 * owner, one GENERATION is 104 bytes at least. (G) Reserved address space
 * for 65,536 of each; a declaration too many costs only a reason. */
#define STAGED_MAX 65536u

static found *found_of(staging *s, uint64_t owner)
{
    for (size_t i = 0; i < s->count; i++)
        if (s->found[i].owner == owner) return &s->found[i];
    return NULL;
}

/* From the newest: a record's own declaration is the one just before it. */
static const declared *declaration(const staging *s, uint64_t key)
{
    for (size_t i = s->declarations; i-- > 0;)
        if (s->declared[i].key == key) return &s->declared[i];
    return NULL;
}

static void take_target(found *f, const journal_target *t)
{
    f->on_disk = t->binding != JOURNAL_TARGET_UNTITLED;
    f->present = t->presence == JOURNAL_PRESENT;
    f->expected = t->expected;
    f->path = t->path;
    f->path_len = t->path_len;
}

static void take_save(staging *s, found *f, const journal_frame *c)
{
    journal_save save;
    if (journal_save_decode(c, &save) != JOURNAL_CODEC_OK) return;
    switch (save.phase) {
    case JOURNAL_SAVE_PREPARED: f->prepared = save; return;
    case JOURNAL_SAVE_CANCELLED: return;
    case JOURNAL_SAVE_FINISHED: {
        const declared *d = declaration(s, save.finished.installed_key);
        f->base_id = save.finished.saved_content_id;
        f->key = save.finished.installed_key;
        take_target(f, &(journal_target){ .binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT,
                                          .expected = d ? d->identity : (journal_wire_identity){ 0 },
                                          .path = save.finished.path, .path_len = save.finished.path_len });
        return;
    }
    }
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* Recovery has decoded every frame already, so a refusal here is a payload
 * of a later version: it is passed over. */
static void take_control(staging *s, const journal_frame *c)
{
    if (c->type == JOURNAL_REC_TABS) {
        s->tabs = *c;
        return;
    }
    if (c->type == JOURNAL_REC_GENERATION) {
        journal_generation g;
        if (s->declarations == STAGED_MAX || journal_generation_decode(c, &g) != JOURNAL_CODEC_OK) return;
        s->declared[s->declarations++] = (declared){ g.key, g.identity, g.location, g.location_len };
        return;
    }
    found *f = found_of(s, c->buffer_id);
    if (!f) return;
    if (c->type == JOURNAL_REC_BASE) {
        journal_base base;
        if (journal_base_decode(c, &base) != JOURNAL_CODEC_OK) return;
        f->base_id = base.content_id;
        f->key = base.generation_key;
    } else if (c->type == JOURNAL_REC_TARGET || c->type == JOURNAL_REC_CHECKPOINT_TARGET) {
        journal_target t;
        if (journal_target_decode(c, &t) == JOURNAL_CODEC_OK) take_target(f, &t);
    } else if (c->type == JOURNAL_REC_SAVE) {
        take_save(s, f, c);
    } else if (c->type == JOURNAL_REC_VIEW) {
        journal_view v;
        if (journal_view_decode(c, &v) == JOURNAL_CODEC_OK && v.version == APP_VIEW_VERSION &&
            v.opaque_len == APP_VIEW_BYTES)
            f->view = (edit_selection){ get64(v.opaque), get64(v.opaque + 8) };
    }
}

/* ---- why a text cannot be shown ------------------------------------------ */

static app_diagnosis missing_because(const staging *s, const found *f, const char *path)
{
    if (f->reason == JOURNAL_LIMIT) return app_why(APP_ORIGIN_JOURNAL, JOURNAL_LIMIT);
    const declared *d = f->key ? declaration(s, f->key) : NULL;
    file_expectation now;
    os_err err;
    if (!d || file_expectation_observe_path(path, &now, &err) != FILE_OK)
        return app_why(APP_ORIGIN_APP, APP_ERR_UNRESOLVED);
    if (now.presence == FILE_ABSENT) return app_why(APP_ORIGIN_APP, APP_ERR_FILE_GONE);
    journal_wire_identity is;
    app_identity_of(&now.stat, &is);
    const journal_wire_identity *was = &d->identity;
    if (is.volume != was->volume || is.index_low != was->index_low || is.index_high != was->index_high ||
        is.size != was->size || is.mtime_ns != was->mtime_ns)
        return app_why(APP_ORIGIN_APP, APP_ERR_FILE_CHANGED);
    if (is.ctime_ns != was->ctime_ns) return app_why(APP_ORIGIN_APP, APP_ERR_FILE_TOUCHED);
    return app_why(APP_ORIGIN_APP, APP_ERR_UNRESOLVED);
}

/* ---- one buffer ---------------------------------------------------------- */

static void copy_path(char out[OS_PATH_MAX], const uint8_t *p, size_t n)
{
    ASSERT(n < OS_PATH_MAX);    /* (P) JOURNAL_PATH_MAX_BYTES is one less */
    memcpy(out, p, n);
    out[n] = 0;
}

/* The expectation the journal recorded: with everything the file has now if
 * it is that file, else with what the record holds, which is then different
 * from any file. */
static file_expectation expectation(const found *f, const char *path)
{
    file_expectation e = { .presence = FILE_ABSENT }, now;
    os_err err;
    if (!f->present) return e;
    e.presence = FILE_PRESENT;
    e.stat = (os_stat){ .id = { f->expected.volume, { f->expected.index_low, f->expected.index_high } },
                        .kind = OS_KIND_FILE, .size = f->expected.size, .mtime_ns = f->expected.mtime_ns,
                        .ctime_ns = f->expected.ctime_ns };
    if (file_expectation_observe_path(path, &now, &err) != FILE_OK || now.presence != FILE_PRESENT) return e;
    journal_wire_identity is;
    app_identity_of(&now.stat, &is);
    return memcmp(&is, &f->expected, sizeof is) == 0 ? now : e;
}

/* Every text has one of three ends; false: nothing of it is left to keep. */
static bool settle(staging *s, found *f)
{
    app *a = s->a;
    app_buffer *b = f->b;
    bool typed = f->current_id != f->base_id;
    bool clean = !f->pending && f->present && f->on_disk && f->current_id == f->saved_id;
    b->state = BUF_OPENING;
    b->view_due = f->view;
    if (f->on_disk) copy_path(b->binding.path, f->path, f->path_len);
    if (!f->pending && (!typed || clean)) {
        if (f->tree) piece_close(f->tree);
        if (!f->on_disk) return false;
        /* As a new owner of the file as it is; the old one stays in TABS
         * until that one is there. */
        memcpy(b->open_path, b->binding.path, f->path_len + 1u);
        b->binding.path[0] = 0;
        b->was = f->owner;
        b->found_id = b->saved_id = APP_FIRST_ID;
        b->open = OPEN_ACQUIRE;
        return true;
    }
    if (f->tree && !f->pending && !f->on_disk && piece_length(piece_tree_view(f->tree)) == 0) {
        piece_close(f->tree);
        return false;
    }
    b->kept = true;
    b->owner = f->owner;
    b->found_id = f->current_id;
    b->saved_id = f->saved_id;
    b->tree = f->tree;
    b->pending = f->pending;
    b->key = f->key && journal_range_allowed(a->log, f->key) ? f->key : 0;
    if (f->on_disk) b->binding.expectation = expectation(f, b->binding.path);
    if (f->pending) {
        ASSERT(f->prepared.phase == JOURNAL_SAVE_PREPARED);
        b->prepared = f->prepared;
        copy_path(b->open_path, f->prepared.prepared.path, f->prepared.prepared.path_len);
        b->prepared.prepared.path = (const uint8_t *)b->open_path;
    }
    if (f->tree) {
        b->open = OPEN_SETTLE;
        return true;
    }
    b->open = OPEN_DRAFT;
    b->why = missing_because(s, f, b->binding.path);
    const declared *d = f->key ? declaration(s, f->key) : NULL;
    if (d && (b->why.origin == APP_ORIGIN_JOURNAL || b->why.code == APP_ERR_UNRESOLVED))
        b->rests_on = (os_identity){ d->identity.volume, { d->identity.index_low, d->identity.index_high } };
    return true;
}

/* ---- all of them --------------------------------------------------------- */

static void to_end(app *a, app_buffer *b)
{
    if (a->last == b) return;
    if (b->prev) b->prev->next = b->next;
    else a->first = b->next;
    b->next->prev = b->prev;
    b->prev = a->last;
    b->next = NULL;
    a->last->next = b;
    a->last = b;
}

/* The order of TABS, then what it does not name, then what this start was
 * asked to open. Returns the active one. */
static app_buffer *arrange(staging *s, app_buffer *asked)
{
    app *a = s->a;
    app_buffer *active = NULL;
    uint32_t n = 0, at = JOURNAL_TABS_NO_ACTIVE;
    if (s->tabs.type == JOURNAL_REC_TABS &&
        journal_tabs_decode(&s->tabs, a->tab_entries, APP_BUFFERS_MAX, &n, &at) == JOURNAL_CODEC_OK) {
        for (uint32_t i = 0; i < n; i++) {
            found *f = found_of(s, a->tab_entries[i].buffer_id);
            if (!f || !f->b || f->placed) continue;
            f->placed = true;
            to_end(a, f->b);
            if (i == at) active = f->b;
        }
    }
    for (size_t i = 0; i < s->count; i++)
        if (s->found[i].b && !s->found[i].placed) to_end(a, s->found[i].b);
    for (app_buffer *b = asked, *next; b; b = next) {
        next = b->asked_next;
        to_end(a, b);
    }
    return active;
}

static void drop(app_buffer *b)
{
    bool gone = app_buffer_retire(b);
    ASSERT(gone);               /* nothing has begun for it */
    app_buffer_remove(b);
}

/* Entries this start was asked for, in a list of their own. */
static app_buffer *asked_for(app *a)
{
    for (app_buffer *b = a->first; b; b = b->next) b->asked_next = b->next;
    return a->first;
}

static app_buffer *room(app *a, app_buffer **asked)
{
    app_buffer *b = app_buffer_new(a);
    /* What the journal holds comes before what can be asked for again. */
    while (!b && *asked) {
        app_buffer *first = *asked;
        *asked = first->asked_next;
        app_send_refused(a, &first->call, app_why(APP_ORIGIN_APP, APP_ERR_CAPACITY));
        drop(first);
        b = app_buffer_new(a);
    }
    return b;
}

static bool stage(staging *s)
{
    size_t bytes = STAGED_MAX * (sizeof(found) + sizeof(declared));   /* (P) equal alignments: no gap */
    if (base_arena_init(&s->memory, bytes) != 0) return false;
    s->found = base_arena_alloc(&s->memory, STAGED_MAX * sizeof *s->found, _Alignof(found));
    s->declared = base_arena_alloc(&s->memory, STAGED_MAX * sizeof *s->declared, _Alignof(declared));
    ASSERT(s->found && s->declared);
    return true;
}

static bool tell_parent(app *a, const char *name)
{
    app_reply r;
    if (a->conn.state != APP_CONN_OPEN) return false;   /* the window tells it */
    app_reply_begin(&r, 0, "EVIDENCE");
    app_reply_text(&r, "DAMAGED");
    app_reply_text(&r, name);
    if (!app_conn_room(&a->conn, app_reply_size(&r))) return false;
    app_conn_reply(&a->conn, &(app_call){ 0 }, &r);
    return true;
}

static void tell_damage(app *a, const char *name)
{
    if (!a->damaged++) a->damaged_name = name;
    a->damaged_told += tell_parent(a, name);
    if (a->care.off) a->care.foreign = true;    /* it is the journal itself, left as it was */
}

void app_session_aside(app *a, const char *name) { (void)tell_parent(a, name); }

/* Everything in one turn, so that no command meets half a session. */
static void deliver(app *a)
{
    staging s = { .a = a };
    journal_recovery_item item;
    app_buffer *asked = asked_for(a);
    if (!stage(&s)) {
        app_fail(a, app_why(APP_ORIGIN_OS, OS_E_NOMEM));
        return;
    }
    while (journal_recovery_next(a->recovery, &item)) {
        switch (item.kind) {
        case JOURNAL_BUFFER:
            if (s.count == STAGED_MAX) {
                app_fail(a, app_why(APP_ORIGIN_APP, APP_ERR_CAPACITY));
                break;
            }
            s.found[s.count++] = (found){ .owner = item.value.buffer.owner,
                .current_id = item.value.buffer.current_id, .saved_id = item.value.buffer.saved_id,
                .tree = item.value.buffer.tree, .pending = item.value.buffer.pending };
            break;
        case JOURNAL_CONTROL: take_control(&s, &item.value.control); break;
        case JOURNAL_EVIDENCE:
            if (item.value.evidence.reason == JOURNAL_DAMAGED) tell_damage(a, item.value.evidence.name);
            else if (s.count) s.found[s.count - 1u].reason = item.value.evidence.reason;
            break;
        }
    }
    for (size_t i = 0; i < s.count && a->end.step == APP_STEP_MORE; i++) {
        found *f = &s.found[i];
        f->b = room(a, &asked);
        if (!f->b) {
            /* The process ends and leaves the image as it is. */
            app_fail(a, app_why(APP_ORIGIN_APP, APP_ERR_CAPACITY));
        } else if (!settle(&s, f)) {
            app_buffer_remove(f->b);
            f->b = NULL;
        }
    }
    if (a->end.step == APP_STEP_MORE) {
        app_buffer *active = arrange(&s, asked);
        app_buffers_recovered(a, asked, active);
        app_tabs_change(a);
    }
    base_arena_free(&s.memory);
}

/* ---- the start ------------------------------------------------------------ */

bool app_session_checking(const app *a, journal_checking *out)
{
    return a->session == SESSION_RECOVERING && a->recovery && journal_recovery_checking(a->recovery, out);
}

const char *app_session_damaged(const app *a, size_t *count)
{
    *count = a->damaged;
    return a->damaged_name;
}

/* The copies get the names that were told when the request goes. */
void app_session_told(app *a)
{
    if (a->recovery) journal_request_release(a->recovery);
    a->recovery = NULL;
    a->damaged = 0;
    a->damaged_name = NULL;
    a->moved = true;
}

/* The disk could not be used for the journal: what it holds is read into
 * memory, and the session serves from there. */
static void recover_to_memory(app *a)
{
    if (journal_close(a->log) != JOURNAL_OK) return;    /* its worker is still at it */
    a->log = NULL;
    a->moved = true;
    journal_err e = journal_recover_to_memory(&a->log, a->journal_path, a->pool, a->reserve, &a->recovery);
    if (e != JOURNAL_OK) app_fail(a, app_why(APP_ORIGIN_JOURNAL, (int)e));
}

void app_recover_service(app *a)
{
    if (!a->recovery) {
        recover_to_memory(a);
        return;
    }
    journal_result got = journal_request_result(a->recovery);
    if (got.status == JOURNAL_IO && !a->care.off) {
        app_journal_in_memory(a, got.native_error);
        journal_request_release(a->recovery);
        a->recovery = NULL;
        recover_to_memory(a);
        return;
    }
    switch (got.status) {
    case JOURNAL_WAIT: return;
    case JOURNAL_OK:
    case JOURNAL_SOURCE:
    case JOURNAL_DAMAGED: break;
    case JOURNAL_SUPERSEDED:
    case JOURNAL_LIMIT:
    case JOURNAL_NOMEM:
    case JOURNAL_IO: {
        /* The image may hold the only copy of a text: it stays, and nothing
         * is begun in its place. */
        app_diagnosis why = app_why(APP_ORIGIN_JOURNAL, (int)got.status);
        why.native = got.native_error;
        app_fail(a, why);
        return;
    }
    }
    a->session = SESSION_SERVING;
    a->moved = true;
    deliver(a);
    if (a->damaged == a->damaged_told) app_session_told(a);
}
