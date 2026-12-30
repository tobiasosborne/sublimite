/* recover, one call at a time: the bytes of the file against the second writer
 * and reader in recover_model.h, each operation and each way it can fail, the
 * cases of Start, and a rebuild on a real thread. Kills are recover_kill_test's,
 * two editors recover_pair_test's. */
#include "recover_model.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *cur = "?";
#define CHECK(x) do { if (!(x)) { (void)fprintf(stderr, "recover_test.c:%d: FAIL %s (in %s)\n", \
                                                __LINE__, #x, cur); exit(EXIT_FAILURE); } } while (0)

/* ---- the calls that change a file: counted, logged, refused on order ----------- */

typedef enum call { C_NONE, C_CREATE, C_LOCK, C_RESIZE, C_WRITE, C_SYNC, C_DIRSYNC, C_RENAME, C_UNLINK } call;
static call refused;       /* every such call fails until it is reset */
static char calls[256];    /* one letter each: c l z w s d r u */
static size_t called;
static bool unlogged;       /* two threads make calls */
static char recover_path[256];

static bool refuse(call c)
{
    if (!unlogged && called + 1 < sizeof calls) { calls[called++] = "?clzwsdru"[c]; calls[called] = '\0'; }
    return refused == c;
}
static void calls_reset(void) { called = 0; calls[0] = '\0'; }

os_err __real_os_file_open_at(os_file *, const os_dir *, const char *, unsigned);
os_err __real_os_file_pwrite(os_file *, const void *, size_t, uint64_t, size_t *);
os_err __real_os_file_pwrite_once(os_file *, const void *, size_t, uint64_t, size_t *);
os_err __real_os_file_set_size(os_file *, uint64_t);
os_err __real_os_rename_at(const os_dir *, const char *, const os_dir *, const char *, os_rename_mode);
os_err __real_os_unlink_at(const os_dir *, const char *);
os_err __real_os_file_try_lock(os_file *, os_lock);
os_err __wrap_os_file_open_at(os_file *, const os_dir *, const char *, unsigned);
os_err __wrap_os_file_pwrite(os_file *, const void *, size_t, uint64_t, size_t *);
os_err __wrap_os_file_pwrite_once(os_file *, const void *, size_t, uint64_t, size_t *);
os_err __wrap_os_file_set_size(os_file *, uint64_t);
os_err __wrap_os_file_sync(os_file *);
os_err __wrap_os_dir_sync(os_dir *);
os_err __wrap_os_rename_at(const os_dir *, const char *, const os_dir *, const char *, os_rename_mode);
os_err __wrap_os_unlink_at(const os_dir *, const char *);
os_err __wrap_os_file_try_lock(os_file *, os_lock);

os_err __wrap_os_file_open_at(os_file *f, const os_dir *d, const char *name, unsigned flags)
{
    if ((flags & OS_OPEN_CREATE) != 0 && refuse(C_CREATE)) return OS_E_ACCESS;
    return __real_os_file_open_at(f, d, name, flags);
}
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *done)
{
    return refuse(C_WRITE) ? OS_E_NOSPC : __real_os_file_pwrite(f, b, n, at, done);
}
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *done)
{
    /* A full disk takes a part, and says so only by the count. */
    return __real_os_file_pwrite_once(f, b, refuse(C_WRITE) ? n / 2 : n, at, done);
}
os_err __wrap_os_file_set_size(os_file *f, uint64_t size)
{
    return refuse(C_RESIZE) ? OS_E_IO : __real_os_file_set_size(f, size);
}
/* Nothing here needs a real sync: what a power loss leaves is judged elsewhere. */
os_err __wrap_os_file_sync(os_file *f) { (void)f; return refuse(C_SYNC) ? OS_E_IO : OS_OK; }
os_err __wrap_os_dir_sync(os_dir *d) { (void)d; return refuse(C_DIRSYNC) ? OS_E_IO : OS_OK; }
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode mode)
{
    return refuse(C_RENAME) ? OS_E_IO : __real_os_rename_at(a, from, b, to, mode);
}
static bool held_by_other(const char *name)
{
    char path[512];
    CHECK(snprintf(path, sizeof path, "%s/%s", recover_path, name) < (int)sizeof path);
    os_file f = {open(path, O_RDWR | O_CLOEXEC)};
    CHECK(f.fd >= 0);
    bool held = __real_os_file_try_lock(&f, OS_LOCK_EXCLUSIVE) == OS_E_BUSY;
    os_file_close(&f);
    return held;
}
static bool watch_unlink;
os_err __wrap_os_unlink_at(const os_dir *d, const char *name)
{
    if (refuse(C_UNLINK)) return OS_E_IO;
    /* Its lock is held while its name goes. */
    if (watch_unlink) CHECK(held_by_other(name));
    return __real_os_unlink_at(d, name);
}
os_err __wrap_os_file_try_lock(os_file *f, os_lock kind)
{
    return refuse(C_LOCK) ? OS_E_BUSY : __real_os_file_try_lock(f, kind);
}

/* ---- files ------------------------------------------------------------------------ */

static char root[128];
static piece_reserve *reserve;

static const char *at(const char *leaf)
{
    static char path[4][512];
    static int turn;
    turn = (turn + 1) % 4;
    CHECK(snprintf(path[turn], sizeof path[0], "%s/%s", root, leaf) < (int)sizeof path[0]);
    return path[turn];
}
static void put_file(const char *path, const void *b, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && write(fd, b, n) == (ssize_t)n && close(fd) == 0);
}
static bool get_file(const char *path, blob *out)
{
    static uint8_t buf[1 << 20];
    int fd = open(path, O_RDONLY);
    out->n = 0;
    if (fd < 0) return false;
    for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;) blob_put(out, buf, (size_t)n);
    CHECK(close(fd) == 0);
    return true;
}
static bool exists(const char *path) { return access(path, F_OK) == 0; }
static const char *id_path(const char *id, const char *suffix)
{
    char leaf[64];
    CHECK(snprintf(leaf, sizeof leaf, "recover/%s%s", id, suffix) < (int)sizeof leaf);
    return at(leaf);
}
static bool blob_is(const blob *a, const void *b, size_t n) { return a->n == n && (n == 0 || memcmp(a->b, b, n) == 0); }

/* ---- a text and its file ------------------------------------------------------------- */

static const char FIRST[] = "abcdefghijklmnop";
enum { FIRST_N = sizeof FIRST - 1 };

typedef struct text { recover_dir dir; recover_file r; piece_tree *t; recover_base base; } text;

static recover_identity crc_id(const void *b, size_t n) { return recover_id_content(n, model_crc(b, n)); }

static recover_base base_at(const char *path, const void *b, size_t n, recover_use use)
{
    recover_base o = {.use = use, .id = crc_id(b, n)};
    memcpy(o.path, path, strlen(path) + 1);
    return o;
}

