#include "recover/private.h"

#include <string.h>

/* (G) The worker's write buffer: 64 KiB = PIECE_CHUNK, so a run of ADD text is
 * at most two writes. */
#define WORKER_BUFFER PIECE_CHUNK

/* ---- identities, names, the directory ------------------------------------------ */

recover_identity recover_id_content(uint64_t size, uint32_t crc32c)
{
    return (recover_identity){RECOVER_ID_CONTENT, size, {crc32c, 0}, 0};
}
recover_identity recover_id_inode(const os_stat *st)
{
    return (recover_identity){RECOVER_ID_INODE, st->size, {st->id.index[0], st->id.index[1]},
                              st->mtime_ns};
}
bool recover_id_equal(const recover_identity *a, const recover_identity *b)
{
    return a->kind == b->kind && a->size == b->size && a->index[0] == b->index[0] &&
           a->index[1] == b->index[1] && a->mtime_ns == b->mtime_ns;
}

void recover_new_id(recover_dir *d, char out[RECOVER_ID_LEN + 1])
{
    uint64_t high = d->id_high;
    uint32_t low = atomic_fetch_add(&d->id_low, 1);
    for (uint32_t i = 0; i < RECOVER_ID_LEN; i++) {
        uint32_t digit = i < 16 ? (uint32_t)(high >> (60 - 4 * i)) & 15u
                                : (low >> (28 - 4 * (i - 16))) & 15u;
        out[i] = "0123456789abcdef"[digit];
    }
    out[RECOVER_ID_LEN] = '\0';
}

void recover_name(char *out, const char *id, const char *suffix)
{
    size_t n = strlen(id);
    memcpy(out, id, n);
    memcpy(out + n, suffix, strlen(suffix) + 1);
}

os_err recover_dir_open(recover_dir *d, const char *data_dir, uint64_t literal_max)
{
    memset(d, 0, sizeof *d);
    d->dir = (os_dir)OS_DIR_INIT;
    d->literal_max = literal_max;
    d->self_contained = RECOVER_SELF_CONTAINED_LIMIT;
    char path[OS_PATH_MAX];
    size_t n = strlen(data_dir);
    if (n + sizeof "/recover" > sizeof path) return OS_E_NAMETOOLONG;
    memcpy(path, data_dir, n);
    memcpy(path + n, "/recover", sizeof "/recover");
    os_dir dev = OS_DIR_INIT, parent = OS_DIR_INIT;
    os_file random = OS_FILE_INIT;
    size_t got = 0;
    os_err e = os_dir_open(&dev, "/dev");
    if (e == OS_OK) e = os_file_open_at(&random, &dev, "urandom", OS_OPEN_READ);
    if (e == OS_OK) e = os_file_read(&random, &d->id_high, sizeof d->id_high, &got);
    if (e == OS_OK && got != sizeof d->id_high) e = OS_E_IO;
    if (e == OS_OK) e = os_dir_create(path);
    if (e == OS_OK) e = os_dir_open(&parent, data_dir);
    if (e == OS_OK) e = os_dir_sync(&parent);
    if (e == OS_OK) e = os_dir_open(&d->dir, path);
    if (e == OS_OK && base_arena_init(&d->scratch, RECOVER_APPEND_MAX) != 0) e = OS_E_NOMEM;
    os_file_close(&random);
    os_dir_close(&dev);
    os_dir_close(&parent);
    if (e != OS_OK) os_dir_close(&d->dir);
    return e;
}

void recover_dir_close(recover_dir *d)
{
    os_dir_close(&d->dir);
    base_arena_free(&d->scratch);
}

os_err recover_dir_sync(recover_dir *d) { return os_dir_sync(&d->dir); }

os_err recover_open_path(const char *path, os_dir *dir, os_file *f)
{
    char at[OS_PATH_MAX];
    size_t cut = strnlen(path, sizeof at - 1);
    while (cut > 0 && path[cut - 1] != '/') cut--;
    memcpy(at, path, cut);
    at[cut] = '\0';
    *f = (os_file)OS_FILE_INIT;
    os_err e = os_dir_open(dir, at);
    return e == OS_OK ? os_file_open_at(f, dir, path + cut, OS_OPEN_READ | OS_OPEN_NONBLOCK) : e;
}

os_err recover_sync_path(const char *path)
{
    os_dir dir;
    os_file f;
    os_err e = recover_open_path(path, &dir, &f);
    if (e == OS_OK) {
        e = os_file_sync(&f);
        if (e == OS_OK) e = os_dir_sync(&dir);
    } else if (e == OS_E_NOENT || e == OS_E_NOTDIR || e == OS_E_ACCESS) {
        e = OS_OK;
    }
    os_file_close(&f);
    os_dir_close(&dir);
    return e;
}

