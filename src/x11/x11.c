#include "plat/plat_owner.h"
#include "x11/display.h"
#include "x11/input.h"
#include "x11/x11.h"
#include "x11/xcursor.h"
#include <stdlib.h>
#include <string.h>
#include <xcb/randr.h>
#include <xcb/render.h>
#include <xcb/xcbext.h>
#include <xcb/xkb.h>
#include <xkbcommon/xkbcommon-x11.h>

enum { X11_WAKE = 1, X11_SOCKET };
#define X11_NS_PER_MS UINT64_C(1000000)

typedef struct {
    plat *p;
    xcb_connection_t *c;
    xcb_window_t window;
    xcb_screen_t screen;
    xcb_atom_t wm_protocols, wm_delete, net_active, activate_prop, mark_prop, gtk_theme, utf8, net_name;
    x11_display display;
    plat_surface surface;
    struct xkb_context *xkb;
    uint8_t xkb_event;
    int32_t xkb_device;
    x11_input input;
    xi2 xi;
    xcb_cursor_t cursors[2];
    plat_cursor cursor;
    bool focused, activate_pending, mapped, ungrab_keymap;
    uint32_t last_time, blink_ms, xi_query;
    uint64_t blink_next;
    uint64_t mark, mark_sent;           /* the mark whose notice has come, the one whose notice is due; or 0 */
    uint32_t mark_request, mark_time;   /* the full sequence number of mark_sent, the server's time of mark */
    int native_error;
} x11_window;

static xcb_atom_t atom(xcb_connection_t *c, const char *name)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c,
        xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return a;
}

static bool checked(x11_window *x, xcb_void_cookie_t cookie)
{
    xcb_generic_error_t *e = xcb_request_check(x->c, cookie);
    bool ok = !e;
    if (e) x->native_error = e->error_code;
    free(e);
    return ok && !xcb_connection_has_error(x->c);
}

static struct xkb_keymap *keyboard_map(x11_window *x)
{
    return xkb_x11_keymap_new_from_device(x->xkb, x->c, x->xkb_device, XKB_KEYMAP_COMPILE_NO_FLAGS);
}

static bool keyboard_setup(x11_window *x)
{
    if (!xkb_x11_setup_xkb_extension(x->c, 1, 0, XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS,
            NULL, NULL, &x->xkb_event, NULL)) return false;
    x->xkb_device = xkb_x11_get_core_keyboard_device_id(x->c);
    if (x->xkb_device < 0) return false;
    x->xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!x->xkb) return false;
    const uint16_t events = XCB_XKB_EVENT_TYPE_NEW_KEYBOARD_NOTIFY | XCB_XKB_EVENT_TYPE_MAP_NOTIFY |
                            XCB_XKB_EVENT_TYPE_STATE_NOTIFY;
    const uint16_t parts = XCB_XKB_MAP_PART_KEY_TYPES | XCB_XKB_MAP_PART_KEY_SYMS | XCB_XKB_MAP_PART_MODIFIER_MAP |
        XCB_XKB_MAP_PART_EXPLICIT_COMPONENTS | XCB_XKB_MAP_PART_KEY_ACTIONS | XCB_XKB_MAP_PART_KEY_BEHAVIORS |
        XCB_XKB_MAP_PART_VIRTUAL_MODS | XCB_XKB_MAP_PART_VIRTUAL_MOD_MAP;
    if (!checked(x, xcb_xkb_select_events_checked(x->c, XCB_XKB_ID_USE_CORE_KBD, events, 0, events,
            parts, parts, NULL))) return false;
    struct xkb_keymap *map = keyboard_map(x);
    if (!map) return false;
    char locale[OS_NAME_MAX];
    if ((os_env_get("LC_ALL", locale, sizeof locale) != OS_OK || !locale[0]) &&
        (os_env_get("LC_CTYPE", locale, sizeof locale) != OS_OK || !locale[0]) &&
        (os_env_get("LANG", locale, sizeof locale) != OS_OK || !locale[0])) memcpy(locale, "C", 2);
    struct xkb_compose_table *table = xkb_compose_table_new_from_locale(x->xkb, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (x11_input_init(&x->input, map, table) != 0) {
        xkb_keymap_unref(map);
        return false;
    }
    enum { DETECTABLE = XCB_XKB_PER_CLIENT_FLAG_DETECTABLE_AUTO_REPEAT };
    xcb_xkb_per_client_flags_reply_t *flags = xcb_xkb_per_client_flags_reply(x->c,
        xcb_xkb_per_client_flags(x->c, XCB_XKB_ID_USE_CORE_KBD, DETECTABLE, DETECTABLE, 0, 0, 0), NULL);
    bool ok = flags && (flags->value & DETECTABLE);
    free(flags);
    return ok;
}

/* xcb-xinput has no development library here, so XI2 requests are sent as raw
 * bytes. The first two iovecs belong to xcb_send_request. */
