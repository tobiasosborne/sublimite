#include "../fuzz/tabs_model.h"
#include "tabs/tabs_test.h"

#include <stdio.h>

typedef struct fixture {
    base_arena arena;
    tabs *t;
    tabs_view live;
} fixture;

static fixture open_set(uint32_t capacity)
{
    fixture f = {.live.preferred_col = UINT64_MAX};
    ASSERT(base_arena_init(&f.arena, (size_t)capacity * 1024 + os_page_size()) == 0);
    ASSERT(tabs_init(&f.arena, capacity, &f.t));
    return f;
}

static bool add(fixture *f, uint64_t owner)
{
    return tabs_open(f->t, owner, (const uint8_t *)"t", 1, false, tm_view((uint32_t)owner, 2), &f->live);
}

static uint64_t active_owner(const fixture *f)
{
    const tabs_tab *tab = tabs_at(f->t, tabs_active(f->t));
    return tab ? tab->owner : 0;
}

/* Point 1: storage comes from the arena, and a refused init returns it. */
static void storage(void)
{
    base_arena arena;
    ASSERT(base_arena_init(&arena, os_page_size()) == 0);
    tabs *t = NULL;
    base_arena_mark_t mark = base_arena_mark(&arena);
    ASSERT(!tabs_init(&arena, 0, &t) && !tabs_init(&arena, 4096, &t) && !tabs_init(&arena, UINT32_MAX, &t));
    ASSERT(!t && base_arena_mark(&arena) == mark);
    ASSERT(tabs_init(&arena, 2, &t) && t && base_arena_mark(&arena) > mark);
    mark = base_arena_mark(&arena);
    tabs_view live = tm_view(9, 9), before;
    ASSERT(tabs_count(t) == 0 && tabs_active(t) == TABS_NONE);
    ASSERT(tabs_open(t, 5, NULL, 0, false, tm_view(1, 1), &live));
    ASSERT(tabs_open(t, 6, NULL, 0, false, tm_view(2, 2), &live));
    before = live;
    ASSERT(!tabs_open(t, 7, NULL, 0, false, tm_view(3, 3), &live));
    ASSERT(tm_same_view(live, before) && tabs_count(t) == 2 && tabs_active(t) == 1);
    ASSERT(base_arena_mark(&arena) == mark);
    base_arena_free(&arena);
}

/* Points 2 and 3, spelled out. The model covers the combinations. */
static void order(void)
{
    fixture f = open_set(4);
    for (uint64_t owner = 1; owner <= 4; ++owner)
        ASSERT(add(&f, owner) && active_owner(&f) == owner);
    /* Recent first: 4 3 2 1. Two steps, then the frozen order wraps. */
    ASSERT(tabs_step(f.t, false, &f.live) && active_owner(&f) == 3);
    ASSERT(tabs_step(f.t, false, &f.live) && active_owner(&f) == 2);
    ASSERT(tabs_rename(f.t, 0, (const uint8_t *)"r", 1) && tabs_set_modified(f.t, 3, true));
    ASSERT(!tabs_select(f.t, 4, &f.live) && !tabs_close(f.t, 4, &f.live) && !tabs_reorder(f.t, 0, 4) && !add(&f, 5));
    ASSERT(tabs_step(f.t, false, &f.live) && active_owner(&f) == 1); /* refusals did not end the hold */
    ASSERT(tabs_step(f.t, false, &f.live) && active_owner(&f) == 4);
    ASSERT(tabs_step(f.t, true, &f.live) && active_owner(&f) == 1);
    ASSERT(tabs_step(f.t, true, &f.live) && active_owner(&f) == 2);
    tabs_release(f.t);
    tabs_release(f.t);
    ASSERT(tabs_step(f.t, false, &f.live) && active_owner(&f) == 4); /* 2 4 3 1 */
    ASSERT(tabs_reorder(f.t, 0, 3));                                /* ends the hold: 4 2 3 1 */
    ASSERT(tabs_step(f.t, false, &f.live) && active_owner(&f) == 2);
    /* Closing the held choice promotes it first, so its survivor is 4. */
    ASSERT(tabs_close(f.t, tabs_find(f.t, 2), &f.live) && active_owner(&f) == 4);
    ASSERT(tabs_close(f.t, tabs_active(f.t), &f.live) && active_owner(&f) == 3);
    ASSERT(tabs_close(f.t, 0, &f.live) && tabs_close(f.t, 0, &f.live));
    ASSERT(tabs_count(f.t) == 0 && tabs_active(f.t) == TABS_NONE);
    ASSERT(tm_same_view(f.live, (tabs_view){.preferred_col = UINT64_MAX}));
    ASSERT(!tabs_step(f.t, false, &f.live) && !tabs_close(f.t, 0, &f.live));
    base_arena_free(&f.arena);
}

