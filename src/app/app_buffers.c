#include "app/private.h"

#include <string.h>

/* (G) Idle maintenance per eligible turn: the smallest positive work for the
 * first and the last, one full root-to-leaf walk for the middle one. */
#define RECLAIM_STEPS 1u
#define RESOLVE_VISITS (PIECE_MAX_HEIGHT + 1u)
#define UNDO_RECORDS 1u
/* ---- the index ----------------------------------------------------------- */

app_buffer *app_buffer_find(app *a, uint64_t owner)
{
    app_buffer *b = owner ? a->first : NULL;
    while (b && b->owner != owner) b = b->next;
    return b;
}

static app_buffer *entry_new(app *a)
{
    app_buffer *b = base_pool_get(&a->entries);
    if (!b) return NULL;
    memset(b, 0, sizeof *b);
    b->a = a;
    b->prev = a->last;
    if (a->last) a->last->next = b;
    else a->first = b;
    a->last = b;
    return b;
}

static void entry_remove(app_buffer *b)
{
    app *a = b->a;
    if (b->prev) b->prev->next = b->next;
    else a->first = b->next;
    if (b->next) b->next->prev = b->prev;
    else a->last = b->prev;
    if (a->maintain_next == b) a->maintain_next = b->next;
    ASSERT(a->active != b);
    base_pool_put(&a->entries, b);
    a->moved = true;
}

static void activate(app *a, app_buffer *b)
{
    a->active = b;
    a->active_state = b ? ACTIVE_BUFFER : ACTIVE_NONE;
    if (b) b->maintain_due = true;
}

app_result app_buffers_select(app *a, uint64_t owner)
{
    app_buffer *b = app_buffer_find(a, owner);
    if (!b || b->state != BUF_LIVE) return app_refuse_app(APP_ERR_NO_OWNER);
    activate(a, b);
    return app_ok();
}

/* ---- counting a mapped original ------------------------------------------ */

typedef struct count_mail { app_count *count; uint64_t through; } count_mail;

/* One chunk per message, the smallest result that can be adopted alone. A
 * refused publish parks the job on its mailbox and repeats only the message. */
static void count_run(work_ctx *w)
{
    app_count *c = w->arg;
    if (work_should_stop(w)) return;
    uint64_t k = c->done;
    if (!piece_lines_count(&c->backing, k, &c->counts[k], 1)) return;
    work_msg m = { .kind = APP_COUNT_MAIL, .generation = c->generation };
    count_mail mail = { c, k + 1u };
    memcpy(m.data, &mail, sizeof mail);
    bool sent = work_publish(w, &m);
    if (sent) c->done = k + 1u;
    if (!sent || c->done < c->chunks) (void)work_continue(w);
}

static void count_free(app *a, app_count *c)
{
    c->backing.release(c->backing.ctx);
    if (c->storage.base) base_arena_free(&c->storage);
    base_pool_put(&a->counts, c);
}

/* Retried on the next progress when the pool or base refuses. */
static void count_start(app_buffer *b)
{
    app *a = b->a;
    const piece_backing *backing = piece_view_backing(piece_tree_view(b->tree));
    app_count *c = base_pool_get(&a->counts);
    if (!c) return;
    memset(c, 0, sizeof *c);
    c->generation = a->generation++;
    c->backing = *backing;
    c->backing.acquire(c->backing.ctx);
    c->chunks = (backing->len + PIECE_CHUNK - 1u) / PIECE_CHUNK;
    if (base_arena_init(&c->storage, (size_t)c->chunks * sizeof *c->counts) == 0) {
        c->counts = base_arena_alloc(&c->storage, (size_t)c->chunks * sizeof *c->counts,
                                     _Alignof(uint32_t));
        c->handle = work_submit(a->pool, (work_job){ .fn = count_run, .arg = c,
                                                     .generation = c->generation, .cls = WORK_BULK });
    }
    if (!c->handle.epoch) {
        count_free(a, c);
        return;
    }
    b->count = c;
    b->counting = COUNT_RUNNING;
    a->moved = true;
}