static unsigned xi_send(xcb_connection_t *c, uint8_t *bytes, size_t len, bool reply)
{
    struct iovec v[3] = {{0}, {0}, {bytes, len}};
    xcb_protocol_request_t request = {1, NULL, bytes[0], reply ? 0 : 1};
    return xcb_send_request(c, XCB_REQUEST_RAW | XCB_REQUEST_CHECKED, v + 2, &request);
}

static void xi_devices(x11_window *x, uint8_t *reply)
{
    if (!reply) return;
    uint32_t len;
    memcpy(&len, reply + 4, sizeof len);
    (void)x11_xi2_parse_query_device(&x->xi, reply, 32u + (size_t)len * 4u);
    free(reply);
}

/* Scroll totals ran on while the pointer was elsewhere. Forget them and ask
 * for the present ones. The owner does not wait for the answer. */
static bool xi_enter(x11_window *x)
{
    x11_xi2_enter(&x->xi);
    if (!x->xi.active) return true;
    if (x->xi_query) xcb_discard_reply(x->c, x->xi_query);
    uint8_t bytes[8];
    size_t n = x11_xi2_build_query_device(x->xi.opcode, bytes, 1); /* P: XIAllMasterDevices */
    x->xi_query = xi_send(x->c, bytes, n, true);
    return xcb_flush(x->c) > 0;
}

/* The answer holds from its place in the stream. A packet the server sent
 * before it carries an older total and must not be compared with it. A packet
 * sent after it proves that it has arrived. */
static void xi_answer(x11_window *x, uint32_t sequence)
{
    if (!x->xi_query || (int32_t)(sequence - x->xi_query) < 0) return;
    void *reply = NULL;
    xcb_generic_error_t *error = NULL;
    if (!xcb_poll_for_reply(x->c, x->xi_query, &reply, &error)) return;
    x->xi_query = 0;
    xi_devices(x, reply);
    free(error);
}

static void xi_setup(x11_window *x)
{
    static const char name[] = "XInputExtension";
    xcb_query_extension_reply_t *ext = xcb_query_extension_reply(x->c,
        xcb_query_extension(x->c, sizeof name - 1, name), NULL);
    if (ext && ext->present) x->xi.opcode = ext->major_opcode;
    free(ext);
    if (!x->xi.opcode) return;
    uint8_t bytes[20];
    size_t n = x11_xi2_build_query_version(x->xi.opcode, bytes, XI2_MIN_MAJOR, XI2_MIN_MINOR);
    uint8_t *reply = xcb_wait_for_reply(x->c, xi_send(x->c, bytes, n, true), NULL);
    uint16_t major = 0, minor = 0;
    if (reply) {
        memcpy(&major, reply + 8, 2);
        memcpy(&minor, reply + 10, 2);
    }
    free(reply);
    if (major < XI2_MIN_MAJOR || (major == XI2_MIN_MAJOR && minor < XI2_MIN_MINOR)) return;
    n = x11_xi2_build_query_device(x->xi.opcode, bytes, 0);
    xi_devices(x, xcb_wait_for_reply(x->c, xi_send(x->c, bytes, n, true), NULL));
    n = x11_xi2_build_select_events(x->xi.opcode, bytes, x->window);
    xcb_generic_error_t *error = xcb_request_check(x->c, (xcb_void_cookie_t){xi_send(x->c, bytes, n, false)});
    x->xi.active = !error && !xcb_connection_has_error(x->c);
    free(error);
}

static void cursor_setup(x11_window *x)
{
    char home[OS_PATH_MAX] = "", theme_env[OS_NAME_MAX] = "", size_env[OS_NAME_MAX] = "", theme[OS_NAME_MAX];
    if (os_env_get("HOME", home, sizeof home) != OS_OK) home[0] = 0;
    if (os_env_get("XCURSOR_THEME", theme_env, sizeof theme_env) != OS_OK) theme_env[0] = 0;
    if (os_env_get("XCURSOR_SIZE", size_env, sizeof size_env) != OS_OK) size_env[0] = 0;
    xcb_get_property_reply_t *r = x11_resources(x->c, x->screen.root, x->display.resources);
    uint32_t size;
    x11_xcursor_settings(r ? xcb_get_property_value(r) : NULL, r ? (size_t)xcb_get_property_value_length(r) : 0,
        theme_env, size_env, theme, sizeof theme, &size);
    free(r);
    const char *names[][2] = {{"left_ptr", "default"}, {"xterm", "text"}};
    for (unsigned i = 0; i < 2; i++) {
        for (unsigned alias = 0; alias < 2 && !x->cursors[i]; alias++) {
            xcursor_image image;
            base_arena storage;
            if (x11_xcursor_load(home, theme, names[i][alias], size, &image, &storage)) {
                x->cursors[i] = x11_xcursor_upload(x->c, x->screen.root, &image);
                base_arena_free(&storage);
            }
        }
    }
    if (!x->cursors[0] || !x->cursors[1]) {
        /* P: standard X cursorfont glyph pairs (shape, mask). */
        const uint16_t glyphs[] = {68, 152}; /* XC_left_ptr, XC_xterm */
        xcb_font_t font = xcb_generate_id(x->c);
        if (checked(x, xcb_open_font_checked(x->c, font, 6, "cursor"))) {
            for (unsigned i = 0; i < 2; i++) if (!x->cursors[i]) {
                xcb_cursor_t cursor = xcb_generate_id(x->c);
                if (checked(x, xcb_create_glyph_cursor_checked(x->c, cursor, font, font,
                        glyphs[i], (uint16_t)(glyphs[i] + 1), 0, 0, 0, UINT16_MAX, UINT16_MAX, UINT16_MAX)))
                    x->cursors[i] = cursor;
            }
            xcb_close_font(x->c, font);
        }
    }
    if (x->cursors[0] && x->cursors[1])
        xcb_change_window_attributes(x->c, x->window, XCB_CW_CURSOR, &x->cursors[0]);
}

