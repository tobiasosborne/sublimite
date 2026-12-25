#ifndef PLAT_FIXTURE_H
#define PLAT_FIXTURE_H

#include "x11_xvfb.h"
#include "plat/plat_native.h"
#include <stdatomic.h>
#include <string.h>
#include <xcb/xcb.h>

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
enum { F_CREDITS = 256 }; /* G: signed ordinary FIFO size. */
#define F_LIMIT (UINT64_C(5) * 1000000000) /* G: signed peer deadline as fixture watchdog. */
static xcb_connection_t *f_x;
static xcb_window_t f_root, f_window;
static _Atomic bool f_full;
static _Atomic bool f_hold;

os_err __real_os_waitset_modify(os_waitset *, int, unsigned, uint64_t);
os_err __wrap_os_waitset_modify(os_waitset *, int, unsigned, uint64_t);
os_err __wrap_os_waitset_modify(os_waitset *ws, int fd, unsigned mask, uint64_t tag)
{
    os_err r = __real_os_waitset_modify(ws, fd, mask, tag);
    if (r == OS_OK) {
        atomic_store(&f_full, !mask);
        /* The global base guard is valid only when the owner is idle. */
        while (!mask && atomic_load(&f_hold)) os_sleep_ns(UINT64_C(1000000));
    }
    return r;
}

static inline void f_init(void)
{
    REQUIRE(atexit(xvfb_stop) == 0);
    REQUIRE(xvfb_start());
    atomic_store(&f_full, false);
    f_x = xcb_connect(xvfb_display, NULL);
    REQUIRE(!xcb_connection_has_error(f_x));
    f_root = xcb_setup_roots_iterator(xcb_get_setup(f_x)).data->root;
}

static inline void f_fini(void)
{
    xcb_disconnect(f_x);
    xvfb_stop();
}

static inline plat *f_open(void)
{
    plat *p = NULL;
    REQUIRE(plat_open(&p, &(plat_config){.backend = PLAT_X11}).code == PLAT_OK);
    xcb_query_tree_reply_t *r = xcb_query_tree_reply(f_x, xcb_query_tree(f_x, f_root), NULL);
    REQUIRE(r && xcb_query_tree_children_length(r) == 1);
    f_window = *xcb_query_tree_children(r);
    free(r);
    return p;
}

static inline void f_wait(int fd, uint64_t deadline)
{
    os_waitset ws = OS_WAITSET_INIT;
    REQUIRE(os_waitset_init(&ws) == OS_OK);
    REQUIRE(os_waitset_add(&ws, fd, OS_WAIT_IN, 1) == OS_OK);
    os_wait_event ev;
    size_t n = 0;
    REQUIRE(os_waitset_wait(&ws, deadline, &ev, 1, &n) == OS_OK && n == 1);
    os_waitset_close(&ws);
}

static inline plat_event f_next(plat *p)
{
    uint64_t end = os_now_ns() + F_LIMIT;
    plat_event e;
    for (;;) {
        plat_result r = plat_poll(p, &e);
        if (r.code == PLAT_OK) return e;
        REQUIRE(r.code == PLAT_EMPTY && os_now_ns() < end);
        f_wait(plat_ready_fd(p, PLAT_ORDERED_READY), end);
    }
}

static inline plat_event f_find(plat *p, plat_event_kind kind)
{
    uint64_t end = os_now_ns() + F_LIMIT;
    do {
        plat_event e = f_next(p);
        if (e.kind == kind) return e;
    } while (os_now_ns() < end);
    REQUIRE(false);
    return (plat_event){0};
}

static inline bool f_quiet(plat *p)
{
    /* E: one 10 Hz pressure-fixture period plus scheduling margin. */
    os_waitset ws = OS_WAITSET_INIT;
    REQUIRE(os_waitset_init(&ws) == OS_OK);
    REQUIRE(os_waitset_add(&ws, plat_ready_fd(p, PLAT_ORDERED_READY), OS_WAIT_IN, 1) == OS_OK);
    os_wait_event ev;
    size_t n;
    REQUIRE(os_waitset_wait(&ws, os_now_ns() + UINT64_C(150000000), &ev, 1, &n) == OS_OK);
    os_waitset_close(&ws);
    plat_event e;
    return plat_poll(p, &e).code == PLAT_EMPTY;
}

static inline void f_close(plat **p)
{
    uint64_t end = os_now_ns() + F_LIMIT;
    for (;;) {
        plat_result r = plat_close(p);
        if (r.code == PLAT_OK) break;
        REQUIRE(r.code == PLAT_BUSY && *p && os_now_ns() < end);
        f_wait(plat_ready_fd(*p, PLAT_REPLY_READY), end);
    }
    REQUIRE(!*p);
}

static inline void f_sync(void)
{
    xcb_get_input_focus_reply_t *r = xcb_get_input_focus_reply(f_x, xcb_get_input_focus(f_x), NULL);
    REQUIRE(r);
    free(r);
}

static inline xcb_atom_t f_atom(const char *s)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(f_x,
        xcb_intern_atom(f_x, 0, (uint16_t)strlen(s), s), NULL);
    REQUIRE(r && r->atom);
    xcb_atom_t atom = r->atom;
    free(r);
    return atom;
}