/* The job may still run: its inputs stay until it is physically finished. */
static void count_retire(app_buffer *b, count_state to)
{
    app_count *c = b->count;
    b->count = NULL;
    b->counting = to;
    if (!c) return;
    work_cancel(b->a->pool, c->handle);
    c->next = b->a->retiring;
    b->a->retiring = c;
}

static void counts_sweep(app *a)
{
    for (app_count **at = &a->retiring; *at;) {
        app_count *c = *at;
        if (!work_handle_finished(a->pool, c->handle)) {
            at = &c->next;
            continue;
        }
        *at = c->next;
        count_free(a, c);
        a->moved = true;
    }
}

static void count_adopt(app_buffer *b)
{
    if (b->counting == COUNT_DUE) count_start(b);
    app_count *c = b->count;
    if (!c || c->adopted == c->through || !b->edit) return;
    size_t n = (size_t)(c->through - c->adopted);
    /* A tainted batch is dropped; the file owner's check decides the rest. */
    if (!piece_lines_adopt(b->tree, c->backing.fault, c->adopted, &c->counts[c->adopted], n)) {
        count_retire(b, COUNT_NONE);
        return;
    }
    c->adopted = c->through;
    b->maintain_due = true;
    b->a->moved = true;
    if (c->adopted == c->chunks) count_retire(b, COUNT_ADOPTED);
}

/* ---- maintenance --------------------------------------------------------- */

static void maintain(app *a)
{
    app_buffer *b = a->maintain_next ? a->maintain_next : a->first;
    for (app_buffer *start = b; b; ) {
        if (b->maintain_due && b->edit) break;
        b = b->next ? b->next : a->first;
        if (b == start) return;
    }
    if (!b) return;
    a->maintain_next = b->next;
    /* A refusal waits for capacity: the next edit or activation asks again. */
    (void)edit_maintain(b->edit, RECLAIM_STEPS, RESOLVE_VISITS, UNDO_RECORDS, &b->maintain_due);
    b->rank_serial++;
    a->moved = true;
}

/* ---- editing ------------------------------------------------------------- */

/* Everything that follows a changed text, in the call that changed it. */
static void publish(app_buffer *b, const edit_change *c)
{
    edit_boundary at = edit_read(b->edit);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    edit_selection_state s = at.selection;
    s.active.cursor = app_caret_snap(v, s.active.cursor);
    s.active.anchor = app_caret_snap(v, s.active.anchor);
    edit_result r = edit_select(b->edit, s);
    ASSERT(r == EDIT_OK);
    b->maintain_due = true;
    b->a->moved = true;
    if (b->a->window) app_window_change(b->a->window, b, c);
}

static app_result edited(app_buffer *b, edit_result r, const edit_change *c)
{
    if (r != EDIT_OK) return app_refuse(APP_ORIGIN_EDIT, (int)r);
    if (c->revision) publish(b, c);
    return app_ok();
}

static app_result replaced(app_buffer *b, edit_kind kind, edit_splice s, uint64_t receipt_ns)
{
    edit_change c;
    edit_result r = edit_replace(b->edit, kind, s, receipt_ns, &c);
    return edited(b, r, &c);
}

app_result app_buffers_type(app_buffer *b, const unsigned char *bytes, size_t n, uint64_t receipt_ns)
{
    edit_selection at = edit_read(b->edit).selection.active;
    uint64_t c = at.cursor, d = at.anchor;
    return replaced(b, EDIT_TYPE, (edit_splice){ .off = c < d ? c : d, .remove = c < d ? d - c : c - d,
                                                 .bytes = bytes, .length = n }, receipt_ns);
}

app_result app_buffers_delete(app_buffer *b, uint64_t off, uint64_t len, uint64_t receipt_ns)
{
    return replaced(b, EDIT_DELETE_FORWARD, (edit_splice){ .off = off, .remove = len }, receipt_ns);
}

