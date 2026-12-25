/* The rig of savectl's suites, fuzzer and bench: real files under build/, one
 * worker, a session that answers as the test says, and a journal behind one
 * small set of verbs. With SAVECTL_REAL_WRITER that is the landed writer on an
 * unlinked image, otherwise the flat double. Faults enter through -Wl,--wrap
 * at the os and work seams. Nothing here reads the controller's insides. */
#ifndef TESTS_SAVECTL_RIG_H
#define TESTS_SAVECTL_RIG_H

#include "savectl/savectl.h"
#include "file/file_test.h"
#ifdef SAVECTL_REAL_WRITER
#include "../journal_fixture.h"
#else
#include "savectl_journal_double.h"
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "%s:%d: FAIL %s (in %s)\n", __FILE__, __LINE__, #x, rig_test); exit(1); } } while (0)
#define BROKEN(what) do { \
    fprintf(stderr, "%s:%d: FAIL %s (in %s)\n", __FILE__, __LINE__, what, rig_test); exit(1); } while (0)
static const char *rig_test = "?";

/* ---- faults at the os seam: counts are "the next n calls" ------------------ */
static _Atomic int fault_dir_sync, fault_file_sync, fault_stat_path, fault_submit;
typedef enum rename_fault { RENAME_OK, RENAME_REFUSED, RENAME_LOST } rename_fault;
static _Atomic int fault_rename; /* rename_fault, once */
static _Atomic unsigned renames, submits, name_looks; /* name_looks: a worker asked for a name */
static _Thread_local bool on_ui;
static bool submit_waits; /* a worker so fast that its job ends within the turn */
static bool fault_reserve; /* the UI's next reservation, once */
static _Atomic bool skip_sync; /* the fuzzer and the sweep judge order, not durability */
#define SYNC(real) (atomic_load(&skip_sync) ? OS_OK : (real))
os_err __real_os_vm_reserve(void **out, size_t bytes);
os_err __wrap_os_vm_reserve(void **out, size_t bytes);
os_err __wrap_os_vm_reserve(void **out, size_t bytes)
{
    if (on_ui && fault_reserve) { fault_reserve = false; return OS_E_NOMEM; }
    return __real_os_vm_reserve(out, bytes);
}
/* The bytes the disk of the user's files still takes; negative: no limit. The
 * journal's records do not come this way. */
static _Atomic int64_t disk_room = -1;
os_err __real_os_file_write(os_file *f, const void *buf, size_t n, size_t *done);
os_err __wrap_os_file_write(os_file *f, const void *buf, size_t n, size_t *done);
os_err __wrap_os_file_write(os_file *f, const void *buf, size_t n, size_t *done)
{
    int64_t room = atomic_load(&disk_room);
    if (room < 0) return __real_os_file_write(f, buf, n, done);
    *done = 0;
    if (room == 0) return OS_E_NOSPC;
    os_err e = __real_os_file_write(f, buf, n < (size_t)room ? n : (size_t)room, done);
    atomic_fetch_sub(&disk_room, (int64_t)*done);
    return e;
}
os_err __real_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d)
{
    if (atomic_load(&fault_dir_sync) > 0) { atomic_fetch_sub(&fault_dir_sync, 1); return OS_E_IO; }
    return SYNC(__real_os_dir_sync(d));
}
os_err __real_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f)
{
    if (atomic_load(&fault_file_sync) > 0) { atomic_fetch_sub(&fault_file_sync, 1); return OS_E_IO; }
    return SYNC(__real_os_file_sync(f));
}
/* A gate stops the worker. Either at a step of file_temp_*, or in the first
 * read-back of a verification, or as a look at a name starts. */