static void display_setup(x11_window *x)
{
    x11_display *d = &x->display;
    d->resources = XCB_ATOM_RESOURCE_MANAGER;
    d->desktop = atom(x->c, "_NET_CURRENT_DESKTOP");
    d->workarea = atom(x->c, "_NET_WORKAREA");
    static const char xwayland[] = "XWAYLAND";
    xcb_query_extension_reply_t *wl = xcb_query_extension_reply(x->c,
        xcb_query_extension(x->c, sizeof xwayland - 1, xwayland), NULL);
    d->xwayland = wl && wl->present;
    free(wl);
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(x->c, &xcb_randr_id);
    if (ext && ext->present) {
        xcb_randr_query_version_reply_t *version = xcb_randr_query_version_reply(x->c,
            xcb_randr_query_version(x->c, 1, 3), NULL);
        /* RandR 1.3 adds GetScreenResourcesCurrent and GetOutputPrimary. */
        if (version && (version->major_version > 1 || (version->major_version == 1 && version->minor_version >= 3))) {
            d->randr = true;
            d->randr_event = ext->first_event;
            xcb_randr_select_input(x->c, x->screen.root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE |
                XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE | XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);
        }
        free(version);
    }
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(x->c, x->screen.root, XCB_CW_EVENT_MASK, &mask);
    x11_display_probe(d, x->c, &x->screen, &x->surface);
}

static void visual(xcb_connection_t *c, xcb_screen_t *screen, plat_native_target *target)
{
    target->u.x11.visual = screen->root_visual;
    target->u.x11.depth = screen->root_depth;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &xcb_render_id);
    if (!ext || !ext->present) return;
    xcb_render_query_pict_formats_reply_t *r = xcb_render_query_pict_formats_reply(c,
        xcb_render_query_pict_formats(c), NULL);
    if (!r) return;
    xcb_render_pictformat_t argb = x11_xcursor_argb_format(r);
    xcb_render_pictscreen_iterator_t screens = xcb_render_query_pict_formats_screens_iterator(r);
    for (int i = 0; i < target->u.x11.screen && screens.rem; i++) xcb_render_pictscreen_next(&screens);
    if (argb && screens.rem) {
        for (xcb_render_pictdepth_iterator_t d = xcb_render_pictscreen_depths_iterator(screens.data);
             d.rem && !target->u.x11.argb; xcb_render_pictdepth_next(&d)) {
            if (d.data->depth != 32) continue;
            for (xcb_render_pictvisual_iterator_t v = xcb_render_pictdepth_visuals_iterator(d.data);
                 v.rem; xcb_render_pictvisual_next(&v)) {
                if (v.data->format != argb) continue;
                target->u.x11.visual = v.data->visual;
                target->u.x11.depth = 32;
                target->u.x11.argb = true;
                break;
            }
        }
    }
    free(r);
}

