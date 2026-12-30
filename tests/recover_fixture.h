/* A small editor over src/recover, its disk, and the oracle: shared by
 * recover_kill_test.c and recover_pair_test.c. The rules are those of
 * tests/recover/protocol_model.py, with real files and real processes.
 *
 * DISK. A run has a root with recover/ and user/. Every call that changes a file
 * passes a step before and after it, where the process can be killed or held. A
 * sync is not made but noted, so that the image a power loss leaves can be built
 * as well: per directory the names as they are or as last synced, and the bytes
 * as they are or as last synced. */
#ifndef RECOVER_FIXTURE_H
#define RECOVER_FIXTURE_H

#include "recover/recover.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { (void)fprintf(stderr, "recover fixture: " __VA_ARGS__); \
                       (void)fputc('\n', stderr); exit(1); } while (0)
#define MUST(x) do { if (!(x)) FAIL("%s:%d: %s (errno %d)", __FILE__, __LINE__, #x, errno); } while (0)

enum { TEXT_MAX = 128, HIST_MAX = 24, NAMES_MAX = 16, OPEN_MAX_TEXTS = 4, CHOICES_MAX = 48,
       TRACE_MAX = 2048, NODES_MAX = 40, P_MAX = 512,
       /* (P) A header, a TEXT and a handful of EDITs and SAVEDs with short paths. */
       FILE_MAX = 2048 };

typedef struct bytes { size_t n; uint8_t b[TEXT_MAX]; } bytes;
static bool same(const bytes *a, const bytes *b) { return a->n == b->n && memcmp(a->b, b->b, a->n) == 0; }

enum { IN_RECOVER, IN_USER, IN_DIRS };
static const char *const dir_name[IN_DIRS] = {"recover", "user"};

/* One inode ever made in a run, which `all/<slot>` keeps, and its bytes as of its
 * last sync. */
typedef struct node { ino_t ino; bool synced; size_t n; uint8_t b[FILE_MAX]; } node;
typedef struct entry { bool used; char name[80]; int node; } entry;

typedef enum site { SITE_NONE, SITE_WRITE, SITE_SYNC, SITE_RENAME, SITE_LOCK, SITE_USER,
                    SITE_USER_DIRSYNC, SITE_UNLINK, SITES } site;
static const char *const site_name[SITES] = {"none", "write", "sync", "rename", "lock", "user",
                                             "user-dirsync", "unlink"};

typedef struct opened { char path[80]; bool beside; bytes text; } opened;

/* What a child leaves behind when it is killed. */
typedef struct board {
    /* the plan */
    int kill_at;                 /* step to die at; 0 never */
    bool half;                   /* the write of that step is cut in half first */
    bool hold;                   /* stop at each step once the plan is used up */
    site fault; bool always;
    int plan[CHOICES_MAX], planned;
    /* what happened */
    int steps, step_of_plan;     /* step count when the last planned choice was taken */
    int arity[CHOICES_MAX], taken[CHOICES_MAX], choices;
    bool hit;                    /* the fault fired */
    bool write_step[512];        /* the call of this step is a write */
    node nodes[NODES_MAX]; int node_count;
    entry durable[IN_DIRS][NAMES_MAX];
    char trace[TRACE_MAX]; size_t trace_n;
    /* the editor */
    bytes hist[HIST_MAX]; int last, lok, lop;
    char path[16], maybe[16];
    bytes rest, saving;          /* content of the file it rests on; of the save */
    bool has_maybe, foreign, fold;
    int discarded;               /* 1: gone; 2: and durable; 3: being removed */
    recover_state state;
    int bare;                    /* a save was renamed into place without a SAVED, and
                                  * the recovery file from before it is 1: there,
                                  * 2: gone, but not durably */
    bool appends_to_unlinked, done;
    /* Start */
    opened open[OPEN_MAX_TEXTS]; int opens, lost, reports;
} board;

static board *bd;
static char root[P_MAX];
static char user_dir[P_MAX]; /* what the editors call it: a link, so that an image
                              * put into another root still has its paths */
static bool tracked; /* the wraps count steps and note syncs */
static int (*step_hook)(void);

static char *in_root(char out[P_MAX], const char *a, const char *b)
{
    MUST(snprintf(out, P_MAX, "%s/%s/%s", root, a, b) < P_MAX);
    return out;
}

static void note(const char *what)
{
    size_t n = strlen(what);
    if (bd->trace_n + n + 4 >= TRACE_MAX) return;
    memcpy(bd->trace + bd->trace_n, " > ", 3);
    memcpy(bd->trace + bd->trace_n + 3, what, n + 1);
    bd->trace_n += n + 3;
}

static void step(const char *what, const char *phase)
{
    if (!tracked) return;
    if (step_hook != NULL) (void)step_hook();
    bd->steps++;
    if (bd->steps == bd->kill_at) {
        char last[96];
        (void)snprintf(last, sizeof last, "KILLED %s %s", phase, what);
        note(last);
        (void)kill(getpid(), SIGKILL);
        pause();
    }
    if (bd->hold && bd->choices >= bd->planned) (void)raise(SIGSTOP);
}

static int choose(int n, const char *what)
{
    int at = bd->choices++, c = 0;
    MUST(at < CHOICES_MAX);
    if (at < bd->planned) { c = bd->plan[at]; bd->step_of_plan = bd->steps; }
    bd->arity[at] = n;
    bd->taken[at] = c;
    if (c != 0) { char t[64]; (void)snprintf(t, sizeof t, "[%s %d]", what, c); note(t); }
    return c;
}

