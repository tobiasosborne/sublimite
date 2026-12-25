#ifndef TESTS_SAVECTL_JOURNAL_DOUBLE_H
#define TESTS_SAVECTL_JOURNAL_DOUBLE_H

#include "journal/journal.h"

/* A flat journal for savectl's suites: a list of records with classes and one
 * counter of free capacity. It follows the signed runtime contract, refusals
 * included, and stops the process when a caller breaks it. It shares nothing
 * with writer.c but the payload codec. Capacity is counted in units: a record
 * or a barrier costs one, a checkpoint SJ_CHECKPOINT_UNITS. */
#define SJ_CHECKPOINT_UNITS 4u

typedef enum sj_call { SJ_CAPTURE, SJ_APPEND, SJ_SYNC, SJ_CHECKPOINT, SJ_CALLS } sj_call;
typedef enum sj_record { SJ_NONE, SJ_PREPARED, SJ_DECLARED, SJ_FINISHED, SJ_CANCELLED } sj_record;
/* How an accepted barrier ends. */
typedef enum sj_end { SJ_DURABLE, SJ_LOST, SJ_OLD_EPOCH, SJ_SHORT } sj_end;

journal *sj_create(uint64_t units);
/* Every request, cutoff and token must be gone. */
void sj_destroy(journal *j);
uint64_t sj_owner(journal *j);

/* The next times calls answer err and claim nothing. */
void sj_refuse(journal *j, sj_call call, journal_err err, unsigned times);
/* The next record of that kind is torn: POSSIBLE, and a gap until
 * journal_reconcile, which then finds it complete (reached) or absent. */
void sj_tear(journal *j, sj_record which, bool reached);
/* Held calls stay in flight until released. */
void sj_hold(journal *j, sj_call call, bool held);
void sj_next_barrier(journal *j, unsigned skip, sj_end how);
/* The next checkpoint ends with err instead of its COMMIT. */
void sj_next_checkpoint(journal *j, journal_err err);
void sj_set_units(journal *j, uint64_t units);
/* What the session's exceptional recovery leaves: a new image that holds
 * every complete record, all of it durable. */
void sj_recover(journal *j);
/* As while journal_recover runs. */
void sj_recovering(journal *j, bool on);

typedef struct sj_info {
    unsigned requests, cutoffs, records;
    unsigned captures, prepared, declared, finished, cancelled, checkpoints, barriers;
    uint64_t units;
    /* The latest CANCELLED and checkpoint TARGET. */
    journal_save last_cancel;
    uint64_t last_commit;
    journal_target_binding target_binding;
    journal_presence target_presence;
    journal_wire_identity target_expected;
    char target_path[JOURNAL_PATH_MAX_BYTES + 1];
    uint64_t checkpoint_current, checkpoint_saved;
} sj_info;
sj_info sj_look(const journal *j);

#endif
