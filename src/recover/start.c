#include "recover/private.h"

#include <string.h>

/* (G) 64 KiB per read, the size file reads a file back with. */
#define READ_CHUNK 65536u

/* ---- the list --------------------------------------------------------------- */

static bool is_id(const char *name, const char *suffix)
{
    for (size_t i = 0; i < RECOVER_ID_LEN; i++)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return false;
    return strcmp(name + RECOVER_ID_LEN, suffix) == 0;
}

/* Opens and locks what stands at name. False when somebody holds it or it is no
 * longer the file at that name; *e is then OS_OK or why it could not be told. */
static bool take_name(recover_dir *d, const char *name, os_file *f, os_err *e)
{
    os_stat mine, there;
    bool ours = false;
    *e = os_file_open_at(f, &d->dir, name, OS_OPEN_RDWR | OS_OPEN_NOFOLLOW | OS_OPEN_NONBLOCK);
    if (*e == OS_OK) *e = os_file_try_lock(f, OS_LOCK_EXCLUSIVE);
    if (*e == OS_OK) *e = os_file_stat(f, &mine);
    if (*e == OS_OK) *e = os_stat_at(&d->dir, name, OS_STAT_NOFOLLOW, &there);
    if (*e == OS_OK) ours = os_identity_equal(&mine.id, &there.id);
    if (*e == OS_E_NOENT || *e == OS_E_BUSY) *e = OS_OK;
    if (!ours) os_file_close(f);
    return ours;
}

typedef struct listing {
    recover_dir *dir;
    recover_ids *out;
    size_t seen, room;
} listing;

static void count_name(void *ctx, const char *name)
{
    listing *l = ctx;
    (void)name;
    l->room++;
}

static void list_name(void *ctx, const char *name)
{
    listing *l = ctx;
    if (l->seen++ >= l->room) return; /* made since the count: another editor's */
    if (is_id(name, "")) {
        memcpy(l->out->id[l->out->count++], name, RECOVER_ID_LEN + 1);
    } else if (is_id(name, ".tmp")) {
        os_file f = OS_FILE_INIT;
        os_err e;
        if (take_name(l->dir, name, &f, &e)) (void)os_unlink_at(&l->dir->dir, name);
        os_file_close(&f);
    }
}

os_err recover_list(recover_dir *d, recover_ids *out)
{
    memset(out, 0, sizeof *out);
    listing l = {.dir = d, .out = out};
    os_err e = os_dir_list(&d->dir, count_name, &l);
    if (e != OS_OK || l.room == 0) return e;
    if (base_arena_init(&out->arena, l.room * sizeof *out->id) != 0) return OS_E_NOMEM;
    out->id = base_arena_alloc(&out->arena, l.room * sizeof *out->id, 1);
    e = os_dir_list(&d->dir, list_name, &l);
    if (e != OS_OK) recover_ids_free(out);
    return e;
}

void recover_ids_free(recover_ids *ids)
{
    base_arena_free(&ids->arena);
    memset(ids, 0, sizeof *ids);
}

/* ---- the files it names -------------------------------------------------------- */

/* What the regular file at path is, with the CRC32C of its content when its size
 * is `size`. No such file: presence ABSENT. Another size: kind NONE. */
static os_err look_at(const char *path, uint64_t size, file_expectation *seen,
                      recover_identity *content)
{
    memset(seen, 0, sizeof *seen);
    memset(content, 0, sizeof *content);
    os_dir dir;
    os_file f;
    os_err e = recover_open_path(path, &dir, &f);
    os_dir_close(&dir);
    if (e == OS_E_NOENT || e == OS_E_NOTDIR) return OS_OK;
    if (e == OS_OK) e = os_file_stat(&f, &seen->stat);
    if (e == OS_OK || e == OS_E_ISDIR) seen->presence = FILE_PRESENT;
    if (e == OS_E_ISDIR) return OS_OK; /* no file of ours, and in the way of one */
    uint32_t crc = 0;
    uint64_t at = 0;
    bool same_size = e == OS_OK && seen->stat.kind == OS_KIND_FILE && seen->stat.size == size;
    while (same_size && e == OS_OK && at < size) {
        uint8_t buf[READ_CHUNK];
        size_t got = 0, want = size - at < sizeof buf ? (size_t)(size - at) : sizeof buf;
        e = os_file_pread(&f, buf, want, at, &got);
        if (e == OS_OK && got == 0) same_size = false; /* it shrank meanwhile */
        crc = file_crc32c(crc, buf, got);
        at += got;
    }
    os_file_close(&f);
    if (e == OS_OK && same_size) *content = recover_id_content(size, crc);
    return e;
}

