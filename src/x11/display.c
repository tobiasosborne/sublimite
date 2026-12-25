#include "x11/display.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/randr.h>

/* (G) Bounded X property stage from the donor's display probe. */
enum { X11_PROPERTY_WORDS = 512u * 1024u / sizeof(uint32_t) };

static xcb_get_property_reply_t *property(xcb_connection_t *c, xcb_window_t root,
                                          xcb_atom_t atom, xcb_atom_t type)
{
    return xcb_get_property_reply(c, xcb_get_property(c, 0, root, atom, type, 0, X11_PROPERTY_WORDS), NULL);
}

xcb_get_property_reply_t *x11_resources(xcb_connection_t *c, xcb_window_t root, xcb_atom_t atom)
{
    xcb_get_property_reply_t *r = property(c, root, atom, XCB_ATOM_STRING);
    if (r && r->type == XCB_ATOM_STRING && r->format == 8) return r;
    free(r);
    return NULL;
}

double x11_dpi(double xft, bool xwayland, double scale, uint32_t w, uint32_t h,
               uint32_t mm_w, uint32_t mm_h)
{
    if (isfinite(xft) && xft > 0) return xft;
    if (xwayland && isfinite(96.0 * scale) && scale > 0) return 96.0 * scale;
    /* P: diagonal px per inch, invariant under rotation of both axes. */
    if (!xwayland && w && h && mm_w && mm_h)
        return hypot((double)w, (double)h) * 25.4 / hypot((double)mm_w, (double)mm_h);
    return 96.0;
}

typedef struct {
    int32_t x, y;
    uint32_t w, h, mm_w, mm_h;
    uint64_t refresh_ns;
} monitor;

static uint64_t mode_interval(const xcb_randr_get_screen_resources_current_reply_t *res, xcb_randr_mode_t id)
{
    const xcb_randr_mode_info_t *modes = xcb_randr_get_screen_resources_current_modes(res);
    int count = xcb_randr_get_screen_resources_current_modes_length(res);
    for (int i = 0; i < count; i++) {
        const xcb_randr_mode_info_t *m = &modes[i];
        if (m->id != id || !m->dot_clock) continue;
        /* P: pixel clocks per frame / clocks per second. Totals are CARD16. */
        uint64_t interval = (uint64_t)m->htotal * m->vtotal * UINT64_C(1000000000) / m->dot_clock;
        if (m->mode_flags & XCB_RANDR_MODE_FLAG_DOUBLE_SCAN) interval *= 2;
        if (m->mode_flags & XCB_RANDR_MODE_FLAG_INTERLACE) interval /= 2;
        return interval;
    }
    return 0;
}

static void probe_outputs(xcb_connection_t *c, const xcb_screen_t *screen, monitor *selected, plat_surface *out)
{
    xcb_randr_get_screen_resources_current_reply_t *r = xcb_randr_get_screen_resources_current_reply(c,
        xcb_randr_get_screen_resources_current(c, screen->root), NULL);
    if (!r) return;
    xcb_randr_get_output_primary_reply_t *primary = xcb_randr_get_output_primary_reply(c,
        xcb_randr_get_output_primary(c, screen->root), NULL);
    xcb_randr_output_t *outputs = xcb_randr_get_screen_resources_current_outputs(r);
    int count = xcb_randr_get_screen_resources_current_outputs_length(r);
    uint32_t max_w = 0, max_h = 0;
    for (int i = 0; i < count; i++) {
        xcb_randr_get_output_info_reply_t *o = xcb_randr_get_output_info_reply(c,
            xcb_randr_get_output_info(c, outputs[i], r->config_timestamp), NULL);
        if (o && o->connection == XCB_RANDR_CONNECTION_CONNECTED && o->crtc) {
            xcb_randr_get_crtc_info_reply_t *crtc = xcb_randr_get_crtc_info_reply(c,
                xcb_randr_get_crtc_info(c, o->crtc, r->config_timestamp), NULL);
            if (crtc && crtc->width && crtc->height) {
                if (!max_w || (primary && outputs[i] == primary->output)) {
                    monitor m = {crtc->x, crtc->y, crtc->width, crtc->height, o->mm_width, o->mm_height,
                        mode_interval(r, crtc->mode)};
                    if (crtc->rotation & (XCB_RANDR_ROTATION_ROTATE_90 | XCB_RANDR_ROTATION_ROTATE_270)) {
                        m.mm_w = o->mm_height;
                        m.mm_h = o->mm_width;
                    }
                    /* Xvfb omits per-output mm, but its root conveys -dpi. */
                    if ((!m.mm_w || !m.mm_h) && m.w == screen->width_in_pixels && m.h == screen->height_in_pixels) {
                        m.mm_w = screen->width_in_millimeters;
                        m.mm_h = screen->height_in_millimeters;
                    }
                    *selected = m;
                }
                if (crtc->width > max_w) max_w = crtc->width;
                if (crtc->height > max_h) max_h = crtc->height;
            }
            free(crtc);
        }
        free(o);
    }
    if (max_w && max_h) { out->max_w_px = max_w; out->max_h_px = max_h; }
    free(primary);
    free(r);
}

