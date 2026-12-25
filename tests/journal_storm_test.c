/* Random sessions on one journal (landing review of v2-0fv.30): typing, undo by
 * reference, opens, saves, closes, checkpoints, rotations, broken disk steps,
 * other programs' changes; each session ends in a kill at a random disk step, a
 * lost machine or a quit, and the next one must find every text.
 *
 * The truth is a log in shared memory: what each buffer was after each record
 * that the journal acknowledged. It knows no journal bytes and calls no journal
 * code to judge. Worker jobs run only while the UI thread waits for them, so a
 * seed repeats exactly.
 *
 * Every seed runs a second time with the image also going into memory and back
 * (v2-a9c), at any point and in place of a repair. A kill then shows what the
 * journal's name held last: the state at the move, or at the rename of a way
 * back that did not come to its end.
 *
 * STORM_SEEDS=first,count  STORM_MOVES=0 or 1, only that  STORM_TRACE=1  STORM_DIR=a directory for the files
 * STORM_KEEP=where the image of a failed seed goes */
#include "journal_recover_fixture.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>

enum { OWNERS = 24, FILES = 4, CAP = 8192, LOG = 1200, IDS = 1 << 16, IMAGE = 1 << 20, INODES = 12, LIVE = 24, BUSY = 5 };

/* ---- the truth ---- */

typedef struct dep {            /* a file a text rests on */
    int file;
    uint64_t ino, hash;
    int64_t size, mtime, ctime;
    bool attested;              /* the image can tell a chmod from a rewrite */
    bool fuzzy;                 /* it changed while an image was made of it */
} dep;
typedef struct state {
    bool open, gone;            /* gone: the newest TABS leaves it out */
    bool by_value;              /* no file is needed for it */
    bool any;                   /* unresolved at a start that could not be placed exactly */
    int bound;                  /* file index, -1 untitled */
    int view;
    uint32_t deps, n;
    dep on[6];
    uint8_t text[CAP];
} state;
typedef struct entry { int owner; state s; } entry; /* owner -1: TABS, s.n is the mask of the gone */

typedef struct inode {          /* what a lost machine keeps of a journal file */
    uint64_t ino;
    uint32_t size;              /* covered by a barrier */
    uint32_t hole_from, hole_to;/* pages a failed barrier dropped */
    bool carried;               /* and the process that knew is gone: the next one reads them from memory */
    uint8_t bytes[IMAGE];
} inode;

typedef struct world {
    uint64_t seed;
    uint32_t entries, durable;  /* log[0..durable) must survive a lost machine */
    bool maybe;                 /* log[entries] may have happened */
    uint32_t base;              /* entries that a start made */
    bool compacted;             /* a rotation took the name, and its end was not seen */
    bool moves;                 /* this run has them */
    bool in_memory, named_maybe;/* the image is; and log[named] may be under the name as well */
    uint32_t named;             /* entries that the image under the name holds then */
    bool copy_left;             /* the last process left a copy beside the journal: it may be told of */
    bool lost, holes;           /* the machine went down since the last whole start; ever with dropped pages */
    uint64_t next_id;
    uint64_t ids[IDS];          /* hash of the text with that id */
    uint32_t changes[FILES];    /* by other programs */
    uint32_t inodes;
    uint64_t name_now, name_durable;
    uint32_t died_at, steps;
    uint64_t seen[40];          /* coverage; from here on nothing is cleared between seeds */
    uint64_t total;             /* bytes written to images */
    entry log[LOG + 1];
    inode disk[INODES];
} world;
static world *W;
static char dir[160], journal_path[200], user_path[FILES][200];
static bool trace;
static uint32_t unattended;     /* the start found a save of theirs open, and the driver will not end it */

enum { SEEN_START, SEEN_KILL, SEEN_LOSS, SEEN_QUIT, SEEN_ROTATED, SEEN_SUPERSEDED, SEEN_BLOCKED, SEEN_ROTATE_IO, SEEN_COPY,
       SEEN_UNRESOLVED, SEEN_SAVE, SEEN_CANCEL, SEEN_RANGE, SEEN_CHECKPOINT, SEEN_LIMIT, SEEN_TORN, SEEN_PARENT,
       SEEN_NAME, SEEN_FOREIGN, SEEN_PENDING, SEEN_DAMAGED, SEEN_CLEAN, SEEN_FORGOTTEN, SEEN_REOPEN, SEEN_OLD_IMAGE,
       SEEN_MOVED, SEEN_BACK, SEEN_MOVE_FAILED, SEEN_BACK_FAILED, SEEN_MEMORY_LOST, SEEN_N };
static const char *seen_names[SEEN_N] = {"starts", "kills", "losses", "quits", "rotated", "superseded", "blocked", "rotate_io",
    "copies", "unresolved", "saves", "cancels", "ranges", "checkpoints", "limits", "torn", "parent_failed",
    "name_unknown", "foreign", "pending", "damaged", "clean", "forgotten", "reopened", "old_image",
    "moved", "moved_back", "move_failed", "back_failed", "ended_in_memory"};

static uint32_t rnd(uint32_t below)
{
    W->seed = W->seed * UINT64_C(6364136223846793005) + 1442695040888963407u;
    return (uint32_t)(W->seed >> 33) % below;
}
static void say(const char *f, ...)
{
    if (!trace) return;
    va_list a;
    va_start(a, f);
    (void)vfprintf(stderr, f, a);
    va_end(a);
    (void)fputc('\n', stderr);
}
static uint64_t hash_of(const void *bytes, size_t n)
{
    const uint8_t *p = bytes;
    uint64_t h = UINT64_C(14695981039346656037) ^ n;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * UINT64_C(1099511628211);
    return h ? h : 1;
}
#define CHECK(x, ...) do { if (!(x)) { \
    (void)fprintf(stderr, "%s:%d: WRONG %s: ", __FILE__, __LINE__, #x); (void)fprintf(stderr, __VA_ARGS__); \
    (void)fputc('\n', stderr); _exit(9); } } while (0)

/* The state of an owner after the first count entries. */
static const state *truth(int owner, uint32_t count, bool *gone)
{
    const state *s = NULL;
    *gone = false;
    for (uint32_t i = 0; i < count; i++) {
        const entry *e = &W->log[i];
        if (e->owner == owner) {
            s = &e->s;
            *gone = false;
        } else if (e->owner == -1 && e->s.n >> owner & 1u) {
            *gone = true;
        }
    }
    return s;
}
/* before the call that writes it, and once it is acknowledged */
static state *will(int owner, const state *from)
{
    CHECK(W->entries < LOG, "log full");
    entry *e = &W->log[W->entries];
    e->owner = owner;
    if (from) e->s = *from;
    else memset(&e->s, 0, sizeof e->s);
    return &e->s;
}
static uint32_t did(void) { W->maybe = false; return ++W->entries; }

/* ---- files of the user ---- */

