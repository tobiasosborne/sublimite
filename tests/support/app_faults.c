/* The faults and gates the application suites inject beneath the real writer
 * and the file worker, told by tests/support/app_script.h. */
#include <signal.h>
#include <sys/syscall.h>

#include "app_script.h"
#include "journal/writer.h"
#include "file/file.h"
#include "os/os.h"

app_script *app_script_shared;

static void die(void)
{
    (void)raise(SIGKILL);
}

journal_err __real_journal_recover(journal **out, const char *path, work_pool *pool, piece_reserve *reserve,
                                   journal_request **recovery);
journal_err __wrap_journal_recover(journal **out, const char *path, work_pool *pool, piece_reserve *reserve,
                                   journal_request **recovery);
journal_err __wrap_journal_recover(journal **out, const char *path, work_pool *pool, piece_reserve *reserve,
                                   journal_request **recovery)
{
    uint64_t limit = atomic_load(&app_script_shared->image_limit);
    if (!limit) return __real_journal_recover(out, path, pool, reserve, recovery);
    return journal_recover_within(out, path, pool, reserve, limit, recovery);
}

/* How often a text is asked for by value, and when the journal's worker reads
 * it: in the order of the requests, each when it is let. */
static bool texts_asked;
journal_err __real_journal_checkpoint_request(journal *j, uint64_t id, piece_snapshot *text, journal_checkpoint_goal goal,
                                              const journal_target *target, piece_validate_fn validate, void *ctx,
                                              journal_request **out);
journal_err __wrap_journal_checkpoint_request(journal *j, uint64_t id, piece_snapshot *text, journal_checkpoint_goal goal,
                                              const journal_target *target, piece_validate_fn validate, void *ctx,
                                              journal_request **out);
journal_err __wrap_journal_checkpoint_request(journal *j, uint64_t id, piece_snapshot *text, journal_checkpoint_goal goal,
                                              const journal_target *target, piece_validate_fn validate, void *ctx,
                                              journal_request **out)
{
    texts_asked = true;
    journal_err e = __real_journal_checkpoint_request(j, id, text, goal, target, validate, ctx, out);
    if (e == JOURNAL_OK) atomic_fetch_add(&app_script_shared->checkpoints, 1);
    return e;
}

/* The writer has two kinds of jobs, barriers and reads. Before the first
 * request for a text there are only barriers, which tells the two apart; a
 * scenario that holds the reads has had a barrier by then. A read that has to
 * wait goes behind the other jobs: the only worker is not held. */
#define JOURNAL_JOB UINT32_C(0x4a524e4c)    /* writer.c's own mark on them */
static void (*journal_barrier)(work_ctx *);
static struct { void *arg; void (*fn)(work_ctx *); _Atomic uint64_t at; } journal_reads[256];
static void in_turn(work_ctx *w)
{
    size_t i = 0;
    while (journal_reads[i].arg != w->arg) i++;
    if (atomic_load(&app_script_shared->hold_reads) &&
        atomic_load(&app_script_shared->reads_free) < atomic_load(&journal_reads[i].at)) {
        (void)usleep(200);
        if (work_continue(w)) return;
    }
    journal_reads[i].fn(w);
}
work_handle __real_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job)
{
    if (job.generation != JOURNAL_JOB) return __real_work_submit(p, job);
    if (!texts_asked) journal_barrier = job.fn;
    if (!atomic_load(&app_script_shared->hold_reads) || job.fn == journal_barrier) return __real_work_submit(p, job);
    size_t i = 0;
    while (journal_reads[i].arg && journal_reads[i].arg != job.arg) i++;
    if (!journal_barrier || i + 1u >= sizeof journal_reads / sizeof *journal_reads) _exit(97);
    journal_reads[i].arg = job.arg;
    journal_reads[i].fn = job.fn;
    atomic_store(&journal_reads[i].at, atomic_fetch_add(&app_script_shared->reads, 1) + 1);
    job.fn = in_turn;
    return __real_work_submit(p, job);
}

journal_err __real_journal_reconcile(journal *j);
journal_err __wrap_journal_reconcile(journal *j);
journal_err __wrap_journal_reconcile(journal *j)
{
    atomic_fetch_add(&app_script_shared->repairs, 1);
    return __real_journal_reconcile(j);
}

os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    app_script_hold(&app_script_shared->hold_sync, &app_script_shared->sync_waiting);
    if (app_script_step()) die();
    atomic_fetch_add(&app_script_shared->syncs, 1);
    if (app_script_once(&app_script_shared->fail_sync)) return OS_E_IO;
    return __real_os_file_sync_data(f);
}

os_err __real_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t offset, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t offset, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t offset, size_t *done)
{
    atomic_fetch_add(&app_script_shared->appends, 1);
    if (app_script_step()) {
        if (atomic_load(&app_script_shared->die_torn)) (void)__real_os_file_pwrite_once(f, buf, n / 2u, offset, done);
        die();
    }
    if (app_script_once(&app_script_shared->torn_appends)) {
        (void)__real_os_file_pwrite_once(f, buf, n / 2u, offset, done);
        return OS_E_NOSPC;
    }
    return __real_os_file_pwrite_once(f, buf, n, offset, done);
}

