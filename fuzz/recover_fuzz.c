/* recover against tests/recover_model.h and a byte string. The first byte picks:
 *   0  any bytes at all through the reader;
 *   1  records built from the input, true and false ones: reader, then Start;
 *   2  a life of one text, killed at its end: Start must bring it back.
 * The files are arrays here, so a long run writes nothing to a disk. */
#include "../tests/recover_model.h"

#include <stdio.h>

/* ---- the input ------------------------------------------------------------------ */

typedef struct input { const uint8_t *p; size_t n; } input;
static uint64_t take(input *in, int width)
{
    uint64_t v = 0;
    for (; width > 0 && in->n > 0; width--, in->p++, in->n--) v = v * 256 + *in->p;
    return v;
}

/* ---- a disk of arrays --------------------------------------------------------------- */

enum { FILES = 24, HANDLES = 24, DIRS = 24, FD = 5000, DIR_FD = 6000 };
typedef struct mem_file { bool used, linked; char path[2 * OS_PATH_MAX]; blob data; int lock; } mem_file;
static mem_file files[FILES];
static int handle_of[HANDLES]; /* file index + 1; 0 free; -1 the random source */
static char dir_of[DIRS][OS_PATH_MAX];
static bool dir_used[DIRS];
static int fail_in; /* the nth changing call from now fails; 0 none */

static bool refuse(void) { return fail_in > 0 && --fail_in == 0; }
static mem_file *file_of(const os_file *f)
{
    ASSERT(f->fd >= FD && f->fd < FD + HANDLES && handle_of[f->fd - FD] > 0);
    return &files[handle_of[f->fd - FD] - 1];
}
static mem_file *at_path(const char *path)
{
    for (int i = 0; i < FILES; i++) if (files[i].linked && strcmp(files[i].path, path) == 0) return &files[i];
    return NULL;
}
static mem_file *mem_make(const char *path)
{
    int i = 0;
    while (i < FILES && files[i].used) i++;
    ASSERT(i < FILES);
    blob keep = files[i].data;
    memset(&files[i], 0, sizeof files[i]);
    keep.n = 0;
    files[i].data = keep;
    files[i].used = files[i].linked = true;
    memcpy(files[i].path, path, strlen(path) + 1);
    return &files[i];
}
static void mem_put(const char *path, const uint8_t *b, size_t n)
{
    mem_file *f = at_path(path);
    if (f != NULL) f->linked = false;
    blob_put(&mem_make(path)->data, b, n);
}
/* What nobody holds and no name leads to is free again. */
static void mem_collect(void)
{
    for (int i = 0; i < FILES; i++) {
        bool held = files[i].linked;
        for (int h = 0; h < HANDLES; h++) held = held || handle_of[h] == i + 1;
        files[i].used = files[i].used && held;
    }
}
static void mem_kill(void)
{
    memset(handle_of, 0, sizeof handle_of);
    memset(dir_used, 0, sizeof dir_used);
    for (int i = 0; i < FILES; i++) files[i].lock = 0;
    mem_collect();
}
static void full_path(char out[2 * OS_PATH_MAX], const os_dir *d, const char *name)
{
    ASSERT(d->fd >= DIR_FD && d->fd < DIR_FD + DIRS && dir_used[d->fd - DIR_FD]);
    (void)snprintf(out, 2 * OS_PATH_MAX, "%s/%s", dir_of[d->fd - DIR_FD], name);
}

os_err __wrap_os_dir_open(os_dir *out, const char *path);
void __wrap_os_dir_close(os_dir *d);
os_err __wrap_os_dir_create(const char *path);
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_list(const os_dir *dir, void (*each)(void *ctx, const char *name), void *ctx);
os_err __wrap_os_file_open_at(os_file *f, const os_dir *d, const char *name, unsigned flags);
void __wrap_os_file_close(os_file *f);
os_err __wrap_os_file_stat(const os_file *f, os_stat *st);
os_err __wrap_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st);
os_err __wrap_os_file_read(os_file *f, void *b, size_t n, size_t *done);
os_err __wrap_os_file_pread(os_file *f, void *b, size_t n, uint64_t at, size_t *done);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *done);
os_err __wrap_os_file_set_size(os_file *f, uint64_t size);
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_try_lock(os_file *f, os_lock kind);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode mode);
os_err __wrap_os_unlink_at(const os_dir *d, const char *name);