static inline void f_send(const void *ev, size_t size)
{
    char wire[32] = {0}; /* P: core SendEvent carries exactly 32 bytes. */
    REQUIRE(size <= sizeof wire);
    memcpy(wire, ev, size);
    xcb_send_event(f_x, 0, f_window, 0, wire);
    REQUIRE(xcb_flush(f_x) > 0);
}

static inline void f_key(uint8_t code, bool down, uint16_t mods)
{
    xcb_key_press_event_t e = {.response_type = down ? XCB_KEY_PRESS : XCB_KEY_RELEASE,
        .detail = code, .root = f_root, .event = f_window, .state = mods, .same_screen = 1};
    f_send(&e, sizeof e);
}

static inline void f_focus(bool focus)
{
    xcb_focus_in_event_t e = {.response_type = focus ? XCB_FOCUS_IN : XCB_FOCUS_OUT,
        .event = f_window, .detail = XCB_NOTIFY_DETAIL_NONLINEAR, .mode = XCB_NOTIFY_MODE_NORMAL};
    f_send(&e, sizeof e);
}

static inline void f_button(uint8_t button, bool down, int16_t px, int16_t py, uint16_t mods)
{
    xcb_button_press_event_t e = {.response_type = down ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE,
        .detail = button, .root = f_root, .event = f_window, .state = mods,
        .event_x = px, .event_y = py, .same_screen = 1};
    f_send(&e, sizeof e);
}

static inline void f_leave(void)
{
    xcb_leave_notify_event_t e = {.response_type = XCB_LEAVE_NOTIFY, .event = f_window, .event_x = -1};
    f_send(&e, sizeof e);
}

static inline void f_fill(void)
{
    for (unsigned i = 0; i < F_CREDITS; i++)
        f_button(8, (i & 1u) == 0, (int16_t)i, 0, 0);
    f_sync();
}

static inline void f_owner_idle(void)
{
    uint64_t end = os_now_ns() + F_LIMIT;
    while (!atomic_load(&f_full)) {
        REQUIRE(os_now_ns() < end);
        os_sleep_ns(UINT64_C(1000000)); /* P: 1 ms waitset granularity. */
    }
}

static inline void f_map_change(void)
{
    xcb_keysym_t key[] = {'z', 'Z'};
    xcb_generic_error_t *e = xcb_request_check(f_x,
        xcb_change_keyboard_mapping_checked(f_x, 1, 38, 2, key));
    REQUIRE(!e);
}

static inline void f_resize(uint32_t w, uint32_t h)
{
    xcb_configure_window(f_x, f_window, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, (uint32_t[]){w, h});
    f_sync();
}

static inline void f_resources(const char *value)
{
    xcb_change_property(f_x, XCB_PROP_MODE_REPLACE, f_root, XCB_ATOM_RESOURCE_MANAGER,
                        XCB_ATOM_STRING, 8, (uint32_t)strlen(value), value);
    f_sync();
}

static inline void f_close_message(void)
{
    xcb_client_message_event_t m = {.response_type = XCB_CLIENT_MESSAGE, .format = 32,
        .window = f_window, .type = f_atom("WM_PROTOCOLS"), .data.data32 = {f_atom("WM_DELETE_WINDOW")}};
    f_send(&m, sizeof m);
}

static inline void f_watch_active(void)
{
    uint32_t events = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_change_window_attributes(f_x, f_root, XCB_CW_EVENT_MASK, &events);
    f_sync();
}

static inline void f_active(uint32_t time)
{
    uint64_t end = os_now_ns() + F_LIMIT;
    xcb_atom_t active = f_atom("_NET_ACTIVE_WINDOW");
    while (os_now_ns() < end) {
        xcb_generic_event_t *e = xcb_poll_for_event(f_x);
        if (!e) { f_wait(xcb_get_file_descriptor(f_x), end); continue; }
        if ((e->response_type & 0x7fu) == XCB_CLIENT_MESSAGE) {
            const xcb_client_message_event_t *m = (const xcb_client_message_event_t *)e;
            REQUIRE(m->type == active && m->window == f_window && m->data.data32[0] == 1);
            REQUIRE(time ? m->data.data32[1] == time : m->data.data32[1] != 0);
            free(e);
            return;
        }
        free(e);
    }
    REQUIRE(false);
}

static inline void f_theme(void)
{
    xcb_atom_t prop = f_atom("_GTK_THEME_VARIANT");
    uint64_t end = os_now_ns() + F_LIMIT;
    while (os_now_ns() < end) {
        xcb_get_property_reply_t *r = xcb_get_property_reply(f_x,
            xcb_get_property(f_x, 0, f_window, prop, XCB_ATOM_ANY, 0, 1), NULL);
        REQUIRE(r);
        bool dark = xcb_get_property_value_length(r) == 4 && !memcmp(xcb_get_property_value(r), "dark", 4);
        free(r);
        if (dark) return;
        os_sleep_ns(UINT64_C(1000000));
    }
    REQUIRE(false);
}
#endif