static plat_result setup(x11_window *x, const plat_startup *cfg, plat_native_target *target)
{
    x->c = xcb_connect(cfg->display, &target->u.x11.screen);
    int err = xcb_connection_has_error(x->c);
    if (err) return plat_x11_result(PLAT_NO_DISPLAY, err);
    plat_owner_set_socket(x->p, xcb_get_file_descriptor(x->c));
    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(x->c));
    for (int i = 0; i < target->u.x11.screen && screens.rem; i++) xcb_screen_next(&screens);
    if (!screens.rem) return plat_x11_result(PLAT_NO_DISPLAY, XCB_CONN_CLOSED_INVALID_SCREEN);
    x->screen = *screens.data;
    visual(x->c, screens.data, target);
    display_setup(x);
    /* (E) Default window size: a share of the work area, applied independently
     * to each axis the caller left at zero. */
    uint32_t w = cfg->width ? cfg->width : x->surface.work_w_px * 60u / 100u;
    uint32_t h = cfg->height ? cfg->height : x->surface.work_h_px * 70u / 100u;
    if (!w) w = 1;
    if (!h) h = 1;
    if (w > UINT16_MAX || h > UINT16_MAX) return plat_x11_result(PLAT_INVALID, 0);
    x->surface.logical_w = x->surface.pixel_w = w;
    x->surface.logical_h = x->surface.pixel_h = h;
    x->surface.scale120 = 120; /* P: identity, pixels are the logical units on X. */
    x->surface.drawable = PLAT_VISIBLE;
    xcb_colormap_t map = xcb_generate_id(x->c);
    if (!checked(x, xcb_create_colormap_checked(x->c, XCB_COLORMAP_ALLOC_NONE,
            map, x->screen.root, target->u.x11.visual))) goto failed;
    x->window = xcb_generate_id(x->c);
    uint32_t values[] = {0, 0, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY |
        XCB_EVENT_MASK_FOCUS_CHANGE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE |
        XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION |
        XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_KEYMAP_STATE |
        XCB_EVENT_MASK_PROPERTY_CHANGE, map};
    if (!checked(x, xcb_create_window_checked(x->c, target->u.x11.depth, x->window, x->screen.root, 0, 0,
            (uint16_t)w, (uint16_t)h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, target->u.x11.visual,
            XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP, values))) goto failed;
    target->u.x11.window = x->window;
    x->wm_protocols = atom(x->c, "WM_PROTOCOLS");
    x->wm_delete = atom(x->c, "WM_DELETE_WINDOW");
    x->net_active = atom(x->c, "_NET_ACTIVE_WINDOW");
    x->activate_prop = atom(x->c, "_SUBLIMITE_V2_ACTIVATE_TIME");
    x->mark_prop = atom(x->c, "_SUBLIMITE_V2_MARK");
    x->gtk_theme = atom(x->c, "_GTK_THEME_VARIANT");
    x->utf8 = atom(x->c, "UTF8_STRING");
    x->net_name = atom(x->c, "_NET_WM_NAME");
    if (!x->wm_protocols || !x->wm_delete || !x->net_active || !x->activate_prop || !x->mark_prop || !x->gtk_theme ||
        !x->utf8 || !x->net_name)
        goto failed;
    size_t title_len = strlen(cfg->title);
    const size_t overhead = sizeof(xcb_change_property_request_t) + 3u;
    uint64_t max_request = (uint64_t)xcb_get_maximum_request_length(x->c) * 4u;
    if (max_request < overhead || title_len > max_request - overhead || title_len > UINT32_MAX)
        return plat_x11_result(PLAT_CAPACITY, 0);
    xcb_change_property(x->c, XCB_PROP_MODE_REPLACE, x->window, x->net_name, x->utf8, 8, (uint32_t)title_len, cfg->title);
    const char *legacy = !strcmp(cfg->title, "sublimité") ? EDIT_APP_ID : cfg->title;
    xcb_change_property(x->c, XCB_PROP_MODE_REPLACE, x->window, XCB_ATOM_WM_NAME,
                        XCB_ATOM_STRING, 8, (uint32_t)strlen(legacy), legacy);
    static const char cls[] = EDIT_APP_ID "\0" EDIT_APP_ID;
    xcb_change_property(x->c, XCB_PROP_MODE_REPLACE, x->window, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, sizeof cls, cls);
    xcb_change_property(x->c, XCB_PROP_MODE_REPLACE, x->window, x->wm_protocols, XCB_ATOM_ATOM, 32, 1, &x->wm_delete);
    if (!keyboard_setup(x)) goto failed;
    xi_setup(x);
    cursor_setup(x);
    if (xcb_flush(x->c) > 0) return plat_x11_result(PLAT_OK, 0);
failed:
    err = xcb_connection_has_error(x->c);
    return plat_x11_result(PLAT_IO, err ? err : x->native_error);
}

static uint32_t startup_time(const char *id)
{
    const char *last = NULL;
    for (const char *s = strstr(id, "_TIME"); s; s = strstr(s + 1, "_TIME")) last = s;
    if (!last) return 0;
    uint64_t time = 0;
    for (const char *s = last + 5; *s; s++) {
        if (*s < '0' || *s > '9') return 0;
        time = time * 10u + (uint64_t)(*s - '0');
        if (time > UINT32_MAX) return 0;
    }
    return (uint32_t)time;
}

static void send_active(x11_window *x, uint32_t time)
{
    xcb_client_message_event_t m = {.response_type = XCB_CLIENT_MESSAGE, .format = 32,
        .window = x->window, .type = x->net_active, .data.data32 = {1, time}};
    xcb_send_event(x->c, 0, x->screen.root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
                   XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, (const char *)&m);
}