os_err __wrap_os_dir_open(os_dir *out, const char *path)
{
    int i = 0;
    while (i < DIRS && dir_used[i]) i++;
    ASSERT(i < DIRS);
    size_t n = strlen(path);
    while (n > 0 && path[n - 1] == '/') n--;
    memcpy(dir_of[i], path, n);
    dir_of[i][n] = '\0';
    dir_used[i] = true;
    out->fd = DIR_FD + i;
    return OS_OK;
}
void __wrap_os_dir_close(os_dir *d)
{
    if (d->fd >= 0) dir_used[d->fd - DIR_FD] = false;
    d->fd = -1;
}
os_err __wrap_os_dir_create(const char *path) { (void)path; return OS_OK; }
os_err __wrap_os_dir_sync(os_dir *d) { (void)d; return refuse() ? OS_E_IO : OS_OK; }
os_err __wrap_os_dir_list(const os_dir *dir, void (*each)(void *ctx, const char *name), void *ctx)
{
    char at[2 * OS_PATH_MAX];
    full_path(at, dir, "");
    size_t n = strlen(at);
    for (int i = 0; i < FILES; i++)
        if (files[i].linked && strncmp(files[i].path, at, n) == 0 && strchr(files[i].path + n, '/') == NULL)
            each(ctx, files[i].path + n);
    return OS_OK;
}
os_err __wrap_os_file_open_at(os_file *f, const os_dir *d, const char *name, unsigned flags)
{
    char path[2 * OS_PATH_MAX];
    full_path(path, d, name);
    int h = 0;
    while (h < HANDLES && handle_of[h] != 0) h++;
    ASSERT(h < HANDLES);
    f->fd = -1;
    if (strcmp(path, "/dev/urandom") == 0) { handle_of[h] = -1; f->fd = FD + h; return OS_OK; }
    mem_file *x = at_path(path);
    if ((flags & OS_OPEN_CREATE) != 0 && refuse()) return OS_E_ACCESS;
    if (x == NULL && (flags & OS_OPEN_CREATE) == 0) return OS_E_NOENT;
    if (x == NULL) { mem_collect(); x = mem_make(path); }
    handle_of[h] = (int)(x - files) + 1;
    f->fd = FD + h;
    return OS_OK;
}
void __wrap_os_file_close(os_file *f)
{
    if (f->fd >= 0) {
        ASSERT(handle_of[f->fd - FD] != 0);
        if (handle_of[f->fd - FD] > 0 && file_of(f)->lock == f->fd) file_of(f)->lock = 0;
        handle_of[f->fd - FD] = 0;
    }
    f->fd = -1;
}
static void stat_of(const mem_file *x, os_stat *st)
{
    *st = (os_stat){.id = {1, {(uint64_t)(x - files) + 1, 0}}, .kind = OS_KIND_FILE,
                    .size = x->data.n, .mtime_ns = 7, .nlink = x->linked};
}
os_err __wrap_os_file_stat(const os_file *f, os_stat *st) { stat_of(file_of(f), st); return OS_OK; }
os_err __wrap_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st)
{
    char path[2 * OS_PATH_MAX];
    (void)flags;
    full_path(path, d, name);
    mem_file *x = at_path(path);
    if (x == NULL) return OS_E_NOENT;
    stat_of(x, st);
    return OS_OK;
}
os_err __wrap_os_file_read(os_file *f, void *b, size_t n, size_t *done)
{
    ASSERT(handle_of[f->fd - FD] == -1);
    memset(b, 0x5a, n);
    *done = n;
    return OS_OK;
}
os_err __wrap_os_file_pread(os_file *f, void *b, size_t n, uint64_t at, size_t *done)
{
    const blob *o = &file_of(f)->data;
    *done = at >= o->n ? 0 : o->n - (size_t)at < n ? o->n - (size_t)at : n;
    if (*done > 0) memcpy(b, o->b + at, *done);
    return OS_OK;
}
static os_err write_at(os_file *f, const void *b, size_t n, uint64_t at, size_t *done)
{
    blob *o = &file_of(f)->data;
    ASSERT(at == o->n); /* nothing but appends */
    ASSERT(file_of(f)->lock == f->fd);
    bool cut = refuse();
    *done = cut ? n / 2 : n;
    blob_put(o, b, *done);
    return cut ? OS_E_NOSPC : OS_OK;
}
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *done)
{
    return write_at(f, b, n, at, done);
}
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *done)
{
    ASSERT(n <= RECOVER_APPEND_MAX);
    return write_at(f, b, n, at, done);
}
os_err __wrap_os_file_set_size(os_file *f, uint64_t size)
{
    ASSERT(size == 0);
    if (refuse()) return OS_E_IO;
    file_of(f)->data.n = 0;
    return OS_OK;
}
os_err __wrap_os_file_sync(os_file *f) { (void)f; return refuse() ? OS_E_IO : OS_OK; }
os_err __wrap_os_file_try_lock(os_file *f, os_lock kind)
{
    ASSERT(kind == OS_LOCK_EXCLUSIVE);
    mem_file *x = file_of(f);
    if (x->lock != 0 && x->lock != f->fd) return OS_E_BUSY;
    x->lock = f->fd;
    return OS_OK;
}
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode mode)
{
    char x[2 * OS_PATH_MAX], y[2 * OS_PATH_MAX];
    ASSERT(mode == OS_RENAME_REPLACE);
    if (refuse()) return OS_E_IO;
    full_path(x, a, from);
    full_path(y, b, to);
    mem_file *f = at_path(x), *old = at_path(y);
    if (f == NULL) return OS_E_NOENT;
    if (old != NULL) old->linked = false;
    memcpy(f->path, y, strlen(y) + 1);
    return OS_OK;
}
os_err __wrap_os_unlink_at(const os_dir *d, const char *name)
{
    char path[2 * OS_PATH_MAX];
    full_path(path, d, name);
    if (refuse()) return OS_E_IO;
    mem_file *x = at_path(path);
    if (x == NULL) return OS_E_NOENT;
    x->linked = false;
    return OS_OK;
}