static bool fails(site s)
{
    if (!tracked || bd->fault != s) return false;
    if (bd->hit) return bd->always;
    if (choose(2, site_name[s]) == 0) return false;
    bd->hit = true;
    return true;
}

/* ---- the wraps ---------------------------------------------------------------- */

static int which_dir(int fd)
{
    char link[64], at[P_MAX], want[P_MAX];
    (void)snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, at, sizeof at - 1);
    MUST(n > 0);
    at[n] = '\0';
    for (int d = 0; d < IN_DIRS; d++) {
        MUST(snprintf(want, sizeof want, "%s/%s", root, dir_name[d]) < P_MAX);
        size_t w = strlen(want);
        if (strncmp(at, want, w) == 0 && (at[w] == '\0' || at[w] == '/')) return d;
    }
    return -1;
}

static int node_of(ino_t ino)
{
    for (int i = 0; i < bd->node_count; i++) if (bd->nodes[i].ino == ino) return i;
    return -1;
}

static void slurp(int fd, uint8_t *out, size_t cap, size_t *n)
{
    ssize_t got = pread(fd, out, cap, 0);
    MUST(got >= 0 && (size_t)got < cap);
    *n = (size_t)got;
}
static void spill(const char *path, const uint8_t *b, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    MUST(fd >= 0 && write(fd, b, n) == (ssize_t)n && close(fd) == 0);
}

static int node_add(const char *path)
{
    struct stat st;
    char slot[16], keep[P_MAX];
    MUST(stat(path, &st) == 0 && bd->node_count < NODES_MAX);
    int i = node_of(st.st_ino);
    if (i >= 0) return i;
    i = bd->node_count;
    (void)snprintf(slot, sizeof slot, "%d", i);
    MUST(link(path, in_root(keep, "all", slot)) == 0);
    bd->nodes[i].ino = st.st_ino;
    bd->nodes[i].synced = false;
    bd->nodes[i].n = 0;
    bd->node_count = i + 1;
    return i;
}

static void node_read(int i, uint8_t b[FILE_MAX], size_t *n)
{
    char slot[16], p[P_MAX];
    (void)snprintf(slot, sizeof slot, "%d", i);
    int fd = open(in_root(p, "all", slot), O_RDONLY);
    MUST(fd >= 0);
    slurp(fd, b, FILE_MAX, n);
    MUST(close(fd) == 0);
}

static void node_sync(int i)
{
    node_read(i, bd->nodes[i].b, &bd->nodes[i].n);
    bd->nodes[i].synced = true;
}

/* The names as they are, with their nodes. */
static void dir_scan(int d, entry e[NAMES_MAX])
{
    char p[P_MAX], q[P_MAX];
    MUST(snprintf(p, sizeof p, "%s/%s", root, dir_name[d]) < P_MAX);
    DIR *h = opendir(p);
    MUST(h != NULL);
    memset(e, 0, sizeof *e * NAMES_MAX);
    int n = 0;
    for (struct dirent *x; (x = readdir(h)) != NULL;) {
        if (x->d_name[0] == '.') continue;
        MUST(n < NAMES_MAX && strlen(x->d_name) < sizeof e[0].name);
        e[n].used = true;
        memcpy(e[n].name, x->d_name, strlen(x->d_name) + 1);
        e[n++].node = node_add(in_root(q, dir_name[d], x->d_name));
    }
    MUST(closedir(h) == 0);
}
static void dir_commit(int d) { dir_scan(d, bd->durable[d]); }

os_err __real_os_file_open_at(os_file *, const os_dir *, const char *, unsigned);
os_err __real_os_file_pwrite(os_file *, const void *, size_t, uint64_t, size_t *);
os_err __real_os_file_pwrite_once(os_file *, const void *, size_t, uint64_t, size_t *);
os_err __real_os_file_set_size(os_file *, uint64_t);
os_err __real_os_file_sync(os_file *);
os_err __real_os_dir_sync(os_dir *);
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
    if (!tracked || (flags & OS_OPEN_CREATE) == 0) {
        if (tracked) step(name, "before opening");
        return __real_os_file_open_at(f, d, name, flags);
    }
    step(name, "before creating");
    os_err e = __real_os_file_open_at(f, d, name, flags);
    if (e == OS_OK) {
        char p[P_MAX];
        const struct timespec fixed[2] = {{1000, 0}, {1000, 0}};
        MUST(futimens(f->fd, fixed) == 0); /* equal runs make equal files */
        (void)node_add(in_root(p, dir_name[which_dir(d->fd)], name));
        note("create"); note(name);
    }
    step(name, "after creating");
    return e;
}

