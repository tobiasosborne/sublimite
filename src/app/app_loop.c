#include "app/private.h"

#include <string.h>

/* ---- replies ------------------------------------------------------------- */

void app_send(app *a, app_call *call, app_reply *r)
{
    if (call->id == 0) return;
    app_conn_reply(&a->conn, call, r);
    app_conn_finish(&a->conn, call);
    a->moved = true;
}

void app_send_refused(app *a, app_call *call, app_diagnosis why)
{
    app_reply r;
    app_reply_begin(&r, call->id, "REFUSED");
    app_reply_diagnosis(&r, &why);
    app_send(a, call, &r);
}

void app_send_owner(app *a, app_call *call, const char *kind, uint64_t owner)
{
    app_reply r;
    app_reply_begin(&r, call->id, kind);
    app_reply_u64(&r, owner);
    app_send(a, call, &r);
}

void app_send_apply(app *a, app_call *call, const app_buffer *b)
{
    edit_boundary at;
    app_reply r;
    edit_read(b->edit, &at);
    app_reply_begin(&r, call->id, "APPLY");
    app_reply_u64(&r, b->owner);
    app_reply_u64(&r, at.content_id);
    app_reply_u64(&r, at.revision);
    app_send(a, call, &r);
}

void app_send_suspended(app *a, app_call *call, app_diagnosis why)
{
    if (call->id == 0) return;
    app_reply r;
    app_reply_begin(&r, call->id, "SUSPENDED");
    app_reply_diagnosis(&r, &why);
    app_conn_reply(&a->conn, call, &r);
    a->moved = true;
}

void app_fail(app *a, app_diagnosis why)
{
    if (a->end.step == APP_STEP_MORE) a->end = (app_step_result){ APP_STEP_FAILED, why };
}

/* ---- observations -------------------------------------------------------- */

static app_result observe_list(app *a, app_call *call)
{
    size_t need = 0;
    app_reply r;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < a->tabs.count; i++) {
            const app_buffer *b = app_buffer_find(a, a->tabs.owner[i]);
            const char *path = b ? b->binding.path : "";
            const char *kind = a->tabs.draft[i] ? "UNRESOLVED" : b && b->beside ? "RECOVERED" : path[0] ? "BOUND" : "UNTITLED";
            app_reply_begin(&r, call->id, "ENTRY");
            app_reply_u64(&r, a->tabs.owner[i]);
            app_reply_text(&r, kind);
            app_reply_text(&r, path);
            if (pass == 0) need += app_reply_size(&r);
            else app_conn_reply(&a->conn, &(app_call){ call->id, 0 }, &r);
        }
        if (need > APP_CONN_BUFFER / 2u) return app_refuse_app(APP_ERR_CAPACITY);
        if (!app_conn_room(&a->conn, need)) return app_wait();
    }
    app_send_owner(a, call, "END", a->tabs.active);
    return app_ok();
}

static const char *entry_state_name(app_entry_state s)
{
    switch (s) {
    case BUF_OPENING: return "OPENING";
    case BUF_LIVE: return "LIVE";
    case BUF_CLOSING: return "CLOSING";
    }
    return "";
}

static const char *edit_phase_name(edit_phase p)
{
    switch (p) {
    case EDIT_IDLE: return "IDLE";
    case EDIT_OPEN: return "OPEN";
    case EDIT_REPLAYING: return "REPLAYING";
    case EDIT_FINAL_PENDING: return "FINAL_PENDING";
    case EDIT_READY: return "READY";
    }
    return "";
}

static const char *save_name(const app *a, const app_buffer *b)
{
    if (a->saving.b == b) return "WRITING";
    return b->save == APP_SAVE_HELD && (b->needs & APP_CONSENT_REPLACE) ? "IDLE_CHANGED" : "IDLE_CLEAN";
}

static const char *outcome_name(app_save_state s)
{
    switch (s) {
    case APP_SAVE_NONE: return "NO_SAVE";
    case APP_SAVE_RUNNING: return "ADMITTED";
    case APP_SAVE_SAVED: return "SAVED";
    case APP_SAVE_HELD:
    case APP_SAVE_FAILED: break;
    }
    return "SAVE_FAILED";
}

static const char *journal_state_name(journal_condition c)
{
    switch (c) {
    case JOURNAL_RECOVERING: return "RECOVERING";
    case JOURNAL_HEALTHY: return "HEALTHY";
    case JOURNAL_GAP: return "GAP";
    case JOURNAL_WRITEBACK_LOST: return "WRITEBACK_LOST";
    case JOURNAL_NAME_UNCERTAIN: return "NAME_UNCERTAIN";
    case JOURNAL_PARENT_PENDING: return "PARENT_PENDING";
    }
    return "";
}