os_err __real_os_file_write(os_file *f, const void *buf, size_t n, size_t *done);
os_err __real_os_file_pread(os_file *f, void *buf, size_t n, uint64_t offset, size_t *got);
os_err __wrap_os_file_pread(os_file *f, void *buf, size_t n, uint64_t offset, size_t *got);
os_err __wrap_os_file_pread(os_file *f, void *buf, size_t n, uint64_t offset, size_t *got)
{
    os_stat st;
    uint64_t from = app_script_shared ? atomic_load(&app_script_shared->unreadable) : 0;
    if (!from || os_file_stat(f, &st) != OS_OK || st.size < from) return __real_os_file_pread(f, buf, n, offset, got);
    *got = 0;
    return OS_E_IO;
}

os_err __wrap_os_file_write(os_file *f, const void *buf, size_t n, size_t *done);
os_err __wrap_os_file_write(os_file *f, const void *buf, size_t n, size_t *done)
{
    if (!atomic_load(&app_script_shared->full_files)) return __real_os_file_write(f, buf, n, done);
    if (n > 1u) return __real_os_file_write(f, buf, n / 2u, done);     /* what still fits */
    *done = 0;
    return OS_E_NOSPC;
}

os_err __real_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f)
{
    app_script_hold(&app_script_shared->hold_temp, &app_script_shared->temp_waiting);
    if (app_script_step()) die();
    return __real_os_file_sync(f);
}

/* The directory of a file gives errors for a while. The UI thread is spared:
 * its own steps say nothing about what a save finds. */
static bool shut(void)
{
    return app_script_shared && syscall(SYS_gettid) != getpid() && app_script_once(&app_script_shared->shut_steps);
}
os_err __real_os_dir_open(os_dir *d, const char *path);
os_err __wrap_os_dir_open(os_dir *d, const char *path);
os_err __wrap_os_dir_open(os_dir *d, const char *path)
{
    return shut() ? OS_E_ACCESS : __real_os_dir_open(d, path);
}
os_err __real_os_stat_path(const char *path, unsigned flags, os_stat *out);
os_err __wrap_os_stat_path(const char *path, unsigned flags, os_stat *out);
os_err __wrap_os_stat_path(const char *path, unsigned flags, os_stat *out)
{
    return shut() ? OS_E_ACCESS : __real_os_stat_path(path, flags, out);
}
os_err __real_os_stat_at(const os_dir *dir, const char *name, unsigned flags, os_stat *out);
os_err __wrap_os_stat_at(const os_dir *dir, const char *name, unsigned flags, os_stat *out);
os_err __wrap_os_stat_at(const os_dir *dir, const char *name, unsigned flags, os_stat *out)
{
    return shut() ? OS_E_ACCESS : __real_os_stat_at(dir, name, flags, out);
}

os_err __real_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d)
{
    if (app_script_step()) die();
    if (shut()) return OS_E_ACCESS;
    return app_script_once(&app_script_shared->fail_dir_sync) ? OS_E_IO : __real_os_dir_sync(d);
}

os_err __real_os_rename_at(const os_dir *from_dir, const char *from, const os_dir *to_dir, const char *to,
                           os_rename_mode mode);
os_err __wrap_os_rename_at(const os_dir *from_dir, const char *from, const os_dir *to_dir, const char *to,
                           os_rename_mode mode);
os_err __wrap_os_rename_at(const os_dir *from_dir, const char *from, const os_dir *to_dir, const char *to,
                           os_rename_mode mode)
{
    app_script_hold(&app_script_shared->hold_rename, &app_script_shared->rename_waiting);
    if (app_script_step()) die();
    return __real_os_rename_at(from_dir, from, to_dir, to, mode);
}

os_err __real_os_path_canonical(const char *path, char *out, size_t cap);
os_err __wrap_os_path_canonical(const char *path, char *out, size_t cap);
os_err __wrap_os_path_canonical(const char *path, char *out, size_t cap)
{
    app_script_hold(&app_script_shared->hold_canonical, &app_script_shared->acquire_waiting);
    return __real_os_path_canonical(path, out, cap);
}

int __real_file_open_begin(file *f, work_pool *pool, const char *path, const file_open_opts *opts);
int __wrap_file_open_begin(file *f, work_pool *pool, const char *path, const file_open_opts *opts);
int __wrap_file_open_begin(file *f, work_pool *pool, const char *path, const file_open_opts *opts)
{
    file_open_opts o = { 0 };
    if (opts) o = *opts;        /* else recovery's */
    o.copy_threshold = atomic_load(&app_script_shared->map_from);
    return __real_file_open_begin(f, pool, path, &o);
}