static bool look_at(int f, dep *d)
{
    struct stat st;
    if (stat(user_path[f], &st) != 0) return false;
    size_t n;
    uint8_t *b = get_file(user_path[f], &n);
    *d = (dep){.file = f, .ino = st.st_ino, .hash = hash_of(b, n), .size = st.st_size,
               .mtime = (int64_t)st.st_mtim.tv_sec * 1000000000 + st.st_mtim.tv_nsec,
               .ctime = (int64_t)st.st_ctim.tv_sec * 1000000000 + st.st_ctim.tv_nsec, .attested = n <= 4096};
    free(b);
    return true;
}
static bool same_dep(const dep *a, const dep *b, bool times)
{
    return a->ino == b->ino && a->size == b->size && a->hash == b->hash && a->mtime == b->mtime && (!times || a->ctime == b->ctime);
}
/* May the journal say that it cannot tell the text? */
static bool may_be_lost(const state *s)
{
    if (s->by_value) return false;
    for (uint32_t i = 0; i < s->deps; i++) {
        dep now;
        if (s->on[i].fuzzy || !look_at(s->on[i].file, &now) || !same_dep(&s->on[i], &now, !s->on[i].attested)) return true;
    }
    return false;
}
static uint32_t content(uint8_t *b, bool large)
{
    static const char letters[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    uint32_t n = large ? 4500 + rnd(1000) : 1 + rnd(40);
    for (uint32_t i = 0; i < n; i++) b[i] = (uint8_t)letters[rnd(36)];
    return n;
}
static void foreign(int f)
{
    struct stat old, now;
    uint8_t b[CAP];
    char away[256];
    (void)snprintf(away, sizeof away, "%s.away", user_path[f]);
    bool there = stat(user_path[f], &old) == 0;
    uint32_t how = rnd(8);
    W->seen[SEEN_FOREIGN]++;
    W->changes[f]++;
    if (!there) {
        if (rnd(2) && rename(away, user_path[f]) == 0) { say("  foreign: %d back", f); return; }
        put_file(user_path[f], b, content(b, rnd(2)));
        say("  foreign: %d made", f);
        return;
    }
    if (how < 4) {
        say("  foreign: chmod %d", f);
        do REQUIRE(chmod(user_path[f], old.st_mode ^ 0040) == 0 && stat(user_path[f], &now) == 0);
        while (now.st_ctim.tv_nsec == old.st_ctim.tv_nsec && now.st_ctim.tv_sec == old.st_ctim.tv_sec);
    } else if (how == 4) {
        say("  foreign: %d replaced", f);
        put_foreign(user_path[f], b, content(b, rnd(2)));
    } else if (how == 5 && old.st_size) {
        say("  foreign: %d rewritten in place, old mtime", f);
        uint8_t c = '#';
        put_inside(user_path[f], rnd((uint32_t)old.st_size), &c, 1);
    } else if (how == 6) {
        say("  foreign: %d away", f);
        REQUIRE(rename(user_path[f], away) == 0);
    } else {
        say("  foreign: %d touched", f);
        do REQUIRE(utimensat(AT_FDCWD, user_path[f], NULL, 0) == 0 && stat(user_path[f], &now) == 0);
        while (now.st_mtim.tv_nsec == old.st_mtim.tv_nsec && now.st_mtim.tv_sec == old.st_mtim.tv_sec);
    }
}

/* ---- the disk ---- */

static journal_request *rotating;
static bool armed;                  /* steps count, and may kill */
static uint32_t faults;             /* per thousand steps */
static uint32_t name_faults;        /* the same for the rename and the directory */
static bool building;               /* a worker may meet other programs */

static bool step(const char *what)
{
    if (!armed) return false;
    W->steps++;
    if (W->steps == W->died_at) { say("  KILL at step %u, %s", W->steps, what); (void)raise(SIGKILL); }
    bool name = !strcmp(what, "rename") || !strcmp(what, "directory");
    bool bad = faults && rnd(1000) < (name ? name_faults : faults);
    if (bad) say("  FAULT in %s", what);
    return bad;
}
static inode *inode_of(uint64_t ino)
{
    for (uint32_t i = 0; i < W->inodes; i++) if (W->disk[i].ino == ino) return &W->disk[i];
    for (uint32_t i = 0; W->inodes == INODES && i < INODES; i++)
        if (W->disk[i].ino != W->name_now && W->disk[i].ino != W->name_durable) W->disk[i] = W->disk[--W->inodes];
    inode *d = &W->disk[W->inodes++];
    d->ino = ino;
    d->size = d->hole_from = d->hole_to = 0;
    d->carried = false;
    return d;
}
/* A number can come back for a new file. */
static void inode_forget(uint64_t ino)
{
    if (ino == W->name_now || ino == W->name_durable) return;
    for (uint32_t i = 0; i < W->inodes; i++) if (W->disk[i].ino == ino) { W->disk[i] = W->disk[--W->inodes]; return; }
}
static dev_t home;                  /* where the files are; a memory file is elsewhere */
static void on_disk(int fd, bool ok)
{
    struct stat st;
    REQUIRE(fstat(fd, &st) == 0 && st.st_size <= IMAGE);
    if (st.st_dev != home) return;
    inode *d = inode_of(st.st_ino);
    uint32_t n = (uint32_t)st.st_size;
    if (!ok) { /* what was dirty is gone, and nobody will hear of it again */
        if (n > d->size) {
            if (d->hole_from == d->hole_to) d->hole_from = d->size;
            d->hole_to = n;
        }
        return;
    }
    REQUIRE(pread(fd, d->bytes, n, 0) == (ssize_t)n);
    memset(d->bytes + d->hole_from, 0, d->hole_to - d->hole_from);
    if (d->hole_from == d->hole_to) d->size = n; /* a hole stays: what follows it is not vouched for */
}

os_err __real_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *d);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *d);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *d)
{
    W->total += n;
    if (step("record")) {
        W->seen[SEEN_TORN]++;
        uint32_t how = rnd(3);
        if (!how) { *d = 0; return OS_E_NOSPC; }
        if (how == 1) { (void)__real_os_file_pwrite_once(f, b, n, at, d); return OS_E_IO; }
        return __real_os_file_pwrite_once(f, b, rnd((uint32_t)n), at, d);
    }
    os_err e = __real_os_file_pwrite_once(f, b, n, at, d);
    (void)step("after record");
    return e;
}
os_err __real_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *d);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *d);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *d)
{
    W->total += n;
    if (step("candidate")) { *d = 0; return OS_E_NOSPC; }
    if (building && !rnd(12)) foreign((int)rnd(FILES));
    return __real_os_file_pwrite(f, b, n, at, d);
}
os_err __real_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *d);
os_err __wrap_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *d);
os_err __wrap_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *d)
{
    if (building && !rnd(25)) foreign((int)rnd(FILES));
    os_err e = __real_os_file_pread(f, b, n, at, d);
    if (building && !rnd(25)) foreign((int)rnd(FILES));
    return e;
}
os_err __real_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f)
{
    bool bad = step("sync");
    on_disk(f->fd, !bad);
    (void)step("after sync");
    return bad ? OS_E_IO : OS_OK;
}
os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    bool bad = step("barrier");
    on_disk(f->fd, !bad);
    return bad ? OS_E_IO : OS_OK;
}
os_err __real_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d)
{
    (void)d;
    if (step("directory")) { W->seen[SEEN_PARENT]++; return OS_E_IO; }
    W->name_durable = W->name_now;
    (void)step("after directory");
    return OS_OK;
}
static uint64_t ino_at(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? st.st_ino : 0;
}
os_err __real_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m)
{
    bool bad = step("rename");
    if (bad && rnd(2)) return OS_E_IO;
    if (rotating) W->compacted = true;
    uint64_t before = ino_at(journal_path);
    os_err e = __real_os_rename_at(a, from, b, to, m);
    W->name_now = ino_at(journal_path);
    if (W->in_memory && W->name_now != before) { /* nothing is typed during a way back */
        W->named = W->entries;
        W->named_maybe = W->maybe;
    }
    if (armed && W->died_at && !rnd(4)) W->died_at = W->steps + 1 + rnd(4);
    (void)step("after rename");
    return bad ? OS_E_IO : e;
}
os_err __real_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st);
os_err __wrap_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st);
os_err __wrap_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st)
{
    if (armed && faults && !rnd(3) && step("stat")) return OS_E_IO;
    return __real_os_stat_at(d, name, flags, st);
}
os_err __real_os_file_open_at(os_file *f, const os_dir *d, const char *name, unsigned flags);
os_err __wrap_os_file_open_at(os_file *f, const os_dir *d, const char *name, unsigned flags);
os_err __wrap_os_file_open_at(os_file *f, const os_dir *d, const char *name, unsigned flags)
{
    os_err e = __real_os_file_open_at(f, d, name, flags);
    struct stat st;
    if (e == OS_OK && (flags & OS_OPEN_CREATE) && fstat(f->fd, &st) == 0) inode_forget(st.st_ino);
    return e;
}

os_err __real_os_file_set_size(os_file *f, uint64_t n);
os_err __wrap_os_file_set_size(os_file *f, uint64_t n);
os_err __wrap_os_file_set_size(os_file *f, uint64_t n)
{
    struct stat st;
    (void)step("cut");
    REQUIRE(fstat(f->fd, &st) == 0);
    inode *d = inode_of(st.st_ino);
    if (d->size > n) d->size = (uint32_t)n;
    if (d->hole_from >= n) d->hole_from = d->hole_to = 0;
    else if (d->hole_to > n) d->hole_to = (uint32_t)n;
    return __real_os_file_set_size(f, n);
}

/* ---- workers, only when told ---- */
static _Atomic bool gate;
static _Atomic int jobs;
typedef struct held_job { void (*fn)(work_ctx *); void *arg; bool used; } held_job;
static held_job held_jobs[128];
static void run_held(work_ctx *w)
{
    held_job *h = w->arg;
    while (!atomic_load(&gate)) os_sleep_ns(5000);
    w->arg = h->arg;
    h->fn(w);
    w->arg = h;
    if (!w->continue_) {
        h->used = false;
        atomic_fetch_sub(&jobs, 1);
    }
}
work_handle __real_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job)
{
    if (armed && faults && !rnd(40)) return (work_handle){0};
    held_job *h = held_jobs;
    while (h->used) h++;
    *h = (held_job){job.fn, job.arg, true};
    job.fn = run_held;
    job.arg = h;
    atomic_fetch_add(&jobs, 1);
    work_handle got = __real_work_submit(p, job);
    if (!got.epoch) { h->used = false; atomic_fetch_sub(&jobs, 1); }
    return got;
}

/* ---- a session ---- */

typedef enum save_step { S_NONE, S_CAPTURED, S_PREPARED, S_SYNCING, S_SYNCED, S_RENAMED, S_DECLARED, S_FINISHED, S_ENDING } save_step;
typedef struct live {
    int o;                          /* in the log; -1: free */
    state s;                        /* text and all */
    uint64_t id, saved;             /* content ids; id 0: none given yet */
    uint64_t key;                   /* of its origin, 0: none */
    int key_file;
    dep key_dep, declared;
    uint8_t origin[CAP];            /* bytes of the origin */
    uint32_t origin_n;
    bool unresolved;
    journal_request *check;
    bool check_target;
    uint32_t since;                 /* ranges written since the checkpoint was asked for */
    dep since_on[6];
    /* save */
    save_step step;
    saving v;
    int to;
    journal_request *req;
    bool untouched;                 /* nothing typed since capture */
    uint32_t save_since;
    dep save_on[6];
    uint64_t saved_hash, save_id;
    uint32_t save_n;
    bool save_ok;
} live;
static live L[LIVE];
static session S;
static piece_reserve *reserve;
static journal *J;
typedef struct note { journal_request *q; uint32_t upto; journal_position at; bool sync; } note;
static note notes[32];
static uint32_t rotating_from, rotating_changes[FILES];
static uint64_t closed_id[OWNERS];  /* a text at a boundary has one id for good */
static uint32_t closed;              /* owners this process closed: it may bring them back */
static uint64_t created;            /* ids of owners: OWNERS of them in a run */

/* The image of a failed seed, to look at. */
static void keep_image(void)
{
    const char *to = getenv("STORM_KEEP");
    size_t n;
    if (!to) return;
    uint8_t *b = get_file(journal_path, &n);
    (void)unlink(to);
    put_file(to, b, n);
    free(b);
}

static void on_mail(const work_msg *m, void *ud) { (void)ud; (void)journal_receive(J, m); }

