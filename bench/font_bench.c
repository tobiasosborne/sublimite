#include "font/font.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }

/* One hundred observations resolve the 99th nearest-rank percentile. */
enum { SAMPLES = 100 };

static uint64_t thread_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) exit(1);
    return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

static int order(const void *pa, const void *pb)
{
    uint64_t a = *(const uint64_t *)pa, b = *(const uint64_t *)pb;
    return (a > b) - (a < b);
}

static void report(const char *label, uint64_t data[SAMPLES])
{
    qsort(data, SAMPLES, sizeof *data, order);
    printf("font_bench %s CPU ns p50=%" PRIu64 " p99=%" PRIu64 " max=%" PRIu64 "\n",
           label, data[49], data[98], data[99]);
}

static bool compose(const char *label, base_arena *scratch, const font_family *family, font_key key)
{
    const font_cell c = font_ascii(family)->cell;
    uint8_t tile[2 * 16 * 30]; /* Max admitted tile at the 30 px bake. */
    size_t stride = key.span * c.width;
    uint64_t duration[SAMPLES];
    for (size_t i = 0; i < SAMPLES; ++i) {
        uint64_t start = thread_ns();
        font_rc rc = font_compose(scratch, family, key, tile, stride, sizeof tile);
        duration[i] = thread_ns() - start;
        if (rc != FONT_OK) {
            fprintf(stderr, "font_bench: %s refused with %d\n", label, (int)rc);
            return false;
        }
    }
    report(label, duration);
    return true;
}

int main(void)
{
    /* Byte and scratch grants cover the donor Noto face and the bounded
     * raster. Eight outlines allow one base plus seven combining marks. */
    font_limits limits = {2, 1982596u, 1u << 16, 8, 512, 32768, 16, 30};
    base_arena bank, scratch;
    if (base_arena_init(&bank, 4u << 20) != 0 ||
        base_arena_init(&scratch, limits.scratch_bytes) != 0) return 1;
    uint64_t duration[SAMPLES];
    font_request req = {.px = 16}; /* One pixel beyond the first bake forces real ASCII work. */
    font_family *family;
    font_notice notice;
    for (size_t i = 0; i < SAMPLES; ++i) {
        uint64_t start = thread_ns();
        font_rc rc = font_prepare(&bank, &req, &limits, NULL, &family, &notice);
        duration[i] = thread_ns() - start;
        if (rc != FONT_OK) {
            fprintf(stderr, "font_bench: cold ASCII refused with %d\n", (int)rc);
            return 1;
        }
        base_arena_reset_to_mark(&bank, 0);
    }
    report("cold ASCII 16 px", duration);

    req.px = 30;
    req.fallback_chain = (font_bytes)BYTES("file:tests/fixtures/fonts/NotoEmoji-wght.ttf");
    if (font_prepare(&bank, &req, &limits, NULL, &family, &notice) != FONT_OK || notice.skipped_fallbacks) {
        fprintf(stderr, "font_bench: missing or unusable Noto Emoji fixture\n");
        return 1;
    }
    bool ok = compose("single composed key", &scratch, family, (font_key){BYTES("é"), 1, FONT_TEXT}) &&
              compose("full tile and eight outlines", &scratch, family,
                      (font_key){BYTES("Ŵ́̈̂́̈̂"), 2, FONT_TEXT}) &&
              compose("full tile RGI ZWJ", &scratch, family,
                      (font_key){BYTES("👨🏻‍❤️‍💋‍👨🏻"), 2, FONT_EMOJI});
    base_arena_free(&scratch);
    base_arena_free(&bank);
    return ok ? 0 : 1;
}
