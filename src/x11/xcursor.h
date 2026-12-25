#ifndef EDIT_XCURSOR_H
#define EDIT_XCURSOR_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <xcb/render.h>
#include "base/base.h"
/* Xcursor image view. Pixels are borrowed, little-endian premultiplied ARGB32.
 * Decode is allocation-free; image/TOC/header extents are validated first. */
typedef struct xcursor_image {
    uint32_t nominal, width, height, xhot, yhot;
    const uint8_t *pixels;
} xcursor_image;
bool x11_xcursor_decode(const uint8_t *, size_t, uint32_t wanted, xcursor_image *);
/* INIT only. On success storage owns the file bytes; free the arena after upload.
 * Search the standard user/system roots, following Inherits without cycles. */
bool x11_xcursor_load(const char *home_dir, const char *theme, const char *name,
                  uint32_t wanted, xcursor_image *, base_arena *storage);
void x11_xcursor_settings(const char *resources, size_t length, const char *theme_env,
                      const char *size_env, char *theme, size_t capacity, uint32_t *size);
xcb_render_pictformat_t x11_xcursor_argb_format(const xcb_render_query_pict_formats_reply_t *);
xcb_cursor_t x11_xcursor_upload(xcb_connection_t *, xcb_window_t root, const xcursor_image *);
#endif
