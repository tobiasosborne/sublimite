#include "plat_fixture.h"
#include <float.h>
#include <dlfcn.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <stdio.h>

/* G: PE2's one-second absolute X close handoff. */
#define F_CLOSE_NS UINT64_C(1000000000)

static void unsupported(void)
{
    REQUIRE(unsetenv("DISPLAY") == 0 && unsetenv("WAYLAND_SOCKET") == 0 && unsetenv("WAYLAND_DISPLAY") == 0);
    plat *p = NULL;
    plat_config cfg = {.backend = PLAT_WAYLAND};
    REQUIRE(plat_open(&p, &cfg).code == PLAT_UNSUPPORTED && !p);
    cfg.backend = PLAT_AUTO;
    REQUIRE(plat_open(&p, &cfg).code == PLAT_NO_DISPLAY && !p);
    REQUIRE(setenv("WAYLAND_DISPLAY", "v2-test-unsupported", 1) == 0);
    REQUIRE(plat_open(&p, &cfg).code == PLAT_UNSUPPORTED && !p);
    REQUIRE(unsetenv("WAYLAND_DISPLAY") == 0);
    f_init();
    p = f_open();
    uint8_t *bytes = NULL;
    plat_transfer_buf *buf = NULL;
    uint64_t id = 0;
    plat_transfer reply = {0};
    REQUIRE(plat_buf_new(p, 8, &buf, &bytes).code == PLAT_UNSUPPORTED && !buf && !bytes);
    REQUIRE(plat_clip_set(p, PLAT_PRIMARY, &buf, &id).code == PLAT_UNSUPPORTED && !buf && !id);
    REQUIRE(plat_clip_request(p, PLAT_CLIPBOARD, &id).code == PLAT_UNSUPPORTED && !id);
    unsigned char sentinel;
    buf = (plat_transfer_buf *)&sentinel;
    id = 7;
    REQUIRE(plat_clip_set(p, PLAT_CLIPBOARD, &buf, &id).code == PLAT_UNSUPPORTED &&
            buf == (plat_transfer_buf *)&sentinel && id == 7);
    REQUIRE(plat_cancel(p, 1).code == PLAT_UNSUPPORTED);
    REQUIRE(plat_poll_reply(p, &reply).code == PLAT_EMPTY);
    f_close(&p);
    f_fini();
}

