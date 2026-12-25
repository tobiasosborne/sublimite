#include "os/os.h"
#include "tabs/tabs.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 20,000 samples leave 200 above p99 (v1's count, main:bench/tabs_bench.c). */
enum { TABS = 100, COLS = 240, SAMPLES = 20000 };

static void glyph(void *ctx, const uint8_t *text, size_t len, uint32_t width, render_cell *cell)
{
    (void)ctx;
    cell->glyph_index = text[0] + 1u;
    cell->atlas_slot = (uint32_t)len * 4 + width;
}

static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void line(const char *path, char out[32])
{
    FILE *f = fopen(path, "r");
    if (!f || fscanf(f, "%31[^\n]", out) != 1)
        strcpy(out, "unknown");
    if (f)
        fclose(f);
}

static void report(const char *name, uint64_t *ns)
{
    qsort(ns, SAMPLES, sizeof *ns, compare);
    printf("%s p50=%" PRIu64 " ns p99=%" PRIu64 " ns\n", name, ns[SAMPLES / 2 - 1], ns[SAMPLES / 100 * 99 - 1]);
}

int main(void)
{
    static uint64_t select_ns[SAMPLES], strip_ns[SAMPLES];
    static render_cell cells[COLS];
    char power[32], load[32];
    line("/sys/class/power_supply/BAT0/status", power);
    line("/proc/loadavg", load);
    base_arena arena;
    tabs *t;
    tabs_view live = {.preferred_col = UINT64_MAX};
    ASSERT(base_arena_init(&arena, 1u << 20) == 0);
    ASSERT(tabs_init(&arena, TABS, &t));
    for (uint32_t i = 0; i < TABS; ++i) {
        char title[64];
        int n = snprintf(title, sizeof title, "small-%03u-\xe4\xb8\xad\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb.txt", i);
        ASSERT(tabs_open(t, i + 1, (const uint8_t *)title, (size_t)n, i % 3 == 0, live, &live));
    }
    tabs_paint paint = {.glyph = glyph, .fg = 1, .bg = 2, .active_fg = 3, .active_bg = 4};
    for (uint32_t i = 0; i < SAMPLES; ++i) {
        uint64_t start = os_now_ns();
        bool ok = tabs_select(t, i * 37 % TABS, &live);
        uint64_t middle = os_now_ns();
        tabs_strip(t, &paint, cells, COLS);
        strip_ns[i] = os_now_ns() - middle;
        select_ns[i] = middle - start;
        ASSERT(ok);
    }
    printf("tabs_bench (M) power=\"%s\" loadavg=\"%s\" tabs=%d cols=%d samples=%d arena=%zu bytes\n", power, load, TABS, COLS,
           SAMPLES, base_arena_mark(&arena));
    report("switch", select_ns);
    report("strip", strip_ns);
    base_arena_free(&arena);
    return 0;
}