enum { GATE_VERIFY = 100, GATE_LOOK };
static _Atomic int gate_step, gate_entered, gate_open;
static void gate_wait(int step)
{
    if (atomic_load(&gate_step) != step) return;
    atomic_store(&gate_step, 0);
    atomic_store(&gate_entered, 1);
    while (!atomic_load(&gate_open)) os_sleep_ns(20000);
    atomic_store(&gate_entered, 0);
}
os_err __real_os_stat_path(const char *path, unsigned flags, os_stat *st);
os_err __wrap_os_stat_path(const char *path, unsigned flags, os_stat *st);
os_err __wrap_os_stat_path(const char *path, unsigned flags, os_stat *st)
{
    if (!on_ui) {
        atomic_fetch_add(&name_looks, 1);
        gate_wait(GATE_LOOK);
    }
    if (!on_ui && atomic_load(&fault_stat_path) > 0) { /* the test's own looks work */
        atomic_fetch_sub(&fault_stat_path, 1);
        return OS_E_IO;
    }
    return __real_os_stat_path(path, flags, st);
}
os_err __real_os_rename_at(const os_dir *a, const char *b, const os_dir *c, const char *d,
                           os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *b, const os_dir *c, const char *d,
                           os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *b, const os_dir *c, const char *d,
                           os_rename_mode m)
{
    atomic_fetch_add(&renames, 1);
    switch ((rename_fault)atomic_exchange(&fault_rename, RENAME_OK)) {
    case RENAME_REFUSED: return OS_E_IO;
    case RENAME_LOST: /* the temp went elsewhere: no name proves anything */
        (void)__real_os_rename_at(a, b, c, "lost.away", OS_RENAME_REPLACE);
        return OS_E_IO;
    case RENAME_OK: break;
    }
    return __real_os_rename_at(a, b, c, d, m);
}
work_handle __real_work_submit(work_pool *p, work_job job);
/* The latest job of each slot. The pool's own busy flag clears just before a
 * handle reads as finished, so only the handle says that a job is over. */
static work_handle jobs_out[WORK_MAX_JOBS];
static work_handle submit(work_pool *p, work_job job)
{
    work_handle h = __real_work_submit(p, job);
    if (h.epoch != 0) jobs_out[h.slot] = h;
    return h;
}
work_handle __wrap_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job)
{
    if (atomic_load(&fault_submit) > 0) { atomic_fetch_sub(&fault_submit, 1); return (work_handle){0, 0}; }
    atomic_fetch_add(&submits, 1);
    work_handle h = submit(p, job);
    while (submit_waits && !work_handle_finished(p, h)) os_sleep_ns(1000);
    return h;
}

os_err __real_os_file_pread(os_file *f, void *buf, size_t n, uint64_t off, size_t *got);
os_err __wrap_os_file_pread(os_file *f, void *buf, size_t n, uint64_t off, size_t *got);
os_err __wrap_os_file_pread(os_file *f, void *buf, size_t n, uint64_t off, size_t *got)
{
    gate_wait(GATE_VERIFY);
    return __real_os_file_pread(f, buf, n, off, got);
}
/* A foreign program replaces that path once, at that step. */
static _Atomic int foreign_step;
static char foreign_path[OS_PATH_MAX];
static const char *foreign_text;
static void replace_file(const char *path, const char *text);
static void rig_step(void *ctx, int step)
{
    (void)ctx;
    int want = step;
    if (atomic_compare_exchange_strong(&foreign_step, &want, 0)) replace_file(foreign_path, foreign_text);
    gate_wait(step);
}
static inline void gate_at(int step)
{
    atomic_store(&gate_open, 0);
    atomic_store(&gate_step, step);
}
static inline void gate_release(void)
{
    atomic_store(&gate_step, 0);
    atomic_store(&gate_open, 1);
    while (atomic_load(&gate_entered)) os_sleep_ns(20000);
}
static inline void foreign_at(int step, const char *path, const char *text)
{
    CHECK(snprintf(foreign_path, sizeof foreign_path, "%s", path) < (int)sizeof foreign_path);
    foreign_text = text;
    atomic_store(&foreign_step, step);
}