/* path NULL: untitled. self 0: every text rests on BASE. */
static void text_open(text *x, const char *path, const void *b, size_t n, uint64_t self)
{
    CHECK(recover_dir_open(&x->dir, root, UINT64_C(1) << 21) == OS_OK);
    x->dir.self_contained = self;
    CHECK(piece_open_copy(reserve, b, n, &x->t) == PIECE_OK);
    x->base = (recover_base){.use = RECOVER_BASE_GONE};
    if (path != NULL) {
        put_file(path, b, n);
        x->base = base_at(path, b, n, RECOVER_BASE_RANGES);
    }
    recover_init(&x->r, &x->dir, &x->base);
    CHECK(x->r.state == RECOVER_NONE && !recover_wants_rebuild(&x->r));
    calls_reset();
}
static void text_close(text *x)
{
    refused = C_NONE;
    CHECK(recover_remove(&x->r) == OS_OK && x->r.state == RECOVER_NONE);
    CHECK(!exists(id_path(x->r.id, "")) && !exists(id_path(x->r.id, ".tmp")));
    piece_close(x->t);
    recover_dir_close(&x->dir);
}
static void type(text *x, uint64_t off, uint64_t old, const void *b, size_t n)
{
    CHECK(piece_replace(x->t, off, old, b, n) == PIECE_OK);
    recover_edit(&x->r, off, old, n, off + n, piece_tree_view(x->t));
}
static void bring_back(text *x, uint64_t off, uint64_t src, uint64_t n)
{
    piece_span s = {src, n};
    CHECK(piece_replace_spans(x->t, off, 0, &s, NULL, 1) == PIECE_OK);
    recover_edit(&x->r, off, 0, n, off + n, piece_tree_view(x->t));
}
static void text_bytes(const piece_tree *t, blob *out)
{
    piece_iter it;
    piece_iter_init(&it, piece_tree_view(t), 0);
    const uint8_t *p;
    out->n = 0;
    for (size_t n; (n = piece_iter_next(&it, &p)) != 0;) blob_put(out, p, n);
}
static void begin(text *x)
{
    piece_snapshot *s;
    CHECK(piece_snapshot_take(x->t, &s) == PIECE_OK);
    recover_rebuild_begin(&x->r, s, 3);
    piece_snapshot_release(s);
    CHECK(x->r.state == RECOVER_REBUILDING);
}
static void rebuild(text *x)
{
    begin(x);
    recover_rebuild_run(&x->r);
    recover_rebuild_end(&x->r, piece_tree_view(x->t));
}

/* The file reads back as the text, by the second reader. */
static void file_holds_text(const text *x)
{
    blob disk = {0}, now = {0};
    model m;
    CHECK(x->r.state == RECOVER_CURRENT);
    CHECK(get_file(id_path(x->r.id, ""), &disk) && disk.n == x->r.end);
    model_read(disk.b, disk.n, &m);
    CHECK(m.readable && !m.damaged && m.end == disk.n && m.records == x->r.records);
    text_bytes(x->t, &now);
    CHECK(m.text.length == now.n);
    uint8_t *b = malloc(now.n + 1);
    CHECK(b != NULL);
    model_bytes(&m.text, (const uint8_t *)FIRST, b);
    CHECK(memcmp(b, now.b, now.n) == 0);
    free(b);
    model_free(&m);
    free(disk.b);
    free(now.b);
}
static int64_t file_time(const char *path)
{
    blob b = {0};
    model m;
    CHECK(get_file(path, &b));
    model_read(b.b, b.n, &m);
    int64_t t = m.time_ns;
    model_free(&m);
    free(b.b);
    return t;
}

/* ---- the bytes ------------------------------------------------------------------------- */

static void t_bytes_small(void)
{
    text x;
    blob want = {0}, got = {0};
    text_open(&x, at("p"), FIRST, FIRST_N, 100);
    type(&x, FIRST_N, 0, "X", 1);
    type(&x, 0, 2, "yz", 2);
    type(&x, 1, 3, NULL, 0);
    recover_identity saved = crc_id("abc", 3);
    recover_save_begin(&x.r);
    CHECK(recover_save_record(&x.r, at("p"), &saved));
    recover_save_end(&x.r, NULL);
    CHECK(get_file(id_path(x.r.id, ""), &got));
    int64_t made = file_time(id_path(x.r.id, ""));
    CHECK(made > INT64_C(1577836800000000000)); /* (P) after 2020-01-01 */
    blob_header(&want, &x.base.id, made, at("p"));
    size_t r = rec_open(&want, M_TEXT);
    run_bytes(&want, "abcdefghijklmnopX", FIRST_N + 1);
    rec_close(&want, r);
    rec_close(&want, edit_open(&want, 0, 0, FIRST_N + 1));
    r = edit_open(&want, 0, 2, 2);
    run_bytes(&want, "yz", 2);
    rec_close(&want, r);
    rec_close(&want, edit_open(&want, 1, 3, 1));
    blob_saved(&want, 4, &saved, at("p"));
    CHECK(blob_is(&got, want.b, want.n));
    /* (P) 0xe3069283 is CRC32C of "123456789", the catalogue's check value. */
    CHECK(model_crc((const uint8_t *)"123456789", 9) == 0xe3069283u);
    text_close(&x);
    free(want.b);
    free(got.b);
}

static void t_bytes_on_base(void)
{
    text x;
    blob want = {0}, got = {0};
    text_open(&x, at("p"), FIRST, FIRST_N, 0);
    type(&x, 4, 0, "+", 1);
    type(&x, 0, FIRST_N + 1, NULL, 0);
    CHECK(x.r.on_base);
    /* An undo brings the pieces back: a range, a byte of ours, a range. */
    piece_span back[] = {{0, 4}, {PIECE_SPAN_ADD, 1}, {4, FIRST_N - 4}};
    CHECK(piece_replace_spans(x.t, 0, 0, back, NULL, 3) == PIECE_OK);
    recover_edit(&x.r, 0, 0, FIRST_N + 1, 0, piece_tree_view(x.t));
    file_holds_text(&x);
    /* After a save's snapshot nothing is a range any more, wanted or not. */
    recover_save_begin(&x.r);
    recover_save_end(&x.r, NULL);
    bring_back(&x, 0, 2, 3);
    CHECK(get_file(id_path(x.r.id, ""), &got));
    blob_header(&want, &x.base.id, file_time(id_path(x.r.id, "")), at("p"));
    size_t r = rec_open(&want, M_TEXT);
    run_base(&want, 0, FIRST_N);
    rec_close(&want, r);
    r = edit_open(&want, 4, 0, 5);
    run_bytes(&want, "+", 1);
    rec_close(&want, r);
    rec_close(&want, edit_open(&want, 0, FIRST_N + 1, 0));
    r = edit_open(&want, 0, 0, 0);
    run_base(&want, 0, 4);
    run_bytes(&want, "+", 1);
    run_base(&want, 4, FIRST_N - 4);
    rec_close(&want, r);
    r = edit_open(&want, 0, 0, 3);
    run_bytes(&want, "cde", 3);
    rec_close(&want, r);
    CHECK(blob_is(&got, want.b, want.n));
    text_close(&x);
    free(want.b);
    free(got.b);
}