static os_err do_write(os_file *f, const void *b, size_t n, uint64_t at, size_t *done, bool once)
{
    if (!tracked) return once ? __real_os_file_pwrite_once(f, b, n, at, done)
                              : __real_os_file_pwrite(f, b, n, at, done);
    int d = which_dir(f->fd);
    step("write", "before");
    MUST(bd->steps < 512);
    bd->write_step[bd->steps] = true;
    if (bd->half && bd->steps + 1 == bd->kill_at) n /= 2;
    if (fails(d == IN_USER ? SITE_USER : SITE_WRITE)) {
        (void)__real_os_file_pwrite(f, b, n / 2, at, done);
        note(d == IN_USER ? "user write fails" : "write cut short");
        step("write", "after");
        return OS_E_NOSPC;
    }
    os_err e = once ? __real_os_file_pwrite_once(f, b, n, at, done)
                    : __real_os_file_pwrite(f, b, n, at, done);
    note("write");
    step("write", "after");
    return e;
}
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *done)
{
    return do_write(f, b, n, at, done, false);
}
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *done)
{
    return do_write(f, b, n, at, done, true);
}
os_err __wrap_os_file_set_size(os_file *f, uint64_t size)
{
    step("resize", "before");
    os_err e = __real_os_file_set_size(f, size);
    step("resize", "after");
    return e;
}
os_err __wrap_os_file_sync(os_file *f)
{
    if (!tracked) return OS_OK;
    int d = which_dir(f->fd);
    struct stat st;
    step("sync", "before");
    if (fails(d == IN_USER ? SITE_USER : SITE_SYNC)) { note("sync fails"); return OS_E_IO; }
    MUST(fstat(f->fd, &st) == 0);
    int i = node_of(st.st_ino);
    if (i >= 0) node_sync(i); /* else no name was ever made for it here */
    note(d == IN_USER ? "user file synced" : "synced");
    step("sync", "after");
    return OS_OK;
}
os_err __wrap_os_dir_sync(os_dir *d)
{
    if (!tracked) return OS_OK;
    int i = which_dir(d->fd);
    if (i < 0) return OS_OK; /* the data directory, at open */
    step("dir sync", "before");
    if (fails(i == IN_USER ? SITE_USER_DIRSYNC : SITE_SYNC)) { note("dir sync fails"); return OS_E_IO; }
    dir_commit(i);
    if (i == IN_RECOVER && bd->bare == 2) bd->bare = 0;
    note(i == IN_USER ? "user/ synced" : "recover/ synced");
    step("dir sync", "after");
    return OS_OK;
}
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to,
                           os_rename_mode mode)
{
    if (!tracked) return __real_os_rename_at(a, from, b, to, mode);
    step("rename", "before");
    if (fails(which_dir(a->fd) == IN_USER ? SITE_USER : SITE_RENAME)) {
        note("rename fails");
        return OS_E_IO;
    }
    os_err e = __real_os_rename_at(a, from, b, to, mode);
    note(e == OS_OK ? "rename to" : "rename refused"); note(to);
    step("rename", "after");
    return e;
}
os_err __wrap_os_unlink_at(const os_dir *d, const char *name)
{
    if (!tracked) return __real_os_unlink_at(d, name);
    step("unlink", "before");
    if (which_dir(d->fd) == IN_RECOVER && fails(SITE_UNLINK)) { note("unlink fails"); return OS_E_IO; }
    os_err e = __real_os_unlink_at(d, name);
    note("unlink"); note(name);
    step("unlink", "after");
    return e;
}
os_err __wrap_os_file_try_lock(os_file *f, os_lock kind)
{
    if (!tracked) return __real_os_file_try_lock(f, kind);
    step("lock", "before");
    if (fails(SITE_LOCK)) { note("lock refused"); return OS_E_BUSY; }
    os_err e = __real_os_file_try_lock(f, kind);
    step("lock", "after");
    return e;
}

/* ---- a file as ORIGINAL ---------------------------------------------------------- */

typedef enum text_class { CLASS_SMALL, CLASS_COPY, CLASS_MAPPED, CLASSES } text_class;
static const char *const class_name[CLASSES] = {"small", "copy", "mapped"};

static void keep_open(void *ctx) { (void)ctx; }

static piece_tree *open_tree(piece_reserve *reserve, const char *path, text_class cls)
{
    piece_tree *t = NULL;
    uint8_t b[4096] = {0};
    size_t n = 0;
    int fd = -1;
    if (path != NULL) {
        fd = open(path, O_RDONLY);
        MUST(fd >= 0);
        slurp(fd, b, sizeof b, &n);
    }
    if (cls == CLASS_MAPPED && n > 0) {
        os_map map;
        os_file f = {fd};
        piece_backing back = {.len = n, .acquire = keep_open, .release = keep_open};
        MUST(os_map_file(&map, &f, 0, n) == OS_OK && os_fault_register(&map, &back.fault) == OS_OK);
        back.bytes = map.addr;
        MUST(piece_open_mapped(reserve, &back, &t) == PIECE_OK);
    } else {
        MUST(piece_open_copy(reserve, b, n, &t) == PIECE_OK);
    }
    if (fd >= 0) MUST(close(fd) == 0);
    return t;
}

static bytes bytes_of(const piece_view *v)
{
    bytes out = {.n = 0};
    piece_iter it;
    piece_iter_init(&it, v, 0);
    const uint8_t *p;
    for (size_t n; (n = piece_iter_next(&it, &p)) != 0; out.n += n) {
        MUST(out.n + n <= TEXT_MAX);
        memcpy(out.b + out.n, p, n);
    }
    return out;
}

static bool user_file(const char *name, bytes *out)
{
    char p[P_MAX];
    int fd = open(in_root(p, "user", name), O_RDONLY);
    if (fd < 0) return false;
    slurp(fd, out->b, sizeof out->b, &out->n);
    MUST(close(fd) == 0);
    return true;
}

static void user_path(char out[OS_PATH_MAX], const char *name)
{
    MUST(snprintf(out, OS_PATH_MAX, "%s/%s", user_dir, name) < (int)OS_PATH_MAX);
}

static recover_base base_of(const char *name, text_class cls)
{
    recover_base b = {.use = RECOVER_BASE_RANGES};
    os_stat st;
    bytes c;
    user_path(b.path, name);
    MUST(os_stat_path(b.path, 0, &st) == OS_OK && user_file(name, &c));
    b.id = cls == CLASS_MAPPED ? recover_id_inode(&st)
                               : recover_id_content(c.n, file_crc32c(0, c.b, c.n));
    return b;
}

