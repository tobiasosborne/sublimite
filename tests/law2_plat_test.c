#include "plat_fixture.h"
#include "base/base.h"

int main(void)
{
    REQUIRE(base_malloc_guard_active());
    f_init();
    plat *p = f_open();
    (void)f_next(p);

    /* G: one full FIFO plus another full window of native input. Send it
     * all before opening the guard. The owner cannot read the second batch
     * until plat_poll returns ordinary credits. */
    f_fill();
    f_owner_idle(1);
    f_fill();
    os_waitset ws = OS_WAITSET_INIT;
    REQUIRE(os_waitset_init(&ws) == OS_OK);
    REQUIRE(os_waitset_add(&ws, plat_ready_fd(p, PLAT_ORDERED_READY), OS_WAIT_IN, 1) == OS_OK);
    size_t other;
    uint64_t end = os_now_ns() + F_LIMIT;
    base_malloc_guard_begin();
    for (unsigned i = 0; i < 2 * F_CREDITS;) {
        plat_event e;
        plat_result r = plat_poll(p, &e);
        if (r.code == PLAT_OK) {
            REQUIRE(e.kind == PLAT_EV_BUTTON && e.u.pointer.x_px == (int32_t)(i % F_CREDITS));
            i++;
        } else {
            os_wait_event ev;
            size_t n;
            REQUIRE(r.code == PLAT_EMPTY && os_now_ns() < end);
            REQUIRE(os_waitset_wait(&ws, end, &ev, 1, &n) == OS_OK && n == 1);
        }
    }
    plat_event e;
    REQUIRE(plat_poll(p, &e).code == PLAT_EMPTY);
    size_t ui = base_malloc_guard_end(&other);
    printf("law2 plat: UI allocations=%zu, X11 owner allocations=%zu\n", ui, other);
    REQUIRE(ui == 0 && other > 0);
    os_waitset_close(&ws);
    f_close(&p);
    f_fini();
}
