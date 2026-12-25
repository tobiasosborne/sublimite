#ifndef TABS_MODEL_H
#define TABS_MODEL_H

/* Reference for the tab set: packed arrays and hand-written title units.
 * It shares no code with tabs.c, and segments no text. Used by
 * tests/tabs_test.c, tests/law2_tabs_test.c and fuzz/tabs_fuzz.c. */

#include "os/os.h"
#include "tabs/tabs.h"

#include <string.h>

/* A title is a list of units, so its clusters are known by construction. */
enum { TM_TEXT, TM_WIDE, TM_ZERO, TM_BAD }; /* TEXT: every byte is one unit */
typedef struct tm_part {
    const char *text;
    uint16_t len, repeat;
    uint8_t kind, width;
} tm_part;
#define TM_T(s) {s, sizeof s - 1, 1, TM_TEXT, 1}
#define TM_N(s, n) {s, sizeof s - 1, n, TM_TEXT, 1}
#define TM_C(s, w) {s, sizeof s - 1, 1, TM_WIDE, w}
#define TM_CN(s, w, n) {s, sizeof s - 1, n, TM_WIDE, w}
#define TM_Z(s) {s, sizeof s - 1, 1, TM_ZERO, 0}
#define TM_B(s) {s, sizeof s - 1, 1, TM_BAD, 1}
#define TM_MARK "\xcc\x81" /* U+0301 */
#define TM_RI "\xf0\x9f\x87\xa6" /* U+1F1E6 */
#define TM_WOMAN_LAPTOP "\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb"

enum { TM_PARTS = 5, TM_TITLES = 24, TM_BYTES = 640, TM_COLS = 400 };
static const tm_part tm_titles[TM_TITLES][TM_PARTS] = {
    {{0}},                                                   /* empty */
    {TM_T("main.c")},
    {TM_T("a-rather-long-file-name.txt")},
    {TM_C("\xe4\xb8\xad", 2)},                               /* one wide cluster */
    {TM_CN("\xe4\xb8\xad", 2, 20)},
    {TM_C("e" TM_MARK, 1), TM_C("x" TM_MARK TM_MARK, 1), TM_T("y")},
    {TM_Z(TM_MARK), TM_B("\x01"), TM_T("z")},                /* orphan mark */
    {TM_T("a"), TM_C(TM_WOMAN_LAPTOP, 2), TM_T("b")},
    {TM_CN(TM_RI TM_RI, 2, 2), TM_C(TM_RI, 2)},              /* five U+1F1E6 */
    {TM_B("\xff"), TM_B("\xe4"), TM_B("\xb8"), TM_T("ok"), TM_B("\xc0")},
    {TM_T("n"), TM_B("\0"), TM_B("\r\n"), TM_B("\x7f"), TM_B("\xc2\x85")},
    {TM_N("a", 256)},                                        /* fits exactly */
    {TM_N("a", 257)},
    {TM_N("a", 255), TM_C("\xc3\xa9", 1)},                   /* a scalar across the limit */
    {TM_N("a", 254), TM_C("\xc3\xa9", 1), TM_T("b")},        /* and one that ends at it */
    {TM_N("a", 253), TM_C("e" TM_MARK TM_MARK, 1)},          /* a cluster across it */
    {TM_N("a", 254), TM_C(TM_RI TM_RI, 2)},
    {TM_N("a", 255), TM_B("\xe4"), TM_B("\xb8")},
    {TM_CN("\xe4\xb8\xad", 2, 86)},                          /* 258 bytes: 85 clusters stay */
    {TM_C("a" TM_MARK, 1), TM_C("e" TM_MARK, 1), TM_CN("\xf0\x9f\x91\xa9\xf0\x9f\x8f\xbd", 2, 40)},
    {TM_T("0123456789"), TM_C("\xe4\xb8\xad", 2), TM_C("\xe4\xb8\xad", 2), TM_T("xy")},
    {TM_N("a", 253), TM_C("\xe4\xb8\xad\xf3\xa0\x84\x80", 2)}, /* U+E0100 starts at the limit */
    {TM_Z(TM_MARK)},                                         /* nothing to draw */
    {TM_T("ab"), TM_B("\x01"), TM_Z(TM_MARK)},               /* and an orphan at the end */
};