/* (P) What tells the classes apart is only whether BASE may be used and whether
 * a literal rebuild is allowed; the limits are set below and above every text
 * here, so tiny texts take every path. */
static void class_limits(recover_dir *d, text_class cls)
{
    d->self_contained = cls == CLASS_SMALL ? TEXT_MAX : 0;
    d->literal_max = cls == CLASS_MAPPED ? 12 : TEXT_MAX;
}

static void dir_open(recover_dir *d, text_class cls, uint64_t id_high)
{
    bool was = tracked;
    tracked = false;
    MUST(recover_dir_open(d, root, TEXT_MAX) == OS_OK);
    d->id_high = id_high;
    class_limits(d, cls);
    tracked = was;
}

/* ---- the editor -------------------------------------------------------------------- */

static const bytes FIRST = {16, "abcdefghijklmnop"};
static const bytes FOREIGN = {7, "FOREIGN"};

typedef enum job { JOB_NONE, JOB_REBUILD, JOB_SAVE, JOB_SYNC } job;

typedef struct editor {
    recover_dir dir;
    recover_file file;
    piece_reserve *reserve;
    piece_tree *tree;
    text_class cls;
    job job;
    int edits, syncs, foreigns;  /* how many a gap may still make */
    char token;
    bool nodur, closing;
    int save_at;                 /* the history index the save took */
} editor;

static const piece_view *view(const editor *a) { return piece_tree_view(a->tree); }
static bool clean(const editor *a)
{
    const bytes *now = &bd->hist[bd->last];
    (void)a;
    return bd->path[0] != '\0' ? same(now, &bd->rest) : now->n == 0;
}
static void mark(editor *a)
{
    bd->state = a->file.state;
    if (a->file.state != RECOVER_CURRENT) return;
    char p[P_MAX];
    struct stat at, fd;
    MUST(fstat(a->file.fd.fd, &fd) == 0);
    if (stat(in_root(p, "recover", a->file.id), &at) != 0 || at.st_ino != fd.st_ino)
        bd->appends_to_unlinked = true;
}

static void editor_open(editor *a, text_class cls, bool untitled)
{
    memset(a, 0, sizeof *a);
    a->cls = cls;
    a->token = 'A';
    dir_open(&a->dir, cls, 0xa);
    MUST(piece_reserve_create(&a->reserve) == PIECE_OK);
    recover_base base = {.use = RECOVER_BASE_GONE};
    char p[P_MAX];
    if (!untitled) {
        base = base_of("p", cls);
        memcpy(bd->path, "p", 2);
        bd->rest = FIRST;
    }
    a->tree = open_tree(a->reserve, untitled ? NULL : in_root(p, "user", "p"), cls);
    recover_init(&a->file, &a->dir, &base);
    bd->hist[0] = bytes_of(view(a));
}

static void gap(editor *a);
static void rebuild(editor *a);

/* The removal and the sync of recover/ it owes. */
static void drop(editor *a, bool discard)
{
    if (a->nodur && !discard) return;
    if (discard) bd->discarded = 3;
    os_err e = recover_remove(&a->file);
    if (discard) bd->discarded = e == OS_OK ? 1 : 0;
    mark(a);
    if (e != OS_OK) return;
    if (!discard) bd->lok = bd->last;
    (void)recover_dir_sync(&a->dir);
}

static void edit(editor *a, char kind)
{
    const uint64_t n = piece_length(view(a));
    uint64_t off = 0, old = 0, put = 0;
    if (kind == 'T') {
        uint8_t c = (uint8_t)a->token++;
        off = n;
        put = 1;
        MUST(piece_replace(a->tree, off, 0, &c, 1) == PIECE_OK);
    } else if (bd->hist[0].n > 0) { /* delete the first byte, or bring it back from ORIGINAL */
        piece_span first = {0, 1};
        if (n > 0 && piece_byte_at(view(a), 0) == bd->hist[0].b[0]) {
            old = 1;
            MUST(piece_replace(a->tree, 0, 1, NULL, 0) == PIECE_OK);
        } else {
            put = 1;
            MUST(piece_replace_spans(a->tree, 0, 0, &first, NULL, 1) == PIECE_OK);
        }
    } else {
        if (n == 0) return;
        off = n - 1;
        old = 1;
        MUST(piece_replace(a->tree, off, 1, NULL, 0) == PIECE_OK);
    }
    MUST(bd->last + 1 < HIST_MAX);
    bd->hist[bd->last + 1] = bytes_of(view(a));
    bd->last++;
    note(kind == 'T' ? "TYPE" : "CUT");
    if (clean(a) && a->job == JOB_NONE && !a->nodur) {
        drop(a, false);
        return;
    }
    recover_edit(&a->file, off, old, put, off + put, view(a));
    if (a->file.state == RECOVER_CURRENT) bd->lok = bd->last;
    mark(a);
    if (a->job == JOB_NONE && a->file.state == RECOVER_OFF && !a->nodur) rebuild(a);
}

static void rebuild(editor *a)
{
    if (a->nodur || !recover_wants_rebuild(&a->file)) return;
    piece_snapshot *s;
    MUST(piece_snapshot_take(a->tree, &s) == PIECE_OK);
    recover_rebuild_begin(&a->file, s, 0);
    piece_snapshot_release(s);
    a->job = JOB_REBUILD;
    mark(a);
    note("REBUILD");
    gap(a);
    recover_rebuild_run(&a->file);
    gap(a);
    a->job = JOB_NONE;
    if (a->closing) { (void)recover_remove(&a->file); mark(a); return; }
    if (clean(a)) { drop(a, false); return; }
    recover_rebuild_end(&a->file, view(a));
    if (a->file.state == RECOVER_CURRENT) bd->lok = bd->last;
    mark(a);
}
static void rebuild_now(editor *a)
{
    /* Any reason: the file is thrown away and written again. */
    if (a->file.state == RECOVER_CURRENT) recover_sync_done(&a->file, OS_E_IO);
    rebuild(a);
}