static void rotation_seen(void);
static void memory_seen(void);
/* Everything the workers have, then one turn. */
static void pump(void)
{
    building = rotating != NULL && armed && !rnd(4);
    atomic_store(&gate, true);
    while (atomic_load(&jobs) > 0) os_sleep_ns(3000);
    os_sleep_ns(3000);
    atomic_store(&gate, false);
    building = false;
    (void)work_mailbox_drain(S.r.pool, on_mail, NULL);
    journal_service(J);
    memory_seen();
    rotation_seen();
}
static void durable_to(uint32_t n)
{
    if (W->in_memory) return; /* the word means only memory there */
    if (n > W->durable) { W->durable = n; say("  durable to %u", n); }
}
/* The move is over in one turn, and so is the way back. */
static void memory_seen(void)
{
    bool now = journal_in_memory(J);
    if (now == W->in_memory) return;
    CHECK(W->moves, "in memory unasked");
    if (now) {
        W->named = W->entries;
        W->named_maybe = W->maybe;
    }
    W->in_memory = now;
    W->seen[now ? SEEN_MOVED : SEEN_BACK]++;
    say("%u: %s", W->entries, now ? "in memory" : "back on the disk");
    if (!now) durable_to(W->entries); /* the image was whole and synced before its directory was */
}
/* One of the two, to its end or not. */
static void move(bool back, bool whole)
{
    for (int turn = 0; whole || rnd(8); turn++) {
        CHECK(turn < 4000, "a move never ends, back %d, state %d", back, (int)journal_state(J));
        journal_err e = back ? journal_to_disk(J, 0) : journal_to_memory(J);
        memory_seen();
        if (e == JOURNAL_OK) {
            CHECK(journal_in_memory(J) != back, "a move is over and nothing moved");
            return;
        }
        CHECK(e == JOURNAL_WAIT || e == JOURNAL_IO || e == JOURNAL_NOMEM, "move, back %d: %d", back, (int)e);
        if (e != JOURNAL_WAIT) {
            CHECK(!back || journal_in_memory(J) || !W->in_memory, "a failed way back left memory");
            W->seen[back ? SEEN_BACK_FAILED : SEEN_MOVE_FAILED]++;
            say("  move failed, back %d: %d", back, (int)e);
            if (!whole) return;
        }
        pump();
    }
}
/* Brings the journal back to work. False: it could not (faults go on). */
static bool mend(void)
{
    for (int turn = 0; turn < 4000; turn++) {
        journal_condition c = journal_state(J);
        if (c == JOURNAL_HEALTHY) return true;
        if (c == JOURNAL_WRITEBACK_LOST) W->seen[SEEN_COPY]++;
        if (c == JOURNAL_NAME_UNCERTAIN) W->seen[SEEN_NAME]++;
        if (W->moves && !journal_in_memory(J) && !rnd(6)) {
            move(false, rnd(2));
            pump();
            continue;
        }
        journal_err e = journal_reconcile(J);
        CHECK(e == JOURNAL_OK || e == JOURNAL_WAIT || e == JOURNAL_IO || e == JOURNAL_NOMEM, "reconcile %d", (int)e);
        pump();
    }
    CHECK(false, "never healthy again, state %d", (int)journal_state(J));
}
/* What a call may answer when the journal cannot take a record now. */
static bool later(journal_err e, const char *what)
{
    if (e == JOURNAL_OK) return false;
    say("  %s: %d", what, (int)e);
    if (e == JOURNAL_LIMIT) {
        W->seen[SEEN_LIMIT]++;
        journal_err r = journal_reconcile(J);
        CHECK(r == JOURNAL_OK || r == JOURNAL_WAIT || r == JOURNAL_IO, "reconcile after LIMIT: %d", (int)r);
        return true;
    }
    CHECK(e == JOURNAL_WAIT || e == JOURNAL_IO, "%s: %d", what, (int)e);
    return true;
}
/* Waits until a record that was admitted is in the image. */
static void landed(journal_request *q)
{
    while (journal_request_result(q).status == JOURNAL_WAIT) (void)mend();
    journal_result r = journal_request_result(q);
    CHECK(r.status == JOURNAL_OK, "record ended %d", (int)r.status);
}
static void keep(journal_request *q, uint32_t upto, bool sync)
{
    journal_result r = journal_request_result(q);
    for (size_t i = 0; i < 32; i++)
        if (!notes[i].q && !notes[i].at.image_epoch) { notes[i] = (note){q, upto, r.position, sync}; return; }
    journal_request_release(q);
}
static void notes_read(void)
{
    for (size_t i = 0; i < 32; i++) {
        note *n = &notes[i];
        if (!n->q) continue;
        journal_result r = journal_request_result(n->q);
        if (r.publication == JOURNAL_DURABLE && r.status == JOURNAL_OK) durable_to(n->upto);
        if (n->sync && r.status != JOURNAL_WAIT) {
            CHECK(r.status == JOURNAL_OK ? r.publication == JOURNAL_DURABLE : r.status == JOURNAL_IO, "sync %d", (int)r.status);
            journal_request_release(n->q);
            *n = (note){0};
        }
    }
}
static bool record(journal_record_type type, uint64_t owner, const uint8_t *p, size_t n, journal_request **q)
{
    journal_record r = {.type = type, .owner = owner, .payload = p, .payload_len = n};
    journal_err e = journal_append(J, &r, q);
    return !later(e, "append");
}
/* One control that is not of the truth. */
static bool control(journal_record_type type, uint64_t owner, const uint8_t *p, size_t n)
{
    journal_request *q = NULL;
    if (!record(type, owner, p, n, &q)) return false;
    landed(q);
    journal_request_release(q);
    return true;
}

static uint64_t id_for(live *l)
{
    if (l->id) return l->id;
    CHECK(W->next_id + 1 < IDS, "ids");
    l->id = ++W->next_id;
    W->ids[l->id] = hash_of(l->s.text, l->s.n);
    return l->id;
}
static void rest_on(live *l, const dep *d)
{
    state *s = &l->s;
    if (s->by_value) { s->by_value = false; s->deps = 0; }
    if (s->deps < 6) s->on[s->deps++] = *d;
    if (l->since < 6) l->since_on[l->since++] = *d;
    if (l->save_since < 6) l->save_on[l->save_since++] = *d;
}
static void splice_text(state *s, uint32_t at, uint32_t del, const uint8_t *b, uint32_t n)
{
    memmove(s->text + at + n, s->text + at + del, s->n - at - del);
    if (n) memcpy(s->text + at, b, n);
    s->n = s->n - del + n;
}

static void op_type(live *l)
{
    if (l->unresolved || l->s.n + 64 > CAP) return;
    bool group = !rnd(4);
    uint32_t members = group ? 1 + rnd(3) : 1;
    /* the whole edit first, so that its final state is known */
    struct { int kind; uint32_t at, n; uint64_t from; uint8_t b[16]; } m[3];
    live after = *l;
    for (uint32_t i = 0; i < members; i++) {
        uint32_t k = rnd(10);
        dep now;
        bool ranged = k < 3 && l->key && l->origin_n && journal_range_allowed(J, l->key) && look_at(l->key_file, &now) &&
                      same_dep(&l->key_dep, &now, true);
        m[i].at = rnd(after.s.n + 1);
        if (ranged) {
            m[i].kind = 2;
            m[i].from = rnd(l->origin_n);
            m[i].n = 1 + rnd(20);
            if (m[i].n > l->origin_n - m[i].from) m[i].n = (uint32_t)(l->origin_n - m[i].from);
            splice_text(&after.s, m[i].at, 0, l->origin + m[i].from, m[i].n);
            rest_on(&after, &l->key_dep);
            W->seen[SEEN_RANGE]++;
        } else if (k < 6 && after.s.n > m[i].at) {
            m[i].kind = 1;
            m[i].n = 1 + rnd(8);
            if (m[i].n > after.s.n - m[i].at) m[i].n = after.s.n - m[i].at;
            splice_text(&after.s, m[i].at, m[i].n, NULL, 0);
        } else {
            m[i].kind = 0;
            m[i].n = 1 + rnd(15);
            for (uint32_t c = 0; c < m[i].n; c++) m[i].b[c] = (uint8_t)('A' + rnd(26));
            splice_text(&after.s, m[i].at, 0, m[i].b, m[i].n);
        }
    }
    static const journal_record_type alone[3] = {JOURNAL_REC_INSERT, JOURNAL_REC_DELETE, JOURNAL_REC_RESTORE_BASE_RANGE};
    static const journal_record_type inside[3] = {JOURNAL_REC_COMMAND_INSERT, JOURNAL_REC_COMMAND_DELETE,
                                                  JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE};
    size_t len[3], widest = 0, total = 0;
    for (uint32_t i = 0; i < members; i++) {
        len[i] = m[i].kind == 0 ? 8 + m[i].n : m[i].kind == 1 ? 16 : 32;
        if (len[i] > widest) widest = len[i];
        total += 32 + len[i];
    }
    journal_command *c = NULL;
    journal_member_claim claim = {0};
    if (group) claim = (journal_member_claim){members, total, 32 + widest};
    uint64_t id = l->v.owner;
    journal_err e = journal_command_begin(J, id, claim, group ? JOURNAL_REC_COMMAND_COMMIT : alone[m[0].kind], group ? 0 : len[0], &c);
    if (later(e, "begin")) return;
    for (uint32_t i = 0; i < members; i++) {
        uint8_t *w;
        while (!(w = journal_command_payload(c))) if (!mend()) return;
        size_t n = 0;
        journal_codec_err err = JOURNAL_CODEC_INVALID;
        if (m[i].kind == 0) err = journal_insert_encode(w, len[i], &n, &(journal_insert){m[i].at, m[i].b, m[i].n});
        if (m[i].kind == 1) err = journal_delete_encode(w, len[i], &n, &(journal_delete){m[i].at, m[i].n});
        if (m[i].kind == 2) err = journal_restore_encode(w, len[i], &n, &(journal_restore){m[i].at, l->key, m[i].from, m[i].n});
        REQUIRE(err == JOURNAL_CODEC_OK && n == len[i]);
        if (!group) break;
        e = journal_command_member(c, inside[m[i].kind], n);
        CHECK(e == JOURNAL_OK, "member %d", (int)e);
        if (!rnd(6)) pump();
        if (!rnd(30)) { journal_command_abort(c); return; }
    }
    if (journal_state(J) != JOURNAL_HEALTHY) (void)mend();
    *will(l->o, NULL) = after.s;
    W->maybe = true;
    journal_request *q = journal_command_final(c);
    landed(q);
    uint32_t at = did();
    say("%u: type owner %d, %u members, now %u bytes%s", at, l->o, group ? members : 0, after.s.n, after.s.by_value ? "" : " on a file");
    *l = after;
    l->id = 0;
    l->untouched = false;
    if (rnd(3)) journal_request_release(q);
    else keep(q, at, false);
}