/* Is the file at path the one that id names? */
static os_err is_at(const char *path, const recover_identity *id, file_expectation *seen, bool *yes)
{
    recover_identity there;
    *yes = false;
    if (id->kind == RECOVER_ID_NONE || path[0] == '\0') return OS_OK;
    /* An inode is compared without reading: no file has this size. */
    os_err e = look_at(path, id->kind == RECOVER_ID_CONTENT ? id->size : UINT64_MAX, seen, &there);
    if (e != OS_OK || seen->presence == FILE_ABSENT || seen->stat.kind != OS_KIND_FILE) return e;
    if (id->kind == RECOVER_ID_INODE) there = recover_id_inode(&seen->stat);
    *yes = recover_id_equal(&there, id);
    return OS_OK;
}

/* ---- one file ---------------------------------------------------------------- */

static os_err read_all(recover_found *f, uint64_t *n)
{
    os_stat st;
    os_err e = os_file_stat(&f->fd, &st);
    *n = 0;
    if (e != OS_OK || st.size == 0) return e;
    if (base_arena_init(&f->bytes, (size_t)st.size) != 0) return OS_E_NOMEM;
    uint8_t *to = base_arena_alloc(&f->bytes, (size_t)st.size, 1);
    while (e == OS_OK && *n < st.size) {
        size_t got = 0;
        e = os_file_pread(&f->fd, to + *n, (size_t)(st.size - *n), *n, &got);
        if (e == OS_OK && got == 0) break;
        *n += got;
    }
    return e;
}

/* The edits after record k fit a text of `size` bytes: a SAVED that says
 * otherwise names no text. */
static bool plays(const recover_found *f, uint64_t k, uint64_t size)
{
    uint64_t at = 0, len = size, caret;
    bool ranged = false;
    rec r;
    for (uint64_t i = 0; at < f->end && rec_next(f->bytes.base, f->end, &at, &r); i++)
        if (i > k && r.type == REC_EDIT && !rec_apply(&r, 0, &len, &caret, &ranged, NULL, NULL))
            return false;
    return len == f->length;
}

static os_err find_case(recover_found *f, const recover_summary *s)
{
    char path[OS_PATH_MAX], other[OS_PATH_MAX] = "";
    file_expectation seen;
    recover_identity id;
    uint64_t at = 0, k;
    bool yes;
    rec r;
    while (at < f->end && rec_next(f->bytes.base, f->end, &at, &r)) {
        if (r.type != REC_SAVED || !rec_saved(&r, &k, &id, path)) continue;
        if (strcmp(path, s->path) != 0) memcpy(other, path, sizeof other);
        os_err e = is_at(path, &id, &seen, &yes);
        if (e != OS_OK) return e;
        if (!yes || !plays(f, k, id.size)) continue;
        f->what = RECOVER_UNSAVED;
        f->from = k + 1;
        f->base = (recover_base){.id = id, .use = RECOVER_BASE_RANGES};
        f->seen = seen;
        memcpy(f->base.path, path, sizeof path);
        memcpy(f->path, path, sizeof path);
        memcpy(f->source, path, sizeof path);
    }
    if (f->what == RECOVER_UNSAVED) { f->beside = f->base.id; return OS_OK; }

    f->from = 1;
    memcpy(f->path, s->path, sizeof f->path);
    os_err e = is_at(s->path, &s->base, &seen, &yes);
    if (e != OS_OK) return e;
    if (s->needs_base && !yes) return OS_OK; /* LOST */
    bool moved = s->path[0] != '\0' && other[0] != '\0';
    if (yes && (s->needs_base || !moved)) {
        memcpy(f->source, s->path, sizeof f->source);
        f->seen = seen;
    }
    f->what = RECOVER_UNSAVED;
    if (moved) { /* a Save As that may have happened: neither name is certain */
        f->what = RECOVER_BESIDE;
        memcpy(f->path, other, sizeof f->path);
        return OS_OK;
    }
    memcpy(f->base.path, s->path, sizeof f->base.path);
    if (yes) {
        f->base.id = f->beside = s->base;
        f->base.use = RECOVER_BASE_RANGES;
    } else if (s->path[0] != '\0') {
        e = look_at(s->path, f->length, &seen, &f->beside);
        if (seen.presence == FILE_PRESENT) f->what = RECOVER_BESIDE;
    }
    return e;
}