/* A file of every record type, and the ends of its records. */
static size_t sample(blob *o, size_t ends[8])
{
    recover_identity base = crc_id(FIRST, FIRST_N), saved = crc_id("zzz", 3);
    size_t n = 0;
    o->n = 0;
    blob_header(o, &base, 77, "/some/where");
    ends[n++] = o->n;
    size_t r = rec_open(o, M_TEXT);
    run_base(o, 0, FIRST_N);
    rec_close(o, r);
    ends[n++] = o->n;
    r = edit_open(o, 3, 2, 4);
    run_bytes(o, "Q", 1);
    run_base(o, 0, 2);
    rec_close(o, r);
    ends[n++] = o->n;
    blob_saved(o, 2, &saved, "/some/where");
    ends[n++] = o->n;
    r = edit_open(o, 0, 1, 1);
    run_bytes(o, "literal", 7);
    rec_close(o, r);
    ends[n++] = o->n;
    return n;
}

/* recover_read says what the second reader says. */
static bool read_alike(const blob *b, recover_summary *s)
{
    model m;
    model_read(b->b, b->n, &m);
    bool readable = recover_read(b->b, b->n, s);
    CHECK(readable == m.readable && s->records == m.records && s->end == m.end && s->damaged == m.damaged);
    if (readable) CHECK(s->length == m.text.length && s->caret == m.caret && s->needs_base == m.needs_base);
    model_free(&m);
    return readable;
}

static void t_read_cut(void)
{
    blob whole = {0};
    size_t ends[8], n = sample(&whole, ends);
    recover_summary s;
    for (size_t cut = 0; cut <= whole.n; cut++) {
        size_t records = 0;
        while (records < n && ends[records] <= cut) records++;
        /* On its own heap block, so that a sanitizer sees one byte too many. */
        blob b = {0};
        blob_put(&b, whole.b, cut);
        b.b = realloc(b.b, cut + (cut == 0));
        CHECK(b.b != NULL);
        CHECK(read_alike(&b, &s) == (records >= 2));
        CHECK(s.records == records && !s.damaged);
        free(b.b);
        /* A file system may have put zeros where the end is missing. */
        b = (blob){0};
        blob_put(&b, whole.b, cut);
        uint8_t zeros[40] = {0};
        blob_put(&b, zeros, sizeof zeros);
        (void)read_alike(&b, &s);
        CHECK(s.records == records || (s.records == records + 1 && whole.b[ends[records] - 1] == 0));
        CHECK(!s.damaged);
        free(b.b);
    }
    free(whole.b);
}

static void t_read_flipped(void)
{
    blob b = {0};
    size_t ends[8], n = sample(&b, ends);
    recover_summary s;
    for (size_t i = 0; i < b.n; i++)
        for (int bit = 0; bit < 8; bit++) {
            size_t in = 0;
            while (ends[in] <= i) in++;
            b.b[i] ^= (uint8_t)(1 << bit);
            CHECK(read_alike(&b, &s) == (in >= 2));
            CHECK(s.records == in); /* nothing of the broken record or behind it */
            if (in + 1 < n) CHECK(s.damaged || (i - (in > 0 ? ends[in - 1] : 0)) < 8);
            b.b[i] ^= (uint8_t)(1 << bit);
        }
    free(b.b);
}

/* Records with a right CRC that say what cannot be. */
static void t_read_nonsense(void)
{
    static const struct { const char *what; int variant; } rows[] = {
        {"offset behind the end", 0}, {"removes too much", 1}, {"caret behind the end", 2},
        {"range outside BASE", 3}, {"run longer than the record", 4}, {"empty run", 5},
        {"a second TEXT", 6}, {"a second HEADER", 7}, {"an unknown type", 8},
        {"SAVED of a record to come", 9}, {"SAVED of the header", 10}, {"SAVED with no path", 11},
        {"range after a SAVED", 12}, {"a run of 2^62", 13}, {"range wraps", 14}, {"half a run word", 15},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        blob b = {0};
        size_t ends[8], r = 0;
        recover_summary s;
        recover_identity id = crc_id("zzz", 3);
        (void)sample(&b, ends);
        b.n = ends[1];
        switch (rows[i].variant) {
        case 0: r = edit_open(&b, FIRST_N + 1, 0, 0); break;
        case 1: r = edit_open(&b, FIRST_N, 1, 0); break;
        case 2: r = edit_open(&b, 0, 0, FIRST_N + 1); break;
        case 3: r = edit_open(&b, 0, 0, 0); run_base(&b, 1, FIRST_N); break;
        case 4: r = edit_open(&b, 0, 0, 0); blob_int(&b, 9, 8); blob_put(&b, "x", 1); break;
        case 5: r = edit_open(&b, 0, 0, 0); blob_int(&b, 0, 8); break;
        case 6: r = rec_open(&b, M_TEXT); break;
        case 7: blob_header(&b, &id, 1, "/a"); break;
        case 8: r = rec_open(&b, 5); break;
        case 9: blob_saved(&b, 2, &id, "/a"); break;
        case 10: blob_saved(&b, 0, &id, "/a"); break;
        case 11: blob_saved(&b, 1, &id, ""); break;
        case 12: blob_saved(&b, 1, &id, "/a"); r = edit_open(&b, 0, 0, 0); run_base(&b, 0, 1); break;
        case 13: r = edit_open(&b, 0, 0, 0); blob_int(&b, UINT64_C(1) << 62, 8); break;
        case 14: r = edit_open(&b, 0, 0, 0); run_base(&b, UINT64_MAX, 1); break;
        case 15: r = edit_open(&b, 0, 0, 0); blob_int(&b, 1, 4); break;
        default: CHECK(false);
        }
        if (r != 0) rec_close(&b, r);
        cur = rows[i].what;
        CHECK(read_alike(&b, &s) && s.damaged);
        CHECK(s.records == (rows[i].variant == 12 ? 3u : 2u) && s.length == FIRST_N);
        free(b.b);
    }
    cur = "t_read_nonsense";
    /* Headers nobody wrote. */
    for (int v = 0; v < 4; v++) {
        blob b = {0};
        recover_summary s;
        recover_identity id = crc_id("zzz", 3);
        if (v == 1) id.kind = (recover_identity_kind)3;
        if (v == 2) id.size = UINT64_MAX;
        blob_header(&b, &id, 1, v == 3 ? "relative" : "/a");
        if (v == 0) { b.b[12] = 2; b.n -= 4; blob_int(&b, model_crc(b.b, b.n), 4); }
        rec_close(&b, rec_open(&b, M_TEXT));
        CHECK(!read_alike(&b, &s) && s.damaged && s.records == 0);
        free(b.b);
    }
}

/* ---- every operation and its failures ----------------------------------------------- */

