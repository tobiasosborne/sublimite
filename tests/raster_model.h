#ifndef RASTER_MODEL_H
#define RASTER_MODEL_H

#include "raster/raster_kernel.h"

static inline uint32_t model_blend(uint32_t a, uint32_t b, uint32_t weight, uint32_t scale)
{
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8)
        rgb |= ((((a >> shift) & 255u) * weight + ((b >> shift) & 255u) * (scale - weight) +
                 scale / 2u) / scale) << shift;
    return rgb;
}

static inline uint32_t model_text(const raster_scene *s, uint32_t x, uint32_t row, uint32_t local_y)
{
    const render_binding *b = s->binding;
    uint32_t col = x / b->cell_width;
    x %= b->cell_width;
    const render_cell *c = &s->view.cells[(size_t)row * b->cols + col];
    if (c->attrs & RENDER_ATTR_WIDE_RIGHT) {
        --c;
        x += b->cell_width;
    }
    uint32_t fg = c->fg, bg = c->bg;
    if (c->attrs & RENDER_ATTR_INVERSE) {
        fg = c->bg;
        bg = c->fg;
    }
    if ((c->attrs & RENDER_ATTR_UNDERLINE) && local_y + 1 == b->cell_height) return fg;
    size_t slot;
    if (c->atlas_slot == RENDER_NO_SLOT) return bg;
    if (c->atlas_slot >= b->sheet.first && c->atlas_slot - b->sheet.first < b->sheet.count)
        slot = c->atlas_slot - b->sheet.first;
    else slot = b->sheet.count + (size_t)(c->atlas_slot - b->runtime.first);
    render_resident tile = s->view.installed[slot];
    if (tile.version != c->glyph_index || x >= tile.width || local_y >= tile.height) return bg;
    return model_blend(fg, bg, s->atlas[slot * s->tile_stride + local_y * tile.width + x], 255u);
}

static inline uint32_t model_scroll(const raster_scene *s, uint32_t x, uint32_t line)
{
    uint32_t row = line / s->binding->cell_height;
    return model_text(s, x, row == s->scroll.source_rows ? s->scroll.overscan_row :
                      s->scroll.first_source_row + row, line % s->binding->cell_height);
}

static inline uint32_t model_pixel(const raster_scene *s, uint32_t x, uint32_t y)
{
    const render_binding *b = s->binding;
    render_rect r = s->view.region, c = s->scroll.clip;
    if (x - r.x < r.width && y - r.y < r.height)
        return s->alpha | s->view.region_rgb[(size_t)(y - r.y) * r.width + x - r.x];
    if (x - c.x < c.width && y - c.y < c.height) {
        uint32_t q = (uint32_t)(-s->scroll.origin_y_q8);
        uint32_t line = y - c.y + q / 256u, fraction = q % 256u;
        uint32_t a = model_scroll(s, x - c.x, line);
        uint32_t v = fraction ? model_blend(model_scroll(s, x - c.x, line + 1), a, fraction, 256u) : a;
        return s->alpha | v;
    }
    if (x < b->cols * b->cell_width && y < b->rows * b->cell_height)
        return s->alpha | model_text(s, x, y / b->cell_height, y % b->cell_height);
    return s->alpha | s->background;
}

#endif