static void blink_arm(x11_window *x, uint64_t now)
{
    x->blink_next = x->blink_ms && x->focused ? now + x->blink_ms * X11_NS_PER_MS : 0;
}

static bool apply_command(x11_window *x, const plat_command *value, uint64_t now)
{
    const plat_window_cmd *cmd = &value->cmd;
    switch (cmd->op) {
    case PLAT_MAP:
        if (!x->mapped) { xcb_map_window(x->c, x->window); x->mapped = true; }
        break;
    case PLAT_ACTIVATE: {
        uint32_t time = startup_time(value->startup_id);
        if (!time) time = x->last_time;
        if (time) send_active(x, time);
        else {
            xcb_change_property(x->c, XCB_PROP_MODE_APPEND, x->window, x->activate_prop, XCB_ATOM_STRING, 8, 0, NULL);
            x->activate_pending = true;
        }
        break;
    }
    case PLAT_THEME:
        if (cmd->u.dark)
            xcb_change_property(x->c, XCB_PROP_MODE_REPLACE, x->window, x->gtk_theme, x->utf8, 8, 4, "dark");
        else xcb_delete_property(x->c, x->window, x->gtk_theme);
        break;
    case PLAT_CURSOR:
        if (cmd->u.cursor != x->cursor && x->cursors[0] && x->cursors[1]) {
            x->cursor = cmd->u.cursor;
            xcb_change_window_attributes(x->c, x->window, XCB_CW_CURSOR, &x->cursors[x->cursor]);
        }
        break;
    case PLAT_BLINK_TIMER:
        x->blink_ms = cmd->u.blink_ms;
        blink_arm(x, now);
        return true;
    case PLAT_KEY_REPEAT:
        x11_repeat_configure(&x->input, cmd->u.repeat.delay_ms, cmd->u.repeat.rate_hz, now);
        return true;
    case PLAT_MARK:
        /* Nothing added to a property, for the notice with the server's time. */
        x->mark = 0;
        x->mark_sent = cmd->u.mark;
        x->mark_request = xcb_change_property(x->c, XCB_PROP_MODE_APPEND, x->window, x->mark_prop,
                                              XCB_ATOM_STRING, 8, 0, NULL).sequence;
        break;
    case PLAT_TITLE:
        xcb_change_property(x->c, XCB_PROP_MODE_REPLACE, x->window, x->net_name, x->utf8, 8,
                            (uint32_t)strlen(value->token), value->token);
        xcb_change_property(x->c, XCB_PROP_MODE_REPLACE, x->window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                            (uint32_t)strlen(value->token), value->token);
        break;
    }
    return xcb_flush(x->c) > 0;
}

static bool command(x11_window *x, const plat_command *value)
{
    bool ok = apply_command(x, value, os_now_ns());
    if (value->cmd.op != PLAT_ACTIVATE || !x->activate_pending)
        plat_owner_command_done(x->p, value->cmd.op);
    return ok;
}

static void surface_update(x11_window *x, plat_surface s, uint64_t now)
{
    plat_surface *old = &x->surface;
    if (s.pixel_w == old->pixel_w && s.pixel_h == old->pixel_h && s.dpi == old->dpi &&
        s.work_w_px == old->work_w_px && s.work_h_px == old->work_h_px &&
        s.max_w_px == old->max_w_px && s.max_h_px == old->max_h_px &&
        s.refresh_ns == old->refresh_ns && s.drawable == old->drawable) return;
    *old = s;
    plat_owner_event(x->p, (plat_event){.kind = PLAT_EV_SURFACE, .t0_ns = now, .u.surface = s});
}

static void display_changed(x11_window *x, uint64_t now)
{
    plat_surface s = x->surface;
    x11_display_probe(&x->display, x->c, &x->screen, &s);
    if (xcb_connection_has_error(x->c)) return;
    /* Report the full value observed now, even when the server already returned
     * to the previous one. */
    x->surface = s;
    plat_owner_event(x->p, (plat_event){.kind = PLAT_EV_SURFACE, .t0_ns = now, .u.surface = s});
}