/* ---- the state ------------------------------------------------------------- */

/* The only place that changes it. */
static void set_state(recover_file *r, recover_state state, recover_why why, os_err error)
{
    ASSERT((state == RECOVER_OFF) == (why != RECOVER_WHY_NONE));
    ASSERT(state != RECOVER_NONE || !os_file_is_open(&r->fd));
    r->state = state;
    r->why = why;
    r->error = error;
}

void recover_init(recover_file *r, recover_dir *d, const recover_base *base)
{
    memset(r, 0, sizeof *r);
    r->dir = d;
    r->base = *base;
    r->fd = r->job.fd = (os_file)OS_FILE_INIT;
    recover_new_id(d, r->id);
    set_state(r, RECOVER_NONE, RECOVER_WHY_NONE, OS_OK);
}

void recover_off(recover_file *r)
{
    set_state(r, RECOVER_OFF, RECOVER_WHY_FOUND, OS_OK);
}

/* ---- writing one file ------------------------------------------------------- */

static rec_sink ui_sink(recover_dir *d)
{
    base_arena_reset_to_mark(&d->scratch, 0);
    size_t cap = d->scratch.size;
    uint8_t *buf = base_arena_alloc(&d->scratch, cap, 1);
    ASSERT(buf != NULL);
    return (rec_sink){.buf = buf, .cap = cap};
}

/* One write, never repeated: a short one leaves a torn record at the end. */
static os_err write_once(const rec_sink *s, os_file *f, uint64_t at)
{
    size_t done = 0;
    os_err e = os_file_pwrite_once(f, s->buf, s->n, at, &done);
    return e == OS_OK && done != s->n ? OS_E_NOSPC : e;
}

static bool source_failed(const piece_view *v)
{
    const piece_backing *b = piece_view_backing(v);
    uint64_t epoch = 0;
    return b != NULL && (os_fault_poll(b->fault, &epoch) != OS_OK || epoch != 0);
}

/* Creates `<id>.tmp`, or takes over the one an earlier failure of ours left,
 * and locks it. One that somebody else holds is not touched: a Start in another
 * editor is deleting it. */
static os_err tmp_open(const recover_file *r, os_file *f, int64_t *time_ns)
{
    char name[RECOVER_ID_LEN + 6];
    recover_name(name, r->id, ".tmp");
    os_stat st;
    os_err e = os_file_open_at(f, &r->dir->dir, name,
                               OS_OPEN_RDWR | OS_OPEN_CREATE | OS_OPEN_NOFOLLOW);
    if (e == OS_OK) e = os_file_try_lock(f, OS_LOCK_EXCLUSIVE);
    if (e == OS_OK) e = os_file_stat(f, &st);
    if (e == OS_OK && st.size != 0) e = os_file_set_size(f, 0);
    if (e != OS_OK) { os_file_close(f); return e; }
    *time_ns = st.mtime_ns;
    return OS_OK;
}

static void tmp_drop(const recover_file *r, os_file *f)
{
    char name[RECOVER_ID_LEN + 6];
    if (!os_file_is_open(f)) return;
    recover_name(name, r->id, ".tmp");
    (void)os_unlink_at(&r->dir->dir, name);
    os_file_close(f);
}

/* `<id>.tmp` becomes `<id>`; the lock goes with it. */
static os_err tmp_install(recover_file *r, os_file *f)
{
    char name[RECOVER_ID_LEN + 6];
    recover_name(name, r->id, ".tmp");
    os_err e = os_rename_at(&r->dir->dir, name, &r->dir->dir, r->id, OS_RENAME_REPLACE);
    if (e != OS_OK) return e;
    os_file_close(&r->fd);
    r->fd = *f;
    *f = (os_file)OS_FILE_INIT;
    return OS_OK;
}

/* The last step of a birth and of a rebuild: writes the records in s behind the
 * first `at` bytes of `<id>.tmp`, and installs it. */
static void finish(recover_file *r, os_file *f, const rec_sink *s, uint64_t at, bool on_base,
                   const piece_view *now)
{
    recover_why why = RECOVER_WHY_NONE;
    os_err e = OS_OK;
    if (s->full) why = RECOVER_WHY_RECORD;
    else if (source_failed(now)) why = RECOVER_WHY_SOURCE;
    else if ((e = write_once(s, f, at)) != OS_OK || (e = tmp_install(r, f)) != OS_OK)
        why = RECOVER_WHY_DISK;
    if (why != RECOVER_WHY_NONE) {
        tmp_drop(r, f);
        set_state(r, RECOVER_OFF, why, e);
        return;
    }
    r->end = at + s->n;
    r->records = 3; /* HEADER, TEXT, EDIT */
    r->on_base = on_base;
    r->snapped = false;
    set_state(r, RECOVER_CURRENT, RECOVER_WHY_NONE, OS_OK);
}

