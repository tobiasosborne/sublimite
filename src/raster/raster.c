#include "raster/raster_kernel.h"

#include "plat/plat_native.h"
#include <stdlib.h>
#include <string.h>
#include <xcb/present.h>
#include <xcb/shm.h>
#include <xcb/sync.h>
#include <xcb/xcbext.h>

/* (G) 3 s without device or display evidence after an issue counts as a lost
 * display. */
#define RASTER_WATCHDOG_NS UINT64_C(3000000000)

typedef enum raster_control {
    RASTER_RUNNING, RASTER_STOPPING, RASTER_STOPPED, RASTER_EXIT
} raster_control;

/* Five notices can wait: LOST of an idle epoch, the three of the next epoch's
 * first frame, and its LOST. Render cannot admit another frame before it
 * consumes the preceding terminal notice. The capacity divides 2^32, because
 * the positions wrap. */
enum { RASTER_FEEDBACK_CAP = 8, RASTER_WAKE = 0, RASTER_SOCKET = 1 };
typedef struct raster_flight {
    render_frame_id id;
    uint64_t issue_ns, fence_ns;
    unsigned fence_sequence, next;
    render_presentation display;
    bool idle;
} raster_flight;

typedef struct raster {
    render_driver_port *port;
    plat_native_target target;
    os_thread owner;
    os_waitset waits;
    _Atomic raster_control control;
    _Atomic render_rc startup;
    os_mutex socket_lock;
    int socket_fd; /* protected against disconnect/reuse by socket_lock */
    _Atomic unsigned read, written;
    render_notice feedback[RASTER_FEEDBACK_CAP];

    /* Below here, only the presentation owner. */
    xcb_connection_t *c;
    xcb_present_event_t events;
    xcb_gcontext_t gc;
    xcb_shm_seg_t segment;
    xcb_sync_fence_t fence;
    xcb_pixmap_t pixmap;
    uint16_t width, height, pitch;
    uint8_t present_opcode;
    os_shared_map image;
    size_t image_bytes, tile_stride;
    uint8_t *atlas;
    uint32_t *scratch;
    raster_flight flight;
    uint64_t epoch, failed_epoch;
} raster;

static render_backend_caps raster_caps(const render_setup *setup)
{
    render_limits l = setup->limits;
    /* SHM PutImage destination origins are signed 16-bit. The server
     * dimensions and the shared segment extent have 16 and 32 bits. */
    if (l.client_width > INT16_MAX) l.client_width = INT16_MAX;
    if (l.client_height > INT16_MAX) l.client_height = INT16_MAX;
    if (l.target_bytes > UINT32_MAX) l.target_bytes = UINT32_MAX;
    return (render_backend_caps){l, false};
}

static const void *raster_take_bytes(const uint8_t **at, size_t *left, size_t n)
{
    if (n > *left) return NULL;
    const void *out = *at;
    *left -= n;
    *at += n;
    return out;
}

static bool raster_visual(const xcb_setup_t *s, const plat_native_target *t, int screen)
{
    if (!s || screen < 0) return false;
    size_t bytes = 8u + (size_t)s->length * 4u;
    if (bytes < sizeof *s || screen >= s->roots_len || s->image_byte_order != XCB_IMAGE_ORDER_LSB_FIRST)
        return false;
    const uint8_t *at = (const uint8_t *)(s + 1);
    bytes -= sizeof *s;
    if (!raster_take_bytes(&at, &bytes, ((size_t)s->vendor_len + 3u) & ~(size_t)3u)) return false;
    bool format = false;
    for (unsigned i = 0; i < s->pixmap_formats_len; ++i) {
        const xcb_format_t *f = raster_take_bytes(&at, &bytes, sizeof *f);
        if (!f) return false;
        if (f->depth == t->u.x11.depth) format = f->bits_per_pixel == 32 && f->scanline_pad == 32;
    }
    if (!format) return false;
    for (int i = 0; i <= screen; ++i) {
        const xcb_screen_t *root = raster_take_bytes(&at, &bytes, sizeof *root);
        if (!root) return false;
        for (unsigned j = 0; j < root->allowed_depths_len; ++j) {
            const xcb_depth_t *d = raster_take_bytes(&at, &bytes, sizeof *d);
            if (!d) return false;
            for (unsigned k = 0; k < d->visuals_len; ++k) {
                const xcb_visualtype_t *v = raster_take_bytes(&at, &bytes, sizeof *v);
                if (!v) return false;
                if (i == screen && d->depth == t->u.x11.depth && v->visual_id == t->u.x11.visual)
                    return v->_class == XCB_VISUAL_CLASS_TRUE_COLOR &&
                        v->red_mask == UINT32_C(0xff0000) && v->green_mask == UINT32_C(0xff00) &&
                        v->blue_mask == UINT32_C(0xff);
            }
        }
    }
    return false;
}