static bool keyboard_event(x11_window *x, const xcb_generic_event_t *event, uint64_t now)
{
    const uint8_t *wire = (const uint8_t *)event;
    uint8_t type = wire[1];
    /* XKB may report one core mapping request for the master and every
     * attached slave. Translate against the core device's map. */
    if (wire[8] != x->xkb_device) {
        if (type != XCB_XKB_NEW_KEYBOARD_NOTIFY || wire[9] != x->xkb_device) return true;
        int32_t device = xkb_x11_get_core_keyboard_device_id(x->c);
        if (device < 0) return false;
        x->xkb_device = device;
    }
    if (type == XCB_XKB_STATE_NOTIFY) {
        const xcb_xkb_state_notify_event_t *s = (const xcb_xkb_state_notify_event_t *)event;
        (void)x11_mods_from_state(&x->input, (uint32_t)s->mods | ((uint32_t)(s->group & 3u) << 13));
    } else if (type == XCB_XKB_NEW_KEYBOARD_NOTIFY || type == XCB_XKB_MAP_NOTIFY) {
        struct xkb_keymap *map = keyboard_map(x);
        if (!map || x11_input_set_keymap(&x->input, map) != 0) {
            if (map) xkb_keymap_unref(map);
            return false;
        }
        plat_owner_event(x->p, (plat_event){.kind = PLAT_EV_KEYMAP, .t0_ns = now});
    }
    return true;
}

