#ifndef FONT_ASYNC_H
#define FONT_ASYNC_H
#include <stdbool.h>
#include "font/font.h"
#include "render/render_types.h"

typedef struct font_async font_async;
typedef struct font_async_version { uint64_t owner, generation; } font_async_version;
typedef struct font_async_sources {
    void *ctx;
    size_t (*live_rows)(void *, font_async_version);
    const render_cell *(*live_row)(void *, font_async_version, size_t row, size_t *count);
    void (*changed)(void *, font_async_version, uint32_t slot);
} font_async_sources;
typedef struct font_async_caps {
    font_limits font;
    size_t slots, live_cells;
} font_async_caps;
typedef struct font_async_size {
    size_t bank_bytes, service_bytes, source_bytes;
} font_async_size;
typedef enum font_async_rc {
    FONT_ASYNC_OK, FONT_ASYNC_MORE, FONT_ASYNC_WAIT, FONT_ASYNC_PRESSURE,
    FONT_ASYNC_LIMIT, FONT_ASYNC_CAPACITY, FONT_ASYNC_INVALID, FONT_ASYNC_STALE
} font_async_rc;
typedef struct font_async_update {
    font_async_version version;
    font_cell cell;
    font_notice notice;
    uint64_t request_serial, paint_serial;
} font_async_update;

font_async_rc font_async_measure(const font_async_caps *caps, font_async_size *out);
font_async_rc font_async_open(base_arena *arena, work_pool *pool, uint64_t owner,
    const font_async_caps *caps, font_async_sources sources,
    const font_sheet *bootstrap, font_async **out);
font_async_rc font_async_request(font_async *a, uint64_t surface_request,
    const font_request *request);
bool font_async_event(font_async *a, const work_msg *msg);
font_async_rc font_async_step(font_async *a, size_t credits, font_async_update *out);
uint64_t font_async_paint_serial(const font_async *a, font_async_version version);
font_async_rc font_async_lookup(font_async *a, font_async_version version,
    font_key key, render_cell *cell);
const font_sheet *font_async_sheet(const font_async *a, font_async_version version);
bool font_async_identity(const font_async *a, font_async_version version,
    uint32_t slot, render_image_id *out);
font_async_rc font_async_tile(const font_async *a, font_async_version version,
    render_image_id expected, render_tile_view *out);
void font_async_activate(font_async *a, font_async_version ready);
font_async_rc font_async_close(font_async *a);
#endif
