/* Law 2 for savectl: the UI thread allocates nothing from the request to the
 * end of a save, typing included, nor in a conflict, its cancellation and Keep.
 * It runs on the landed writer. active must be 1: an inert guard fails. */
#define SAVECTL_REAL_WRITER
#include "support/savectl_scenarios.h"

int main(void)
{
    TEST("law 2");
    buf_open(&r, 0, &a, "law2.txt", "a mapped original", true);
    type(&a, "x "); /* the tree's first chunk belongs to piece's own suite */
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);

    base_malloc_guard_begin();
    bool active = base_malloc_guard_active();
    /* Two saves with a key typed at every stop. */
    type(&a, "y ");
    to_writing(&r, &a);
    type(&a, "k");
    bk_hold_barriers(r.log, true);
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    type(&a, "k");
    savectl_file_event(a.s);
    bk_hold_barriers(r.log, false);
    pump(&r);
    CHECK(model(&a).outcome == SAVECTL_SAVED && model(&a).dirty);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    size_t other_save = 0, own_save = base_malloc_guard_end(&other_save);

    base_malloc_guard_begin();
    type(&a, "z ");
    foreign_at(FILE_STEP_RENAMED, a.path, "foreign");
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_CONFLICT_CANCEL && savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CHANGED && savectl_keep(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    size_t other_conflict = 0, own_conflict = base_malloc_guard_end(&other_conflict);

    printf("savectl Law-2 window, save: active=%d count=%zu other=%zu; conflict: count=%zu other=%zu\n",
           (int)active, own_save, other_save, own_conflict, other_conflict);
    CHECK(active && own_save == 0 && own_conflict == 0);
    buf_close(&r, 0);
    rig_stop(&r);
    return 0;
}
