#include "plat_fixture.h"
#include "ipc/ipc.h"
#include <float.h>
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
    /* Return one credit at a time and see the owner spend it. The first can
     * only go to the press. Then no packet is left, so the second goes to the
     * local repeat, and everything sent below finds the queue full. */
    uint64_t seq = f_next(p).seq;
    f_owner_idle(2);
    REQUIRE(f_next(p).seq == ++seq);
    f_owner_idle(3);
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
    f_closes(2);            /* before the first is read, both are one */
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_CLOSE && e.seq == ++seq);
    REQUIRE(f_quiet(p));
    f_close_message();      /* the client refused the first: this one is new */
    e = f_next(p);
    REQUIRE(e.kind == PLAT_EV_CLOSE && e.seq == ++seq);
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
    f_command(p, (plat_window_cmd){.op = PLAT_MAP});
    char id[] = "launch_TIME234";
    f_command(p, (plat_window_cmd){.op = PLAT_ACTIVATE, .u.activation = {NULL, id}});
    memset(id, '0', sizeof id - 1);
    f_active(234);
    f_command(p, (plat_window_cmd){.op = PLAT_ACTIVATE});
    f_active(0);
    unsigned before = atomic_load(&f_cursor_requests);
    f_command(p, (plat_window_cmd){.op = PLAT_CURSOR, .u.cursor = PLAT_CURSOR_TEXT});
    f_command(p, (plat_window_cmd){.op = PLAT_THEME, .u.dark = true});
    f_theme();
    REQUIRE(atomic_load(&f_cursor_requests) == before + 1);
    f_command(p, (plat_window_cmd){.op = PLAT_CURSOR, .u.cursor = PLAT_CURSOR_TEXT});
    f_command(p, (plat_window_cmd){.op = PLAT_ACTIVATE, .u.activation = {NULL, "repeat_TIME235"}});
    f_active(235);
    REQUIRE(atomic_load(&f_cursor_requests) == before + 1);
    char name[] = "caf\xc3\xa9";
    f_command(p, (plat_window_cmd){.op = PLAT_TITLE, .u.title = name});
    memset(name, '0', sizeof name - 1);
    f_title("caf\xc3\xa9");
    char longest[IPC_ACTIVATION_CAP + 1];
    memset(longest, 'x', sizeof longest - 1);
    longest[sizeof longest - 1] = 0;
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_TITLE, .u.title = longest}).code == PLAT_CAPACITY);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_TITLE}).code == PLAT_INVALID);
    f_close(&p);
    f_fini();
}

/* A press with the server's time, as a real key has it. */
static void press_now(void)
{
    uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_connection_t *c = xcb_connect(xvfb_display, NULL);
    REQUIRE(!xcb_connection_has_error(c));
    xcb_window_t w = xcb_generate_id(c);
    xcb_create_window(c, 0, w, f_root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                      XCB_CW_EVENT_MASK, &mask);
    xcb_change_property(c, XCB_PROP_MODE_APPEND, w, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, 0, NULL);
    REQUIRE(xcb_flush(c) > 0);
    xcb_generic_event_t *e = xcb_wait_for_event(c);
    REQUIRE(e && e->response_type == XCB_PROPERTY_NOTIFY);
    xcb_key_press_event_t key = {.response_type = XCB_KEY_PRESS, .detail = 38, .root = f_root, .event = f_window,
        .same_screen = 1, .time = ((xcb_property_notify_event_t *)e)->time};
    free(e);
    f_send(&key, sizeof key);
    xcb_disconnect(c);
}

/* A press counts as behind a mark only if the server's clock has it later
 * than the mark, however late either is read. */
static void mark_press(plat *p, uint64_t mark)
{
    os_sleep_ns(UINT64_C(2000000));     /* P: the server counts whole milliseconds */
    press_now();
    f_key(38, false, 0);
    plat_event e = f_find(p, PLAT_EV_KEY);
    REQUIRE(e.u.key.action == PLAT_PRESS && e.u.key.mark == mark);
    e = f_find(p, PLAT_EV_KEY);
    REQUIRE(e.u.key.action == PLAT_RELEASE && e.u.key.mark == 0);
}

