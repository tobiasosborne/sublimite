#include "raster_fixture.h"
#include "raster/raster_kernel.h"
#include <dirent.h>
#include <xcb/present.h>
#include <xcb/shm.h>
#include <xcb/sync.h>
#include <xcb/xcbext.h>

/* Each script is armed between flights. Only the presentation owner uses
 * the saved event and sequence. Atomic markers give the test phase gates. */
typedef enum injection {
    CLEAN, FOREIGN, EARLY_SKIP, LATE_SKIP, MISSING, REAL_TIMEOUT, BAD_REQUEST,
    DRAW_GATE, FENCE_GATE, CLOSE_GATE, OLD_SHM, BAD_FENCE
} injection;
enum { RF_LINES = 2 * RF_ROWS * RF_H }; /* more lines than any window of this test */
static _Atomic injection script;
static _Atomic bool reached, proceed;
static _Thread_local bool presenter, delivered, fence_read, expire;
static _Thread_local unsigned fence_seq, copies;
static _Thread_local xcb_present_complete_notify_event_t completion;

xcb_void_cookie_t __real_xcb_present_select_input_checked(xcb_connection_t *, xcb_present_event_t,
                                                          xcb_window_t, uint32_t);
xcb_void_cookie_t __wrap_xcb_present_select_input_checked(xcb_connection_t *c, xcb_present_event_t id,
                                                          xcb_window_t w, uint32_t mask)
{
    presenter = true;
    return __real_xcb_present_select_input_checked(c, id, w, mask);
}

xcb_shm_query_version_reply_t *__real_xcb_shm_query_version_reply(xcb_connection_t *,
    xcb_shm_query_version_cookie_t, xcb_generic_error_t **);
xcb_shm_query_version_reply_t *__wrap_xcb_shm_query_version_reply(xcb_connection_t *c,
    xcb_shm_query_version_cookie_t cookie, xcb_generic_error_t **err)
{
    xcb_shm_query_version_reply_t *r = __real_xcb_shm_query_version_reply(c, cookie, err);
    if (r && atomic_load(&script) == OLD_SHM) {
        r->major_version = 1;
        r->minor_version = 1;
    }
    return r;
}

static void gate(void)
{
    uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
    atomic_store(&reached, true);
    while (!atomic_load(&proceed)) {
        ASSERT(os_now_ns() < deadline);
        os_sleep_ns(UINT64_C(1000000)); /* P: test phase wait checks at waitset granularity. */
    }
}

void __real_xcb_disconnect(xcb_connection_t *);
void __wrap_xcb_disconnect(xcb_connection_t *c)
{
    if (presenter && atomic_load(&script) == CLOSE_GATE) gate();
    __real_xcb_disconnect(c);
}

/* Of the last frame, by window line: how often each was drawn and sent. The
 * owner writes them before its notices and the test reads them after. */
static unsigned drawn[RF_LINES], sent[RF_LINES];

void __real_raster_draw_row(const raster_scene *, uint32_t, uint32_t *, uint32_t *, bool);
void __wrap_raster_draw_row(const raster_scene *s, uint32_t y, uint32_t *dst, uint32_t *tmp, bool sse2)
{
    if (atomic_load(&script) == DRAW_GATE && !atomic_load(&reached)) gate();
    ASSERT(y < RF_LINES);
    ++drawn[y];
    __real_raster_draw_row(s, y, dst, tmp, sse2);
}

xcb_void_cookie_t __real_xcb_shm_put_image(xcb_connection_t *, xcb_drawable_t, xcb_gcontext_t, uint16_t, uint16_t,
    uint16_t, uint16_t, uint16_t, uint16_t, int16_t, int16_t, uint8_t, uint8_t, uint8_t, xcb_shm_seg_t, uint32_t);
xcb_void_cookie_t __wrap_xcb_shm_put_image(xcb_connection_t *c, xcb_drawable_t to, xcb_gcontext_t gc,
    uint16_t total_w, uint16_t total_h, uint16_t sx, uint16_t sy, uint16_t w, uint16_t h, int16_t x, int16_t y,
    uint8_t depth, uint8_t format, uint8_t event, xcb_shm_seg_t segment, uint32_t offset)
{
    ASSERT(sx == 0 && x == 0 && y == (int16_t)sy && h && (uint32_t)sy + h <= RF_LINES);
    for (uint32_t i = sy; i < (uint32_t)sy + h; ++i) ++sent[i];
    return __real_xcb_shm_put_image(c, to, gc, total_w, total_h, sx, sy, w, h, x, y, depth, format, event,
                                    segment, offset);
}

