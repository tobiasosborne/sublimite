#include "font/font_async_test_hooks.h"
#include "render/render.h"
#include "utf8/utf8.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }
#define KEY(s, span, form) ((font_key){BYTES(s), span, form})
enum {
    SHEET_SLOTS = RENDER_ASCII_COUNT + RENDER_TILE_MAX_SPAN,
    LIVE_CELLS = 4 /* Three admitted keys and one pressure key in the mixed screen. */
};
/* Finite failure deadline for the injected jobs, which use no system
 * discovery or external I/O. */
#define DEADLINE (os_now_ns() + UINT64_C(3000000000))

typedef enum { HOLD_NONE, HOLD_RESOLVE, HOLD_COMPOSE, HOLD_PUBLISH } hold;
typedef struct fixture {
    work_pool pool;
    base_arena arena;
    os_waitset wait;
    font_async *a;
    font_async_version v;
    bool synthetic, inkless_fallback;
    _Atomic bool resolved_blank;
    _Atomic int gate;
    _Atomic bool entered, release;
    _Atomic size_t prepares, composes, resolves;
    render_cell live[LIVE_CELLS];
    size_t rows, notifications;
    uint32_t last_slot;
    work_msg last_msg;
    bool saw_message;
    render *r;
} fixture;

static fixture *seam; /* Set before worker start and cleared after join. */

font_rc __real_font_prepare(base_arena *, const font_request *, const font_limits *,
    work_ctx *, font_family **, font_notice *);
font_rc __real_font_compose(base_arena *, const font_family *, font_key, uint8_t *, size_t, size_t);
font_rc __real_font_resolve(base_arena *, const font_family *, font_key, work_ctx *, const font_family **);
bool __real_work_publish(work_ctx *, const work_msg *);

static void gate(hold h)
{
    if (atomic_load(&seam->gate) != (int)h) return;
    atomic_store(&seam->entered, true);
    while (!atomic_load(&seam->release)) os_sleep_ns(UINT64_C(100000));
}

font_rc __wrap_font_prepare(base_arena *a, const font_request *req, const font_limits *lim,
                            work_ctx *w, font_family **out, font_notice *notice)
{
    assert(w->worker != WORK_FOREGROUND_WORKER);
    atomic_fetch_add(&seam->prepares, 1);
    return __real_font_prepare(a, req, lim, w, out, notice);
}

static uint8_t sample(font_key k)
{
    return (uint8_t)(1u + (k.cluster.data[0] + k.cluster.data[k.cluster.len - 1u] +
                            53u * k.span + 83u * (uint32_t)k.presentation) % 255u);
}

static bool private_use(font_key key)
{
    const uint8_t bytes[] = "\xef\x88\xa7"; /* U+F227 from R5. */
    return seam->inkless_fallback && key.cluster.len == sizeof bytes - 1 &&
        !memcmp(key.cluster.data, bytes, sizeof bytes - 1);
}

font_rc __wrap_font_compose(base_arena *a, const font_family *family, font_key key,
                            uint8_t *tile, size_t stride, size_t bytes)
{
    atomic_fetch_add(&seam->composes, 1);
    gate(HOLD_COMPOSE);
    if (private_use(key)) {
        if (!atomic_load(&seam->resolved_blank)) return FONT_NEED_FACE;
        memset(tile, 0, bytes);
        return FONT_EMPTY;
    }
    if (!seam->synthetic) return __real_font_compose(a, family, key, tile, stride, bytes);
    if (key.cluster.data[0] == 0x7f) return FONT_NEED_FACE;
    if (key.cluster.data[0] == 0x1f) return FONT_EMPTY;
    font_cell c = font_ascii(family)->cell;
    for (size_t y = 0; y < c.height; ++y) memset(tile + y * stride, sample(key), key.span * c.width);
    return FONT_OK;
}

font_rc __wrap_font_resolve(base_arena *a, const font_family *family, font_key key,
                            work_ctx *w, const font_family **out)
{
    assert(w->worker != WORK_FOREGROUND_WORKER);
    atomic_fetch_add(&seam->resolves, 1);
    gate(HOLD_RESOLVE);
    if (private_use(key)) {
        atomic_store(&seam->resolved_blank, true);
        *out = family;
        return FONT_OK;
    }
    if (seam->synthetic) return FONT_MISSING;
    return __real_font_resolve(a, family, key, w, out);
}

bool __wrap_work_publish(work_ctx *ctx, const work_msg *m)
{
    bool published = __real_work_publish(ctx, m);
    if (m->kind && published) gate(HOLD_PUBLISH);
    return published;
}

static size_t live_rows(void *p, font_async_version v)
{
    fixture *f = p;
    return v.generation == f->v.generation ? f->rows : 0;
}

static const render_cell *live_row(void *p, font_async_version v, size_t row, size_t *n)
{
    fixture *f = p;
    assert(v.generation == f->v.generation && row < f->rows);
    *n = 1;
    return f->live + row;
}

static void changed(void *p, font_async_version v, uint32_t at)
{
    fixture *f = p;
    ++f->notifications;
    f->last_slot = at;
    if (f->r) render_image_changed(f->r, (render_generation){v.owner, v.generation}, at);
}

static void receive(const work_msg *m, void *p)
{
    fixture *f = p;
    if (!font_async_event(f->a, m)) return;
    f->last_msg = *m;
    f->saw_message = true;
    assert(!font_async_event(f->a, m));
}

static void drain(fixture *f)
{
    do (void)work_mailbox_drain(&f->pool, receive, f);
    while (work_mailbox_pending(&f->pool));
}

static void wait_pool(fixture *f, uint64_t deadline)
{
    os_wait_event event;
    size_t count = 0;
    assert(os_waitset_wait(&f->wait, deadline, &event, 1, &count) == OS_OK && count == 1);
}

static void enter(fixture *f, hold h)
{
    drain(f); /* No edge from the previous case may satisfy this one. */
    atomic_store(&f->entered, false);
    atomic_store(&f->release, false);
    atomic_store(&f->gate, (int)h);
}