static void encode_generation(int f, uint64_t key, uint32_t flags, uint8_t *p, size_t *n)
{
    journal_generation g = generation_of(user_path[f], key);
    g.flags = flags;
    REQUIRE(journal_generation_encode(p, 72 + 4096, n, &g) == JOURNAL_CODEC_OK);
}

/* Opens a file in l, new or, as a reload, over its text. */
static void op_open(live *l, int f)
{
    dep d;
    if (!look_at(f, &d) || d.size > CAP - 2000) return;
    if (l->o < 0) {
        if (created >= OWNERS) return;
        uint64_t id = 0;
        journal_err e = journal_new_owner(J, &id);
        CHECK(e == JOURNAL_OK, "new owner %d", (int)e);
        if (id > OWNERS) { created = OWNERS; return; }
        memset(l, 0, sizeof *l);
        l->o = (int)id - 1;
        l->v.owner = id;
        l->s.bound = -1;
        created = id;
    }
    uint64_t owner = l->v.owner, key = 0;
    journal_generation g = generation_of(user_path[f], 999);
    journal_request *q = NULL;
    if (later(journal_source_key(J, &g, &key, &q), "source_key")) return;
    if (q) { landed(q); journal_request_release(q); }
    uint64_t id = ++W->next_id;
    W->ids[id] = d.hash;
    uint8_t p[60 + 4096];
    size_t n = 0;
    REQUIRE(journal_base_encode(p, sizeof p, &n, &(journal_base){key, id}) == JOURNAL_CODEC_OK);
    live after = *l;
    size_t size;
    uint8_t *b = get_file(user_path[f], &size);
    if (hash_of(b, size) != d.hash) { free(b); return; }
    memcpy(after.s.text, b, size);
    memcpy(after.origin, b, size);
    free(b);
    after.s.n = after.origin_n = (uint32_t)size;
    after.s.open = true;
    after.s.by_value = false;
    after.s.deps = 1;
    after.s.on[0] = d;
    after.since = 0;
    after.key = key;
    after.key_file = f;
    after.key_dep = d;
    after.id = after.saved = id;
    after.unresolved = false;
    after.s.bound = f;
    /* its TARGET first: a save or a TARGET outranks a BASE */
    if (l->s.open || rnd(2)) {
        size_t tn = 0;
        journal_target t = {.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT, .expected = g.identity,
                            .path = (const uint8_t *)user_path[f], .path_len = strlen(user_path[f])};
        uint8_t tp[60 + 4096];
        REQUIRE(journal_target_encode(tp, sizeof tp, &tn, &t) == JOURNAL_CODEC_OK);
        state *w = will(l->o, &l->s);
        w->bound = f;
        w->open = true;
        if (!l->s.open) w->by_value = true;
        W->maybe = true;
        if (!record(JOURNAL_REC_TARGET, owner, tp, tn, &q)) { W->maybe = false; if (!l->s.open) l->o = -1; return; }
        landed(q);
        journal_request_release(q);
        l->s = *w;
        (void)did();
    }
    *will(l->o, NULL) = after.s;
    W->maybe = true;
    if (!record(JOURNAL_REC_BASE, owner, p, n, &q)) {
        W->maybe = false;
        if (!l->s.open) l->o = -1;
        return;
    }
    landed(q);
    uint32_t at = did();
    say("%u: open file %d in owner %d, key %llu, %u bytes", at, f, l->o, (unsigned long long)key, after.s.n);
    if (l->check) after.check = l->check;
    *l = after;
    keep(q, at, false);
}
static void op_new(live *l)
{
    if (created >= OWNERS) return;
    uint64_t id = 0;
    CHECK(journal_new_owner(J, &id) == JOURNAL_OK, "new owner");
    if (id > OWNERS) { created = OWNERS; return; }
    memset(l, 0, sizeof *l);
    created = id;
    l->o = (int)id - 1;
    l->v.owner = id;
    l->s.bound = -1;
    l->s.open = l->s.by_value = true;
    op_type(l);
    bool gone;
    if (!truth(l->o, W->entries, &gone)) l->o = -1; /* it was refused */
}

static bool ask_checkpoint(live *l, bool target)
{
    if (l->check) return true; /* a request with no minimum joins the one that runs, whose text is older */
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    REQUIRE(piece_open_copy(reserve, l->s.text, l->s.n, &t) == PIECE_OK && piece_snapshot_take(t, &snap) == PIECE_OK);
    journal_request *q = NULL;
    journal_target tt = {.binding = JOURNAL_TARGET_UNTITLED};
    dep now;
    if (l->s.bound >= 0 && look_at(l->s.bound, &now)) {
        tt = (journal_target){.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT, .expected = identity_of(user_path[l->s.bound]),
                              .path = (const uint8_t *)user_path[l->s.bound], .path_len = strlen(user_path[l->s.bound])};
    } else if (l->s.bound >= 0) {
        tt = (journal_target){.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_ABSENT,
                              .path = (const uint8_t *)user_path[l->s.bound], .path_len = strlen(user_path[l->s.bound])};
    }
    if (l->key && !rnd(3) && look_at(l->key_file, &now) && same_dep(&now, &l->key_dep, true)) { /* the session's VALUE_ONLY */
        journal_generation g = generation_of(user_path[l->key_file], 999);
        uint64_t key = 0;
        if (journal_source_key(J, &g, &key, &q) == JOURNAL_OK) {
            if (q) { landed(q); journal_request_release(q); q = NULL; }
            uint8_t p[72 + 4096];
            size_t n = 0;
            encode_generation(l->key_file, key, JOURNAL_GENERATION_VALUE_ONLY, p, &n);
            (void)control(JOURNAL_REC_GENERATION, 0, p, n);
        }
    }
    journal_err e = journal_checkpoint_request(J, l->v.owner, snap,
        (journal_checkpoint_goal){.current_id = id_for(l), .saved_id = l->saved}, target ? &tt : NULL, NULL, NULL, &q);
    piece_snapshot_release(snap);
    piece_close(t);
    if (later(e, "checkpoint")) return false;
    if (l->check) journal_request_release(l->check);
    l->check = q;
    l->since = 0;
    return true;
}
static void checks_read(void)
{
    for (int i = 0; i < LIVE; i++) {
        live *l = &L[i];
        if (l->o < 0 || !l->check) continue;
        journal_result r = journal_request_result(l->check);
        if (r.status == JOURNAL_WAIT) continue;
        CHECK(r.status == JOURNAL_OK || r.status == JOURNAL_SUPERSEDED || r.status == JOURNAL_IO, "checkpoint %d", (int)r.status);
        journal_request_release(l->check);
        l->check = NULL;
        if (r.status != JOURNAL_OK) continue;
        W->seen[SEEN_CHECKPOINT]++;
        l->s.by_value = l->since == 0;
        l->s.deps = l->since;
        memcpy(l->s.on, l->since_on, sizeof l->s.on);
        *will(l->o, NULL) = l->s;
        say("%u: checkpoint of owner %d%s", did(), l->o, l->since ? ", ranges since" : "");
    }
}
/* Now, and through the COMMIT. */
static bool secure(live *l)
{
    if (l->s.by_value && !l->check) return true;
    for (int tries = 0; tries < 50; tries++) {
        if (!l->check && !ask_checkpoint(l, false)) { (void)mend(); pump(); continue; }
        for (int turn = 0; l->check && turn < 4000; turn++) {
            if (journal_state(J) != JOURNAL_HEALTHY) (void)mend();
            pump();
            checks_read();
        }
        CHECK(!l->check, "a checkpoint never ends");
        if (l->s.by_value) return true;
    }
    return false;
}

static void op_view(live *l)
{
    uint8_t p[5] = {1, 0, 0, 0, (uint8_t)rnd(250)};
    state *w = will(l->o, &l->s);
    w->view = p[4] + 1;
    W->maybe = true;
    journal_request *q = NULL;
    if (!record(JOURNAL_REC_VIEW, l->v.owner, p, 5, &q)) { W->maybe = false; return; }
    landed(q);
    l->s.view = p[4] + 1;
    keep(q, did(), false);
}

static void op_sync(void)
{
    note *from = NULL;
    for (size_t i = 0; i < 32; i++) if (notes[i].q && !notes[i].sync && (!from || rnd(2))) from = &notes[i];
    if (!from) return;
    /* the position as it is now, or as it was read at first */
    journal_position at = rnd(2) ? journal_request_result(from->q).position : from->at;
    journal_request *y = NULL;
    journal_err e = journal_sync(J, NULL, at, &y);
    if (!later(e, "sync")) keep(y, from->upto, true);
    journal_request_release(from->q);
    *from = (note){0};
}

