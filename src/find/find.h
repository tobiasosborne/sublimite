/* Literal byte search over a flat range or a piece view. */
#ifndef EDIT_FIND_H
#define EDIT_FIND_H
#include "piece/piece.h"
#include "work/work.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FIND_NONE UINT64_MAX
/* (G) A search looks at no more than this many bytes between two polls of its
 * worker and of the mapped file, also while it prepares a long needle. */
#define FIND_POLL_UNITS 1024u

/* Nothing is returned from a search that was cancelled, or whose mapped file
 * changed: its bytes may not be the ones that were asked about. */
typedef enum find_code { FIND_OK, FIND_CANCELLED, FIND_ERR_ARGUMENT } find_code;

/* All of a byte range or of a piece view; offsets count from its beginning.
 * With a view, bytes and length are zero. Both must stay alive and unchanged
 * during the call: a worker searches a snapshot's view. */
typedef struct find_source {
    const uint8_t *bytes;
    size_t length;
    const piece_view *view;
} find_source;

/* fold_ascii takes A-Z for a-z and leaves every other byte alone. whole_word
 * wants no byte of [A-Za-z0-9_] on either side of a match; a rejected start
 * does not hide a match that overlaps it. */
typedef struct find_options {
    bool fold_ascii;
    bool whole_word;
} find_options;

typedef struct find_match {
    uint64_t start, end; /* both FIND_NONE where there is no match */
} find_match;

/* The leftmost match that starts at or after off. An empty needle matches
 * nowhere. The work is linear in the source and the needle. A NULL work is a
 * search that nobody cancels. Neither function allocates. */
find_code find_next(const find_source *source, const uint8_t *needle, size_t needle_length,
                    find_options options, uint64_t off, const work_ctx *work, find_match *match);

/* Counts the matches of the whole source, from the left and without overlap.
 * emit gets, in order, each match that reaches into [window_start, window_end)
 * and the match whose number, counted from 0, is wanted; false from it cancels
 * the search. What emit was given counts only once the search returns FIND_OK;
 * total is 0 otherwise. */
typedef struct find_visit {
    uint64_t window_start, window_end;
    uint64_t wanted; /* FIND_NONE for none */
    bool (*emit)(void *user, uint64_t number, find_match match);
    void *user;
    uint64_t total;
} find_visit;
find_code find_all(const find_source *source, const uint8_t *needle, size_t needle_length,
                   find_options options, const work_ctx *work, find_visit *visit);
#endif