static bool raster_extensions(raster *r)
{
    xcb_connection_t *c = r->c;
    const xcb_query_extension_reply_t *present = xcb_get_extension_data(c, &xcb_present_id);
    const xcb_query_extension_reply_t *shm = xcb_get_extension_data(c, &xcb_shm_id);
    const xcb_query_extension_reply_t *sync = xcb_get_extension_data(c, &xcb_sync_id);
    if (!present || present->length || present->present != 1 || present->major_opcode < 128 ||
        !shm || shm->length || shm->present != 1 || !sync || sync->length || sync->present != 1)
        return false;
    r->present_opcode = present->major_opcode;
    xcb_present_query_version_cookie_t pc = xcb_present_query_version(c, 1, 0);
    xcb_shm_query_version_cookie_t mc = xcb_shm_query_version(c);
    xcb_sync_initialize_cookie_t sc = xcb_sync_initialize(c, 3, 1);
    xcb_present_query_version_reply_t *pv = xcb_present_query_version_reply(c, pc, NULL);
    xcb_shm_query_version_reply_t *mv = xcb_shm_query_version_reply(c, mc, NULL);
    xcb_sync_initialize_reply_t *sv = xcb_sync_initialize_reply(c, sc, NULL);
    bool ok = pv && !pv->length && pv->major_version >= 1 &&
        mv && !mv->length && (mv->major_version > 1 || (mv->major_version == 1 && mv->minor_version >= 2)) &&
        sv && !sv->length && (sv->major_version > 3 || (sv->major_version == 3 && sv->minor_version >= 1));
    free(pv);
    free(mv);
    free(sv);
    return ok;
}

static bool raster_checked(raster *r, xcb_void_cookie_t cookie)
{
    xcb_generic_error_t *error = xcb_request_check(r->c, cookie);
    bool ok = !error && !xcb_connection_has_error(r->c);
    free(error);
    return ok;
}

static void raster_disconnect(raster *r)
{
    os_mutex_lock(&r->socket_lock);
    int fd = r->socket_fd;
    r->socket_fd = -1;
    os_mutex_unlock(&r->socket_lock);
    if (fd >= 0) os_waitset_remove(&r->waits, fd);
    /* Connection-owned resources are destroyed by the server, including
     * its mapping. If it is stopped it can still hold the old memfd.
     * The next connection will always have a different anonymous object. */
    if (r->c) xcb_disconnect(r->c);
    r->c = NULL;
    r->pixmap = XCB_NONE;
    os_shared_map_release(&r->image);
}

static render_rc raster_connect(raster *r)
{
    int screen;
    r->c = xcb_connect(r->target.u.x11.display_name, &screen);
    if (xcb_connection_has_error(r->c)) return RENDER_LOST;
    int fd = xcb_get_file_descriptor(r->c);
    os_mutex_lock(&r->socket_lock);
    r->socket_fd = fd;
    if (atomic_load_explicit(&r->control, memory_order_acquire) != RASTER_RUNNING)
        os_socket_abort(fd);
    os_mutex_unlock(&r->socket_lock);
    if (os_waitset_add(&r->waits, fd, OS_WAIT_IN, RASTER_SOCKET) != OS_OK) return RENDER_CAPACITY;
    if (screen != r->target.u.x11.screen || !raster_visual(xcb_get_setup(r->c), &r->target, screen) ||
        !raster_extensions(r))
        return xcb_connection_has_error(r->c) ? RENDER_LOST : RENDER_UNSUPPORTED;

    xcb_window_t w = r->target.u.x11.window;
    r->gc = xcb_generate_id(r->c);
    r->events = xcb_generate_id(r->c);
    r->segment = xcb_generate_id(r->c);
    r->fence = xcb_generate_id(r->c);
    if (!raster_checked(r, xcb_sync_create_fence_checked(r->c, w, r->fence, 1)))
        return xcb_connection_has_error(r->c) ? RENDER_LOST : RENDER_UNSUPPORTED;
    uint32_t watch = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    if (!raster_checked(r, xcb_create_gc_checked(r->c, r->gc, w, 0, NULL)) ||
        !raster_checked(r, xcb_change_window_attributes_checked(r->c, w, XCB_CW_EVENT_MASK, &watch)) ||
        !raster_checked(r, xcb_present_select_input_checked(r->c, r->events, w,
            XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY | XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY)))
        return RENDER_LOST;
    int shared_fd;
    if (os_shared_map_create(&r->image, r->image_bytes, &shared_fd) != OS_OK) return RENDER_CAPACITY;
    /* xcb consumes the descriptor; the local writable view is independent. */
    if (!raster_checked(r, xcb_shm_attach_fd_checked(r->c, r->segment, shared_fd, 1)))
        return xcb_connection_has_error(r->c) ? RENDER_LOST : RENDER_UNSUPPORTED;
    return RENDER_OK;
}