static void rotation_seen(void)
{
    if (!rotating) return;
    journal_result r = journal_request_result(rotating);
    if (r.publication == JOURNAL_DURABLE) durable_to(rotating_from);
    if (r.status == JOURNAL_WAIT) return;
    journal_blocked why;
    bool blocked = journal_rotation_blocked(rotating, &why);
    CHECK(blocked == (r.status == JOURNAL_SOURCE), "blocked");
    say("  rotation ends %d", (int)r.status);
    if (r.status == JOURNAL_OK) {
        W->seen[SEEN_ROTATED]++;
        CHECK(r.publication == JOURNAL_DURABLE, "rotation not durable");
        for (int i = 0; i < OWNERS; i++) { /* the new image vouches for what the worker saw */
            bool gone;
            const state *s = truth(i, W->entries, &gone);
            if (!s || gone) continue;
            state now = *s;
            for (uint32_t k = 0; k < now.deps; k++) {
                dep d;
                bool there = look_at(now.on[k].file, &d);
                if (rotating_changes[now.on[k].file] != W->changes[now.on[k].file]) now.on[k].fuzzy = true;
                if (there && same_dep(&d, &now.on[k], false)) now.on[k].ctime = d.ctime;
                now.on[k].attested = now.on[k].size <= 4096;
            }
            for (int j = 0; j < LIVE && !now.by_value; j++) /* a saved text may rest on its file from now on */
                if (L[j].o == i && L[j].key && now.deps < 6) {
                    now.on[now.deps] = L[j].key_dep;
                    now.on[now.deps++].attested = L[j].key_dep.size <= 4096;
                }
            *will(i, NULL) = now;
            (void)did();
            for (int j = 0; j < LIVE; j++) if (L[j].o == i) { memcpy(L[j].s.on, now.on, sizeof now.on); L[j].s.deps = now.deps; }
        }
        durable_to(W->entries);
        if (!W->in_memory) W->compacted = false; /* else a move ended it, and the name is not synced */
        for (int j = 0; j < LIVE; j++) {
            dep *of = &L[j].key_dep;
            of->attested = of->attested && of->size <= 4096;
            for (int k = 0; k < 6; k++) L[j].since_on[k].attested = L[j].save_on[k].attested = false;
        }
    } else if (r.status == JOURNAL_SUPERSEDED) {
        W->seen[SEEN_SUPERSEDED]++;
    } else if (r.status == JOURNAL_SOURCE) {
        W->seen[SEEN_BLOCKED]++;
        bool gone, may = false;
        const state *s = truth((int)why.owner - 1, W->entries, &gone);
        may = unattended >> (why.owner - 1) & 1u; /* its save stays open */
        CHECK(s || may, "blocked by owner %llu", (unsigned long long)why.owner);
        may = may || gone || may_be_lost(s); /* it may have been closed since */
        for (uint32_t e = rotating_from; e < W->entries; e++) may = may || W->log[e].owner == (int)why.owner - 1; /* or moved on */
        for (int f = 0; f < FILES; f++) may = may || rotating_changes[f] != W->changes[f];
        if (!may) keep_image();
        CHECK(may, "blocked by owner %llu, whose text is safe", (unsigned long long)why.owner);
    } else {
        W->seen[SEEN_ROTATE_IO]++;
        CHECK(r.status == JOURNAL_IO || r.status == JOURNAL_NOMEM, "rotation %d", (int)r.status);
    }
    journal_request_release(rotating);
    rotating = NULL;
}
static void op_save(live *l);
static void op_rotate(bool wait)
{
    if (rotating) return;
    for (int i = 0; i < LIVE && wait; i++)
        for (int t = 0; t < 40 && L[i].o >= 0 && L[i].step != S_NONE && !L[i].unresolved; t++) {
            if (journal_state(J) != JOURNAL_HEALTHY) (void)mend();
            pump();
            op_save(&L[i]);
        }
    if (wait) for (int i = 0; i < 6; i++) { if (journal_state(J) != JOURNAL_HEALTHY) (void)mend(); pump(); }
    checks_read();
    journal_err e = journal_rotate(J, &rotating);
    if (journal_in_memory(J)) {
        CHECK(e == JOURNAL_SUPERSEDED, "rotate in memory: %d", (int)e);
        return;
    }
    if (later(e, "rotate")) { rotating = NULL; return; }
    rotating_from = W->entries;
    memcpy(rotating_changes, W->changes, sizeof rotating_changes);
    say("%u: rotate", W->entries);
    for (int turn = 0; wait && rotating; turn++) {
        CHECK(turn < 4000, "a rotation never ends");
        if (journal_state(J) != JOURNAL_HEALTHY) (void)journal_reconcile(J);
        pump();
        notes_read(); /* what counts as durable between the rename and the directory */
    }
}

static void op_tabs(void)
{
    journal_tabs_entry e[LIVE];
    uint32_t n = 0, leave = rnd(3) ? LIVE : rnd(LIVE);
    uint64_t names = 0;
    for (uint32_t i = 0; i < LIVE; i++) {
        if (L[i].o < 0) continue;
        if (i == leave % BUSY && leave < LIVE && L[i].step == S_NONE && !L[i].check) continue;
        e[n++] = (journal_tabs_entry){L[i].v.owner, rnd(5) ? JOURNAL_TABS_OPEN : JOURNAL_TABS_CLOSED_KEPT};
        names |= UINT64_C(1) << L[i].o;
    }
    uint8_t p[8 + 12 * LIVE];
    size_t len = 0;
    REQUIRE(journal_tabs_encode(p, sizeof p, &len, e, n, JOURNAL_TABS_NO_ACTIVE) == JOURNAL_CODEC_OK);
    state *w = will(-1, NULL);
    w->n = (uint32_t)(~names & ((UINT64_C(1) << OWNERS) - 1));
    W->maybe = true;
    journal_request *q = NULL;
    if (!record(JOURNAL_REC_TABS, 0, p, len, &q)) { W->maybe = false; return; }
    landed(q);
    uint32_t at = did();
    say("%u: tabs, gone %x", at, W->log[at - 1].s.n);
    keep(q, at, false);
    for (int i = 0; i < LIVE; i++) if (L[i].o >= 0 && !(names >> L[i].o & 1u)) { if (!L[i].unresolved) closed |= 1u << L[i].o; closed_id[L[i].o] = L[i].id; L[i].o = -1; }
}
/* A closed buffer comes back with the text that the session kept. */
static void op_reopen(live *l)
{
    int from = (int)rnd(OWNERS);
    for (int k = 0; k < OWNERS && !(closed >> from & 1u); k++) from = (from + 1) % OWNERS;
    bool gone;
    const state *s = truth(from, W->entries, &gone);
    if (!s || !gone || !(closed >> from & 1u)) return;
    for (int i = 0; i < LIVE; i++) if (L[i].o == from) return;
    memset(l, 0, sizeof *l);
    l->o = from;
    l->v.owner = (uint64_t)from + 1;
    l->s = *s;
    l->id = closed_id[from];
    l->s.view = 0; /* of no matter: compared only if known */
    journal_command *c = NULL;
    l->s.by_value = true;
    l->s.deps = 0;
    /* a record of any kind brings it back, so the state may hold from BEGIN on */
    journal_err e = journal_command_begin(J, l->v.owner, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c);
    if (e == JOURNAL_OK) { journal_command_abort(c); }
    else if (e == JOURNAL_SOURCE) W->seen[SEEN_FORGOTTEN]++;
    else { (void)later(e, "reopen"); l->o = -1; return; }
    *will(from, NULL) = l->s;
    W->maybe = true;
    if (!ask_checkpoint(l, true)) { W->maybe = false; l->o = -1; return; }
    for (int turn = 0; ; turn++) {
        CHECK(turn < 4000, "a checkpoint never ends");
        if (journal_state(J) != JOURNAL_HEALTHY) (void)mend();
        pump();
        journal_result r = journal_request_result(l->check);
        if (r.status == JOURNAL_WAIT) continue;
        journal_request_release(l->check);
        l->check = NULL;
        if (r.status != JOURNAL_OK) { W->maybe = false; l->o = -1; return; }
        break;
    }
    W->seen[SEEN_REOPEN]++;
    say("%u: owner %d is back", did(), from);
}

