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
    if (out->status == JOURNAL_WAIT) return EFFECT_PENDING;
    journal_request_release(*slot);
    *slot = NULL;
    a->moved = true;
    return out->status == JOURNAL_OK ? EFFECT_DONE : EFFECT_FAILED;
}

app_diagnosis app_journal_why(const app *a)
{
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
        if (app_buffer_member(b)) t->owner[t->count++] = b->owner;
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
        a->tab_entries[i] = (journal_tabs_entry){ t->owner[i], JOURNAL_TABS_OPEN };
        if (t->owner[i] == t->active) active = (uint32_t)i;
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

/* ---- views ----------------------------------------------------------------
 * Version 1 (G, first): cursor and anchor, u64 little-endian each. */
#define VIEW_VERSION 1u
#define VIEW_BYTES 16u

static void put64(unsigned char *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i));
}

void app_view_record(app_buffer *b)
{
    app *a = b->a;
    edit_boundary at;
    journal_result got;
    if (!b->edit || app_effect_poll(a, &b->view_request, &got) == EFFECT_PENDING) return;
    edit_read(b->edit, &at);
    edit_selection s = at.selection.active;
    if (s.cursor == b->view.cursor && s.anchor == b->view.anchor) return;
    unsigned char opaque[VIEW_BYTES];
    put64(opaque, s.cursor);
    put64(opaque + 8, s.anchor);
    size_t n = 0;
    journal_view v = { .version = VIEW_VERSION, .opaque = opaque, .opaque_len = sizeof opaque };
    journal_codec_err e = journal_view_encode(a->payload, sizeof a->payload, &n, &v);
    ASSERT(e == JOURNAL_CODEC_OK);
    if (app_record(a, JOURNAL_REC_VIEW, b->owner, a->payload, n, &b->view_request).status == APP_OK)
        b->view = s;
}

/* ---- compaction ---------------------------------------------------------- */

app_result app_session_compact(app *a, app_call *call)
{
    (void)a;
    (void)call;
    return app_refuse(APP_ORIGIN_JOURNAL, JOURNAL_LIMIT);
}

app_result app_session_rotate(app *a)
{
    (void)a;
    return app_wait();
}

/* ---- lifetime ------------------------------------------------------------ */

app_result app_session_start(app *a, const char *journal_path)
{
    journal_err e = journal_recover(&a->log, journal_path, a->pool, a->reserve, &a->recovery);
    if (e != JOURNAL_OK) {
        a->log = NULL;
        return app_refuse(APP_ORIGIN_JOURNAL, (int)e);
    }
    a->session = SESSION_RECOVERING;
    return app_ok();
}

static void recovering(app *a)
{
    journal_result got = journal_request_result(a->recovery);
    if (got.status == JOURNAL_WAIT) return;
    a->moved = true;
    journal_request_release(a->recovery);
    a->recovery = NULL;
    if (got.status != JOURNAL_OK) {
        app_diagnosis why = app_why(APP_ORIGIN_JOURNAL, (int)got.status);
        why.native = got.native_error;
        app_fail(a, why);
        return;
    }
    a->session = SESSION_SERVING;
}

void app_session_shutdown(app *a)
{
    if (a->session == SESSION_DRAINING) return;
    a->session = SESSION_DRAINING;
    a->drain = DRAIN_SETTLE;
    app_buffers_abandon_opens(a, app_why(APP_ORIGIN_APP, APP_ERR_CLOSING));
    a->moved = true;
}

static bool settled(app *a)
{
    if (a->running) return false;
    for (const app_buffer *b = a->first; b; b = b->next) {
        if (b->state == BUF_CLOSING || (b->state == BUF_OPENING && b->open != OPEN_UNRESOLVED))
            return false;
        if (app_buffer_editing(b) || !app_save_settled(b)) return false;
    }
    return true;
}

/* Everybody the parent could still ask is gone: a drain that only an
 * explicit retry could finish ends as a crash with its evidence kept. */
static void drain_stuck(app *a, app_diagnosis why)
{
    if (a->quit.id && !a->quit_told) app_send_suspended(a, &a->quit, why);
    a->quit_told = true;
    if (a->conn.state != APP_CONN_OPEN) app_fail(a, why);
}

static void draining(app *a)
{
    if (journal_state(a->log) != JOURNAL_HEALTHY) {
        drain_stuck(a, app_journal_why(a));
        return;
    }
    a->quit_told = false;
    journal_result got;
    app_result r;
    bool left = false;
    switch (a->drain) {
    case DRAIN_SETTLE:
        if (!settled(a)) {
            app_diagnosis why;
            if (app_save_needs_retry(a, &why)) drain_stuck(a, why);
            return;
        }
        for (app_buffer *b = a->first; b; b = b->next) app_view_record(b);
        a->drain_version = app_tabs_change(a);
        a->drain = DRAIN_RECORD;
        return;
    case DRAIN_RECORD:
        /* The final membership is the last record: its position covers all. */
        if (a->tabs.version < a->drain_version) return;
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
        if (left || a->retiring) return;
        if (a->tabs_request) journal_request_release(a->tabs_request);
        a->tabs_request = NULL;
        a->drain = DRAIN_CLOSE;
        a->moved = true;
        return;
    case DRAIN_CLOSE: return;
    }
}

/* The writer goes last; DONE follows the final reply out. */
static void closing(app *a)
{
    if (a->log) {
        if (journal_close(a->log) != JOURNAL_OK) return;
        a->log = NULL;
        app_reply r;
        app_reply_begin(&r, a->quit.id, "CLOSED_SESSION");
        app_send(a, &a->quit, &r);
        a->moved = true;
    }
    (void)app_conn_flush(&a->conn);
    if (app_conn_drained(&a->conn)) a->end.step = APP_STEP_DONE;
}

void app_session_service(app *a)
{
    switch (a->session) {
    case SESSION_RECOVERING: recovering(a); return;
    case SESSION_SERVING: break;
    case SESSION_DRAINING:
        if (a->recovery) {
            recovering(a);
            a->session = SESSION_DRAINING;
            return;
        }
        if (a->drain == DRAIN_CLOSE) {
            closing(a);
            return;
        }
        draining(a);
        break;
    }
    tabs_service(a);
}
