#include "tabs/tabs.h"
#include "utf8/utf8.h"

#include <string.h>

#ifdef TABS_TEST_HOOKS
#include "tabs/tabs_test.h"
static uint64_t visits;
uint64_t tabs_test_visits(void) { return visits; }
#define VISIT() ((void)++visits)
#else
#define VISIT() ((void)0)
#endif

/* Records never move, so links are record numbers. */
typedef struct record {
    tabs_tab tab;
    uint32_t index;        /* position in order */
    uint32_t chain;        /* next in the owner's bucket */
    uint64_t used;         /* clock at the last choice: distinct among open tabs */
} record;

/* A step moves active without a stamp, which is all that a held cycle is. */
struct tabs {
    record *records;
    uint32_t *order, *bucket; /* capacity entries each. order past count holds the free records */
    uint32_t capacity, count, active;
    uint64_t clock;
};

static record *at(const tabs *t, uint32_t r)
{
    VISIT();
    return &t->records[r];
}

bool tabs_init(base_arena *arena, uint32_t capacity, tabs **out)
{
    if (!capacity || capacity == TABS_NONE)
        return false;
    base_arena_mark_t mark = base_arena_mark(arena);
    tabs *t = base_arena_alloc(arena, sizeof *t, _Alignof(tabs));
    record *records = base_arena_alloc(arena, capacity * sizeof *records, _Alignof(record));
    uint32_t *index = base_arena_alloc(arena, capacity * 2 * sizeof *index, _Alignof(uint32_t));
    if (!t || !records || !index) {
        base_arena_reset_to_mark(arena, mark);
        return false;
    }
    *t = (tabs){.records = records, .order = index, .bucket = index + capacity, .capacity = capacity};
    for (uint32_t i = 0; i < capacity; ++i) {
        t->order[i] = i;
        t->bucket[i] = TABS_NONE;
    }
    *out = t;
    return true;
}

uint32_t tabs_count(const tabs *t) { return t->count; }

uint32_t tabs_active(const tabs *t)
{
    return t->count ? at(t, t->active)->index : TABS_NONE;
}

/* Owner ids are handed out in sequence, so the plain remainder spreads them. */
static uint32_t *bucket(const tabs *t, uint64_t owner) { return &t->bucket[owner % t->capacity]; }

uint32_t tabs_find(const tabs *t, uint64_t owner)
{
    for (uint32_t r = *bucket(t, owner); r != TABS_NONE; r = at(t, r)->chain)
        if (at(t, r)->tab.owner == owner)
            return at(t, r)->index;
    return TABS_NONE;
}

const tabs_tab *tabs_at(const tabs *t, uint32_t index)
{
    return index < t->count ? &at(t, t->order[index])->tab : NULL;
}

void tabs_release(tabs *t)
{
    if (t->count) /* restamping the newest changes no order */
        at(t, t->active)->used = ++t->clock;
}

/* The next older tab, or newer. Stamp distances modulo 2^64 make the search
 * wrap, and put the active tab itself (0 - 1) last. */
static uint32_t neighbour(const tabs *t, bool newer)
{
    uint64_t from = at(t, t->active)->used, best = UINT64_MAX;
    uint32_t found = t->active;
    for (uint32_t i = 0; i < t->count; ++i) {
        uint64_t used = at(t, t->order[i])->used, distance = (newer ? used - from : from - used) - 1;
        if (distance < best) {
            best = distance;
            found = t->order[i];
        }
    }
    return found;
}

static void activate(tabs *t, uint32_t r, tabs_view *live)
{
    at(t, t->active)->tab.view = *live;
    t->active = r;
    *live = at(t, r)->tab.view;
}

static void place(tabs *t, uint32_t index, uint32_t r)
{
    t->order[index] = r;
    at(t, r)->index = index;
}

static void move(tabs *t, uint32_t from, uint32_t to)
{
    uint32_t r = t->order[from];
    for (; from < to; ++from)
        place(t, from, t->order[from + 1]);
    for (; from > to; --from)
        place(t, from, t->order[from - 1]);
    place(t, to, r);
}

/* Bytes of the first cluster of p[0..n), n > 0. */
static size_t cluster(const uint8_t *p, size_t n, int *width)
{
    utf8_cseg seg;
    size_t used;
    utf8_cseg_init(&seg);
    (void)utf8_cluster_step(&seg, p, n, n, 1, &used, width);
    return used;
}

static void set_title(tabs_tab *tab, const uint8_t *title, size_t len)
{
    /* The scalar at the limit, at most four bytes, decides whether it is an edge. */
    size_t seen = len < TABS_TITLE_MAX + 4 ? len : TABS_TITLE_MAX + 4, keep = 0, next = 0;
    int width;
    while (next < seen && (next += cluster(title + next, seen - next, &width)) <= TABS_TITLE_MAX)
        keep = next;
    if (keep)
        memmove(tab->title, title, keep);
    tab->title_len = (uint16_t)keep;
    tab->title_cut = keep < len;
}

bool tabs_open(tabs *t, uint64_t owner, const uint8_t *title, size_t len, bool modified,
               tabs_view view, tabs_view *live)
{
    if (!owner || t->count == t->capacity || tabs_find(t, owner) != TABS_NONE)
        return false;
    tabs_release(t);
    uint32_t r = t->order[t->count];
    record *x = at(t, r);
    if (t->count)
        at(t, t->active)->tab.view = *live;
    x->tab.owner = owner;
    x->tab.view = view;
    x->tab.modified = modified;
    set_title(&x->tab, title, len);
    x->chain = *bucket(t, owner);
    *bucket(t, owner) = r;
    x->used = ++t->clock;
    place(t, t->count++, r);
    t->active = r;
    *live = view;
    return true;
}