static void surface(void)
{
    f_init();
    plat *p = f_open();
    plat_event e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_SURFACE && e.seq == 1);
    plat_surface s = e.u.surface;
    REQUIRE(s.logical_w == 384 && s.pixel_h == 336 && s.scale120 == 120);
    REQUIRE(s.dpi > 118 && s.dpi < 122 && s.work_w_px == 640 && s.max_h_px == 480);
    plat_native_binding *b = NULL;
    REQUIRE(plat_native_bind(p, PLAT_NATIVE_XSHM, s.id, &b).code == PLAT_OK);
    plat_native_target target;
    REQUIRE(plat_native_target_get(b, &target).code == PLAT_OK && target.u.x11.window == f_window);
    REQUIRE(target.backend == PLAT_X11 && !strcmp(target.u.x11.display_name, xvfb_display));
    REQUIRE(target.u.x11.visual != 0 && target.u.x11.screen == 0);
    REQUIRE(plat_native_ready_fd(b) == -1);
    plat_notice notice;
    REQUIRE(plat_native_poll(b, &notice).code == PLAT_UNSUPPORTED);
    REQUIRE(plat_native_arm(b, (plat_frame_key){1, 1}, s.id).code == PLAT_UNSUPPORTED);
    REQUIRE(plat_native_unbind(&b).code == PLAT_OK && !b);

    f_resources("Xft.dpi:\t144\n");
    e = f_find(p, PLAT_EV_SURFACE);
    REQUIRE(e.u.surface.id.serial == s.id.serial + 1 && e.u.surface.dpi == 144);
    REQUIRE(e.u.surface.pixel_w == s.pixel_w && e.u.surface.pixel_h == s.pixel_h);
    REQUIRE(plat_native_bind(p, PLAT_NATIVE_GL33, s.id, &b).code == PLAT_STALE);
    f_resources("Xft.dpi: 144\n");
    f_button(1, true, -2, -3, 0);
    e = f_find(p, PLAT_EV_BUTTON);
    REQUIRE(e.geometry.serial == s.id.serial + 2 && e.u.pointer.x_px == -2 && e.u.pointer.y_px == -3);
    f_resize(400, 300);
    f_resize(401, 301);
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_SURFACE && e.u.surface.pixel_w == 400 && e.u.surface.pixel_h == 300 &&
            e.geometry.serial == s.id.serial + 3);
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_SURFACE && e.u.surface.pixel_w == 401 && e.geometry.serial == s.id.serial + 4);
    REQUIRE(plat_em_px(12, 144, 99) == 24);
    REQUIRE(plat_em_px(0.01, 96, 99) == 1 && plat_em_px(DBL_MAX, DBL_MAX, 99) == 99);
    REQUIRE(plat_em_px(-1, 96, 99) == 0 && plat_em_px(12, 96, 0) == 0);
    REQUIRE(plat_native_bind(p, PLAT_NATIVE_GL33, e.geometry, &b).code == PLAT_OK);
    uint64_t start = os_now_ns();
    f_now_override = start;
    REQUIRE(plat_close(&p).code == PLAT_BUSY && p);
    f_now_override = 0;
    while (!atomic_load(&f_owner_detached)) {
        REQUIRE(os_now_ns() < start + F_LIMIT);
        os_sleep_ns(UINT64_C(1000000));
    }
    /* An orderly owner already waiting for presentation retirement keeps
     * the healthy window alive, including at the X socket deadline. */
    f_now_override = start + F_CLOSE_NS;
    REQUIRE(plat_close(&p).code == PLAT_BUSY && p && atomic_load(&f_abort_calls) == 0);
    f_now_override = 0;
    xcb_get_geometry_reply_t *r = xcb_get_geometry_reply(f_x, xcb_get_geometry(f_x, target.u.x11.window), NULL);
    REQUIRE(r && r->width == 401 && r->depth == target.u.x11.depth);
    free(r);
    REQUIRE(plat_native_unbind(&b).code == PLAT_OK);
    f_close(&p);
    f_fini();
}

static void pressure(void)
{
    f_init();
    plat *p = f_open();
    f_focus(true);
    (void)f_find(p, PLAT_EV_FOCUS);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_KEY_REPEAT, .u.repeat = {1, 10}}).code == PLAT_OK);
    f_fill();
    f_owner_idle(1);
    f_key(38, true, XCB_MOD_MASK_SHIFT);
    f_sync();
    /* The FIFO still holds its last credit. Drain two slots so down and one
     * due local repeat can be admitted before the ordered physical transitions. */
    uint64_t seq = f_next(p).seq;
    REQUIRE(f_next(p).seq == ++seq);
    f_owner_idle(2);
    f_map_change();
    f_focus(false);
    f_key(38, false, 0);
    f_resize(410, 311);
    f_close_message();
    f_close_message();
    for (unsigned i = 2; i < F_CREDITS; i++) {
        plat_event e = f_next(p);
        REQUIRE(e.seq == ++seq && e.kind == PLAT_EV_BUTTON);
    }
    plat_event e = f_next(p);
    REQUIRE(e.seq == ++seq && e.kind == PLAT_EV_KEY && e.u.key.action == PLAT_PRESS);
    REQUIRE(e.u.key.code == 38 && e.u.key.keysym == 'A' && e.u.key.mods == PLAT_MOD_SHIFT);
    REQUIRE(e.u.key.text == PLAT_TEXT_INLINE && e.u.key.len == 1 && e.u.key.utf8[0] == 'A' && e.t0_ns);
    e = f_next(p);
    REQUIRE(e.seq == ++seq && e.kind == PLAT_EV_KEY && e.u.key.action == PLAT_REPEAT && e.u.key.utf8[0] == 'A');
    e = f_next(p);
    REQUIRE(e.seq == ++seq && e.kind == PLAT_EV_KEYMAP);
    e = f_next(p);
    REQUIRE(e.seq == ++seq && e.kind == PLAT_EV_FOCUS && !e.u.focused);
    e = f_next(p);
    REQUIRE(e.seq == ++seq && e.kind == PLAT_EV_KEY && e.u.key.action == PLAT_RELEASE &&
            e.u.key.text == PLAT_TEXT_NONE && e.u.key.len == 0);
    e = f_next(p);
    REQUIRE(e.seq == ++seq && e.kind == PLAT_EV_SURFACE && e.u.surface.pixel_w == 410);
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_CLOSE && e.seq == ++seq);
    f_sync();
    REQUIRE(f_quiet(p));
    f_close(&p);
    f_fini();
}

