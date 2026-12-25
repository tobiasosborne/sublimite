#include "layout/layout.h"
#include "utf8/utf8.h"

static void finish(layout *l, size_t grant, viewport_answer *a, layout_view *v)
{
    layout_result r;
    do r = layout_step(l, grant, a, v); while (r == LAYOUT_MORE);
    ASSERT(r == LAYOUT_READY);
}

static void same_row(layout_row a, layout_row b, uint32_t cols)
{
    viewport_row_cert x = a.cert, y = b.cert;
    ASSERT(x.byte == y.byte && x.end == y.end && x.next == y.next && x.line_start == y.line_start &&
           x.col == y.col && x.end_column == y.end_column && x.indent == y.indent &&
           x.ordinal == y.ordinal && x.exact_line == y.exact_line &&
           x.has_exact_line == y.has_exact_line && x.newline == y.newline &&
           x.continuation == y.continuation && x.approximate == y.approximate);
    for (uint32_t i = 0; i < cols; ++i) {
        ASSERT(memcmp(&a.cells[i], &b.cells[i], sizeof a.cells[i]) == 0);
        layout_hit u = a.hits[i], v = b.hits[i];
        ASSERT(u.lo == v.lo && u.hi == v.hi && u.part == v.part && u.width == v.width && u.kind == v.kind);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* One control byte per independent operand, then up to one display line. */
    if (size < 6 || size - 6 > VIEWPORT_DISPLAY_MAX)
        return 0;
    uint32_t cols = 1u + data[0] % 8u, rows = 1u + data[1] % 4u;
    size_t n = size - 6;
    uint64_t off = data[2] % (n + 1);
    if (data[4] & 0x80)
        off = n - off;
    uint64_t delete = data[3] % (n - off + 1);
    bool wrap = (data[4] & 1) != 0;
    base_arena arena;
    work_pool reader;
    piece_reserve *reserve;
    piece_tree *tree;
    piece_snapshot *snapshot;
    layout *incremental, *fresh;
    ASSERT(base_arena_init(&arena, (size_t)VIEWPORT_DISPLAY_MAX * 256) == 0);
    ASSERT(work_pool_init(&reader, 1, 0) == 0);
    ASSERT(piece_reserve_create(&reserve) == PIECE_OK);
    ASSERT(piece_open_copy(reserve, data + 6, n, &tree) == PIECE_OK);
    ASSERT(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    layout_limits caps = {rows + 1, cols, UTF8_GRAPHEME_BUDGET};
    ASSERT(layout_open(&arena, caps, &reader, &incremental) == LAYOUT_READY);
    ASSERT(layout_open(&arena, caps, &reader, &fresh) == LAYOUT_READY);
    layout_input in = {
        .intent = {.key = {1, 1, 1}, .serial = 1, .action = VIEWPORT_RESTORE,
                   .origin = {{off, wrap ? 0 : data[5], data[4] / 2u, false}, wrap},
                   .selection = {off, data[3] % (n + 1), UINT64_MAX}},
        .source = {.snapshot = snapshot},
        .geometry = {cols, wrap ? cols : 0, 0, 0, 4, 1, 1, cols, rows, 0},
        .update = LAYOUT_BIND
    };
    viewport_answer a, b;
    layout_view before, one, two;
    ASSERT(layout_begin(incremental, &in) == LAYOUT_READY);
    finish(incremental, 1, &a, &before);
    ASSERT(layout_present(incremental, &before));
    piece_snapshot_release(snapshot);

    for (uint64_t revision = 1; revision <= 2; ++revision) {
        ASSERT(piece_replace(tree, off, delete, data + 5, 1) == PIECE_OK);
        ASSERT(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
        in.source.snapshot = snapshot;
        in.intent.key.text++;
        in.intent.serial++;
        in.intent.origin.top = a.top;
        in.intent.origin.top.byte = viewport_rebase(a.top.byte, off, delete, 1, false);
        in.intent.selection = (viewport_selection){off + 1, off + 1, UINT64_MAX};
        in.intent.action = VIEWPORT_FOLLOW;
        in.update = LAYOUT_EDIT;
        in.change = (edit_change){off, delete, 1, revision};
        ASSERT(layout_begin(incremental, &in) == LAYOUT_READY);
        finish(incremental, 1 + data[4], &a, &one);
        ASSERT(layout_present(incremental, &one));
        if (revision == 1)
            piece_snapshot_release(snapshot);
        ++off;
        delete = 0;
    }

    /* Freeze the actual placement, then independently restore it. */
    in.intent.action = VIEWPORT_RESTORE;
    in.intent.origin.top = a.top;
    in.intent.selection = a.selection;
    in.update = LAYOUT_BIND;
    ASSERT(layout_begin(fresh, &in) == LAYOUT_READY);
    finish(fresh, UTF8_GRAPHEME_BUDGET, &b, &two);
    ASSERT(a.top.byte == b.top.byte && a.top.hscroll_cols == b.top.hscroll_cols &&
           a.top.subrow_q8 == b.top.subrow_q8 && a.top.visual_end == b.top.visual_end);
    ASSERT(one.rows == two.rows && one.cols == two.cols);
    ASSERT(layout_present(fresh, &two));
    for (uint32_t i = 0; i < one.rows; ++i) {
        layout_row x, y;
        bool have = layout_row_at(&one, i, &x);
        ASSERT(layout_row_at(&two, i, &y) == have);
        if (have)
            same_row(x, y, cols);
        for (uint32_t c = 0; c < cols; ++c) {
            uint64_t p, q;
            bool left, right;
            int64_t x_q8 = (int64_t)c * RENDER_Q8_ONE + RENDER_Q8_ONE / 2;
            int64_t y_q8 = (int64_t)i * RENDER_Q8_ONE;
            bool hit = layout_hit_at(&one, one.key, x_q8, y_q8, &p, &left);
            ASSERT(layout_hit_at(&two, two.key, x_q8, y_q8, &q, &right) == hit);
            ASSERT(!hit || (p == q && left == right));
        }
    }
    ASSERT(layout_close(incremental) == LAYOUT_READY && layout_close(fresh) == LAYOUT_READY);
    piece_snapshot_release(snapshot);
    piece_close(tree);
    piece_reserve_destroy(reserve);
    work_pool_shutdown(&reader);
    base_arena_free(&arena);
    return 0;
}
