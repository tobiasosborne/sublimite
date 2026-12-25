#ifndef APP_PAINT_FIXTURE_H
#define APP_PAINT_FIXTURE_H

#include <assert.h>
#include <string.h>
#include "app/app_paint.h"
#include "utf8/utf8.h"

enum { AP_SHEET = RENDER_ASCII_COUNT + RENDER_TILE_MAX_SPAN };
typedef struct ap_fixture {
    base_arena layout_arena, paint_arena, font_arena, render_arena;
    work_pool reader, font_workers;
    os_wake wake;
    os_waitset wait;
    piece_reserve *reserve;
    piece_tree *tree;
    piece_snapshot *snapshot;
    layout *layout;
    tabs *tabs;
    app_paint *paint;
    font_async *font;
    render *render;
    render_binding binding;
    app_paint_frame frame;
} ap_fixture;

static inline void ap_bind(ap_fixture *f)
{
    assert(app_paint_bind(f->paint, f->render, f->font, &f->binding, NULL) == RENDER_OK);
}

static inline void ap_open_on(ap_fixture *f, uint32_t cols, uint32_t rows,
                              uint32_t slots, const char *content, work_pool *reader)
{
    memset(f, 0, sizeof *f);
    const font_sheet *sheet = font_bootstrap(15); /* smaller of the two landed bakes */
    assert(sheet);
    uint32_t w = sheet->cell.width, h = sheet->cell.height;
    uint32_t pw = cols * w, ph = rows * h;
    size_t tile = (size_t)2 * w * h, atlas = (AP_SHEET + slots) * tile;
    size_t cells = (size_t)cols * (rows + 1), stride = (size_t)pw * sizeof(uint32_t);
    render_limits limits = {.cols = cols, .rows = rows, .cells = cells,
        .client_width = pw, .client_height = ph, .cell_width = w, .cell_height = h,
        .sheet_slots = AP_SHEET, .runtime_slots = slots, .atlas_bytes = atlas,
        .target_bytes = stride * ph, .tile_descriptors = slots, .tile_bytes = slots * tile};
    f->binding = (render_binding){1, 1, {1, 1}, pw, ph, cols, rows, w, h, stride,
        {0, AP_SHEET}, {AP_SHEET, slots}, 1};
    if (!reader) {
        assert(work_pool_init(&f->reader, 1, 0) == 0);
        reader = &f->reader;
    }
    assert(work_pool_init_foreground(&f->font_workers, 1, 0) == 0);
    assert(base_arena_init(&f->layout_arena, (size_t)VIEWPORT_DISPLAY_MAX * 256) == 0);
    assert(layout_open(&f->layout_arena, (layout_limits){rows - 1, cols, UTF8_GRAPHEME_BUDGET},
                       reader, &f->layout) == LAYOUT_READY);
    /* Budget the cell grid, double-buffered chrome, two deferred glyph
     * tokens and two owners per column. A sheet's worth of descriptors
     * covers fixed painter metadata, with room for four tab records. */
    size_t paint_bytes = (cells + 4 * (size_t)cols) * sizeof(render_cell) +
        2 * (size_t)cols * (FONT_KEY_MAX_BYTES + 2 * sizeof(size_t) + sizeof(uint64_t)) +
        AP_SHEET * sizeof(render_tile_view) + 4 * sizeof(tabs_tab) +
        rows * (sizeof(layout_row) + cols * sizeof(layout_hit));
    assert(base_arena_init(&f->paint_arena, paint_bytes) == 0);
    assert(tabs_init(&f->paint_arena, 4, &f->tabs)); /* room for paging and reordering */
    tabs_view live;
    assert(tabs_open(f->tabs, 1, (const uint8_t *)"draft", sizeof "draft" - 1,
                     false, (tabs_view){0}, &live));
    /* Font work caps from the rendered trial fixtures in v2-4tr.2. */
    font_async_caps caps = {.font = {.faces = 4, .face_bytes = 4u << 20, .scratch_bytes = 2u << 20,
        .max_outlines = 31, .max_edges = 512, .max_shape_visits = 32768,
        .max_cell_width = w, .max_cell_height = h}, .slots = slots, .live_cells = cells};
    assert(app_paint_open(&f->paint_arena, f->layout, &limits, &caps, &f->paint, NULL) == RENDER_OK);
    assert(piece_reserve_create(&f->reserve) == PIECE_OK);
    assert(piece_open_copy(f->reserve, (const uint8_t *)content, strlen(content), &f->tree) == PIECE_OK);
    assert(piece_snapshot_take(f->tree, &f->snapshot) == PIECE_OK);
    font_async_size size;
    assert(font_async_measure(&caps, &size) == FONT_ASYNC_OK);
    assert(base_arena_init(&f->font_arena, size.service_bytes) == 0);
    assert(font_async_open(&f->font_arena, &f->font_workers, 1, &caps,
                           app_paint_font_sources(f->paint), sheet, &f->font) == FONT_ASYNC_OK);
    assert(os_wake_init(&f->wake) == OS_OK);
    f->wait = (os_waitset)OS_WAITSET_INIT;
    assert(os_waitset_init(&f->wait) == OS_OK);
    assert(os_waitset_add(&f->wait, os_wake_fd(&f->wake), OS_WAIT_IN, 1) == OS_OK);
    assert(base_arena_init(&f->render_arena, 4 * (atlas + cells * sizeof(render_cell) + stride * ph)) == 0);
    render_setup setup = {.limits = limits, .driver = render_driver_null(), .wake = &f->wake,
        .recovery_slots = slots, .directory_ctx = f->paint, .directory = app_paint_identity};
    assert(render_open(&f->render_arena, &setup, &f->render) == RENDER_OK);
    ap_bind(f);
    f->frame = (app_paint_frame){.intent = {.key = {1, 1, 1}, .serial = 1,
        .action = VIEWPORT_RESTORE, .selection = {.preferred_col = UINT64_MAX}},
        .source = {.snapshot = f->snapshot, .rank_serial = 1}, .tabs = f->tabs,
        .status = {.line = 1, .column = 1}, .gutter_cols = 1, .tab_cols = 4};
}