/* ---- a save, a step at a time ---- */
static void save_drop(live *l)
{
    if (l->req) journal_request_release(l->req);
    l->req = NULL;
    journal_cutoff_release(l->v.cutoff);
    l->v.cutoff = NULL;
    (void)unlink(l->v.temp);
    l->step = S_NONE;
}
static bool ours(const live *l)
{
    dep now;
    return look_at(l->to, &now) && now.ino == l->v.witness.index_low && now.hash == l->saved_hash;
}
static bool save_record(live *l, journal_save *s)
{
    uint8_t p[136 + 4096];
    size_t n = 0;
    REQUIRE(journal_save_encode(p, sizeof p, &n, s) == JOURNAL_CODEC_OK);
    return record(JOURNAL_REC_SAVE, l->v.owner, p, n, &l->req);
}
static bool cancel(live *l)
{
    uint64_t checkpoint = 0;
    if (l->s.by_value == false && may_be_lost(&l->s)) {
        if (!secure(l)) return false;
    }
    journal_save s = {.phase = JOURNAL_SAVE_CANCELLED, .token = l->v.info.token};
    s.cancelled = (struct journal_save_cancelled){.checkpoint_commit_sequence = checkpoint, .outcome = JOURNAL_SAVE_CANCEL_PRIOR_TARGET};
    dep now;
    if (l->saved && l->key && look_at(l->key_file, &now) && same_dep(&now, &l->key_dep, true)) {
        s.cancelled.saved_content_id = l->saved;
        s.cancelled.flags = JOURNAL_SAVE_CANCEL_HAS_SAVED;
    }
    if (!save_record(l, &s)) return false;
    landed(l->req);
    say("  cancelled, owner %d", l->o);
    W->seen[SEEN_CANCEL]++;
    save_drop(l);
    return true;
}
static void op_save(live *l)
{
    journal_request *q = NULL;
    dep now;
    switch (l->step) {
    case S_NONE: {
        if (l->unresolved) return;
        int f = l->s.bound >= 0 && rnd(4) ? l->s.bound : (int)rnd(FILES);
        for (int i = 0; i < LIVE; i++) if (L[i].o >= 0 && L[i].step != S_NONE && L[i].to == f) return;
        uint64_t displaced = l->key && l->key_file == f ? l->key : 0;
        live before = *l;
        l->to = f;
        saving *v = &l->v;
        uint64_t owner = v->owner;
        *v = (saving){.owner = owner, .id = id_for(l), .size = l->s.n};
        (void)snprintf(v->path, sizeof v->path, "%s", user_path[f]);
        (void)snprintf(v->temp, sizeof v->temp, "%s.tmp%d", user_path[f], l->o);
        if (later(journal_capture(J, owner, displaced, strlen(v->path), &v->info, &v->cutoff), "capture")) {
            *l = before;
            return;
        }
        (void)unlink(v->temp);
        put_file(v->temp, l->s.text, l->s.n);
        journal_wire_identity w = identity_of(v->temp);
        v->witness = (journal_save_witness){w.volume, w.index_low, w.index_high, w.size, journal_crc32c(l->s.text, l->s.n)};
        l->saved_hash = hash_of(l->s.text, l->s.n);
        l->save_n = l->s.n;
        l->save_id = l->id;
        l->save_since = 0;
        l->untouched = true;
        l->step = S_CAPTURED;
        say("%u: save of owner %d to %d, key %llu", W->entries, l->o, f, (unsigned long long)v->info.new_key);
        return;
    }
    case S_CAPTURED: {
        /* A23 rule 4: whoever rests on the file that goes stands alone first. */
        for (int i = 0; i < OWNERS; i++) {
            bool gone, rests = false;
            const state *s = truth(i, W->entries, &gone);
            if (!s || gone || i == l->o || s->by_value) continue;
            for (uint32_t k = 0; k < s->deps; k++) rests = rests || s->on[k].file == l->to;
            if (!rests) continue;
            live *peer = NULL;
            for (int j = 0; j < LIVE; j++) if (L[j].o == i) peer = &L[j];
            if (!peer || peer->unresolved || !secure(peer)) { save_drop(l); return; }
        }
        for (uint32_t k = 0; k < l->s.deps && !l->s.by_value; k++) /* a file it only copied from */
            if (l->s.on[k].file == l->to && !(l->key && l->key_file == l->to) && !secure(l)) { save_drop(l); return; }
        journal_save s = {.phase = JOURNAL_SAVE_PREPARED, .token = l->v.info.token};
        s.prepared = (struct journal_save_prepared){
            .previous_key = l->v.info.prior_key, .new_key = l->v.info.new_key, .snapshot_sequence = l->v.info.position.sequence,
            .saved_content_id = l->v.id, .expected_presence = JOURNAL_ABSENT, .witness = l->v.witness,
            .path = (const uint8_t *)l->v.path, .path_len = strlen(l->v.path)};
        l->save_ok = look_at(l->to, &now);
        if (l->save_ok) {
            s.prepared.expected_presence = JOURNAL_PRESENT;
            s.prepared.expected = identity_of(l->v.path);
        }
        if (save_record(l, &s)) l->step = S_PREPARED;
        return;
    }
    case S_PREPARED:
        landed(l->req);
        if (later(journal_sync(J, l->v.cutoff, journal_request_result(l->req).position, &q), "prepared sync")) return;
        journal_request_release(l->req);
        l->req = q;
        l->step = S_SYNCING;
        return;
    case S_SYNCING:
    case S_ENDING: {
        journal_result r = journal_request_result(l->req);
        if (r.status == JOURNAL_WAIT) return;
        if (r.status != JOURNAL_OK) { /* again, in the fresh image; everything is before its end */
            CHECK(r.status == JOURNAL_IO, "barrier %d", (int)r.status);
            (void)mend();
            uint8_t p[5] = {1, 0, 0, 0, (uint8_t)(l->s.view ? l->s.view - 1 : 0)};
            state *w = will(l->o, &l->s);
            w->view = p[4] + 1;
            W->maybe = true;
            if (!record(JOURNAL_REC_VIEW, l->v.owner, p, 5, &q)) { W->maybe = false; return; }
            landed(q);
            l->s.view = p[4] + 1;
            (void)did();
            journal_position at = journal_request_result(q).position;
            journal_request_release(q);
            if (later(journal_sync(J, l->v.cutoff, at, &q), "again")) return;
            journal_request_release(l->req);
            l->req = q;
            return;
        }
        if (l->step == S_ENDING) { save_drop(l); return; }
        journal_request_release(l->req);
        l->req = NULL;
        l->step = S_SYNCED;
        return;
    }
    case S_SYNCED: {
        if (!rnd(6)) { (void)cancel(l); return; }
        for (int i = 0; i < OWNERS; i++) { /* typed meanwhile, on the file that goes? */
            bool gone, rests = false;
            const state *s = truth(i, W->entries, &gone);
            if (!s || gone || i == l->o || s->by_value) continue;
            for (uint32_t k = 0; k < s->deps; k++) rests = rests || s->on[k].file == l->to;
            if (rests) { (void)cancel(l); return; }
        }
        for (uint32_t k = 0; k < l->save_since; k++) if (l->save_on[k].file == l->to) { (void)cancel(l); return; }
        REQUIRE(rename(l->v.temp, l->v.path) == 0);
        W->changes[l->to]++;
        REQUIRE(look_at(l->to, &now));
        now.attested = true;
        l->s.on[0] = now;
        l->s.deps = 1;
        for (uint32_t k = 0; k < l->save_since && l->s.deps < 6; k++) l->s.on[l->s.deps++] = l->save_on[k];
        *will(l->o, NULL) = l->s;
        say("%u: renamed, owner %d to %d", did(), l->o, l->to);
        l->step = S_RENAMED;
        return;
    }
    case S_RENAMED:
    case S_DECLARED: {
        if (!ours(l)) { /* a stranger took the name, or wrote into it */
            if (secure(l)) (void)cancel(l);
            return;
        }
        uint8_t p[72 + 4096];
        size_t n = 0;
        if (l->step == S_RENAMED) {
            encode_generation(l->to, l->v.info.new_key, 0, p, &n);
            if (!record(JOURNAL_REC_GENERATION, 0, p, n, &q)) return;
            landed(q);
            journal_request_release(q);
            REQUIRE(look_at(l->to, &l->declared));
            l->step = S_DECLARED;
            return;
        }
        dep d = l->declared;
        l->v.info.position.image_epoch = 0;
        journal_save s = {.phase = JOURNAL_SAVE_FINISHED, .token = l->v.info.token};
        s.finished = (struct journal_save_finished){.installed_key = l->v.info.new_key, .snapshot_sequence = l->v.info.position.sequence,
            .saved_content_id = l->v.id, .path = (const uint8_t *)l->v.path, .path_len = strlen(l->v.path)};
        state *w = will(l->o, &l->s);
        w->bound = l->to;
        d.attested = true;
        for (uint32_t k = 0; k < w->deps; k++) if (w->on[k].file == l->to && w->on[k].ino == d.ino) w->on[k] = d;
        W->maybe = true;
        if (!save_record(l, &s)) { W->maybe = false; return; }
        landed(l->req);
        l->s = *w;
        uint32_t at = did();
        say("%u: saved, owner %d in %d", at, l->o, l->to);
        W->seen[SEEN_SAVE]++;
        l->saved = l->save_id;
        l->key = l->v.info.new_key;
        l->key_file = l->to;
        l->key_dep = d;
        l->key_dep.attested = true;
        size_t size;
        uint8_t *b = get_file(user_path[l->to], &size);
        CHECK(hash_of(b, size) == l->saved_hash, "driver: saved file");
        memcpy(l->origin, b, size);
        l->origin_n = (uint32_t)size;
        free(b);
        if (later(journal_sync(J, l->v.cutoff, journal_request_result(l->req).position, &q), "finished sync")) { l->step = S_FINISHED; return; }
        journal_request_release(l->req);
        l->req = q;
        l->step = S_ENDING;
        return;
    }
    case S_FINISHED:
        if (later(journal_sync(J, l->v.cutoff, journal_request_result(l->req).position, &q), "finished sync")) return;
        journal_request_release(l->req);
        l->req = q;
        l->step = S_ENDING;
        return;
    }
}

/* ---- a start and what it must find ---- */

static int file_at(const uint8_t *path, size_t n)
{
    for (int f = 0; f < FILES; f++) if (strlen(user_path[f]) == n && !memcmp(user_path[f], path, n)) return f;
    return -2;
}
/* -1 untitled; -3 nothing said */
static int bound_by(session *s, uint64_t owner)
{
    int bound = -3;
    bool settled = false;
    for (size_t i = 0; i < s->controls; i++) {
        const journal_frame *f = &s->control[i];
        journal_target t;
        journal_save v;
        journal_base b;
        if (f->buffer_id != owner) continue;
        if (journal_target_decode(f, &t) == JOURNAL_CODEC_OK) {
            bound = t.binding == JOURNAL_TARGET_UNTITLED ? -1 : file_at(t.path, t.path_len);
            settled = true;
        } else if (journal_save_decode(f, &v) == JOURNAL_CODEC_OK && v.phase == JOURNAL_SAVE_FINISHED) {
            bound = file_at(v.finished.path, v.finished.path_len);
            settled = true;
        } else if (!settled && journal_base_decode(f, &b) == JOURNAL_CODEC_OK) {
            for (size_t k = 0; k < s->controls; k++) {
                journal_generation g;
                if (journal_generation_decode(&s->control[k], &g) == JOURNAL_CODEC_OK && g.key == b.generation_key)
                    bound = file_at(g.location, g.location_len);
            }
        }
    }
    return bound;
}

/* NULL, or why this start does not show the state after count entries. */
static const char *differs(session *s, uint32_t count)
{
    static char why[200];
    for (int i = 0; i < OWNERS; i++) {
        bool gone;
        const state *t = truth(i, count, &gone);
        if (t && t->any && !gone) continue;
        found_buffer *b = session_buffer(s, (uint64_t)i + 1);
        if (!t || gone) {
            if (b && (!t ? b->tree && piece_length(piece_tree_view(b->tree)) : true)) {
                (void)snprintf(why, sizeof why, "owner %d should not be there", i);
                return why;
            }
            continue;
        }
        if (!b) {
            if (!t->n && t->by_value && t->bound < 0) continue;
            (void)snprintf(why, sizeof why, "owner %d is missing", i);
            return why;
        }
        if (!b->tree) {
            if (may_be_lost(t)) continue;
            (void)snprintf(why, sizeof why, "owner %d is unresolved without a cause", i);
            return why;
        }
        if (!tree_is(b->tree, t->text, t->n)) {
            (void)snprintf(why, sizeof why, "owner %d has another text, %llu bytes for %u", i,
                           (unsigned long long)piece_length(piece_tree_view(b->tree)), t->n);
            return why;
        }
        int bound = bound_by(s, b->owner);
        if (bound != t->bound && !(bound == -3 && t->bound == -1)) {
            (void)snprintf(why, sizeof why, "owner %d is bound to %d, not %d", i, bound, t->bound);
            return why;
        }
        const journal_frame *v = session_control(s, b->owner, JOURNAL_REC_VIEW);
        if (t->view && (!v || v->payload[4] != t->view - 1)) {
            (void)snprintf(why, sizeof why, "owner %d has another view", i);
            return why;
        }
    }
    for (size_t i = 0; i < s->buffers; i++) if (s->buffer[i].owner > OWNERS) return "a stranger";
    return NULL;
}
static void saved_is_true(session *s)
{
    for (size_t i = 0; i < s->buffers; i++) {
        const found_buffer *b = &s->buffer[i];
        if (!b->saved_id) continue;
        int f = bound_by(s, b->owner);
        dep now;
        if (b->pending) continue;
        CHECK(f >= 0 && look_at(f, &now), "owner %llu counts as saved in a file that is not there", (unsigned long long)b->owner);
        CHECK(b->saved_id < IDS && W->ids[b->saved_id] == now.hash, "owner %llu: the saved id is not the file's text", (unsigned long long)b->owner);
        if (b->saved_id == b->current_id && b->tree) {
            size_t n;
            uint8_t *text = get_file(user_path[f], &n);
            CHECK(tree_is(b->tree, text, n), "owner %llu looks saved and is not", (unsigned long long)b->owner);
            free(text);
            W->seen[SEEN_CLEAN]++;
        }
    }
}

