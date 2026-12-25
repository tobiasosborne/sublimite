#ifndef RASTER_KERNEL_H
#define RASTER_KERNEL_H

#include "render/render_driver.h"

typedef struct raster_scene {
    const render_binding *binding;
    render_scene_view view;
    render_scroll scroll;
    const uint8_t *atlas;
    size_t tile_stride;
    uint32_t background, alpha;
} raster_scene;

/* Applied scene, one physical client scanline. Target and scratch each have
 * room for client_width RGB32 words, do not alias, and need no SIMD alignment. */
void raster_draw_row(const raster_scene *, uint32_t y, uint32_t *target, uint32_t *scratch, bool sse2);

#endif
