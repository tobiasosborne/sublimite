#include "app/private.h"

#include <string.h>

/* (G) Idle maintenance per eligible turn: the smallest positive work for the
 * first and the last, one full root-to-leaf walk for the middle one. */
#define RECLAIM_STEPS 1u
#define RESOLVE_VISITS (PIECE_MAX_HEIGHT + 1u)
#define UNDO_RECORDS 1u
/* (G) A slice of replay per turn, the pool's own between-callback budget. */
#define REPLAY_SLICE_NS WORK_DRAIN_BUDGET_NS

/* ---- the index ----------------------------------------------------------- */

app_buffer *app_buffer_find(app *a, uint64_t owner)
{
    app_buffer *b = owner ? a->first : NULL;
    while (b && b->owner != owner) b = b->next;
    return b;
}

app_buffer *app_buffer_new(app *a)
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

void app_buffer_remove(app_buffer *b)
{
    app *a = b->a;
    if (b->prev) b->prev->next = b->next;
    else a->first = b->next;
    if (b->next) b->next->prev = b->prev;
    else a->last = b->prev;
    if (a->maintain_next == b) a->maintain_next = b->next;
    ASSERT(a->active != b && a->running != b);
    base_pool_put(&a->entries, b);
    a->moved = true;
}

bool app_buffer_draft(const app_buffer *b)
{
    return b->state == BUF_OPENING && b->open == OPEN_DRAFT;
}

bool app_buffer_unsaved(const app_buffer *b)
{
    edit_boundary at;
    if (!b->edit) return false;
    return app_buffer_editing(b) || (edit_read(b->edit, &at), at.content_id != b->saved_id);
}

bool app_buffer_needs_image(const app_buffer *b)
{
    edit_boundary at;
    if (b->discarded) return false;
    switch (b->state) {
    case BUF_CLOSING: return false;
    case BUF_OPENING: return b->kept;
    case BUF_LIVE: break;
    }
    if (!app_buffer_unsaved(b)) return false;
    /* An empty text without a file is nothing, unless a change of it is held. */
    return b->binding.path[0] || app_buffer_editing(b) ||
           (edit_read(b->edit, &at), piece_length(piece_snapshot_view(at.snapshot)) != 0);
}

/* An open that can still end well, or a text to be kept. */
static bool open_stands(const app_buffer *b)
{
    switch (b->open) {
    case OPEN_FAILED: return false;
    case OPEN_ACQUIRE: case OPEN_REGISTER: case OPEN_DECLARE: case OPEN_BASE: case OPEN_TARGET:
    case OPEN_LISTED: case OPEN_SETTLE: case OPEN_COMPARE: case OPEN_DRAFT: break;
    }
    return true;
}

bool app_buffer_member(const app_buffer *b)
{
    if (b->omitted) return false;
    switch (b->state) {
    case BUF_LIVE: return true;
    case BUF_CLOSING: return b->close == CLOSE_SETTLE;
    case BUF_OPENING: break;
    }
    switch (b->open) {
    case OPEN_LISTED:
    case OPEN_SETTLE:
    case OPEN_COMPARE:
    case OPEN_DRAFT: return true;
    case OPEN_ACQUIRE:
    case OPEN_REGISTER:
    case OPEN_DECLARE:
    case OPEN_BASE:
    case OPEN_TARGET: return b->was != 0;
    case OPEN_FAILED: break;
    }
    return false;
}

static void activate(app *a, app_buffer *b)
{
    if (a->active_state == ACTIVE_BUFFER && a->active != b && a->active->edit)
        app_view_record(a->active);
    a->active = b;
    a->active_state = b ? ACTIVE_BUFFER : ACTIVE_NONE;
    if (b) b->maintain_due = true;
}

/* The nearest text to the other side of b, or NULL. */
static app_buffer *neighbour(const app_buffer *b)
{
    app_buffer *to = b->next;
    while (to && (to->state == BUF_CLOSING || app_buffer_draft(to))) to = to->next;
    if (!to) to = b->prev;
    while (to && (to->state == BUF_CLOSING || app_buffer_draft(to))) to = to->prev;
    return to;
}

