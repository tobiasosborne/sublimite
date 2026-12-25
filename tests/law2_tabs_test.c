#include "../fuzz/tabs_model.h"

#include <stdio.h>

/* Every call after init, granted and refused, in one guarded window. */
int main(void)
{
    base_arena arena;
    ASSERT(base_arena_init(&arena, os_page_size() * TM_CAP) == 0);
    tabs *t;
    ASSERT(tabs_init(&arena, TM_CAP, &t));
    tm_model m = {.live.preferred_col = UINT64_MAX};
    tabs_view live = m.live;
    uint32_t seen = 0;

    ASSERT(base_malloc_guard_active());
    base_malloc_guard_begin();
    for (uint32_t round = 0; round < 256; ++round)
        for (uint8_t op = 0; op < 11; ++op) { /* tm_op has eleven cases */
            uint8_t a = (uint8_t)(round * 5 + op), b = (uint8_t)(round * 3 + op);
            tm_op(t, &m, &live, op, a, b);
            tm_check_strip(t, &m, (round * 7 + op) % (TM_COLS + 1));
            seen |= UINT32_C(1) << m.count;
        }
    size_t other;
    size_t count = base_malloc_guard_end(&other);
    ASSERT(base_malloc_guard_active() && count == 0);
    ASSERT(seen >> TM_CAP == 1); /* the full set was reached */
    base_arena_free(&arena);
    printf("tabs Law 2: live guard, count=%zu other=%zu over every call after init\n", count, other);
    return 0;
}