os_err recover_take(recover_dir *d, const char *id, recover_found *f)
{
    memset(f, 0, sizeof *f);
    f->fd = (os_file)OS_FILE_INIT;
    os_err e;
    if (!take_name(d, id, &f->fd, &e)) return e;
    memcpy(f->id, id, sizeof f->id);
    uint64_t n;
    recover_summary s;
    e = read_all(f, &n);
    if (e == OS_OK) {
        bool text = recover_read(f->bytes.base, n, &s);
        f->damaged = s.damaged;
        f->end = s.end;
        f->length = s.length;
        f->caret = s.caret;
        f->time_ns = s.time_ns;
        char fresh[RECOVER_ID_LEN + 1];
        recover_new_id(d, fresh);
        recover_name(f->kept, fresh, ".kept");
        f->what = RECOVER_LOST;
        if (text) {
            e = find_case(f, &s);
        } else if (!f->damaged) {
            (void)os_unlink_at(&d->dir, id);
            recover_found_free(f);
            return OS_OK;
        }
    }
    if (e != OS_OK) recover_found_free(f);
    return e;
}

/* Is v the file that id names? A mapped one, which is then v's ORIGINAL, is not
 * read for it. */
static bool equals(const piece_view *v, const recover_identity *id)
{
    uint64_t n = piece_length(v);
    if (id->kind == RECOVER_ID_NONE || id->size != n) return false;
    piece_iter it;
    piece_iter_init(&it, v, 0);
    if (piece_view_backing(v) != NULL) {
        piece_span all;
        return piece_iter_next_span(&it, n, &all, NULL) && all.src == 0 && all.len == n;
    }
    const uint8_t *p;
    uint32_t crc = 0;
    for (size_t got; (got = piece_iter_next(&it, &p)) != 0;) crc = file_crc32c(crc, p, got);
    return crc == id->index[0];
}

recover_replayed recover_replay(recover_found *f, piece_tree *t, const file_expectation *opened)
{
    ASSERT(f->what == RECOVER_UNSAVED || f->what == RECOVER_BESIDE);
    ASSERT((opened == NULL) == (f->source[0] == '\0'));
    if (opened != NULL && file_expectation_diff(opened, &f->seen) != FILE_CHG_NONE)
        return RECOVER_CHANGED;
    uint64_t at = 0, len = piece_length(piece_tree_view(t)), size = len, caret;
    bool ranged = false;
    piece_err err = PIECE_OK;
    rec r;
    for (uint64_t i = 0; at < f->end && rec_next(f->bytes.base, f->end, &at, &r); i++)
        if (i >= f->from && (r.type == REC_TEXT || r.type == REC_EDIT) &&
            !rec_apply(&r, size, &len, &caret, &ranged, t, &err))
            return err == PIECE_OK ? RECOVER_CHANGED : RECOVER_NOMEM;
    if (equals(piece_tree_view(t), &f->beside))
        f->what = f->damaged ? RECOVER_LOST : RECOVER_SAME;
    return RECOVER_REPLAYED;
}

os_err recover_found_remove(recover_dir *d, recover_found *f)
{
    ASSERT(f->what == RECOVER_SAME);
    os_err e = recover_sync_path(f->path);
    return e == OS_OK ? os_unlink_at(&d->dir, f->id) : e;
}

os_err recover_found_keep(recover_dir *d, recover_found *f)
{
    os_err e = os_rename_at(&d->dir, f->id, &d->dir, f->kept, OS_RENAME_REPLACE);
    if (e == OS_OK) os_file_close(&f->fd);
    return e;
}

void recover_found_adopt(recover_found *f, recover_file *r, recover_dir *d, const char *path)
{
    ASSERT(f->what == RECOVER_UNSAVED || (f->what == RECOVER_BESIDE && path != NULL));
    recover_init(r, d, &f->base);
    if (path != NULL) {
        ASSERT(strlen(path) < OS_PATH_MAX);
        memset(&r->base, 0, sizeof r->base);
        memcpy(r->base.path, path, strlen(path) + 1);
    }
    /* A damaged file is kept, so the text gets an id of its own. */
    if (!f->damaged) {
        memcpy(r->id, f->id, sizeof r->id);
        r->fd = f->fd;
        f->fd = (os_file)OS_FILE_INIT;
    }
    recover_off(r);
}

void recover_found_free(recover_found *f)
{
    os_file_close(&f->fd);
    base_arena_free(&f->bytes);
    f->what = RECOVER_NOT_OURS;
}