bool tabs_select(tabs *t, uint32_t index, tabs_view *live)
{
    if (index >= t->count)
        return false;
    tabs_release(t);
    activate(t, t->order[index], live);
    tabs_release(t);
    return true;
}

bool tabs_close(tabs *t, uint32_t index, tabs_view *live)
{
    if (index >= t->count)
        return false;
    tabs_release(t);
    uint32_t r = t->order[index];
    if (t->active == r)
        activate(t, neighbour(t, false), live);
    if (t->count == 1)
        *live = (tabs_view){.preferred_col = UINT64_MAX};
    move(t, index, --t->count);
    uint32_t *link = bucket(t, at(t, r)->tab.owner);
    while (*link != r)
        link = &at(t, *link)->chain;
    *link = at(t, r)->chain;
    return true;
}

bool tabs_reorder(tabs *t, uint32_t from, uint32_t to)
{
    if (from >= t->count || to >= t->count)
        return false;
    tabs_release(t);
    move(t, from, to);
    return true;
}

bool tabs_rename(tabs *t, uint32_t index, const uint8_t *title, size_t len)
{
    if (index >= t->count)
        return false;
    set_title(&at(t, t->order[index])->tab, title, len);
    return true;
}

bool tabs_set_modified(tabs *t, uint32_t index, bool modified)
{
    if (index >= t->count)
        return false;
    at(t, t->order[index])->tab.modified = modified;
    return true;
}

bool tabs_step(tabs *t, bool reverse, tabs_view *live)
{
    if (!t->count)
        return false;
    activate(t, neighbour(t, reverse), live);
    return true;
}

typedef struct plan {
    uint32_t first, shown, width;
} plan;

/* The one source of geometry for strip and hit. shown * width <= cols. */
static plan strip_plan(const tabs *t, uint32_t cols)
{
    if (!t->count || !cols)
        return (plan){0};
    uint32_t page = cols < TABS_COLS_MIN ? 1 : cols / TABS_COLS_MIN;
    if (page > t->count)
        page = t->count;
    uint32_t width = cols / page, active = tabs_active(t), first = active - active % page;
    return (plan){first, page < t->count - first ? page : t->count - first,
                  width < TABS_COLS_MAX ? width : TABS_COLS_MAX};
}

uint32_t tabs_hit(const tabs *t, uint32_t cols, uint32_t col)
{
    plan p = strip_plan(t, cols);
    return p.width && col / p.width < p.shown ? p.first + col / p.width : TABS_NONE;
}

static void fill(render_cell *cell, uint32_t n, uint32_t fg, uint32_t bg)
{
    for (uint32_t i = 0; i < n; ++i)
        cell[i] = (render_cell){.atlas_slot = RENDER_NO_SLOT, .fg = fg & RENDER_RGB_MASK, .bg = bg & RENDER_RGB_MASK};
}

/* The cells are blank, so a wide right half only needs its attribute. */
static void put(const tabs_paint *paint, render_cell *cell, const void *text, size_t len, int width)
{
    render_cell ink = {.atlas_slot = RENDER_NO_SLOT};
    paint->glyph(paint->ctx, text, len, (uint32_t)width, &ink);
    cell->glyph_index = ink.glyph_index;
    cell->atlas_slot = ink.atlas_slot;
    if (width == 2) {
        cell[0].attrs = RENDER_ATTR_WIDE_LEFT;
        cell[1].attrs = RENDER_ATTR_WIDE_RIGHT;
    }
}

static void draw(const tabs_paint *paint, render_cell *cell, uint32_t n, const tabs_tab *tab, bool active)
{
    uint32_t fg = active ? paint->active_fg : paint->fg, bg = active ? paint->active_bg : paint->bg;
    /* A blank last cell parts the tabs. A blank first one needs three more:
     * a title cell, the marker and that last cell. */
    uint32_t end = n < 2 ? n : n - 1, pos = n >= 4, last = pos;
    bool cut = tab->title_cut;
    fill(cell, n, fg, bg);
    if (tab->modified)
        put(paint, &cell[--end], "\xe2\x80\xa2", 3, 1);
    if (pos >= end)
        return;
    size_t len;
    for (const uint8_t *p = tab->title, *stop = p + tab->title_len; p < stop; p += len) {
        int width;
        len = cluster(p, (size_t)(stop - p), &width);
        if ((uint32_t)width > end - pos) {
            cut = true;
            break;
        }
        if (!width)
            continue;
        utf8_step unit = utf8_decode(p, len);
        if (!unit.valid || unit.cp < 0x20 || (unit.cp >= 0x7f && unit.cp < 0xa0))
            put(paint, &cell[pos], "\xef\xbf\xbd", 3, 1);
        else
            put(paint, &cell[pos], p, len, width);
        last = pos;
        pos += (uint32_t)width;
    }
    if (!cut)
        return;
    if (pos == end) /* the last cluster gives way */
        pos = last;
    fill(&cell[pos], end - pos, fg, bg);
    put(paint, &cell[pos], "\xe2\x80\xa6", 3, 1);
}

void tabs_strip(const tabs *t, const tabs_paint *paint, render_cell *cells, uint32_t cols)
{
    plan p = strip_plan(t, cols);
    fill(cells, cols, paint->fg, paint->bg);
    for (uint32_t i = 0; i < p.shown; ++i) {
        uint32_t r = t->order[p.first + i];
        draw(paint, &cells[i * p.width], p.width, &at(t, r)->tab, r == t->active);
    }
}