app_result app_buffers_backspace(app_buffer *b, uint64_t off, uint64_t len, uint64_t receipt_ns)
{
    return replaced(b, EDIT_BACKSPACE, (edit_splice){ .off = off, .remove = len }, receipt_ns);
}

app_result app_buffers_splice(app_buffer *b, const edit_splice *s, edit_selection after)
{
    edit_change c;
    edit_result r = edit_apply_plan(b->edit, s, 1, after, &c);
    return edited(b, r, &c);
}

app_result app_buffers_replace(app_buffer *b, uint64_t off, uint64_t len,
                               const unsigned char *bytes, size_t n)
{
    edit_splice s = { .off = off, .remove = len, .bytes = bytes, .length = n };
    if (off > UINT64_MAX - n) return app_refuse(APP_ORIGIN_EDIT, EDIT_RANGE);
    return app_buffers_splice(b, &s, (edit_selection){ off + n, off + n });
}

app_result app_buffers_replay(app_buffer *b, undo_replay_direction direction)
{
    edit_change c;
    edit_result r = edit_replay(b->edit, direction, &c);
    return edited(b, r, &c);
}

app_result app_buffers_caret(app_buffer *b, uint64_t cursor, uint64_t anchor)
{
    edit_boundary at = edit_read(b->edit);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    if (cursor > piece_length(v) || anchor > piece_length(v)) return app_refuse_app(APP_ERR_RANGE);
    edit_selection_state s = at.selection;
    s.active = (edit_selection){ app_caret_snap(v, cursor), app_caret_snap(v, anchor) };
    edit_result r = edit_select(b->edit, s);
    ASSERT(r == EDIT_OK);
    return app_ok();
}

/* ---- opening ------------------------------------------------------------- */

static void open_fail(app_buffer *b, app_diagnosis why)
{
    app *a = b->a;
    b->state = BUF_FAILED;
    app_send_refused(a, &b->call, why);
    if (a->active == b) {
        a->active = NULL;
        a->active_state = ACTIVE_OPEN_FAILED;
        a->active_why = why;
    }
    a->moved = true;
}

void app_buffers_abandon_opens(app *a, app_diagnosis why)
{
    for (app_buffer *b = a->first; b; b = b->next)
        if (b->state == BUF_OPENING) open_fail(b, why);
}

static void acquire(app_buffer *b)
{
    app *a = b->a;
    file *f = base_pool_get(&a->files);
    if (!f) return;
    memset(f, 0, sizeof *f);
    b->acquiring = f;
    file_open_opts opts = { .generation = a->generation++ };
    int err = file_open_begin(f, a->pool, b->open_path, &opts);
    if (err == FILE_ERR_POOL) {
        /* Capacity comes back with the pool's next finished job. */
        file_close_begin(f);
        file_close_finish(f);
        base_pool_put(&a->files, f);
        b->acquiring = NULL;
    } else if (err != FILE_OK) {
        app_diagnosis why = app_why(APP_ORIGIN_FILE, err);
        why.native = (int)file_os_err(f);
        open_fail(b, why);
    }
}

/* The editor over b->tree, or why there is none. */
static app_diagnosis go_live(app_buffer *b)
{
    edit_result r = edit_create(&b->edit, b->tree, undo_default_cap_bytes(), file_backing_validate);
    if (r != EDIT_OK) return app_why(APP_ORIGIN_EDIT, (int)r);
    b->owner = ++b->a->owners;
    b->saved_id = edit_read(b->edit).content_id;
    b->rank_serial = 1;
    b->maintain_due = true;
    b->counting = piece_view_backing(piece_tree_view(b->tree)) ? COUNT_DUE : COUNT_NONE;
    b->state = BUF_LIVE;
    b->a->moved = true;
    return app_why(APP_ORIGIN_NONE, 0);
}