static void workarea(const x11_display *d, xcb_connection_t *c, xcb_window_t root, monitor m, plat_surface *out)
{
    uint32_t desktop = 0;
    xcb_get_property_reply_t *r = property(c, root, d->desktop, XCB_ATOM_CARDINAL);
    if (r && r->format == 32 && xcb_get_property_value_length(r) == (int)sizeof desktop)
        memcpy(&desktop, xcb_get_property_value(r), sizeof desktop);
    free(r);
    r = property(c, root, d->workarea, XCB_ATOM_CARDINAL);
    /* EWMH: signed position, unsigned extents transmitted in four CARDINALs per desktop. */
    if (r && r->format == 32 && desktop < (size_t)xcb_get_property_value_length(r) / (4 * sizeof(uint32_t))) {
        uint32_t a[4];
        memcpy(a, (const uint32_t *)xcb_get_property_value(r) + (size_t)desktop * 4, sizeof a);
        int64_t x = (int32_t)a[0], y = (int32_t)a[1];
        int64_t l = m.x > x ? m.x : x, t = m.y > y ? m.y : y;
        int64_t rr = (int64_t)m.x + m.w, b = (int64_t)m.y + m.h;
        if (rr > x + a[2]) rr = x + a[2];
        if (b > y + a[3]) b = y + a[3];
        if (rr > l && b > t) { out->work_w_px = (uint32_t)(rr - l); out->work_h_px = (uint32_t)(b - t); }
    }
    free(r);
}

void x11_display_probe(const x11_display *d, xcb_connection_t *c, const xcb_screen_t *screen, plat_surface *out)
{
    monitor m = {0, 0, screen->width_in_pixels, screen->height_in_pixels,
        screen->width_in_millimeters, screen->height_in_millimeters, 0};
    out->max_w_px = m.w;
    out->max_h_px = m.h;
    if (d->randr) probe_outputs(c, screen, &m, out);
    xcb_get_property_reply_t *r = x11_resources(c, screen->root, d->resources);
    double xft = r ? x11_xft_dpi(xcb_get_property_value(r), (size_t)xcb_get_property_value_length(r)) : 0;
    free(r);
    out->dpi = x11_dpi(xft, d->xwayland, d->scale, m.w, m.h, m.mm_w, m.mm_h);
    out->refresh_ns = m.refresh_ns;
    out->work_w_px = m.w;
    out->work_h_px = m.h;
    workarea(d, c, screen->root, m, out);
}
double x11_xft_dpi(const char *resources, size_t len)
{
    if (!resources) return 0;
    double result = 0;
    size_t at = 0;
    while (at < len) {
        size_t end = at;
        while (end < len && resources[end] != '\n') end++;
        size_t key = at;
        while (key < end && (resources[key] == ' ' || resources[key] == '\t')) key++;
        size_t colon = key;
        while (colon < end && resources[colon] != ':') colon++;
        size_t key_end = colon;
        while (key_end > key && (resources[key_end-1] == ' ' || resources[key_end-1] == '\t')) key_end--;
        const char *names[] = {"Xft.dpi", "Xft* dpi", "Xft*dpi", "Xft.Dpi"};
        bool matches = false;
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            if (key_end - key == strlen(names[i]) && !memcmp(resources + key, names[i], key_end - key)) matches = true;
        if (matches && colon < end) {
            /* A double's text fits DBL_DECIMAL_DIG significant digits plus
             * sign/exponent; this also accepts padded xrdb values. */
            char value[sizeof(double) * 8];
            size_t start = colon + 1;
            while (start < end && (resources[start] == ' ' || resources[start] == '\t')) start++;
            size_t stop = end;
            while (stop > start && (resources[stop-1] == ' ' || resources[stop-1] == '\t' || resources[stop-1] == '\r')) stop--;
            if (stop - start < sizeof value) {
                memcpy(value, resources + start, stop - start); value[stop - start] = '\0';
                char *tail = NULL; double dpi = strtod(value, &tail);
                if (tail != value && !*tail && isfinite(dpi) && dpi > 0) result = dpi;
            }
        }
        at = end < len ? end + 1 : end;
    }
    return result;
}
