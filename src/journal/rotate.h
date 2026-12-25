/* Private to the journal (v2-0fv.30): the worker's half of an image switch.
 * A worker writes and syncs a complete private image, beside the named one or
 * in memory (v2-a9c); the UI half in writer.c compares, renames and routes. */
#ifndef JOURNAL_ROTATE_H
#define JOURNAL_ROTATE_H

#include "journal/writer.h"

typedef struct candidate {
    base_arena memory;              /* this struct and window */
    journal *j;                     /* whom the message is for */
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
    /* what came of it */
    os_err err;
    bool no_room;                   /* that is why, and nothing was written */
    os_file file;                   /* synced; open on OK */
    os_identity inode;
    uint64_t file_end;              /* sealed */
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
/* Closes a candidate that will not serve, and removes its file: on a full
 * disk it would keep the last free bytes. Nothing to do without a file. */
void journal_candidate_discard(candidate *c);
/* UI, in repair.c: the candidate gets the name leaf in one step with the file
 * that has it, and that one a name of its own, left in kept: "<leaf>.damaged-N",
 * or "<leaf>.unreported-N", of which the next start tells again. Nothing is
 * replaced and the name is never free. On an error everything is as it was,
 * without the candidate's file. */
os_err journal_candidate_exchange(const os_dir *dir, const char *leaf, const os_identity *image,
                                  char kept[OS_NAME_MAX]);

#endif