xcb_sync_query_fence_cookie_t __real_xcb_sync_query_fence(xcb_connection_t *, xcb_sync_fence_t);
xcb_sync_query_fence_cookie_t __wrap_xcb_sync_query_fence(xcb_connection_t *c, xcb_sync_fence_t f)
{
    fence_read = delivered = expire = false;
    copies = 0;
    if (atomic_load(&script) == FENCE_GATE) gate();
    if (atomic_load(&script) == BAD_REQUEST) f = XCB_NONE;
    xcb_sync_query_fence_cookie_t cookie = __real_xcb_sync_query_fence(c, f);
    fence_seq = cookie.sequence;
    return cookie;
}

int __real_xcb_poll_for_reply(xcb_connection_t *, unsigned, void **, xcb_generic_error_t **);
int __wrap_xcb_poll_for_reply(xcb_connection_t *c, unsigned seq, void **reply, xcb_generic_error_t **e)
{
    if (presenter && seq == fence_seq && atomic_load(&script) == EARLY_SKIP && !delivered) return 0;
    int rc = __real_xcb_poll_for_reply(c, seq, reply, e);
    if (presenter && seq == fence_seq && rc && *reply) {
        fence_read = true;
        if (atomic_load(&script) == BAD_FENCE) ((xcb_sync_query_fence_reply_t *)*reply)->length = 1;
    }
    return rc;
}

uint64_t __real_os_now_ns(void);
uint64_t __wrap_os_now_ns(void)
{
    /* Accelerated repetitions jump beyond the signed 3 s deadline once the
     * intake wrapper has actually suppressed a real Complete event. */
    return __real_os_now_ns() + (expire ? UINT64_C(4000000000) : 0);
}

static xcb_generic_event_t *copy_completion(void)
{
    void *p = malloc(sizeof completion);
    ASSERT(p);
    memcpy(p, &completion, sizeof completion);
    return p;
}

static xcb_generic_event_t *poll_event(xcb_connection_t *c, xcb_generic_event_t *(*poller)(xcb_connection_t *))
{
    if (!presenter) return poller(c);
    injection inject = atomic_load(&script);
    if (inject == LATE_SKIP && copies && fence_read) {
        copies = 0;
        return copy_completion();
    }
    if (inject == FOREIGN && copies) {
        xcb_generic_event_t *event = copy_completion();
        xcb_present_complete_notify_event_t *p = (void *)event;
        switch (copies--) {
        case 6: --p->serial; p->mode = XCB_PRESENT_COMPLETE_MODE_SKIP; break;
        case 5: ++p->window; p->mode = XCB_PRESENT_COMPLETE_MODE_SKIP; break;
        case 4: ++p->event; p->mode = XCB_PRESENT_COMPLETE_MODE_SKIP; break;
        case 3: {
            xcb_generic_event_t *short_event = malloc(sizeof *short_event);
            ASSERT(short_event);
            p->length = 0;
            p->mode = XCB_PRESENT_COMPLETE_MODE_SKIP;
            memcpy(short_event, p, sizeof *short_event);
            free(event);
            return short_event;
        }
        case 2: break; /* genuine event */
        case 1: p->mode = XCB_PRESENT_COMPLETE_MODE_SKIP; break; /* duplicate after real */
        }
        return event;
    }
    xcb_generic_event_t *event = poller(c);
    const xcb_ge_generic_event_t *g = (const void *)event;
    if (!event || event->response_type != XCB_GE_GENERIC || g->length != 2 ||
        g->event_type != XCB_PRESENT_COMPLETE_NOTIFY) return event;
    xcb_present_complete_notify_event_t *p = (void *)event;
    switch (inject) {
    case EARLY_SKIP:
        ASSERT(!fence_read);
        delivered = true;
        p->mode = XCB_PRESENT_COMPLETE_MODE_SKIP;
        break;
    case LATE_SKIP:
        p->mode = XCB_PRESENT_COMPLETE_MODE_SKIP;
        if (!fence_read) {
            completion = *p;
            copies = 1;
            free(event);
            return poll_event(c, poller);
        }
        break;
    case FOREIGN:
        completion = *p;
        copies = 6;
        p->window++;
        p->mode = XCB_PRESENT_COMPLETE_MODE_SKIP;
        break;
    case MISSING: case REAL_TIMEOUT:
        expire = inject == MISSING;
        free(event);
        return poll_event(c, poller);
    case CLEAN: case BAD_REQUEST: case DRAW_GATE: case FENCE_GATE: case CLOSE_GATE: case OLD_SHM: case BAD_FENCE:
        break;
    }
    return event;
}