static void pointer_activation(void)
{
    f_init();
    plat *p = f_open();
    (void)f_next(p);
    f_button(8, true, 12, 13, XCB_MOD_MASK_CONTROL);
    f_leave();
    plat_event e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_BUTTON && e.u.pointer.button == 8 && e.u.pointer.buttons == 128 &&
            e.u.pointer.mods == PLAT_MOD_CTRL && e.u.pointer.down);
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_LEAVE && e.u.pointer.x_px == -1 && e.u.pointer.buttons == 128);
    f_xi_send(1);
    f_xi_send(2);
    f_xi_send(3);
    f_xi_send(4);
    f_button(9, true, 0, 0, 0);
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_MOTION && e.u.pointer.x_px == 12 && e.u.pointer.mods == PLAT_MOD_CTRL);
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_WHEEL && e.u.pointer.smooth && e.u.pointer.dy_q8 == PLAT_WHEEL_UNIT &&
            e.u.pointer.buttons == 1 && e.u.pointer.mods == PLAT_MOD_CTRL);
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_BUTTON && e.u.pointer.button == 9);
    f_watch_active();
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_MAP}).code == PLAT_OK);
    char id[] = "launch_TIME234";
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_ACTIVATE, .u.activation = {NULL, id}}).code == PLAT_OK);
    memset(id, '0', sizeof id - 1);
    f_active(234);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_ACTIVATE}).code == PLAT_OK);
    f_active(0);
    unsigned before = atomic_load(&f_cursor_requests);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_CURSOR, .u.cursor = PLAT_CURSOR_TEXT}).code == PLAT_OK);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_THEME, .u.dark = true}).code == PLAT_OK);
    f_theme();
    REQUIRE(atomic_load(&f_cursor_requests) == before + 1);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_CURSOR, .u.cursor = PLAT_CURSOR_TEXT}).code == PLAT_OK);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_ACTIVATE, .u.activation = {NULL, "repeat_TIME235"}}).code == PLAT_OK);
    f_active(235);
    REQUIRE(atomic_load(&f_cursor_requests) == before + 1);
    f_close(&p);
    f_fini();
}

static void lost(bool full)
{
    f_init();
    plat *p = f_open();
    uint64_t seq = f_next(p).seq;
    if (full) {
        f_buttons(F_CREDITS - 1);
        f_xi_send(1);
        f_xi_send(2); /* Motion takes the last credit. Wheel is prepaid and paused. */
        f_owner_idle(1);
    }
    plat_transfer reply;
    REQUIRE(plat_poll_reply(p, &reply).code == PLAT_EMPTY);
    xvfb_stop();
    f_wait(plat_ready_fd(p, PLAT_REPLY_READY), os_now_ns() + F_LIMIT);
    if (full) {
        for (unsigned i = 0; i < F_CREDITS - 1; i++) {
            plat_event e = f_next(p);
            REQUIRE(e.kind == PLAT_EV_BUTTON && e.seq == ++seq);
        }
        plat_event e = f_next(p);
        REQUIRE(e.kind == PLAT_EV_MOTION && e.seq == ++seq);
        e = f_next(p);
        REQUIRE(e.kind == PLAT_EV_WHEEL && e.seq == ++seq && e.u.pointer.smooth);
    }
    plat_event e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_LOST && e.seq == seq + 1 && e.u.loss.code == PLAT_IO &&
            e.u.loss.backend == PLAT_X11 && e.u.loss.native_error);
    REQUIRE(f_quiet(p));
    f_close(&p);
    f_fini();
}