static void birth(recover_file *r, recover_span e, uint64_t caret, const piece_view *now)
{
    os_file f = OS_FILE_INIT;
    int64_t made;
    os_err err = tmp_open(r, &f, &made);
    if (err != OS_OK) { set_state(r, RECOVER_OFF, RECOVER_WHY_DISK, err); return; }
    /* A small text: all of it as it is now, and an empty edit for the caret.
     * Any other clean text is all of its file, and the edit. */
    bool on_base = r->base.use != RECOVER_BASE_GONE &&
                   piece_length(now) > r->dir->self_contained;
    rec_sink s = ui_sink(r->dir);
    rec_put_header(&s, &r->base, made);
    rec_put_text(&s, on_base ? NULL : now, false, r->base.id.size);
    rec_put_edit(&s, on_base ? e : (recover_span){0, 0, 0}, caret, now,
                 on_base && r->base.use == RECOVER_BASE_RANGES);
    finish(r, &f, &s, 0, on_base, now);
}

static void append(recover_file *r, const rec_sink *s)
{
    os_err e = write_once(s, &r->fd, r->end);
    if (e != OS_OK) { set_state(r, RECOVER_OFF, RECOVER_WHY_DISK, e); return; }
    r->end += s->n;
    r->records++;
}

/* b after a, as one replacement. */
static recover_span span_join(recover_span a, recover_span b)
{
    if (a.old_len == 0 && a.new_len == 0) return b;
    uint64_t a_end = a.off + a.new_len, b_end = b.off + b.old_len;
    uint64_t lo = a.off < b.off ? a.off : b.off, hi = a_end > b_end ? a_end : b_end;
    return (recover_span){lo, hi - lo - a.new_len + a.old_len, hi - lo - b.old_len + b.new_len};
}

void recover_edit(recover_file *r, uint64_t off, uint64_t old_len, uint64_t new_len,
                  uint64_t caret, const piece_view *now)
{
    recover_span e = {off, old_len, new_len};
    switch (r->state) {
    case RECOVER_NONE:
        if (r->saving) set_state(r, RECOVER_OFF, RECOVER_WHY_SAVING, OS_OK);
        else birth(r, e, caret, now);
        return;
    case RECOVER_CURRENT: {
        rec_sink s = ui_sink(r->dir);
        rec_put_edit(&s, e, caret, now, r->on_base && r->base.use == RECOVER_BASE_RANGES && !r->snapped);
        if (s.full)
            set_state(r, RECOVER_OFF, RECOVER_WHY_RECORD, OS_OK);
        else if (source_failed(now))
            set_state(r, RECOVER_OFF, RECOVER_WHY_SOURCE, OS_OK);
        else append(r, &s);
        return;
    }
    case RECOVER_REBUILDING:
        r->job.since = span_join(r->job.since, e);
        r->job.caret = caret;
        return;
    case RECOVER_OFF:
        return;
    }
}

bool recover_wants_rebuild(const recover_file *r)
{
    return r->state == RECOVER_OFF && !r->saving && r->why != RECOVER_WHY_SIZE;
}

/* A file made of ranges of a BASE that is gone holds nothing. A running save may
 * give it a file to rest on again, so that is asked when the save has ended. */
static void need_base(recover_file *r)
{
    if (r->state == RECOVER_CURRENT && r->on_base && !r->saving &&
        r->base.use == RECOVER_BASE_GONE)
        set_state(r, RECOVER_OFF, RECOVER_WHY_REPLACED, OS_OK);
}

void recover_base_replaced(recover_file *r)
{
    r->base.use = RECOVER_BASE_GONE;
    need_base(r);
}

static void job_end(recover_file *r)
{
    piece_snapshot_release(r->job.text);
    r->job.text = NULL;
}

os_err recover_remove(recover_file *r)
{
    if (r->state == RECOVER_REBUILDING) {
        tmp_drop(r, &r->job.fd);
        job_end(r);
    }
    os_err e = os_file_is_open(&r->fd) ? os_unlink_at(&r->dir->dir, r->id) : OS_OK;
    if (e != OS_OK && e != OS_E_NOENT) {
        /* The file may lack the edit that made the text clean. */
        set_state(r, RECOVER_OFF, RECOVER_WHY_DISK, e);
        return e;
    }
    os_file_close(&r->fd);
    set_state(r, RECOVER_NONE, RECOVER_WHY_NONE, OS_OK);
    return OS_OK;
}