app_result app_buffers_select(app *a, uint64_t owner)
{
    app_buffer *b = app_buffer_find(a, owner);
    if (!b || !app_buffer_member(b)) return app_refuse_app(APP_ERR_NO_OWNER);
    activate(a, b);
    app_tabs_change(a);
    return app_ok();
}

static bool reachable(const app_buffer *b) { return b->state == BUF_LIVE || app_buffer_draft(b); }

/* An open needs records. While the journal takes none, a text or else a draft
 * that is there stands in for the file; that one opens later, behind it. */
static void stand_in(app *a)
{
    if (a->session != SESSION_SERVING || !app_journal_down(a) || a->active_state != ACTIVE_BUFFER ||
        reachable(a->active)) return;
    app_buffer *b = a->first;
    while (b && b->state != BUF_LIVE) b = b->next;
    if (!b)
        for (b = a->first; b && !app_buffer_draft(b);) b = b->next;
    if (b) activate(a, b);
}

bool app_buffers_turn(app *a, bool back)
{
    app_buffer *from = a->active ? a->active : a->first, *b = from;
    if (!b) return false;
    do {
        b = back ? b->prev ? b->prev : a->last : b->next ? b->next : a->first;
    } while (b != from && !reachable(b));
    if (b == from) return false;
    activate(a, b);
    app_tabs_change(a);
    return true;
}

