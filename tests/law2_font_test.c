#include "font/font_async.h"
#include "render/render.h"
#include <assert.h>
#include <stdio.h>

typedef struct law2_font {
    font_async *a;
    const render_cell *visible;
    size_t events;
} law2_font;

static size_t live_rows(void *ctx, font_async_version v)
{
    (void)v;
    const law2_font *f = ctx;
    return f->visible ? 1u : 0u;
}

static const render_cell *live_row(void *ctx, font_async_version v, size_t row, size_t *n)
{
    (void)v;
    const law2_font *f = ctx;
    assert(row == 0 && f->visible);
    *n = 1;
    return f->visible;
}

static void receive(const work_msg *m, void *ctx)
{
    law2_font *f = ctx;
    if (font_async_event(f->a, m)) ++f->events;
}

int main(void)
{
    assert(base_malloc_guard_active());
    const uint8_t bytes[] = "é";
    font_key cold = {{bytes, sizeof bytes - 1}, 1, FONT_TEXT};
    /* Landed font bench work grants at the larger bootstrap dimensions.
     * One runtime entry forces the key through one prepaid tile. */
    font_async_caps caps = {{1, 0, 1u << 16, 8, 512, 32768, 16, 30}, 1, 1};
    font_async_size size;
    base_arena arena;
    work_pool pool = {0};
    law2_font state = {0};
    os_waitset wait = OS_WAITSET_INIT;
    assert(font_async_measure(&caps, &size) == FONT_ASYNC_OK);
    assert(base_arena_init(&arena, size.service_bytes) == 0);
    assert(work_pool_init_foreground(&pool, 1, 0) == 0);
    assert(os_waitset_init(&wait) == OS_OK);
    assert(os_waitset_add(&wait, os_wake_fd(work_pool_wake(&pool)), OS_WAIT_IN, 1) == OS_OK);
    font_async_sources sources = {&state, live_rows, live_row, NULL};
    assert(font_async_open(&arena, &pool, 1, &caps, sources,
                           font_bootstrap(15), &state.a) == FONT_ASYNC_OK);
    font_async_update u;
    assert(font_async_step(state.a, 0, &u) == FONT_ASYNC_OK);
    font_async_version v = u.version;
    render_cell cell = {0};
    render_image_id id;
    render_tile_view tile;
    /* Drain setup notifications before waiting on a new unit of work. The
     * timeout is only to diagnose broken local bootstrap/compose progress. */
    (void)work_mailbox_drain(&pool, receive, &state);
    uint64_t deadline = os_now_ns() + UINT64_C(3000000000);
    base_malloc_guard_begin();
    assert(font_async_identity(state.a, v, 'a' - ' ', &id));
    assert(font_async_tile(state.a, v, id, &tile) == FONT_ASYNC_OK);
    assert(font_async_lookup(state.a, v, cold, &cell) == FONT_ASYNC_OK);
    assert(!cell.glyph_index && cell.atlas_slot == RENDER_NO_SLOT);
    assert(!font_async_identity(state.a, v, RENDER_ASCII_COUNT + RENDER_TILE_MAX_SPAN, &id));
    assert(font_async_tile(state.a, v, (render_image_id){cell.atlas_slot, 1}, &tile) == FONT_ASYNC_STALE);
    /* The first cold paint is already available. Keep the guard open to
     * exercise authenticated receipt, physical retirement, and tile copy. */
    while (font_async_paint_serial(state.a, v) == u.paint_serial) {
        (void)work_mailbox_drain(&pool, receive, &state);
        font_async_update later;
        font_async_rc rc = font_async_step(state.a, 1, &later);
        if (rc == FONT_ASYNC_WAIT) {
            os_wait_event ev;
            size_t n = 0;
            assert(os_waitset_wait(&wait, deadline, &ev, 1, &n) == OS_OK && n == 1);
        } else assert(rc == FONT_ASYNC_MORE || rc == FONT_ASYNC_OK);
        assert(os_now_ns() < deadline);
    }
    assert(state.events == 2);
    assert(font_async_lookup(state.a, v, cold, &cell) == FONT_ASYNC_OK);
    assert(font_async_identity(state.a, v, cell.atlas_slot, &id) && id.version == cell.glyph_index);
    assert(font_async_tile(state.a, v, id, &tile) == FONT_ASYNC_OK);
    /* Keep that single slot on screen and traverse the full pressure path
     * during the same live window. The cold refusal lends the sheet marker. */
    state.visible = &cell;
    static const uint8_t second[] = "ñ";
    render_cell refused;
    font_key next = {{second, sizeof second - 1}, 1, FONT_TEXT};
    assert(font_async_lookup(state.a, v, next, &refused) == FONT_ASYNC_PRESSURE);
    assert(font_async_identity(state.a, v, refused.atlas_slot, &id) && id.version == refused.glyph_index);
    assert(font_async_tile(state.a, v, id, &tile) == FONT_ASYNC_OK);
    size_t other;
    size_t ui = base_malloc_guard_end(&other);
    printf("law2_font: ui allocations=%zu other threads=%zu\n", ui, other);
    assert(ui == 0);
    assert(font_async_close(state.a) == FONT_ASYNC_OK);
    os_waitset_close(&wait);
    work_pool_shutdown(&pool);
    base_arena_free(&arena);
    return 0;
}