static void inject(void *arg)
{
    _Atomic bool *closing = arg;
    /* Four FIFO windows of ingress exercise reuse. Pause after one window
     * of complete key pairs so that sending races the close request. */
    for (unsigned i = 0; i < 4u * F_CREDITS; i++) {
        if (i == F_CREDITS) {
            uint64_t end = os_now_ns() + F_LIMIT;
            while (!atomic_load(closing) && os_now_ns() < end) os_sleep_ns(UINT64_C(1000000));
            REQUIRE(atomic_load(closing));
        }
        f_key(38, true, 0);
        f_key(38, false, 0);
    }
}

static void stress(void)
{
    f_init();
    plat *p = f_open();
    uint64_t seq = f_next(p).seq;
    _Atomic bool closing = false;
    os_thread writer;
    REQUIRE(os_thread_start(&writer, inject, &closing) == OS_OK);
    for (unsigned i = 0; i < F_CREDITS; i++) {
        plat_event e = f_next(p);
        REQUIRE(e.kind == PLAT_EV_KEY && e.seq == ++seq &&
                e.u.key.action == (i % 2 ? PLAT_RELEASE : PLAT_PRESS));
    }
    atomic_store(&closing, true);
    f_close(&p);
    REQUIRE(os_thread_join(&writer) == OS_OK);
    f_fini();
}

static void history(bool keyboard, bool superseded)
{
    f_init();
    plat *p = f_open();
    uint64_t seq = f_next(p).seq;
    f_resources("Xft.dpi: 96\n");
    REQUIRE(f_next(p).seq == ++seq);
    f_fill();
    f_owner_idle(1);
    if (keyboard) {
        f_map_change();
        f_key(38, true, 0);
        f_key(38, false, 0);
        if (superseded) {
            xcb_generic_error_t *e = xcb_request_check(f_x,
                xcb_change_keyboard_mapping_checked(f_x, 1, 38, 2, (const xcb_keysym_t[]){'a', 'A'}));
            REQUIRE(!e);
            f_key(38, true, 0);
        }
    } else {
        f_resources("Xft.dpi: 144\n");
        f_button(1, true, -2, -3, 0);
        if (superseded) f_resources("Xft.dpi: 96\n");
    }
    for (unsigned i = 0; i < F_CREDITS; i++) {
        plat_event e = f_next(p);
        REQUIRE(e.kind == PLAT_EV_BUTTON && e.seq == ++seq);
    }
    plat_event e = f_next(p);
    if (keyboard) {
        REQUIRE(e.kind == PLAT_EV_KEYMAP && e.seq == ++seq);
        e = f_next(p);
        REQUIRE(e.kind == PLAT_EV_KEY && e.seq == ++seq && e.u.key.action == PLAT_PRESS &&
                e.u.key.utf8[0] == (superseded ? 'a' : 'z'));
        e = f_next(p);
        REQUIRE(e.kind == PLAT_EV_KEY && e.seq == ++seq && e.u.key.action == PLAT_RELEASE);
        if (superseded) {
            e = f_next(p);
            REQUIRE(e.kind == PLAT_EV_KEYMAP && e.seq == ++seq);
            e = f_next(p);
            REQUIRE(e.kind == PLAT_EV_KEY && e.seq == ++seq && e.u.key.utf8[0] == 'a');
        }
    } else {
        REQUIRE(e.kind == PLAT_EV_SURFACE && e.seq == ++seq && e.u.surface.dpi == (superseded ? 96 : 144));
        uint64_t serial = e.geometry.serial;
        e = f_next(p);
        REQUIRE(e.kind == PLAT_EV_BUTTON && e.seq == ++seq && e.geometry.serial == serial &&
                e.u.pointer.x_px == -2 && e.u.pointer.y_px == -3);
        if (superseded) {
            e = f_next(p);
            REQUIRE(e.kind == PLAT_EV_SURFACE && e.seq == ++seq &&
                    e.geometry.serial == serial + 1 && e.u.surface.dpi == 96);
        }
    }
    f_close(&p);
    f_fini();
}