/* ---- files -------------------------------------------------------------------- */
static void write_file(const char *path, const void *bytes, size_t n, int flags)
{
    int fd = open(path, O_WRONLY | O_CREAT | flags, 0600);
    CHECK(fd >= 0 && write(fd, bytes, n) == (ssize_t)n && close(fd) == 0);
}
/* As a foreign editor saves: a new inode under the old name. */
static void replace_file(const char *path, const char *text)
{
    char temp[OS_PATH_MAX];
    CHECK(snprintf(temp, sizeof temp, "%s.foreign", path) < (int)sizeof temp);
    write_file(temp, text, strlen(text), O_TRUNC);
    CHECK(rename(temp, path) == 0);
}
static inline bool holds(const char *path, const char *text)
{
    static char got[1 << 20];
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, got, sizeof got);
    CHECK(n >= 0 && close(fd) == 0);
    return (size_t)n == strlen(text) && memcmp(got, text, (size_t)n) == 0;
}
static inline int count_names(const char *dir, const char *needle)
{
    DIR *d = opendir(dir);
    CHECK(d != NULL);
    int n = 0;
    for (struct dirent *e; (e = readdir(d)) != NULL;) n += strstr(e->d_name, needle) != NULL;
    CHECK(closedir(d) == 0);
    return n;
}
/* A rig's own directory and the files in it. */
static inline void write_file_in_place(const char *path, const char *text)
{
    write_file(path, text, strlen(text), 0); /* the same inode, new times */
}
static inline void remove_dir(const char *path)
{
    DIR *d = opendir(path);
    CHECK(d != NULL);
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
            CHECK(unlinkat(dirfd(d), e->d_name, 0) == 0);
    CHECK(closedir(d) == 0 && rmdir(path) == 0);
}
static inline int count_fds(void) { return count_names("/proc/self/fd", ""); }

/* ---- the journal behind verbs ----------------------------------------------------- */
typedef enum torn { TORN_NONE, TORN_PREPARED, TORN_DECLARED, TORN_FINISHED, TORN_CANCELLED } torn;

#ifdef SAVECTL_REAL_WRITER
static torn bk_torn;
static bool bk_stuck; /* a reconcile that still cannot write */
static _Atomic int bk_lost, bk_hold, bk_in_sync;
os_err __real_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done)
{
    const uint8_t *b = buf;
    torn is = TORN_NONE;
    if (n >= 36 && b[8] == JOURNAL_REC_GENERATION) is = TORN_DECLARED;
    if (n >= 36 && b[8] == JOURNAL_REC_SAVE)
        is = b[32] == JOURNAL_SAVE_PREPARED ? TORN_PREPARED
             : b[32] == JOURNAL_SAVE_FINISHED ? TORN_FINISHED : TORN_CANCELLED;
    if (bk_stuck) { *done = 0; return OS_E_IO; }
    if (is != TORN_NONE && is == bk_torn) {
        bk_torn = TORN_NONE;
        bk_stuck = true;
        (void)__real_os_file_pwrite_once(f, buf, n / 2, off, done);
        return OS_OK;
    }
    return __real_os_file_pwrite_once(f, buf, n, off, done);
}
os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    atomic_store(&bk_in_sync, 1);
    while (atomic_load(&bk_hold)) os_sleep_ns(20000);
    atomic_store(&bk_in_sync, 0);
    if (atomic_load(&bk_lost) > 0 && atomic_fetch_sub(&bk_lost, 1) == 1) return OS_E_IO;
    return __real_os_file_sync_data(f);
}
static inline void bk_tear(journal *j, torn which) { (void)j; bk_torn = which; }
static inline void bk_hold_barriers(journal *j, bool on) { (void)j; atomic_store(&bk_hold, on); }
static inline void bk_lose_barrier(journal *j, unsigned skip) { (void)j; atomic_store(&bk_lost, (int)skip + 1); }
static inline void bk_reconcile(journal *j)
{
    bk_stuck = false;
    CHECK(journal_reconcile(j) == JOURNAL_OK);
}
static inline bool bk_waiting(const journal *j)
{
    (void)j;
    return atomic_load(&bk_hold) && atomic_load(&bk_in_sync);
}
#else
static inline void bk_tear(journal *j, torn which) { sj_tear(j, (sj_record)which, true); }
static inline void bk_hold_barriers(journal *j, bool on) { sj_hold(j, SJ_SYNC, on); }
static inline void bk_lose_barrier(journal *j, unsigned skip) { sj_next_barrier(j, skip, SJ_LOST); }
static inline void bk_reconcile(journal *j) { CHECK(journal_reconcile(j) == JOURNAL_OK); }
static inline bool bk_waiting(const journal *j) { (void)j; return false; }
#endif

