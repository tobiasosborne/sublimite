/* Exact-size face buffers exercise sfnt/TTC, the donor CFF seeds and
 * placement through the same validator and raster entry points as the bank. */
#include "font/private.h"
#include <assert.h>
#include <string.h>

static void exercise(font_bytes bytes, uint32_t index, base_arena *scratch)
{
    font_face face;
    font_rc rc = font_face_validate(&face, bytes, index, NULL);
    assert(rc == FONT_OK || rc == FONT_INVALID || rc == FONT_LIMIT);
    if (rc != FONT_OK) return;

    const font_cell c = font_bootstrap(30)->cell;
    assert(font_face_size(&face, 30, FONT_PIXEL_HEIGHT) == FONT_OK);
    /* Spread the successful branch over ASCII, non-Latin, and donor CFF B. */
    const uint32_t sample[] = {'A', 'B', 'g', 0x00e9u, 0x4e2du, 0x2588u, 0x1f600u};
    size_t width = 2 * c.width;
    for (size_t i = 0; i < sizeof sample / sizeof *sample; ++i) {
        uint8_t tile[2 * 16 * 30] = {0};
        size_t mark = base_arena_mark(scratch);
        font_draw_budget budget = {1, 512, 8192}; /* Donor point and subdivision grants. */
        uint32_t gid = font_face_glyph(&face, sample[i]);
        rc = font_face_draw(&face, gid, &c, tile, width, width, scratch, &budget, NULL);
        assert(rc == FONT_OK || rc == FONT_EMPTY || rc == FONT_MISSING || rc == FONT_INVALID ||
               rc == FONT_LIMIT || rc == FONT_CAPACITY);
        assert(base_arena_mark(scratch) == mark);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    base_arena scratch;
    assert(base_arena_init(&scratch, 1u << 16) == 0);
    font_bytes input = {data, size};
    exercise(input, 0, &scratch);
    if (size >= 4 && !memcmp(data, "ttcf", 4)) exercise(input, 1, &scratch);
    base_arena_free(&scratch);
    return 0;
}