static void stalled_close(f_stall_kind kind)
{
    f_init();
    plat *p = f_open();
    (void)f_next(p);
    atomic_store(&f_stopped_in_reply, false);
    atomic_store(&f_stall, kind);
    if (kind == F_STALL_PROPERTY) {
        static const char dpi[] = "Xft.dpi: 144\n";
        xcb_change_property(f_x, XCB_PROP_MODE_REPLACE, f_root, XCB_ATOM_RESOURCE_MANAGER,
            XCB_ATOM_STRING, 8, sizeof dpi - 1, dpi);
    } else {
        xcb_change_keyboard_mapping(f_x, 1, 38, 2, (const xcb_keysym_t[]){'z', 'Z'});
    }
    REQUIRE(xcb_flush(f_x) > 0);
    uint64_t end = os_now_ns() + F_LIMIT;
    while (!atomic_load(&f_stopped_in_reply)) {
        REQUIRE(os_now_ns() < end);
        os_sleep_ns(UINT64_C(1000000));
    }
    REQUIRE(plat_close(&p).code == PLAT_BUSY);
    os_sleep_ns(F_CLOSE_NS);
    bool ok = false;
    end = os_now_ns() + F_CLOSE_NS;
    do {
        if (plat_close(&p).code == PLAT_OK) { ok = true; break; }
        os_sleep_ns(UINT64_C(1000000));
    } while (os_now_ns() < end);
    if (ok) {
        siginfo_t status;
        REQUIRE(waitid(P_PID, (id_t)xvfb_pid, &status, WSTOPPED | WNOWAIT | WNOHANG) == 0);
        REQUIRE(status.si_pid == xvfb_pid && status.si_code == CLD_STOPPED);
        REQUIRE(atomic_load(&f_abort_calls) == 1);
    }
    REQUIRE(kill(xvfb_pid, SIGCONT) == 0);
    if (p) f_close(&p);
    f_fini();
    REQUIRE(ok);
}

static void reused_socket(void)
{
    f_init();
    plat *p = f_open();
    (void)f_next(p);
    atomic_store(&f_reuse_fd, true);
    uint64_t start = os_now_ns();
    f_now_override = start;
    REQUIRE(plat_close(&p).code == PLAT_BUSY);
    f_now_override = 0;
    uint64_t end = start + F_LIMIT;
    while (!atomic_load(&f_reuse_ready)) {
        REQUIRE(os_now_ns() < end);
        os_sleep_ns(UINT64_C(1000000));
    }
    /* The owner has closed the fd but cannot report retirement yet. The
     * UI's next call is exactly on the deadline, with that number reused. */
    f_now_override = start + F_CLOSE_NS;
    REQUIRE(plat_close(&p).code == PLAT_BUSY);
    f_now_override = 0;
    char byte;
    REQUIRE(send(f_replacement[0], "x", 1, MSG_NOSIGNAL) == 1);
    REQUIRE(recv(f_replacement[1], &byte, 1, MSG_DONTWAIT) == 1 && byte == 'x');
    REQUIRE(close(f_replacement[0]) == 0 && close(f_replacement[1]) == 0);
    atomic_store(&f_disconnect_continue, true);
    f_close(&p);
    f_fini();
}

static xcb_window_t f_other(void)
{
    xcb_window_t other = xcb_generate_id(f_x);
    /* E: the last 80 pixels of the 640x480 fixture lie beyond our client. */
    xcb_create_window(f_x, XCB_COPY_FROM_PARENT, other, f_root, 550, 390, 80, 80,
                      0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL);
    xcb_map_window(f_x, other);
    f_sync();
    return other;
}

static void f_real_focus(xcb_window_t window)
{
    REQUIRE(!xcb_request_check(f_x, xcb_set_input_focus_checked(f_x, XCB_INPUT_FOCUS_PARENT,
                                                                window, XCB_CURRENT_TIME)));
}

typedef xcb_void_cookie_t (*f_xtest_fn)(xcb_connection_t *, uint8_t, uint8_t, uint32_t,
                                        xcb_window_t, int16_t, int16_t, uint8_t);

static f_xtest_fn f_xtest_load(void **library)
{
    *library = dlopen("libxcb-xtest.so.0", RTLD_NOW | RTLD_LOCAL);
    REQUIRE(*library);
    void *symbol = dlsym(*library, "xcb_test_fake_input_checked");
    f_xtest_fn fake;
    memcpy(&fake, &symbol, sizeof fake);
    REQUIRE(fake);
    return fake;
}

static void f_fake(f_xtest_fn fake, uint8_t type, uint8_t code, int16_t x, int16_t y)
{
    REQUIRE(!xcb_request_check(f_x, fake(f_x, type, code, XCB_CURRENT_TIME, f_root, x, y, 0)));
}

