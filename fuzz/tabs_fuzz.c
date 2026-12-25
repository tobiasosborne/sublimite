#include "tabs_model.h"

/* Bytes 0 and 1 choose a strip width, and the rest is one input read twice:
 * as three-byte operations against the model, and as an arbitrary title. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 2)
        return 0;
    uint32_t cols = (data[0] | (uint32_t)data[1] << 8) % (TM_COLS + 1);
    data += 2;
    size -= 2;
    base_arena arena;
    ASSERT(base_arena_init(&arena, os_page_size() * TM_CAP) == 0);
    tabs *t;
    ASSERT(tabs_init(&arena, TM_CAP, &t));
    tm_model m = {.live.preferred_col = UINT64_MAX};
    tabs_view live = m.live;
    for (size_t i = 0; i + 2 < size; i += 3) {
        tm_op(t, &m, &live, data[i], data[i + 1], data[i + 2]);
        tm_check_strip(t, &m, cols);
    }

    if (!tabs_count(t))
        ASSERT(tabs_open(t, 1, NULL, 0, false, live, &live));
    uint32_t at = tabs_active(t);
    ASSERT(tabs_rename(t, at, data, size));
    const tabs_tab *tab = tabs_at(t, at);
    ASSERT(tab->title_len <= size && tab->title_len <= TABS_TITLE_MAX);
    ASSERT(tab->title_cut == (tab->title_len < size) && (size <= TABS_TITLE_MAX) == !tab->title_cut);
    ASSERT(!tab->title_len || !memcmp(tab->title, data, tab->title_len));
    render_cell cells[TM_COLS + 1];
    memset(cells, 0x5a, sizeof cells);
    tabs_strip(t, &tm_paint, cells, cols);
    for (uint32_t i = 0; i < cols; ++i) {
        render_cell c = cells[i];
        bool active = tabs_hit(t, cols, i) == at;
        ASSERT(c.fg == (active ? 3u : 1u) && c.bg == (active ? 4u : 2u) && !c.reserved);
        ASSERT((c.glyph_index == 0) == (c.atlas_slot == RENDER_NO_SLOT));
        if (c.attrs == RENDER_ATTR_WIDE_LEFT)
            ASSERT(cells[i + 1].attrs == RENDER_ATTR_WIDE_RIGHT && !cells[i + 1].glyph_index &&
                   tabs_hit(t, cols, i + 1) == tabs_hit(t, cols, i));
        else if (c.attrs)
            ASSERT(c.attrs == RENDER_ATTR_WIDE_RIGHT && i && cells[i - 1].attrs == RENDER_ATTR_WIDE_LEFT);
    }
    ASSERT(cells[cols].fg == UINT32_C(0x5a5a5a5a));
    base_arena_free(&arena);
    return 0;
}