app_places app_buffers_places(const app *a)
{
    app_places p = { 0 };
    for (const app_buffer *b = a->first; b; b = b->next) {
        if (!reachable(b)) continue;
        p.count++;
        if (b == a->active) p.at = p.count;
        p.drafts += b->state != BUF_LIVE;
        p.unsaved += b->state == BUF_LIVE && app_buffer_needs_image(b);
    }
    return p;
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

/* Only at an idle boundary of the tree the counts were made for. */
static void count_adopt(app_buffer *b)
{
    if (b->counting == COUNT_DUE) count_start(b);
    app_count *c = b->count;
    if (!c || c->adopted == c->through || !b->edit || app_buffer_editing(b)) return;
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
        if (b->maintain_due && b->edit && !app_buffer_editing(b)) break;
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

bool app_buffer_editing(const app_buffer *b)
{
    edit_boundary at;
    if (!b->edit) return false;
    switch (edit_read(b->edit, &at)) {
    case EDIT_IDLE:
    case EDIT_READY: return false;
    case EDIT_OPEN:
    case EDIT_REPLAYING:
    case EDIT_FINAL_PENDING: break;
    }
    return true;
}

/* Everything that follows a published revision, in the decision that
 * publishes it. */
static void publish(app_buffer *b)
{
    edit_change change;
    if (!edit_take_change(b->edit, &change)) return;
    edit_boundary at;
    edit_read(b->edit, &at);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    edit_selection_state s = at.selection;
    s.active.cursor = app_caret_snap(v, s.active.cursor);
    s.active.anchor = app_caret_snap(v, s.active.anchor);
    edit_result r = edit_select(b->edit, s);
    ASSERT(r == EDIT_OK);
    if (b->ctl) savectl_content_identity(b->ctl, at.content_id);
    b->maintain_due = true;
    b->a->moved = true;
    app_session_text(b->a);
    if (b->a->window) app_window_change(b->a->window, b, &change);
}

static app_result edited(app_buffer *b, edit_result r)
{
    switch (r) {
    case EDIT_OK: publish(b); return app_ok();
    case EDIT_MORE: return app_ok();
    case EDIT_WAIT: return app_wait();
    case EDIT_SUSPENDED: {
        if (app_buffer_editing(b)) return app_ok();
        /* Not begun, because a record is torn: the next turn completes it, or
         * the text is refused and stays as it is. */
        if (journal_state(b->a->log) == JOURNAL_GAP && !app_journal_down(b->a)) return app_wait();
        app_diagnosis why = app_journal_why(b->a);
        return (app_result){ APP_REFUSED, why };
    }
    case EDIT_NOMEM:
    case EDIT_RANGE:
    case EDIT_LIMIT:
    case EDIT_CONFLICT: break;
    }
    return app_refuse(APP_ORIGIN_EDIT, (int)r);
}

app_result app_buffers_type(app_buffer *b, const unsigned char *bytes, size_t n, uint64_t receipt_ns)
{
    edit_boundary at;
    edit_read(b->edit, &at);
    uint64_t c = at.selection.active.cursor, d = at.selection.active.anchor;
    edit_splice s = { .off = c < d ? c : d, .remove = c < d ? d - c : c - d, .bytes = bytes,
                      .length = n };
    return edited(b, edit_replace(b->edit, EDIT_TYPE, s, receipt_ns));
}

app_result app_buffers_delete(app_buffer *b, uint64_t off, uint64_t len, uint64_t receipt_ns)
{
    edit_splice s = { .off = off, .remove = len };
    return edited(b, edit_replace(b->edit, EDIT_DELETE_FORWARD, s, receipt_ns));
}

app_result app_buffers_backspace(app_buffer *b, uint64_t off, uint64_t len, uint64_t receipt_ns)
{
    edit_splice s = { .off = off, .remove = len };
    return edited(b, edit_replace(b->edit, EDIT_BACKSPACE, s, receipt_ns));
}

app_result app_buffers_splice(app_buffer *b, const edit_splice *s, edit_selection after)
{
    return edited(b, edit_apply_plan(b->edit, s, 1, after));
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
    return edited(b, edit_replay(b->edit, direction, os_now_ns() + REPLAY_SLICE_NS));
}

app_result app_buffer_continue(app_buffer *b)
{
    return edited(b, edit_continue(b->edit, os_now_ns() + REPLAY_SLICE_NS));
}

app_result app_buffers_caret(app_buffer *b, uint64_t cursor, uint64_t anchor)
{
    edit_boundary at;
    edit_read(b->edit, &at);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    if (cursor > piece_length(v) || anchor > piece_length(v)) return app_refuse_app(APP_ERR_RANGE);
    edit_selection_state s = at.selection;
    s.active = (edit_selection){ app_caret_snap(v, cursor), app_caret_snap(v, anchor) };
    return edited(b, edit_select(b->edit, s));
}

/* ---- opening ------------------------------------------------------------- */

static void open_fail(app_buffer *b, app_diagnosis why)
{
    app *a = b->a;
    b->why = why;
    b->open = OPEN_FAILED;
    app_send_refused(a, &b->call, why);
    if (a->active == b && (b->was || b->handed || b->unasked) && neighbour(b)) {
        activate(a, neighbour(b));      /* the text shown before is still there */
    } else if (a->active == b) {
        a->active = NULL;
        a->active_state = ACTIVE_OPEN_FAILED;
        a->active_why = why;
    }
    a->moved = true;
}

void app_buffers_abandon_opens(app *a, app_diagnosis why)
{
    for (app_buffer *b = a->first; b; b = b->next)
        if (b->state == BUF_OPENING && !b->kept && open_stands(b)) open_fail(b, why);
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

app_result app_buffers_open(app *a, const char *path)
{
    app_buffer *b = app_buffer_new(a);
    if (!b) return app_refuse_app(APP_ERR_CAPACITY);
    b->state = BUF_OPENING;
    b->found_id = b->saved_id = APP_FIRST_ID;
    if (path) {
        size_t n = strlen(path);
        ASSERT(n < sizeof b->open_path);
        memcpy(b->open_path, path, n + 1u);
        b->open = OPEN_ACQUIRE;
    } else {
        if (piece_open_copy(a->reserve, NULL, 0, &b->tree) != PIECE_OK) {
            app_buffer_remove(b);
            return app_refuse(APP_ORIGIN_EDIT, EDIT_NOMEM);
        }
        b->open = OPEN_REGISTER;
    }
    activate(a, b);
    return app_ok();
}

app_result app_buffers_hand(app *a, const char *path)
{
    app_buffer *front = a->active;
    app_result r = app_buffers_open(a, path);
    if (r.status != APP_OK) return r;
    a->active->handed = true;
    if (front && reachable(front)) activate(a, front);
    return r;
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
    app_result r = app_buffers_open(a, NULL);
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
        if (e == b || e->beside || !e->binding.path[0]) continue;
        if (e->state == BUF_OPENING && (!open_stands(e) || e->open == OPEN_DRAFT)) continue;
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

/* f to the place just before b in session order. */
static void put_before(app_buffer *f, app_buffer *b)
{
    app *a = b->a;
    if (f->prev) f->prev->next = f->next;
    else a->first = f->next;
    if (f->next) f->next->prev = f->prev;
    else a->last = f->prev;
    f->prev = b->prev;
    f->next = b;
    if (b->prev) b->prev->next = f;
    else a->first = f;
    b->prev = f;
}

static void open_adopt(app_buffer *b)
{
    app *a = b->a;
    file *f = b->acquiring;
    const file_expectation *is = file_baseline(f);
    app_buffer *twin = open_twin(b, file_path(f), is);
    if (twin) {
        if (twin->state != BUF_LIVE) return;   /* it settles by itself */
        if (a->tabs_call_count == APP_FIFO_CAP) return;
        if (a->active == b || b->handed) activate(a, twin);
        b->handed = false;
        if (b->unasked) put_before(twin, b);    /* it stands for the file there */
        app_tabs_promise(a, &b->call, "OPENED", twin->owner, app_tabs_change(a));
        b->open = OPEN_FAILED;
        a->moved = true;
        return;
    }
    size_t n = strlen(file_path(f));
    memcpy(b->binding.path, file_path(f), n + 1u);
    b->binding.expectation = *is;
    int err = file_open_tree(f, a->reserve, &b->tree);
    if (err == FILE_OK) err = file_source_acquire(f, &b->source);
    if (err != FILE_OK) {
        app_diagnosis why = app_why(APP_ORIGIN_FILE, err);
        why.native = (int)file_os_err(f);
        open_fail(b, why);
        return;
    }
    for (app_buffer *e = a->first; e; e = e->next)
        if (e->beside && strcmp(e->binding.path, b->binding.path) == 0) {
            put_before(b, e);       /* before it can be seen, so that it says so */
            break;
        }
    b->open = OPEN_REGISTER;
    a->moved = true;
}

void app_identity_of(const os_stat *st, journal_wire_identity *out)
{
    *out = (journal_wire_identity){ .volume = st->id.volume, .index_low = st->id.index[0],
                                    .index_high = st->id.index[1], .size = st->size,
                                    .mtime_ns = st->mtime_ns, .ctime_ns = st->ctime_ns };
}

/* The declaration of the bytes just acquired, witnessed by their first
 * block. */
static journal_err declare(app_buffer *b)
{
    uint8_t first[JOURNAL_PREFIX_BYTES];
    const piece_view *v = piece_tree_view(b->tree);
    journal_generation g = { .location = (const uint8_t *)b->binding.path,
                             .location_len = strlen(b->binding.path) };
    app_identity_of(&b->binding.expectation.stat, &g.identity);
    uint64_t n = piece_length(v) < sizeof first ? piece_length(v) : sizeof first;
    piece_iter it;
    piece_iter_init(&it, v, 0);
    while (g.prefix_len < n) {
        const uint8_t *p;
        size_t k = piece_iter_next(&it, &p);
        if (k > n - g.prefix_len) k = (size_t)n - g.prefix_len;
        memcpy(first + g.prefix_len, p, k);
        g.prefix_len += (uint32_t)k;
    }
    const piece_backing *mapped = piece_view_backing(v);
    if (mapped && !file_backing_validate(NULL, mapped)) return JOURNAL_SOURCE;
    g.prefix_crc32c = journal_crc32c(first, g.prefix_len);
    return journal_source_key(b->a->log, &g, &b->origin, &b->effect);
}

/* The editor over b->tree. */
static app_diagnosis construct(app_buffer *b)
{
    app *a = b->a;
    bool mapped = piece_view_backing(piece_tree_view(b->tree)) != NULL;
    edit_options eo = { .tree = b->tree, .journal = a->log, .buffer_id = b->owner,
                        .history_cap_bytes = undo_default_cap_bytes(),
                        .validate = file_backing_validate, .current_id = b->found_id,
                        .saved_id = b->saved_id, .original_generation = mapped ? b->key : 0 };
    edit_result r = edit_create(&b->edit, &eo);
    if (r != EDIT_OK) return app_why(APP_ORIGIN_EDIT, (int)r);
    b->rank_serial = 1;
    b->maintain_due = true;
    b->counting = mapped ? COUNT_DUE : COUNT_NONE;
    b->leans = !b->beside && b->binding.path[0] && b->binding.expectation.presence == FILE_PRESENT;
    if (!b->ctl) (void)app_save_attach(b);  /* a refusal is told by the save, which asks again */
    edit_boundary at;
    edit_read(b->edit, &at);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    uint64_t n = piece_length(v);
    edit_selection *s = &b->view_due;
    at.selection.active = (edit_selection){ app_caret_snap(v, s->cursor < n ? s->cursor : n),
                                            app_caret_snap(v, s->anchor < n ? s->anchor : n) };
    r = edit_select(b->edit, at.selection);
    ASSERT(r == EDIT_OK);
    b->view = at.selection.active;
    return app_why(APP_ORIGIN_NONE, 0);
}

/* The new edit comes first, so that a refusal leaves everything as it was.
 * Its ID is above every one that a save can still name. */
app_diagnosis app_buffer_empty(app_buffer *b)
{
    app *a = b->a;
    edit_boundary at;
    piece_tree *tree = NULL;
    edit_buffer *edit = NULL;
    edit_read(b->edit, &at);
    uint64_t id = at.content_id > b->saved_id ? at.content_id : b->saved_id;
    if (piece_open_copy(a->reserve, NULL, 0, &tree) != PIECE_OK) return app_why(APP_ORIGIN_EDIT, EDIT_NOMEM);
    edit_options eo = { .tree = tree, .journal = a->log, .buffer_id = b->owner,
                        .history_cap_bytes = undo_default_cap_bytes(),
                        .validate = file_backing_validate, .current_id = id + 1u };
    edit_result r = edit_create(&edit, &eo);
    if (r != EDIT_OK) {
        piece_close(tree);
        return app_why(APP_ORIGIN_EDIT, (int)r);
    }
    if (b->marked) edit_save_boundary(b->edit, EDIT_SAVE_RELEASED);
    b->marked = false;
    count_retire(b, COUNT_NONE);
    edit_destroy(b->edit);
    b->edit = edit;
    b->tree = tree;
    savectl_content_identity(b->ctl, id + 1u);
    return app_why(APP_ORIGIN_NONE, 0);
}

/* The step's record is visible: go on, or fail with its diagnosis. */
static bool open_step_done(app_buffer *b)
{
    journal_result got;
    switch (app_effect_poll(b->a, &b->effect, &got)) {
    case EFFECT_NONE:
    case EFFECT_DONE: return true;
    case EFFECT_PENDING: return false;
    case EFFECT_FAILED: break;
    }
    app_diagnosis why = app_why(APP_ORIGIN_JOURNAL, (int)got.status);
    why.native = got.native_error;
    open_fail(b, why);
    return false;
}

static void open_record(app_buffer *b, journal_record_type type, size_t n, open_step next)
{
    app_result r = app_record(b->a, type, b->owner, b->a->payload, n, &b->effect);
    if (r.status == APP_REFUSED) open_fail(b, r.why);
    else if (r.status == APP_OK) b->open = next;
}

/* The text is in the file, whoever wrote it: read as a clean one is. */
static void reopen(app_buffer *b)
{
    piece_close(b->tree);
    b->tree = NULL;
    memcpy(b->open_path, b->binding.path, sizeof b->open_path);
    b->binding = (file_target){ .path = "" };
    b->was = b->owner;
    b->owner = b->key = 0;
    b->kept = false;
    b->found_id = b->saved_id = APP_FIRST_ID;
    b->open = OPEN_ACQUIRE;
}

/* The file itself, in front of the text that is no version of it. */
static void open_in_front(app_buffer *b)
{
    app *a = b->a;
    app_buffer *f = app_buffer_new(a);
    if (!f) return;             /* the text says by itself that there is a file */
    f->state = BUF_OPENING;
    f->open = OPEN_ACQUIRE;
    f->unasked = true;
    f->found_id = f->saved_id = APP_FIRST_ID;
    memcpy(f->open_path, b->binding.path, sizeof f->open_path);
    put_before(f, b);
    if (a->active == b) activate(a, f);
}

/* The start rule. False: not yet. */
static bool compared(app_buffer *b)
{
    if (!b->compared && !app_compare_step(b, &b->file_is)) return false;
    b->compared = true;
    if (b->file_is == COMPARE_NONE) return true;
    /* The controller of its last save knows it by the file's name. */
    app_result r = app_save_close(b, false);
    if (r.status == APP_WAIT) return false;
    if (r.status == APP_REFUSED) return true;   /* as if the file were unread: a save asks */
    if (b->file_is == COMPARE_EQUAL) {
        reopen(b);
        return true;
    }
    b->beside = true;
    b->saved_id = 0;
    b->why = app_why(APP_ORIGIN_APP, APP_ERR_FILE_CHANGED);
    open_in_front(b);
    return true;
}

static void open_service(app_buffer *b)
{
    app *a = b->a;
    size_t n = 0;
    app_diagnosis why;
    journal_codec_err encoded;
    if (a->session == SESSION_RECOVERING) return;   /* the journal has no owner to give yet */
    if (b->open != OPEN_ACQUIRE && b->open != OPEN_FAILED) (void)file_retire(b);
    switch (b->open) {
    case OPEN_ACQUIRE:
        if (!b->acquiring) acquire(b);
        else if (file_open_ready(b->acquiring)) open_adopt(b);
        return;
    case OPEN_REGISTER: {
        journal_err e = b->owner ? JOURNAL_OK : journal_new_owner(a->log, &b->owner);
        if (e == JOURNAL_OK && b->binding.expectation.presence == FILE_PRESENT) e = declare(b);
        if (e == JOURNAL_WAIT) return;   /* the same source is being declared, or a gap */
        if (e != JOURNAL_OK) {
            open_fail(b, app_why(APP_ORIGIN_JOURNAL, (int)e));
            return;
        }
        b->key = b->origin;
        b->open = OPEN_DECLARE;
        a->moved = true;
        return;
    }
    case OPEN_DECLARE:
        if (!open_step_done(b)) return;
        encoded = journal_base_encode(a->payload, sizeof a->payload, &n,
                                      &(journal_base){ b->origin, APP_FIRST_ID });
        ASSERT(encoded == JOURNAL_CODEC_OK);
        open_record(b, JOURNAL_REC_BASE, n, OPEN_BASE);
        return;
    case OPEN_BASE: {
        if (!open_step_done(b)) return;
        journal_target t;
        app_target_of(&b->binding, &t);
        encoded = journal_target_encode(a->payload, sizeof a->payload, &n, &t);
        ASSERT(encoded == JOURNAL_CODEC_OK);
        open_record(b, JOURNAL_REC_TARGET, n, OPEN_TARGET);
        return;
    }
    case OPEN_TARGET:
        if (!open_step_done(b)) return;
        why = construct(b);
        if (why.origin != APP_ORIGIN_NONE) {
            open_fail(b, why);
            return;
        }
        b->open = OPEN_LISTED;
        b->was = 0;
        b->listed = app_tabs_change(a);
        return;
    case OPEN_LISTED:
        if (a->tabs.version < b->listed) return;
        b->state = BUF_LIVE;
        if (b->handed && a->active != b) {
            activate(a, b);
            app_tabs_change(a);
        }
        b->handed = false;
        app_send_owner(a, &b->call, "OPENED", b->owner);
        a->moved = true;
        return;
    case OPEN_SETTLE:
        if (b->pending) why = app_save_attach(b);
        else why = app_why(APP_ORIGIN_NONE, 0);
        if (why.origin == APP_ORIGIN_NONE) {
            if (app_save_settle(b).status == APP_WAIT) return;
            b->open = OPEN_COMPARE;
        } else {
            b->why = why;           /* the journal keeps it for the next start */
            b->open = OPEN_DRAFT;
        }
        a->moved = true;
        return;
    case OPEN_COMPARE:
        if (b->binding.path[0] && !compared(b)) return;
        a->moved = true;
        if (b->open != OPEN_COMPARE) return;
        why = construct(b);
        if (why.origin != APP_ORIGIN_NONE) {
            b->why = why;
            b->open = OPEN_DRAFT;
        } else {
            /* The journal has it already and TABS adds nothing, so that it is
             * there also when no record can be written. */
            b->open = OPEN_LISTED;
            b->listed = 0;
        }
        return;
    case OPEN_DRAFT: return;
    case OPEN_FAILED:
        if (b->handed && a->session == SESSION_SERVING) {
            b->handed = false;
            if (b->why.origin == APP_ORIGIN_FILE && b->why.native == OS_E_NOENT)
                (void)app_buffers_open_absent(a, b->open_path);
            else if (a->window)
                app_window_unopened(a->window, b->open_path, b->why);
        }
        if (app_buffer_retire(b)) app_buffer_remove(b);
        return;
    }
}

/* ---- after a restart ----------------------------------------------------- */

void app_buffers_recovered(app *a, app_buffer *asked, app_buffer *active)
{
    app_buffer *text = active;
    if (!text || app_buffer_draft(text))
        for (text = a->first; text && text != asked && app_buffer_draft(text);) text = text->next;
    if (!text || text == asked) return;
    /* An empty text is what to show when there is nothing else. */
    bool named = false;
    for (app_buffer *next; asked; asked = next) {
        next = asked->asked_next;
        named |= asked->open_path[0] != 0;
        if (asked->open_path[0]) continue;
        bool gone = app_buffer_retire(asked);
        ASSERT(gone);           /* nothing has begun for it */
        app_buffer_remove(asked);
    }
    if (!named) activate(a, text);
}

bool app_buffers_installed(const app *a)
{
    /* The first decision of this session has yet to replace the last one's. */
    if (!a->tabs.version && journal_state(a->log) == JOURNAL_HEALTHY) return false;
    for (const app_buffer *b = a->first; b; b = b->next)
        if (b->state == BUF_OPENING && open_stands(b) && b->open != OPEN_DRAFT && (b->was || b->kept || b->unasked)) return false;
    return true;
}

/* ---- closing ------------------------------------------------------------- */

app_result app_buffers_close(app_buffer *b)
{
    app *a = b->a;
    if (b->state != BUF_LIVE && !app_buffer_draft(b)) return app_refuse_app(APP_ERR_CLOSING);
    if (b->pending) {
        /* The save it was in can be withdrawn only now, with an empty text. */
        if (piece_open_copy(a->reserve, NULL, 0, &b->tree) != PIECE_OK)
            return app_refuse(APP_ORIGIN_EDIT, EDIT_NOMEM);
        b->found_id++;
        app_diagnosis why = app_save_attach(b);
        if (why.origin != APP_ORIGIN_NONE) {
            piece_close(b->tree);
            b->tree = NULL;
            return (app_result){ APP_REFUSED, why };
        }
    }
    b->discarded = true;
    b->state = BUF_CLOSING;
    b->close = CLOSE_SETTLE;
    /* The active owner is decided here. */
    activate(a, neighbour(b));
    return app_ok();
}

bool app_buffer_retire(app_buffer *b)
{
    app *a = b->a;
    if (a->active == b) activate(a, NULL);
    if (!app_compare_retire(b) || !file_retire(b) || app_save_close(b, b->discarded || !b->kept).status != APP_OK) return false;
    if (b->pending) journal_cutoff_release(b->pending);     /* the image keeps the save open */
    b->pending = NULL;
    /* A request let go of pins nothing; its frame stays with the journal. */
    if (b->effect) journal_request_release(b->effect);
    if (b->view_request) journal_request_release(b->view_request);
    if (b->cover_request) journal_request_release(b->cover_request);
    b->effect = b->view_request = b->cover_request = NULL;
    count_retire(b, COUNT_NONE);
    if (b->edit) edit_destroy(b->edit);
    else if (b->tree) piece_close(b->tree);
    b->edit = NULL;
    b->tree = NULL;
    if (b->source) file_source_release(b->source);
    b->source = NULL;
    return true;
}

static void close_service(app_buffer *b)
{
    app *a = b->a;
    journal_result got;
    app_result r;
    switch (b->close) {
    case CLOSE_SETTLE:
        if (app_buffer_editing(b) || a->saving.b == b) return;
        r = app_save_close(b, true);
        if (r.status == APP_REFUSED) app_send_refused(a, &b->call, r.why);
        if (r.status != APP_OK) return;
        b->close = CLOSE_OMIT;
        b->listed = app_tabs_change(a);
        return;
    case CLOSE_OMIT:
        if (a->tabs.version < b->listed) return;
        r = app_sync(a, a->tabs_at, &b->effect);
        if (r.status == APP_OK) b->close = CLOSE_SYNC;
        if (r.status == APP_REFUSED) {
            /* Not a removal yet; capacity or a repaired image retries it. */
            b->why = r.why;
            app_send_refused(a, &b->call, r.why);
        }
        return;
    case CLOSE_SYNC:
        switch (app_effect_poll(a, &b->effect, &got)) {
        case EFFECT_PENDING: return;
        case EFFECT_FAILED: b->close = CLOSE_OMIT; return;
        case EFFECT_NONE:
        case EFFECT_DONE: break;
        }
        app_send_owner(a, &b->call, "CLOSED", b->owner);
        b->close = CLOSE_RETIRE;
        a->moved = true;
        return;
    case CLOSE_RETIRE:
        if (app_buffer_retire(b)) app_buffer_remove(b);
        return;
    }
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
    /* Decoding installs what the message brings, so once for all of them. */
    file_msg got;
    if (file_msg_decode(m, &got) != 0 || got.kind != FILE_MSG_OPEN_FAILED) return;
    for (app_buffer *b = a->first; b; b = b->next) {
        if (b->acquiring != got.f || b->open != OPEN_ACQUIRE) continue;
        app_diagnosis why = app_why(APP_ORIGIN_FILE, got.status);
        why.native = got.oserr;
        open_fail(b, why);
        return;
    }
}

void app_buffers_service(app *a)
{
    counts_sweep(a);
    for (app_buffer *b = a->first, *next; b; b = next) {
        next = b->next;
        if (b != a->running && app_buffer_editing(b)) {
            /* Held by the journal: it ends on the call it began with. */
            app_result r = app_buffer_continue(b);
            if (!app_buffer_editing(b)) {
                a->moved = true;
                if (r.status == APP_OK) app_send_apply(a, &b->edit_call, b);
                else app_send_refused(a, &b->edit_call, r.why);
                if (r.status != APP_OK && a->window) app_window_refused(a->window, r.why);
            } else if (journal_state(a->log) == JOURNAL_HEALTHY) {
                a->moved = true;
            }
        }
        count_adopt(b);
        switch (b->state) {
        case BUF_OPENING: open_service(b); break;
        case BUF_LIVE: (void)file_retire(b); break;
        case BUF_CLOSING: close_service(b); break;
        }
    }
    stand_in(a);
    if (!a->running) maintain(a);
}
