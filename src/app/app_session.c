#include "app/private.h"

#include <string.h>

/* ---- records ------------------------------------------------------------- */

app_result app_record(app *a, journal_record_type type, uint64_t owner,
                      const unsigned char *payload, size_t n, journal_request **slot)
{
    ASSERT(*slot == NULL);
    journal_record r = { .type = type, .owner = owner, .payload = payload, .payload_len = n };
    journal_err e = journal_append(a->log, &r, slot);
    if (e == JOURNAL_WAIT) return app_wait();
    if (e != JOURNAL_OK) return app_refuse(APP_ORIGIN_JOURNAL, (int)e);
    a->moved = true;
    return app_ok();
}

app_result app_sync(app *a, journal_position through, journal_request **slot)
{
    ASSERT(*slot == NULL);
    journal_err e = journal_sync(a->log, NULL, through, slot);
    if (e == JOURNAL_WAIT) return app_wait();
    if (e != JOURNAL_OK) return app_refuse(APP_ORIGIN_JOURNAL, (int)e);
    a->moved = true;
    return app_ok();
}

app_effect app_effect_poll(app *a, journal_request **slot, journal_result *out)
{
    if (!*slot) return EFFECT_NONE;
    *out = journal_request_result(*slot);
    if (out->status == JOURNAL_WAIT || out->status == JOURNAL_IO) app_journal_reason(a, out->native_error);
    if (out->status == JOURNAL_WAIT) return EFFECT_PENDING;
    if (out->status == JOURNAL_OK) app_journal_grown(a, out->position);
    journal_request_release(*slot);
    *slot = NULL;
    a->moved = true;
    return out->status == JOURNAL_OK ? EFFECT_DONE : EFFECT_FAILED;
}

static app_diagnosis journal_why(const app *a)
{
    if (a->care.off) return app_why(APP_ORIGIN_JOURNAL, JOURNAL_IO);
    switch (journal_state(a->log)) {
    case JOURNAL_HEALTHY: return app_why(APP_ORIGIN_EDIT, EDIT_SUSPENDED);
    case JOURNAL_RECOVERING:
    case JOURNAL_PARENT_PENDING:
    case JOURNAL_GAP: return app_why(APP_ORIGIN_JOURNAL, JOURNAL_WAIT);
    case JOURNAL_WRITEBACK_LOST:
    case JOURNAL_NAME_UNCERTAIN: break;
    }
    return app_why(APP_ORIGIN_JOURNAL, JOURNAL_IO);
}

app_diagnosis app_journal_why(const app *a)
{
    app_diagnosis why = journal_why(a);
    why.native = a->care.native;
    return why;
}

void app_target_of(const file_target *t, journal_target *out)
{
    *out = (journal_target){ .binding = JOURNAL_TARGET_UNTITLED, .presence = JOURNAL_ABSENT };
    if (!t->path[0]) return;
    out->binding = JOURNAL_TARGET_BOUND;
    out->path = (const uint8_t *)t->path;
    out->path_len = strlen(t->path);
    if (t->expectation.presence == FILE_ABSENT) return;
    out->presence = JOURNAL_PRESENT;
    app_identity_of(&t->expectation.stat, &out->expected);
}

/* ---- membership ----------------------------------------------------------
 * The whole list in one record. The last visible one is effective: LIST and
 * every reply that promises membership read only that one. */

uint64_t app_tabs_change(app *a)
{
    a->moved = true;
    return ++a->tabs_wanted;
}

void app_tabs_promise(app *a, app_call *call, const char *kind, uint64_t owner, uint64_t version)
{
    ASSERT(a->tabs_call_count < APP_FIFO_CAP);
    a->tabs_calls[a->tabs_call_count++] = (app_tabs_call){ *call, version, owner, kind };
    *call = (app_call){ 0 };
}

static bool listed(const app_tabs *t, uint64_t owner)
{
    for (size_t i = 0; i < t->count; i++)
        if (t->owner[i] == owner) return true;
    return false;
}