static void barrier(editor *a)
{
    if (a->file.state != RECOVER_CURRENT || a->job != JOB_NONE) return;
    int l = bd->lok;
    a->job = JOB_SYNC;
    os_err e = recover_sync(&a->file);
    if (e == OS_OK && l > bd->lop) bd->lop = l;
    a->job = JOB_NONE;
    recover_sync_done(&a->file, e);
    mark(a);
    if (e != OS_OK) rebuild(a);
}

static void put_foreign(const char *name)
{
    /* Another program's finished, durable file: no step of ours. */
    char p[P_MAX], q[P_MAX];
    bool was = tracked;
    tracked = false;
    spill(in_root(q, "user", ".other"), FOREIGN.b, FOREIGN.n);
    MUST(rename(q, in_root(p, "user", name)) == 0);
    node_sync(node_add(p));
    dir_commit(IN_USER);
    tracked = was;
}

static void gap(editor *a)
{
    if (a->closing) return;
    char can[4];
    int n = 0;
    if (a->edits > 0) { can[n++] = 'T'; can[n++] = 'X'; }
    if (a->syncs > 0 && a->file.state == RECOVER_CURRENT && a->job == JOB_NONE) can[n++] = 'S';
    if (a->foreigns > 0 && bd->path[0] != '\0' && a->job != JOB_REBUILD) can[n++] = 'F';
    int c = n == 0 ? 0 : choose(n + 1, "gap");
    if (c == 0) return;
    switch (can[c - 1]) {
    case 'S': a->syncs--; barrier(a); return;
    case 'F':
        a->foreigns--;
        bd->foreign = true;
        put_foreign(bd->path);
        note("FOREIGN");
        recover_base_replaced(&a->file);
        mark(a);
        if (a->job == JOB_NONE) rebuild(a);
        return;
    default: a->edits--; edit(a, can[c - 1]); return;
    }
}

/* The user's file, written by the caller as src/app will through src/file: a
 * synced temp, then a rename. */
static bool write_temp(const bytes *text, os_dir *user)
{
    char p[P_MAX];
    os_file f;
    size_t done = 0;
    (void)unlink(in_root(p, "user", "temp"));
    MUST(snprintf(p, sizeof p, "%s/user", root) < P_MAX);
    MUST(os_dir_open(user, p) == OS_OK);
    MUST(os_file_open_at(&f, user, "temp", OS_OPEN_RDWR | OS_OPEN_CREATE | OS_OPEN_EXCL) == OS_OK);
    os_err e = os_file_pwrite(&f, text->b, text->n, 0, &done);
    if (e == OS_OK) e = os_file_sync(&f);
    os_file_close(&f);
    return e == OS_OK;
}

static void save(editor *a, const char *dest)
{
    os_dir user = OS_DIR_INIT;
    recover_base now = {.use = RECOVER_BASE_WHOLE};
    user_path(now.path, dest);
    recover_save_begin(&a->file);
    a->job = JOB_SAVE;
    a->save_at = bd->last;
    const bytes text = bd->hist[bd->last];
    note("SAVE");
    gap(a);
    bool ok = write_temp(&text, &user);
    now.id = recover_id_content(text.n, file_crc32c(0, text.b, text.n));
    if (ok) {
        gap(a);
        bool owed = recover_save_record(&a->file, now.path, &now.id);
        mark(a);
        gap(a);
        if (owed) {
            int l = a->file.state == RECOVER_CURRENT ? bd->lok : bd->lop;
            os_err e = recover_sync(&a->file);
            if (e == OS_OK && l > bd->lop) bd->lop = l;
            recover_sync_done(&a->file, e);
            mark(a);
        }
        gap(a);
        if (bd->foreign && strcmp(dest, bd->path) == 0 && choose(2, "overwrite") == 0) ok = false;
    }
    if (ok) {
        bd->saving = text;
        bd->fold = bd->fold || bd->foreign;
        memcpy(bd->maybe, dest, strlen(dest) + 1);
        bd->has_maybe = true;
        if (!a->file.saved && os_file_is_open(&a->file.fd)) bd->bare = 1;
        ok = os_rename_at(&user, "temp", &user, dest, OS_RENAME_REPLACE) == OS_OK;
        if (!ok) {
            bd->has_maybe = false;
            bd->bare = 0;
        }
    }
    if (!ok) {
        (void)os_unlink_at(&user, "temp");
        recover_save_end(&a->file, NULL);
        a->job = JOB_NONE;
    } else {
        if (a->save_at > bd->lok) bd->lok = a->save_at;
        bd->foreign = false;
        gap(a);
        a->nodur = true;
        for (int i = 0; i < 2 && a->nodur; i++) a->nodur = os_dir_sync(&user) != OS_OK;
        if (!a->nodur) {
            if (a->save_at > bd->lop) bd->lop = a->save_at;
            bd->fold = false;
        }
        if (a->nodur) {
            /* The save has not ended: nothing may go or be rebuilt, no other save
             * begins, and a power loss brings back the old name. The script ends
             * here. */
            os_dir_close(&user);
            mark(a);
            return;
        }
        memcpy(bd->path, dest, strlen(dest) + 1);
        bd->rest = text;
        bd->has_maybe = false;
        if (!a->file.saved && os_file_is_open(&a->file.fd)) {
            if (a->save_at < bd->lok) bd->lok = a->save_at;
            if (a->save_at < bd->lop) bd->lop = a->save_at;
        }
        recover_save_end(&a->file, &now);
        if (bd->bare == 1 && !os_file_is_open(&a->file.fd)) bd->bare = 2;
        a->job = JOB_NONE;
        mark(a);
    }
    os_dir_close(&user);
    if (clean(a)) drop(a, false);
    else if (a->file.state != RECOVER_CURRENT) rebuild(a);
    mark(a);
}