static bool dispatch(x11_window *x, const xcb_generic_event_t *event)
{
    uint64_t now = os_now_ns();
    uint8_t type = event->response_type & 0x7fu;
    if (type == x->xkb_event) return keyboard_event(x, event, now);
    if (x->display.randr && type == x->display.randr_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
        const xcb_randr_screen_change_notify_event_t *e = (const xcb_randr_screen_change_notify_event_t *)event;
        x->screen.width_in_pixels = e->width;
        x->screen.height_in_pixels = e->height;
        x->screen.width_in_millimeters = e->mwidth;
        x->screen.height_in_millimeters = e->mheight;
        display_changed(x, now);
        return true;
    }
    if (x->display.randr && type == x->display.randr_event + XCB_RANDR_NOTIFY) {
        display_changed(x, now);
        return true;
    }
    plat_event out = {.t0_ns = now};
    switch (type) {
    case XCB_EXPOSE: {
        const xcb_expose_event_t *e = (const xcb_expose_event_t *)event;
        if (e->window != x->window || e->count) return true;
        out.kind = PLAT_EV_EXPOSE;
        break;
    }
    case XCB_CONFIGURE_NOTIFY: {
        const xcb_configure_notify_event_t *e = (const xcb_configure_notify_event_t *)event;
        if (e->window != x->window) return true;
        plat_surface s = x->surface;
        s.pixel_w = s.logical_w = e->width;
        s.pixel_h = s.logical_h = e->height;
        surface_update(x, s, now);
        return true;
    }
    case XCB_MAP_NOTIFY: case XCB_UNMAP_NOTIFY: {
        const xcb_map_notify_event_t *e = (const xcb_map_notify_event_t *)event;
        if (e->window != x->window) return true;
        plat_surface s = x->surface;
        s.drawable = type == XCB_MAP_NOTIFY ? PLAT_VISIBLE : PLAT_SUSPENDED;
        surface_update(x, s, now);
        return true;
    }
    case XCB_FOCUS_IN: case XCB_FOCUS_OUT: {
        const xcb_focus_in_event_t *e = (const xcb_focus_in_event_t *)event;
        if (e->event != x->window) return true;
        /* The server sends KeymapNotify directly after every FocusIn. */
        x->ungrab_keymap = type == XCB_FOCUS_IN && e->mode == XCB_NOTIFY_MODE_UNGRAB;
        if (type == XCB_FOCUS_OUT && e->mode == XCB_NOTIFY_MODE_GRAB) x11_input_grab(&x->input);
        if (type == XCB_FOCUS_IN) x11_input_arrived(&x->input);
        if (!x11_focus_relevant(e->mode, e->detail)) return true;
        x11_input_focus_reset(&x->input);
        x->focused = type == XCB_FOCUS_IN;
        blink_arm(x, now);
        out.kind = PLAT_EV_FOCUS;
        out.u.focused = x->focused;
        break;
    }
    case XCB_KEYMAP_NOTIFY: {
        const xcb_keymap_notify_event_t *e = (const xcb_keymap_notify_event_t *)event;
        x11_input_listed(&x->input, e->keys);
        if (x->ungrab_keymap) x11_input_ungrab(&x->input, e->keys);
        x->ungrab_keymap = false;
        return true;
    }
    case XCB_CLIENT_MESSAGE: {
        const xcb_client_message_event_t *m = (const xcb_client_message_event_t *)event;
        if (m->window != x->window || m->format != 32 || m->type != x->wm_protocols ||
            m->data.data32[0] != x->wm_delete) return true;
        out.kind = PLAT_EV_CLOSE;
        break;
    }
    case XCB_KEY_PRESS: case XCB_KEY_RELEASE: {
        const xcb_key_press_event_t *e = (const xcb_key_press_event_t *)event;
        if (e->event != x->window) return true;
        if (e->time) x->last_time = e->time;
        if (!x11_input_key(&x->input, e, type == XCB_KEY_PRESS, now, &out)) return true;
        /* The time is that of the press, also when a grab held the event back. The
         * same millisecond may be before the mark, and 0 is no time. The clock wraps. */
        if (type == XCB_KEY_PRESS && e->time && (int32_t)(e->time - x->mark_time) > 0) out.u.key.mark = x->mark;
        break;
    }
    case XCB_BUTTON_PRESS: case XCB_BUTTON_RELEASE: {
        const xcb_button_press_event_t *e = (const xcb_button_press_event_t *)event;
        if (e->event != x->window || (x->xi.active && !(event->response_type & 0x80u))) return true;
        if (e->time) x->last_time = e->time;
        if (!x11_input_button(&x->input, e, type == XCB_BUTTON_PRESS, now, &out)) return true;
        break;
    }
    case XCB_ENTER_NOTIFY: {
        const xcb_enter_notify_event_t *e = (const xcb_enter_notify_event_t *)event;
        x->ungrab_keymap = false; /* Enter also generates its own KeymapNotify. */
        if (e->event == x->window) x11_input_arrived(&x->input); /* the keyboard may follow the pointer */
        /* Every mode: a pointer grab takes the wheel away without a move. */
        return e->event != x->window || xi_enter(x);
    }
    case XCB_LEAVE_NOTIFY: {
        const xcb_leave_notify_event_t *e = (const xcb_leave_notify_event_t *)event;
        if (e->event != x->window) return true;
        out.kind = PLAT_EV_LEAVE;
        out.u.pointer = (plat_pointer){.x_px = e->event_x, .y_px = e->event_y,
            .buttons = x11_input_buttons(&x->input, e->state), .mods = x11_mods_from_state(&x->input, e->state)};
        out.t0_ns = x11_clock_map(&x->input.clock, e->time, now);
        break;
    }
    case XCB_MOTION_NOTIFY: {
        const xcb_motion_notify_event_t *e = (const xcb_motion_notify_event_t *)event;
        if (e->event != x->window || (x->xi.active && !(event->response_type & 0x80u))) return true;
        if (e->time) x->last_time = e->time;
        out.kind = PLAT_EV_MOTION;
        out.u.pointer = (plat_pointer){.x_px = e->event_x, .y_px = e->event_y,
            .buttons = x11_input_buttons(&x->input, e->state), .mods = x11_mods_from_state(&x->input, e->state)};
        out.t0_ns = x11_clock_map(&x->input.clock, e->time, now);
        break;
    }
    case XCB_GE_GENERIC: {
        const xcb_ge_generic_event_t *e = (const xcb_ge_generic_event_t *)event;
        xi2_result r;
        xi_answer(x, e->full_sequence);
        if (x->xi.active && e->extension == x->xi.opcode &&
            x11_xi2_decode(&x->xi, (const uint8_t *)event, 36u + (size_t)e->length * 4u, true, &r)) {
            if (!r.device_changed && r.time_ms) x->last_time = r.time_ms;
            plat_event events[2];
            int count = x11_xi2_events(&x->input, &r, now, events);
            for (int i = 0; i < count; i++) plat_owner_event(x->p, events[i]);
        }
        return true;
    }
    case XCB_PROPERTY_NOTIFY: {
        const xcb_property_notify_event_t *e = (const xcb_property_notify_event_t *)event;
        if (e->window == x->window && x->activate_pending && e->atom == x->activate_prop) {
            send_active(x, e->time);
            x->activate_pending = false;
            bool ok = xcb_flush(x->c) > 0;
            plat_owner_command_done(x->p, PLAT_ACTIVATE);
            return ok;
        }
        if (e->window == x->window && e->atom == x->mark_prop && x->mark_sent &&
            (int32_t)(event->full_sequence - x->mark_request) >= 0) {   /* not the notice of the mark before */
            x->mark = x->mark_sent;
            x->mark_time = e->time;
            x->mark_sent = 0;
        }
        if (e->window == x->screen.root && (e->atom == x->display.resources ||
                e->atom == x->display.desktop || e->atom == x->display.workarea)) display_changed(x, now);
        return true;
    }
    case XCB_DESTROY_NOTIFY: {
        const xcb_destroy_notify_event_t *e = (const xcb_destroy_notify_event_t *)event;
        if (e->window != x->window) return true;
        x->native_error = XCB_WINDOW;
        return false;
    }
    default:
        return true;
    }
    plat_owner_event(x->p, out);
    return true;
}

static uint64_t timers(x11_window *x)
{
    uint64_t now = os_now_ns();
    plat_event e;
    if (x->focused && x11_repeat_poll(&x->input, now, &e)) {
        plat_owner_event(x->p, e);
        if (!plat_owner_space(x->p)) return 0;
    }
    if (x->blink_next && now >= x->blink_next) {
        blink_arm(x, now);
        plat_owner_event(x->p, (plat_event){.kind = PLAT_EV_BLINK, .t0_ns = now});
    }
    uint64_t deadline = x->focused ? x11_repeat_deadline(&x->input) : 0;
    if (x->blink_next && (!deadline || deadline > x->blink_next)) deadline = x->blink_next;
    return deadline ? deadline : OS_DEADLINE_NEVER;
}

