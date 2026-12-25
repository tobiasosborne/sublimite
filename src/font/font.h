#ifndef FONT_FONT_H
#define FONT_FONT_H
#include <stddef.h>
#include <stdint.h>
#include "base/base.h"
#include "work/work.h"

typedef struct font_family font_family;
#define FONT_KEY_MAX_BYTES 124u
typedef struct font_bytes { const uint8_t *data; size_t len; } font_bytes;
typedef struct font_cell { uint32_t width, height, ascent, descent; } font_cell;
typedef struct font_metric {
    int32_t advance, bearing_x, bearing_y;
    uint32_t width, height;
} font_metric;
typedef struct font_sheet {
    font_bytes r8;
    size_t stride;
    uint32_t px;
    font_cell cell;
    const font_metric *ascii_metrics;
    font_bytes marker_r8[2]; /* tight span × cell width × height */
} font_sheet;
typedef enum font_sizing { FONT_PIXEL_HEIGHT, FONT_EM_PIXELS } font_sizing;
typedef enum font_presentation { FONT_TEXT, FONT_EMOJI } font_presentation;
typedef enum font_rc {
    FONT_OK, FONT_NEED_FACE, FONT_EMPTY, FONT_MISSING, FONT_INVALID,
    FONT_LIMIT, FONT_CAPACITY, FONT_CANCELLED
} font_rc;
typedef struct font_request {
    font_bytes family, file, fallback_chain;
    uint32_t px;
    font_sizing sizing;
} font_request;
typedef struct font_limits {
    size_t faces, face_bytes, scratch_bytes;
    size_t max_outlines, max_edges, max_shape_visits;
    uint32_t max_cell_width, max_cell_height;
} font_limits;
typedef struct font_notice { font_rc primary; size_t skipped_fallbacks; } font_notice;
typedef struct font_key {
    font_bytes cluster;
    uint32_t span;
    font_presentation presentation;
} font_key;

font_bytes font_embedded_data(void);
const font_sheet *font_bootstrap(uint32_t baked_px);
font_rc font_prepare(base_arena *bank, const font_request *request,
    const font_limits *limits, work_ctx *worker, font_family **out,
    font_notice *notice);
const font_sheet *font_ascii(const font_family *family);
font_rc font_resolve(base_arena *bank, const font_family *loaded, font_key key,
    work_ctx *bulk, const font_family **extended);
font_rc font_compose(base_arena *scratch, const font_family *loaded, font_key key,
    uint8_t *tile, size_t stride, size_t extent);
#endif