/* What reached the journal, from the image itself where there is one. */
typedef struct written {
    unsigned prepared, declared, finished, cancelled, checkpoints;
    journal_save cancel; /* the latest one */
    uint64_t commit;     /* sequence of the latest checkpoint COMMIT */
} written;
#ifdef SAVECTL_REAL_WRITER
static inline written bk_written(const rig *r)
{
    image im;
    image_read(&im, r->fd);
    written w = {0};
    size_t at = 0;
    uint64_t seq = 0;
    journal_frame f;
    while (image_next(&im, &at, &seq, &f)) {
        if (f.type == JOURNAL_REC_GENERATION) { /* a capture writes its embargo as one too */
            journal_generation g;
            CHECK(journal_generation_decode(&f, &g) == JOURNAL_CODEC_OK);
            w.declared += (g.flags & JOURNAL_GENERATION_VALUE_ONLY) == 0;
        }
        if (f.type == JOURNAL_REC_CHECKPOINT_COMMIT) { w.checkpoints++; w.commit = f.sequence; }
        if (f.type != JOURNAL_REC_SAVE) continue;
        journal_save save;
        CHECK(journal_save_decode(&f, &save) == JOURNAL_CODEC_OK);
        switch (save.phase) {
        case JOURNAL_SAVE_PREPARED: w.prepared++; break;
        case JOURNAL_SAVE_FINISHED: w.finished++; break;
        case JOURNAL_SAVE_CANCELLED: w.cancelled++; w.cancel = save; break;
        }
    }
    image_free(&im);
    return w;
}
#else
static inline written bk_written(const journal *j)
{
    sj_info i = sj_look(j);
    return (written){i.prepared, i.declared, i.finished, i.cancelled, i.checkpoints,
                     i.last_cancel, i.last_commit};
}
#endif

/* What recovery makes of the owner's latest CANCELLED: a complete end of its
 * token that names no checkpoint, and no text that rests on one. */
#ifdef SAVECTL_REAL_WRITER
static inline bool bk_cancel_protects_nothing(const rig *r, uint64_t owner)
{
    image im;
    image_read(&im, r->fd);
    const journal_operation *cancel = NULL;
    for (const journal_operation *op = im.plan.operations; op != NULL; op = op->next)
        if (op->owner == owner && op->prepared != NULL && op->prepared->terminal == op) cancel = op;
    bool ok = cancel != NULL && cancel->use == JOURNAL_ELIGIBLE && cancel->checkpoint == NULL &&
              cancel->declaration == 0;
    const journal_owner_plan *p = image_owner(&im, owner);
    for (const journal_origin *o = p != NULL ? p->origins : NULL; o != NULL; o = o->older)
        ok = ok && o->decision != cancel && o->test != JOURNAL_INDEPENDENT_TEXT;
    image_free(&im);
    return ok;
}
#endif

/* ---- the rig ------------------------------------------------------------------------ */
typedef struct rig_s rig_t;
typedef struct buf {
    rig_t *r;
    savectl *s;
    uint64_t owner, id, saved_text_id, next_id;
    piece_tree *tree;
    struct file *file;
    void *spent[4]; /* files of reloads, freed at close */
    char path[OS_PATH_MAX];
    /* the session's answers and what it was told */
    savectl_err fence_answer, checkpoint_answer;
    unsigned fence_after; /* that many fences answer OK first */
    bool hold_barriers_at_protect;
    unsigned fences, releases, admissions, checkpoints;
    uint64_t token, key; /* key: the generation the binding names */
    os_identity incoming;
    savectl_settlement last;
} buf;
struct rig_s {
#ifdef SAVECTL_REAL_WRITER
    rig real;
#endif
    work_pool *pool;
    piece_reserve *reserve;
    journal *log;
    char dir[OS_PATH_MAX];
    buf *bufs[2];
    int fds;
    bool worker_held;
};
static _Alignas(64) work_pool rig_pool;