static void await_gate(fixture *f)
{
    uint64_t deadline = DEADLINE;
    while (!atomic_load(&f->entered)) {
        assert(os_now_ns() < deadline);
        os_sleep_ns(UINT64_C(100000));
    }
}

static void release(fixture *f)
{
    atomic_store(&f->gate, HOLD_NONE);
    atomic_store(&f->release, true);
}

static void init(fixture *f, size_t slots, bool synthetic)
{
    *f = (fixture){.wait = OS_WAITSET_INIT, .synthetic = synthetic};
    seam = f;
    /* The landed font bench grants at both signed bakes, with no external
     * files in this suite. The live grant covers the whole mixed screen. */
    font_async_caps caps = {{2, 0, 1u << 16, 8, 512, 32768, 16, 30}, slots, LIVE_CELLS};
    font_async_size size;
    assert(font_async_measure(&caps, &size) == FONT_ASYNC_OK);
    assert(size.source_bytes == LIVE_CELLS * sizeof(render_cell));
    assert(base_arena_init(&f->arena, size.service_bytes) == 0);
    assert(work_pool_init_foreground(&f->pool, 1, 0) == 0);
    assert(os_waitset_init(&f->wait) == OS_OK);
    assert(os_waitset_add(&f->wait, os_wake_fd(work_pool_wake(&f->pool)), OS_WAIT_IN, 1) == OS_OK);
    font_async_sources sources = {f, live_rows, live_row, changed};
    --f->arena.size;
    assert(font_async_open(&f->arena, &f->pool, 1, &caps, sources, font_bootstrap(15), &f->a) ==
           FONT_ASYNC_CAPACITY);
    assert(!f->a && !base_arena_mark(&f->arena));
    ++f->arena.size;
    /* The arena may have been used before. Untouched buckets cannot
     * depend on anonymous mappings supplying their initial contents. */
    memset(f->arena.base, 0xa5, size.service_bytes);
    assert(font_async_open(&f->arena, &f->pool, 1, &caps, sources, font_bootstrap(15), &f->a) == FONT_ASYNC_OK);
    font_async_update update;
    assert(font_async_step(f->a, 0, &update) == FONT_ASYNC_OK);
    f->v = update.version;
}

static void close_fixture(fixture *f)
{
    uint64_t deadline = DEADLINE;
    for (;;) {
        drain(f);
        if (font_async_close(f->a) == FONT_ASYNC_OK) break;
        wait_pool(f, deadline);
    }
    f->a = NULL;
    assert(base_arena_mark(&f->arena) == 0);
    work_pool_shutdown(&f->pool);
    os_waitset_close(&f->wait);
    base_arena_free(&f->arena);
    seam = NULL;
}

static bool blank(render_cell c) { return !c.glyph_index && c.atlas_slot == RENDER_NO_SLOT; }
static render_image_id image(render_cell c) { return (render_image_id){c.atlas_slot, c.glyph_index}; }
static uint64_t paint(fixture *f) { return font_async_paint_serial(f->a, f->v); }

static render_cell lookup(fixture *f, font_key k, font_async_rc want)
{
    render_cell c = {.fg = 0xabcdef, .bg = 0x102030, .attrs = RENDER_ATTR_CURSOR};
    font_async_rc rc = font_async_lookup(f->a, f->v, k, &c);
    if (rc != want) fprintf(stderr, "lookup len=%zu lead=%02x span=%u rc=%d expected=%d\n",
                            k.cluster.len, k.cluster.data ? k.cluster.data[0] : 0, k.span, rc, want);
    assert(rc == want);
    assert(c.fg == 0xabcdef && c.bg == 0x102030 && c.attrs == RENDER_ATTR_CURSOR);
    return c;
}

static void pump(fixture *f, uint64_t deadline, uint64_t serial, font_async_update *update)
{
    for (;;) {
        drain(f);
        (void)font_async_test_counts(f->a);
        font_async_rc rc = font_async_step(f->a, 1, update);
        font_async_counts count = font_async_test_counts(f->a);
        assert(count.heads <= 1 && count.jobs <= 1);
        assert(os_now_ns() < deadline);
        if (rc == FONT_ASYNC_OK) {
            if (update->request_serial == serial) return;
        } else if (rc == FONT_ASYNC_WAIT) wait_pool(f, deadline);
        else assert(rc == FONT_ASYNC_MORE);
    }
}

static void settle(fixture *f, uint64_t before)
{
    uint64_t deadline = DEADLINE;
    font_async_update update;
    (void)font_async_test_counts(f->a);
    do pump(f, deadline, 0, &update); while (paint(f) == before);
    assert(paint(f) == before + 1u);
}

static render_tile_view tile(fixture *f, render_cell c)
{
    render_tile_view view;
    assert(font_async_tile(f->a, f->v, image(c), &view) == FONT_ASYNC_OK);
    assert(view.rect.width && view.rect.height);
    return view;
}

static void expect_sample(fixture *f, render_cell cell, font_key key)
{
    render_tile_view t = tile(f, cell);
    assert(t.span == key.span);
    for (size_t y = 0; y < t.rect.height; ++y)
        for (size_t x = 0; x < t.rect.width; ++x)
            assert(t.page[(t.rect.y + y) * t.stride + t.rect.x + x] == sample(key));
}

static void bootstrap(void)
{
    fixture f;
    init(&f, 2, false);
    assert(font_async_sheet(f.a, f.v) == font_bootstrap(15));
    render_cell ascii = lookup(&f, KEY("Q", 1, FONT_TEXT), FONT_ASYNC_OK);
    assert(ascii.glyph_index && ascii.atlas_slot == 'Q' - ' ');
    assert(tile(&f, ascii).span == 1);
    assert(blank(lookup(&f, KEY(" ", 1, FONT_TEXT), FONT_ASYNC_OK)));
    render_cell wide = lookup(&f, (font_key){{NULL, FONT_KEY_MAX_BYTES + 1u}, 2, FONT_EMOJI},
                              FONT_ASYNC_LIMIT);
    render_tile_view mark = tile(&f, wide);
    assert(mark.span == 2);
    for (size_t y = 0; y < mark.rect.height; ++y)
        for (size_t x = mark.rect.width / 2u; x < mark.rect.width; ++x)
            assert(mark.page[y * mark.stride + x] == 0);
    assert(blank(lookup(&f, KEY("é", 1, FONT_TEXT), FONT_ASYNC_OK)));
    assert(!atomic_load(&f.prepares) && !atomic_load(&f.composes));
    close_fixture(&f);
}

