#include "raster_fixture.h"
#include <xcb/present.h>

static _Atomic bool hold, arrived;
static _Atomic unsigned incoming;
static _Thread_local bool presenter;

xcb_void_cookie_t __real_xcb_present_select_input_checked(xcb_connection_t *, xcb_present_event_t,
                                                          xcb_window_t, uint32_t);
xcb_void_cookie_t __wrap_xcb_present_select_input_checked(xcb_connection_t *c, xcb_present_event_t id,
                                                          xcb_window_t w, uint32_t mask)
{
    presenter = true;
    return __real_xcb_present_select_input_checked(c, id, w, mask);
}

static xcb_generic_event_t *hold_completion(xcb_generic_event_t *event)
{
    const xcb_ge_generic_event_t *g = (const void *)event;
    if (presenter && event && event->response_type == XCB_GE_GENERIC &&
        g->event_type == XCB_PRESENT_COMPLETE_NOTIFY && g->length == 2) {
        atomic_fetch_add(&incoming, 1);
        atomic_store(&arrived, true);
        uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
        while (atomic_load(&hold)) {
            ASSERT(os_now_ns() < deadline);
            os_sleep_ns(UINT64_C(1000000));
        }
    }
    return event;
}

xcb_generic_event_t *__real_xcb_poll_for_event(xcb_connection_t *);
xcb_generic_event_t *__wrap_xcb_poll_for_event(xcb_connection_t *c)
{
    return hold_completion(__real_xcb_poll_for_event(c));
}

xcb_generic_event_t *__real_xcb_poll_for_queued_event(xcb_connection_t *);
xcb_generic_event_t *__wrap_xcb_poll_for_queued_event(xcb_connection_t *c)
{
    return hold_completion(__real_xcb_poll_for_queued_event(c));
}

enum { MARGINS, STRIP, REGION, CURSOR, CASES };
static void patch(render_fixture *f, int kind)
{
    rf_offer(f, RENDER_PATCH);
    switch (kind) {
    case MARGINS: ++f->offer.background; break;
    case STRIP: case CURSOR:
        f->offer.run_count = 1;
        f->runs[0] = (render_strip){1, 1};
        if (kind == CURSOR) f->cells[1][0].attrs |= RENDER_ATTR_CURSOR;
        f->cells[1][0].bg ^= RENDER_RGB_MASK;
        break;
    case REGION: f->offer.region = RENDER_REPLACE; break;
    }
}

int main(void)
{
    ASSERT(base_malloc_guard_active());
    raster_fixture_server();
    raster_fixture x = {0};
    raster_fixture_window(&x);
    ASSERT(raster_fixture_open(&x) == RENDER_OK);
    ASSERT(render_bind(x.f.r, &x.f.binding, &x.f.sheet, NULL) == RENDER_OK);
    size_t other_total = 0, ui_total = 0;
    for (int kind = 0; kind < CASES; ++kind) {
        atomic_store(&arrived, false);
        atomic_store(&hold, true);
        render_frame_id id;
        rf_offer(&x.f, RENDER_FULL);
        ASSERT(rf_submit(&x.f, &id, NULL) == RENDER_OK);

        /* The owner has a real native Complete pending. The UI can prepare
         * its follow-up while the flight is held, then resubmit after it
         * drains the typed batch. Attribution spans both attempts. */
        size_t other;
        base_malloc_guard_begin();
        uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
        while (!atomic_load(&arrived)) {
            ASSERT(os_now_ns() < deadline);
            os_sleep_ns(UINT64_C(1000000));
        }
        patch(&x.f, kind);
        ASSERT(rf_submit(&x.f, &id, NULL) == RENDER_BUSY);
        atomic_store(&hold, false);
        (void)raster_finish(&x.f, RENDER_NOTICE_PRESENTED);
        ASSERT(rf_submit(&x.f, &id, NULL) == RENDER_OK);
        ui_total += base_malloc_guard_end(&other);
        other_total += other;
        (void)raster_finish(&x.f, RENDER_NOTICE_PRESENTED);
    }
    ASSERT(atomic_load(&incoming) == CASES * 2u);
    printf("law2 raster: UI allocations=%zu, other threads=%zu\n", ui_total, other_total);
    ASSERT(ui_total == 0 && other_total > 0);
    raster_fixture_release(&x);
    return 0;
}