/* What the journal writes, without the caller knowing which one it is. */
static inline written wrote(const rig_t *r)
{
#ifdef SAVECTL_REAL_WRITER
    return bk_written(&r->real);
#else
    return bk_written(r->log);
#endif
}

static inline bool cancel_protects_nothing(const buf *b)
{
#ifdef SAVECTL_REAL_WRITER
    if (!bk_cancel_protects_nothing(&b->r->real, b->owner)) return false;
#endif
    return wrote(b->r).cancel.cancelled.checkpoint_commit_sequence == 0;
}

/* room 0: as much as there is. Otherwise bytes of the image, or units. */
static inline void rig_start_room(rig_t *r, uint64_t room)
{
    static unsigned serial;
    on_ui = true;
    memset(r, 0, sizeof *r);
    char cwd[2048];
    CHECK(getcwd(cwd, sizeof cwd) != NULL);
    (void)mkdir("build", 0700);
    (void)mkdir("build/savectl", 0700);
    CHECK(snprintf(r->dir, sizeof r->dir, "%s/build/savectl/%ld-%u", cwd, (long)getpid(), serial++) <
          (int)sizeof r->dir);
    CHECK(mkdir(r->dir, 0700) == 0 || errno == EEXIST);
    memset(&rig_pool, 0, sizeof rig_pool);
    memset(jobs_out, 0, sizeof jobs_out);
    r->pool = &rig_pool;
    CHECK(work_pool_init(r->pool, 1, 0) == 0);
    CHECK(piece_reserve_create(&r->reserve) == PIECE_OK);
#ifdef SAVECTL_REAL_WRITER
    rig_open(&r->real, r->pool, room);
    r->log = r->real.j;
#else
    r->log = sj_create(room != 0 ? room : 1000000);
#endif
    file_test_set_step_hook(rig_step, NULL);
    r->fds = count_fds();
}

static inline void rig_start(rig_t *r) { rig_start_room(r, 0); }

static inline void rig_route(const work_msg *m, void *ud)
{
    rig_t *r = ud;
    if (journal_receive(r->log, m)) return;
    for (int i = 0; i < 2; i++)
        if (r->bufs[i] != NULL && r->bufs[i]->s != NULL && savectl_receive(r->bufs[i]->s, m)) return;
    file_msg ours; /* an open of the fixture */
    (void)file_msg_decode(m, &ours);
}
static inline bool rig_jobs(const rig_t *r)
{
    for (int i = 0; i < (int)WORK_MAX_JOBS; i++)
        if (!work_handle_finished(r->pool, jobs_out[i])) return true;
    return false;
}
/* Records and checkpoints that the controllers have had accepted. */
static inline unsigned records_asked(const rig_t *r)
{
    unsigned n = 0;
#ifndef SAVECTL_REAL_WRITER
    n = sj_look(r->log).records;
#endif
    for (int i = 0; i < 2; i++)
        if (r->bufs[i] != NULL) n += r->bufs[i]->checkpoints;
    return n;
}
/* Turns until nothing can move without the test: no runnable part, and no
 * job, or a job that the test holds. */
