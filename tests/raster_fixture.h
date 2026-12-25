#ifndef RASTER_FIXTURE_H
#define RASTER_FIXTURE_H

#include "render_fixture.h"
#include "plat/plat_native.h"
#include "x11_xvfb.h"
#include <xcb/xcb.h>

typedef struct raster_fixture {
    plat *window;
    plat_native_binding *lease;
    plat_native_target target;
    xcb_connection_t *probe;
    render_fixture f;
} raster_fixture;

static inline void raster_fixture_server(void)
{
    ASSERT(atexit(xvfb_stop) == 0);
    ASSERT(xvfb_start());
}

static inline plat_surface raster_surface(plat *p, bool visible)
{
    uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
    int fd = plat_ready_fd(p, PLAT_ORDERED_READY);
    for (;;) {
        plat_event e;
        plat_code rc = plat_poll(p, &e).code;
        if (rc == PLAT_OK) {
            ASSERT(e.kind != PLAT_EV_LOST);
            if (e.kind == PLAT_EV_SURFACE && (!visible || e.u.surface.drawable == PLAT_VISIBLE))
                return e.u.surface;
        } else {
            ASSERT(rc == PLAT_EMPTY && os_now_ns() < deadline);
            struct pollfd poller = {fd, POLLIN, 0};
            int n = poll(&poller, 1, 1000); /* P: millisecond poll units, recheck the absolute test guard. */
            ASSERT(n >= 0 || errno == EINTR);
        }
    }
}

static inline void raster_fixture_window(raster_fixture *x)
{
    render_fixture *f = &x->f;
    rf_init(f);
    plat_config config = {PLAT_X11, "v2 raster test", f->binding.client_width, f->binding.client_height};
    ASSERT(plat_open(&x->window, &config).code == PLAT_OK);
    ASSERT(plat_window(x->window, &(plat_window_cmd){.op = PLAT_MAP}).code == PLAT_OK);
    plat_surface s = raster_surface(x->window, true);
    ASSERT(plat_native_bind(x->window, PLAT_NATIVE_XSHM, s.id, &x->lease).code == PLAT_OK);
    ASSERT(plat_native_target_get(x->lease, &x->target).code == PLAT_OK);
    x->probe = xcb_connect(xvfb_display, NULL);
    ASSERT(x->probe && !xcb_connection_has_error(x->probe));
    ASSERT(base_arena_init(&f->arena, (RF_ROWS + 1u) * os_page_size()) == 0);
    ASSERT(os_wake_init(&f->wake) == OS_OK);
    f->binding.surface = s.id.incarnation;
    f->binding.geometry = s.id.serial;
    /* A spare physical cell admits both exact and padded pitches on resize. */
    f->setup.limits.client_width += RF_W;
    f->setup.limits.client_height += RF_H;
    f->setup.limits.target_bytes = (f->setup.limits.client_width + 1u) *
        sizeof(uint32_t) * f->setup.limits.client_height;
    f->setup.driver = render_driver_xshm();
    f->setup.native = x->lease;
}

static inline render_rc raster_fixture_open(raster_fixture *x)
{
    render_fixture *f = &x->f;
    render_rc rc;
    uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
    do {
        os_wake_drain(&f->wake);
        rc = render_open(&f->arena, &f->setup, &f->r);
        if (rc == RENDER_WAIT) ASSERT(rf_wait_wake(&f->wake, deadline));
    } while (rc == RENDER_WAIT || rc == RENDER_MORE);
    return rc;
}

static inline void raster_fixture_close(raster_fixture *x)
{
    render_fixture *f = &x->f;
    render_rc rc;
    uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
    do {
        os_wake_drain(&f->wake);
        rc = render_close(f->r);
        if (rc == RENDER_WAIT) ASSERT(rf_wait_wake(&f->wake, deadline));
    } while (rc == RENDER_WAIT || rc == RENDER_MORE);
    ASSERT(rc == RENDER_OK);
    f->r = NULL;
}

static inline void raster_fixture_release(raster_fixture *x)
{
    raster_fixture_close(x);
    ASSERT(plat_native_unbind(&x->lease).code == PLAT_OK);
    xcb_disconnect(x->probe);
    os_wake_close(&x->f.wake);
    base_arena_free(&x->f.arena);
    uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
    while (x->window) {
        plat_code rc = plat_close(&x->window).code;
        ASSERT(rc == PLAT_OK || rc == PLAT_BUSY);
        ASSERT(os_now_ns() < deadline);
        if (rc == PLAT_BUSY) os_sleep_ns(UINT64_C(1000000));
    }
}

static inline render_counters raster_finish_mode(render_fixture *f, render_notice_kind terminal, bool allow_discard)
{
    uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
    unsigned seen[RENDER_NOTICE_LOST + 1] = {0};
    for (;;) {
        os_wake_drain(&f->wake);
        render_wake pending;
        render_pending(f->r, &pending);
        render_notice n;
        while (pending.feedback.take(pending.feedback.ctx, &n)) {
            ASSERT(++seen[n.kind] == 1);
            if (n.kind != RENDER_NOTICE_ISSUED && n.kind != RENDER_NOTICE_DEVICE_DONE &&
                n.kind != terminal && !(allow_discard && n.kind == RENDER_NOTICE_DISCARDED)) {
                fprintf(stderr, "raster frame %u, epoch %llu: notice %d, expected %d\n",
                        n.id.frame, (unsigned long long)n.id.epoch, n.kind, terminal);
                ASSERT(false);
            }
            ASSERT(render_event(f->r, &n) == (n.kind == RENDER_NOTICE_LOST ? RENDER_LOST : RENDER_OK));
        }
        render_counters c;
        render_stats(f->r, &c);
        if (seen[terminal] || (allow_discard && seen[RENDER_NOTICE_DISCARDED])) {
            if (terminal != RENDER_NOTICE_LOST) {
                ASSERT(seen[RENDER_NOTICE_ISSUED] && seen[RENDER_NOTICE_DEVICE_DONE]);
                ASSERT(c.state == RENDER_IDLE && c.t4 && c.t5 >= c.t4);
            }
            return c;
        }
        ASSERT(rf_wait_wake(&f->wake, deadline));
    }
}

static inline render_counters raster_finish(render_fixture *f, render_notice_kind terminal)
{
    return raster_finish_mode(f, terminal, false);
}

#endif
