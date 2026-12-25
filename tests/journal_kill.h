/* A process that dies at one of its disk steps (v2-0fv.29, v2-0fv.25): the
 * step wrappers of the kill suites. Only a process that sets dying counts its
 * steps, in memory it shares with the one that judges what it left. Steps of
 * the worker and of the UI thread share one count; their order is not fixed.
 * A kill keeps the page cache, so a barrier is only a place to die. */
#ifndef TESTS_JOURNAL_KILL_H
#define TESTS_JOURNAL_KILL_H

#include "journal_recover_fixture.h"

#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>

typedef enum moment { BEFORE, INSIDE, AFTER } moment;
typedef enum step_kind {
    STEP_NONE,
    STEP_WRITE,     /* the image */
    STEP_TEXT,      /* a saved text's temp */
    STEP_CUT,
    STEP_RENAME,
    STEP_FILE_SYNC,
    STEP_DIR_SYNC,
    STEP_BARRIER    /* the image, on the worker */
} step_kind;
typedef struct kill_count { uint32_t steps; step_kind died_in; } kill_count;

static kill_count *kill_log;   /* shared */
static uint32_t kill_at;     /* 1-based disk step; 0: none */
static moment kill_when;
static bool dying;
/* Runs beside every step, before it and once it has its effect. */
static void (*kill_hook)(step_kind kind, bool done, os_file *f);
static bool tear_record;            /* the next record write stops half way, and nobody dies */
static bool barrier_lost;           /* the next barrier of the image fails */

static uint32_t step_begins(step_kind kind, os_file *f)
{
    if (kill_hook) kill_hook(kind, false, f);
    uint32_t me = dying ? __atomic_add_fetch(&kill_log->steps, 1u, __ATOMIC_SEQ_CST) : 0;
    if (me && me == kill_at) kill_log->died_in = kind;
    if (me && me == kill_at && kill_when == BEFORE) (void)raise(SIGKILL);
    return me;
}
static bool dies_inside(uint32_t me) { return me && me == kill_at && kill_when == INSIDE; }
static void step_ends(uint32_t me, step_kind kind, os_file *f)
{
    if (me && me == kill_at) (void)raise(SIGKILL);
    if (kill_hook) kill_hook(kind, true, f);
}

os_err __real_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    uint32_t me = step_begins(STEP_WRITE, f);
    os_err e = __real_os_file_pwrite_once(f, b, dies_inside(me) || tear_record ? n / 2 : n, at, did);
    tear_record = false;
    step_ends(me, STEP_WRITE, f);
    return e;
}
os_err __real_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    uint32_t me = step_begins(STEP_WRITE, f);
    os_err e = __real_os_file_pwrite(f, b, dies_inside(me) ? n / 2 : n, at, did);
    step_ends(me, STEP_WRITE, f);
    return e;
}
os_err __real_os_file_write(os_file *f, const void *b, size_t n, size_t *did);
os_err __wrap_os_file_write(os_file *f, const void *b, size_t n, size_t *did);
os_err __wrap_os_file_write(os_file *f, const void *b, size_t n, size_t *did)
{
    uint32_t me = step_begins(STEP_TEXT, f);
    os_err e = __real_os_file_write(f, b, dies_inside(me) ? n / 2 : n, did);
    step_ends(me, STEP_TEXT, f);
    return e;
}
#define STEP(kind, f, call) do { \
    uint32_t me = step_begins(kind, f); \
    os_err e = (call); \
    step_ends(me, kind, f); \
    return e; } while (0)
os_err __real_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
/* What a lost machine may show of a rename that no directory barrier has
 * covered: nothing. With names_late a rename waits for the next barrier of its
 * directory, and a process that dies before it leaves the old names. */
static bool names_late;
static struct late { char from[OS_NAME_MAX], to[OS_NAME_MAX]; os_rename_mode mode; } late_names[2];
static size_t late_n;
static os_err name_later(const char *from, const char *to, os_rename_mode mode)
{
    REQUIRE(late_n < 2);
    struct late *l = &late_names[late_n++];
    REQUIRE(snprintf(l->from, sizeof l->from, "%s", from) < (int)sizeof l->from);
    REQUIRE(snprintf(l->to, sizeof l->to, "%s", to) < (int)sizeof l->to);
    l->mode = mode;
    return OS_OK;
}
static os_err names_settle(const os_dir *d)
{
    os_err e = OS_OK;
    for (size_t i = 0; i < late_n && e == OS_OK; i++)
        e = __real_os_rename_at(d, late_names[i].from, d, late_names[i].to, late_names[i].mode);
    late_n = 0;
    return e;
}
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m)
{
    STEP(STEP_RENAME, NULL, names_late ? name_later(from, to, m) : __real_os_rename_at(a, from, b, to, m));
}
os_err __real_os_file_set_size(os_file *f, uint64_t n);
os_err __wrap_os_file_set_size(os_file *f, uint64_t n);
os_err __wrap_os_file_set_size(os_file *f, uint64_t n) { STEP(STEP_CUT, f, __real_os_file_set_size(f, n)); }
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f) { STEP(STEP_FILE_SYNC, f, OS_OK); }
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d) { STEP(STEP_DIR_SYNC, NULL, names_settle(d)); }
os_err __wrap_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    STEP(STEP_BARRIER, f, __atomic_exchange_n(&barrier_lost, false, __ATOMIC_SEQ_CST) ? OS_E_IO : OS_OK);
}

#endif