static void caps(void)
{
    font_async_caps huge = {{2, 0, 1u << 16, 8, 513, 32768, 16, 30}, 1, 1};
    font_async_size untouched = {1, 2, 3};
    assert(font_async_measure(&huge, &untouched) == FONT_ASYNC_LIMIT);
    assert(untouched.bank_bytes == 1 && untouched.service_bytes == 2 && untouched.source_bytes == 3);
    fixture f;
    init(&f, 5, true);
    font_async_test_collide(f.a);
    uint8_t exact[FONT_KEY_MAX_BYTES];
    memset(exact, 'a', sizeof exact);
    font_key k = {{exact, sizeof exact}, 1, FONT_TEXT};
    for (uint8_t i = 0; i < 4; ++i) {
        exact[1] = exact[sizeof exact - 1u] = i;
        assert(blank(lookup(&f, k, FONT_ASYNC_OK)));
        font_async_counts c = font_async_test_counts(f.a);
        assert(c.hashed == sizeof exact && c.copied == sizeof exact && c.ways == 4);
        assert(c.compared == i * sizeof exact && !c.cells && !c.entries && !c.jobs);
    }
    exact[1] = exact[sizeof exact - 1u] = 4;
    assert(lookup(&f, k, FONT_ASYNC_PRESSURE).atlas_slot == RENDER_ASCII_COUNT);
    font_async_counts c = font_async_test_counts(f.a);
    assert(c.ways == 4 && c.compared == 4 * sizeof exact && !c.copied && !c.cells && !c.entries);
    exact[1] = exact[sizeof exact - 1u] = 3;
    assert(blank(lookup(&f, k, FONT_ASYNC_OK)));
    assert(font_async_test_counts(f.a).ways == 4);
    k.cluster = (font_bytes){NULL, FONT_KEY_MAX_BYTES + 1};
    assert(lookup(&f, k, FONT_ASYNC_LIMIT).atlas_slot == RENDER_ASCII_COUNT);
    c = font_async_test_counts(f.a);
    assert(!c.hashed && !c.compared && !c.copied && !c.ways && !c.entries);
    font_async_update u;
    assert(font_async_step(f.a, 0, &u) == FONT_ASYNC_MORE);
    c = font_async_test_counts(f.a);
    assert(!c.heads && !c.jobs);
    for (size_t i = 0; i < 4; ++i) settle(&f, paint(&f));
    k.cluster = (font_bytes){exact, sizeof exact};
    for (uint8_t i = 0; i < 4; ++i) {
        exact[1] = exact[sizeof exact - 1u] = i;
        expect_sample(&f, lookup(&f, k, FONT_ASYNC_OK), k);
    }
    close_fixture(&f);
}

static void pressure(void)
{
    fixture f;
    init(&f, 2, true);
    font_key old = KEY("old", 1, FONT_TEXT), young = KEY("young", 1, FONT_TEXT);
    font_key more = KEY("more", 2, FONT_EMOJI);
    uint64_t p = paint(&f);
    assert(blank(lookup(&f, old, FONT_ASYNC_OK)));
    settle(&f, p);
    render_cell o = lookup(&f, old, FONT_ASYNC_OK);
    expect_sample(&f, o, old);
    p = paint(&f);
    assert(blank(lookup(&f, young, FONT_ASYNC_OK)));
    settle(&f, p);
    render_cell y = lookup(&f, young, FONT_ASYNC_OK);
    f.rows = 3;
    f.live[0] = lookup(&f, KEY("X", 1, FONT_TEXT), FONT_ASYNC_OK);
    f.live[2] = o; /* Overscan is the only accepted row that names old. */
    p = paint(&f);
    (void)font_async_test_counts(f.a);
    assert(lookup(&f, more, FONT_ASYNC_PRESSURE).atlas_slot == RENDER_ASCII_COUNT + 1u);
    font_async_counts count = font_async_test_counts(f.a);
    assert(count.rows == 3 && count.cells == 3 && count.entries == 2);
    assert(paint(&f) == p);
    /* The speculative young glyph is protected for one decoration. After
     * the grace period the overscan glyph is still live and young goes. */
    for (size_t i = 0; i < LIVE_CELLS; ++i)
        (void)lookup(&f, KEY("X", 1, FONT_TEXT), FONT_ASYNC_OK);
    assert(blank(lookup(&f, more, FONT_ASYNC_OK)));
    assert(paint(&f) == p + 1u);
    render_tile_view t;
    assert(font_async_tile(f.a, f.v, image(y), &t) == FONT_ASYNC_STALE);
    expect_sample(&f, o, old);
    settle(&f, p + 1u);
    render_cell n = lookup(&f, more, FONT_ASYNC_OK);
    assert(n.atlas_slot == y.atlas_slot && n.glyph_index != y.glyph_index);
    expect_sample(&f, n, more);
    f.live[1] = n;
    p = paint(&f);
    size_t notifications = f.notifications;
    for (size_t i = 0; i < 2; ++i)
        assert(lookup(&f, young, FONT_ASYNC_PRESSURE).atlas_slot == RENDER_ASCII_COUNT);
    assert(paint(&f) == p && f.notifications == notifications);
    close_fixture(&f);
}

/* A caller decorates in screen order and accepts only a current paint stamp.
 * A newly accepted pressure picture gets one more pass, even with no input.
 * The same picture then waits for a new settlement or publication. */