xcb_generic_event_t *__real_xcb_poll_for_event(xcb_connection_t *);
xcb_generic_event_t *__wrap_xcb_poll_for_event(xcb_connection_t *c)
{
    return poll_event(c, __real_xcb_poll_for_event);
}

xcb_generic_event_t *__real_xcb_poll_for_queued_event(xcb_connection_t *);
xcb_generic_event_t *__wrap_xcb_poll_for_queued_event(xcb_connection_t *c)
{
    return poll_event(c, __real_xcb_poll_for_queued_event);
}

static void arm(injection s)
{
    atomic_store(&proceed, false);
    atomic_store(&reached, false);
    atomic_store(&script, s);
}

static void submit(render_fixture *f, render_mode mode)
{
    rf_offer(f, mode);
    if (atomic_load(&script) == DRAW_GATE) f->offer.layer_damage = (render_rect){0, 0, 1, 1};
    render_frame_id id;
    ASSERT(rf_submit(f, &id, NULL) == RENDER_OK);
}

static void rebind(render_fixture *f)
{
    uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
    render_rc rc;
    do {
        os_wake_drain(&f->wake);
        rc = render_bind(f->r, &f->binding, &f->sheet, NULL);
        if (rc == RENDER_WAIT) ASSERT(rf_wait_wake(&f->wake, deadline));
    } while (rc == RENDER_WAIT || rc == RENDER_MORE);
    ASSERT(rc == RENDER_OK);
}

static void run_frame(render_fixture *f, render_mode mode, injection s, render_notice_kind want)
{
    arm(s);
    submit(f, mode);
    render_counters counts = raster_finish(f, want);
    if (want == RENDER_NOTICE_DISCARDED) ASSERT(counts.presentation == RENDER_DISCARDED && !counts.t6);
    if (want == RENDER_NOTICE_PRESENTED) ASSERT(counts.presentation == RENDER_PRESENTED);
}

/* Submits the offer and requires that just the lines of these rectangles were
 * drawn and sent, each once. */
static void only(render_fixture *f, const render_rect *areas, size_t count)
{
    memset(drawn, 0, sizeof drawn);
    memset(sent, 0, sizeof sent);
    render_frame_id id;
    ASSERT(rf_submit(f, &id, NULL) == RENDER_OK);
    (void)raster_finish(f, RENDER_NOTICE_PRESENTED);
    for (uint32_t y = 0; y < RF_LINES; ++y) {
        unsigned want = 0;
        for (size_t i = 0; i < count; ++i) want |= y >= areas[i].y && y - areas[i].y < areas[i].height;
        if (drawn[y] != want || sent[y] != want)
            fprintf(stderr, "line %u: drawn %u, sent %u, wanted %u\n", y, drawn[y], sent[y], want);
        ASSERT(drawn[y] == want && sent[y] == want);
    }
}

/* A frame costs what changed, not what lies between two changes (v2-dvw). */
static void offer_still(render_fixture *f, render_mode mode)
{
    rf_offer(f, mode);
    f->offer.scroll.origin_y_q8 = 0; /* whole pixels: a row covers its own lines alone */
}