static void known_origin(live *l);
static void start_session(work_pool *pool)
{
    bool lost = W->lost;
    for (uint32_t i = 0; i < W->inodes; i++) W->disk[i].carried = W->disk[i].hole_from != W->disk[i].hole_to;
    for (uint32_t i = 0; W->compacted && i <= W->entries; i++) /* the smaller image knows no content of a large file */
        for (uint32_t k = 0; k < W->log[i].s.deps; k++) if (W->log[i].s.on[k].size > 4096) W->log[i].s.on[k].attested = false;
    W->compacted = false;
    atomic_store(&gate, true);
    uint64_t limit = 0;
    struct stat st;
    if (!rnd(3) && stat(journal_path, &st) == 0) limit = (uint64_t)st.st_size + 40000 + rnd(40000);
    W->seen[SEEN_START]++;
    char beside[220];
    (void)snprintf(beside, sizeof beside, "%s.copy", journal_path);
    W->copy_left = ino_at(beside) != 0;
    (void)snprintf(beside, sizeof beside, "%s.unreported-1", journal_path);
    W->copy_left = W->copy_left || ino_at(beside) != 0;
    /* the pump of the fixture: nothing but the start itself runs */
    S = (session){.r = {.pool = pool, .fd = -1}, .reserve = reserve};
    session_start(&S, pool, reserve, journal_path, limit);
    J = S.r.j;
    while (atomic_load(&jobs) > 0) os_sleep_ns(3000);
    atomic_store(&gate, false);
    if (S.damages) W->seen[SEEN_DAMAGED]++;
    CHECK(S.result.status == JOURNAL_OK || S.result.status == JOURNAL_SOURCE ||
              (S.result.status == JOURNAL_DAMAGED && (W->holes || W->copy_left)),
          "start ended %d", (int)S.result.status);
    /* Which prefix of the truth is this? */
    if (W->in_memory) { /* what was in memory alone is gone, as the user was told */
        W->seen[SEEN_MEMORY_LOST]++;
        CHECK(W->named <= W->entries && W->durable <= W->named, "driver: %u named, %u durable", W->named, W->durable);
        W->entries = W->named;
        W->maybe = W->named_maybe;
        W->in_memory = false;
    }
    uint32_t last = W->entries + (W->maybe ? 1 : 0), first = lost ? W->durable : W->entries, found = UINT32_MAX;
    const char *why = NULL, *newest = NULL;
    for (uint32_t c = last + 1; c-- > first;) {
        why = differs(&S, c);
        if (why) say("  not %u: %s", c, why);
        if (c == W->entries && why) newest = strdup(why);
        if (!why) { found = c; break; }
    }
    if (found == UINT32_MAX) keep_image();
    CHECK(found != UINT32_MAX, "no state between %u and %u fits: %s", first, last, newest ? newest : why);
    say("start: %u of [%u, %u], %zu buffers%s", found, first, last, S.buffers, lost ? ", after a lost machine" : "");
    saved_is_true(&S);
    /* the log begins again */
    static state base[OWNERS];
    static bool have[OWNERS], away[OWNERS];
    for (int i = 0; i < OWNERS; i++) {
        const state *t = truth(i, found, &away[i]);
        have[i] = t != NULL;
        if (!t) continue;
        base[i] = *t;
        for (uint32_t c = found; c-- > first;) { /* an older state that fits as well may be the one that is there */
            bool g;
            const state *o = truth(i, c, &g);
            if (g || !o || (o->by_value == t->by_value && (t->by_value || (o->deps == t->deps && !memcmp(o->on, t->on, t->deps * sizeof *t->on))))) continue;
            if (differs(&S, c)) continue;
            base[i].by_value = false;
            base[i].deps = 1;
            base[i].on[0] = (dep){.fuzzy = true};
            break;
        }
        found_buffer *b = session_buffer(&S, (uint64_t)i + 1);
        if (away[i] || !b) continue;
        if (!b->tree) {
            base[i].any = t->any || first < last;
        } else if (t->any) { /* whatever it is, it is that from now on */
            piece_iter it;
            const uint8_t *run;
            base[i].n = 0;
            piece_iter_init(&it, piece_tree_view(b->tree), 0);
            for (size_t k; (k = piece_iter_next(&it, &run)); base[i].n += (uint32_t)k) {
                CHECK(base[i].n + k <= CAP, "text too long");
                memcpy(base[i].text + base[i].n, run, k);
            }
            base[i].any = base[i].by_value = false;
            base[i].deps = 1;
            base[i].on[0] = (dep){.fuzzy = true};
            int bound = bound_by(&S, b->owner);
            base[i].bound = bound == -3 ? -1 : bound;
            base[i].view = 0;
        }
    }
    W->lost = false;
    W->entries = 0;
    W->maybe = false;
    uint32_t mask = 0;
    created = 0;
    for (int i = 0; i < OWNERS; i++) {
        if (!have[i]) continue;
        *will(i, NULL) = base[i];
        (void)did();
        if (away[i]) mask |= 1u << i;
    }
    will(-1, NULL)->n = mask;
    (void)did();
    W->durable = 0; /* a recovered tail may be page cache only */
    W->base = W->entries;
    for (int i = 0; i < LIVE; i++) L[i] = (live){.o = -1};
    unattended = 0;
    int n = 0;
    for (size_t i = 0; i < S.buffers; i++) {
        found_buffer *b = &S.buffer[i];
        int o = (int)b->owner - 1;
        if (!have[o] || away[o]) {
            if (b->pending) { journal_cutoff_release(b->pending); b->pending = NULL; unattended |= 1u << o; }
            continue;
        }
        CHECK(n < LIVE, "driver: too many live");
        live *l = &L[n++];
        l->o = o;
        l->v.owner = b->owner;
        l->s = base[o];
        l->unresolved = b->tree == NULL;
        l->id = b->current_id;
        l->saved = b->saved_id;
        CHECK(b->current_id && b->current_id < IDS, "id %llu", (unsigned long long)b->current_id);
        if (b->tree) W->ids[b->current_id] = hash_of(l->s.text, l->s.n);
        if (b->current_id > W->next_id) W->next_id = b->current_id;
        if (l->unresolved) W->seen[SEEN_UNRESOLVED]++;
        known_origin(l);
        if (b->pending) {
            W->seen[SEEN_PENDING]++;
            const journal_frame *f = NULL;
            journal_save v;
            for (size_t c = 0; c < S.controls; c++)
                if (S.control[c].buffer_id == b->owner && journal_save_decode(&S.control[c], &v) == JOURNAL_CODEC_OK &&
                    v.phase == JOURNAL_SAVE_PREPARED) f = &S.control[c];
            CHECK(f, "a cutoff without its PREPARED");
            REQUIRE(journal_save_decode(f, &v) == JOURNAL_CODEC_OK);
            l->v.cutoff = b->pending;
            b->pending = NULL;
            l->to = file_at(v.prepared.path, v.prepared.path_len);
            l->v.info = (journal_capture_info){.position.sequence = v.prepared.snapshot_sequence, .token = v.token, .new_key = v.prepared.new_key};
            l->v.id = l->save_id = v.prepared.saved_content_id;
            l->v.witness = v.prepared.witness;
            l->saved_hash = W->ids[l->v.id];
            (void)snprintf(l->v.path, sizeof l->v.path, "%s", user_path[l->to]);
            (void)snprintf(l->v.temp, sizeof l->v.temp, "%s.tmp%d", user_path[l->to], l->o);
            l->step = ours(l) ? S_RENAMED : S_SYNCED;
        }
    }
    created = 0;
    /* ids go up; the writer knows the highest, and so do we by asking for one */
    session_drop(&S);
}
/* What a session reads from the controls: the key of the buffer's origin. */
static void known_origin(live *l)
{
    uint64_t key = 0;
    for (size_t i = 0; i < S.controls; i++) {
        journal_save v;
        journal_base b;
        if (S.control[i].buffer_id != l->v.owner) continue;
        if (journal_save_decode(&S.control[i], &v) == JOURNAL_CODEC_OK && v.phase == JOURNAL_SAVE_FINISHED) key = v.finished.installed_key;
        if (journal_base_decode(&S.control[i], &b) == JOURNAL_CODEC_OK) key = b.generation_key;
    }
    for (size_t i = 0; i < S.controls && key; i++) {
        journal_generation g;
        dep now;
        if (journal_generation_decode(&S.control[i], &g) != JOURNAL_CODEC_OK || g.key != key) continue;
        l->key = key;
        l->key_file = file_at(g.location, g.location_len);
        if (!look_at(l->key_file, &now) || now.size > CAP) return;
        l->key_dep = now;
        if (now.ino != g.identity.index_low || (uint64_t)now.size != g.identity.size || now.mtime != g.identity.mtime_ns ||
            now.ctime != g.identity.ctime_ns) return;
        size_t n;
        uint8_t *b = get_file(user_path[l->key_file], &n);
        memcpy(l->origin, b, n);
        l->origin_n = (uint32_t)n;
        free(b);
    }
}
/* After a start an open save whose temp never got the name is cancelled; an
 * unresolved one keeps its cutoff. */
