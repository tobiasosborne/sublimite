#include "../tests/raster_model.h"

#include <string.h>

typedef struct raster_bytes { const uint8_t *p; size_t n, i; } raster_bytes;
static uint32_t byte(raster_bytes *a) { return a->p[a->i++ % a->n]; }

static uint32_t rgb(raster_bytes *a)
{
    uint32_t r = byte(a), g = byte(a), b = byte(a);
    return (r << 16) | (g << 8) | b;
}

/* Keep the donor's 40x3 cells and 32px bound, plus the explicit overscan.
 * No disk writes. Both implementations and the independent pixel model
 * must agree, including at a clipped boundary cutting a wide half. */
enum { MAX_COLS = 40, MAX_ROWS = 3, MAX_CELL = 32, STRIDE = MAX_COLS * MAX_CELL + 5 };
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 8) return 0;
    raster_bytes a = {data, size, 0};
    uint32_t cols = 1 + byte(&a) % MAX_COLS, rows = 1 + byte(&a) % MAX_ROWS;
    uint32_t w = 1 + byte(&a) % MAX_CELL, h = 1 + byte(&a) % MAX_CELL;
    render_binding b = {.cols = cols, .rows = rows, .cell_width = w, .cell_height = h,
        .client_width = cols * w + 2, .client_height = rows * h + 1,
        .sheet = {17, 1}, .runtime = {20, 1}, .overscan = 1};
    uint8_t texels[2][2 * MAX_CELL * MAX_CELL];
    render_cell cells[(MAX_ROWS + 1) * MAX_COLS];
    for (uint32_t y = 0; y <= rows; ++y) {
        for (uint32_t x = 0; x < cols; ++x) {
            render_cell *out = &cells[(size_t)y * cols + x];
            uint32_t slot = byte(&a) % 3, version = byte(&a) % 4;
            uint16_t attrs = (uint16_t)byte(&a);
            attrs &= (uint16_t)(RENDER_ATTR_MASK ^ RENDER_ATTR_WIDTH);
            uint32_t fg = rgb(&a), bg = rgb(&a);
            *out = (render_cell){slot ? version + 1 : 0, slot == 1 ? 17u : slot == 2 ? 20u : RENDER_NO_SLOT,
                fg, bg, attrs, 0};
            if (x + 1 < cols && byte(&a) % 2 == 0) {
                out->attrs |= RENDER_ATTR_WIDE_LEFT;
                out[1] = (render_cell){0, RENDER_NO_SLOT, fg, bg, (uint16_t)(attrs | RENDER_ATTR_WIDE_RIGHT), 0};
                ++x;
            }
        }
    }
    for (size_t i = 0; i < sizeof texels; ++i) ((uint8_t *)texels)[i] = (uint8_t)byte(&a);
    render_resident tiles[2] = {{1, byte(&a) % (w + 1), byte(&a) % (h + 1), 0},
                               {2, byte(&a) % (2 * w + 1), byte(&a) % (h + 1), 0}};
    uint32_t region = rgb(&a);
    uint32_t q = byte(&a) << 8;
    q += byte(&a);
    raster_scene s = {.binding = &b, .view = {.cells = cells, .installed = tiles, .region_rgb = &region,
            .region = {byte(&a) % b.client_width, byte(&a) % b.client_height, 1, 1}},
        .scroll = {.clip = {byte(&a) % 3, byte(&a) % 2, 1 + byte(&a) % (cols * w), rows * h},
            .source_rows = rows, .overscan_row = rows, .origin_y_q8 = -(int64_t)(q % (h * RENDER_Q8_ONE))},
        .atlas = texels[0], .tile_stride = sizeof texels[0], .background = rgb(&a),
        .alpha = byte(&a) & 1u ? UINT32_C(0xff000000) : 0};
    uint32_t ref[STRIDE], simd[STRIDE], tmp[STRIDE];
    for (uint32_t y = 0; y < b.client_height; ++y) {
        memset(ref, 0xa5, sizeof ref);
        memset(simd, 0xa5, sizeof simd);
        memset(tmp, 0xa5, sizeof tmp);
        raster_draw_row(&s, y, ref + 1, tmp + 1, false);
        raster_draw_row(&s, y, simd + 1, tmp + 1, true);
        ASSERT(memcmp(ref, simd, sizeof ref) == 0 && ref[0] == UINT32_C(0xa5a5a5a5) && tmp[0] == ref[0]);
        for (uint32_t x = 0; x < b.client_width; ++x) ASSERT(ref[x + 1] == model_pixel(&s, x, y));
        for (uint32_t x = b.client_width + 1; x < STRIDE; ++x) ASSERT(ref[x] == ref[0] && tmp[x] == ref[0]);
    }
    return 0;
}