/* Commands keep their order, so a title that is there was behind the mark. */
static void mark_taken(plat *p, uint64_t mark)
{
    char title[] = "mark 00";
    title[5] = (char)('0' + mark / 10 % 10);
    title[6] = (char)('0' + mark % 10);
    f_command(p, (plat_window_cmd){.op = PLAT_MARK, .u.mark = mark});
    f_command(p, (plat_window_cmd){.op = PLAT_TITLE, .u.title = title});
    f_title(title);
}

static void marks(void)
{
    f_init();
    plat *p = f_open();
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_MARK}).code == PLAT_INVALID);
    mark_press(p, 0);
    uint64_t mark = 7;
    for (; mark < 10; mark++) {
        /* The server has the press before the mark; the window's thread
         * reads it after it sent the mark. */
        atomic_store(&f_deaf, true);
        press_now();
        f_sync();
        mark_taken(p, mark);
        atomic_store(&f_deaf, false);
        plat_event e = f_find(p, PLAT_EV_KEY);
        REQUIRE(e.u.key.action == PLAT_PRESS && e.u.key.mark == 0);
        f_key(38, false, 0);
        e = f_find(p, PLAT_EV_KEY);
        REQUIRE(e.u.key.action == PLAT_RELEASE);
        mark_press(p, mark);
    }

    /* A press between two marks that are both on their way is before the newer. */
    atomic_store(&f_deaf, true);
    mark_taken(p, mark++);
    os_sleep_ns(UINT64_C(2000000));
    press_now();
    f_sync();
    os_sleep_ns(UINT64_C(2000000));
    mark_taken(p, mark);
    atomic_store(&f_deaf, false);
    plat_event e = f_find(p, PLAT_EV_KEY);
    REQUIRE(e.u.key.action == PLAT_PRESS && e.u.key.mark == 0);
    f_key(38, false, 0);
    e = f_find(p, PLAT_EV_KEY);
    REQUIRE(e.u.key.action == PLAT_RELEASE);
    mark_press(p, mark);

    /* The times alone, read in the right order. The clock wraps after 2^32
     * ms (P). A time of 0 is none, also where the clock may have come to it. */
    static const struct { uint32_t mark_ms, press_ms; bool later; } rows[] = {
        {1000, 1001, true}, {1000, 1000, false}, {1000, 999, false}, {1000, 0, false},
        {UINT32_MAX, 1, true}, {UINT32_MAX, UINT32_MAX, false}, {UINT32_MAX - 9u, 20, true},
        {5, UINT32_MAX - 4u, false}, {UINT32_MAX, 0, false}, {0, 1, true}, {0, 0, false},
        {0, UINT32_MAX, false}, {INT32_MAX, (uint32_t)INT32_MAX + 1u, true},
    };
    atomic_store(&f_timed, true);
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        atomic_store(&f_property_ms, rows[i].mark_ms);
        atomic_store(&f_press_ms, rows[i].press_ms);
        mark_taken(p, ++mark);
        mark_press(p, rows[i].later ? mark : 0);
    }
    atomic_store(&f_timed, false);

    /* A mark whose notice is lost counts for no press, and the next one does. */
    atomic_store(&f_lose_properties, true);
    mark_taken(p, ++mark);
    mark_press(p, 0);
    atomic_store(&f_lose_properties, false);
    mark_press(p, 0);
    mark_taken(p, ++mark);
    mark_press(p, mark);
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

/* A second client takes the keyboard, as a window switcher does. */
static void f_grab(void)
{
    xcb_grab_keyboard_reply_t *r = xcb_grab_keyboard_reply(f_x,
        xcb_grab_keyboard(f_x, 0, f_root, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC), NULL);
    REQUIRE(r && r->status == XCB_GRAB_STATUS_SUCCESS);
    free(r);
}

static void f_ungrab(void)
{
    REQUIRE(!xcb_request_check(f_x, xcb_ungrab_keyboard_checked(f_x, XCB_CURRENT_TIME)));
}

/* Everything sent so far gives exactly these focus changes and key
 * transitions: F0 F1, P<code><text>, p<code><text> for a stale press,
 * R<code>. Local repeats are not listed. */