static render_rc raster_bind(void *state, const render_binding *b, const render_sheet *sheet)
{
    (void)sheet;
    raster *r = state;
    if (!render_tile_capacity(b->cell_width, b->cell_height, &r->tile_stride)) return RENDER_CAPACITY;
    if (r->pixmap == XCB_NONE || r->width != b->client_width || r->height != b->client_height) {
        if (r->pixmap != XCB_NONE) xcb_free_pixmap(r->c, r->pixmap);
        r->pixmap = xcb_generate_id(r->c);
        r->width = (uint16_t)b->client_width;
        r->height = (uint16_t)b->client_height;
        xcb_create_pixmap(r->c, r->target.u.x11.depth, r->pixmap, r->target.u.x11.window, r->width, r->height);
    }
    /* The protocol describes pitch in whole pixels, in a uint16_t. Use a
     * tight native staging view for a declared pitch it cannot express. */
    size_t words = b->target_stride / sizeof(uint32_t);
    r->pitch = b->target_stride % sizeof(uint32_t) || words > UINT16_MAX ? r->width : (uint16_t)words;
    return RENDER_OK;
}

static render_rc raster_install(void *state, size_t slot, render_delta d, const uint8_t *src)
{
    raster *r = state;
    memcpy(r->atlas + slot * r->tile_stride, src, (size_t)d.width * d.height);
    return RENDER_OK;
}

static render_rc raster_consume(void *state, const render_packet *p)
{
    raster *r = state;
    raster_scene s = {.binding = &p->binding, .scroll = p->offer.scroll, .atlas = r->atlas,
        .tile_stride = r->tile_stride, .background = p->offer.background,
        .alpha = r->target.u.x11.argb ? UINT32_C(0xff000000) : 0};
    render_rc rc = r->port->apply(r->port->scene, p, raster_install, r, &s.view);
    if (rc != RENDER_OK) return rc;
    uint32_t top = s.view.damage.y, end = top + s.view.damage.height;
    uint32_t *pixels = r->image.addr;
    for (uint32_t y = top; y < end; ++y) {
        if (s.view.line_frames[y] != p->id.frame) continue;
        if (atomic_load_explicit(&r->control, memory_order_relaxed) != RASTER_RUNNING) return RENDER_LOST;
        raster_draw_row(&s, y, pixels + (size_t)y * r->pitch, r->scratch, true);
    }
    xcb_connection_t *c = r->c;
    xcb_sync_reset_fence(c, r->fence);
    for (uint32_t y = top; y < end;) { /* one request per run of changed lines */
        uint32_t first = y;
        while (y < end && s.view.line_frames[y] == p->id.frame) ++y;
        if (y > first)
            xcb_shm_put_image(c, r->pixmap, r->gc, r->pitch, r->height, 0, (uint16_t)first, r->width,
                (uint16_t)(y - first), 0, (int16_t)first, r->target.u.x11.depth, XCB_IMAGE_FORMAT_Z_PIXMAP, 0,
                r->segment, 0);
        else ++y;
    }
    xcb_sync_trigger_fence(c, r->fence);
    xcb_present_pixmap(c, r->target.u.x11.window, r->pixmap, p->id.frame, XCB_NONE, XCB_NONE, 0, 0,
        XCB_NONE, r->fence, XCB_NONE, XCB_PRESENT_OPTION_COPY, 0, 0, 0, 0, NULL);
    xcb_sync_await_fence(c, 1, &r->fence);
    unsigned sequence = xcb_sync_query_fence(c, r->fence).sequence;
    if (xcb_flush(c) <= 0) return RENDER_LOST;
    r->flight = (raster_flight){.id = p->id, .issue_ns = os_now_ns(), .fence_sequence = sequence};
    return RENDER_OK;
}