static size_t tm_bytes(uint32_t title, uint8_t out[TM_BYTES])
{
    size_t n = 0;
    for (const tm_part *p = tm_titles[title]; p < tm_titles[title] + TM_PARTS && p->text; ++p)
        for (uint32_t r = 0; r < p->repeat; ++r) {
            ASSERT(n + p->len <= TM_BYTES);
            memcpy(out + n, p->text, p->len);
            n += p->len;
        }
    return n;
}

typedef struct tm_unit {
    const char *text;
    size_t len, end;
    uint32_t width;
} tm_unit;

/* The units kept in 256 bytes. Returns their count, and whether any was lost. */
static size_t tm_units(uint32_t title, tm_unit out[TABS_TITLE_MAX], bool *cut)
{
    size_t n = 0, end = 0;
    *cut = false;
    for (const tm_part *p = tm_titles[title]; p < tm_titles[title] + TM_PARTS && p->text; ++p) {
        size_t each = p->kind == TM_TEXT ? 1 : p->len;
        for (uint32_t r = 0; r < p->repeat; ++r)
            for (size_t i = 0; i < p->len; i += each) {
                end += each;
                if (end > TABS_TITLE_MAX) {
                    *cut = true;
                    return n;
                }
                bool bad = p->kind == TM_BAD;
                out[n++] = (tm_unit){bad ? "\xef\xbf\xbd" : p->text + i, bad ? 3 : each, end, p->width};
            }
    }
    return n;
}

/* The adapter names a glyph by all of its bytes and its width. */
static void tm_glyph(void *ctx, const uint8_t *text, size_t len, uint32_t width, render_cell *cell)
{
    uint32_t h = UINT32_C(2166136261) ^ width;
    for (size_t i = 0; i < len; ++i)
        h = (h ^ text[i]) * UINT32_C(16777619);
    if (ctx)
        ++*(uint64_t *)ctx;
    cell->glyph_index = h | 1u;
    cell->atlas_slot = h >> 1;
}

static const tabs_paint tm_paint = {NULL, tm_glyph, 1, 2, 3, 4};

static void tm_put(render_cell *cell, const char *text, size_t len, uint32_t width)
{
    render_cell ink = {0};
    tm_glyph(NULL, (const uint8_t *)text, len, width, &ink);
    cell->glyph_index = ink.glyph_index;
    cell->atlas_slot = ink.atlas_slot;
    if (width == 2) {
        cell[0].attrs = RENDER_ATTR_WIDE_LEFT;
        cell[1].attrs = RENDER_ATTR_WIDE_RIGHT;
    }
}

/* Draw one tab in n cells: a leading blank from four cells, a trailing blank
 * from two, the marker before it, the longest title that fits between. */
static void tm_tab(uint32_t title, bool modified, bool active, render_cell *cell, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
        cell[i] = (render_cell){0, RENDER_NO_SLOT, active ? 3 : 1, active ? 4 : 2, 0, 0};
    uint32_t left = n < 4 ? 0 : 1, right = n < 2 ? 0 : 1, marker = modified ? 1 : 0;
    if (modified)
        tm_put(cell + n - right - 1, "\xe2\x80\xa2", 3, 1);
    if (left + right + marker >= n)
        return;
    uint32_t room = n - left - right - marker, total = 0;
    tm_unit unit[TABS_TITLE_MAX];
    bool cut;
    size_t count = tm_units(title, unit, &cut);
    for (size_t i = 0; i < count; ++i)
        total += unit[i].width;
    cut = cut || total > room;
    cell += left;
    room -= cut;
    for (size_t i = 0; i < count && unit[i].width <= room; ++i)
        if (unit[i].width) {
            tm_put(cell, unit[i].text, unit[i].len, unit[i].width);
            cell += unit[i].width;
            room -= unit[i].width;
        }
    if (cut)
        tm_put(cell, "\xe2\x80\xa6", 3, 1);
}

enum { TM_CAP = 8, TM_OWNERS = 12 };
typedef struct tm_tab_ref {
    uint64_t owner;
    tabs_view view;
    uint32_t title;
    bool modified;
} tm_tab_ref;
typedef struct tm_model {
    tm_tab_ref tab[TM_CAP];
    uint64_t recent[TM_CAP]; /* owners, most recent first */
    uint64_t active;
    uint32_t count;
    bool held;
    tabs_view live;
} tm_model;