static void f_keys(plat *p, const char *want)
{
    char got[128] = "";
    size_t n = 0;
    f_button(9, true, 0, 0, 0);
    for (;;) {
        plat_event e = f_next(p);
        if (e.kind == PLAT_EV_BUTTON && e.u.pointer.button == 9) break;
        const plat_key *k = &e.u.key;
        int wrote = 0;
        if (e.kind == PLAT_EV_FOCUS) wrote = snprintf(got + n, sizeof got - n, "F%d ", e.u.focused);
        else if (e.kind == PLAT_EV_KEY && k->action != PLAT_REPEAT)
            wrote = snprintf(got + n, sizeof got - n, "%c%u%.*s ", k->action == PLAT_RELEASE ? 'R' : k->stale ? 'p' : 'P',
                             k->code, k->len, (const char *)k->utf8);
        REQUIRE(wrote >= 0 && (size_t)wrote < sizeof got - n);
        n += (size_t)wrote;
    }
    if (strcmp(got, want)) {
        (void)fprintf(stderr, "keys: want \"%s\", got \"%s\"\n", want, got);
        exit(1);
    }
}

static void f_repeats(plat *p)
{
    plat_event e = f_find(p, PLAT_EV_KEY);
    REQUIRE(e.u.key.action == PLAT_REPEAT);
}

/* P: evdev codes of A, S and Shift_L. */
#define F_A 38
#define F_S 39
#define F_SHIFT 50

static void grab_release(plat *p, xcb_window_t other)
{
    (void)other;
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_keys(p, "P38a ");
    f_repeats(p);
    f_grab();
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_ungrab();
    f_keys(p, "");
    REQUIRE(f_quiet(p));
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "P38a R38 ");
}

static void grab_focus_leaves(plat *p, xcb_window_t other)
{
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_keys(p, "P38a ");
    f_grab();
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_real_focus(other);
    f_ungrab();
    f_keys(p, "F0 ");
    REQUIRE(f_quiet(p));
    f_real_focus(f_window);
    f_keys(p, "F1 ");
}

static void grab_focus_returns(plat *p, xcb_window_t other)
{
    f_real_focus(other);
    f_keys(p, "F0 ");
    f_grab();
    f_real_focus(f_window);
    f_ungrab();
    f_keys(p, "F1 ");
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_keys(p, "P38a ");
    f_repeats(p);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "R38 ");
}

/* Still down when the grab ends: the server repeats it, and that is not a
 * second press. The send-event copy stands for the server's repeat. */
static void grab_key_kept(plat *p, xcb_window_t other)
{
    (void)other;
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_keys(p, "P38a ");
    f_grab();
    f_ungrab();
    f_key(F_A, true, 0);
    f_keys(p, "");
    REQUIRE(f_quiet(p));
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "R38 ");
}

static void grab_modifier_kept(plat *p, xcb_window_t other)
{
    (void)other;
    f_fake(XCB_KEY_PRESS, F_SHIFT, 0, 0);
    f_grab();
    f_ungrab();
    f_key(F_SHIFT, true, XCB_MOD_MASK_SHIFT);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_SHIFT, 0, 0);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "P50 P38A R38 R50 P38a R38 ");
}

/* Pressed while another client had the keyboard: the release belongs to a
 * press we never saw, unless the server repeats the key to us first. */
static void grab_foreign_key(plat *p, xcb_window_t other)
{
    (void)other;
    f_grab();
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_ungrab();
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "");
    f_grab();
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_ungrab();
    f_key(F_A, true, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "p38a R38 ");
}

/* A hotkey client grabs a key synchronously and hands it back. The server
 * ends the grab, with the key already down, before it replays the press:
 * nothing tells it from the repeat of a key still held. */
static void grab_replayed(plat *p, xcb_window_t other)
{
    (void)other;
    REQUIRE(!xcb_request_check(f_x, xcb_grab_key_checked(f_x, 0, f_root, XCB_MOD_MASK_ANY, F_A,
                                                         XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_SYNC)));
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    REQUIRE(!xcb_request_check(f_x, xcb_allow_events_checked(f_x, XCB_ALLOW_REPLAY_KEYBOARD, XCB_CURRENT_TIME)));
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "p38a R38 ");
    REQUIRE(!xcb_request_check(f_x, xcb_ungrab_key_checked(f_x, F_A, f_root, XCB_MOD_MASK_ANY)));
}