static bool raster_event(raster *r, const xcb_generic_event_t *event)
{
    uint32_t window = r->target.u.x11.window;
    if (!event->response_type) return false;
    if (event->response_type == XCB_DESTROY_NOTIFY &&
        ((const xcb_destroy_notify_event_t *)event)->window == window) return false;
    if (!r->flight.issue_ns || event->response_type != XCB_GE_GENERIC) return true;
    const xcb_ge_generic_event_t *ge = (const xcb_ge_generic_event_t *)event;
    if (ge->extension != r->present_opcode) return true;
    raster_flight *f = &r->flight;
    switch (ge->event_type) {
    case XCB_PRESENT_COMPLETE_NOTIFY: {
        const xcb_present_complete_notify_event_t *e = (const void *)event;
        /* XGE length excludes the 32-byte wire header and xcb's inserted
         * full_sequence word. PresentComplete has just the extra MSC. */
        if (ge->length != 2 || e->event != r->events || e->window != window || e->serial != f->id.frame ||
            e->kind != XCB_PRESENT_COMPLETE_KIND_PIXMAP || f->display != RENDER_WAIT_DISPLAY) return true;
        /* target_msc=0 leaves the server's MSC unconstrained. NotifyMSC
         * events cannot satisfy this obligation, even with the same serial. */
        switch (e->mode) {
        case XCB_PRESENT_COMPLETE_MODE_COPY:
        case XCB_PRESENT_COMPLETE_MODE_FLIP:
        case XCB_PRESENT_COMPLETE_MODE_SUBOPTIMAL_COPY:
            f->display = RENDER_PRESENTED;
            break;
        case XCB_PRESENT_COMPLETE_MODE_SKIP: f->display = RENDER_DISCARDED; break;
        default: break;
        }
        break;
    }
    case XCB_PRESENT_IDLE_NOTIFY: {
        const xcb_present_idle_notify_event_t *e = (const void *)event;
        if (!ge->length && e->event == r->events && e->window == window && e->serial == f->id.frame &&
            e->pixmap == r->pixmap && e->idle_fence == XCB_NONE) f->idle = true;
        break;
    }
    default: break;
    }
    return true;
}

static bool raster_events(raster *r, bool queued)
{
    xcb_generic_event_t *event;
    while ((event = queued ? xcb_poll_for_queued_event(r->c) : xcb_poll_for_event(r->c))) {
        bool ok = raster_event(r, event);
        free(event);
        if (!ok) return false;
        if (r->flight.issue_ns && os_now_ns() >= r->flight.issue_ns + RASTER_WATCHDOG_NS)
            return false;
        if (atomic_load_explicit(&r->control, memory_order_relaxed) != RASTER_RUNNING) break;
    }
    return !xcb_connection_has_error(r->c);
}

static render_rc raster_poll(void *state, render_notice *out)
{
    raster *r = state;
    raster_flight *f = &r->flight;
    if (!raster_events(r, false)) return RENDER_LOST;
    if (!f->fence_ns) {
        void *wire = NULL;
        xcb_generic_error_t *error = NULL;
        if (xcb_poll_for_reply(r->c, f->fence_sequence, &wire, &error)) {
            xcb_sync_query_fence_reply_t *reply = wire;
            bool ok = !error && reply && !reply->length && reply->triggered == 1;
            free(error);
            free(reply);
            if (!ok) return RENDER_LOST;
            f->fence_ns = os_now_ns();
        }
    }
    /* Either read can queue data for the other stream without a new fd
     * wake. After checking the reply drain newly queued events without
     * reading the fd again, including earlier unchecked request errors. */
    if (!raster_events(r, true)) return RENDER_LOST;
    if (!f->fence_ns || !f->idle || f->display == RENDER_WAIT_DISPLAY || f->next == 3) return RENDER_WAIT;
    switch (f->next++) {
    case 0: *out = (render_notice){RENDER_NOTICE_ISSUED, f->id, RENDER_MONOTONIC, f->issue_ns}; break;
    case 1: *out = (render_notice){RENDER_NOTICE_DEVICE_DONE, f->id, RENDER_MONOTONIC, f->fence_ns}; break;
    case 2:
        /* Present UST is the server's clock and carries no clock-domain ID. */
        *out = (render_notice){f->display == RENDER_DISCARDED ? RENDER_NOTICE_DISCARDED :
            RENDER_NOTICE_PRESENTED, f->id, RENDER_UNTIMED, 0};
        break;
    }
    return RENDER_OK;
}

