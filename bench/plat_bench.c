#include "../tests/plat_fixture.h"
#include "plat/plat_owner.h"
#include <inttypes.h>
#include <dlfcn.h>

/* E: 100 samples give a nearest-rank p99 with one observation above that rank. The signed idle scenario waits one second per sample.
 * A36: this job creates no data files. Run it with stdout/stderr redirected
 * to a bounded log if retaining output. */
enum { PLAT_BENCH_SAMPLES = 100 };
#define PLAT_BENCH_IDLE UINT64_C(1000000000)

static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

typedef xcb_void_cookie_t (*fake_input_fn)(xcb_connection_t *, uint8_t, uint8_t, uint32_t,
                                           xcb_window_t, int16_t, int16_t, uint8_t);

static void press(fake_input_fn fake, bool down)
{
    (void)fake(f_x, down ? XCB_KEY_PRESS : XCB_KEY_RELEASE, 38, XCB_CURRENT_TIME, f_root, 0, 0, 0);
    REQUIRE(xcb_flush(f_x) > 0);
}

/* Bench-only link wraps. The socket tag is X11_SOCKET in the window owner's
 * wait set. The benchmark UI uses tag 1, so a wake tagged 2 is the X socket. */
enum { PLAT_BENCH_SOCKET_TAG = 2 };
static _Thread_local uint64_t socket_ready;
static _Atomic uint64_t key_ready, handoff;

os_err __real_os_waitset_wait(os_waitset *, uint64_t, os_wait_event *, size_t, size_t *);
os_err __wrap_os_waitset_wait(os_waitset *, uint64_t, os_wait_event *, size_t, size_t *);
os_err __wrap_os_waitset_wait(os_waitset *set, uint64_t ns, os_wait_event *ev, size_t cap, size_t *n)
{
    os_err r = __real_os_waitset_wait(set, ns, ev, cap, n);
    if (r == OS_OK) {
        for (size_t i = 0; i < *n; i++)
            if (ev[i].tag == PLAT_BENCH_SOCKET_TAG && (ev[i].events & OS_WAIT_IN)) socket_ready = os_now_ns();
    }
    return r;
}

void __real_plat_owner_event(plat *, plat_event);
void __wrap_plat_owner_event(plat *, plat_event);
void __wrap_plat_owner_event(plat *p, plat_event e)
{
    if (e.kind == PLAT_EV_KEY && e.u.key.action == PLAT_PRESS) {
        atomic_store(&key_ready, socket_ready);
        atomic_store(&handoff, os_now_ns());
    }
    __real_plat_owner_event(p, e);
}

static void report(const char *scenario, const char *segment, uint64_t *samples, size_t n)
{
    if (!n) {
        printf("plat %s %s (no socket wake samples)\n", scenario, segment);
        return;
    }
    qsort(samples, n, sizeof samples[0], compare);
    /* P: nearest-rank percentiles, zero-based indices. */
    printf("plat %s %s (%zu samples) p50=%" PRIu64 " ns p99=%" PRIu64 " ns\n",
           scenario, segment, n, samples[(n * 50 + 99) / 100 - 1], samples[(n * 99 + 99) / 100 - 1]);
}

static void sample(plat *p, fake_input_fn fake, const char *name, bool idle)
{
    uint64_t ingress_ui[PLAT_BENCH_SAMPLES], server[PLAT_BENCH_SAMPLES], owner_wake[PLAT_BENCH_SAMPLES],
             owner_service[PLAT_BENCH_SAMPLES], ui_wake[PLAT_BENCH_SAMPLES], submit_owner[PLAT_BENCH_SAMPLES];
    size_t blocked = 0;
    int fd = plat_ready_fd(p, PLAT_ORDERED_READY);
    os_waitset wait = OS_WAITSET_INIT;
    REQUIRE(os_waitset_init(&wait) == OS_OK);
    REQUIRE(os_waitset_add(&wait, fd, OS_WAIT_IN, 1) == OS_OK);
    for (size_t i = 0; i < PLAT_BENCH_SAMPLES; i++) {
        if (idle) os_sleep_ns(PLAT_BENCH_IDLE);
        uint64_t sent = os_now_ns();
        press(fake, true);
        uint64_t deadline = sent + F_LIMIT, wake;
        plat_event e;
        for (;;) {
            os_wait_event ev;
            size_t n;
            REQUIRE(os_waitset_wait(&wait, deadline, &ev, 1, &n) == OS_OK && n == 1);
            wake = os_now_ns();
            plat_result r = plat_poll(p, &e);
            if (r.code == PLAT_OK && e.kind == PLAT_EV_KEY) break;
            REQUIRE((r.code == PLAT_OK || r.code == PLAT_EMPTY) && os_now_ns() < deadline);
        }
        uint64_t publish = atomic_load(&handoff);
        uint64_t ready = atomic_load(&key_ready);
        REQUIRE(e.u.key.action == PLAT_PRESS && e.t0_ns <= wake && publish >= sent && wake >= publish);
        ingress_ui[i] = wake - e.t0_ns;
        submit_owner[i] = publish - sent;
        ui_wake[i] = wake - publish;
        if (ready >= sent && ready <= publish) {
            /* The native X stamp has millisecond resolution. Project it
             * into the measured submit-to-ready interval for this split. */
            uint64_t native = e.t0_ns < sent ? sent : e.t0_ns > ready ? ready : e.t0_ns;
            server[blocked] = native - sent;
            owner_wake[blocked] = ready - native;
            owner_service[blocked++] = publish - ready;
        }
        press(fake, false);
        REQUIRE(f_find(p, PLAT_EV_KEY).u.key.action == PLAT_RELEASE);
    }
    os_waitset_close(&wait);
    report(name, "mapped ingress to UI wake", ingress_ui, PLAT_BENCH_SAMPLES);
    report(name, "XTEST submit to owner handoff", submit_owner, PLAT_BENCH_SAMPLES);
    report(name, "XTEST submit to X server event (estimated)", server, blocked);
    report(name, "X server event to owner wake (estimated)", owner_wake, blocked);
    report(name, "owner wake to event handoff", owner_service, blocked);
    report(name, "event handoff to UI wake", ui_wake, PLAT_BENCH_SAMPLES);
}

int main(void)
{
    f_init();
    plat *p = f_open();
    (void)f_next(p);
    void *xtest = dlopen("libxcb-xtest.so.0", RTLD_NOW | RTLD_LOCAL);
    REQUIRE(xtest);
    void *symbol = dlsym(xtest, "xcb_test_fake_input");
    fake_input_fn fake;
    memcpy(&fake, &symbol, sizeof fake);
    REQUIRE(fake);
    REQUIRE(plat_window(p, &(plat_window_cmd){.op = PLAT_MAP}).code == PLAT_OK);
    (void)f_find(p, PLAT_EV_EXPOSE);
    xcb_generic_error_t *e = xcb_request_check(f_x,
        xcb_set_input_focus_checked(f_x, XCB_INPUT_FOCUS_PARENT, f_window, XCB_CURRENT_TIME));
    REQUIRE(!e);
    (void)f_find(p, PLAT_EV_FOCUS);

    plat_event pending;
    while (plat_poll(p, &pending).code == PLAT_OK) {}
    sample(p, fake, "ordinary (XTEST)", false);
    sample(p, fake, "after 1 s idle (XTEST)", true);
    (void)dlclose(xtest);
    f_close(&p);
    f_fini();
}