static void switch_back(void)
{
    fixture f = open_set(3);
    ASSERT(add(&f, 1) && add(&f, 2) && add(&f, 3));
    tabs_view scrolled = {{{UINT64_C(0x123456789abcdef), 4711, 255, true}, true}, 77};
    ASSERT(tabs_select(f.t, 1, &f.live));
    f.live = scrolled;
    ASSERT(tabs_select(f.t, 0, &f.live) && !tm_same_view(f.live, scrolled));
    f.live = tm_view(100, 100);
    ASSERT(tabs_select(f.t, 1, &f.live) && tm_same_view(f.live, scrolled));
    ASSERT(tabs_step(f.t, false, &f.live) && tabs_step(f.t, true, &f.live) && tm_same_view(f.live, scrolled));
    ASSERT(add(&f, 3) == false && tm_same_view(f.live, scrolled));
    ASSERT(tabs_close(f.t, 0, &f.live) && tm_same_view(f.live, scrolled)); /* another tab */
    ASSERT(tabs_select(f.t, 0, &f.live) && tm_same_view(f.live, scrolled)); /* the active one */
    base_arena_free(&f.arena);
}

/* Every title at every width from 0 to 40, plain and modified, active or not. */
static void titles(void)
{
    for (uint32_t title = 0; title < TM_TITLES; ++title)
        for (uint32_t modified = 0; modified < 2; ++modified) {
            fixture f = open_set(TM_CAP);
            tm_model m = {.live = f.live};
            uint8_t bytes[TM_BYTES];
            size_t len = tm_bytes(title, bytes);
            for (uint32_t i = 0; i < 2; ++i) {
                ASSERT(tabs_open(f.t, i + 1, bytes, len, modified != 0, tm_view(i, i), &f.live));
                m.tab[i] = (tm_tab_ref){i + 1, tm_view(i, i), title, modified != 0};
                m.live = tm_view(i, i);
                m.active = i + 1;
                m.count = i + 1;
                tm_check(f.t, &m, &f.live);
                for (uint32_t cols = 0; cols <= 40; ++cols)
                    tm_check_strip(f.t, &m, cols);
            }
            base_arena_free(&f.arena);
        }
    /* A first cluster longer than the limit leaves an empty, cut title. The
     * bytes past the limit that decide it are few, whatever the length. */
    fixture f = open_set(2);
    static uint8_t huge[1u << 20];
    huge[0] = 'a';
    for (size_t i = 1; i + 1 < sizeof huge; i += 2)
        memcpy(huge + i, TM_MARK, 2);
    ASSERT(tabs_open(f.t, 1, huge, sizeof huge, false, f.live, &f.live));
    ASSERT(tabs_at(f.t, 0)->title_len == 0 && tabs_at(f.t, 0)->title_cut);
    render_cell cells[TABS_COLS_MIN], dots = {0};
    tm_glyph(NULL, (const uint8_t *)"\xe2\x80\xa6", 3, 1, &dots);
    tabs_strip(f.t, &tm_paint, cells, TABS_COLS_MIN);
    ASSERT(cells[1].glyph_index == dots.glyph_index && cells[2].atlas_slot == RENDER_NO_SLOT);
    /* The set's own bytes are a valid title for another tab and for itself. */
    ASSERT(tabs_open(f.t, 2, (const uint8_t *)"name", 4, false, f.live, &f.live));
    ASSERT(tabs_rename(f.t, 0, tabs_at(f.t, 1)->title, 4) && tabs_rename(f.t, 1, tabs_at(f.t, 1)->title + 1, 3));
    ASSERT(!memcmp(tabs_at(f.t, 0)->title, "name", 4) && !memcmp(tabs_at(f.t, 1)->title, "ame", 3));
    ASSERT(!tabs_at(f.t, 0)->title_cut && tabs_at(f.t, 1)->title_len == 3);
    base_arena_free(&f.arena);
}

