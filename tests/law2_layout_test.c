#include "layout/layout.h"
#include "render_fixture.h"
#include "utf8/utf8.h"

#include <stdio.h>

static void feed_layout(render_fixture *rendered, const layout_view *view)
{
    for (uint32_t i = 0; i < RF_ROWS; ++i) {
        layout_row row;
        ASSERT(layout_row_at(view, i, &row));
        memcpy(rendered->cells[i], row.cells, sizeof rendered->cells[i]);
    }
}

int main(void)
{
    static const uint8_t bytes[] = "ab cd\nef gh\nij kl\n";
    render_fixture rendered;
    rf_init(&rendered);
    ASSERT(base_arena_init(&rendered.arena, (RF_ROWS + 1u) * os_page_size()) == 0);
    ASSERT(os_wake_init(&rendered.wake) == OS_OK);
    ASSERT(render_open(&rendered.arena, &rendered.setup, &rendered.r) == RENDER_OK);
    ASSERT(render_bind(rendered.r, &rendered.binding, &rendered.sheet, NULL) == RENDER_OK);

    base_arena arena;
    layout *l;
    work_pool reader;
    piece_reserve *reserve;
    piece_tree *tree;
    piece_snapshot *snapshot;
    ASSERT(base_arena_init(&arena, (size_t)VIEWPORT_DISPLAY_MAX * 128) == 0);
    ASSERT(work_pool_init(&reader, 1, 0) == 0);
    ASSERT(piece_reserve_create(&reserve) == PIECE_OK);
    ASSERT(layout_open(&arena, (layout_limits){RF_ROWS, RF_COLS, UTF8_GRAPHEME_BUDGET},
                       &reader, &l) == LAYOUT_READY);
    ASSERT(piece_open_copy(reserve, bytes, sizeof bytes - 1, &tree) == PIECE_OK);
    ASSERT(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    layout_input in = {
        .intent = {.key = {1, 1, 1}, .serial = 1, .action = VIEWPORT_RESTORE,
                   .origin.wrap = true, .selection.preferred_col = UINT64_MAX},
        .source = {.snapshot = snapshot},
        .geometry = {.cols = RF_COLS, .wrap_cols = RF_COLS, .tab_cols = 4,
                     .cell_px = RF_W, .row_px = RF_H, .width_px = RF_COLS * RF_W,
                     .height_px = RF_ROWS * RF_H},
        .update = LAYOUT_BIND
    };
    viewport_answer answer;
    layout_view view;
    ASSERT(layout_begin(l, &in) == LAYOUT_READY);
    while (layout_step(l, UTF8_GRAPHEME_BUDGET, &answer, &view) == LAYOUT_MORE) {}
    ASSERT(layout_present(l, &view));
    piece_snapshot_release(snapshot);

    ASSERT(base_malloc_guard_active());
    base_malloc_guard_begin();
    ASSERT(piece_replace(tree, 2, 0, (const uint8_t *)"\n", 1) == PIECE_OK);
    ASSERT(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    in.source.snapshot = snapshot;
    in.intent.action = VIEWPORT_FOLLOW;
    in.intent.selection.caret = in.intent.selection.mark = 3;
    ++in.intent.serial;
    ++in.intent.key.text;
    in.update = LAYOUT_EDIT;
    in.change = (edit_change){2, 0, 1, 1};
    ASSERT(layout_begin(l, &in) == LAYOUT_READY);
    layout_result result;
    do result = layout_step(l, 1, &answer, &view); while (result == LAYOUT_MORE);
    ASSERT(result == LAYOUT_READY);
    feed_layout(&rendered, &view);
    rf_offer(&rendered, RENDER_FULL);
    rendered.offer.stamp.text = view.key.text;
    rendered.offer.stamp.layout_serial = view.serial;
    rendered.offer.stamp.layout_top = answer.top.byte;
    render_frame_id id;
    ASSERT(rf_submit(&rendered, &id, NULL) == RENDER_OK);
    ASSERT(layout_present(l, &view));
    size_t other;
    size_t count = base_malloc_guard_end(&other);
    ASSERT(base_malloc_guard_active() && count == 0);
    ASSERT(rf_finish_public(&rendered));

    ASSERT(layout_close(l) == LAYOUT_READY);
    piece_snapshot_release(snapshot);
    piece_close(tree);
    piece_reserve_destroy(reserve);
    base_arena_free(&arena);
    work_pool_shutdown(&reader);
    ASSERT(render_close(rendered.r) == RENDER_OK);
    os_wake_close(&rendered.wake);
    base_arena_free(&rendered.arena);
    printf("layout Law 2: live guard, count=%zu other=%zu from Return through render submit\n", count, other);
    return 0;
}