static void f_grab(bool take)
{
    if (!take) {
        REQUIRE(!xcb_request_check(f_x, xcb_ungrab_keyboard_checked(f_x, XCB_CURRENT_TIME)));
        return;
    }
    xcb_grab_keyboard_reply_t *r = xcb_grab_keyboard_reply(f_x,
        xcb_grab_keyboard(f_x, 0, f_root, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC), NULL);
    REQUIRE(r && r->status == XCB_GRAB_STATUS_SUCCESS);
    free(r);
}

/* An explicit wire boundary orders all preceding requests from this client. */
static void grab_boundary(plat *p)
{
    f_button(9, true, 0, 0, 0);
    for (;;) {
        plat_event e = f_next(p);
        REQUIRE(e.kind != PLAT_EV_FOCUS);
        if (e.kind == PLAT_EV_BUTTON && e.u.pointer.button == 9) break;
    }
}

static void grab_key(plat *p, uint32_t code, plat_key_action action, uint32_t symbol)
{
    plat_key key;
    do {
        key = f_find(p, PLAT_EV_KEY).u.key;
    } while (action == PLAT_RELEASE && key.action == PLAT_REPEAT && key.code == code);
    REQUIRE(key.code == code && key.action == action && key.keysym == symbol);
}

static void grabs(void)
{
    f_init();
    plat *p = f_open();
    xcb_window_t other = f_other();
    void *xtest;
    f_xtest_fn fake = f_xtest_load(&xtest);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_MAP}).code == PLAT_OK);
    (void)f_find(p, PLAT_EV_EXPOSE);
    f_real_focus(f_window);
    REQUIRE(f_find(p, PLAT_EV_FOCUS).u.focused);
    /* E: the pressure fixture's 10 Hz cadence and fast first repeat. */
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_KEY_REPEAT, .u.repeat = {1, 10}}).code == PLAT_OK);

    f_fake(fake, XCB_KEY_PRESS, 38, 0, 0);
    grab_key(p, 38, PLAT_PRESS, 'a');
    grab_key(p, 38, PLAT_REPEAT, 'a');
    f_grab(true);
    f_fake(fake, XCB_KEY_RELEASE, 38, 0, 0);
    f_grab(false);
    grab_boundary(p);
    REQUIRE(f_quiet(p));
    f_fake(fake, XCB_KEY_PRESS, 38, 0, 0);
    f_fake(fake, XCB_KEY_RELEASE, 38, 0, 0);
    grab_key(p, 38, PLAT_PRESS, 'a');
    grab_key(p, 38, PLAT_RELEASE, 'a');

    f_fake(fake, XCB_KEY_PRESS, 38, 0, 0);
    grab_key(p, 38, PLAT_PRESS, 'a');
    f_grab(true);
    f_fake(fake, XCB_KEY_RELEASE, 38, 0, 0);
    f_real_focus(other);
    REQUIRE(!f_find(p, PLAT_EV_FOCUS).u.focused);
    f_grab(false);
    grab_boundary(p);
    REQUIRE(f_quiet(p));

    f_grab(true);
    f_real_focus(f_window);
    REQUIRE(f_find(p, PLAT_EV_FOCUS).u.focused);
    f_grab(false);
    f_fake(fake, XCB_KEY_PRESS, 38, 0, 0);
    grab_key(p, 38, PLAT_PRESS, 'a');
    grab_key(p, 38, PLAT_REPEAT, 'a');
    f_fake(fake, XCB_KEY_RELEASE, 38, 0, 0);
    grab_key(p, 38, PLAT_RELEASE, 'a');

    /* Keep Shift and A physically down through the next grab. The duplicate
     * down models detectable repeat without a second wall-clock repeat delay. */
    f_fake(fake, XCB_KEY_PRESS, 50, 0, 0);
    grab_key(p, 50, PLAT_PRESS, XKB_KEY_Shift_L);
    f_fake(fake, XCB_KEY_PRESS, 38, 0, 0);
    grab_key(p, 38, PLAT_PRESS, 'A');
    f_grab(true);
    f_grab(false);
    grab_boundary(p);
    f_key(38, true, XCB_MOD_MASK_SHIFT);
    f_fake(fake, XCB_KEY_RELEASE, 38, 0, 0);
    grab_key(p, 38, PLAT_RELEASE, 'A');
    f_fake(fake, XCB_KEY_PRESS, 38, 0, 0);
    f_fake(fake, XCB_KEY_RELEASE, 38, 0, 0);
    grab_key(p, 38, PLAT_PRESS, 'A');
    grab_key(p, 38, PLAT_RELEASE, 'A');
    f_fake(fake, XCB_KEY_RELEASE, 50, 0, 0);
    grab_key(p, 50, PLAT_RELEASE, XKB_KEY_Shift_L);
    (void)dlclose(xtest);
    f_close(&p);
    f_fini();
}

