#include "plat_fixture.h"
#include <float.h>
#include <stdio.h>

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
    REQUIRE(e.geometry.serial == s.id.serial + 1 && e.u.pointer.x_px == -2 && e.u.pointer.y_px == -3);
    f_resize(400, 300);
    f_resize(401, 301);
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_SURFACE && e.u.surface.pixel_w == 400 && e.u.surface.pixel_h == 300 &&
            e.geometry.serial == s.id.serial + 2);
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_SURFACE && e.u.surface.pixel_w == 401 && e.geometry.serial == s.id.serial + 3);
    REQUIRE(plat_em_px(12, 144, 99) == 24);
    REQUIRE(plat_em_px(0.01, 96, 99) == 1 && plat_em_px(DBL_MAX, DBL_MAX, 99) == 99);
    REQUIRE(plat_em_px(-1, 96, 99) == 0 && plat_em_px(12, 96, 0) == 0);
    REQUIRE(plat_native_bind(p, PLAT_NATIVE_GL33, e.geometry, &b).code == PLAT_OK);
    REQUIRE(plat_close(&p).code == PLAT_BUSY && p);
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

/* Explicit reproductions of the contract questions. They assert the signed
 * goal, so a failed observation remains red and does not go in green lanes. */
static void history(bool keyboard)
{
    f_init();
    plat *p = f_open();
    (void)f_next(p);
    f_resources("Xft.dpi: 96\n");
    (void)f_find(p, PLAT_EV_SURFACE);
    f_fill();
    f_owner_idle(1);
    if (keyboard) {
        f_map_change();
        f_key(38, true, 0);
        xcb_generic_error_t *e = xcb_request_check(f_x,
            xcb_change_keyboard_mapping_checked(f_x, 1, 38, 2, (const xcb_keysym_t[]){'a', 'A'}));
        REQUIRE(!e);
    } else {
        f_resources("Xft.dpi: 144\n");
        f_button(1, true, 1, 2, 0);
        f_resources("Xft.dpi: 96\n");
    }
    for (unsigned i = 0; i < F_CREDITS; i++) REQUIRE(f_next(p).kind == PLAT_EV_BUTTON);
    plat_event e = f_next(p);
    bool ok;
    if (keyboard) {
        REQUIRE(e.kind == PLAT_EV_KEYMAP);
        e = f_next(p);
        REQUIRE(e.kind == PLAT_EV_KEY);
        fprintf(stderr, "intervening key text was '%c', expected 'z'\n", e.u.key.utf8[0]);
        ok = e.u.key.utf8[0] == 'z';
    } else {
        fprintf(stderr, "first event after credits returned was kind %d, expected SURFACE at DPI 144\n", e.kind);
        ok = e.kind == PLAT_EV_SURFACE && e.u.surface.dpi == 144;
    }
    f_close(&p);
    f_fini();
    REQUIRE(ok);
}

static void stalled_close(void)
{
    f_init();
    plat *p = f_open();
    (void)f_next(p);
    atomic_store(&f_stop_before_reply, true);
    f_resources("Xft.dpi: 144\n");
    uint64_t end = os_now_ns() + F_LIMIT;
    while (!atomic_load(&f_stopped_in_reply)) {
        REQUIRE(os_now_ns() < end);
        os_sleep_ns(UINT64_C(1000000));
    }
    plat_result r = plat_close(&p);
    REQUIRE(r.code == PLAT_BUSY);
    /* G: the signed X shutdown handoff gets a one-second absolute bound. */
    os_sleep_ns(UINT64_C(1000000000));
    bool ok = plat_close(&p).code == PLAT_OK;
    fprintf(stderr, "close after 1 s with the server stopped: %s\n", ok ? "OK" : "BUSY");
    REQUIRE(kill(xvfb_pid, SIGCONT) == 0);
    f_close(&p);
    f_fini();
    REQUIRE(ok);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "history-keymap")) { history(true); return 0; }
    if (argc == 2 && !strcmp(argv[1], "history-dpi")) { history(false); return 0; }
    if (argc == 2 && !strcmp(argv[1], "stalled-close")) { stalled_close(); return 0; }
    if (argc != 2 || !strcmp(argv[1], "unsupported")) unsupported();
    if (argc != 2 || !strcmp(argv[1], "surface")) surface();
    if (argc != 2 || !strcmp(argv[1], "pressure")) pressure();
    if (argc != 2 || !strcmp(argv[1], "pointer")) pointer_activation();
    if (argc != 2 || !strcmp(argv[1], "lost")) { lost(false); lost(true); }
    if (argc != 2 || !strcmp(argv[1], "stress")) stress();
    puts("plat: selected fixtures passed");
}
