/* What a test tells the faults of app_faults.c, in memory shared between the parent process
 * and the headless child it forked. Counters go the other way. */
#ifndef TESTS_APP_SCRIPT_H
#define TESTS_APP_SCRIPT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct app_script {
    /* faults beneath the real writer */
    _Atomic int hold_sync;      /* the barrier worker waits while set */
    _Atomic int fail_sync;      /* once */
    _Atomic int torn_appends;   /* that many appends to the file write short */
    _Atomic int no_room;        /* the journal's disk is full while set: appends, images, its free space */
    _Atomic int fail_rename;    /* that many; `renames` counts them too */
    _Atomic int no_memory;      /* no image in memory while set */
    _Atomic uint64_t later_ns;  /* the clock is ahead by this much */
    _Atomic int hold_canonical; /* file acquisition waits while set */
    _Atomic int hold_turn;      /* the UI thread waits before its next turn while set */
    _Atomic int hold_rename;    /* a save waits before its rename while set */
    _Atomic int hold_temp;      /* a save's written text waits before its sync */
    _Atomic int full_files;     /* no room for a saved text while set; the journal has its own */
    _Atomic int fail_dir_sync;  /* that many */
    _Atomic uint64_t unreadable;    /* reads of a file at least as large fail, 0 for none */
    _Atomic uint64_t map_from;  /* smallest mapped original, 0 for the policy's */
    _Atomic uint64_t die_at;    /* the disk step that the process does not survive */
    _Atomic int die_torn;       /* an append that dies has written its half */
    _Atomic uint64_t image_limit; /* the journal's size, 0 for none */
    /* observations */
    _Atomic uint64_t turns, appends, syncs, sync_waiting, repairs;
    _Atomic uint64_t steps;     /* appends, syncs and renames, with those that died */
    _Atomic uint64_t acquire_waiting, turn_waiting, rename_waiting, temp_waiting;
    _Atomic uint64_t images, renames;   /* images begun in memory */
} app_script;

extern app_script *app_script_shared;

static inline void app_script_map(void)
{
    if (app_script_shared) return;
    void *p = mmap(NULL, sizeof(app_script), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) _exit(99);
    app_script_shared = p;
}

static inline void app_script_hold(_Atomic int *gate, _Atomic uint64_t *waiting)
{
    if (!atomic_load(gate)) return;
    atomic_fetch_add(waiting, 1);
    while (atomic_load(gate)) (void)usleep(200);
}

/* One step towards the disk; true: the process is to die in it. */
static inline bool app_script_step(void)
{
    uint64_t at = atomic_load(&app_script_shared->die_at);
    return atomic_fetch_add(&app_script_shared->steps, 1) + 1 == at;
}

static inline bool app_script_once(_Atomic int *count)
{
    int n = atomic_load(count);
    return n > 0 && atomic_compare_exchange_strong(count, &n, n - 1);
}

#endif