static void tabs_compose(app *a, app_tabs *t)
{
    t->version = a->tabs_wanted;
    t->count = 0;
    for (const app_buffer *b = a->first; b; b = b->next)
        if (app_buffer_member(b)) {
            t->draft[t->count] = app_buffer_draft(b);
            t->owner[t->count++] = b->was ? b->was : b->owner;
        }
    /* An open in progress is not nameable yet: the previous choice stands. */
    uint64_t active = a->active_state == ACTIVE_BUFFER ? a->active->owner : 0;
    t->active = active && listed(t, active) ? active
              : listed(t, a->tabs.active) ? a->tabs.active : 0;
}

static void tabs_effective(app *a, journal_position at)
{
    a->tabs = a->tabs_writing;
    a->tabs_at = at;
    size_t kept = 0;
    for (size_t i = 0; i < a->tabs_call_count; i++) {
        app_tabs_call *c = &a->tabs_calls[i];
        if (c->version <= a->tabs.version) app_send_owner(a, &c->call, c->kind, c->owner);
        else a->tabs_calls[kept++] = *c;
    }
    a->tabs_call_count = kept;
}

static void tabs_refuse(app *a, app_diagnosis why)
{
    for (size_t i = 0; i < a->tabs_call_count; i++) app_send_refused(a, &a->tabs_calls[i].call, why);
    a->tabs_call_count = 0;
}

static void tabs_service(app *a)
{
    journal_result got;
    switch (app_effect_poll(a, &a->tabs_request, &got)) {
    case EFFECT_PENDING: return;
    case EFFECT_DONE: tabs_effective(a, got.position); break;
    case EFFECT_FAILED:
        a->tabs_writing.version = a->tabs.version;
        break;
    case EFFECT_NONE: break;
    }
    if (a->tabs_writing.version == a->tabs_wanted) return;
    app_tabs *t = &a->tabs_writing;
    uint64_t before = t->version;
    tabs_compose(a, t);
    unsigned char *p = a->payload;
    size_t n = 0;
    uint32_t active = JOURNAL_TABS_NO_ACTIVE;
    for (size_t i = 0; i < t->count; i++) {
        a->tab_entries[i] = (journal_tabs_entry){ t->owner[i], t->draft[i] ? JOURNAL_TABS_CLOSED_KEPT
                                                                          : JOURNAL_TABS_OPEN };
        /* A draft is selected to be given up; the wire names only what is open. */
        if (t->owner[i] == t->active && !t->draft[i]) active = (uint32_t)i;
    }
    journal_codec_err e = journal_tabs_encode(p, sizeof a->payload, &n, a->tab_entries,
                                              (uint32_t)t->count, active);
    ASSERT(e == JOURNAL_CODEC_OK);
    app_result r = app_record(a, JOURNAL_REC_TABS, 0, p, n, &a->tabs_request);
    if (r.status != APP_OK) t->version = before;
    if (r.status == APP_REFUSED) tabs_refuse(a, r.why);
    /* Visible in the call that wrote it, unless the write was torn. */
    if (r.status == APP_OK && app_effect_poll(a, &a->tabs_request, &got) == EFFECT_DONE)
        tabs_effective(a, got.position);
}

/* ---- views ---------------------------------------------------------------- */

static void put64(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i));
}

static bool view_append(app_buffer *b, journal_request **slot)
{
    app *a = b->a;
    edit_boundary at;
    edit_read(b->edit, &at);
    edit_selection s = at.selection.active;
    unsigned char opaque[APP_VIEW_BYTES];
    put64(opaque, s.cursor);
    put64(opaque + 8, s.anchor);
    size_t n = 0;
    journal_view v = { .version = APP_VIEW_VERSION, .opaque = opaque, .opaque_len = sizeof opaque };
    journal_codec_err e = journal_view_encode(a->payload, sizeof a->payload, &n, &v);
    ASSERT(e == JOURNAL_CODEC_OK);
    if (app_record(a, JOURNAL_REC_VIEW, b->owner, a->payload, n, slot).status != APP_OK) return false;
    b->view = s;
    return true;
}