static void t_birth_failures(void)
{
    static const call each[] = {C_CREATE, C_LOCK, C_WRITE, C_RENAME};
    for (size_t i = 0; i < sizeof each / sizeof *each; i++) {
        text x;
        text_open(&x, at("p"), FIRST, FIRST_N, i % 2 == 0 ? 100 : 0);
        refused = each[i];
        type(&x, 0, 0, "1", 1);
        CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_DISK && x.r.error != OS_OK);
        CHECK(!exists(id_path(x.r.id, "")) && recover_wants_rebuild(&x.r));
        /* OFF: no call at all. */
        calls_reset();
        type(&x, 1, 0, "2", 1);
        CHECK(called == 0);
        rebuild(&x);
        CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_DISK);
        refused = C_NONE;
        rebuild(&x);
        file_holds_text(&x);
        type(&x, 5, 1, "three", 5);
        file_holds_text(&x);
        text_close(&x);
    }
}

static void t_append_failure(void)
{
    text x;
    blob before = {0}, after = {0};
    text_open(&x, at("p"), FIRST, FIRST_N, 100);
    type(&x, 0, 0, "1", 1);
    refused = C_WRITE;
    type(&x, 0, 0, "2", 1);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_DISK && x.r.error == OS_E_NOSPC);
    CHECK(get_file(id_path(x.r.id, ""), &before));
    /* The disk has room again: still nothing goes behind the hole. */
    refused = C_NONE;
    type(&x, 0, 0, "3", 1);
    CHECK(get_file(id_path(x.r.id, ""), &after) && blob_is(&after, before.b, before.n));
    recover_summary s;
    CHECK(read_alike(&after, &s) && !s.damaged && s.length == FIRST_N + 1);
    rebuild(&x);
    file_holds_text(&x);
    /* The order of a rebuild: BASE and its directory durable, the new file made,
     * locked, written and synced; then the edits meanwhile, and its name. */
    CHECK(refused == C_NONE);
    calls_reset();
    recover_sync_done(&x.r, OS_E_IO);
    CHECK(x.r.state == RECOVER_OFF && x.r.error == OS_E_IO);
    rebuild(&x);
    CHECK(strcmp(calls, "sdclwswr") == 0);
    text_close(&x);
    free(before.b);
    free(after.b);
}

static void t_rebuild(void)
{
    static const call each[] = {C_CREATE, C_LOCK, C_WRITE, C_SYNC, C_DIRSYNC, C_RENAME};
    text x;
    text_open(&x, at("p"), FIRST, FIRST_N, 0);
    type(&x, 0, 0, "1", 1);
    for (size_t i = 0; i < sizeof each / sizeof *each; i++) {
        recover_sync_done(&x.r, OS_E_IO);
        begin(&x);
        type(&x, 3, 2, "abc", 3);
        refused = each[i];
        recover_rebuild_run(&x.r);
        recover_rebuild_end(&x.r, piece_tree_view(x.t));
        CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_DISK && recover_wants_rebuild(&x.r));
        CHECK(exists(id_path(x.r.id, ""))); /* the old one is as it was */
        refused = C_NONE;
        rebuild(&x);
        file_holds_text(&x);
    }
    /* Edits before, over, inside and behind one another make one replacement. */
    recover_sync_done(&x.r, OS_E_IO);
    begin(&x);
    type(&x, 8, 2, "12345", 5);
    type(&x, 10, 1, NULL, 0);
    recover_rebuild_run(&x.r);
    type(&x, 2, 7, "Z", 1);
    type(&x, 14, 0, "end", 3);
    type(&x, 0, 1, NULL, 0);
    recover_rebuild_end(&x.r, piece_tree_view(x.t));
    file_holds_text(&x);
    /* None at all: the caret of the snapshot. */
    recover_sync_done(&x.r, OS_E_IO);
    rebuild(&x);
    file_holds_text(&x);
    blob b = {0};
    recover_summary s;
    CHECK(get_file(id_path(x.r.id, ""), &b) && read_alike(&b, &s) && s.caret == 3 && s.records == 3);
    /* Clean again, or discarded, while it ran. */
    recover_sync_done(&x.r, OS_E_IO);
    begin(&x);
    recover_rebuild_run(&x.r);
    CHECK(exists(id_path(x.r.id, ".tmp")));
    text_close(&x);
    free(b.b);
}

static void t_too_large(void)
{
    static uint8_t big[RECOVER_APPEND_MAX + 1];
    memset(big, 'b', sizeof big);
    text x;
    text_open(&x, at("p"), FIRST, FIRST_N, 0);
    type(&x, 0, 0, "1", 1);
    /* (P) 48 = 16 + 24 + 8: the frame, the edit's own words, the run's length. */
    type(&x, 0, 0, big, RECOVER_APPEND_MAX - 48);
    CHECK(x.r.state == RECOVER_CURRENT);
    type(&x, 0, 0, big, RECOVER_APPEND_MAX - 47);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_RECORD && recover_wants_rebuild(&x.r));
    rebuild(&x);
    file_holds_text(&x);
    /* Edits during a rebuild may be too many as well: it is tried again. */
    recover_sync_done(&x.r, OS_E_IO);
    begin(&x);
    type(&x, 0, 0, big, sizeof big);
    recover_rebuild_run(&x.r);
    recover_rebuild_end(&x.r, piece_tree_view(x.t));
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_RECORD);
    rebuild(&x);
    file_holds_text(&x);
    text_close(&x);
    /* A new file has its text in the one write. */
    text_open(&x, at("p"), big, sizeof big, RECOVER_SELF_CONTAINED_LIMIT);
    type(&x, 0, 0, "1", 1);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_RECORD);
    rebuild(&x);
    CHECK(x.r.state == RECOVER_CURRENT);
    text_close(&x);
}

static void t_too_many_literal_bytes(void)
{
    text x;
    text_open(&x, at("p"), FIRST, FIRST_N, 0);
    x.dir.literal_max = 8;
    type(&x, 0, 0, "123456789", 9);
    CHECK(x.r.state == RECOVER_CURRENT);
    recover_sync_done(&x.r, OS_E_IO);
    rebuild(&x);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_SIZE && !recover_wants_rebuild(&x.r));
    /* OFF until the next save, and not longer. */
    blob now = {0};
    text_bytes(x.t, &now);
    recover_save_begin(&x.r);
    recover_base next = base_at(at("p"), now.b, now.n, RECOVER_BASE_WHOLE);
    CHECK(!recover_save_record(&x.r, next.path, &next.id));
    type(&x, 0, 20, NULL, 0);
    recover_save_end(&x.r, &next);
    CHECK(x.r.state == RECOVER_OFF && recover_wants_rebuild(&x.r));
    rebuild(&x);
    file_holds_text(&x);
    text_close(&x);
    free(now.b);
}