static void raster_publish(raster *r, const render_notice *notices, unsigned count)
{
    unsigned end = atomic_load_explicit(&r->written, memory_order_relaxed);
    unsigned next = atomic_load_explicit(&r->read, memory_order_acquire);
    ASSERT(end - next + count <= RASTER_FEEDBACK_CAP);
    for (unsigned i = 0; i < count; ++i) r->feedback[(end + i) % RASTER_FEEDBACK_CAP] = notices[i];
    atomic_store_explicit(&r->written, end + count, memory_order_release);
    os_wake_signal(r->port->ui_wake);
}

static bool raster_receive(void *state, render_notice *out)
{
    raster *r = state;
    unsigned pos = atomic_load_explicit(&r->read, memory_order_relaxed);
    if (pos == atomic_load_explicit(&r->written, memory_order_acquire)) return false;
    *out = r->feedback[pos % RASTER_FEEDBACK_CAP];
    atomic_store_explicit(&r->read, pos + 1, memory_order_release);
    return true;
}

static bool raster_wait(raster *r, uint64_t deadline)
{
    os_wait_event ev[2];
    size_t count;
    if (os_waitset_wait(&r->waits, deadline, ev, 2, &count) != OS_OK) return false;
    for (size_t i = 0; i < count; ++i)
        if (ev[i].tag == RASTER_SOCKET && ev[i].events & (OS_WAIT_ERR | OS_WAIT_HUP)) return false;
    return true;
}

static void raster_lose(raster *r, render_frame_id id)
{
    raster_disconnect(r);
    if (!id.epoch || id.epoch == r->failed_epoch ||
        atomic_load_explicit(&r->control, memory_order_acquire) != RASTER_RUNNING) return;
    r->failed_epoch = id.epoch;
    render_notice lost = {.kind = RENDER_NOTICE_LOST, .id = id};
    raster_publish(r, &lost, 1);
}

static void raster_frame(raster *r, const render_packet *p)
{
    render_frame_id id = p->id;
    r->epoch = id.epoch;
    render_notice batch[3];
    unsigned count = 0;
    render_rc rc = RENDER_LOST;
    if (id.epoch != r->failed_epoch &&
        atomic_load_explicit(&r->control, memory_order_acquire) == RASTER_RUNNING) {
        rc = r->c ? RENDER_OK : raster_connect(r);
        if (rc == RENDER_OK && p->sheet) rc = raster_bind(r, &p->binding, p->sheet);
        if (rc == RENDER_OK) rc = raster_consume(r, p);
        if (rc == RENDER_OK) {
            uint64_t deadline = r->flight.issue_ns + RASTER_WATCHDOG_NS;
            while (count < 3 && os_now_ns() < deadline) {
                os_wake_drain(r->port->wake);
                if (atomic_load_explicit(&r->control, memory_order_acquire) != RASTER_RUNNING) break;
                rc = raster_poll(r, &batch[count]);
                if (rc == RENDER_OK) {
                    ++count;
                } else if (rc != RENDER_WAIT || os_now_ns() >= deadline || !raster_wait(r, deadline)) {
                    break;
                }
            }
        }
    }
    r->flight = (raster_flight){0};
    render_driver_release(r->port);
    if (atomic_load_explicit(&r->control, memory_order_acquire) != RASTER_RUNNING) return;
    if (count == 3) raster_publish(r, batch, count);
    else raster_lose(r, id);
}

static void raster_owner(void *state)
{
    raster *r = state;
    render_rc rc = atomic_load_explicit(&r->control, memory_order_acquire) == RASTER_RUNNING ?
        raster_connect(r) : RENDER_LOST;
    if (rc != RENDER_OK) raster_disconnect(r);
    atomic_store_explicit(&r->startup, rc, memory_order_release);
    os_wake_signal(r->port->ui_wake);
    for (;;) {
        os_wake_drain(r->port->wake);
        switch (atomic_load_explicit(&r->control, memory_order_acquire)) {
        case RASTER_EXIT:
            raster_disconnect(r);
            return;
        case RASTER_STOPPING:
            raster_disconnect(r);
            r->epoch = 0;
            atomic_store_explicit(&r->control, RASTER_STOPPED, memory_order_release);
            os_wake_signal(r->port->ui_wake);
            continue;
        case RASTER_STOPPED: break;
        case RASTER_RUNNING: {
            const render_packet *p = render_driver_take(r->port);
            if (p) {
                raster_frame(r, p);
                continue;
            }
            if (r->c && !raster_events(r, false)) {
                raster_lose(r, (render_frame_id){.epoch = r->epoch});
                continue;
            }
            break;
        }
        }
        if (!raster_wait(r, OS_DEADLINE_NEVER)) raster_lose(r, (render_frame_id){.epoch = r->epoch});
    }
}