void app_view_record(app_buffer *b)
{
    edit_boundary at;
    journal_result got;
    if (!b->edit || app_effect_poll(b->a, &b->view_request, &got) == EFFECT_PENDING) return;
    edit_read(b->edit, &at);
    edit_selection s = at.selection.active;
    if (s.cursor != b->view.cursor || s.anchor != b->view.anchor)
        (void)view_append(b, &b->view_request);
}

/* ---- text without its file ------------------------------------------------ */

app_result app_checkpoint(app_buffer *b, const journal_target *target, uint64_t saved_id,
                          journal_request **out)
{
    edit_boundary at;
    piece_snapshot *text;
    journal_checkpoint_goal goal = { .current_id = b->found_id, .saved_id = saved_id };
    if (b->edit) {
        /* A final on its way: the journal may be ahead of the text. */
        if (edit_read(b->edit, &at) == EDIT_FINAL_PENDING) return app_wait();
        text = piece_snapshot_retain(at.snapshot);
        goal.current_id = at.content_id;
    } else if (piece_snapshot_take(b->tree, &text) != PIECE_OK) {
        return app_refuse(APP_ORIGIN_JOURNAL, JOURNAL_NOMEM);
    }
    bool mapped = piece_view_backing(piece_snapshot_view(text)) != NULL;
    journal_err e = journal_checkpoint_request(b->a->log, b->owner, text, goal, target,
                                               mapped ? file_backing_validate : NULL, NULL, out);
    piece_snapshot_release(text);
    if (e == JOURNAL_WAIT) return app_wait();
    if (e != JOURNAL_OK) return app_refuse(APP_ORIGIN_JOURNAL, (int)e);
    b->a->moved = true;
    return app_ok();
}

void app_cover_due(app_buffer *b)
{
    if (b->leans && b->cover == COVER_NONE) b->cover = COVER_DUE;
}

/* The first unsaved text that a small file has to bring back. */
static bool uncovered(const app_buffer *b)
{
    edit_boundary at;
    if (!b->leans || edit_read(b->edit, &at) != EDIT_IDLE || at.content_id == b->saved_id) return false;
    const piece_view *v = piece_snapshot_view(at.snapshot);
    return !piece_view_backing(v) && piece_length(v) <= JOURNAL_SELF_CONTAINED_LIMIT;
}

/* The binding of a text whose save is under way is that save's. */
static bool cover_may_start(const app_buffer *b)
{
    const app *a = b->a;
    if (journal_state(a->log) != JOURNAL_HEALTHY || app_buffer_editing(b)) return false;
    if (a->saving.b == b && a->saving.step != SAVE_COVER) return false;
    if (b->apart || !b->ctl) return true;
    savectl_phase p = savectl_get_model(b->ctl).phase;
    return p == SAVECTL_IDLE_CLEAN || p == SAVECTL_IDLE_CHANGED;
}

static void cover_end(app_buffer *b)
{
    b->cover = COVER_NONE;
    b->leans = false;           /* or nothing can be done, until the next save */
    b->a->moved = true;
}

static void cover_service(app_buffer *b)
{
    journal_result got;
    journal_target t;
    app_result r;
    switch (b->cover) {
    case COVER_NONE:
        if (b->state != BUF_LIVE || !uncovered(b)) return;
        b->cover = COVER_DUE;
        /* fallthrough */
    case COVER_DUE:
        if (!cover_may_start(b)) return;
        app_target_of(&b->binding, &t);
        r = app_checkpoint(b, &t, b->saved_id, &b->cover_request);
        if (r.status == APP_OK) b->cover = COVER_RUNNING;
        if (r.status == APP_REFUSED) cover_end(b);
        return;
    case COVER_RUNNING:
        switch (app_effect_poll(b->a, &b->cover_request, &got)) {
        case EFFECT_PENDING: return;
        case EFFECT_FAILED:
            if (got.status == JOURNAL_SOURCE) cover_end(b);
            else b->cover = COVER_DUE;
            return;
        case EFFECT_NONE:
        case EFFECT_DONE:
            cover_end(b);
            app_session_text(b->a);     /* durable with the text around it */
            return;
        }
        return;
    }
}

