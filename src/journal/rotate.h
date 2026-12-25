/* Private to the journal (v2-0fv.30): the worker's half of an image switch.
 * COPY repeats an image record for record, while the writer waits: the named one
 * after a lost writeback, or either one for the other place (v2-a9c). COMPACT
 * writes what a start would make of the named one, while the writer goes on, and
 * serves only if nothing changed meanwhile.
 * A worker writes and syncs a complete private image, beside the named one or
 * in memory; the UI half in writer.c compares, renames and routes. */
#ifndef JOURNAL_ROTATE_H
#define JOURNAL_ROTATE_H

#include "journal/recover.h"

typedef enum candidate_kind { CANDIDATE_COPY, CANDIDATE_COMPACT } candidate_kind;
typedef struct candidate {
    base_arena memory;              /* this struct and window */
    journal *j;                     /* whom the message is for */
    candidate_kind kind;
    job_phase phase;
    /* what to write: the image through end, borrowed from the writer */
    image_place to;
    os_file from;
    const os_dir *dir;
    const char *leaf;               /* of the named image; dir and leaf serve IMAGE_ON_DISK only */
    journal_position end;           /* last sequence and length of from */
    const uint8_t *held;            /* the frame from may miss, already counted in end; NULL: none */
    size_t held_length;
    uint64_t room;                  /* what the disk must have free, or nothing is written; 0: not asked */
    uint64_t generation_high_water, buffer_high_water; /* COMPACT: for the preamble */
    /* what came of it */
    journal_err verdict;            /* COMPACT: SOURCE names blocked, SUPERSEDED is a file that changed */
    os_err err;
    bool no_room;                   /* that is why, and nothing was written */
    os_file file;                   /* synced; open on OK */
    os_identity inode;              /* of file, from the moment it is there */
    bool named;                     /* the working name was given to it, and not yet taken away */
    uint64_t file_end;              /* sealed */
    uint64_t last_sequence;         /* COMPACT, and so is all that follows */
    journal_recovery *fresh;        /* the candidate read back: the writer's new tables */
    uint64_t blocked;
    size_t blocked_len;             /* 0: no file is to blame */
    uint8_t blocked_path[JOURNAL_PATH_MAX_BYTES];
    uint8_t window[];
} candidate;
/* (P) A whole record always fits. */
#define CANDIDATE_WINDOW ((size_t)JOURNAL_MAX_RECORD_BYTES)

/* The working name. COMPACT has "<leaf>.new", as a start's repair: what is
 * written there the journal's name holds too until the rename, so what a kill
 * leaves may go. COPY has "<leaf>.copy": it can be the only file that holds
 * what a broken disk refused or memory alone had, so it is never written over,
 * and a leftover is looked at before it goes (journal_copy_settle). */
void journal_candidate_name(const char *leaf, candidate_kind kind, char out[OS_NAME_MAX]);
/* Copies the image record for record. Every byte position of an image is only
 * ever written with one value, so a record that decodes in its place is the one
 * that was written there; an image that does not read back is refused. */
void journal_candidate_copy(candidate *c);
void journal_candidate_compact(candidate *c, work_ctx *w);

/* The file of either: opened empty, filled from the front, then sealed, synced
 * and identified. After a failure the caller closes it. */
os_err journal_candidate_create(candidate *c);
os_err journal_candidate_put(candidate *c, const uint8_t *bytes, size_t n);
os_err journal_candidate_finish(candidate *c);
/* Closes a candidate that will not serve, and removes its file if the working
 * name is still that file's: on a full disk it would keep the last free bytes.
 * The writer may have taken file over: then it is still open there. */
void journal_candidate_discard(candidate *c);
/* Worker, in repair.c: frees the working name of a copy from what an earlier
 * session left there. An empty file goes, and one that proves by its records
 * that it was never finished: whole ones from the first on, and then no seal or
 * a torn one. Everything else is kept as "<leaf>.unreported-N", of which the
 * next start on the disk tells. */
os_err journal_copy_settle(const os_dir *dir, const char *leaf);
/* Is this the file under the name? */
bool journal_has_name(const os_dir *dir, const char *name, const os_identity *id);
/* UI, in repair.c: the candidate, a copy, gets the name leaf in one step with the file
 * that has it, and that one a name of its own, left in kept: "<leaf>.damaged-N",
 * or "<leaf>.unreported-N", of which the next start tells again. Nothing is
 * replaced and the name is never free. On an error everything is as it was,
 * without the candidate's file. */
os_err journal_candidate_exchange(const os_dir *dir, const char *leaf, const os_identity *image,
                                  char kept[OS_NAME_MAX]);

#endif