static void raster_close(void *state)
{
    raster *r = state;
    atomic_store_explicit(&r->control, RASTER_EXIT, memory_order_release);
    os_wake_signal(r->port->wake);
    os_err joined = os_thread_join(&r->owner);
    ASSERT(joined == OS_OK);
    os_waitset_close(&r->waits);
    os_mutex_destroy(&r->socket_lock);
}

static render_rc raster_open(void **state, base_arena *a, const render_setup *setup, render_driver_port *port)
{
    raster *r = *state;
    if (!r) {
        plat_native_target target;
        if (plat_native_target_get(setup->native, &target).code != PLAT_OK || target.backend != PLAT_X11)
            return RENDER_UNSUPPORTED;
        render_limits l = raster_caps(setup).limits;
        if (!l.target_bytes || !l.client_width || !l.client_height) return RENDER_CAPACITY;
        r = base_arena_alloc(a, sizeof *r, _Alignof(raster));
        if (!r) return RENDER_CAPACITY;
        memset(r, 0, sizeof *r);
        r->port = port;
        r->target = target;
        r->socket_fd = -1;
        r->image_bytes = l.target_bytes;
        r->atlas = base_arena_alloc(a, l.atlas_bytes, 1);
        r->scratch = base_arena_alloc(a, l.client_width * sizeof *r->scratch, _Alignof(uint32_t));
        if (!r->atlas || !r->scratch || os_mutex_init(&r->socket_lock) != OS_OK) return RENDER_CAPACITY;
        memset(r->atlas, 0, l.atlas_bytes);
        memset(r->scratch, 0, l.client_width * sizeof *r->scratch);
        r->waits = (os_waitset)OS_WAITSET_INIT;
        atomic_init(&r->startup, RENDER_WAIT);
        atomic_init(&r->control, RASTER_RUNNING);
        atomic_init(&r->read, 0);
        atomic_init(&r->written, 0);
        if (os_waitset_init(&r->waits) != OS_OK ||
            os_waitset_add(&r->waits, os_wake_fd(port->wake), OS_WAIT_IN, RASTER_WAKE) != OS_OK ||
            os_thread_start(&r->owner, raster_owner, r) != OS_OK) {
            os_waitset_close(&r->waits);
            os_mutex_destroy(&r->socket_lock);
            return RENDER_CAPACITY;
        }
        port->feedback = (render_feedback){r, raster_receive};
        *state = r;
    }
    render_rc rc = atomic_load_explicit(&r->startup, memory_order_acquire);
    if (rc != RENDER_OK && rc != RENDER_WAIT) {
        raster_close(r);
        *state = NULL;
    }
    return rc;
}

static render_rc raster_quiesce(void *state, render_quiescence mode)
{
    raster *r = state;
    if (mode == RENDER_RETIRE_FRAME) return render_driver_borrowed(r->port) ? RENDER_WAIT : RENDER_OK;
    switch (atomic_load_explicit(&r->control, memory_order_acquire)) {
    case RASTER_RUNNING:
        atomic_store_explicit(&r->control, RASTER_STOPPING, memory_order_release);
        os_mutex_lock(&r->socket_lock);
        /* STOP invalidates every observation from this connection. Shut it
         * down now to interrupt a libxcb wait, with no round trip on UI. */
        if (r->socket_fd >= 0) os_socket_abort(r->socket_fd);
        os_mutex_unlock(&r->socket_lock);
        os_wake_signal(r->port->wake);
        return RENDER_WAIT;
    case RASTER_STOPPING: return RENDER_WAIT;
    case RASTER_STOPPED:
        atomic_store_explicit(&r->read, atomic_load_explicit(&r->written, memory_order_acquire),
                              memory_order_relaxed);
        atomic_store_explicit(&r->control, RASTER_RUNNING, memory_order_release);
        return RENDER_OK;
    case RASTER_EXIT: return RENDER_OK;
    }
    return RENDER_INVALID;
}

render_driver render_driver_xshm(void)
{
    static const render_driver_ops ops = {
        raster_caps, raster_open, raster_bind, raster_consume, raster_poll, raster_quiesce, raster_close
    };
    return (render_driver){&ops};
}