static void settle_pending(void)
{
    for (int i = 0; i < LIVE; i++) {
        live *l = &L[i];
        if (l->o < 0 || l->step == S_NONE) continue;
        if (l->unresolved) continue;
        if (l->step == S_SYNCED) {
            for (int t = 0; l->step != S_NONE && t < 200; t++) { if (!cancel(l)) { (void)mend(); pump(); } }
        }
    }
}

static void session_run(void)
{
    work_pool *pool = fixture_pool();
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    (void)alarm(60);
    armed = true;
    faults = 0;
    W->steps = 0;
    W->died_at = 0;
    uint32_t end = rnd(4);          /* 0: quit, else a kill */
    if (end) W->died_at = 1 + rnd(rnd(3) ? 250 : 25);
    start_session(pool);
    { /* the next owner id */
        uint64_t top = 0;
        for (int i = 0; i < OWNERS; i++) { bool g; if (truth(i, W->entries, &g)) top = (uint64_t)i + 1; }
        created = top;
    }
    settle_pending();
    faults = rnd(2) ? 0 : 5 + rnd(60);
    name_faults = rnd(3) ? faults : 500;
    uint32_t ops = 20 + rnd(160);
    for (uint32_t i = 0; i < ops && W->entries < LOG - 200; i++) {
        if (journal_state(J) != JOURNAL_HEALTHY && rnd(3)) (void)mend();
        notes_read();
        checks_read();
        live *l = &L[rnd(4) ? rnd(BUSY) : rnd(LIVE)];
        uint32_t k = rnd(100);
        if (k < 14) { pump(); continue; }
        if (k < 18) { op_rotate(rnd(4) != 0); continue; }
        if (W->moves && !rnd(12)) { move(journal_in_memory(J), rnd(4) != 0); continue; }
        if (k < 24) { op_sync(); continue; }
        if (k < 27) { op_tabs(); continue; }
        if (k < 33) { foreign((int)rnd(FILES)); continue; }
        if (l->o < 0) {
            if (l >= L + BUSY) continue;
            if (k < 60) op_open(l, (int)rnd(FILES));
            else if (k < 85) op_reopen(l);
            else op_new(l);
            continue;
        }
        if (l->step != S_NONE && l->unresolved) continue;
        if (k < 58) op_type(l);
        else if (k < 85) op_save(l);
        else if (k < 91) { if (!l->unresolved) (void)ask_checkpoint(l, rnd(2)); }
        else if (k < 96) op_view(l);
        else if (!l->unresolved && l->step == S_NONE && !l->check) op_open(l, l->s.bound >= 0 ? l->s.bound : (int)rnd(FILES));
    }
    if (end && !rnd(3)) { say("KILL at the end"); (void)raise(SIGKILL); }
    /* a quit: everything goes back, and close must come to its end */
    say("quit");
    W->died_at = 0;
    faults = 0;
    for (int i = 0; i < 32; i++) if (notes[i].q) journal_request_release(notes[i].q);
    for (int i = 0; i < LIVE; i++) {
        live *l = &L[i];
        if (l->o < 0) continue;
        if (l->check) journal_request_release(l->check);
        l->check = NULL;
        if (l->req) journal_request_release(l->req);
        if (l->step != S_NONE) journal_cutoff_release(l->v.cutoff);
    }
    if (rotating) journal_request_release(rotating);
    rotating = NULL;
    if (W->in_memory && rnd(3)) move(true, true);
    bool only_close = W->moves && rnd(2); /* nobody repairs: past a gap nobody has to get */
    for (int turn = 0; journal_close(J) != JOURNAL_OK; turn++) {
        CHECK(turn < 4000, "close never ends, state %d", (int)journal_state(J));
        if (journal_state(J) != JOURNAL_HEALTHY && (!only_close || journal_state(J) == JOURNAL_GAP)) (void)journal_reconcile(J);
        pump();
    }
    armed = false;
    work_pool_shutdown(pool);
    piece_reserve_destroy(reserve);
}

/* What the disk of a lost machine shows. */
static void lose_machine(void)
{
    uint64_t name = rnd(2) ? W->name_now : W->name_durable;
    bool newest = name == W->name_now;
    if (!newest) W->seen[SEEN_OLD_IMAGE]++;
    inode *d = NULL;
    for (uint32_t i = 0; i < W->inodes; i++) if (W->disk[i].ino == name) d = &W->disk[i];
    CHECK(d, "driver: no inode");
    if (d->carried) return; /* no journal can know: the record says so */
    static uint8_t b[IMAGE];
    uint32_t n = d->size;
    memcpy(b, d->bytes, n);
    if (name == ino_at(journal_path)) { /* some of the tail made it */
        size_t whole;
        uint8_t *now = get_file(journal_path, &whole);
        CHECK(whole >= n && whole <= IMAGE, "driver: image %zu, durable %u", whole, n);
        CHECK(d->hole_from != d->hole_to || !memcmp(now, b, n) || !n, "driver: durable bytes moved");
        uint32_t more = whole > n && rnd(3) ? rnd((uint32_t)(whole - n) + 1) : 0;
        memcpy(b + n, now + n, more);
        free(now);
        if (d->hole_from != d->hole_to && n + more > d->hole_from)
            memset(b + d->hole_from, 0, (n + more < d->hole_to ? n + more : d->hole_to) - d->hole_from);
        n += more;
    }
    REQUIRE(unlink(journal_path) == 0);
    put_file(journal_path, b, n);
    char fresh[220];
    (void)snprintf(fresh, sizeof fresh, "%s.new", journal_path);
    (void)unlink(fresh);
    if (rnd(2)) put_file(fresh, b, n ? rnd(n) : 0);
    if (W->moves) { /* and of a copy any part, or nothing */
        (void)snprintf(fresh, sizeof fresh, "%s.copy", journal_path);
        if (ino_at(fresh) && rnd(2)) REQUIRE(truncate(fresh, rnd(IMAGE / 8)) == 0);
        else if (rnd(2)) (void)unlink(fresh);
    }
    W->lost = true;
    if (d->hole_from != d->hole_to) W->holes = true;
    uint32_t was = d->size;
    W->inodes = 0; /* what is there now is what the disk has */
    W->name_now = W->name_durable = ino_at(journal_path);
    d = inode_of(W->name_now);
    d->size = n;
    memcpy(d->bytes, b, n);
    say("MACHINE LOST: %s image, %u bytes, %u were durable", newest ? "the" : "the older", n, was);
}

static bool run_seed(uint64_t seed, bool moves)
{
    memset(W, 0, offsetof(world, seen));
    W->seed = seed * UINT64_C(0x9e3779b97f4a7c15) + 1;
    W->moves = moves;
    for (int f = 0; f < FILES; f++) {
        uint8_t b[CAP];
        (void)unlink(user_path[f]);
        put_file(user_path[f], b, content(b, f & 1));
    }
    DIR *d = opendir(dir);
    for (struct dirent *e; (e = readdir(d));) if (!strncmp(e->d_name, "journal", 7) || strstr(e->d_name, ".tmp") || strstr(e->d_name, ".away")) (void)unlinkat(dirfd(d), e->d_name, 0);
    closedir(d);
    for (int s = 0; s < 8; s++) {
        say("---- session %d", s);
        (void)fflush(NULL);
        pid_t child = fork();
        REQUIRE(child >= 0);
        if (!child) { session_run(); (void)fflush(NULL); _exit(0); }
        int status = 0;
        REQUIRE(waitpid(child, &status, 0) == child);
        bool killed = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
        if (!killed && !(WIFEXITED(status) && !WEXITSTATUS(status))) {
            (void)fprintf(stderr, "seed %llu%s, session %d: %s %d\n", (unsigned long long)seed, moves ? " with moves" : "", s,
                          WIFSIGNALED(status) ? "signal" : "exit", WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
            return false;
        }
        W->seen[killed ? SEEN_KILL : SEEN_QUIT]++;
        /* The truth begins at what the last whole start found; before that is
         * durable, a lost machine could show something older. */
        if (rnd(2) && W->name_durable && W->durable >= W->base && ino_at(journal_path)) {
            W->seen[SEEN_LOSS]++;
            lose_machine();
        }
    }
    return true;
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    uint64_t first = 1, count = 70;
    const char *seeds = getenv("STORM_SEEDS"), *where = getenv("STORM_DIR");
    trace = getenv("STORM_TRACE") != NULL;
    if (seeds) REQUIRE(sscanf(seeds, "%" SCNu64 ",%" SCNu64, &first, &count) == 2);
    if (where) {
        REQUIRE(snprintf(dir, sizeof dir, "%s/storm-%ld", where, (long)getpid()) < (int)sizeof dir && mkdir(dir, 0700) == 0);
    } else {
        place p = place_new();
        REQUIRE(snprintf(dir, sizeof dir, "%s", p.dir) < (int)sizeof dir);
    }
    REQUIRE(snprintf(journal_path, sizeof journal_path, "%s/journal", dir) < (int)sizeof journal_path);
    for (int f = 0; f < FILES; f++) REQUIRE(snprintf(user_path[f], sizeof user_path[f], "%s/file%d", dir, f) < (int)sizeof user_path[f]);
    W = mmap(NULL, sizeof *W, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    REQUIRE(W != MAP_FAILED);
    struct stat st;
    REQUIRE(stat(dir, &st) == 0);
    home = st.st_dev;
    unsigned failed = 0;
    const char *only = getenv("STORM_MOVES");
    for (int moves = 0; moves < 2; moves++)
        for (uint64_t s = first; s < first + count && (!only || atoi(only) == moves); s++) failed += !run_seed(s, moves);
    (void)printf("storm: %" PRIu64 " seeds, %u failed;", count, failed);
    for (int i = 0; i < SEEN_N; i++) (void)printf(" %s %" PRIu64, seen_names[i], W->seen[i]);
    (void)printf(" MiB %" PRIu64 "\n", W->total >> 20);
    place p = {{0}, {0}};
    memcpy(p.dir, dir, sizeof p.dir - 1);
    if (strlen(dir) < sizeof p.dir) place_remove(&p);
    return failed ? 1 : 0;
}