static void observe_status(app *a, app_call *call, const app_buffer *b)
{
    app_reply r;
    app_diagnosis why = b->why;
    app_reply_begin(&r, call->id, "STATE");
    app_reply_text(&r, app_buffer_draft(b) ? "UNRESOLVED" : entry_state_name(b->state));
    if (b->edit) {
        edit_boundary at;
        app_reply_text(&r, edit_phase_name(edit_read(b->edit, &at)));
        app_reply_text(&r, save_name(a, b));
        app_reply_text(&r, b->state == BUF_CLOSING ? "CLOSE_PENDING" : "OPEN");
        app_reply_u64(&r, at.content_id);
        app_reply_u64(&r, b->saved_id);
        app_reply_u64(&r, at.content_id != b->saved_id);
        app_reply_u64(&r, 0);
        app_reply_text(&r, outcome_name(b->save));
        if (b->save_why.origin != APP_ORIGIN_NONE) why = b->save_why;
    } else {
        for (int i = 0; i < 8; i++) app_reply_text(&r, "");
    }
    app_reply_text(&r, journal_state_name(journal_state(a->log)));
    why.blocker = 0;
    app_reply_text(&r, app_origin_name(why.origin));
    app_reply_text(&r, app_code_name(why.origin, why.code));
    app_reply_text(&r, why.native ? app_code_name(APP_ORIGIN_OS, why.native) : "");
    app_send(a, call, &r);
}

/* The bytes are gathered in the reply's own place in the output, so a READ
 * costs one copy more than the socket's. A mapped source is validated after
 * the last load. */
static app_result observe_read(app *a, app_call *call, const app_buffer *b, uint64_t off,
                               uint64_t len)
{
    edit_boundary at;
    edit_read(b->edit, &at);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    uint64_t length = piece_length(v);
    if (off > length || len > length - off) return app_refuse_app(APP_ERR_RANGE);
    size_t need = (size_t)len + (APP_FRAME_MAX - APP_READ_MAX);
    if (!app_conn_room(&a->conn, need)) return app_wait();
    base_arena_mark_t mark = base_arena_mark(&a->memory);
    unsigned char *copy = base_arena_alloc(&a->memory, (size_t)len + 1u, 1);
    ASSERT(copy != NULL);   /* app_create left room for one frame */
    piece_iter it;
    piece_iter_init(&it, v, off);
    for (size_t got = 0; got < len;) {
        const uint8_t *p;
        size_t k = piece_iter_next(&it, &p);
        if (k > len - got) k = (size_t)len - got;
        memcpy(copy + got, p, k);
        got += k;
    }
    const piece_backing *backing = piece_view_backing(v);
    uint64_t epoch = 1;
    app_reply r;
    if (backing && !(file_backing_validate(NULL, backing) &&
                     os_fault_poll(backing->fault, &epoch) == OS_OK && epoch == 0)) {
        app_reply_begin(&r, call->id, "SOURCE");
        app_reply_text(&r, b->binding.path);
    } else {
        app_reply_begin(&r, call->id, "BYTES");
        app_reply_u64(&r, at.content_id);
        app_reply_bytes(&r, copy, (size_t)len);
    }
    if (app_reply_size(&r) > APP_REPLY_SMALL) {
        app_conn_reply(&a->conn, &(app_call){ call->id, 0 }, &r);
        app_conn_finish(&a->conn, call);
        a->moved = true;
    } else {
        app_send(a, call, &r);
    }
    base_arena_reset_to_mark(&a->memory, mark);
    return app_ok();
}

static app_result observe_line(app *a, app_call *call, app_verb verb, const app_buffer *b,
                               uint64_t arg)
{
    edit_boundary at;
    edit_read(b->edit, &at);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    app_reply r;
    uint64_t off = 0, before = 0;
    if (verb == APP_LINE_BEFORE) {
        if (arg > piece_length(v)) return app_refuse_app(APP_ERR_RANGE);
        bool exact = piece_lines_before(v, arg, &before);
        app_reply_begin(&r, call->id, "RANK");
        app_reply_u64(&r, exact);
    } else {
        bool exact = piece_lines_start(v, arg, &off, &before);
        app_reply_begin(&r, call->id, "START");
        app_reply_u64(&r, exact);
        app_reply_u64(&r, off);
    }
    app_reply_u64(&r, before);
    app_send(a, call, &r);
    return app_ok();
}