static bool tm_same_view(tabs_view a, tabs_view b)
{
    return a.state.top.byte == b.state.top.byte && a.state.top.hscroll_cols == b.state.top.hscroll_cols &&
        a.state.top.subrow_q8 == b.state.top.subrow_q8 &&
        a.state.top.visual_end == b.state.top.visual_end && a.state.wrap == b.state.wrap &&
        a.preferred_col == b.preferred_col;
}

static uint32_t tm_index(const tm_model *m, uint64_t owner)
{
    for (uint32_t i = 0; i < m->count; ++i)
        if (m->tab[i].owner == owner)
            return i;
    return TABS_NONE;
}

static void tm_forget(tm_model *m, uint64_t owner)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->count; ++i)
        if (m->recent[i] != owner)
            m->recent[n++] = m->recent[i];
}

static void tm_promote(tm_model *m)
{
    tm_forget(m, m->active);
    memmove(m->recent + 1, m->recent, (m->count - 1) * sizeof m->recent[0]);
    m->recent[0] = m->active;
}

static void tm_release(tm_model *m)
{
    if (m->held)
        tm_promote(m);
    m->held = false;
}

static void tm_switch(tm_model *m, uint64_t owner)
{
    m->tab[tm_index(m, m->active)].view = m->live;
    m->active = owner;
    m->live = m->tab[tm_index(m, owner)].view;
}

/* Everything the strip promises, checked against the model at one width. */
static void tm_check_strip(const tabs *t, const tm_model *m, uint32_t cols)
{
    render_cell got[TM_COLS + 1], want[TM_COLS + 1];
    memset(got, 0x5a, sizeof got);
    memset(want, 0x5a, sizeof want);
    tabs_strip(t, &tm_paint, got, cols);
    for (uint32_t i = 0; i < cols; ++i)
        want[i] = (render_cell){0, RENDER_NO_SLOT, 1, 2, 0, 0};
    uint32_t first = cols ? tabs_hit(t, cols, 0) : TABS_NONE, shown = 0, width = 0;
    ASSERT(cols == 0 || (first == TABS_NONE) == (m->count == 0));
    if (first != TABS_NONE) {
        while (width < cols && tabs_hit(t, cols, width) == first)
            ++width;
        while (first + shown < m->count && (shown + 1) * width <= cols &&
               tabs_hit(t, cols, shown * width) == first + shown)
            ++shown;
        ASSERT(width <= TABS_COLS_MAX && width >= (cols < TABS_COLS_MIN ? cols : TABS_COLS_MIN));
        ASSERT(m->count * TABS_COLS_MIN > cols || shown == m->count);
        ASSERT(first + shown == m->count || cols - shown * width < TABS_COLS_MIN);
        uint32_t active = tm_index(m, m->active);
        ASSERT(active >= first && active - first < shown);
    }
    for (uint32_t col = 0; col < cols; ++col)
        ASSERT(tabs_hit(t, cols, col) ==
               (width && col / width < shown ? first + col / width : TABS_NONE));
    ASSERT(tabs_hit(t, cols, cols) == TABS_NONE && tabs_hit(t, cols, UINT32_MAX) == TABS_NONE);
    for (uint32_t i = 0; i < shown; ++i) {
        const tm_tab_ref *tab = &m->tab[first + i];
        tm_tab(tab->title, tab->modified, tab->owner == m->active, want + i * width, width);
    }
    ASSERT(memcmp(got, want, sizeof got) == 0);
}

static void tm_check(const tabs *t, const tm_model *m, const tabs_view *live)
{
    ASSERT(tabs_count(t) == m->count);
    ASSERT(tabs_active(t) == tm_index(m, m->active));
    ASSERT(tm_same_view(*live, m->live));
    ASSERT(!tabs_at(t, m->count) && !tabs_at(t, TABS_NONE));
    for (uint64_t owner = 0; owner <= TM_OWNERS; ++owner)
        ASSERT(tabs_find(t, owner) == tm_index(m, owner));
    for (uint32_t i = 0; i < m->count; ++i) {
        const tabs_tab *tab = tabs_at(t, i);
        const tm_tab_ref *ref = &m->tab[i];
        tm_unit unit[TABS_TITLE_MAX];
        uint8_t bytes[TM_BYTES];
        bool cut;
        size_t n = tm_units(ref->title, unit, &cut);
        ASSERT(tab->owner == ref->owner && tab->modified == ref->modified);
        ASSERT(ref->owner == m->active || tm_same_view(tab->view, ref->view));
        ASSERT(tab->title_len == (n ? unit[n - 1].end : 0) && tab->title_cut == cut);
        (void)tm_bytes(ref->title, bytes);
        ASSERT(memcmp(tab->title, bytes, tab->title_len) == 0);
    }
}