app_result app_buffers_open(app *a, const char *path)
{
    size_t n = strlen(path);
    app_buffer *b = entry_new(a);
    if (!b) return app_refuse_app(APP_ERR_CAPACITY);
    ASSERT(n < sizeof b->open_path);
    memcpy(b->open_path, path, n + 1u);
    activate(a, b);
    return app_ok();
}

app_result app_buffers_new(app *a)
{
    app_buffer *b = entry_new(a);
    if (!b) return app_refuse_app(APP_ERR_CAPACITY);
    app_diagnosis why = app_why(APP_ORIGIN_EDIT, EDIT_NOMEM);
    if (piece_open_copy(a->reserve, NULL, 0, &b->tree) == PIECE_OK) why = go_live(b);
    if (why.origin != APP_ORIGIN_NONE) {
        (void)app_buffer_release(b);    /* no file holds it */
        return (app_result){ APP_REFUSED, why };
    }
    activate(a, b);
    return app_ok();
}

app_result app_buffers_open_absent(app *a, const char *path)
{
    /* The worker has just looked the name up, so its directory answers. */
    char dir[OS_PATH_MAX], full[OS_PATH_MAX];
    const char *slash = strrchr(path, '/'), *leaf = slash ? slash + 1 : path;
    size_t n = (size_t)(leaf - path), k = strlen(leaf);
    if (!k || n >= sizeof dir) return app_refuse(APP_ORIGIN_FILE, FILE_ERR_IO);
    memcpy(dir, path, n);
    if (!n) dir[n++] = '.';
    dir[n] = 0;
    os_err err = os_path_canonical(dir, full, sizeof full);
    if (err == OS_E_NOENT) {    /* no directory yet: the name as given, made absolute */
        err = os_path_is_absolute(dir) ? OS_OK : os_cwd(full, sizeof full);
        size_t from = err == OS_OK && !os_path_is_absolute(dir) ? strlen(full) : 0;
        if (from + n + 2u > sizeof full) err = OS_E_NAMETOOLONG;
        if (err == OS_OK) {
            if (from) full[from++] = '/';
            memcpy(full + from, dir, n + 1u);
        }
    }
    n = err == OS_OK ? strlen(full) : 0;
    if (err == OS_OK && n + k + 2u > sizeof full) err = OS_E_NAMETOOLONG;
    if (err == OS_OK) {
        if (full[n - 1u] != '/') full[n++] = '/';
        memcpy(full + n, leaf, k + 1u);
        file_expectation is;
        if (file_expectation_observe_path(full, &is, &err) == FILE_OK && is.presence == FILE_PRESENT)
            err = OS_E_NOENT;
    }
    app_diagnosis why = app_why(APP_ORIGIN_FILE, FILE_ERR_IO);
    why.native = (int)err;
    if (err != OS_OK) return (app_result){ APP_REFUSED, why };
    app_result r = app_buffers_new(a);
    if (r.status != APP_OK) return r;
    memcpy(a->active->binding.path, full, n + k + 1u);
    a->active->binding.expectation = (file_expectation){ .presence = FILE_ABSENT };
    return r;
}

/* An entry that already stands for the same file: by name, or by inode for
 * another name of it. */
static app_buffer *open_twin(const app_buffer *b, const char *path, const file_expectation *is)
{
    for (app_buffer *e = b->a->first; e; e = e->next) {
        if (e == b || !e->binding.path[0]) continue;
        if (e->state == BUF_FAILED) continue;
        if (strcmp(e->binding.path, path) == 0) return e;
        if (is->presence == FILE_PRESENT && e->binding.expectation.presence == FILE_PRESENT &&
            os_identity_equal(&is->stat.id, &e->binding.expectation.stat.id)) return e;
    }
    return NULL;
}

static bool file_retire(app_buffer *b)
{
    file *f = b->acquiring;
    if (!f) return true;
    file_close_begin(f);
    if (!file_close_ready(f)) return false;
    file_close_finish(f);
    base_pool_put(&b->a->files, f);
    b->acquiring = NULL;
    b->a->moved = true;
    return true;
}

