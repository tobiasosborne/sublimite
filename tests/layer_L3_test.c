/* check-layers L3: exercise the shipped factory through the UI front door. */
#include "render_fixture.h"
#include "plat/plat.h"
#include "font/font.h"
#include "font/font_async.h"

static bool public_null_progress(void)
{
    render_fixture f;
    rf_init(&f);
    ASSERT(base_arena_init(&f.arena, (RF_ROWS + 1u) * os_page_size()) == 0);
    ASSERT(os_wake_init(&f.wake) == OS_OK);
    render_setup xshm = f.setup;
    xshm.driver = render_driver_xshm();
    ASSERT(render_open(&f.arena, &xshm, &f.r) == RENDER_UNSUPPORTED && !f.r);
    ASSERT(render_open(&f.arena, &f.setup, &f.r) == RENDER_OK);
    ASSERT(render_bind(f.r, &f.binding, &f.sheet, NULL) == RENDER_OK);

    render_frame_id first, second;
    rf_offer(&f, RENDER_FULL);
    ASSERT(rf_submit(&f, &first, NULL) == RENDER_OK);
    bool progressed = rf_finish_public(&f);
    if (progressed) {
        rf_offer(&f, RENDER_PATCH);
        ASSERT(rf_submit(&f, &second, NULL) == RENDER_OK);
        progressed = second.epoch == first.epoch && second.frame == first.frame + 1u &&
            rf_finish_public(&f);
    }
    ASSERT(render_close(f.r) == RENDER_OK);
    os_wake_close(&f.wake);
    base_arena_free(&f.arena);
    return progressed;
}

int main(void)
{
    plat *window = NULL;
    plat_config wayland = {.backend = PLAT_WAYLAND};
    if (plat_open(&window, &wayland).code != PLAT_UNSUPPORTED || window) return 1;
    const font_sheet *cold = font_bootstrap(15);
    if (!cold || !cold->marker_r8[0].len || !font_embedded_data().len) return 1;
    /* One slot, one cell, and the landed font bench grants. */
    font_async_caps caps = {{1, 0, 1u << 16, 8, 512, 32768, 16, 30}, 1, 1};
    font_async_size extent;
    if (font_async_measure(&caps, &extent) != FONT_ASYNC_OK || extent.bank_bytes == 0) return 1;
    return public_null_progress() ? 0 : 1;
}