/* Held as the focus came: the next repeat is a press, and a stale one. The
 * send-event copy stands for that repeat. A key pressed since is a new one,
 * whatever else is held. */
static void focus_key_held(plat *p, xcb_window_t other)
{
    f_real_focus(other);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_PRESS, F_SHIFT, 0, 0);
    f_real_focus(f_window);
    f_key(F_A, true, XCB_MOD_MASK_SHIFT);
    f_fake(XCB_KEY_PRESS, F_S, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_S, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_SHIFT, 0, 0);
    f_keys(p, "F0 F1 p38A P39S R39 R38 P38A R38 R50 ");
}

static void f_keymap(uint8_t code)
{
    xcb_keymap_notify_event_t e = {.response_type = XCB_KEYMAP_NOTIFY};
    if (code) e.keys[code / 8 - 1] = (uint8_t)(1u << (code % 8));
    f_send(&e, sizeof e);
}

/* The server's list of the keys that are down comes directly after the focus.
 * Until it does, any key may be one of them. */
static void focus_no_list(plat *p, xcb_window_t other)
{
    (void)other;
    f_focus(true);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "F1 p38a R38 P38a R38 ");
    f_focus(true);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_keymap(F_A);
    f_fake(XCB_KEY_PRESS, F_S, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_S, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "F1 p38a P39s R39 R38 P38a R38 ");
    /* A later list without the key: it was released since. */
    f_focus(true);
    f_keymap(F_A);
    f_keymap(0);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "F1 P38a R38 ");
}

/* Without a window manager the keyboard may follow the pointer. */
static void pointer_key_held(plat *p, xcb_window_t other)
{
    (void)other;                            /* P: f_other places it there. */
    f_fake(XCB_MOTION_NOTIFY, 0, 580, 420);
    f_real_focus(XCB_INPUT_FOCUS_POINTER_ROOT);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_MOTION_NOTIFY, 0, 100, 100);
    f_key(F_A, true, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "F0 p38a R38 P38a R38 ");
    f_real_focus(f_window);
    f_keys(p, "F1 ");
}

