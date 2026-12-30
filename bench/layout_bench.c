#include "layout/layout.h"
#include "utf8/utf8.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

/* Geometry from the pinned S6 bench. A 101-element sample leaves
 * one sample above the 99th order statistic and has an exact midpoint. */
enum { COLS = 360, ROWS = 300, SAMPLES = 101 };

static int compare_time(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void measure(layout *l, piece_tree *tree, bool wrap)
{
    uint64_t ns[SAMPLES];
    for (uint64_t i = 0; i < SAMPLES; ++i) {
        piece_snapshot *s;
        ASSERT(piece_replace(tree, 0, 1, (const uint8_t *)(i % 2 ? "A" : "a"), 1) == PIECE_OK);
        ASSERT(piece_snapshot_take(tree, &s) == PIECE_OK);
        layout_input in = {
            .intent = {.key = {wrap ? 2 : 1, i + 1, 1}, .serial = i + 1,
                       .action = VIEWPORT_FOLLOW, .origin.wrap = wrap,
                       .selection = {1, 1, UINT64_MAX}},
            .source = {.snapshot = s},
            .geometry = {COLS, wrap ? COLS : 0, 0, 0, 4, 1, 1, COLS, ROWS, 0},
            .update = i ? LAYOUT_EDIT : LAYOUT_BIND,
            .change = {0, 1, 1, i + 1}
        };
        viewport_answer answer;
        layout_view view;
        uint64_t start = os_now_ns();
        ASSERT(layout_begin(l, &in) == LAYOUT_READY);
        layout_result r;
        do r = layout_step(l, UTF8_GRAPHEME_BUDGET, &answer, &view); while (r == LAYOUT_MORE);
        ASSERT(r == LAYOUT_READY && layout_present(l, &view));
        ns[i] = os_now_ns() - start;
        piece_snapshot_release(s);
    }
    qsort(ns, SAMPLES, sizeof ns[0], compare_time);
    printf("%s %ux%u top edit p50=%" PRIu64 " ns p99=%" PRIu64 " ns\n",
           wrap ? "wrap" : "clip", COLS, ROWS, ns[SAMPLES / 2], ns[(SAMPLES * 99 + 99) / 100 - 1]);
}

int main(void)
{
    layout *l;
    work_pool reader;
    base_arena arena;
    piece_reserve *reserve;
    piece_tree *tree;
    /* Three pictures' surfaces plus the two staged display lines and their tables. */
    size_t capacity = (size_t)3 * ROWS * COLS * (sizeof(render_cell) + sizeof(layout_hit)) +
                      (size_t)VIEWPORT_DISPLAY_MAX * 128;
    ASSERT(base_arena_init(&arena, capacity) == 0);
    ASSERT(work_pool_init(&reader, 1, 0) == 0);
    ASSERT(piece_reserve_create(&reserve) == PIECE_OK);
    uint8_t bytes[ROWS * COLS];
    memset(bytes, 'a', sizeof bytes);
    for (size_t i = COLS - 1; i < sizeof bytes; i += COLS)
        bytes[i] = '\n';
    ASSERT(piece_open_copy(reserve, bytes, sizeof bytes, &tree) == PIECE_OK);
    ASSERT(layout_open(&arena, (layout_limits){ROWS, COLS, UTF8_GRAPHEME_BUDGET}, &reader, &l)
           == LAYOUT_READY);
    measure(l, tree, false);
    measure(l, tree, true);
    ASSERT(layout_close(l) == LAYOUT_READY);
    piece_close(tree);
    piece_reserve_destroy(reserve);
    work_pool_shutdown(&reader);
    base_arena_free(&arena);
    return 0;
}