static void damage(render_fixture *f)
{
    arm(CLEAN);
    uint32_t height = f->binding.client_height;
    ASSERT(height <= RF_LINES && RF_ROWS >= 3);
    offer_still(f, RENDER_FULL);
    only(f, &(render_rect){0, 0, 1, height}, 1);

    /* the caret leaves the first row for the last */
    const uint32_t last = RF_ROWS - 1;
    offer_still(f, RENDER_PATCH);
    f->offer.run_count = 2;
    f->runs[0] = (render_strip){0, 1};
    f->runs[1] = (render_strip){last, 1};
    only(f, (const render_rect[]){{0, 0, 1, RF_H}, {0, last * RF_H, 1, RF_H}}, 2);

    /* a region appears, moves and goes: its old and its new place */
    offer_still(f, RENDER_PATCH);
    f->offer.region = RENDER_REPLACE;
    render_rect first = f->region.rect;
    first.y = 0;
    f->region.rect = first;
    only(f, &first, 1);
    render_rect second = first;
    second.y = height - second.height;
    ASSERT(second.y > first.height);
    offer_still(f, RENDER_PATCH);
    f->offer.region = RENDER_REPLACE;
    f->region.rect = second;
    only(f, (const render_rect[]){first, second}, 2);
    offer_still(f, RENDER_PATCH);
    f->offer.region = RENDER_REMOVE;
    f->offer.run_count = 1;
    f->runs[0] = (render_strip){0, 1};
    only(f, (const render_rect[]){{0, 0, 1, RF_H}, second}, 2);

    /* a row and an area of the layers */
    offer_still(f, RENDER_PATCH);
    f->offer.run_count = 1;
    f->runs[0] = (render_strip){last, 1};
    f->offer.layer_damage = (render_rect){0, 1, 1, 1};
    only(f, (const render_rect[]){{0, 1, 1, 1}, {0, last * RF_H, 1, RF_H}}, 2);

    /* nothing changed: nothing drawn or sent, and the frame still ends */
    offer_still(f, RENDER_PATCH);
    only(f, NULL, 0);
}

static size_t count_fds(void)
{
    size_t n = 0;
    DIR *dir = opendir("/proc/self/fd");
    ASSERT(dir);
    while (readdir(dir)) {
        ++n;
    }
    ASSERT(closedir(dir) == 0);
    return n;
}

static size_t count_maps(size_t *shared)
{
    size_t n = 0;
    *shared = 0;
    FILE *maps = fopen("/proc/self/maps", "r");
    ASSERT(maps);
    char line[1024];
    while (fgets(line, sizeof line, maps)) {
        if (strstr(line, "/memfd:sublimite-v2-shared")) ++*shared;
        ++n;
    }
    ASSERT(!ferror(maps) && fclose(maps) == 0);
    return n;
}

static void cycles(raster_fixture *x)
{
    /* Warm libxcb and the libc/TSan thread cache before taking the baseline. */
    ASSERT(raster_fixture_open(x) == RENDER_OK);
    raster_fixture_close(x);
    size_t fd = count_fds(), shared_before, shared_after;
    size_t before = count_maps(&shared_before);
    /* Acceptance requires 100 native connection/mapping lifetimes. */
    for (unsigned i = 0; i < 100; ++i) {
        ASSERT(raster_fixture_open(x) == RENDER_OK);
        raster_fixture_close(x);
    }
    size_t after = count_maps(&shared_after);
    ASSERT(count_fds() == fd && shared_before == 0 && shared_after == 0);
    if (!OS_SAN_CHECKS) ASSERT(before == after);
    printf("raster transport: maps %zu -> %zu, shared maps 0 -> 0, fds %zu -> %zu\n", before, after, fd, fd);
}

static void signal_server(int sig)
{
    ASSERT(xvfb_pid > 0 && kill(xvfb_pid, sig) == 0);
    if (sig == SIGCONT) return;
    int status;
    pid_t pid;
    do { pid = waitpid(xvfb_pid, &status, sig == SIGSTOP ? WUNTRACED : 0); } while (pid < 0 && errno == EINTR);
    ASSERT(pid == xvfb_pid);
    if (sig == SIGSTOP) ASSERT(WIFSTOPPED(status));
    else {
        ASSERT((WIFEXITED(status) && WEXITSTATUS(status) == 0) ||
               (WIFSIGNALED(status) && WTERMSIG(status) == sig));
        xvfb_pid = 0;
    }
}

static void started_gate(void)
{
    uint64_t deadline = os_now_ns() + RF_OWNER_DEADLINE_NS;
    while (!atomic_load(&reached)) {
        ASSERT(os_now_ns() < deadline);
        os_sleep_ns(UINT64_C(1000000));
    }
}