static app_result observe(app *a, app_command *cmd)
{
    app_buffer *b = app_buffer_find(a, cmd->num[0]);
    if (!b) return app_refuse_app(APP_ERR_NO_OWNER);
    if (cmd->verb == APP_STATUS) {
        observe_status(a, &cmd->call, b);
        return app_ok();
    }
    if (!b->edit) {
        if (b->why.origin == APP_ORIGIN_NONE) return app_refuse_app(APP_ERR_OPENING);
        return (app_result){ APP_REFUSED, b->why };
    }
    if (cmd->verb == APP_READ) return observe_read(a, &cmd->call, b, cmd->num[1], cmd->num[2]);
    return observe_line(a, &cmd->call, cmd->verb, b, cmd->num[1]);
}

/* ---- dispatch ------------------------------------------------------------ */

static app_buffer *active_target(app *a, app_verb verb, app_result *why)
{
    switch (a->active_state) {
    case ACTIVE_NONE:
        *why = app_refuse_app(APP_ERR_NO_ACTIVE);
        return NULL;
    case ACTIVE_OPEN_FAILED:
        *why = app_refuse_app(APP_ERR_OPEN_FAILED);
        why->why.native = a->active_why.native;
        return NULL;
    case ACTIVE_BUFFER: break;
    }
    app_buffer *b = a->active;
    switch (b->state) {
    case BUF_OPENING:
        /* Selected to be given up; it has no text to address. */
        if (app_buffer_draft(b)) {
            if (verb == APP_CLOSE_DISCARD) return b;
            *why = (app_result){ APP_REFUSED, b->why };
            return NULL;
        }
        /* The one wait for another entry: its open ends by itself. */
        *why = app_wait();
        return NULL;
    case BUF_CLOSING: break;
    case BUF_LIVE: break;
    }
    return b;
}

/* A command on the active owner's text. */
static app_result edit_command(app *a, app_command *cmd, app_buffer *b)
{
    const unsigned char *bytes = app_conn_bytes(&a->conn, cmd);
    app_result r;
    if (b->state == BUF_CLOSING) return app_refuse_app(APP_ERR_CLOSING);
    if (app_buffer_editing(b)) {
        /* Held by the journal and already reported SUSPENDED. */
        r = app_refuse(APP_ORIGIN_EDIT, EDIT_SUSPENDED);
        return r;
    }
    switch (cmd->verb) {
    case APP_SELECT: r = app_buffers_caret(b, cmd->num[0], cmd->num[1]); break;
    case APP_TYPE: r = app_buffers_type(b, bytes, cmd->len, cmd->receipt_ns); break;
    case APP_DELETE:
        r = app_buffers_delete(b, cmd->num[0], cmd->num[1], cmd->receipt_ns);
        break;
    case APP_REPLACE:
        r = app_buffers_replace(b, cmd->num[0], cmd->num[1], bytes, cmd->len);
        break;
    case APP_UNDO: r = app_buffers_replay(b, UNDO_REPLAY_UNDO); break;
    case APP_REDO: r = app_buffers_replay(b, UNDO_REPLAY_REDO); break;
    case APP_NEW: case APP_OPEN: case APP_SWITCH: case APP_CLOSE_DISCARD: case APP_SAVE:
    case APP_SAVE_AS: case APP_KEEP: case APP_RELOAD: case APP_RESOLVE: case APP_LIST:
    case APP_STATUS: case APP_READ: case APP_LINE_BEFORE: case APP_LINE_START:
    case APP_COMPACT: case APP_QUIT: case APP_VERB_COUNT:
    default: r = app_refuse_app(APP_ERR_VERB); break;
    }
    if (r.status != APP_OK) return r;
    if (app_buffer_editing(b)) a->running = b;
    else app_send_apply(a, &cmd->call, b);
    return r;
}

/* The path of cmd as a C string; the codec refused NUL and length. */
static const char *path_of(app *a, const app_command *cmd, char out[OS_PATH_MAX])
{
    memcpy(out, app_conn_bytes(&a->conn, cmd), cmd->len);
    out[cmd->len] = 0;
    return out;
}

static bool allowed_while_draining(app_verb v)
{
    return v == APP_LIST || v == APP_STATUS || v == APP_READ || v == APP_LINE_BEFORE ||
           v == APP_LINE_START;
}