/* Points 5 and 6 at every width from 0 to 400, for every count and choice. */
static void strip_widths(void)
{
    fixture f = open_set(TM_CAP);
    tm_model m = {.live = f.live};
    for (uint32_t cols = 0; cols <= TM_COLS; ++cols)
        tm_check_strip(f.t, &m, cols);
    for (uint8_t n = 0; n < TM_CAP; ++n) {
        tm_op(f.t, &m, &f.live, 0, (uint8_t)(n + 1), (uint8_t)(n + 1));
        for (uint8_t active = 0; active < m.count; ++active) {
            tm_op(f.t, &m, &f.live, 2, active, 0);
            for (uint32_t cols = 0; cols <= TM_COLS; ++cols)
                tm_check_strip(f.t, &m, cols);
        }
    }
    /* Selecting a visible tab leaves every tab where it is, from any start. */
    for (uint32_t cols = 1; cols <= TM_COLS; ++cols)
        for (uint32_t start = 0; start < TM_CAP; ++start) {
            ASSERT(tabs_select(f.t, start, &f.live));
            uint32_t first = tabs_hit(f.t, cols, 0), hit;
            for (uint32_t col = 0; col < cols && (hit = tabs_hit(f.t, cols, col)) != TABS_NONE; ++col)
                ASSERT(tabs_select(f.t, hit, &f.live) && tabs_hit(f.t, cols, 0) == first);
        }
    base_arena_free(&f.arena);
}

/* Point 7. One open touches the same number of records at every size, so N
 * opens are O(N). Restored owners can come in any order. */
static void linear_work(void)
{
    const uint32_t sizes[] = {10, 1000, 4096};
    uint64_t each = 0, strip = 0, inks = 0;
    for (size_t s = 0; s < 3; ++s)
        for (uint32_t descending = 0; descending < 2; ++descending) {
            uint32_t n = sizes[s];
            fixture f = open_set(n);
            uint64_t start = tabs_test_visits();
            for (uint32_t i = 0; i < n; ++i) {
                uint64_t before = tabs_test_visits();
                ASSERT(add(&f, descending ? n - i : i + 1));
                uint64_t cost = tabs_test_visits() - before;
                if (!each && i == 2) /* the first has no outgoing tab */
                    each = cost;
                ASSERT(cost && (i < 2 || cost == each));
            }
            uint64_t total = tabs_test_visits() - start;
            ASSERT(total <= each * n);
            uint64_t drawn = 0;
            tabs_paint paint = tm_paint;
            paint.ctx = &drawn;
            render_cell cells[96]; /* six tabs of the minimum width: fewer than the smallest set */
            ASSERT(tabs_select(f.t, 0, &f.live));
            start = tabs_test_visits();
            tabs_strip(f.t, &paint, cells, 96);
            uint64_t cost = tabs_test_visits() - start;
            if (!strip) {
                strip = cost;
                inks = drawn;
            }
            ASSERT(cost && drawn && cost == strip && drawn == inks);
            printf("tabs_test: %u opens touch %llu records (%llu each), a 96-column strip %llu\n", n,
                   (unsigned long long)total, (unsigned long long)each, (unsigned long long)strip);
            base_arena_free(&f.arena);
        }
}

static uint32_t next_random(uint32_t *x)
{
    *x ^= *x << 13;
    *x ^= *x >> 17;
    *x ^= *x << 5;
    return *x;
}

static void model(void)
{
    fixture f = open_set(TM_CAP);
    tm_model m = {.live = f.live};
    uint32_t x = 1;
    /* (G) at least 100,000 operations, docs/briefs/W2-tabs.md acceptance. */
    for (uint32_t i = 0; i < 100000; ++i) {
        uint32_t r = next_random(&x);
        tm_op(f.t, &m, &f.live, (uint8_t)(r >> 24), (uint8_t)(r >> 16), (uint8_t)(r >> 8));
        tm_check_strip(f.t, &m, next_random(&x) % (TM_COLS + 1));
    }
    base_arena_free(&f.arena);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } tests[] = {{"storage", storage}, {"order", order}, {"switch_back", switch_back}, {"titles", titles},
                 {"strip_widths", strip_widths}, {"linear_work", linear_work}, {"model", model}};
    uint32_t ran = 0;
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; ++i)
        if (argc < 2 || !strcmp(argv[1], tests[i].name)) {
            tests[i].run();
            ++ran;
        }
    ASSERT(ran);
    printf("tabs_test: %u tests passed\n", ran);
    return 0;
}
