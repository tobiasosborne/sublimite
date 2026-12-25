/* What a test tells the doubles, in memory shared between the parent process
 * and the headless child it forked. Counters go the other way. */
#ifndef TESTS_APP_SCRIPT_H
#define TESTS_APP_SCRIPT_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

typedef enum app_save_cut {
    CUT_NONE, CUT_CAPTURED, CUT_TEMP, CUT_PREPARED, CUT_RENAMED, CUT_DECLARED, CUT_FINISHED,
    CUT_DURABLE
} app_save_cut;

typedef struct app_script {
    /* savectl double */
    _Atomic int refuse_request, refuse_action;  /* savectl_err, once */
    _Atomic int hold_temp;      /* the temp worker waits while set */
    _Atomic int fail_temp;      /* os_err of a prepare failure, once */
    _Atomic int fail_finish;    /* after rename: FINISHING waits for RESOLVE, once */
    _Atomic int foreign_after_finish;   /* complete FINISHED, foreign file, once */
    _Atomic int cut;            /* app_save_cut: stop there, set reached */
    _Atomic int reached;
    /* recovery double */
    _Atomic int rotate_waits;   /* WAIT that many times */
    _Atomic int recover_status; /* journal_err of the recovery request */
    /* faults beneath the real writer */
    _Atomic int hold_sync;      /* the barrier worker waits while set */
    _Atomic int fail_sync;      /* once */
    _Atomic int torn_appends;   /* that many appends write short */
    _Atomic int hold_canonical; /* file acquisition waits while set */
    _Atomic uint64_t map_from;  /* smallest mapped original, 0 for the policy's */
    /* observations */
    _Atomic uint64_t turns, captures, temps, appends, syncs, sync_waiting;
    _Atomic uint64_t acquire_waiting, temp_waiting, rotations;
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

static inline bool app_script_once(_Atomic int *count)
{
    int n = atomic_load(count);
    return n > 0 && atomic_compare_exchange_strong(count, &n, n - 1);
}

#endif