/* Executes the head once. OK consumed its call or left it with an owner. */
static app_result execute(app *a, app_command *cmd)
{
    char path[OS_PATH_MAX];
    if (cmd->refusal != APP_ERR_NONE) return app_refuse_app(cmd->refusal);
    switch (a->session) {
    case SESSION_DRAINING:
        if (!allowed_while_draining(cmd->verb)) return app_refuse_app(APP_ERR_CLOSING);
        break;
    case SESSION_RECOVERING: return app_wait();
    case SESSION_SERVING:
        if (!app_buffers_installed(a)) return app_wait();
        break;
    }
    app_result r = app_ok();
    app_buffer *b;
    switch (cmd->verb) {
    case APP_NEW:
    case APP_OPEN:
        r = app_buffers_open(a, cmd->verb == APP_NEW ? NULL : path_of(a, cmd, path));
        if (r.status == APP_OK) {
            a->active->call = cmd->call;
            cmd->call = (app_call){ 0 };
        }
        return r;
    case APP_SWITCH:
        if (a->tabs_call_count == APP_FIFO_CAP) return app_refuse_app(APP_ERR_CAPACITY);
        r = app_buffers_select(a, cmd->num[0]);
        if (r.status == APP_OK)
            app_tabs_promise(a, &cmd->call, "SELECTED", cmd->num[0], a->tabs_wanted);
        return r;
    case APP_LIST: return observe_list(a, &cmd->call);
    case APP_STATUS: case APP_READ: case APP_LINE_BEFORE: case APP_LINE_START:
        return observe(a, cmd);
    case APP_COMPACT: case APP_KEEP: case APP_RELOAD: case APP_RESOLVE: case APP_SAVE_AS:
        return app_refuse_app(APP_ERR_UNSUPPORTED);
    case APP_QUIT:
        a->quit = cmd->call;
        cmd->call = (app_call){ 0 };
        app_session_shutdown(a);
        return app_ok();
    case APP_CLOSE_DISCARD: case APP_SELECT: case APP_TYPE: case APP_DELETE: case APP_REPLACE:
    case APP_UNDO: case APP_REDO: case APP_SAVE: case APP_VERB_COUNT: break;
    }
    b = active_target(a, cmd->verb, &r);
    if (!b) return r;
    if (cmd->verb == APP_CLOSE_DISCARD) {
        r = app_buffers_close(b);
        if (r.status == APP_OK) {
            b->call = cmd->call;
            cmd->call = (app_call){ 0 };
        }
        return r;
    }
    if (cmd->verb == APP_SAVE) {
        r = app_save_request(b, APP_CONSENT_PROTECTED | APP_CONSENT_REPLACE | APP_CONSENT_DRAFT);
        if (r.status == APP_OK) {
            b->save_call = cmd->call;
            cmd->call = (app_call){ 0 };
        }
        return r;
    }
    return edit_command(a, cmd, b);
}

/* The head's admitted edit: finish it, or hand it over once the journal
 * holds it, so that the stream stays usable. */
static void continue_running(app *a, app_command *cmd)
{
    app_buffer *b = a->running;
    app_result r = app_buffer_continue(b);
    if (app_buffer_editing(b)) {
        if (journal_state(a->log) == JOURNAL_HEALTHY) {
            a->moved = true;
            return;
        }
        app_send_suspended(a, &cmd->call, app_journal_why(a));
        b->edit_call = cmd->call;
    } else if (r.status == APP_OK) {
        app_send_apply(a, &cmd->call, b);
    } else {
        app_send_refused(a, &cmd->call, r.why);
    }
    a->running = NULL;
    app_conn_pop(&a->conn);
    a->moved = true;
}

static void dispatch(app *a)
{
    app_command *cmd = app_conn_head(&a->conn);
    if (!cmd) return;
    if (a->running) {
        continue_running(a, cmd);
        return;
    }
    app_result r = execute(a, cmd);
    switch (r.status) {
    case APP_WAIT: return;
    case APP_REFUSED: app_send_refused(a, &cmd->call, r.why); break;
    case APP_OK: break;
    }
    a->moved = true;
    if (a->running) continue_running(a, cmd);
    else app_conn_pop(&a->conn);
}

/* ---- the turn ------------------------------------------------------------ */

static void route(const work_msg *m, void *ud)
{
    app *a = ud;
    a->moved = true;
    if (a->log && journal_receive(a->log, m)) return;
    if (a->session == SESSION_RECOVERING) return;   /* what nobody else can have asked for */
    app_buffers_mail(a, m);
}