/* T X: an edit. g: a gap. r: a rebuild. t: the timer. s: the barrier. p q: a save
 * there. c: perhaps close now. d: discard. */
static void run_script(editor *a, const char *script)
{
    for (; *script != '\0'; script++) {
        if (a->nodur && *script != 'g' && *script != 'T' && *script != 'X') continue;
        switch (*script) {
        case 'T': case 'X': edit(a, *script); break;
        case 'g': gap(a); break;
        case 'r': if (a->file.state == RECOVER_CURRENT) rebuild_now(a); break;
        case 't': if (!clean(a)) rebuild(a); break;
        case 's': barrier(a); break;
        case 'p': save(a, "p"); break;
        case 'q': save(a, "q"); break;
        case 'c': a->closing = choose(2, "close") == 1; break;
        case 'd':
            drop(a, true);
            if (bd->discarded == 1 && recover_dir_sync(&a->dir) == OS_OK) bd->discarded = 2;
            break;
        default: FAIL("no such step: %c", *script);
        }
    }
}

/* ---- Start -------------------------------------------------------------------------- */

static void leaf(char out[80], const char *path)
{
    const char *slash = strrchr(path, '/');
    const char *l = slash != NULL ? slash + 1 : path;
    MUST(strlen(l) < 70);
    memcpy(out, l, strlen(l) + 1);
}

static void start_one(recover_dir *d, piece_reserve *reserve, const char *id, text_class cls)
{
    static recover_found f;
    static recover_file r;
    os_err e = recover_take(d, id, &f);
    if (e != OS_OK || f.what == RECOVER_NOT_OURS) { bd->reports += e != OS_OK; return; }
    piece_tree *t = NULL;
    if (f.what != RECOVER_LOST) {
        file_expectation now;
        bool source = f.source[0] != '\0';
        if (source) MUST(file_expectation_observe_path(f.source, &now, NULL) == FILE_OK);
        t = open_tree(reserve, source ? f.source : NULL, cls);
        MUST(recover_replay(&f, t, source ? &now : NULL) == RECOVER_REPLAYED);
    }
    if (f.what == RECOVER_SAME) {
        (void)recover_found_remove(d, &f);
        recover_found_free(&f);
        return;
    }
    char name[P_MAX] = "";
    if (f.what != RECOVER_LOST) {
        opened o = {.beside = f.what == RECOVER_BESIDE, .text = bytes_of(piece_tree_view(t))};
        leaf(o.path, f.path);
        for (int i = 0; i < bd->opens; i++)
            if (o.path[0] != '\0' && strcmp(bd->open[i].path, o.path) == 0) o.beside = true;
        if (o.beside) {
            MUST(snprintf(name, sizeof name, "%s.recovered", f.path) < P_MAX);
            memcpy(o.path + strlen(o.path), ".recovered", sizeof ".recovered");
        }
        MUST(bd->opens < OPEN_MAX_TEXTS);
        bd->open[bd->opens++] = o;
        note(o.beside ? "SHOWN beside" : "SHOWN");
    }
    if (f.what == RECOVER_LOST || f.damaged) { bd->lost++; note("TOLD"); }
    if (f.what == RECOVER_LOST) {
        (void)recover_found_keep(d, &f);
    } else {
        piece_snapshot *s;
        MUST(piece_snapshot_take(t, &s) == PIECE_OK);
        recover_found_adopt(&f, &r, d, name[0] != '\0' ? name : NULL);
        recover_rebuild_begin(&r, s, f.caret);
        recover_rebuild_run(&r);
        recover_rebuild_end(&r, piece_tree_view(t));
        if (f.damaged) (void)recover_found_keep(d, &f);
    }
    recover_found_free(&f);
}

static void start(text_class cls, uint64_t id_high)
{
    static recover_dir d;
    recover_ids ids;
    piece_reserve *reserve;
    dir_open(&d, cls, id_high);
    MUST(piece_reserve_create(&reserve) == PIECE_OK);
    MUST(recover_list(&d, &ids) == OS_OK);
    for (size_t i = 0; i < ids.count; i++) start_one(&d, reserve, ids.id[i], cls);
    (void)recover_dir_sync(&d);
}

/* ---- processes and images -------------------------------------------------------------- */