static size_t app_screen(fixture *f, const font_key *keys, size_t count, size_t job_limit)
{
    assert(count <= LIVE_CELLS);
    uint64_t accepted = 0, deadline = DEADLINE;
    size_t jobs = 0;
    bool decorate = true, idle = false;
    drain(f);
    (void)font_async_test_counts(f->a);
    for (;;) {
        uint64_t stamp = paint(f);
        if (decorate || stamp != accepted) {
            render_cell next[LIVE_CELLS] = {0};
            bool pressure = false;
            for (size_t i = 0; i < count; ++i) {
                font_async_rc rc = font_async_lookup(f->a, f->v, keys[i], &next[i]);
                assert(rc == FONT_ASYNC_OK || rc == FONT_ASYNC_PRESSURE);
                pressure |= rc == FONT_ASYNC_PRESSURE;
            }
            decorate = true;
            if (paint(f) == stamp) {
                bool new_picture = f->rows != count || memcmp(f->live, next, count * sizeof *next);
                memcpy(f->live, next, count * sizeof *next);
                f->rows = count;
                accepted = stamp;
                decorate = pressure && new_picture;
            }
        }
        drain(f);
        font_async_update update;
        font_async_rc rc = font_async_step(f->a, 1, &update);
        jobs += font_async_test_counts(f->a).jobs;
        if (jobs > job_limit)
            fprintf(stderr, "app_screen: %zu jobs for %zu cells, expected at most %zu\n",
                    jobs, count, job_limit);
        assert(jobs <= job_limit && os_now_ns() < deadline);
        if (decorate || paint(f) != accepted || rc == FONT_ASYNC_MORE) {
            idle = false;
            continue;
        }
        /* An OK can announce paint while another lease is still running. */
        if (rc == FONT_ASYNC_OK) {
            if (idle) return jobs;
            idle = true;
        } else {
            assert(rc == FONT_ASYNC_WAIT);
            idle = false;
            wait_pool(f, deadline);
        }
    }
}

static void app_pressure(void)
{
    fixture f;
    const font_key text[] = {
        KEY("é", 1, FONT_TEXT), KEY("ñ", 1, FONT_TEXT), KEY("ö", 1, FONT_TEXT)
    };
    init(&f, 2, true);
    assert(app_screen(&f, text, 3, 3) == 3); /* Bootstrap and two resident compositions. */
    expect_sample(&f, f.live[0], text[0]);
    expect_sample(&f, f.live[1], text[1]);
    assert(f.live[2].atlas_slot == RENDER_ASCII_COUNT);
    assert(app_screen(&f, text, 3, 0) == 0);
    assert(app_screen(&f, text + 2, 1, 1) == 1); /* Pure scroll. */
    expect_sample(&f, f.live[0], text[2]);
    assert(app_screen(&f, text + 2, 1, 0) == 0);
    close_fixture(&f);
}

static void app_mixed_pressure(void)
{
    fixture f;
    const font_key first[] = {
        KEY("\x1f!", 1, FONT_TEXT), KEY("é", 1, FONT_TEXT),
        KEY("\x7f!", 1, FONT_TEXT), KEY("ö", 1, FONT_TEXT)
    };
    const font_key second[] = {
        KEY("\x1f?", 1, FONT_TEXT), KEY("ñ", 1, FONT_TEXT),
        KEY("\x7f?", 1, FONT_TEXT), KEY("ü", 1, FONT_TEXT)
    };
    init(&f, 3, true);
    /* Mixed screen has one EMPTY and one MISSING, which adds a resolve job. */
    assert(app_screen(&f, first, LIVE_CELLS, 5) == 5);
    assert(blank(f.live[0]));
    expect_sample(&f, f.live[1], first[1]);
    assert(f.live[2].atlas_slot == RENDER_ASCII_COUNT && f.live[3].atlas_slot == RENDER_ASCII_COUNT);
    assert(app_screen(&f, first, LIVE_CELLS, 0) == 0);
    assert(app_screen(&f, first + 3, 1, 1) == 1);
    expect_sample(&f, f.live[0], first[3]);

    /* Switch screens with the prior publication still live on the first pass. */
    assert(app_screen(&f, second, LIVE_CELLS, 5) > 0);
    assert(blank(f.live[0]));
    assert(f.live[2].atlas_slot == RENDER_ASCII_COUNT);
    size_t ink_cell = f.live[1].atlas_slot == RENDER_ASCII_COUNT ? 3u : 1u;
    size_t refused = ink_cell == 1 ? 3u : 1u;
    expect_sample(&f, f.live[ink_cell], second[ink_cell]);
    assert(f.live[refused].atlas_slot == RENDER_ASCII_COUNT);
    assert(app_screen(&f, second, LIVE_CELLS, 0) == 0);
    assert(app_screen(&f, second + refused, 1, 1) == 1);
    expect_sample(&f, f.live[0], second[refused]);
    close_fixture(&f);
}

static void presentation(void)
{
    fixture f;
    init(&f, 16, true); /* Two slots per witness keep bucket pressure out of this case. */
    /* Include the signed examples, an East Asian Wide default-text scalar,
     * a VS15 form, an RI pair and a ZWJ cluster. The landed font_compose_test
     * enumerates the pinned default-text property set against real faces. */
    const font_key keys[] = {
        {BYTES("©"), 1, FONT_TEXT}, {BYTES("©️"), 2, FONT_EMOJI},
        {BYTES("®︎"), 1, FONT_TEXT}, {BYTES("〰"), 2, FONT_TEXT},
        {BYTES("❤"), 1, FONT_TEXT}, {BYTES("‼️"), 2, FONT_EMOJI},
        {BYTES("🇦🇺"), 2, FONT_EMOJI}, {BYTES("👩‍💻"), 2, FONT_EMOJI}
    };
    for (size_t i = 0; i < sizeof keys / sizeof *keys; ++i) {
        int width = 0;
        size_t used = 0;
        utf8_cseg seg = {0};
        size_t len = keys[i].cluster.len;
        assert(utf8_cluster_step(&seg, keys[i].cluster.data, len, len, 1, &used, &width) == UTF8_G_END);
        assert(used == len);
        assert(width == (int)keys[i].span);
        uint64_t p = paint(&f);
        assert(blank(lookup(&f, keys[i], FONT_ASYNC_OK)));
        settle(&f, p);
        expect_sample(&f, lookup(&f, keys[i], FONT_ASYNC_OK), keys[i]);
    }
    close_fixture(&f);
}

