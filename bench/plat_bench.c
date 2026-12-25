#include "../tests/plat_fixture.h"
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

static void sample(plat *p, fake_input_fn fake, const char *name, bool idle)
{
    uint64_t latency[PLAT_BENCH_SAMPLES];
    int fd = plat_ready_fd(p, PLAT_ORDERED_READY);
    os_waitset wait = OS_WAITSET_INIT;
    REQUIRE(os_waitset_init(&wait) == OS_OK);
    REQUIRE(os_waitset_add(&wait, fd, OS_WAIT_IN, 1) == OS_OK);
    for (size_t i = 0; i < PLAT_BENCH_SAMPLES; i++) {
        if (idle) os_sleep_ns(PLAT_BENCH_IDLE);
        press(fake, true);
        uint64_t deadline = os_now_ns() + F_LIMIT, wake;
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
        REQUIRE(e.u.key.action == PLAT_PRESS && e.t0_ns <= wake);
        latency[i] = wake - e.t0_ns;
        press(fake, false);
        REQUIRE(f_find(p, PLAT_EV_KEY).u.key.action == PLAT_RELEASE);
    }
    os_waitset_close(&wait);
    qsort(latency, PLAT_BENCH_SAMPLES, sizeof latency[0], compare);
    printf("plat ingress to UI wake %s (%d samples) p50=%" PRIu64 " ns p99=%" PRIu64 " ns\n",
           name, PLAT_BENCH_SAMPLES, latency[49], latency[98]);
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