/* ---- comparing ------------------------------------------------------------------------ */

static bool same_bytes(const blob *a, const blob *b)
{
    return a->n == b->n && (a->n == 0 || memcmp(a->b, b->b, a->n) == 0);
}
static bool same_id(const recover_identity *a, const recover_identity *b)
{
    return a->kind == b->kind && a->size == b->size && a->index[0] == b->index[0] &&
           a->index[1] == b->index[1] && a->mtime_ns == b->mtime_ns;
}

static void compare_read(const uint8_t *b, size_t n, model *m)
{
    static recover_summary s;
    model_read(b, n, m);
    bool read = recover_read(b, n, &s);
    ASSERT(read == m->readable && s.records == m->records && s.end == m->end && s.damaged == m->damaged);
    if (m->records == 0) return;
    ASSERT(same_id(&s.base, &m->base) && s.time_ns == m->time_ns);
    ASSERT(strlen(s.path) == m->path_n && memcmp(s.path, m->path, m->path_n) == 0);
    ASSERT(s.length == m->text.length && s.caret == m->caret && s.needs_base == m->needs_base);
}

static piece_reserve *reserve;
static const char ID[] = "0123456789abcdef01234567";
static const char ID_PATH[] = "/data/recover/0123456789abcdef01234567";

/* Start on `<id>`: its case, and its text in *out when it has one. */
static recover_case start(recover_dir *d, recover_found *f, blob *out)
{
    ASSERT(recover_take(d, ID, f) == OS_OK);
    recover_case first = f->what;
    out->n = 0;
    if (first == RECOVER_NOT_OURS || first == RECOVER_LOST) return first;
    piece_tree *t;
    const mem_file *src = f->source[0] != '\0' ? at_path(f->source) : NULL;
    ASSERT((f->source[0] != '\0') == (src != NULL));
    ASSERT(piece_open_copy(reserve, src != NULL ? src->data.b : NULL, src != NULL ? src->data.n : 0, &t) == PIECE_OK);
    file_expectation now = f->seen;
    ASSERT(recover_replay(f, t, src != NULL ? &now : NULL) == RECOVER_REPLAYED);
    piece_iter it;
    piece_iter_init(&it, piece_tree_view(t), 0);
    const uint8_t *p;
    for (size_t n; (n = piece_iter_next(&it, &p)) != 0;) blob_put(out, p, n);
    ASSERT(out->n == f->length && f->caret <= f->length);
    piece_close(t);
    return f->what;
}