static void occupied_bulk(void)
{
    fixture f;
    init(&f, 3, true);
    font_key absent = KEY("\x7f!", 2, FONT_EMOJI), resident = KEY("é", 1, FONT_TEXT);
    enter(&f, HOLD_RESOLVE);
    assert(blank(lookup(&f, absent, FONT_ASYNC_OK)));
    uint64_t deadline = DEADLINE;
    do {
        drain(&f);
        font_async_update u;
        (void)font_async_step(f.a, 3, &u);
        if (!atomic_load(&f.resolves)) {
            assert(os_now_ns() < deadline);
            os_sleep_ns(UINT64_C(100000));
        }
    } while (!atomic_load(&f.resolves));
    await_gate(&f);
    uint64_t p = paint(&f);
    assert(blank(lookup(&f, resident, FONT_ASYNC_OK)));
    settle(&f, p);
    expect_sample(&f, lookup(&f, resident, FONT_ASYNC_OK), resident);
    assert(blank(lookup(&f, absent, FONT_ASYNC_OK)));
    assert(atomic_load(&f.resolves) == 1u);
    drain(&f);
    assert(font_async_close(f.a) == FONT_ASYNC_WAIT);
    assert(font_async_paint_serial(f.a, f.v) == 0);
    release(&f);
    close_fixture(&f);
}

static void delayed_banks(void)
{
    fixture f;
    init(&f, 2, true);
    font_request a = {.px = 30}, b = {.px = 16};
    /* Leave A's published result in the mailbox while requests B and A
     * arrive, and keep its worker lease physically open across both. */
    enter(&f, HOLD_PUBLISH);
    assert(font_async_request(f.a, 1, &a) == FONT_ASYNC_OK);
    font_async_update update;
    assert(font_async_step(f.a, 1, &update) == FONT_ASYNC_WAIT);
    await_gate(&f);
    assert(font_async_request(f.a, 2, &b) == FONT_ASYNC_OK);
    assert(font_async_request(f.a, 3, &a) == FONT_ASYNC_OK);
    assert(font_async_request(f.a, 2, &b) == FONT_ASYNC_STALE);
    assert(lookup(&f, KEY("Z", 1, FONT_TEXT), FONT_ASYNC_OK).glyph_index);
    release(&f);
    pump(&f, DEADLINE, 3, &update);
    assert(update.cell.height == 30 && update.version.generation > f.v.generation);
    font_async_version stale = update.version;
    assert(f.saw_message);
    work_msg late = f.last_msg;
    assert(font_async_request(f.a, 4, &b) == FONT_ASYNC_OK);
    font_async_activate(f.a, stale);
    assert(!font_async_paint_serial(f.a, stale) && paint(&f));
    pump(&f, DEADLINE, 4, &update);
    assert(update.cell.height == 16);
    assert(!font_async_event(f.a, &late));
    font_async_activate(f.a, update.version);
    assert(!paint(&f));
    f.v = update.version;
    uint64_t before = paint(&f);
    assert(before);
    font_request oversize = {.px = 60}; /* Twice this fixture's 30 px height grant. */
    drain(&f);
    assert(font_async_request(f.a, 5, &oversize) == FONT_ASYNC_OK);
    uint64_t deadline = DEADLINE;
    for (;;) {
        drain(&f);
        font_async_rc rc = font_async_step(f.a, 1, &update);
        if (rc == FONT_ASYNC_CAPACITY) break;
        assert(rc == FONT_ASYNC_WAIT || rc == FONT_ASYNC_MORE);
        if (rc == FONT_ASYNC_WAIT) wait_pool(&f, deadline);
    }
    assert(update.request_serial == 5 && update.notice.primary == FONT_CAPACITY);
    assert(update.version.generation == f.v.generation && paint(&f) == before);
    close_fixture(&f);
}

static void hold_foreground(work_ctx *w)
{
    (void)w;
    gate(HOLD_COMPOSE);
}

static void cancel_compose(bool queued)
{
    fixture f;
    init(&f, 2, true);
    assert(blank(lookup(&f, KEY("warm", 1, FONT_TEXT), FONT_ASYNC_OK)));
    settle(&f, paint(&f));
    enter(&f, HOLD_COMPOSE);
    if (queued) {
        work_handle h = work_submit(&f.pool,
            (work_job){hold_foreground, NULL, 0, WORK_FOREGROUND});
        assert(h.epoch);
        await_gate(&f);
    }
    assert(blank(lookup(&f, KEY("cold", 1, FONT_TEXT), FONT_ASYNC_OK)));
    font_async_update update;
    assert(font_async_step(f.a, 1, &update) == FONT_ASYNC_WAIT);
    if (!queued) await_gate(&f);
    assert(font_async_close(f.a) == (queued ? FONT_ASYNC_OK : FONT_ASYNC_WAIT));
    if (queued) f.a = NULL;
    release(&f);
    close_fixture(&f);
}

static void fill_mailbox(work_ctx *w)
{
    work_msg m = {0};
    for (size_t i = 0; i < WORK_MAILBOX_CAP; ++i) assert(work_publish(w, &m));
}

static void mailbox(bool cancel_full)
{
    fixture f;
    init(&f, 2, true);
    font_key k = KEY("warm", 1, FONT_TEXT);
    assert(blank(lookup(&f, k, FONT_ASYNC_OK)));
    settle(&f, paint(&f));
    drain(&f);
    work_handle fill = work_submit(&f.pool, (work_job){fill_mailbox, NULL, 0, WORK_FOREGROUND});
    assert(fill.epoch);
    uint64_t deadline = DEADLINE;
    while (!work_handle_finished(&f.pool, fill)) assert(os_now_ns() < deadline);
    k = KEY("cold", 1, FONT_TEXT);
    assert(blank(lookup(&f, k, FONT_ASYNC_OK)));
    uint64_t p = paint(&f);
    font_async_update u;
    assert(font_async_step(f.a, 1, &u) == FONT_ASYNC_WAIT);
    while (!atomic_load(&f.pool.dropped_full)) assert(os_now_ns() < deadline);
    assert(blank(lookup(&f, k, FONT_ASYNC_OK)) && paint(&f) == p);
    if (!cancel_full) {
        settle(&f, p);
        expect_sample(&f, lookup(&f, k, FONT_ASYNC_OK), k);
    } else {
        font_async_rc rc = font_async_close(f.a);
        assert(rc == FONT_ASYNC_WAIT || rc == FONT_ASYNC_OK);
        if (rc == FONT_ASYNC_OK) f.a = NULL;
    }
    assert(atomic_load(&f.composes) == 2u);
    close_fixture(&f);
}

