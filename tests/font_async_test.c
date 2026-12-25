#include "font/font_async.h"
#include <assert.h>
#include <stdio.h>

#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }

static void bootstrap(void)
{
    /* Two slots exercise separate free and pressure paths. The font grants
     * come from the landed font bench, with no external face bytes needed. */
    font_async_caps caps = {{2, 0, 1u << 16, 8, 512, 32768, 16, 30}, 2, 3};
    const font_sheet *sheet = font_bootstrap(15);
    base_arena arena;
    work_pool pool = {0};
    font_async_size size;
    assert(font_async_measure(&caps, &size) == FONT_ASYNC_OK);
    assert(base_arena_init(&arena, size.service_bytes) == 0);
    assert(work_pool_init_foreground(&pool, 1, 0) == 0);
    font_async *a = NULL;
    assert(font_async_open(&arena, &pool, 1, &caps, (font_async_sources){0}, sheet, &a) == FONT_ASYNC_OK);
    font_async_update update;
    assert(font_async_step(a, 0, &update) == FONT_ASYNC_OK);
    assert(font_async_sheet(a, update.version) == sheet);
    render_cell cell = {.fg = 0xabcdef, .bg = 0x102030, .attrs = RENDER_ATTR_CURSOR};
    assert(font_async_lookup(a, update.version, (font_key){BYTES("Q"), 1, FONT_TEXT}, &cell) == FONT_ASYNC_OK);
    assert(cell.glyph_index && cell.atlas_slot == 'Q' - ' ');
    assert(cell.fg == 0xabcdef && cell.bg == 0x102030 && cell.attrs == RENDER_ATTR_CURSOR);
    assert(font_async_lookup(a, update.version, (font_key){BYTES("é"), 1, FONT_TEXT}, &cell) == FONT_ASYNC_OK);
    assert(!cell.glyph_index && cell.atlas_slot == RENDER_NO_SLOT);
    assert(font_async_close(a) == FONT_ASYNC_OK);
    assert(base_arena_mark(&arena) == 0);
    work_pool_shutdown(&pool);
    base_arena_free(&arena);
}

int main(void)
{
    bootstrap();
    puts("font_async_test: ok");
    return 0;
}