static void t_leftover_tmp(void)
{
    text x;
    text_open(&x, at("p"), FIRST, FIRST_N, 100);
    const char *tmp = id_path(x.r.id, ".tmp");
    char keep[512];
    (void)snprintf(keep, sizeof keep, "%s", tmp);
    /* Ours, from a failure whose unlink failed too: taken over, emptied first. */
    put_file(keep, "an older and longer one.................................................."
                   "........................................................................", 140);
    type(&x, 0, 0, "1", 1);
    file_holds_text(&x);
    CHECK(!exists(keep));
    /* Somebody holds it, a Start that is about to delete it: not touched. */
    put_file(keep, "held", 4);
    os_file other = {open(keep, O_RDWR)};
    CHECK(__real_os_file_try_lock(&other, OS_LOCK_EXCLUSIVE) == OS_OK);
    recover_sync_done(&x.r, OS_E_IO);
    rebuild(&x);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_DISK && x.r.error == OS_E_BUSY);
    blob b = {0};
    CHECK(get_file(keep, &b) && blob_is(&b, "held", 4));
    os_file_close(&other);
    rebuild(&x);
    file_holds_text(&x);
    /* The name went before the rename: never the old bytes under it. */
    recover_sync_done(&x.r, OS_E_IO);
    begin(&x);
    recover_rebuild_run(&x.r);
    CHECK(unlink(keep) == 0);
    recover_rebuild_end(&x.r, piece_tree_view(x.t));
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_DISK);
    text_close(&x);
    free(b.b);
}

static void t_remove_and_lock(void)
{
    text x;
    text_open(&x, at("p"), FIRST, FIRST_N, 100);
    CHECK(recover_remove(&x.r) == OS_OK && called == 0); /* clean: nothing there */
    type(&x, 0, 0, "1", 1);
    CHECK(held_by_other(x.r.id));
    recover_sync_done(&x.r, OS_E_IO);
    rebuild(&x);
    CHECK(held_by_other(x.r.id));
    refused = C_UNLINK;
    CHECK(recover_remove(&x.r) == OS_E_IO && x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_DISK);
    CHECK(held_by_other(x.r.id));
    begin(&x);
    recover_rebuild_run(&x.r);
    CHECK(recover_remove(&x.r) == OS_E_IO && x.r.state == RECOVER_OFF && x.r.job.text == NULL);
    refused = C_NONE;
    watch_unlink = true;
    CHECK(recover_remove(&x.r) == OS_OK && x.r.state == RECOVER_NONE);
    watch_unlink = false;
    /* Somebody deleted it: that is what we wanted. */
    type(&x, 0, 0, "2", 1);
    CHECK(unlink(id_path(x.r.id, "")) == 0);
    text_close(&x);
}

static void t_sync(void)
{
    text x;
    text_open(&x, at("p"), FIRST, FIRST_N, 100);
    type(&x, 0, 0, "1", 1);
    calls_reset();
    CHECK(recover_sync(&x.r) == OS_OK && strcmp(calls, "sd") == 0);
    recover_sync_done(&x.r, OS_OK);
    CHECK(x.r.state == RECOVER_CURRENT);
    static const call each[] = {C_SYNC, C_DIRSYNC};
    for (size_t i = 0; i < 2; i++) {
        refused = each[i];
        os_err e = recover_sync(&x.r);
        CHECK(e == OS_E_IO);
        recover_sync_done(&x.r, e);
        CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_DISK && x.r.error == OS_E_IO);
        refused = C_NONE;
        rebuild(&x);
    }
    text_close(&x);
}

static void t_save(void)
{
    text x;
    blob now = {0};
    text_open(&x, at("p"), FIRST, FIRST_N, 0);
    /* A clean text that is edited while it is saved: OFF at once, no file. */
    recover_save_begin(&x.r);
    calls_reset();
    type(&x, 0, 0, "1", 1);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_SAVING && called == 0);
    CHECK(!recover_wants_rebuild(&x.r)); /* not before the save has ended */
    CHECK(!recover_save_record(&x.r, x.base.path, &x.base.id));
    recover_save_end(&x.r, NULL);
    CHECK(recover_wants_rebuild(&x.r));
    rebuild(&x);
    file_holds_text(&x);
    /* Its SAVED cannot be appended: it goes on without, and the old file goes. */
    text_bytes(x.t, &now);
    recover_base next = base_at(at("p"), now.b, now.n, RECOVER_BASE_WHOLE);
    recover_save_begin(&x.r);
    refused = C_WRITE;
    CHECK(!recover_save_record(&x.r, next.path, &next.id));
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_DISK);
    refused = C_NONE;
    CHECK(exists(id_path(x.r.id, "")));
    recover_save_end(&x.r, &next);
    CHECK(!exists(id_path(x.r.id, "")) && x.r.state == RECOVER_OFF);
    CHECK(recover_remove(&x.r) == OS_OK && x.r.state == RECOVER_NONE);
    /* The same when it cannot be synced. */
    type(&x, 0, 0, "2", 1);
    CHECK(x.r.on_base); /* all of the file just saved */
    recover_save_begin(&x.r);
    CHECK(recover_save_record(&x.r, next.path, &next.id));
    recover_sync_done(&x.r, OS_E_IO);
    recover_save_end(&x.r, &next);
    CHECK(!exists(id_path(x.r.id, "")));
    /* A failed one leaves everything; a second in one file counts its records. */
    CHECK(recover_remove(&x.r) == OS_OK);
    type(&x, 0, 0, "3", 1);
    recover_save_begin(&x.r);
    recover_save_end(&x.r, NULL);
    CHECK(x.r.state == RECOVER_CURRENT);
    recover_save_begin(&x.r);
    type(&x, 0, 0, "4", 1);
    CHECK(x.r.save_k == 2);
    CHECK(recover_save_record(&x.r, next.path, &next.id));
    recover_save_end(&x.r, &next);
    CHECK(x.r.state == RECOVER_CURRENT && exists(id_path(x.r.id, "")));
    text_close(&x);
    free(now.b);
}

static void t_base_replaced(void)
{
    text x;
    text_open(&x, at("p"), FIRST, FIRST_N, 0);
    type(&x, 0, 0, "1", 1);
    recover_base_replaced(&x.r);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_REPLACED);
    rebuild(&x);
    CHECK(!x.r.on_base);
    file_holds_text(&x);
    recover_base_replaced(&x.r); /* a file that needs no BASE */
    CHECK(x.r.state == RECOVER_CURRENT);
    text_close(&x);
    /* During a rebuild, and during a save. */
    text_open(&x, at("p"), FIRST, FIRST_N, 0);
    type(&x, 0, 0, "1", 1);
    recover_sync_done(&x.r, OS_E_IO);
    begin(&x);
    recover_rebuild_run(&x.r);
    recover_base_replaced(&x.r);
    recover_rebuild_end(&x.r, piece_tree_view(x.t));
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_REPLACED);
    text_close(&x);
    text_open(&x, at("p"), FIRST, FIRST_N, 0);
    type(&x, 0, 0, "1", 1);
    recover_save_begin(&x.r);
    recover_base_replaced(&x.r);
    CHECK(x.r.state == RECOVER_CURRENT); /* the save may give it a file again */
    recover_save_end(&x.r, NULL);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_REPLACED);
    text_close(&x);
}

static void nothing(void *ctx) { (void)ctx; }