static void delivered(bool cancel_delivered)
{
    fixture f;
    init(&f, 2, true);
    assert(blank(lookup(&f, KEY("warm", 1, FONT_TEXT), FONT_ASYNC_OK)));
    settle(&f, paint(&f));
    enter(&f, HOLD_PUBLISH);
    font_key k = KEY("cold", 1, FONT_TEXT);
    assert(blank(lookup(&f, k, FONT_ASYNC_OK)));
    uint64_t p = paint(&f);
    font_async_update u;
    assert(font_async_step(f.a, 1, &u) == FONT_ASYNC_WAIT);
    await_gate(&f);
    drain(&f);
    assert(font_async_step(f.a, 1, &u) == FONT_ASYNC_WAIT);
    assert(paint(&f) == p && blank(lookup(&f, k, FONT_ASYNC_OK)));
    if (cancel_delivered) assert(font_async_close(f.a) == FONT_ASYNC_WAIT);
    release(&f);
    if (!cancel_delivered) {
        settle(&f, p);
        expect_sample(&f, lookup(&f, k, FONT_ASYNC_OK), k);
    }
    close_fixture(&f);
}

typedef struct null_source {
    fixture *f;
    render_stamp stamp;
    render_cell cell;
} null_source;

static render_stamp current(void *ctx)
{
    null_source *s = ctx;
    render_stamp stamp = s->stamp;
    stamp.paint = paint(s->f);
    return stamp;
}

static render_rc get_run(void *ctx, size_t index, render_strip *out)
{
    (void)ctx;
    assert(index == 0);
    *out = (render_strip){0, 1};
    return RENDER_OK;
}

static render_rc get_row(void *ctx, uint32_t row, render_cell_span *out)
{
    null_source *s = ctx;
    assert(row == 0);
    *out = (render_cell_span){&s->cell, 1};
    return RENDER_OK;
}

static render_rc get_region(void *ctx, render_region_view *out)
{
    (void)ctx;
    *out = (render_region_view){.mode = RENDER_REMOVE};
    return RENDER_OK;
}

static render_image_state directory(void *ctx, render_generation g, uint32_t at, render_image_id *id)
{
    fixture *f = ctx;
    return font_async_identity(f->a, (font_async_version){g.owner, g.generation}, at, id)
        ? RENDER_IMAGE_INK : RENDER_IMAGE_VACANT;
}

static render_image_state get_identity(void *ctx, uint32_t at, render_image_id *id)
{
    null_source *s = ctx;
    return directory(s->f, s->stamp.font, at, id);
}

static render_rc get_tile(void *ctx, render_image_id id, render_tile_view *out)
{
    null_source *s = ctx;
    return font_async_tile(s->f->a, s->f->v, id, out) == FONT_ASYNC_OK ? RENDER_OK : RENDER_STALE;
}

static render_rc submit_frame(render *r, os_waitset *wait, os_wake *wake,
    const render_offer *offer, const render_source *source, render_frame_id *frame, render_need *need)
{
    uint64_t deadline = DEADLINE;
    for (;;) {
        os_wake_drain(wake);
        render_rc rc = render_submit(r, offer, source, frame, need);
        if (rc != RENDER_WAIT) return rc;
        os_wait_event ev;
        size_t count = 0;
        assert(os_waitset_wait(wait, deadline, &ev, 1, &count) == OS_OK && count == 1);
    }
}

static void finish_frame(render *r, os_waitset *wait, os_wake *wake)
{
    uint64_t deadline = DEADLINE;
    for (;;) {
        os_wake_drain(wake);
        render_wake pending;
        (void)render_pending(r, &pending);
        render_notice notice;
        while (pending.feedback.take(pending.feedback.ctx, &notice))
            assert(render_event(r, &notice) == RENDER_OK);
        render_counters c;
        render_stats(r, &c);
        if (c.state == RENDER_IDLE || c.state == RENDER_RETIRING) return;
        os_wait_event ev;
        size_t count = 0;
        assert(os_waitset_wait(wait, deadline, &ev, 1, &count) == OS_OK && count == 1);
    }
}