/* ---- 1: records, true and false ----------------------------------------------------------- */

enum { SAVES = 4 };
static uint8_t base_bytes[96];
typedef struct saved { uint64_t k; const char *path; blob text; bool true_id; } saved;

/* The text after the literal edits behind record k, on `from`. False when one
 * does not fit. */
static bool play_after(const blob *file, uint64_t end, uint64_t k, const blob *from, blob *out)
{
    model m = {.base = {.size = 0}};
    bool ranged = false;
    uint64_t at = 0;
    if (from->n > 0) text_insert(&m.text, 0, (model_run){from->b, 0, from->n});
    bool ok = true;
    for (uint64_t i = 0; ok && at < end; i++) {
        uint64_t n = model_int(file->b + at, 8);
        if (i > k && model_int(file->b + at + 8, 4) == M_EDIT) ok = model_edit(&m, file->b + at + 12, n, &ranged);
        at += 16 + n;
    }
    out->n = 0;
    if (ok && m.text.length > 0) {
        uint8_t *b = malloc((size_t)m.text.length);
        ASSERT(b != NULL);
        model_bytes(&m.text, NULL, b);
        blob_put(out, b, (size_t)m.text.length);
        free(b);
    }
    model_free(&m);
    return ok;
}

static void runs_from(blob *o, input *in, bool ranges)
{
    for (int i = (int)take(in, 1) % 4; i > 0; i--) {
        uint64_t how = take(in, 1), n = how % 24 + (how != 77);
        if (ranges && (how & 64) != 0) run_base(o, take(in, 1) % 97, n);
        else run_bytes(o, base_bytes + take(in, 1) % 32, (size_t)n);
    }
}