static inline void pump(rig_t *r)
{
    uint64_t deadline = os_now_ns() + UINT64_C(20000000000);
    for (int quiet = 0; quiet < 2;) {
        CHECK(os_now_ns() < deadline);
        bool jobs = rig_jobs(r); /* before the turn: a job that ended is seen by it */
        unsigned submitted = atomic_load(&submits);
        (void)work_mailbox_drain(r->pool, rig_route, r);
        journal_service(r->log);
        for (int i = 0; i < 2; i++)
            if (r->bufs[i] != NULL && r->bufs[i]->s != NULL) {
                unsigned before = records_asked(r);
                savectl_tick(r->bufs[i]->s);
                CHECK(records_asked(r) <= before + 1); /* A28: one record a turn */
            }
        bool more = work_mailbox_pending(r->pool) || journal_runnable(r->log);
        for (int i = 0; i < 2; i++)
            if (r->bufs[i] != NULL && r->bufs[i]->s != NULL)
                more = more || savectl_runnable(r->bufs[i]->s);
        if (more || atomic_load(&submits) != submitted) { quiet = 0; continue; }
        if (!jobs || r->worker_held || atomic_load(&gate_entered) || bk_waiting(r->log)) quiet++;
        else { quiet = 0; os_sleep_ns(20000); }
    }
}
/* One turn of the host, and the jobs that it started. */
static inline void one_turn(rig_t *r)
{
    (void)work_mailbox_drain(r->pool, rig_route, r);
    journal_service(r->log);
    for (int i = 0; i < 2; i++)
        if (r->bufs[i] != NULL && r->bufs[i]->s != NULL) savectl_tick(r->bufs[i]->s);
    while (rig_jobs(r)) os_sleep_ns(20000);
}
/* Occupy the only worker, so that every later job stays queued. */
static _Atomic int worker_release;
static void rig_occupy(work_ctx *c)
{
    (void)c;
    while (!atomic_load(&worker_release)) os_sleep_ns(20000);
}
static inline void hold_worker(rig_t *r)
{
    atomic_store(&worker_release, 0);
    CHECK(submit(r->pool, (work_job){.fn = rig_occupy, .cls = WORK_BULK}).epoch != 0);
    r->worker_held = true;
}
static inline void release_worker(rig_t *r)
{
    atomic_store(&worker_release, 1);
    r->worker_held = false;
}

/* ---- the session ---------------------------------------------------------------------- */
static savectl_err rig_checkpoint(void *ctx, const journal_target *target, journal_request **out)
{
    buf *b = ctx;
    if (b->checkpoint_answer != SAVECTL_OK) return b->checkpoint_answer;
    if (b->hold_barriers_at_protect) bk_hold_barriers(b->r->log, true);
    savectl_model m = savectl_get_model(b->s);
    piece_snapshot *text;
    CHECK(piece_snapshot_take(b->tree, &text) == PIECE_OK);
    journal_err e = journal_checkpoint_request(
        b->r->log, b->owner, text,
        (journal_checkpoint_goal){.current_id = m.current_id, .saved_id = m.saved_id}, target,
        file_backing_validate, NULL, out);
    piece_snapshot_release(text);
    switch (e) {
    case JOURNAL_OK: b->checkpoints++; return SAVECTL_OK;
    case JOURNAL_WAIT: return SAVECTL_BUSY;
    case JOURNAL_LIMIT: return SAVECTL_LIMIT;
    case JOURNAL_NOMEM: return SAVECTL_NOMEM;
    case JOURNAL_SOURCE: return SAVECTL_SOURCE;
    case JOURNAL_SUPERSEDED:
    case JOURNAL_DAMAGED:
    case JOURNAL_IO: break;
    }
    return SAVECTL_JOURNAL_IO;
}
static savectl_err rig_fence(void *ctx, uint64_t token, os_identity incoming)
{
    buf *b = ctx;
    CHECK(token != 0 && (incoming.index[0] | incoming.index[1]) != 0);
    b->token = token;
    b->incoming = incoming;
    b->fences++;
    if (b->fence_after > 0) { b->fence_after--; return SAVECTL_OK; }
    return b->fence_answer;
}
static void rig_release(void *ctx, uint64_t token, savectl_settlement how)
{
    buf *b = ctx;
    savectl_model m = savectl_get_model(b->s);
    CHECK(token == m.request_id && b->releases < b->admissions); /* once per token */
    CHECK(m.phase == SAVECTL_IDLE_CLEAN || m.phase == SAVECTL_IDLE_CHANGED);
    b->releases++;
    b->last = how;
    if (how.result == SAVECTL_INSTALLED) b->key = how.installed.key;
}