/* ---- the idle barrier -----------------------------------------------------
 * Text reaches the page cache with its keystroke and the disk with a barrier
 * a while after the first text since the last one: one flush a second at
 * most however fast the typing. */
#define BARRIER_DELAY_NS UINT64_C(1000000000) /* (G) */

void app_session_text(app *a)
{
    if (!a->barrier_at) a->barrier_at = os_now_ns() + BARRIER_DELAY_NS;
    if (a->barrier == BARRIER_NONE) a->barrier = BARRIER_DUE;
}

/* Text that came while the last barrier ran is due a barrier of its own. */
static void barrier_end(app *a) { a->barrier = a->barrier_at ? BARRIER_DUE : BARRIER_NONE; }

/* The view goes in front of the barrier: it is a record of ours, so its
 * position is known, and it covers the text before it. */
static void barrier_service(app *a)
{
    journal_result got;
    /* The active one may be a file that still opens: any text's view does. */
    app_buffer *b = a->active;
    if (!b || !b->edit)
        for (b = a->first; b && !b->edit; b = b->next) {}
    switch (a->barrier) {
    case BARRIER_NONE: return;
    case BARRIER_DUE:
        if (os_now_ns() < a->barrier_at || journal_state(a->log) != JOURNAL_HEALTHY) return;
        if (!b) {
            a->barrier = BARRIER_NONE;
            a->barrier_at = 0;
            return;
        }
        a->barrier_at = 0;
        if (view_append(b, &a->barrier_request)) a->barrier = BARRIER_VIEW;
        else a->barrier_at = os_now_ns() + BARRIER_DELAY_NS;     /* no room now */
        return;
    case BARRIER_VIEW:
        got = (journal_result){ 0 };
        if (app_effect_poll(a, &a->barrier_request, &got) == EFFECT_PENDING) return;
        if (got.status == JOURNAL_OK && app_sync(a, got.position, &a->barrier_request).status == APP_OK)
            a->barrier = BARRIER_SYNC;
        else
            barrier_end(a);
        a->moved = true;
        return;
    case BARRIER_SYNC:
        /* A failure shows in the writer's state, which refuses text from then
         * on. */
        if (app_effect_poll(a, &a->barrier_request, &got) != EFFECT_PENDING) barrier_end(a);
        return;
    }
}

/* ---- lifetime ------------------------------------------------------------ */

app_result app_session_start(app *a, const char *journal_path)
{
    char dir[OS_PATH_MAX];
    const char *slash = strrchr(journal_path, '/');
    size_t n = slash ? (size_t)(slash - journal_path) : 0;
    if (!n || n >= sizeof dir || strlen(slash + 1) >= sizeof a->journal_name)
        return app_refuse(APP_ORIGIN_OS, OS_E_NAMETOOLONG);
    memcpy(dir, journal_path, n);
    dir[n] = 0;
    memcpy(a->journal_name, slash + 1, strlen(slash + 1) + 1u);
    memcpy(a->journal_path, journal_path, strlen(journal_path) + 1u);
    os_err err = os_dir_create(dir);
    if (err == OS_OK) err = os_dir_open(&a->journal_dir, dir);
    app_result alone = err == OS_OK ? app_alone_claim(a) : app_refuse(APP_ORIGIN_OS, (int)err);
    if (alone.status != APP_OK) {
        if (alone.why.origin != APP_ORIGIN_OS) return alone;
        /* A disk that has no room for the lock may have none for a journal.
         * Without the lock another editor may own the file under the name:
         * this session never writes or removes it. */
        a->care.stays = a->care.foreign = true;
        app_journal_in_memory(a, alone.why.code);
    }
    journal_err e = a->care.off ? JOURNAL_IO
                  : journal_recover(&a->log, journal_path, a->pool, a->reserve, &a->recovery);
    if (e == JOURNAL_IO) {
        if (!a->care.off) app_journal_in_memory(a, 0);
        e = journal_recover_to_memory(&a->log, journal_path, a->pool, a->reserve, &a->recovery);
    }
    if (e != JOURNAL_OK) return app_refuse(APP_ORIGIN_JOURNAL, (int)e);
    if (os_file_is_open(&a->lock)) app_alone_listen(a);
    return app_ok();
}

