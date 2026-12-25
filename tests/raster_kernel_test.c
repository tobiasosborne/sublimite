#include "raster_model.h"
#include <stdio.h>
#include <string.h>

/* Five columns give independent cells on both sides of a wide pair. Three
 * visible rows allow an explicit fixed row below two text rows. */
enum { COLS = 5, ROWS = 3, WMAX = 13, HMAX = 4, PITCH = COLS * WMAX + 5 };
static uint32_t next(uint32_t *x)
{
    *x = *x * UINT32_C(1664525) + UINT32_C(1013904223);
    return *x >> 8;
}

int main(void)
{
    uint32_t seed = 156;
    /* Exercise every Q8 origin for every cell height and SSE tail width. */
    for (uint32_t w = 1; w <= WMAX; ++w) for (uint32_t h = 1; h <= HMAX; ++h) {
        render_binding b = {.cols = COLS, .rows = ROWS, .cell_width = w, .cell_height = h,
            .client_width = COLS * w + 2, .client_height = ROWS * h + 1, .overscan = 1,
            .sheet = {17, 1}, .runtime = {23, 1}};
        render_cell cells[ROWS + 1][COLS];
        uint8_t ink[2][2 * WMAX * HMAX];
        uint32_t region[4];
        for (size_t i = 0; i < sizeof ink; ++i) ((uint8_t *)ink)[i] = (uint8_t)next(&seed);
        for (size_t i = 0; i < 4; ++i) region[i] = next(&seed);
        render_resident tiles[2] = {{8, w, h, 0}, {3, 2 * w - 1, h, 0}};
        for (size_t y = 0; y <= ROWS; ++y) {
            for (size_t x = 0; x < COLS; ++x) {
                uint32_t fg = next(&seed), bg = next(&seed);
                uint16_t attrs = (uint16_t)(next(&seed) & (RENDER_ATTR_MASK ^ RENDER_ATTR_WIDTH));
                cells[y][x] = (render_cell){x == 0 ? 8u : 7u, 17, fg, bg, attrs, 0};
            }
            cells[y][2].attrs |= RENDER_ATTR_WIDE_LEFT;
            cells[y][2].atlas_slot = 23;
            cells[y][2].glyph_index = y % 2 == 0 ? 3 : 2;
            cells[y][3] = cells[y][2];
            cells[y][3].attrs ^= RENDER_ATTR_WIDTH;
            cells[y][3].atlas_slot = RENDER_NO_SLOT;
            cells[y][3].glyph_index = 0;
            cells[y][4].atlas_slot = RENDER_NO_SLOT;
            cells[y][4].glyph_index = 0;
        }
        raster_scene s = {.binding = &b, .view = {.cells = cells[0], .installed = tiles,
                .region = {b.client_width - 2, h, 2, 2}, .region_rgb = region},
            .scroll = {.clip = {1, 0, COLS * w - 1, 2 * h}, .source_rows = 2, .overscan_row = ROWS},
            .atlas = ink[0], .tile_stride = sizeof ink[0], .background = next(&seed),
            .alpha = w % 2 ? UINT32_C(0xff000000) : 0};
        for (uint32_t q = 0; q < h * RENDER_Q8_ONE; ++q) {
            s.scroll.origin_y_q8 = -(int64_t)q;
            uint32_t y = next(&seed) % b.client_height;
            uint32_t a[PITCH], v[PITCH], scratch[PITCH];
            memset(a, 0xa5, sizeof a);
            memset(v, 0xa5, sizeof v);
            memset(scratch, 0xa5, sizeof scratch);
            raster_draw_row(&s, y, a + 1, scratch + 1, false);
            raster_draw_row(&s, y, v + 1, scratch + 1, true);
            ASSERT(memcmp(a, v, sizeof a) == 0);
            ASSERT(a[0] == UINT32_C(0xa5a5a5a5) && scratch[0] == a[0]);
            for (uint32_t x = 0; x < b.client_width; ++x) ASSERT(a[x + 1] == model_pixel(&s, x, y));
            for (uint32_t x = b.client_width + 1; x < PITCH; ++x) ASSERT(a[x] == a[0] && scratch[x] == a[0]);
        }
    }
    puts("raster_kernel_test: scalar, SSE2 and per-pixel Q8 model agree");
    return 0;
}