/* Drain through the wire marker and count the smooth wheel delta on the
 * way. Xvfb has real crossing events but no device with scroll axes. */
static int32_t scroll_to_marker(plat *p)
{
    f_button(9, true, 0, 0, 0);
    int32_t dy = 0;
    for (;;) {
        plat_event e = f_next(p);
        if (e.kind == PLAT_EV_BUTTON && e.u.pointer.button == 9) return dy;
        if (e.kind == PLAT_EV_WHEEL && e.u.pointer.smooth) dy += e.u.pointer.dy_q8;
    }
}

static void scroll_entry(void)
{
    f_init();
    plat *p = f_open();
    (void)f_other();
    void *xtest;
    f_xtest_fn fake = f_xtest_load(&xtest);
    f_fake(fake, XCB_MOTION_NOTIFY, 0, 560, 400);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_MAP}).code == PLAT_OK);
    (void)f_find(p, PLAT_EV_EXPOSE);

    /* A setup-like absolute seed is stale once the pointer enters. A
     * DeviceChanged sample in the window supplies a valid baseline. */
    f_xi_value(1, 0);
    f_fake(fake, XCB_MOTION_NOTIFY, 0, 50, 60);
    f_xi_value(2, 31); /* review's 30 elsewhere and one here */
    REQUIRE(scroll_to_marker(p) == 0);
    f_xi_value(2, 32);
    REQUIRE(scroll_to_marker(p) == PLAT_WHEEL_UNIT);

    f_fake(fake, XCB_MOTION_NOTIFY, 0, 560, 400);
    (void)f_find(p, PLAT_EV_LEAVE);
    f_fake(fake, XCB_MOTION_NOTIFY, 0, 50, 60);
    f_xi_value(2, 63);
    REQUIRE(scroll_to_marker(p) == 0);
    f_xi_value(1, 63);
    f_xi_value(2, 64);
    REQUIRE(scroll_to_marker(p) == PLAT_WHEEL_UNIT);
    (void)dlclose(xtest);
    f_close(&p);
    f_fini();
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "history-keymap")) { history(true, true); return 0; }
    if (argc == 2 && !strcmp(argv[1], "history-dpi")) { history(false, true); return 0; }
    if (argc == 2 && !strcmp(argv[1], "stalled-close")) { stalled_close(F_STALL_PROPERTY); return 0; }
    if (argc == 2 && !strcmp(argv[1], "stalled-keymap")) { stalled_close(F_STALL_KEYMAP); return 0; }
    if (argc == 2 && !strcmp(argv[1], "reused-socket")) { reused_socket(); return 0; }
    if (argc != 2 || !strcmp(argv[1], "grabs")) grabs();
    if (argc != 2 || !strcmp(argv[1], "scroll-entry")) scroll_entry();
    if (argc != 2 || !strcmp(argv[1], "unsupported")) unsupported();
    if (argc != 2 || !strcmp(argv[1], "surface")) surface();
    if (argc != 2 || !strcmp(argv[1], "pressure")) pressure();
    if (argc != 2 || !strcmp(argv[1], "pointer")) pointer_activation();
    if (argc != 2 || !strcmp(argv[1], "lost")) { lost(false); lost(true); }
    if (argc != 2 || !strcmp(argv[1], "stress")) stress();
    if (argc != 2) {
        history(true, true);
        history(false, true);
        history(true, false);
        history(false, false);
        stalled_close(F_STALL_PROPERTY);
        stalled_close(F_STALL_KEYMAP);
        reused_socket();
    }
    puts("plat: selected fixtures passed");
}