static void r5_and_stale_submit(void)
{
    fixture f;
    init(&f, 2, false);
    /* Inject the pin's U+F227 coverage in the worker after discovery.
     * The producer's all-zero fallback tile consumes one cell. */
    f.inkless_fallback = true;
    font_key space = KEY("\xef\x88\xa7", 1, FONT_TEXT), other = KEY("é", 1, FONT_TEXT);
    uint64_t p = paint(&f);
    assert(blank(lookup(&f, space, FONT_ASYNC_OK)));
    settle(&f, p);
    assert(atomic_load(&f.resolves) == 1 && atomic_load(&f.composes) == 2);
    const font_sheet *cold = font_async_sheet(f.a, f.v);
    uint32_t w = cold->cell.width, h = cold->cell.height;
    render_tile_view tiles[SHEET_SLOTS];
    for (uint32_t i = 0; i < RENDER_ASCII_COUNT; ++i)
        tiles[i] = (render_tile_view){{i, 1}, cold->r8.data, cold->r8.len, cold->stride,
            RENDER_ASCII_COUNT * w, h, 1, {i * w, 0, w, h}};
    for (uint32_t i = 0; i < 2; ++i) {
        font_bytes mark = cold->marker_r8[i];
        uint32_t width = (i + 1u) * w;
        tiles[RENDER_ASCII_COUNT + i] = (render_tile_view){{RENDER_ASCII_COUNT + i, 1},
            mark.data, mark.len, width, width, h, i + 1u, {0, 0, width, h}};
    }
    const render_sheet sheet = {tiles, SHEET_SLOTS, RENDER_ASCII_COUNT,
                                {{RENDER_ASCII_COUNT, 1}, {RENDER_ASCII_COUNT + 1u, 1}}};
    render_generation g = {f.v.owner, f.v.generation};
    render_binding binding = {1, 1, g, w, h, 1, 1, w, h, w * sizeof(uint32_t),
                              {0, SHEET_SLOTS}, {SHEET_SLOTS, 2}, 0};
    size_t tile_bytes = 2u * w * h, atlas = (SHEET_SLOTS + 2u) * tile_bytes;
    render_limits lim = {.client_width = w, .client_height = h, .cols = 1, .rows = 1,
        .cell_width = w, .cell_height = h, .cells = 1, .target_bytes = w * h * sizeof(uint32_t),
        .sheet_slots = SHEET_SLOTS, .runtime_slots = 2, .atlas_bytes = atlas,
        .tile_descriptors = 1, .tile_bytes = tile_bytes};
    os_wake wake;
    os_waitset wait = OS_WAITSET_INIT;
    base_arena arena;
    /* Renderer reserves the atlas, a prepaid sheet copy, and small scene
     * records and command state. Four atlas extents cover the fixture. */
    assert(base_arena_init(&arena, 4u * atlas) == 0);
    assert(os_wake_init(&wake) == OS_OK && os_waitset_init(&wait) == OS_OK);
    assert(os_waitset_add(&wait, os_wake_fd(&wake), OS_WAIT_IN, 1) == OS_OK);
    render_setup setup = {.limits = lim, .driver = render_driver_null(), .wake = &wake,
                          .recovery_slots = 1, .directory_ctx = &f, .directory = directory};
    assert(render_open(&arena, &setup, &f.r) == RENDER_OK);
    tiles[0].rect.width = 0;
    assert(render_bind(f.r, &binding, &sheet, NULL) == RENDER_INVALID);
    tiles[0].rect.width = w;
    assert(render_bind(f.r, &binding, &sheet, NULL) == RENDER_OK);
    null_source ctx = {.f = &f, .stamp = {.surface = 1, .geometry = 1, .font = g, .buffer = 1,
        .text = 1, .layout_owner = 1, .layout_serial = 1, .paint = paint(&f), .composition = 1}};
    render_source source = {&ctx, current, get_run, get_row, get_region, get_identity, get_tile};
    render_offer offer = {.mode = RENDER_FULL, .cols = 1, .rows = 1, .run_count = 1, .region = RENDER_REMOVE,
                          .tile_descriptors = 1, .tile_bytes = tile_bytes,
                          .scroll = {.overscan_row = RENDER_NO_ROW}};
    render_frame_id frame;
    /* Switch away and back to the same EMPTY key, with a different buffer
     * identity each time. The null renderer must accept both full frames. */
    for (size_t i = 0; i < 3; ++i) {
        ctx.cell = lookup(&f, i == 1 ? KEY("X", 1, FONT_TEXT) : space, FONT_ASYNC_OK);
        assert(i == 1 || blank(ctx.cell));
        ctx.stamp.paint = paint(&f);
        offer.stamp = ctx.stamp;
        assert(submit_frame(f.r, &wait, &wake, &offer, &source, &frame, NULL) == RENDER_OK);
        finish_frame(f.r, &wait, &wake);
        render_counters count;
        render_stats(f.r, &count);
        assert(!count.tiles);
        ctx.stamp.base = frame;
        ++ctx.stamp.buffer;
        ++ctx.stamp.composition;
    }

    p = paint(&f);
    assert(blank(lookup(&f, other, FONT_ASYNC_OK)));
    settle(&f, p);
    ctx.cell = lookup(&f, other, FONT_ASYNC_OK);
    ctx.stamp.paint = paint(&f);
    offer.stamp = ctx.stamp; /* Keep the same candidate stamp across the slice. */
    for (size_t i = 0; i < LIVE_CELLS; ++i)
        (void)lookup(&f, KEY("X", 1, FONT_TEXT), FONT_ASYNC_OK);
    assert(blank(lookup(&f, space, FONT_ASYNC_OK))); /* Touch EMPTY after preparing the candidate. */
    assert(blank(lookup(&f, KEY("ñ", 1, FONT_TEXT), FONT_ASYNC_OK)));
    assert(paint(&f) == offer.stamp.paint + 1u);
    render_tile_view stale;
    assert(font_async_tile(f.a, f.v, image(ctx.cell), &stale) == FONT_ASYNC_STALE);
    render_need need;
    assert(submit_frame(f.r, &wait, &wake, &offer, &source, &frame, &need) == RENDER_STALE);
    assert(need.field == RENDER_FIELD_STAMP);
    uint64_t deadline = DEADLINE;
    os_wake_drain(&wake);
    render_rc rc;
    while ((rc = render_close(f.r)) == RENDER_WAIT) {
        os_wait_event ev;
        size_t count = 0;
        assert(os_waitset_wait(&wait, deadline, &ev, 1, &count) == OS_OK && count == 1);
        os_wake_drain(&wake);
    }
    assert(rc == RENDER_OK);
    f.r = NULL;
    os_waitset_close(&wait);
    os_wake_close(&wake);
    base_arena_free(&arena);
    close_fixture(&f);
}

typedef enum { MODEL_VACANT, MODEL_PENDING, MODEL_INK, MODEL_EMPTY, MODEL_MISSING } model_state;
typedef struct model_slot {
    model_state state;
    uint8_t key;
    uint64_t age, paint;
    bool seen;
    render_cell cell;
} model_slot;

static font_key model_key(uint8_t id, uint8_t buf[2])
{
    buf[0] = id % 8u == 0 ? 0x7f : id % 8u == 1 ? 0x1f : (uint8_t)(0x80u + id);
    buf[1] = id;
    return (font_key){{buf, 2}, 1u + id % 2u, id & 2u ? FONT_EMOJI : FONT_TEXT};
}