/* (P) One long-lived mapping, so no child's result is copied through a pipe. */
static board *board_make(void)
{
    board *b = mmap(NULL, sizeof *b, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    MUST(b != MAP_FAILED);
    return b;
}

static void clear_dir(const char *path)
{
    DIR *h = opendir(path);
    if (h == NULL) return;
    for (struct dirent *x; (x = readdir(h)) != NULL;)
        if (strcmp(x->d_name, ".") != 0 && strcmp(x->d_name, "..") != 0) {
            char p[P_MAX];
            MUST(snprintf(p, sizeof p, "%s/%s", path, x->d_name) < P_MAX);
            MUST(unlink(p) == 0);
        }
    MUST(closedir(h) == 0);
}

/* Empties root, or makes it. */
static void root_reset(void)
{
    static const char *const sub[] = {"recover", "user", "all"};
    char p[P_MAX];
    MUST(mkdir(root, 0700) == 0 || errno == EEXIST);
    for (size_t i = 0; i < sizeof sub / sizeof *sub; i++) {
        MUST(snprintf(p, sizeof p, "%s/%s", root, sub[i]) < P_MAX);
        clear_dir(p);
        MUST(mkdir(p, 0700) == 0 || errno == EEXIST);
    }
}

/* What stands in root is durable. */
static void root_settle(void)
{
    dir_commit(IN_RECOVER);
    dir_commit(IN_USER);
    for (int i = 0; i < bd->node_count; i++) node_sync(i);
}

static void set_root(const char *base, const char *leaf_name)
{
    char to[P_MAX];
    MUST(snprintf(root, sizeof root, "%s/%s", base, leaf_name) < P_MAX);
    MUST(snprintf(user_dir, sizeof user_dir, "%s/user", base) < P_MAX);
    MUST(snprintf(to, sizeof to, "%s/user", leaf_name) < P_MAX);
    MUST(unlink(user_dir) == 0 || errno == ENOENT);
    MUST(symlink(to, user_dir) == 0);
}

typedef struct image_file { char name[80]; size_t n; uint8_t b[FILE_MAX]; bool link; char from[P_MAX]; } image_file;
typedef struct image { int n[IN_DIRS]; image_file f[IN_DIRS][NAMES_MAX]; } image;

/* bits: 1 names of recover/ as synced, 2 names of user/ as synced, 4 bytes as
 * synced. 0 is what a kill leaves. */
enum { LOST_RECOVER_NAMES = 1, LOST_USER_NAMES = 2, LOST_BYTES = 4, IMAGES = 8 };

static int by_name(const void *a, const void *b)
{
    return strcmp(((const image_file *)a)->name, ((const image_file *)b)->name);
}

/* What stands in root now, read once for all the images of one moment. */
typedef struct moment {
    entry names[IN_DIRS][NAMES_MAX];
    struct { size_t n; uint8_t b[FILE_MAX]; } full[NODES_MAX];
} moment;

static void moment_take(moment *m)
{
    for (int d = 0; d < IN_DIRS; d++) dir_scan(d, m->names[d]);
    for (int i = 0; i < bd->node_count; i++) node_read(i, m->full[i].b, &m->full[i].n);
}

static void image_take(image *im, const moment *m, int lost)
{
    for (int d = 0; d < IN_DIRS; d++) {
        bool back = (lost & (d == IN_RECOVER ? LOST_RECOVER_NAMES : LOST_USER_NAMES)) != 0;
        const entry *names = back ? bd->durable[d] : m->names[d];
        im->n[d] = 0;
        for (int i = 0; i < NAMES_MAX; i++) {
            if (!names[i].used) continue;
            const node *o = &bd->nodes[names[i].node];
            image_file *f = &im->f[d][im->n[d]++];
            bool old = (lost & LOST_BYTES) != 0;
            char slot[16];
            memset(f->name, 0, sizeof f->name);
            memcpy(f->name, names[i].name, strlen(names[i].name));
            f->n = old ? o->n : m->full[names[i].node].n;
            memcpy(f->b, old ? o->b : m->full[names[i].node].b, f->n);
            /* A user file whole on the disk keeps its inode: a name is made. */
            f->link = d == IN_USER && (!old || o->synced);
            (void)snprintf(slot, sizeof slot, "%d", names[i].node);
            (void)in_root(f->from, "all", slot);
        }
        qsort(im->f[d], (size_t)im->n[d], sizeof im->f[d][0], by_name);
    }
}

/* Puts the image into root, which is not the root it was taken from, durable,
 * and gives bd a fresh account of it. */
static void image_put(const image *im)
{
    char p[P_MAX];
    root_reset();
    memset(bd, 0, sizeof *bd);
    for (int d = 0; d < IN_DIRS; d++)
        for (int i = 0; i < im->n[d]; i++) {
            const image_file *f = &im->f[d][i];
            (void)in_root(p, dir_name[d], f->name);
            if (f->link) MUST(link(f->from, p) == 0);
            else spill(p, f->b, f->n);
            entry *e = &bd->durable[d][i];
            e->used = true;
            memcpy(e->name, f->name, sizeof e->name);
            e->node = node_add(p);
            node *o = &bd->nodes[e->node];
            o->synced = true;
            o->n = f->n;
            memcpy(o->b, f->b, f->n);
        }
}

static uint64_t mix(uint64_t h, const void *b, size_t n)
{
    const uint8_t *p = b;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return (h ^ n) * UINT64_C(0x9e3779b97f4a7c15);
}
static uint64_t image_hash(const image *im)
{
    uint64_t h = 1469598103934665603u;
    for (int d = 0; d < IN_DIRS; d++) {
        h = mix(h, &im->n[d], sizeof im->n[d]);
        for (int i = 0; i < im->n[d]; i++) {
            h = mix(h, im->f[d][i].name, strlen(im->f[d][i].name));
            h = mix(h, im->f[d][i].b, im->f[d][i].n);
        }
    }
    return h;
}

/* Runs fn in a child. True when it was killed at its step. A child that holds is
 * shown to `held` at each stop. */
static bool child(void (*fn)(void *), void *ctx, void (*held)(void))
{
    (void)fflush(NULL);
    pid_t pid = fork();
    MUST(pid >= 0);
    if (pid == 0) {
        tracked = true;
        fn(ctx);
        _exit(0);
    }
    int status;
    for (;;) {
        MUST(waitpid(pid, &status, held != NULL ? WUNTRACED : 0) == pid);
        if (!WIFSTOPPED(status)) break;
        held();
        MUST(kill(pid, SIGCONT) == 0);
    }
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL && bd->steps == bd->kill_at) return true;
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        FAIL("a child failed (status %d) after:%s", status, bd->trace);
    return false;
}

