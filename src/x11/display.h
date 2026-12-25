#ifndef X11_DISPLAY_H
#define X11_DISPLAY_H

#include "plat/plat.h"
#include <xcb/xcb.h>

typedef struct {
    uint8_t randr_event;
    bool xwayland, randr;
    double scale;
    xcb_atom_t desktop, workarea;
    xcb_atom_t resources;
} x11_display;

double x11_xft_dpi(const char *bytes, size_t len);
double x11_dpi(double xft, bool xwayland, double scale, uint32_t w, uint32_t h,
               uint32_t mm_w, uint32_t mm_h);
xcb_get_property_reply_t *x11_resources(xcb_connection_t *c, xcb_window_t root, xcb_atom_t atom);
void x11_display_probe(const x11_display *d, xcb_connection_t *c, const xcb_screen_t *screen, plat_surface *out);
#endif
