/* The gates the application suites put before the real file worker, told by
 * tests/support/app_script.h. */
#include "app_script.h"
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
