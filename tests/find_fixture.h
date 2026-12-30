#ifndef TESTS_FIND_FIXTURE_H
#define TESTS_FIND_FIXTURE_H

#include "find/find.h"
#include "os/os.h"

#include <string.h>

/* A snapshot of bytes with a run boundary at every cut. */
typedef struct find_fixture {
    piece_reserve *reserve;
    piece_snapshot *snapshot;
    find_source source;
} find_fixture;

static inline find_fixture find_fixture_snapshot(const uint8_t *bytes, size_t length,
                                                const size_t *cuts, size_t count)
{
    find_fixture f;
    piece_tree *tree;
    size_t first = count ? cuts[0] : length;
    ASSERT(piece_reserve_create(&f.reserve) == PIECE_OK);
    ASSERT(piece_open_copy(f.reserve, bytes, first, &tree) == PIECE_OK);
    /* Inserted from the back, so that neighbours do not lie side by side in the
     * added text and become one run. */
    for (size_t i = count; i > 0; i--) {
        size_t end = i == count ? length : cuts[i];
        ASSERT(piece_replace(tree, first, 0, bytes + cuts[i - 1], end - cuts[i - 1]) == PIECE_OK);
    }
    ASSERT(piece_snapshot_take(tree, &f.snapshot) == PIECE_OK);
    piece_close(tree);
    f.source = (find_source){.view = piece_snapshot_view(f.snapshot)};
    return f;
}

static inline size_t find_fixture_runs(const find_fixture *f)
{
    piece_iter it;
    piece_iter_init(&it, f->source.view, 0);
    const uint8_t *bytes;
    size_t count = 0;
    while (piece_iter_next(&it, &bytes)) count++;
    return count;
}

static inline void find_fixture_release(find_fixture *f)
{
    piece_snapshot_release(f->snapshot);
    piece_reserve_destroy(f->reserve);
}

/* The model: every start is tried, byte by byte. */
static inline uint8_t find_model_lower(uint8_t b)
{
    return b >= 'A' && b <= 'Z' ? (uint8_t)(b - 'A' + 'a') : b;
}

static inline bool find_model_word(uint8_t b)
{
    return (find_model_lower(b) >= 'a' && find_model_lower(b) <= 'z') || (b >= '0' && b <= '9') || b == '_';
}

static inline uint64_t find_model_next(const uint8_t *h, size_t hn, const uint8_t *n, size_t nn,
                                       find_options options, size_t off)
{
    for (size_t i = off; nn && nn <= hn && i <= hn - nn; i++) {
        if (options.whole_word && ((i && find_model_word(h[i - 1])) ||
                                   (i + nn < hn && find_model_word(h[i + nn])))) continue;
        size_t k = 0;
        while (k < nn && (options.fold_ascii ? find_model_lower(h[i + k]) == find_model_lower(n[k])
                                             : h[i + k] == n[k])) k++;
        if (k == nn) return i;
    }
    return FIND_NONE;
}

/* The number of matches and where the first of them start. */
#define FIND_RESULT_OFFSETS 4096u
typedef struct find_result {
    uint64_t total;
    size_t stored, needle_length;
    uint64_t offsets[FIND_RESULT_OFFSETS];
} find_result;

static inline void find_model_all(const uint8_t *h, size_t hn, const uint8_t *n, size_t nn,
                                  find_options options, find_result *result)
{
    result->total = result->stored = 0;
    for (uint64_t at = 0; (at = find_model_next(h, hn, n, nn, options, (size_t)at)) != FIND_NONE; at += nn) {
        if (result->stored < FIND_RESULT_OFFSETS) result->offsets[result->stored++] = at;
        result->total++;
    }
}

static inline bool find_result_emit(void *user, uint64_t number, find_match match)
{
    find_result *result = user;
    ASSERT(match.end == match.start + result->needle_length);
    if (number >= FIND_RESULT_OFFSETS) return true;
    ASSERT(number == result->stored);
    result->offsets[result->stored++] = match.start;
    return true;
}

typedef find_code (*find_all_fn)(const find_source *, const uint8_t *, size_t, find_options,
                                 const work_ctx *, find_visit *);
/* The hooks variant's find_all that never filters. */
find_code find_test_all_two_way(const find_source *source, const uint8_t *needle, size_t n,
                                find_options options, const work_ctx *work, find_visit *visit);

/* A search that fails stores nothing here, whatever it had emitted. */
static inline find_code find_result_run(find_all_fn all, const find_source *source, const uint8_t *needle,
                                        size_t n, find_options options, const work_ctx *work, find_result *result)
{
    result->stored = 0;
    result->needle_length = n;
    find_visit visit = {.window_end = UINT64_MAX, .wanted = FIND_NONE, .emit = find_result_emit, .user = result};
    find_code code = all(source, needle, n, options, work, &visit);
    result->total = visit.total;
    if (code != FIND_OK) result->stored = 0;
    return code;
}

static inline bool find_result_same(const find_result *a, const find_result *b)
{
    return a->total == b->total && a->stored == b->stored &&
           !memcmp(a->offsets, b->offsets, a->stored * sizeof a->offsets[0]);
}

#endif