static void t_source_fails(void)
{
    /* (P) Two pages, so that one can go away. */
    size_t page = (size_t)getpagesize();
    uint8_t *b = malloc(2 * page);
    CHECK(b != NULL);
    memset(b, 'm', 2 * page);
    text x;
    text_open(&x, at("m"), b, 2 * page, 0);
    piece_close(x.t);
    os_file f = {open(at("m"), O_RDWR)};
    os_map map;
    piece_backing back = {.len = 2 * page, .acquire = nothing, .release = nothing};
    CHECK(f.fd >= 0 && os_map_file(&map, &f, 0, 2 * page) == OS_OK);
    CHECK(os_fault_register(&map, &back.fault) == OS_OK);
    back.bytes = map.addr;
    CHECK(piece_open_mapped(reserve, &back, &x.t) == PIECE_OK);
    type(&x, 0, 0, "1", 1);
    CHECK(x.r.state == RECOVER_CURRENT);
    recover_save_begin(&x.r); /* from here on runs are literal, and read the map */
    recover_save_end(&x.r, NULL);
    CHECK(ftruncate(f.fd, (off_t)page) == 0);
    bring_back(&x, 0, page + 5, 10);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_SOURCE);
    recover_base_replaced(&x.r);
    rebuild(&x);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_SOURCE);
    CHECK(!exists(id_path(x.r.id, ".tmp")));
    text_close(&x);
    os_fault_retire(back.fault);
    os_unmap(&map);
    os_file_close(&f);
    free(b);
}

/* ---- Start --------------------------------------------------------------------------- */

static const char ID[] = "00112233445566778899aabb";
static recover_dir sd;
static recover_found found;
static piece_tree *shown;

static recover_case take(const blob *b)
{
    put_file(id_path(ID, ""), b->b, b->n);
    CHECK(recover_take(&sd, ID, &found) == OS_OK);
    return found.what;
}
static void open_source(void)
{
    file_expectation now;
    blob src = {0};
    bool has = found.source[0] != '\0';
    if (has) {
        CHECK(get_file(found.source, &src));
        CHECK(file_expectation_observe_path(found.source, &now, NULL) == FILE_OK);
    }
    CHECK(piece_open_copy(reserve, src.b, src.n, &shown) == PIECE_OK);
    CHECK(recover_replay(&found, shown, has ? &now : NULL) == RECOVER_REPLAYED);
    free(src.b);
}
static void shows(const char *want)
{
    blob got = {0};
    open_source();
    text_bytes(shown, &got);
    CHECK(blob_is(&got, want, strlen(want)));
    free(got.b);
    piece_close(shown);
}
static void put_down(void)
{
    recover_found_free(&found);
    (void)unlink(id_path(ID, ""));
}

/* HEADER on path, whose file is FIRST; TEXT, literal or not; one edit, a "1" in
 * front. */
static void unsaved(blob *b, const char *path, bool on_base)
{
    recover_identity id = {.kind = RECOVER_ID_NONE};
    if (path[0] != '\0') id = crc_id(FIRST, FIRST_N);
    b->n = 0;
    blob_header(b, &id, 9, path);
    size_t r = rec_open(b, M_TEXT);
    if (on_base) run_base(b, 0, FIRST_N);
    else run_bytes(b, FIRST, FIRST_N);
    rec_close(b, r);
    r = edit_open(b, 0, 0, 1);
    run_bytes(b, "1", 1);
    rec_close(b, r);
}
static void add_edit(blob *b, const char *bytes)
{
    size_t r = edit_open(b, 0, 0, 1);
    run_bytes(b, bytes, strlen(bytes));
    rec_close(b, r);
}

static void t_start_cases(void)
{
    char p[512], q[512];
    blob b = {0};
    (void)snprintf(p, sizeof p, "%s", at("p"));
    (void)snprintf(q, sizeof q, "%s", at("q"));
    CHECK(recover_dir_open(&sd, root, UINT64_C(1) << 21) == OS_OK);
    for (int on_base = 0; on_base < 2; on_base++) {
        unsaved(&b, p, on_base == 1);
        put_file(p, FIRST, FIRST_N); /* its file is there */
        CHECK(take(&b) == RECOVER_UNSAVED && strcmp(found.path, p) == 0 && !found.damaged);
        CHECK(strcmp(found.source, p) == 0 && found.caret == 1 && found.time_ns == 9);
        CHECK(found.base.use == RECOVER_BASE_RANGES && strcmp(found.base.path, p) == 0);
        shows("1abcdefghijklmnop");
        CHECK(found.what == RECOVER_UNSAVED);
        put_down();
        put_file(p, "1abcdefghijklmnop", 17); /* it holds the text already */
        if (on_base == 0) {
            CHECK(take(&b) == RECOVER_BESIDE);
            shows("1abcdefghijklmnop");
            CHECK(found.what == RECOVER_SAME);
            calls_reset();
            CHECK(recover_found_remove(&sd, &found) == OS_OK && strcmp(calls, "sdu") == 0);
            CHECK(!exists(id_path(ID, "")));
            put_down();
        }
        put_file(p, "another", 7); /* another version */
        CHECK(take(&b) == (on_base == 1 ? RECOVER_LOST : RECOVER_BESIDE) && strcmp(found.path, p) == 0);
        if (on_base == 0) {
            CHECK(found.base.use == RECOVER_BASE_GONE && found.source[0] == '\0');
            shows("1abcdefghijklmnop");
            CHECK(found.what == RECOVER_BESIDE);
        }
        put_down();
        CHECK(unlink(p) == 0); /* no file */
        CHECK(take(&b) == (on_base == 1 ? RECOVER_LOST : RECOVER_UNSAVED));
        if (on_base == 0) shows("1abcdefghijklmnop");
        put_down();
    }
    unsaved(&b, "", false);
    CHECK(take(&b) == RECOVER_UNSAVED && found.path[0] == '\0');
    shows("1abcdefghijklmnop");
    put_down();

    /* A SAVED whose file is there, then an edit; it needs no BASE. */
    unsaved(&b, p, true);
    recover_identity id = crc_id("1abcdefghijklmnop", 17);
    blob_saved(&b, 2, &id, p);
    put_file(p, "1abcdefghijklmnop", 17);
    CHECK(take(&b) == RECOVER_UNSAVED);
    shows("1abcdefghijklmnop");
    CHECK(found.what == RECOVER_SAME);
    put_down();
    add_edit(&b, "2");
    CHECK(take(&b) == RECOVER_UNSAVED && found.base.id.size == 17);
    shows("21abcdefghijklmnop");
    CHECK(found.what == RECOVER_UNSAVED);
    put_down();
    /* The rename did not happen: from TEXT. */
    put_file(p, FIRST, FIRST_N);
    CHECK(take(&b) == RECOVER_UNSAVED && found.base.id.size == FIRST_N);
    shows("21abcdefghijklmnop");
    put_down();
    /* Of two the newer one that is there. */
    recover_identity id2 = crc_id("21abcdefghijklmnop", 18);
    blob_saved(&b, 4, &id2, p);
    add_edit(&b, "3");
    CHECK(take(&b) == RECOVER_UNSAVED && found.base.id.size == FIRST_N);
    shows("321abcdefghijklmnop");
    put_down();
    put_file(p, "21abcdefghijklmnop", 18);
    CHECK(take(&b) == RECOVER_UNSAVED && found.base.id.size == 18);
    shows("321abcdefghijklmnop");
    put_down();

    /* A Save As that did not happen, or did and was replaced: named after it. */
    unsaved(&b, p, true);
    blob_saved(&b, 2, &id, q);
    put_file(p, FIRST, FIRST_N);
    CHECK(take(&b) == RECOVER_BESIDE && strcmp(found.path, q) == 0 && strcmp(found.source, p) == 0);
    shows("1abcdefghijklmnop");
    CHECK(found.what == RECOVER_BESIDE && found.base.use == RECOVER_BASE_GONE);
    put_down();
    put_file(q, "1abcdefghijklmnop", 17); /* it did */
    CHECK(take(&b) == RECOVER_UNSAVED && strcmp(found.path, q) == 0 && strcmp(found.base.path, q) == 0);
    shows("1abcdefghijklmnop");
    CHECK(found.what == RECOVER_SAME);
    put_down();

    /* A SAVED that lies about its text is not used. */
    unsaved(&b, p, false);
    recover_identity lie = crc_id("xx", 2);
    blob_saved(&b, 1, &lie, p);
    put_file(p, "xx", 2);
    CHECK(take(&b) == RECOVER_BESIDE);
    shows("1abcdefghijklmnop");
    put_down();

    /* A mapped file is known by inode, size and mtime, without being read. */
    os_stat st;
    put_file(p, FIRST, FIRST_N);
    CHECK(os_stat_path(p, 0, &st) == OS_OK);
    recover_identity inode = recover_id_inode(&st);
    for (int touched = 0; touched < 2; touched++) {
        b.n = 0;
        inode.mtime_ns += touched;
        blob_header(&b, &inode, 9, p);
        size_t r = rec_open(&b, M_TEXT);
        run_base(&b, 0, FIRST_N);
        rec_close(&b, r);
        CHECK(take(&b) == (touched == 1 ? RECOVER_LOST : RECOVER_UNSAVED));
        put_down();
    }
    /* A directory stands at the path: in the way, and no file of ours. */
    unsaved(&b, root, false);
    CHECK(take(&b) == RECOVER_BESIDE);
    put_down();
    free(b.b);
    recover_dir_close(&sd);
}