void app_session_unlink(app *a)
{
    if (!a->keep_image && !a->care.foreign) (void)os_unlink_at(&a->journal_dir, a->journal_name);
}

void app_session_discard(app *a)
{
    for (app_buffer *b = a->first; b; b = b->next)
        if (b->state == BUF_LIVE) b->discarded = true;
}

void app_session_shutdown(app *a)
{
    if (a->session == SESSION_DRAINING) return;
    app_alone_deaf(a);          /* a start from now on waits for the lock */
    if (a->session == SESSION_RECOVERING) {
        /* The read stops at its next window and the image is as it was. */
        journal_request_release(a->recovery);
        a->recovery = NULL;
        a->unopened = a->keep_image = true;
    }
    a->session = SESSION_DRAINING;
    a->drain = a->window ? DRAIN_WINDOW : a->unopened ? DRAIN_RETIRE : DRAIN_SETTLE;
    app_buffers_abandon_opens(a, app_why(APP_ORIGIN_APP, APP_ERR_CLOSING));
    a->moved = true;
}

static bool settled(app *a)
{
    if (a->running) return false;
    for (const app_buffer *b = a->first; b; b = b->next) {
        if (app_buffer_draft(b)) continue;
        if (b->state != BUF_LIVE || app_buffer_editing(b)) return false;
    }
    return true;
}

/* What the next start is to bring back: the drafts, and every text that is
 * neither in a file nor given up. */
static void keep_or_omit(app *a)
{
    for (app_buffer *b = a->first; b; b = b->next) {
        edit_boundary at;
        bool empty = !b->binding.path[0] && b->edit &&
                     (edit_read(b->edit, &at), piece_length(piece_snapshot_view(at.snapshot)) == 0);
        bool kept = app_buffer_draft(b) || (b->state != BUF_CLOSING && b->kept && !b->edit) ||
                    (b->state == BUF_LIVE && app_buffer_unsaved(b) && !b->discarded && !empty);
        b->omitted = !kept;
        a->keep_image |= kept;
    }
}

/* Everybody the parent could still ask is gone: a drain that only an
 * explicit retry could finish ends as a crash with its evidence kept. */
static void drain_stuck(app *a, app_diagnosis why)
{
    if (a->quit.id && !a->quit_told) app_send_suspended(a, &a->quit, why);
    a->quit_told = true;
    if (a->conn.state == APP_CONN_NONE) {
        /* The writer cannot be closed over a held record: the process ends
         * with it. The image goes unless it has a text to keep. */
        keep_or_omit(a);
        app_session_unlink(a);
        a->end.step = APP_STEP_ABANDONED;
    } else if (a->conn.state != APP_CONN_OPEN) {
        app_fail(a, why);
    }
}

/* An unsaved text that only this session's records have. */
static bool left_behind(const app *a)
{
    for (const app_buffer *b = a->first; b; b = b->next)
        if (!b->omitted && b->edit) return true;
    return false;
}

