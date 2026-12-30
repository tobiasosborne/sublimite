/* What a test tells the gates of app_faults.c, in memory shared between the parent process
 * and the headless child it forked. Counters go the other way. */
#ifndef TESTS_APP_SCRIPT_H
#define TESTS_APP_SCRIPT_H

#include <stdatomic.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

/* How a save goes wrong at the file's name. */
typedef enum app_script_fault {
    SAVE_WORKS = 0,
    RENAME_REFUSED,     /* the name keeps the old file */
    RENAME_OVERTAKEN,   /* another program's file takes the name right after ours */
    DIR_SYNC_FAILS      /* the name holds our file, unconfirmed */
} app_script_fault;

typedef struct app_script {
    _Atomic int fault;          /* an app_script_fault */
    _Atomic int hold_save;      /* the write of a save waits while set */
    _Atomic int hold_canonical; /* file acquisition waits while set */
    _Atomic uint64_t map_from;  /* smallest mapped original, 0 for the policy's */
    /* observations */
    _Atomic uint64_t turns, save_waiting, acquire_waiting;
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

#endif