/* ---- a buffer ---------------------------------------------------------------------------- */
static inline savectl_options buf_options(buf *b, file_source *src, const file_target *t)
{
    return (savectl_options){.session = {b, rig_checkpoint, rig_fence, rig_release},
                             .pool = b->r->pool, .reserve = b->r->reserve, .log = b->r->log,
                             .source = src, .binding = t, .buffer_id = b->owner,
                             .current_id = b->id, .saved_id = t != NULL ? b->id : 0};
}
static inline savectl_model model(const buf *b) { return savectl_get_model(b->s); }
static inline savectl_phase phase(const buf *b) { return model(b).phase; }

static inline void observe(const char *path, file_target *t)
{
    os_err oe = OS_OK;
    memset(t, 0, sizeof *t);
    CHECK(snprintf(t->path, sizeof t->path, "%s", path) < (int)sizeof t->path);
    CHECK(file_expectation_observe_path(path, &t->expectation, &oe) == FILE_OK);
}

/* name NULL: untitled. text NULL: the name stays absent. mapped: the tree
 * reads the file itself. */
static inline void buf_open(rig_t *r, int slot, buf *b, const char *name, const char *text, bool mapped)
{
    memset(b, 0, sizeof *b);
    b->r = r;
    b->id = b->next_id = 1;
    CHECK(journal_new_owner(r->log, &b->owner) == JOURNAL_OK);
    file_source *src = NULL;
    file_target t;
    if (name != NULL) {
        CHECK(snprintf(b->path, sizeof b->path, "%s/%s", r->dir, name) < (int)sizeof b->path);
        (void)unlink(b->path);
    }
    if (name != NULL && text != NULL) {
        write_file(b->path, text, strlen(text), O_EXCL);
        b->file = calloc(1, sizeof *b->file);
        CHECK(b->file != NULL);
        file_open_opts opts = {.copy_threshold = mapped ? 1 : 0};
        CHECK(file_open_begin(b->file, r->pool, b->path, &opts) == FILE_OK);
        while (!file_open_ready(b->file)) {
            (void)work_mailbox_drain(r->pool, rig_route, r);
            os_sleep_ns(20000);
        }
        CHECK(file_open_tree(b->file, r->reserve, &b->tree) == FILE_OK);
        CHECK(file_source_acquire(b->file, &src) == FILE_OK);
        memset(&t, 0, sizeof t);
        memcpy(t.path, b->path, strlen(b->path));
        t.expectation = *file_baseline(b->file);
    } else {
        CHECK(piece_open_copy(r->reserve, NULL, 0, &b->tree) == PIECE_OK);
        if (name != NULL) observe(b->path, &t);
    }
    savectl_options o = buf_options(b, src, name != NULL ? &t : NULL);
    CHECK(savectl_create(&b->s, &o) == SAVECTL_OK);
    if (src != NULL) file_source_release(src);
    r->bufs[slot] = b;
}
/* One published edit. */
static inline void type(buf *b, const char *text)
{
    CHECK(piece_replace(b->tree, 0, 0, (const uint8_t *)text, strlen(text)) == PIECE_OK);
    b->id = ++b->next_id;
    savectl_content_identity(b->s, b->id);
}
/* Undo of the last type of n bytes: the text and its id come back. */
static inline void untype(buf *b, size_t n, uint64_t id)
{
    CHECK(piece_replace(b->tree, 0, n, NULL, 0) == PIECE_OK);
    b->id = id;
    savectl_content_identity(b->s, id);
}
static inline savectl_err save_to(buf *b, const file_target *t)
{
    piece_snapshot *s;
    CHECK(piece_snapshot_take(b->tree, &s) == PIECE_OK);
    savectl_err e = savectl_save_request(b->s, &(savectl_request){
        .snapshot = s, .destination = t, .displaced_key = b->key, .content_id = b->id});
    piece_snapshot_release(s);
    if (e == SAVECTL_OK) b->admissions++;
    return e;
}
/* Save over the accepted binding, as Ctrl+S does. */
static inline savectl_err save(buf *b)
{
    file_target t;
    memset(&t, 0, sizeof t);
    memcpy(t.path, b->path, strlen(b->path));
    const file_expectation *e = savectl_target_identity(b->s);
    if (e != NULL) t.expectation = *e;
    else observe(b->path, &t);
    return save_to(b, &t);
}
static inline savectl_err save_as(buf *b, const char *path)
{
    file_target t;
    observe(path, &t);
    return save_to(b, &t);
}
static inline bool adopt_reload(buf *b)
{
    savectl_reload_result got;
    if (savectl_take_reload(b->s, ++b->next_id, &got) != SAVECTL_OK) return false;
    piece_close(b->tree);
    b->tree = got.tree;
    b->id = b->next_id;
    for (int i = 0; i < 4; i++)
        if (b->spent[i] == NULL) { b->spent[i] = got.source; return true; }
    BROKEN("too many reloads for the rig");
    return false;
}
static inline void close_source(rig_t *r, struct file *f)
{
    file_close_begin(f);
    while (!file_close_ready(f)) {
        (void)work_mailbox_drain(r->pool, rig_route, r);
        os_sleep_ns(20000);
    }
    file_close_finish(f);
}
static inline void release_reloaded(rig_t *r, struct file *f)
{
    while (savectl_release_source(f) != SAVECTL_OK) {
        (void)work_mailbox_drain(r->pool, rig_route, r);
        os_sleep_ns(20000);
    }
}
/* What an owner does at close: settle whatever is stuck, then destroy. True
 * when the controller is gone. (P) The longest way out is five resolves: the
 * directory, the finish, the names, the names again once protected, and the
 * barrier of CANCELLED. */