static inline void ap_open(ap_fixture *f, uint32_t cols, uint32_t rows,
                           uint32_t slots, const char *content)
{
    ap_open_on(f, cols, rows, slots, content, NULL);
}

static inline void ap_feedback(ap_fixture *f)
{
    os_wake_drain(&f->wake);
    render_wake pending;
    (void)render_pending(f->render, &pending);
    render_notice notice;
    while (pending.feedback.take(pending.feedback.ctx, &notice))
        assert(render_event(f->render, &notice) == RENDER_OK);
}

static inline void ap_wait(ap_fixture *f, uint64_t deadline)
{
    os_wait_event ev;
    size_t count = 0;
    assert(os_waitset_wait(&f->wait, deadline, &ev, 1, &count) == OS_OK && count == 1);
}

static inline void ap_retire(ap_fixture *f)
{
    uint64_t deadline = os_now_ns() + UINT64_C(10000000000); /* watchdog, render fixture bound */
    for (;;) {
        ap_feedback(f);
        render_counters c;
        render_stats(f->render, &c);
        if (c.state == RENDER_IDLE || c.state == RENDER_IDLE_FULL) return;
        ap_wait(f, deadline);
    }
}

static inline app_paint_result ap_step(ap_fixture *f)
{
    app_paint_result r;
    do r = app_paint_step(f->paint, UTF8_GRAPHEME_BUDGET);
    while (r.layout == LAYOUT_MORE);
    return r;
}

static inline app_paint_result ap_submit(ap_fixture *f)
{
    assert(app_paint_begin(f->paint, &f->frame) == LAYOUT_READY);
    app_paint_result r = ap_step(f);
    assert(r.layout == LAYOUT_READY && r.render == RENDER_OK && r.frame.frame);
    ap_retire(f);
    return r;
}

static inline void ap_replace(ap_fixture *f, uint64_t off, uint64_t del,
                              const char *s, uint64_t caret)
{
    size_t n = strlen(s);
    assert(piece_replace(f->tree, off, del, (const uint8_t *)s, n) == PIECE_OK);
    piece_snapshot_release(f->snapshot);
    assert(piece_snapshot_take(f->tree, &f->snapshot) == PIECE_OK);
    f->frame.source.snapshot = f->snapshot;
    f->frame.previous_text = f->frame.intent.key.text++;
    f->frame.change = (edit_change){off, del, n, f->frame.previous_text};
    ++f->frame.intent.serial;
    f->frame.intent.selection.caret = f->frame.intent.selection.mark = caret;
}

static inline void ap_close_on(ap_fixture *f, bool own_reader)
{
    app_paint_cancel(f->paint);
    assert(layout_close(f->layout) == LAYOUT_READY);
    assert(font_async_close(f->font) == FONT_ASYNC_OK);
    uint64_t deadline = os_now_ns() + UINT64_C(10000000000);
    render_rc rc;
    os_wake_drain(&f->wake);
    while ((rc = render_close(f->render)) != RENDER_OK) {
        assert(rc == RENDER_WAIT || rc == RENDER_MORE);
        if (rc == RENDER_WAIT) ap_wait(f, deadline);
        os_wake_drain(&f->wake);
    }
    os_waitset_close(&f->wait);
    os_wake_close(&f->wake);
    work_pool_shutdown(&f->font_workers);
    if (own_reader) work_pool_shutdown(&f->reader);
    piece_snapshot_release(f->snapshot);
    piece_close(f->tree);
    piece_reserve_destroy(f->reserve);
    base_arena_free(&f->render_arena);
    base_arena_free(&f->font_arena);
    base_arena_free(&f->paint_arena);
    base_arena_free(&f->layout_arena);
}

static inline void ap_close(ap_fixture *f)
{
    ap_close_on(f, true);
}

#endif
