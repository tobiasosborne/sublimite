#include "font/font_async.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }
enum {
    SAMPLES = 100, /* One observation above the nearest-rank p99. */
    COLS = 80, ROWS = 26 /* 24 terminal rows plus chrome and overscan. */
};

typedef struct bench {
    work_pool pool;
    base_arena arena;
    os_waitset wait;
    font_async *a;
    font_async_version v;
    render_cell live[ROWS][COLS];
    size_t rows;
} bench;

static const font_limits limits = {
    2, 1982596u, 1u << 16, 31, 512, 32768, 32, 60
}; /* Donor fixture byte, scratch, visits and edge caps. Twice the large
     * bake dimensions and 1 + 30 outlines from the stream-safe key. */

static uint64_t thread_ns(void)
{
    struct timespec t;
    assert(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

static int order(const void *pa, const void *pb)
{
    uint64_t a = *(const uint64_t *)pa, b = *(const uint64_t *)pb;
    return (a > b) - (a < b);
}

static uint64_t report(const char *label, uint64_t samples[SAMPLES])
{
    qsort(samples, SAMPLES, sizeof *samples, order);
    printf("font_async_bench %s CPU ns p50=%" PRIu64 " p99=%" PRIu64 " max=%" PRIu64 "\n",
           label, samples[49], samples[98], samples[99]);
    return samples[99];
}

static size_t live_rows(void *ctx, font_async_version version)
{
    bench *b = ctx;
    return b->v.generation == version.generation ? b->rows : 0;
}

static const render_cell *live_row(void *ctx, font_async_version v, size_t i, size_t *n)
{
    bench *b = ctx;
    assert(b->v.generation == v.generation && i < b->rows);
    *n = COLS;
    return b->live[i];
}

static void event(const work_msg *m, void *ctx)
{
    (void)font_async_event(ctx, m);
}

static void pump(bench *b, uint64_t paint, bool closing)
{
    /* Resident glyphs and baked bootstrap use only local CPU; the generous
     * timeout diagnoses a missing progress notification. */
    const uint64_t deadline = os_now_ns() + UINT64_C(3000000000);
    do {
        do (void)work_mailbox_drain(&b->pool, event, b->a);
        while (work_mailbox_pending(&b->pool));
        font_async_update update;
        font_async_rc rc = closing ? font_async_close(b->a) : font_async_step(b->a, 2, &update);
        if (closing && rc == FONT_ASYNC_OK) return;
        if (rc == FONT_ASYNC_WAIT) {
            os_wait_event ev;
            size_t n = 0;
            assert(os_waitset_wait(&b->wait, deadline, &ev, 1, &n) == OS_OK && n == 1);
        } else assert(rc == FONT_ASYNC_OK || rc == FONT_ASYNC_MORE);
        assert(os_now_ns() < deadline);
    } while (closing || paint == font_async_paint_serial(b->a, b->v));
}

static void init(bench *b, size_t slots)
{
    *b = (bench){.wait = OS_WAITSET_INIT};
    font_async_caps caps = {limits, slots, ROWS * COLS};
    font_async_size extent;
    assert(font_async_measure(&caps, &extent) == FONT_ASYNC_OK);
    assert(base_arena_init(&b->arena, extent.service_bytes) == 0);
    assert(work_pool_init_foreground(&b->pool, 1, 0) == 0);
    assert(os_waitset_init(&b->wait) == OS_OK);
    assert(os_waitset_add(&b->wait, os_wake_fd(work_pool_wake(&b->pool)), OS_WAIT_IN, 1) == OS_OK);
    assert(font_async_open(&b->arena, &b->pool, 1, &caps, (font_async_sources){b, live_rows, live_row, NULL},
                           font_bootstrap(15), &b->a) == FONT_ASYNC_OK);
    font_async_update u;
    assert(font_async_step(b->a, 0, &u) == FONT_ASYNC_OK);
    b->v = u.version;
}

static void finish(bench *b)
{
    pump(b, 0, true);
    work_pool_shutdown(&b->pool);
    os_waitset_close(&b->wait);
    base_arena_free(&b->arena);
}

static uint64_t lookup(bench *b, font_key k, render_cell *cell)
{
    uint64_t start = thread_ns();
    font_async_rc rc = font_async_lookup(b->a, b->v, k, cell);
    uint64_t ns = thread_ns() - start;
    assert(rc == FONT_ASYNC_OK);
    return ns;
}

/* Isolate the service arena's resident backing from worker stacks,
 * shared libraries and the bench's own process heap. */
static size_t resident_bytes(const base_arena *arena)
{
    size_t page = os_page_size();
    size_t pages = (arena->used + page - 1u) / page;
    unsigned char *map = calloc(pages, 1);
    assert(map && mincore(arena->base, arena->used, map) == 0);
    size_t backed = 0;
    for (size_t i = 0; i < pages; ++i) backed += map[i] & 1u;
    free(map);
    return backed * page;
}

static void resident_bench(size_t slots)
{
    bench b;
    init(&b, slots);
    size_t open = resident_bytes(&b.arena);
    for (uint8_t c = ' '; c <= '~'; ++c) {
        render_cell cell;
        font_key key = {{&c, 1}, 1, FONT_TEXT};
        assert(font_async_lookup(b.a, b.v, key, &cell) == FONT_ASYNC_OK);
    }
    printf("font_async_bench slots=%zu reserved=%zu page=%zu open_resident=%zu ascii_resident=%zu\n",
           slots, b.arena.used, os_page_size(), open, resident_bytes(&b.arena));
    finish(&b);
}

static void path_bench(void)
{
    bench b;
    uint64_t samples[SAMPLES];
    render_cell cell;
    font_key e = {BYTES("é"), 1, FONT_TEXT};
    /* Ten slots per sample keep the hash buckets below the way cap while
     * timing only free-entry admissions. The requests stay queued. */
    init(&b, 10u * SAMPLES);
    for (size_t i = 0; i < SAMPLES; ++i) {
        uint8_t bytes[] = {'e', 0xccu, (uint8_t)(0x80u + i / 2u), (uint8_t)('a' + i % 2u)};
        samples[i] = lookup(&b, (font_key){{bytes, sizeof bytes}, 1, FONT_TEXT}, &cell);
    }
    (void)report("miss with free slot", samples);
    uint64_t paint = font_async_paint_serial(b.a, b.v);
    /* Use the second, two-slot owner for resident timing and pressure. */
    finish(&b);
    init(&b, 2);
    (void)lookup(&b, e, &cell);
    pump(&b, paint, false);
    for (size_t i = 0; i < SAMPLES; ++i) samples[i] = lookup(&b, e, &cell);
    assert(cell.glyph_index);
    (void)report("resident hit", samples);
    b.rows = ROWS;
    b.live[ROWS - 1u][COLS - 1u] = cell;
    const font_key k[] = {{BYTES("ñ"), 1, FONT_TEXT}, {BYTES("α"), 1, FONT_TEXT}};
    paint = font_async_paint_serial(b.a, b.v);
    (void)lookup(&b, k[1], &cell);
    pump(&b, paint, false);
    font_key ascii = {BYTES("X"), 1, FONT_TEXT};
    for (size_t i = 0; i < SAMPLES; ++i) {
        /* Advance a full decoration before timing a sweep of the
         * offscreen, never-published replacement. */
        for (size_t j = 0; j < ROWS * COLS; ++j)
            assert(font_async_lookup(b.a, b.v, ascii, &cell) == FONT_ASYNC_OK);
        samples[i] = lookup(&b, k[i % 2u], &cell);
        assert(!cell.glyph_index);
        paint = font_async_paint_serial(b.a, b.v);
        pump(&b, paint, false);
    }
    (void)report("miss with 2080-cell sweep", samples);
    finish(&b);
}

static bool compose(base_arena *scratch, const font_family *family, font_key k, uint64_t *ns)
{
    uint8_t tile[2u * 32u * 60u];
    uint64_t start = thread_ns();
    font_rc rc = font_compose(scratch, family, k, tile, 2u * 32u, sizeof tile);
    *ns = thread_ns() - start;
    return rc == FONT_OK;
}

static void atom_bench(void)
{
    /* Bank overhead plus room for the donor font at the largest fit and its
     * full ASCII/marker pixels. Only reads the tracked font fixture. */
    base_arena bank, scratch;
    assert(base_arena_init(&bank, 2u * limits.face_bytes) == 0);
    assert(base_arena_init(&scratch, limits.scratch_bytes) == 0);
    font_request req = {.px = limits.max_cell_height,
        .fallback_chain = BYTES("file:tests/fixtures/fonts/NotoEmoji-wght.ttf")};
    font_family *family;
    font_notice notice;
    assert(font_prepare(&bank, &req, &limits, NULL, &family, &notice) == FONT_OK);
    assert(!notice.skipped_fallbacks);
    uint64_t samples[SAMPLES], max = 0;
    uint8_t worst[1 + 30u * 2u] = {0}, marks[sizeof worst];
    font_key emoji = {BYTES("👨🏻‍❤️‍💋‍👨🏻"), 2, FONT_EMOJI};
    /* Probe all printable bases and every mark in the first combining-mark
     * block, repeated up to the signed 30-mark limit. Give each contender
     * the same warmed CPU measurement, excluding refused compositions. */
    for (uint8_t c = '!'; c <= '~'; ++c) {
        marks[0] = c;
        for (uint8_t mark = 0; mark < 0x70u; ++mark) {
            for (size_t j = 1; j < sizeof marks; j += 2) {
                marks[j] = (uint8_t)(0xccu + mark / 64u);
                marks[j + 1u] = (uint8_t)(0x80u + mark % 64u);
            }
            uint64_t ns;
            font_key key = {{marks, sizeof marks}, 2, FONT_TEXT};
            (void)compose(&scratch, family, key, &ns);
            if (compose(&scratch, family, key, &ns) && ns > max) {
                max = ns;
                memcpy(worst, marks, sizeof worst);
            }
        }
    }
    assert(max);
    const font_cell c = font_ascii(family)->cell;
    printf("font_async_bench tile=%ux%u worst starter=%c mark=%02x%02x scan max=%" PRIu64 " ns\n",
           2u * c.width, c.height, worst[0], worst[1], worst[2], max);
    font_key key = {{worst, sizeof worst}, 2, FONT_TEXT};
    for (size_t i = 0; i < SAMPLES; ++i) assert(compose(&scratch, family, key, &samples[i]));
    uint64_t text = report("worst admitted text fixture", samples);
    for (size_t i = 0; i < SAMPLES; ++i) assert(compose(&scratch, family, emoji, &samples[i]));
    uint64_t zwj = report("RGI ZWJ", samples);
    if (max > UINT64_C(5000000) || text > UINT64_C(5000000) || zwj > UINT64_C(5000000))
        puts("font_async_bench: measured over the work.h 5 ms cancellation interval");
    base_arena_free(&scratch);
    base_arena_free(&bank);
}

int main(void)
{
    resident_bench(512);  /* Comparison requested by the send-back brief. */
    resident_bench(8192); /* Trial slot setting per bank. */
    path_bench();
    atom_bench();
    return 0;
}