static void stop_case(raster_fixture *x, injection s, bool gone)
{
    render_fixture *f = &x->f;
    arm(s);
    bool active = s == DRAW_GATE || s == FENCE_GATE;
    if (active) {
        submit(f, RENDER_PATCH);
        started_gate();
    }
    if (s == CLOSE_GATE) {
        os_wake_drain(&f->wake);
        ASSERT(render_close(f->r) == RENDER_WAIT);
        started_gate();
    }
    signal_server(gone ? SIGTERM : SIGSTOP);
    if (active || s == CLOSE_GATE) atomic_store(&proceed, true);
    if (gone && s != CLOSE_GATE) {
        (void)raster_finish(f, RENDER_NOTICE_LOST);
        raster_fixture_close(x);
    } else {
        /* PE2 bounds the handoff while the server is still stopped. */
        uint64_t start = os_now_ns();
        raster_fixture_close(x);
        ASSERT(os_now_ns() - start < UINT64_C(1000000000));
        if (!gone) signal_server(SIGCONT);
    }
}

static void open_frame(raster_fixture *x)
{
    arm(CLEAN);
    ASSERT(raster_fixture_open(x) == RENDER_OK);
    rebind(&x->f);
    run_frame(&x->f, RENDER_FULL, CLEAN, RENDER_NOTICE_PRESENTED);
}

int main(int argc, char **argv)
{
    bool real_timeout = argc == 2 && !strcmp(argv[1], "real-watchdog");
    ASSERT(argc == 1 || real_timeout);
    raster_fixture_server();
    raster_fixture x = {0};
    raster_fixture_window(&x);
    arm(OLD_SHM);
    ASSERT(raster_fixture_open(&x) == RENDER_UNSUPPORTED && !x.f.r);
    arm(CLEAN);
    if (real_timeout) {
        ASSERT(raster_fixture_open(&x) == RENDER_OK);
        rebind(&x.f);
        run_frame(&x.f, RENDER_FULL, REAL_TIMEOUT, RENDER_NOTICE_LOST);
        rebind(&x.f);
        run_frame(&x.f, RENDER_FULL, CLEAN, RENDER_NOTICE_PRESENTED);
        arm(FENCE_GATE);
        submit(&x.f, RENDER_PATCH);
        started_gate();
        signal_server(SIGSTOP);
        atomic_store(&proceed, true);
        (void)raster_finish(&x.f, RENDER_NOTICE_LOST);
        signal_server(SIGCONT);
        rebind(&x.f);
        run_frame(&x.f, RENDER_FULL, CLEAN, RENDER_NOTICE_PRESENTED);
        raster_fixture_release(&x);
        return 0;
    }
    cycles(&x);
    ASSERT(raster_fixture_open(&x) == RENDER_OK);
    rebind(&x.f);
    run_frame(&x.f, RENDER_FULL, CLEAN, RENDER_NOTICE_PRESENTED);
    damage(&x.f);
    run_frame(&x.f, RENDER_FULL, CLEAN, RENDER_NOTICE_PRESENTED);
    run_frame(&x.f, RENDER_PATCH, EARLY_SKIP, RENDER_NOTICE_DISCARDED);
    run_frame(&x.f, RENDER_PATCH, LATE_SKIP, RENDER_NOTICE_DISCARDED);
    run_frame(&x.f, RENDER_PATCH, FOREIGN, RENDER_NOTICE_PRESENTED);
    run_frame(&x.f, RENDER_PATCH, MISSING, RENDER_NOTICE_LOST);
    rebind(&x.f);
    run_frame(&x.f, RENDER_FULL, BAD_REQUEST, RENDER_NOTICE_LOST);
    rebind(&x.f);
    run_frame(&x.f, RENDER_FULL, BAD_FENCE, RENDER_NOTICE_LOST);
    rebind(&x.f);
    run_frame(&x.f, RENDER_FULL, CLEAN, RENDER_NOTICE_PRESENTED);
    const injection phases[] = {CLEAN, DRAW_GATE, FENCE_GATE, CLOSE_GATE};
    for (size_t i = 0; i < sizeof phases / sizeof phases[0]; ++i) {
        stop_case(&x, phases[i], false);
        open_frame(&x);
        stop_case(&x, phases[i], true);
        raster_fixture_release(&x);
        if (i + 1 < sizeof phases / sizeof phases[0]) {
            ASSERT(xvfb_start());
            raster_fixture_window(&x);
            open_frame(&x);
        }
    }
    puts("raster_transport_test: event authentication, loss/rebind, stopped close and resource cycles");
    return 0;
}