static bool run(x11_window *x, os_waitset *ws, int fd)
{
    const os_wake *wake = plat_owner_wake(x->p);
    unsigned mask = OS_WAIT_IN;
    while (!plat_owner_stopping(x->p)) {
        os_wake_drain(wake);
        plat_command cmd;
        if (!x->activate_pending && plat_owner_command(x->p, &cmd) && !command(x, &cmd)) return false;
        uint64_t deadline = OS_DEADLINE_NEVER;
        bool space = plat_owner_space(x->p);
        unsigned interest = space ? OS_WAIT_IN : 0;
        if (mask != interest) {
            /* Linux reports HUP/ERR even with a zero interest mask. */
            if (os_waitset_modify(ws, fd, interest, X11_SOCKET) != OS_OK) return false;
            mask = interest;
        }
        if (space) {
            xcb_generic_event_t *e = xcb_poll_for_event(x->c);
            if (e) {
                bool ok = dispatch(x, e);
                free(e);
                if (!ok) return false;
                continue;
            }
            if (xcb_connection_has_error(x->c)) return false;
            deadline = timers(x);
            if (deadline == 0) continue;
        }
        /* Draining the wake above can coalesce multiple accepted commands. */
        if (plat_owner_stopping(x->p)) break;
        if (plat_owner_space(x->p) != space) continue;
        if (!x->activate_pending && plat_owner_command(x->p, &cmd)) {
            if (!command(x, &cmd)) return false;
            continue;
        }
        os_wait_event ev[2];
        size_t n;
        if (os_waitset_wait(ws, deadline, ev, 2, &n) != OS_OK) return false;
        for (size_t i = 0; i < n; i++)
            if (ev[i].tag == X11_SOCKET && (ev[i].events & (OS_WAIT_HUP | OS_WAIT_ERR))) return false;
    }
    return true;
}

static void x11_owner(plat *p, const plat_startup *cfg)
{
    x11_window x = {.p = p};
    plat_native_target target = {.backend = PLAT_X11, .u.x11.display_name = cfg->display};
    os_waitset ws = OS_WAITSET_INIT;
    const os_wake *wake = plat_owner_wake(p);
    plat_result result = setup(&x, cfg, &target);
    int fd = -1;
    if (result.code == PLAT_OK) {
        fd = xcb_get_file_descriptor(x.c);
        if (os_waitset_init(&ws) != OS_OK || os_waitset_add(&ws, os_wake_fd(wake), OS_WAIT_IN, X11_WAKE) != OS_OK ||
            os_waitset_add(&ws, fd, OS_WAIT_IN, X11_SOCKET) != OS_OK) result = plat_x11_result(PLAT_IO, 0);
    }
    if (result.code == PLAT_OK)
        plat_owner_event(p, (plat_event){.kind = PLAT_EV_SURFACE, .t0_ns = os_now_ns(), .u.surface = x.surface});
    plat_owner_started(p, result, &target);
    if (result.code == PLAT_OK) {
        if (!run(&x, &ws, fd)) {
            int error = xcb_connection_has_error(x.c);
            if (!error) error = x.native_error ? x.native_error : XCB_CONN_ERROR;
            plat_owner_event(p, (plat_event){.kind = PLAT_EV_LOST, .t0_ns = os_now_ns(),
                .u.loss = plat_x11_result(PLAT_IO, error)});
        }
    }
    /* The owner has left native I/O. It wins the disconnect state before
     * waiting on any leases that still need the healthy window. */
    if (x.c) plat_owner_disconnect(p);
    if (result.code == PLAT_OK) {
        os_waitset_remove(&ws, fd);
        for (;;) {
            os_wake_drain(wake);
            if (!plat_owner_leased(p)) break;
            os_wait_event ev;
            size_t n;
            if (os_waitset_wait(&ws, OS_DEADLINE_NEVER, &ev, 1, &n) != OS_OK)
                os_sleep_ns(X11_NS_PER_MS); /* P: waitset clock granularity on the error path. */
        }
    }
    os_waitset_close(&ws);
    x11_input_destroy(&x.input);
    if (x.xkb) xkb_context_unref(x.xkb);
    if (x.c) xcb_disconnect(x.c);
}

plat_result x11_open(plat **out, const plat_config *cfg, const char *display)
{
    if (cfg->initial_w_px > UINT16_MAX || cfg->initial_h_px > UINT16_MAX)
        return plat_x11_result(PLAT_INVALID, 0);
    plat_startup startup = {display, cfg->title ? cfg->title : "sublimité",
        cfg->initial_w_px, cfg->initial_h_px};
    return plat_start(out, &startup, x11_owner);
}
