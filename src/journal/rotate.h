/* Private to the journal (v2-0fv.30): the worker's half of an image switch.
 * COPY repeats a named image that lost its writeback, record for record, while
 * the writer waits. COMPACT writes what a start would make of it, while the
 * writer goes on, and serves only if nothing changed meanwhile.
 * A worker writes and syncs a complete private image beside the named one; the
 * UI half in writer.c compares, renames and routes. Nothing here renames. */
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
    os_file from;
    const os_dir *dir;
    const char *leaf;               /* of the named image */
    journal_position end;           /* last sequence and length of from */
    const uint8_t *held;            /* the frame from may miss, already counted in end; NULL: none */
    size_t held_length;
    uint64_t generation_high_water, buffer_high_water; /* COMPACT: for the preamble */
    /* what came of it */
    journal_err verdict;            /* COMPACT: SOURCE names blocked, SUPERSEDED is a file that changed */
    os_err err;
    os_file file;                   /* synced; open on OK */
    os_identity inode;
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

/* "<leaf>.new", the name a recovery's repair also uses: at most one of the two
 * is at work, and what a kill leaves there the next one writes over. */
void journal_candidate_name(const char *leaf, char out[OS_NAME_MAX]);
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
/* Closes a candidate that will not get the name, and removes its file: on a
 * full disk it would keep the last free bytes. Nothing to do without a file. */
void journal_candidate_discard(candidate *c);

#endif
