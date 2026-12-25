#include "font/font.h"
#include "font/embedded.h"
#include "font/atlas_ascii.h"
#include "font/atlas_ascii_15.h"

#define FONT_BAKE(s) { \
    .r8 = {font_atlas_pixels##s, sizeof font_atlas_pixels##s}, \
    .stride = (0x7eu - 0x20u + 1u) * FONT_ATLAS_CELL_W##s, \
    .px = FONT_ATLAS_PX##s, \
    .cell = {FONT_ATLAS_CELL_W##s, FONT_ATLAS_CELL_H##s, FONT_ATLAS_ASCENT##s, \
             FONT_ATLAS_CELL_H##s - FONT_ATLAS_ASCENT##s}, \
    .ascii_metrics = font_atlas_metrics##s, \
    .marker_r8 = {{font_marker_1##s, sizeof font_marker_1##s}, \
                  {font_marker_2##s, sizeof font_marker_2##s}} \
}
static const font_sheet font_bakes[] = { FONT_BAKE(_15), FONT_BAKE() };

font_bytes font_embedded_data(void)
{
    return (font_bytes){font_embedded, sizeof font_embedded - 1u};
}

const font_sheet *font_bootstrap(uint32_t baked_px)
{
    for (size_t i = 0; i < sizeof font_bakes / sizeof *font_bakes; ++i)
        if (font_bakes[i].px == baked_px) return &font_bakes[i];
    return NULL;
}