static void open_adopt(app_buffer *b)
{
    app *a = b->a;
    file *f = b->acquiring;
    const file_expectation *is = file_baseline(f);
    app_buffer *twin = open_twin(b, file_path(f), is);
    if (twin) {
        if (twin->state != BUF_LIVE) return;    /* until it is gone */
        if (a->active == b) activate(a, twin);
        app_send_owner(a, &b->call, "OPENED", twin->owner);
        b->state = BUF_FAILED;
        a->moved = true;
        return;
    }
    size_t n = strlen(file_path(f));
    memcpy(b->binding.path, file_path(f), n + 1u);
    b->binding.expectation = *is;
    int err = file_open_tree(f, a->reserve, &b->tree);
    if (err == FILE_OK) err = file_source_acquire(f, &b->source);
    app_diagnosis why = app_why(APP_ORIGIN_FILE, err);
    why.native = (int)file_os_err(f);
    if (err == FILE_OK) why = go_live(b);
    if (why.origin != APP_ORIGIN_NONE) open_fail(b, why);
    else app_send_owner(a, &b->call, "OPENED", b->owner);
}

/* ---- closing ------------------------------------------------------------- */

static bool stays(const app_buffer *b)
{
    switch (b->state) {
    case BUF_OPENING:
    case BUF_LIVE: return true;
    case BUF_CLOSING:
    case BUF_FAILED: break;
    }
    return false;
}

void app_buffers_close(app_buffer *b)
{
    /* The active owner is decided here: the next open neighbour in session
     * order, else the previous one. */
    ASSERT(b->state == BUF_LIVE);
    b->state = BUF_CLOSING;
    app_buffer *to = b->next;
    while (to && !stays(to)) to = to->next;
    if (!to) to = b->prev;
    while (to && !stays(to)) to = to->prev;
    activate(b->a, to);
}

bool app_buffer_release(app_buffer *b)
{
    app *a = b->a;
    ASSERT(a->saving.b != b);
    if (a->active == b) activate(a, NULL);
    if (!file_retire(b)) return false;
    count_retire(b, COUNT_NONE);
    if (b->edit) edit_destroy(b->edit);
    else if (b->tree) piece_close(b->tree);
    if (b->source) file_source_release(b->source);
    app_send_owner(a, &b->call, "CLOSED", b->owner);
    entry_remove(b);
    return true;
}

/* ---- the turn ------------------------------------------------------------ */

void app_buffers_mail(app *a, const work_msg *m)
{
    if (m->kind == APP_COUNT_MAIL) {
        count_mail mail;
        memcpy(&mail, m->data, sizeof mail);
        /* The pool drops mail of cancelled jobs, so the count is live. */
        mail.count->through = mail.through;
        return;
    }
    for (app_buffer *b = a->first; b; b = b->next) {
        file_msg got;
        if (!b->acquiring || b->state != BUF_OPENING || file_msg_decode(m, &got) != 0 ||
            got.f != b->acquiring) continue;
        if (got.kind == FILE_MSG_OPEN_FAILED) {
            app_diagnosis why = app_why(APP_ORIGIN_FILE, got.status);
            why.native = got.oserr;
            open_fail(b, why);
        }
        return;
    }
}

void app_buffers_service(app *a)
{
    counts_sweep(a);
    for (app_buffer *b = a->first, *next; b; b = next) {
        next = b->next;
        count_adopt(b);
        switch (b->state) {
        case BUF_OPENING:
            if (!b->acquiring) acquire(b);
            else if (file_open_ready(b->acquiring)) open_adopt(b);
            break;
        case BUF_LIVE: (void)file_retire(b); break;
        case BUF_CLOSING:
            if (a->saving.b != b) (void)app_buffer_release(b);
            break;
        case BUF_FAILED: (void)app_buffer_release(b); break;
        }
    }
    maintain(a);
}