static tabs_view tm_view(uint32_t a, uint32_t b)
{
    return (tabs_view){{{UINT64_C(0x100000001) * a, b, (a * 7 + b) % 5120, (a & 1) != 0}, (b & 1) != 0},
                       b & 2 ? UINT64_MAX : b};
}

/* One operation from three bytes. An index can be one past the end, and an
 * owner can be zero or already open, so refusals are ordinary operations. */
static void tm_op(tabs *t, tm_model *m, tabs_view *live, uint8_t op, uint8_t a, uint8_t b)
{
    uint32_t i = a % (m->count + 1);
    bool ok = i < m->count;
    switch (op % 11) {
    case 0:
    case 1: {
        uint64_t owner = a % (TM_OWNERS + 1);
        uint8_t bytes[TM_BYTES];
        size_t len = tm_bytes(b % TM_TITLES, bytes);
        ok = owner && m->count < TM_CAP && tm_index(m, owner) == TABS_NONE;
        tabs_view view = tm_view(a, b);
        ASSERT(tabs_open(t, owner, len ? bytes : NULL, len, (b & 1) != 0, view, live) == ok);
        memset(bytes, 0x5a, sizeof bytes); /* the set must have its own copy */
        if (!ok)
            break;
        tm_release(m);
        if (m->count)
            m->tab[tm_index(m, m->active)].view = m->live;
        m->tab[m->count] = (tm_tab_ref){owner, view, b % TM_TITLES, (b & 1) != 0};
        m->recent[m->count++] = owner;
        m->active = owner;
        m->live = view;
        tm_promote(m);
        break;
    }
    case 2: {
        uint64_t owner = m->count ? m->tab[i % m->count].owner : 0;
        uint32_t index = b & 1 ? tabs_find(t, owner) : i;
        ok = index < m->count;
        ASSERT(tabs_select(t, index, live) == ok);
        if (!ok)
            break;
        tm_release(m);
        tm_switch(m, m->tab[index].owner);
        tm_promote(m);
        break;
    }
    case 3: {
        ASSERT(tabs_close(t, i, live) == ok);
        if (!ok)
            break;
        tm_release(m);
        uint64_t owner = m->tab[i].owner;
        tm_forget(m, owner);
        --m->count;
        memmove(m->tab + i, m->tab + i + 1, (m->count - i) * sizeof m->tab[0]);
        if (owner != m->active)
            break;
        m->active = m->count ? m->recent[0] : 0;
        m->live = m->count ? m->tab[tm_index(m, m->active)].view : (tabs_view){.preferred_col = UINT64_MAX};
        break;
    }
    case 4: {
        uint32_t to = b % (m->count + 1);
        ok = ok && to < m->count;
        ASSERT(tabs_reorder(t, i, to) == ok);
        if (!ok)
            break;
        tm_release(m);
        tm_tab_ref moved = m->tab[i];
        memmove(m->tab + i, m->tab + i + 1, (m->count - i - 1) * sizeof moved);
        memmove(m->tab + to + 1, m->tab + to, (m->count - to - 1) * sizeof moved);
        m->tab[to] = moved;
        break;
    }
    case 5: {
        uint8_t bytes[TM_BYTES];
        size_t len = tm_bytes(b % TM_TITLES, bytes);
        ASSERT(tabs_rename(t, i, bytes, len) == ok);
        if (ok)
            m->tab[i].title = b % TM_TITLES;
        break;
    }
    case 6:
        ASSERT(tabs_set_modified(t, i, (b & 1) != 0) == ok);
        if (ok)
            m->tab[i].modified = (b & 1) != 0;
        break;
    case 7:
    case 8: {
        bool reverse = (b & 1) != 0;
        ASSERT(tabs_step(t, reverse, live) == (m->count != 0));
        if (!m->count)
            break;
        uint32_t at = 0;
        while (m->recent[at] != m->active)
            ++at;
        tm_switch(m, m->recent[(at + (reverse ? m->count - 1 : 1)) % m->count]);
        m->held = true;
        break;
    }
    case 9:
        tabs_release(t);
        tm_release(m);
        break;
    default:
        if (m->count) /* the user scrolls */
            *live = m->live = tm_view(b, a);
        break;
    }
    tm_check(t, m, live);
}

#endif