static void interest(app *a)
{
    unsigned want = app_conn_interest(&a->conn);
    if (want == a->conn_interest) return;
    int fd = os_stream_fd(&a->conn.stream);
    os_err err = OS_OK;
    if (want == 0) os_waitset_remove(&a->wait, fd);
    else if (a->conn_interest == 0) err = os_waitset_add(&a->wait, fd, want, TAG_CONN);
    else err = os_waitset_modify(&a->wait, fd, want, TAG_CONN);
    if (err == OS_OK) a->conn_interest = want;
    else app_fail(a, app_why(APP_ORIGIN_OS, (int)err));
}

/* (G) Between two attempts to get a journal back whose image the disk may
 * have lost: each may write a whole image. */
#define REPAIR_NS UINT64_C(5000000000)

static bool awaits_repair(const app *a)
{
    switch (journal_state(a->log)) {
    case JOURNAL_WRITEBACK_LOST:
    case JOURNAL_NAME_UNCERTAIN:
    case JOURNAL_PARENT_PENDING: return true;
    case JOURNAL_RECOVERING:
    case JOURNAL_HEALTHY:
    case JOURNAL_GAP: break;
    }
    return false;
}

/* A gap is repaired by writing the held frame again: once per turn, so that
 * a disk that keeps refusing costs one attempt per event, not a loop. The
 * other failures are attempted again by the clock. */
static void repair(app *a)
{
    if (!a->log) return;
    bool gap = journal_state(a->log) == JOURNAL_GAP, failed = true;
    if (!gap && !awaits_repair(a)) {
        a->repair_failed = false;
        return;
    }
    if (!gap && a->repair_failed && os_now_ns() < a->repair_at) return;
    switch (journal_reconcile(a->log)) {
    case JOURNAL_OK:
        a->moved = true;
        failed = false;
        break;
    case JOURNAL_WAIT:          /* a gap's frame is refused still, or an attempt runs */
        failed = gap;
        break;
    case JOURNAL_SOURCE:
    case JOURNAL_SUPERSEDED:
    case JOURNAL_DAMAGED:
    case JOURNAL_LIMIT:
    case JOURNAL_NOMEM:
    case JOURNAL_IO: break;
    }
    if (failed != a->repair_failed) a->moved = true;
    a->repair_failed = failed;
    if (failed) a->repair_at = os_now_ns() + REPAIR_NS;
}

/* A broken stream ends with its diagnosis on ID 0, after every command that
 * preceded it. */
static void end_of_input(app *a)
{
    if (a->conn.state == APP_CONN_OPEN || a->conn.state == APP_CONN_NONE || a->conn.count || a->session == SESSION_DRAINING) return;
    if (a->conn.ended_by != APP_ERR_NONE && app_conn_room(&a->conn, APP_REPLY_SMALL)) {
        app_reply r;
        app_diagnosis why = app_why(APP_ORIGIN_APP, (int)a->conn.ended_by);
        app_reply_begin(&r, 0, "REFUSED");
        app_reply_diagnosis(&r, &why);
        app_conn_reply(&a->conn, &(app_call){ 0 }, &r);
    }
    app_session_shutdown(a);
}

app_step_result app_step(app *a)
{
    ASSERT(a->turn == TURN_OUTSIDE);
    if (a->end.step != APP_STEP_MORE) return a->end;
    a->turn = TURN_INSIDE;
    a->moved = false;
    os_wait_event ev[8];
    size_t n = 0;
    (void)os_waitset_wait(&a->wait, 0, ev, sizeof ev / sizeof *ev, &n);
    bool mail = work_mailbox_pending(a->pool);
    for (size_t i = 0; i < n; i++) mail |= ev[i].tag == TAG_POOL;
    for (size_t i = 0; i < n; i++)
        if (ev[i].tag == TAG_IPC) app_alone_answer(a);

    if (app_conn_read(&a->conn)) a->moved = true;
    repair(a);
    dispatch(a);
    if (a->window) app_window_step(a->window);
    if (mail) (void)work_mailbox_drain(a->pool, route, a);
    if (a->log && journal_runnable(a->log)) {
        journal_service(a->log);
        a->moved = true;
    }
    app_save_controllers(a);
    app_buffers_service(a);
    app_save_service(a);
    app_session_service(a);
    end_of_input(a);
    if (app_conn_flush(&a->conn)) a->moved = true;
    interest(a);
    a->turn = TURN_OUTSIDE;
    return a->end;
}