os_err recover_sync(recover_file *r)
{
    os_err e = os_file_sync(&r->fd);
    return e == OS_OK ? os_dir_sync(&r->dir->dir) : e;
}

void recover_sync_done(recover_file *r, os_err result)
{
    if (result == OS_OK) return;
    r->saved = false;
    set_state(r, RECOVER_OFF, RECOVER_WHY_DISK, result);
}

/* ---- rebuild ------------------------------------------------------------------ */

void recover_rebuild_begin(recover_file *r, piece_snapshot *text, uint64_t caret)
{
    ASSERT(r->state != RECOVER_REBUILDING && !r->saving);
    r->job = (recover_rebuild){
        .text = piece_snapshot_retain(text),
        .on_base = r->base.use == RECOVER_BASE_RANGES &&
                   piece_length(piece_snapshot_view(text)) > r->dir->self_contained,
        .caret = caret,
        .fd = OS_FILE_INIT,
    };
    set_state(r, RECOVER_REBUILDING, RECOVER_WHY_NONE, OS_OK);
}

void recover_rebuild_run(recover_file *r)
{
    recover_rebuild *j = &r->job;
    const piece_view *v = piece_snapshot_view(j->text);
    if (rec_literal(v, j->on_base) > r->dir->literal_max) { j->why = RECOVER_WHY_SIZE; return; }
    /* What the new file leaves out because BASE holds it must be durable there
     * before the old file goes. */
    os_err e = r->base.id.kind == RECOVER_ID_NONE ? OS_OK : recover_sync_path(r->base.path);
    int64_t made;
    if (e == OS_OK) e = tmp_open(r, &j->fd, &made);
    if (e == OS_OK) {
        uint8_t buf[WORKER_BUFFER];
        rec_sink s = {.buf = buf, .cap = sizeof buf, .fd = &j->fd};
        rec_put_header(&s, &r->base, made);
        rec_put_text(&s, v, j->on_base, 0);
        rec_flush(&s);
        j->end = s.at;
        e = s.err;
    }
    if (e == OS_OK && source_failed(v)) j->why = RECOVER_WHY_SOURCE;
    if (e == OS_OK && j->why == RECOVER_WHY_NONE) e = os_file_sync(&j->fd);
    if (e != OS_OK) { j->why = RECOVER_WHY_DISK; j->error = e; }
}

void recover_rebuild_end(recover_file *r, const piece_view *now)
{
    ASSERT(r->state == RECOVER_REBUILDING);
    recover_rebuild *j = &r->job;
    if (j->why == RECOVER_WHY_NONE && j->on_base && r->base.use == RECOVER_BASE_GONE)
        j->why = RECOVER_WHY_REPLACED;
    if (j->why == RECOVER_WHY_NONE) {
        rec_sink s = ui_sink(r->dir);
        rec_put_edit(&s, j->since, j->caret, now, j->on_base);
        finish(r, &j->fd, &s, j->end, j->on_base, now);
    } else {
        tmp_drop(r, &j->fd);
        set_state(r, RECOVER_OFF, j->why, j->error);
    }
    job_end(r);
}

/* ---- a save --------------------------------------------------------------------- */

void recover_save_begin(recover_file *r)
{
    ASSERT(r->state != RECOVER_REBUILDING && !r->saving);
    r->saving = true;
    r->saved = false;
    r->snapped = true;
    r->save_k = r->records - 1;
}

bool recover_save_record(recover_file *r, const char *path, const recover_identity *id)
{
    ASSERT(r->saving && id->kind == RECOVER_ID_CONTENT);
    if (r->state != RECOVER_CURRENT) return false;
    rec_sink s = ui_sink(r->dir);
    rec_put_saved(&s, r->save_k, id, path);
    append(r, &s);
    r->saved = r->state == RECOVER_CURRENT;
    return r->saved;
}

void recover_save_end(recover_file *r, const recover_base *now)
{
    ASSERT(r->saving);
    r->saving = false;
    if (now == NULL) { need_base(r); return; }
    r->base = *now;
    /* What was too much before this save may not be after it. */
    if (r->why == RECOVER_WHY_SIZE) set_state(r, RECOVER_OFF, RECOVER_WHY_SAVING, OS_OK);
    if (r->saved || !os_file_is_open(&r->fd)) return;
    /* The file rests on the version this save replaced, and does not say so. */
    recover_why why = r->why;
    os_err error = r->error;
    if (recover_remove(r) == OS_OK) set_state(r, RECOVER_OFF, why, error);
}