static inline bool buf_settle(rig_t *r, buf *b)
{
    savectl_close_begin(b->s);
    pump(r);
    for (int resolves = 0; savectl_destroy(b->s) != SAVECTL_OK; resolves++) {
        if (resolves == 5) return false;
        (void)savectl_resolve(b->s);
        pump(r);
    }
    b->s = NULL;
    return true;
}
static inline void buf_close(rig_t *r, int slot)
{
    buf *b = r->bufs[slot];
    CHECK(b->s == NULL || buf_settle(r, b));
    r->bufs[slot] = NULL;
    CHECK(b->releases == b->admissions);
    piece_close(b->tree);
    if (b->file != NULL) {
        close_source(r, b->file);
        free(b->file);
    }
    for (int i = 0; i < 4; i++)
        if (b->spent[i] != NULL) release_reloaded(r, b->spent[i]);
}
/* Everything is given back: requests, cutoffs, descriptors, temps. */
static inline void rig_stop(rig_t *r)
{
    CHECK(r->bufs[0] == NULL && r->bufs[1] == NULL);
    CHECK(count_names(r->dir, ".sublimite-v2-") == 0);
    CHECK(count_fds() == r->fds);
    remove_dir(r->dir);
    CHECK(disk_room < 0 && fault_dir_sync == 0 && fault_file_sync == 0 && fault_stat_path == 0 && fault_submit == 0 &&
          fault_rename == RENAME_OK && foreign_step == 0);
#ifdef SAVECTL_REAL_WRITER
    uint64_t deadline = os_now_ns() + UINT64_C(20000000000); /* a leaked request never ends */
    while (journal_close(r->log) != JOURNAL_OK) {
        CHECK(os_now_ns() < deadline);
        rig_turn(&r->real);
        os_sleep_ns(20000);
    }
    CHECK(close(r->real.fd) == 0);
#else
    sj_destroy(r->log);
#endif
    piece_reserve_destroy(r->reserve);
    work_pool_shutdown(r->pool);
}
#endif