static void crafted(input *in)
{
    static blob file, got, want;
    static saved saves[SAVES];
    static recover_dir d;
    static recover_found f;
    static const char *const paths[] = {"/u/p", "/u/q", ""};
    int count = 0;
    const char *path = paths[take(in, 1) % 3];
    uint64_t kind = take(in, 1);
    recover_identity id = {.kind = RECOVER_ID_NONE};
    if (path[0] != '\0' && kind % 4 != 0)
        id = recover_id_content(sizeof base_bytes, file_crc32c(0, base_bytes, sizeof base_bytes) ^ (kind % 4 == 3));
    file.n = 0;
    blob_header(&file, &id, 5, path);
    size_t text = rec_open(&file, M_TEXT);
    runs_from(&file, in, id.kind != RECOVER_ID_NONE);
    rec_close(&file, text);
    for (uint64_t i = 2; in->n > 0 && i < 40; i++) {
        uint64_t what = take(in, 1);
        if (what % 4 == 0 && count < SAVES) {
            saved *s = &saves[count];
            model m;
            s->k = what % 8 == 0 ? i - 1 : take(in, 1);
            s->path = paths[take(in, 1) % 2];
            s->text.n = 0;
            /* The bytes the text had after record k, or others. */
            size_t cut = 0;
            for (uint64_t r = 0; r <= s->k && cut < file.n; r++) cut += 16 + (size_t)model_int(file.b + cut, 8);
            model_read(file.b, cut, &m);
            if (m.readable && m.text.length > 0) {
                uint8_t *b = malloc((size_t)m.text.length);
                ASSERT(b != NULL);
                model_bytes(&m.text, base_bytes, b);
                blob_put(&s->text, b, (size_t)m.text.length);
                free(b);
            }
            model_free(&m);
            s->true_id = (what & 16) == 0;
            recover_identity sid = recover_id_content(s->text.n, file_crc32c(0, s->text.b, s->text.n) ^ !s->true_id);
            blob_saved(&file, s->k, &sid, s->path);
            count++;
        } else {
            size_t at = edit_open(&file, take(in, 1), take(in, 1) % 16, take(in, 1) % 64);
            runs_from(&file, in, (what & 32) != 0);
            rec_close(&file, at);
        }
        if (what == 255) break;
    }
    /* Now and then the end is cut off, or a byte is another. */
    uint64_t harm = take(in, 1), where = take(in, 2);
    if (harm % 4 == 1) file.n -= where % 64 < file.n ? where % 64 : 0;
    if (harm % 4 == 2) file.b[where % file.n] ^= (uint8_t)(harm | 1);
    if (harm % 4 == 3) blob_put(&file, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", where % 21);

    model m;
    compare_read(file.b, file.n, &m);

    /* The user's files: BASE, a saved version, another one, or none. */
    uint64_t disk = take(in, 1);
    for (int i = 0; i < 2; i++, disk /= 8) {
        if (disk % 8 == 0) continue;
        if (disk % 8 >= 2 && disk % 8 < 2 + SAVES && (int)disk % 8 - 2 < count)
            mem_put(paths[i], saves[disk % 8 - 2].text.b, saves[disk % 8 - 2].text.n);
        else if (disk % 8 == 1) mem_put(paths[i], base_bytes, sizeof base_bytes);
        else mem_put(paths[i], (const uint8_t *)"other", 5);
    }
    mem_put(ID_PATH, file.b, file.n);
    ASSERT(recover_dir_open(&d, "/data", 1u << 20) == OS_OK);
    recover_case what = start(&d, &f, &got);

    /* The page's rules, over the model. A SAVED that is not in the file any more,
     * because of the harm, does not count. */
    if (!m.readable) {
        ASSERT(what == (m.damaged ? RECOVER_LOST : RECOVER_NOT_OURS));
        ASSERT((at_path(ID_PATH) != NULL) == m.damaged);
    } else {
        const saved *newest = NULL, *other = NULL;
        int seen = 0;
        uint64_t at = 0;
        want.n = 0;
        for (uint64_t r = 0; r < m.records; r++) {
            if (model_int(file.b + at + 8, 4) == M_SAVED) {
                const saved *s = &saves[seen++];
                const mem_file *there = at_path(s->path);
                if (strlen(s->path) != m.path_n || memcmp(s->path, m.path, m.path_n) != 0) other = s;
                static blob played;
                if (s->true_id && there != NULL && same_bytes(&there->data, &s->text) &&
                    play_after(&file, m.end, s->k, &s->text, &played) && played.n == m.text.length) {
                    newest = s;
                    want.n = 0;
                    blob_put(&want, played.b, played.n);
                }
            }
            at += 16 + model_int(file.b + at, 8);
        }
        const mem_file *at_base = m.path_n > 0 ? at_path(path) : NULL;
        bool base_there = at_base != NULL && m.base.kind == RECOVER_ID_CONTENT && kind % 4 != 3 &&
                          at_base->data.n == sizeof base_bytes &&
                          memcmp(at_base->data.b, base_bytes, sizeof base_bytes) == 0;
        recover_case expect = RECOVER_UNSAVED;
        const mem_file *same_as = NULL;
        if (newest != NULL) {
            same_as = at_path(newest->path);
        } else if (m.needs_base && !base_there) {
            expect = RECOVER_LOST;
        } else {
            uint8_t *b = malloc((size_t)m.text.length + 1);
            ASSERT(b != NULL);
            model_bytes(&m.text, base_bytes, b);
            blob_put(&want, b, (size_t)m.text.length);
            free(b);
            if (other != NULL && m.path_n > 0) expect = RECOVER_BESIDE;
            else if (at_base != NULL && !base_there) expect = RECOVER_BESIDE;
            if (other == NULL || m.path_n == 0) same_as = at_base;
        }
        if (expect != RECOVER_LOST && same_as != NULL && same_bytes(&same_as->data, &want))
            expect = m.damaged ? RECOVER_LOST : RECOVER_SAME;
        ASSERT(what == expect);
        ASSERT(same_bytes(&got, &want));
        ASSERT(f.damaged == m.damaged);
    }
    recover_found_free(&f);
    recover_dir_close(&d);
    model_free(&m);
}

/* ---- 2: a life ---------------------------------------------------------------------------- */

enum { VERSIONS = 64, PASTE = 80000 };
static uint8_t pattern[2 * PASTE];

typedef struct life {
    recover_dir dir;
    recover_file file;
    piece_tree *tree;
    blob now, on_disk;
    blob version[VERSIONS]; /* the text after each edit */
    int last, sure;         /* the newest that the file must hold */
    bool gone;              /* another program replaced BASE */
} life;

static void version_add(life *a)
{
    blob *v = &a->version[++a->last];
    v->n = 0;
    blob_put(v, a->now.b, a->now.n);
}
static bool is_clean(const life *a)
{
    return same_bytes(&a->now, &a->on_disk);
}
static void sure_now(life *a) { if (a->file.state == RECOVER_CURRENT) a->sure = a->last; }

static void change(life *a, input *in)
{
    uint64_t how = take(in, 1), off = take(in, 3) % (a->now.n + 1), old = take(in, 1);
    if (how % 16 == 0) old = take(in, 3);
    if (old > a->now.n - off) old = a->now.n - off;
    uint64_t put = how % 16 == 1 ? take(in, 3) % PASTE : how % 5;
    const uint8_t *bytes = pattern + take(in, 1);
    piece_span back = {0, 0};
    if ((how & 32) != 0 && a->version[0].n > 0) { /* bytes of ORIGINAL come back, as undo brings them */
        back.src = off % a->version[0].n;
        back.len = 1 + put % (a->version[0].n - back.src);
        put = back.len;
        bytes = a->version[0].b + back.src;
        ASSERT(piece_replace_spans(a->tree, off, old, &back, NULL, 1) == PIECE_OK);
    } else {
        ASSERT(piece_replace(a->tree, off, old, bytes, (size_t)put) == PIECE_OK);
    }
    static blob next;
    next.n = 0;
    blob_put(&next, a->now.b, (size_t)off);
    blob_put(&next, bytes, (size_t)put);
    blob_put(&next, a->now.b + off + old, a->now.n - (size_t)(off + old));
    blob swap = a->now;
    a->now = next;
    next = swap;
    version_add(a);
    recover_edit(&a->file, off, old, put, off + put, piece_tree_view(a->tree));
    sure_now(a);
}

static void some_changes(life *a, input *in, uint64_t n)
{
    for (; n > 0 && a->last + 1 < VERSIONS; n--) change(a, in);
}

/* The text rests on the file, or the caller has it removed. */
static void settle(life *a)
{
    if (is_clean(a) && a->file.state != RECOVER_NONE && !a->gone && recover_remove(&a->file) == OS_OK) a->sure = a->last;
}

static void rebuild(life *a, input *in, uint64_t meanwhile)
{
    piece_snapshot *s;
    if (!recover_wants_rebuild(&a->file)) return;
    ASSERT(piece_snapshot_take(a->tree, &s) == PIECE_OK);
    recover_rebuild_begin(&a->file, s, 0);
    piece_snapshot_release(s);
    some_changes(a, in, meanwhile);
    recover_rebuild_run(&a->file);
    some_changes(a, in, meanwhile);
    recover_rebuild_end(&a->file, piece_tree_view(a->tree));
    ASSERT(a->file.state == RECOVER_CURRENT || a->file.state == RECOVER_OFF);
    sure_now(a);
}

static void save(life *a, input *in, uint64_t meanwhile, bool works)
{
    static blob text;
    text.n = 0;
    blob_put(&text, a->now.b, a->now.n);
    int at = a->last;
    recover_save_begin(&a->file);
    some_changes(a, in, meanwhile);
    recover_base next = {.path = "/u/p", .use = RECOVER_BASE_WHOLE,
                         .id = recover_id_content(text.n, file_crc32c(0, text.b, text.n))};
    if (recover_save_record(&a->file, next.path, &next.id)) recover_sync_done(&a->file, recover_sync(&a->file));
    some_changes(a, in, meanwhile);
    if (!works) { recover_save_end(&a->file, NULL); return; }
    mem_put("/u/p", text.b, text.n);
    a->on_disk.n = 0;
    blob_put(&a->on_disk, text.b, text.n);
    a->gone = false;
    recover_save_end(&a->file, &next);
    if (a->file.state != RECOVER_CURRENT || a->sure < at) a->sure = at;
}

static void lived(input *in)
{
    static life a;
    static recover_found f;
    static blob got;
    a.last = a.sure = 0;
    a.gone = false;
    a.now.n = a.on_disk.n = 0;
    uint64_t size = take(in, 1);
    size = size % 8 == 0 ? take(in, 3) % (2 * PASTE) : size;
    blob_put(&a.now, pattern, (size_t)size);
    blob_put(&a.on_disk, a.now.b, a.now.n);
    a.version[0].n = 0;
    blob_put(&a.version[0], a.now.b, a.now.n);
    mem_put("/u/p", a.now.b, a.now.n);
    ASSERT(piece_open_copy(reserve, a.now.b, a.now.n, &a.tree) == PIECE_OK);
    ASSERT(recover_dir_open(&a.dir, "/data", 1u << 20) == OS_OK);
    uint64_t limits = take(in, 1);
    a.dir.self_contained = limits % 3 == 0 ? 0 : limits % 3 == 1 ? 64 : RECOVER_SELF_CONTAINED_LIMIT;
    if (limits >= 192) a.dir.literal_max = 100;
    recover_base base = {.path = "/u/p", .use = RECOVER_BASE_RANGES,
                         .id = recover_id_content(a.now.n, file_crc32c(0, a.now.b, a.now.n))};
    recover_init(&a.file, &a.dir, &base);
    memcpy(a.file.id, ID, sizeof ID);

    while (in->n > 0 && a.last + 8 < VERSIONS) {
        uint64_t op = take(in, 1), arg = op / 8;
        switch (op % 8) {
        default: change(&a, in); settle(&a); break;
        case 4: save(&a, in, arg % 3, arg < 28); settle(&a); break;
        case 5:
            if (a.file.state == RECOVER_CURRENT && arg % 2 == 0) recover_sync_done(&a.file, OS_E_IO);
            rebuild(&a, in, arg % 3);
            settle(&a);
            break;
        case 6: fail_in = (int)arg + 1; break;
        case 7:
            if (arg % 8 == 0) {
                mem_put("/u/p", (const uint8_t *)"theirs", 6);
                a.gone = true;
                recover_base_replaced(&a.file);
            }
            break;
        }
        mem_collect();
    }

    /* Killed here. */
    recover_state state = a.file.state;
    recover_why why = a.file.why;
    if (a.file.job.text != NULL) piece_snapshot_release(a.file.job.text);
    piece_close(a.tree);
    base_arena_free(&a.dir.scratch);
    fail_in = 0;
    mem_kill();

    recover_dir d;
    ASSERT(recover_dir_open(&d, "/data", 1u << 20) == OS_OK);
    recover_ids ids;
    ASSERT(recover_list(&d, &ids) == OS_OK && ids.count <= 1);
    ASSERT(at_path("/data/recover/0123456789abcdef01234567.tmp") == NULL);
    if (ids.count == 0) {
        ASSERT(state != RECOVER_CURRENT);
        /* Nothing was written: what the file holds is all that was sure. */
        ASSERT(a.gone || a.sure == 0 || same_bytes(&a.version[a.sure], &a.on_disk));
    } else {
        recover_case what = start(&d, &f, &got);
        /* An old file that could not be removed after a save that went on without
         * its SAVED is shown beside the saved one; nothing is lost. */
        bool found = false;
        for (int i = a.sure; i <= a.last; i++)
            found = found || same_bytes(&a.version[i], &got) ||
                    (what == RECOVER_BESIDE && same_bytes(&a.version[i], &a.on_disk));
        ASSERT(!f.damaged);
        if (state == RECOVER_CURRENT) {
            ASSERT(what != RECOVER_LOST && what != RECOVER_NOT_OURS);
            ASSERT(same_bytes(&got, &a.now));
        } else if (!a.gone && why != RECOVER_WHY_REPLACED && what != RECOVER_LOST) {
            ASSERT(found);
        }
        ASSERT(what != RECOVER_BESIDE || a.gone || state != RECOVER_CURRENT);
        recover_found_free(&f);
    }
    recover_ids_free(&ids);
    recover_dir_close(&d);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static bool ready;
    if (!ready) {
        ASSERT(piece_reserve_create(&reserve) == PIECE_OK);
        for (size_t i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)(i * 7 + i / 251);
        for (size_t i = 0; i < sizeof base_bytes; i++) base_bytes[i] = (uint8_t)(' ' + i);
        ready = true;
    }
    input in = {data, size};
    uint64_t mode = take(&in, 1);
    fail_in = 0;
    mem_kill();
    for (int i = 0; i < FILES; i++) files[i].used = files[i].linked = false;
    if (mode % 3 == 0) {
        model m;
        compare_read(in.p, in.n, &m);
        model_free(&m);
    } else if (mode % 3 == 1) {
        crafted(&in);
    } else {
        lived(&in);
    }
    return 0;
}