static render_cell model_lookup(fixture *f, model_slot *s, font_key k)
{
    render_cell c = lookup(f, k, FONT_ASYNC_OK);
    switch (s->state) {
    case MODEL_PENDING:
    case MODEL_EMPTY: assert(blank(c)); break;
    case MODEL_MISSING: assert(c.atlas_slot == RENDER_ASCII_COUNT + k.span - 1u); break;
    case MODEL_INK:
        assert(c.atlas_slot == s->cell.atlas_slot && c.glyph_index == s->cell.glyph_index);
        expect_sample(f, c, k);
        break;
    case MODEL_VACANT: assert(false); break;
    }
    return c;
}

static void model(void)
{
    fixture f;
    init(&f, 2, true);
    model_slot slots[2] = {0};
    uint32_t rng = UINT32_C(0x49162419);
    uint64_t serial = 0, adoptions = 0, settlements = 0, evictions = 0, lookups = 0;
    /* 100,000 commands as required by the sanitizer model acceptance.
     * With two slots the independent model never needs a hash table. */
    for (uint64_t t = 1; t <= 100000u; ++t) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        if (!(rng & 1023u)) {
            font_request req = {.px = rng & 1024u ? 30u : 15u};
            assert(font_async_request(f.a, ++serial, &req) == FONT_ASYNC_OK);
        } else if (!(rng & 15u)) {
            /* Deliberately skip wakes. Some iterations process a delayed
             * drain and others take a CPU slice with no mailbox reads. */
            if (rng & 16u) drain(&f);
            size_t before = f.notifications;
            font_async_update update;
            font_async_rc rc = font_async_step(f.a, 1, &update);
            if (rc == FONT_ASYNC_WAIT && (rng & 16u)) wait_pool(&f, DEADLINE);
            if (rc == FONT_ASYNC_OK && update.version.generation != f.v.generation) {
                assert(update.request_serial == serial);
                font_async_version old = f.v;
                font_async_activate(f.a, update.version);
                assert(!font_async_paint_serial(f.a, old));
                f.v = update.version;
                memset(slots, 0, sizeof slots);
                f.rows = 0;
                ++adoptions;
            } else if (f.notifications != before) {
                assert(f.notifications == before + 1u);
                model_slot *s = slots + (f.last_slot - SHEET_SLOTS);
                uint8_t buf[2];
                font_key k = model_key(s->key, buf);
                assert(s->state == MODEL_PENDING);
                if (buf[0] == 0x7f) s->state = MODEL_MISSING;
                else if (buf[0] == 0x1f) s->state = MODEL_EMPTY;
                else {
                    render_image_id id;
                    assert(font_async_identity(f.a, f.v, f.last_slot, &id));
                    s->state = MODEL_INK;
                    s->cell = (render_cell){.glyph_index = id.version, .atlas_slot = id.slot};
                }
                (void)model_lookup(&f, s, k);
                s->age = ++lookups;
                s->paint = paint(&f);
                ++settlements;
            }
        } else if (!(rng & 7u)) {
            f.rows = 2;
            for (size_t i = 0; i < 2; ++i) {
                bool on = rng & (16u << i);
                f.live[i] = on && slots[i].state == MODEL_INK ? slots[i].cell : (render_cell){0};
            }
        } else {
            uint8_t buf[2], id = (uint8_t)((rng >> 8u) % 16u);
            font_key k = model_key(id, buf);
            uint64_t p = paint(&f), age = ++lookups;
            model_slot *hit = NULL, *victim = NULL, *free = NULL;
            for (size_t i = 0; i < 2; ++i) {
                model_slot *s = &slots[i];
                if (s->state == MODEL_VACANT) {
                    if (!free) free = s;
                } else if (s->key == id) hit = s;
            }
            if (hit) {
                (void)model_lookup(&f, hit, k);
                hit->age = age;
                hit->paint = p;
                continue;
            }
            if (!free) {
                for (size_t i = 0; i < 2; ++i) {
                    model_slot *s = &slots[i];
                    if (s->state == MODEL_PENDING) continue;
                    if (f.rows && s->state == MODEL_INK &&
                        f.live[i].glyph_index == s->cell.glyph_index) {
                        s->paint = p;
                        s->seen = true;
                        continue;
                    }
                    if (!s->seen && age - s->age <= LIVE_CELLS) continue;
                    if (!victim || s->paint < victim->paint ||
                        (s->paint == victim->paint && s->age < victim->age)) victim = s;
                }
            }
            model_slot *next = free ? free : victim;
            if (!next) {
                assert(lookup(&f, k, FONT_ASYNC_PRESSURE).atlas_slot == RENDER_ASCII_COUNT + k.span - 1u);
                assert(paint(&f) == p);
                continue;
            }
            assert(blank(lookup(&f, k, FONT_ASYNC_OK)));
            assert(f.last_slot == SHEET_SLOTS + (uint32_t)(next - slots));
            if (!free) {
                assert(paint(&f) == p + 1u);
                if (next->state == MODEL_INK) {
                    render_tile_view view;
                    assert(font_async_tile(f.a, f.v, image(next->cell), &view) == FONT_ASYNC_STALE);
                }
                ++evictions;
            }
            *next = (model_slot){.state = MODEL_PENDING, .key = id, .age = age, .paint = paint(&f)};
        }
    }
    assert(adoptions && settlements && evictions);
    printf("font_async_model: 100000 operations, %llu activations, %llu settlements, %llu evictions\n",
           (unsigned long long)adoptions, (unsigned long long)settlements, (unsigned long long)evictions);
    close_fixture(&f);
}

int main(void)
{
    app_pressure();
    app_mixed_pressure();
    bootstrap();
    caps();
    pressure();
    presentation();
    occupied_bulk();
    delayed_banks();
    cancel_compose(false);
    cancel_compose(true);
    mailbox(false);
    mailbox(true);
    delivered(false);
    delivered(true);
    r5_and_stale_submit();
    model();
    puts("font_async_test: ok");
    return 0;
}