/* A new layout forgets the held keys; the next repeat is a press again. */
static void layout_key_held(plat *p, xcb_window_t other)
{
    (void)other;
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_keys(p, "P38a ");
    f_map_change();
    (void)f_find(p, PLAT_EV_KEYMAP);
    f_key(F_A, true, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_fake(XCB_KEY_PRESS, F_A, 0, 0);
    f_fake(XCB_KEY_RELEASE, F_A, 0, 0);
    f_keys(p, "p38z R38 P38z R38 ");
}

static void grabs(int only)
{
    static void (*const rows[])(plat *, xcb_window_t) = {grab_release, grab_focus_leaves, grab_focus_returns,
        grab_key_kept, grab_modifier_kept, grab_foreign_key, grab_replayed,
        focus_key_held, focus_no_list, pointer_key_held, layout_key_held /* last: it changes the map */};
    f_init();
    plat *p = f_open();
    xcb_window_t other = f_other();
    f_command(p, (plat_window_cmd){.op = PLAT_MAP});
    (void)f_find(p, PLAT_EV_EXPOSE);
    f_real_focus(f_window);
    f_keys(p, "F1 ");
    /* E: the pressure fixture's 10 Hz cadence and fast first repeat. */
    f_command(p, (plat_window_cmd){.op = PLAT_KEY_REPEAT, .u.repeat = {1, 10}});
    for (int i = 0; i < (int)(sizeof rows / sizeof rows[0]); i++)
        if (only < 0 || only == i) rows[i](p, other);
    f_close(&p);
    f_fini();
}

/* The smooth scrolling reported before an ordered marker. */
static int32_t f_scrolled(plat *p)
{
    f_button(9, true, 0, 0, 0);
    int32_t dy = 0;
    for (;;) {
        plat_event e = f_next(p);
        if (e.kind == PLAT_EV_BUTTON && e.u.pointer.button == 9) return dy;
        if (e.kind != PLAT_EV_WHEEL) continue;
        /* Every step of these tests scrolls down. */
        REQUIRE(e.u.pointer.smooth && e.u.pointer.dy_q8 > 0);
        dy += e.u.pointer.dy_q8;
    }
}

static void f_point(bool inside) { f_fake(XCB_MOTION_NOTIFY, 0, inside ? 50 : 560, inside ? 60 : 400); }

static void scroll_entry(int only)
{
    f_init();
    plat *p = f_open();
    (void)f_other();
    f_point(false);
    f_command(p, (plat_window_cmd){.op = PLAT_MAP});
    (void)f_find(p, PLAT_EV_EXPOSE);
    f_xi_message(1, 0, false); /* the total known before the first entry */
    if (only < 0 || only == 0) {
        /* First entry, after 30 notches elsewhere: the notch here counts. */
        atomic_store(&f_xi_total, 30);
        atomic_store(&f_xi_known, true);
        f_point(true);
        f_xi_message(2, 31, true);
        REQUIRE(f_scrolled(p) == PLAT_WHEEL_UNIT);
        /* The same on a later entry. */
        f_point(false);
        atomic_store(&f_xi_total, 61);
        f_point(true);
        f_xi_message(2, 62, true);
        REQUIRE(f_scrolled(p) == PLAT_WHEEL_UNIT);
    }
    if (only < 0 || only == 1) {
        /* Another client's pointer grab takes the wheel without a move. */
        f_point(true);
        xcb_grab_pointer_reply_t *g = xcb_grab_pointer_reply(f_x, xcb_grab_pointer(f_x, 0, f_root,
            XCB_EVENT_MASK_BUTTON_PRESS, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE, XCB_NONE,
            XCB_CURRENT_TIME), NULL);
        REQUIRE(g && g->status == XCB_GRAB_STATUS_SUCCESS);
        free(g);
        atomic_store(&f_xi_total, 90);
        atomic_store(&f_xi_known, true);
        REQUIRE(!xcb_request_check(f_x, xcb_ungrab_pointer_checked(f_x, XCB_CURRENT_TIME)));
        f_xi_message(2, 91, true);
        REQUIRE(f_scrolled(p) == PLAT_WHEEL_UNIT);
    }
    f_point(false);
    if (only < 0 || only == 2) {
        /* The query cannot tell: the first packet is the base, not a jump.
         * A DeviceChanged is as good as the query. */
        atomic_store(&f_xi_known, false);
        f_point(true);
        f_xi_message(2, 120, true);
        REQUIRE(f_scrolled(p) == 0);
        f_xi_message(2, 121, true);
        REQUIRE(f_scrolled(p) == PLAT_WHEEL_UNIT);
        f_point(false);
        f_point(true);
        f_xi_message(1, 150, true);
        f_xi_message(2, 151, true);
        REQUIRE(f_scrolled(p) == PLAT_WHEEL_UNIT);
        f_point(false);
    }
    if (only < 0 || only == 3) {
        /* The entry and two notches wait while the owner has no credit. The
         * query is answered with the total after them, so an owner that
         * compared them with it would scroll backwards. */
        (void)f_scrolled(p);
        unsigned full = atomic_load(&f_full_entries);
        f_fill();
        f_owner_idle(full + 1);
        atomic_store(&f_xi_total, 182);
        atomic_store(&f_xi_known, true);
        f_point(true);
        f_xi_message(2, 181, false);
        f_xi_message(2, 182, false);
        f_sync(); /* the server has sent both before any credit returns */
        f_xi_message(2, 183, true);
        REQUIRE(f_scrolled(p) == 2 * PLAT_WHEEL_UNIT);
    }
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
    if (argc == 3 && !strcmp(argv[1], "grabs")) { grabs(atoi(argv[2])); return 0; }
    if (argc == 3 && !strcmp(argv[1], "scroll-entry")) { scroll_entry(atoi(argv[2])); return 0; }
    if (argc != 2 || !strcmp(argv[1], "grabs")) grabs(-1);
    if (argc != 2 || !strcmp(argv[1], "scroll-entry")) scroll_entry(-1);
    if (argc != 2 || !strcmp(argv[1], "unsupported")) unsupported();
    if (argc != 2 || !strcmp(argv[1], "surface")) surface();
    if (argc != 2 || !strcmp(argv[1], "pressure")) pressure();
    if (argc != 2 || !strcmp(argv[1], "pointer")) pointer_activation();
    if (argc != 2 || !strcmp(argv[1], "marks")) marks();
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
