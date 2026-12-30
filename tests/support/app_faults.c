/* The gates the application suites put before the real file worker, told by
 * tests/support/app_script.h. */
#include "app_script.h"
#include <fcntl.h>
#include <stdio.h>
#include "file/file.h"
#include "os/os.h"

app_script *app_script_shared;

int __real_file_save_write(const char *path, const piece_snapshot *snap, const file_expectation *expect,
                           unsigned flags, file_witness *witness, file_save_outcome *out);
int __wrap_file_save_write(const char *path, const piece_snapshot *snap, const file_expectation *expect,
                           unsigned flags, file_witness *witness, file_save_outcome *out);
int __wrap_file_save_write(const char *path, const piece_snapshot *snap, const file_expectation *expect,
                           unsigned flags, file_witness *witness, file_save_outcome *out)
{
    app_script_hold(&app_script_shared->hold_save, &app_script_shared->save_waiting);
    return __real_file_save_write(path, snap, expect, flags, witness, out);
}

os_err __real_os_rename_at(const os_dir *from_dir, const char *from, const os_dir *to_dir, const char *to,
                           os_rename_mode mode);
os_err __wrap_os_rename_at(const os_dir *from_dir, const char *from, const os_dir *to_dir, const char *to,
                           os_rename_mode mode);
os_err __wrap_os_rename_at(const os_dir *from_dir, const char *from, const os_dir *to_dir, const char *to,
                           os_rename_mode mode)
{
    const int fault = app_script_shared ? atomic_load(&app_script_shared->fault) : SAVE_WORKS;
    if (fault == RENAME_REFUSED) return OS_E_IO;
    const os_err done = __real_os_rename_at(from_dir, from, to_dir, to, mode);
    if (fault != RENAME_OVERTAKEN || done != OS_OK) return done;
    const int theirs = openat(to_dir->fd, "theirs", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (theirs < 0 || write(theirs, "theirs", 6) != 6 || close(theirs) != 0 ||
        renameat(to_dir->fd, "theirs", to_dir->fd, to) != 0) _exit(98);
    return done;
}

os_err __real_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d)
{
    if (app_script_shared && atomic_load(&app_script_shared->fault) == DIR_SYNC_FAILS) return OS_E_IO;
    return __real_os_dir_sync(d);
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
    file_open_opts o = *opts;
    o.copy_threshold = atomic_load(&app_script_shared->map_from);
    return __real_file_open_begin(f, pool, path, &o);
}