static void t_start_damage(void)
{
    blob b = {0};
    char p[512], kept[128];
    (void)snprintf(p, sizeof p, "%s", at("p"));
    put_file(p, FIRST, FIRST_N);
    CHECK(recover_dir_open(&sd, root, UINT64_C(1) << 21) == OS_OK);
    /* No whole TEXT: it promised nothing and goes silently. */
    static const uint8_t none[1] = {0};
    blob_put(&b, none, 0);
    CHECK(take(&b) == RECOVER_NOT_OURS && !exists(id_path(ID, "")));
    unsaved(&b, p, false);
    b.n = 60;
    CHECK(take(&b) == RECOVER_NOT_OURS && !exists(id_path(ID, "")));
    /* Unless what is there is damage. */
    unsaved(&b, p, false);
    b.b[20] ^= 1;
    CHECK(take(&b) == RECOVER_LOST && found.damaged && exists(id_path(ID, "")));
    CHECK(recover_found_keep(&sd, &found) == OS_OK);
    CHECK(!exists(id_path(ID, "")) && snprintf(kept, sizeof kept, "recover/%s", found.kept) > 0 && exists(at(kept)));
    recover_ids ids;
    CHECK(recover_list(&sd, &ids) == OS_OK && ids.count == 0); /* a kept file is not looked at again */
    recover_ids_free(&ids);
    CHECK(unlink(at(kept)) == 0);
    put_down();
    /* A bad record in the middle: what came before, under a new id, and the file
     * is kept after that text has its own. */
    unsaved(&b, p, false);
    size_t whole = b.n;
    add_edit(&b, "2");
    b.b[whole + 40] ^= 1;
    add_edit(&b, "3");
    CHECK(take(&b) == RECOVER_UNSAVED && found.damaged);
    open_source();
    text x = {.t = shown};
    recover_found_adopt(&found, &x.r, &sd, NULL);
    CHECK(x.r.state == RECOVER_OFF && x.r.why == RECOVER_WHY_FOUND && strcmp(x.r.id, ID) != 0);
    rebuild(&x);
    file_holds_text(&x);
    CHECK(exists(id_path(ID, "")) && recover_found_keep(&sd, &found) == OS_OK);
    CHECK(snprintf(kept, sizeof kept, "recover/%s", found.kept) > 0 && unlink(at(kept)) == 0);
    recover_found_free(&found);
    CHECK(recover_remove(&x.r) == OS_OK);
    piece_close(shown);
    /* Damaged, and what is left equals the file: nothing to show, one to keep. */
    unsaved(&b, p, false);
    b.b[b.n - 30] ^= 1;
    add_edit(&b, "3");
    CHECK(take(&b) == RECOVER_UNSAVED && found.damaged);
    shows(FIRST);
    CHECK(found.what == RECOVER_LOST);
    put_down();
    free(b.b);
    recover_dir_close(&sd);
}