/* A turn that changed nothing changes nothing when repeated: whatever is
 * still open then waits for a worker, the socket or a decision, and each of
 * those makes the wait set readable. */
bool app_work_pending(const app *a)
{
    if (a->end.step != APP_STEP_MORE) return false;
    return a->moved || work_mailbox_pending(a->pool) || (a->log && journal_runnable(a->log));
}

uint64_t app_next_deadline_ns(const app *a)
{
    uint64_t at = a->window ? app_window_deadline_ns(a->window) : OS_DEADLINE_NEVER;
    /* A broken journal takes no barrier; its repair has a time of its own.
     * A drain syncs everything itself. */
    if (a->session == SESSION_SERVING && a->barrier == BARRIER_DUE && a->barrier_at < at &&
        journal_state(a->log) == JOURNAL_HEALTHY)
        at = a->barrier_at;
    if (a->log && a->repair_failed && a->repair_at < at && awaits_repair(a)) at = a->repair_at;
    return at;
}

int app_wait_fd(const app *a) { return os_waitset_fd(&a->wait); }

/* ---- lifetime ------------------------------------------------------------ */

static void release(app *a)
{
    base_arena memory = a->memory;
    if (a->pool) work_pool_shutdown(a->pool);
    if (a->reserve) piece_reserve_destroy(a->reserve);
    if (a->entries.base) base_pool_free(&a->entries);
    if (a->files.base) base_pool_free(&a->files);
    if (a->counts.base) base_pool_free(&a->counts);
    app_alone_deaf(a);
    os_file_close(&a->lock);
    os_dir_close(&a->journal_dir);
    os_waitset_close(&a->wait);
    app_conn_close(&a->conn);
    base_arena_free(&memory);
}

app_result app_create(app **out, int command_fd, const char *journal_path)
{
    ASSERT(out != NULL && journal_path != NULL);
    /* (P) This struct, the pool, both connection buffers and one READ, each
     * padded by less than a cache line. */
    size_t size = sizeof(app) + sizeof(work_pool) + 2u * APP_CONN_BUFFER + APP_FRAME_MAX + 5u * 64u;
    base_arena memory = { 0 };
    if (base_arena_init(&memory, size) != 0) {
        os_stream s;
        if (command_fd >= 0) {
            (void)os_stream_adopt(&s, command_fd);
            os_stream_close(&s);
        }
        return app_refuse(APP_ORIGIN_OS, OS_E_NOMEM);
    }
    app *a = base_arena_alloc(&memory, sizeof *a, 64);
    work_pool *pool = base_arena_alloc(&memory, sizeof *pool, _Alignof(work_pool));
    /* Fresh reservations read as zero. */
    a->wait = (os_waitset)OS_WAITSET_INIT;
    a->journal_dir = (os_dir)OS_DIR_INIT;
    a->lock = (os_file)OS_FILE_INIT;
    a->memory = memory;
    a->generation = 1;
    os_err err = app_conn_init(&a->conn, &a->memory, command_fd);
    if (err == OS_OK && work_pool_init(pool, 1, 0) == 0) a->pool = pool;
    else if (err == OS_OK) err = OS_E_NOMEM;
    if (err == OS_OK && (piece_reserve_create(&a->reserve) != PIECE_OK ||
                         base_pool_init(&a->entries, sizeof(app_buffer), _Alignof(app_buffer),
                                        APP_BUFFERS_MAX) ||
                         base_pool_init(&a->files, sizeof(file), _Alignof(file), APP_BUFFERS_MAX) ||
                         base_pool_init(&a->counts, sizeof(app_count), _Alignof(app_count),
                                        APP_BUFFERS_MAX)))
        err = OS_E_NOMEM;
    if (err == OS_OK) err = os_waitset_init(&a->wait);
    if (err == OS_OK)
        err = os_waitset_add(&a->wait, os_wake_fd(work_pool_wake(a->pool)), OS_WAIT_IN, TAG_POOL);
    app_result r = err == OS_OK ? app_session_start(a, journal_path)
                                : app_refuse(APP_ORIGIN_OS, (int)err);
    if (r.status != APP_OK) {
        release(a);
        return r;
    }
    interest(a);
    a->moved = true;
    *out = a;
    return r;
}

void app_destroy(app *a)
{
    ASSERT(a->end.step == APP_STEP_DONE && !a->first && !a->log);
    release(a);
}
