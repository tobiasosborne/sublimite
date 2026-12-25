/* The faults and gates the application suites inject beneath the real writer
 * and the file worker, told by tests/support/app_script.h. */
#include <signal.h>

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

static bool on_disk(os_file *f)
{
    os_stat st;
    return os_file_stat(f, &st) != OS_OK || st.nlink > 0;
}

os_err __real_os_file_memory(os_file *out);
os_err __wrap_os_file_memory(os_file *out);
os_err __wrap_os_file_memory(os_file *out)
{
    if (atomic_load(&app_script_shared->no_memory)) return OS_E_NOMEM;
    atomic_fetch_add(&app_script_shared->images, 1);
    return __real_os_file_memory(out);
}

os_err __real_os_dir_space(const os_dir *d, uint64_t *bytes);
os_err __wrap_os_dir_space(const os_dir *d, uint64_t *bytes);
os_err __wrap_os_dir_space(const os_dir *d, uint64_t *bytes)
{
    if (!atomic_load(&app_script_shared->no_room)) return __real_os_dir_space(d, bytes);
    *bytes = 0;
    return OS_OK;
}

os_err __real_os_file_pwrite(os_file *f, const void *buf, size_t n, uint64_t offset, size_t *done);
os_err __wrap_os_file_pwrite(os_file *f, const void *buf, size_t n, uint64_t offset, size_t *done);
os_err __wrap_os_file_pwrite(os_file *f, const void *buf, size_t n, uint64_t offset, size_t *done)
{
    if (!atomic_load(&app_script_shared->no_room) || !on_disk(f)) return __real_os_file_pwrite(f, buf, n, offset, done);
    *done = 0;
    return OS_E_NOSPC;
}

/* The suites wait in real time and give the clock the seconds between two
 * attempts. */
uint64_t __real_os_now_ns(void);
uint64_t __wrap_os_now_ns(void);
uint64_t __wrap_os_now_ns(void)
{
    return __real_os_now_ns() + (app_script_shared ? atomic_load(&app_script_shared->later_ns) : 0);
}

/* A clock that is moved wakes the program like one that ran. */
os_err __real_os_waitset_wait(os_waitset *w, uint64_t deadline_ns, os_wait_event *events, size_t cap, size_t *count);
os_err __wrap_os_waitset_wait(os_waitset *w, uint64_t deadline_ns, os_wait_event *events, size_t cap, size_t *count);
os_err __wrap_os_waitset_wait(os_waitset *w, uint64_t deadline_ns, os_wait_event *events, size_t cap, size_t *count)
{
    if (!app_script_shared || deadline_ns == OS_DEADLINE_NEVER)
        return __real_os_waitset_wait(w, deadline_ns, events, cap, count);
    for (;;) {
        uint64_t now = __real_os_now_ns(), later = atomic_load(&app_script_shared->later_ns);
        uint64_t until = deadline_ns > later ? deadline_ns - later : 0, look = now + UINT64_C(5000000);
        os_err e = __real_os_waitset_wait(w, until < look ? until : look, events, cap, count);
        if (e != OS_OK || *count || until <= look) return e;
    }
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
    if (on_disk(f) &&
        (atomic_load(&app_script_shared->no_room) || app_script_once(&app_script_shared->torn_appends))) {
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

os_err __real_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d)
{
    if (app_script_step()) die();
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
    atomic_fetch_add(&app_script_shared->renames, 1);
    if (app_script_once(&app_script_shared->fail_rename)) return OS_E_IO;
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