/* ---- the oracle -------------------------------------------------------------------------- */

/* What was typed, and what of it the disk owes. */
typedef struct claim {
    bytes hist[HIST_MAX];
    int last, lok, lop;
    char path[2][16];
    int paths;
    bytes rest[2]; /* contents the file had by our own hand */
    int rests;
    bool power, off, foreign;
    int bare;
    int discarded;
} claim;

static claim claim_of(const board *b)
{
    claim q = {.last = b->last, .lok = b->lok, .lop = b->lop, .paths = 1, .rests = 1,
               .off = b->state == RECOVER_OFF, .bare = b->bare,
               .foreign = b->foreign || b->fold, .discarded = b->discarded};
    memcpy(q.hist, b->hist, sizeof q.hist);
    memcpy(q.path[0], b->path, sizeof q.path[0]);
    q.rest[0] = b->rest;
    if (b->has_maybe) {
        memcpy(q.path[q.paths++], b->maybe, sizeof q.path[0]);
        q.rest[q.rests++] = b->saving;
    }
    return q;
}

static bool good(const claim *q, const bytes *t, int from)
{
    for (int i = from; i <= q->last; i++) if (same(&q->hist[i], t)) return true;
    return false;
}

/* How a Start ended: what it showed, and the user's files. */
typedef struct outcome {
    opened open[OPEN_MAX_TEXTS];
    int opens, lost, reports, files;
    struct { char name[24]; bytes b; } file[4];
    bool power;
} outcome;

static outcome outcome_take(void)
{
    static entry names[NAMES_MAX];
    outcome o;
    memset(&o, 0, sizeof o);
    memcpy(o.open, bd->open, sizeof o.open);
    o.opens = bd->opens;
    o.lost = bd->lost;
    o.reports = bd->reports;
    /* What an earlier Start told of, before it was killed, is told. */
    dir_scan(IN_RECOVER, names);
    for (int i = 0; i < NAMES_MAX; i++)
        if (o.lost == 0 && names[i].used && strstr(names[i].name, ".kept") != NULL) o.lost = 1;
    dir_scan(IN_USER, names);
    for (int i = 0; i < NAMES_MAX; i++)
        if (names[i].used && strcmp(names[i].name, "temp") != 0) {
            MUST(o.files < 4 && strlen(names[i].name) < sizeof o.file[0].name);
            memcpy(o.file[o.files].name, names[i].name, strlen(names[i].name) + 1);
            MUST(user_file(names[i].name, &o.file[o.files++].b));
        }
    return o;
}
static const bytes *outcome_file(const outcome *o, const char *name)
{
    for (int i = 0; i < o->files; i++) if (strcmp(o->file[i].name, name) == 0) return &o->file[i].b;
    return NULL;
}

/* NULL, or what is wrong with it. */
static const char *judge(const claim *q, const outcome *end)
{
    bool power = q->power || end->power;
    int lo = power ? q->lop : q->lok;
    const bytes *c;
    bool in_file = false, untitled = false;
    for (int i = 0; i < q->paths; i++) {
        if (q->path[i][0] == '\0') untitled = true;
        else if ((c = outcome_file(end, q->path[i])) != NULL && good(q, c, lo)) in_file = true;
    }
    bool in_rest = false;
    for (int i = 0; i < q->rests; i++) if (good(q, &q->rest[i], lo)) in_rest = true;
    bool safe = in_file || (q->foreign && in_rest);
    if (end->reports > 0) return "a file could not be read";
    if (q->discarded == 3 && end->opens == 0 && end->lost == 0) return NULL;
    if (q->discarded == 1 || q->discarded == 2) {
        bool gone = q->discarded == 2 || !power;
        return gone && (end->opens > 0 || end->lost > 0) ? "a discarded text came back" : NULL;
    }
    if (end->opens > 1) return "the text came back twice";
    if (end->opens == 1) {
        const opened *o = &end->open[0];
        if (!good(q, &o->text, lo)) {
            if ((power || q->off) && good(q, &o->text, 0) && safe) return NULL; /* a ghost */
            return "LOSS: an older or a wrong text";
        }
        if (o->beside) {
            /* Named after another path: a Save As that may or may not have been. */
            size_t n = strlen(q->path[0]);
            bool other = strncmp(o->path, q->path[0], n) != 0 || strcmp(o->path + n, ".recovered") != 0;
            return other || q->foreign || q->off ? NULL : "a notice for nothing";
        }
        for (int i = 0; i < q->paths; i++) if (strcmp(o->path, q->path[i]) == 0) {
            bool f = o->path[0] != '\0' && (c = outcome_file(end, o->path)) != NULL && same(c, &FOREIGN);
            return f ? "no notice over another version" : NULL;
        }
        /* An earlier Start gave it that name; or it never had one. */
        if (o->path[0] == '\0' || strstr(o->path, ".recovered") != NULL) return NULL;
        return safe ? NULL : "the text came back under a wrong name";
    }
    const bytes none = {.n = 0};
    if (in_file || (untitled && good(q, &none, lo) && end->lost == 0))
        return end->lost > 0 ? "reported lost, but it is in the file" : NULL;
    if (q->foreign && in_rest && end->lost == 0) return NULL;
    if (end->lost > 0) return q->foreign ? NULL : "reported lost";
    return "LOSS: nothing came back";
}

#endif
