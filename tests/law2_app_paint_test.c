#include "support/app_paint_fixture.h"

#include <stdio.h>

int main(void)
{
    ap_fixture f;
    ap_open(&f, 80, 8, 2, "one\ntwo\nthree\nfour\nfive\nsix\nseven");
    ap_submit(&f);
    ap_replace(&f, 0, 0, "X", 1); /* publishes a new immutable piece snapshot */
    f.frame.intent.action = VIEWPORT_FOLLOW;
    f.frame.input_first = f.frame.input_last = 1;
    assert(base_malloc_guard_active());
    base_malloc_guard_begin();
    layout_result begin = app_paint_begin(f.paint, &f.frame);
    app_paint_result r = ap_step(&f);
    size_t other;
    size_t ui = base_malloc_guard_end(&other);
    assert(begin == LAYOUT_READY && r.layout == LAYOUT_READY && r.render == RENDER_OK &&
           r.frame.frame && r.answer.selection.caret == 1 && ui == 0);
    printf("law2_app_paint: active, UI allocations %zu, other threads %zu\n", ui, other);
    ap_retire(&f);
    ap_close(&f);
}