static void draining(app *a)
{
    if (a->drain == DRAIN_WINDOW) {
        if (!app_window_shut(a->window)) return;
        a->window = NULL;
        a->drain = a->unopened ? DRAIN_RETIRE : DRAIN_SETTLE;
        a->moved = true;
    }
    if (a->saving.b) return;    /* it ends, also without the journal */
    if (!a->unopened && journal_state(a->log) != JOURNAL_HEALTHY) {
        if (app_journal_down(a)) drain_stuck(a, app_journal_why(a));
        return;                 /* else it is repaired, or moves */
    }
    journal_result got;
    app_result r;
    bool left = false;
    switch (a->drain) {
    case DRAIN_WINDOW: return;
    case DRAIN_SETTLE:
        if (!settled(a) || a->barrier_request) return;
        for (app_buffer *b = a->first; b; b = b->next) {
            r = app_save_close(b, b->discarded);
            if (r.status == APP_REFUSED) drain_stuck(a, r.why);
            left |= r.status != APP_OK;
        }
        if (left) return;
        for (app_buffer *b = a->first; b; b = b->next) app_view_record(b);
        keep_or_omit(a);
        a->drain_version = app_tabs_change(a);
        a->drain = DRAIN_RECORD;
        return;
    case DRAIN_RECORD:
        /* The final membership is the last record: its position covers all. */
        if (a->tabs.version < a->drain_version || app_journal_returning(a)) return;
        /* What the next start is to bring back has to be on the disk. The
         * drafts are, in the image that was left; a text typed here is not. */
        if (a->care.off && a->keep_image && !a->return_tried) {
            a->return_tried = true;
            if (app_journal_return(a)) return;
        }
        if (a->care.off && left_behind(a)) {
            drain_stuck(a, app_journal_why(a));
            if (!a->care.stays && os_now_ns() >= a->care.at) {  /* there may be room now */
                a->return_tried = false;
                a->moved = true;
            }
            return;
        }
        r = app_sync(a, a->tabs_at, &a->final_sync);
        if (r.status == APP_OK) a->drain = DRAIN_SYNC;
        if (r.status == APP_REFUSED) drain_stuck(a, r.why);
        return;
    case DRAIN_SYNC:
        switch (app_effect_poll(a, &a->final_sync, &got)) {
        case EFFECT_PENDING: return;
        case EFFECT_FAILED: a->drain = DRAIN_RECORD; return;
        case EFFECT_NONE:
        case EFFECT_DONE: a->drain = DRAIN_RETIRE; return;
        }
        return;
    case DRAIN_RETIRE:
        for (app_buffer *b = a->first, *next; b; b = next) {
            next = b->next;
            if (app_buffer_retire(b)) app_buffer_remove(b);
            else left = true;
        }
        app_journal_let_go(a);
        if (left || a->retiring) return;
        if (a->tabs_request) journal_request_release(a->tabs_request);
        a->tabs_request = NULL;
        a->drain = DRAIN_CLOSE;
        a->moved = true;
        return;
    case DRAIN_CLOSE: return;
    }
}

/* The writer goes last; DONE follows the final reply out. While nobody has
 * been told of a damaged image its request lives, so that the next start tells
 * it again: then the writer goes with the process, all of it on the disk. */
static void closing(app *a)
{
    if (a->log) {
        if (!a->recovery && journal_close(a->log) != JOURNAL_OK) return;
        a->log = NULL;
        app_session_unlink(a);
        app_reply r;
        app_reply_begin(&r, a->quit.id, "CLOSED_SESSION");
        app_send(a, &a->quit, &r);
        a->moved = true;
    }
    (void)app_conn_flush(&a->conn);
    if (app_conn_drained(&a->conn)) a->end.step = a->recovery ? APP_STEP_ABANDONED : APP_STEP_DONE;
}

void app_session_service(app *a)
{
    switch (a->session) {
    case SESSION_RECOVERING: app_recover_service(a); return;
    case SESSION_SERVING: break;
    case SESSION_DRAINING:
        if (a->drain == DRAIN_CLOSE) {
            closing(a);
            return;
        }
        draining(a);
        break;
    }
    for (app_buffer *b = a->first; b; b = b->next)
        if (b->edit) cover_service(b);
    if (a->session == SESSION_SERVING || a->barrier_request) barrier_service(a);
    tabs_service(a);
}