static void t_start_calls(void)
{
    blob b = {0};
    char p[512];
    (void)snprintf(p, sizeof p, "%s", at("p"));
    put_file(p, FIRST, FIRST_N);
    CHECK(recover_dir_open(&sd, root, UINT64_C(1) << 21) == OS_OK);
    unsaved(&b, p, true);
    /* Another editor's: held, or gone. */
    put_file(id_path(ID, ""), b.b, b.n);
    os_file other = {open(id_path(ID, ""), O_RDWR)};
    CHECK(__real_os_file_try_lock(&other, OS_LOCK_EXCLUSIVE) == OS_OK);
    CHECK(recover_take(&sd, ID, &found) == OS_OK && found.what == RECOVER_NOT_OURS);
    os_file_close(&other);
    CHECK(exists(id_path(ID, "")) && unlink(id_path(ID, "")) == 0);
    CHECK(recover_take(&sd, ID, &found) == OS_OK && found.what == RECOVER_NOT_OURS);
    /* The file changes between take and replay. */
    CHECK(take(&b) == RECOVER_UNSAVED);
    file_expectation now;
    put_file(p, "changed meanwhile", 17);
    CHECK(file_expectation_observe_path(p, &now, NULL) == FILE_OK);
    piece_tree *t;
    CHECK(piece_open_copy(reserve, (const uint8_t *)"changed meanwhile", 17, &t) == PIECE_OK);
    CHECK(recover_replay(&found, t, &now) == RECOVER_CHANGED);
    piece_close(t);
    recover_found_free(&found);
    CHECK(exists(id_path(ID, ""))); /* taken again, or left for later */
    /* SAME, and the user's file cannot be synced: it stays. */
    put_file(p, "1abcdefghijklmnop", 17);
    unsaved(&b, p, false);
    CHECK(take(&b) == RECOVER_BESIDE);
    shows("1abcdefghijklmnop");
    refused = C_SYNC;
    CHECK(found.what == RECOVER_SAME && recover_found_remove(&sd, &found) == OS_E_IO);
    refused = C_NONE;
    CHECK(exists(id_path(ID, "")));
    put_down();
    /* Adopted under another name: same id, still locked, literal, then rebuilt. */
    put_file(p, "another", 7);
    CHECK(take(&b) == RECOVER_BESIDE);
    open_source();
    text x = {.t = shown};
    char name[600];
    (void)snprintf(name, sizeof name, "%s.recovered", p);
    recover_found_adopt(&found, &x.r, &sd, name);
    recover_found_free(&found);
    CHECK(strcmp(x.r.id, ID) == 0 && strcmp(x.r.base.path, name) == 0 && held_by_other(ID));
    CHECK(x.r.state == RECOVER_OFF && recover_wants_rebuild(&x.r));
    rebuild(&x);
    file_holds_text(&x);
    CHECK(get_file(id_path(ID, ""), &b));
    recover_summary s;
    CHECK(recover_read(b.b, b.n, &s) && strcmp(s.path, name) == 0 && s.base.kind == RECOVER_ID_NONE && !s.needs_base);
    CHECK(recover_remove(&x.r) == OS_OK);
    piece_close(shown);

    /* The list: ids only; a `.tmp` that nobody holds goes. */
    recover_ids ids;
    CHECK(recover_list(&sd, &ids) == OS_OK && ids.count == 0);
    recover_ids_free(&ids);
    static const char *const names[] = {"00112233445566778899aabb", "00112233445566778899aabc", "00112233445566778899aabb.kept",
                                        "00112233445566778899AABB", "short", "00112233445566778899aabbc"};
    for (size_t i = 0; i < 6; i++) put_file(id_path(names[i], ""), "x", 1);
    put_file(id_path(names[0], ".tmp"), "x", 1);
    put_file(id_path(names[1], ".tmp"), "x", 1);
    other = (os_file){open(id_path(names[1], ".tmp"), O_RDWR)};
    CHECK(__real_os_file_try_lock(&other, OS_LOCK_EXCLUSIVE) == OS_OK);
    CHECK(recover_list(&sd, &ids) == OS_OK && ids.count == 2);
    CHECK(strcmp(ids.id[0], ids.id[1]) != 0);
    for (size_t i = 0; i < 2; i++) CHECK(strcmp(ids.id[i], names[0]) == 0 || strcmp(ids.id[i], names[1]) == 0);
    recover_ids_free(&ids);
    CHECK(!exists(id_path(names[0], ".tmp")) && exists(id_path(names[1], ".tmp")));
    os_file_close(&other);
    CHECK(unlink(id_path(names[1], ".tmp")) == 0);
    for (size_t i = 0; i < 6; i++) CHECK(unlink(id_path(names[i], "")) == 0);
    free(b.b);
    recover_dir_close(&sd);
}

/* ---- a worker --------------------------------------------------------------------------- */

static void run_job(void *arg) { recover_rebuild_run(arg); }
static void sync_job(void *arg) { recover_file *r = arg; CHECK(recover_sync(r) == OS_OK); }

static void t_worker(void)
{
    text x;
    /* (P) Large enough that the worker still writes while the UI types. */
    size_t n = 1 << 19;
    uint8_t *b = malloc(n);
    CHECK(b != NULL);
    memset(b, 'w', n);
    text_open(&x, at("w"), b, n, RECOVER_SELF_CONTAINED_LIMIT);
    type(&x, 0, 0, "1", 1);
    CHECK(x.r.state == RECOVER_OFF);
    unlogged = true;
    for (int round = 0; round < 3; round++) {
        os_thread th;
        begin(&x);
        CHECK(os_thread_start(&th, run_job, &x.r) == OS_OK);
        for (int i = 0; i < 200; i++) type(&x, (uint64_t)i * 7, 1, "ab", 2);
        CHECK(os_thread_join(&th) == OS_OK);
        recover_rebuild_end(&x.r, piece_tree_view(x.t));
        CHECK(x.r.state == RECOVER_CURRENT);
        /* And a barrier, with appends beside it. */
        CHECK(os_thread_start(&th, sync_job, &x.r) == OS_OK);
        for (int i = 0; i < 200; i++) type(&x, (uint64_t)i * 5, 0, "c", 1);
        CHECK(os_thread_join(&th) == OS_OK);
        recover_sync_done(&x.r, OS_OK);
        file_holds_text(&x);
        recover_sync_done(&x.r, OS_E_IO);
    }
    unlogged = false;
    text_close(&x);
    free(b);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } all[] = {
        {"t_bytes_small", t_bytes_small}, {"t_bytes_on_base", t_bytes_on_base},
        {"t_read_cut", t_read_cut}, {"t_read_flipped", t_read_flipped}, {"t_read_nonsense", t_read_nonsense},
        {"t_birth_failures", t_birth_failures}, {"t_append_failure", t_append_failure},
        {"t_rebuild", t_rebuild}, {"t_too_large", t_too_large},
        {"t_too_many_literal_bytes", t_too_many_literal_bytes}, {"t_leftover_tmp", t_leftover_tmp},
        {"t_remove_and_lock", t_remove_and_lock}, {"t_sync", t_sync}, {"t_save", t_save},
        {"t_base_replaced", t_base_replaced}, {"t_source_fails", t_source_fails},
        {"t_start_cases", t_start_cases}, {"t_start_damage", t_start_damage}, {"t_start_calls", t_start_calls},
        {"t_worker", t_worker},
    };
    CHECK(mkdir("build", 0700) == 0 || errno == EEXIST);
    CHECK(getcwd(root, sizeof root - 40) != NULL);
    memcpy(root + strlen(root), "/build/recover_test.XXXXXX", sizeof "/build/recover_test.XXXXXX");
    CHECK(mkdtemp(root) != NULL);
    CHECK(snprintf(recover_path, sizeof recover_path, "%s/recover", root) < (int)sizeof recover_path);
    CHECK(piece_reserve_create(&reserve) == PIECE_OK);
    size_t run = 0;
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) {
        if (argc > 1 && strcmp(argv[1], all[i].name) != 0) continue;
        cur = all[i].name;
        all[i].run();
        run++;
    }
    CHECK(run > 0);
    piece_reserve_destroy(reserve);
    static const char *const left[] = {"p", "q", "m", "w"};
    for (size_t i = 0; i < 4; i++) (void)unlink(at(left[i]));
    CHECK((rmdir(recover_path) == 0 || errno == ENOENT) && rmdir(root) == 0); /* nothing was left behind */
    printf("recover_test: %zu cases passed\n", run);
    return EXIT_SUCCESS;
}
