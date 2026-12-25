#include "plat_fixture.h"
#include "base/base.h"

int main(void)
{
    REQUIRE(base_malloc_guard_active());
    f_init();
    plat *p = f_open();
    (void)f_next(p);
    atomic_store(&f_hold, true);
    f_fill();
    f_owner_idle(1);
    base_malloc_guard_begin();
    for (unsigned i = 0; i < F_CREDITS; i++) {
        plat_event e;
        REQUIRE(plat_poll(p, &e).code == PLAT_OK && e.kind == PLAT_EV_BUTTON &&
                e.u.pointer.x_px == (int32_t)i);
    }
    plat_event e;
    REQUIRE(plat_poll(p, &e).code == PLAT_EMPTY);
    size_t allocations = base_malloc_guard_end();
    atomic_store(&f_hold, false);
    REQUIRE(allocations == 0);
    f_close(&p);
    f_fini();
    puts("law2 plat: full FIFO, zero allocations with parked owner");
}
