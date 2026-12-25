#include "font/font.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }

static const font_limits room = {
    /* Six face records cover the primary and the donor fallback cases.
     * Raw byte grant fits two copies of the pinned 343,140-byte face.
     * Raster grants cover the donor 512 points and 4,096 subdivision visits.
     * Both signed bakes fit in the larger bake's doubled cell envelope. */
    6, 2 * 343140u, 1u << 16, 8, 512, 8192, 32, 60
};

static bool ink(font_bytes bytes)
{
    for (size_t i = 0; i < bytes.len; ++i)
        if (bytes.data[i]) return true;
    return false;
}

static void test_prepare(base_arena *bank)
{
    font_request req = {.px = 15, .sizing = FONT_PIXEL_HEIGHT};
    font_notice notice;
    font_family *out = NULL;
    assert(font_prepare(bank, &req, &room, NULL, &out, &notice) == FONT_OK);
    const font_sheet *sheet = font_bootstrap(15);
    assert(font_ascii(out)->r8.data == sheet->r8.data && notice.primary == FONT_OK);
    base_arena_reset_to_mark(bank, 0);

    req.family = (font_bytes)BYTES("sublimite deliberately nonexistent font");
    assert(font_prepare(bank, &req, &room, NULL, &out, &notice) == FONT_OK);
    assert(notice.primary == FONT_MISSING && font_ascii(out)->r8.data == sheet->r8.data);
    base_arena_reset_to_mark(bank, 0);

    req.file = (font_bytes)BYTES("vendor/DejaVuSansMono.ttf#0");
    assert(font_prepare(bank, &req, &room, NULL, &out, &notice) == FONT_OK);
    assert(notice.primary == FONT_OK && font_ascii(out)->r8.data == sheet->r8.data);
    base_arena_reset_to_mark(bank, 0);

    req.file = (font_bytes)BYTES("vendor/DejaVuSansMono.ttf#1");
    assert(font_prepare(bank, &req, &room, NULL, &out, &notice) == FONT_OK);
    assert(notice.primary == FONT_INVALID && font_ascii(out)->r8.data == sheet->r8.data);
    base_arena_reset_to_mark(bank, 0);

    req.file = (font_bytes)BYTES("vendor/DejaVuSansMono.ttf#0");
    req.sizing = FONT_EM_PIXELS;
    assert(font_prepare(bank, &req, &room, NULL, &out, &notice) == FONT_OK);
    assert(notice.primary == FONT_OK && font_ascii(out)->r8.data != sheet->r8.data);
    assert(font_ascii(out)->cell.height != sheet->cell.height);
    base_arena_reset_to_mark(bank, 0);

    font_limits tight = room;
    tight.scratch_bytes = 1; /* Too short even for the first outline vertex. */
    assert(base_arena_alloc(bank, 1, 1));
    size_t before = base_arena_mark(bank);
    assert(font_prepare(bank, &req, &tight, NULL, &out, &notice) == FONT_CAPACITY);
    assert(base_arena_mark(bank) == before && !out);
    puts("font_selection: file precedence, bad index, missing family, legacy/EM bake identity, rollback");
}

static uint32_t u16(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

static uint32_t u32(const uint8_t *p)
{
    return u16(p) << 16 | u16(p + 2);
}

static uint32_t table(const uint8_t *ttf, const char tag[4])
{
    for (size_t i = 0; i < u16(ttf + 4); ++i) {
        const uint8_t *record = ttf + 12 + 16 * i;
        if (!memcmp(record, tag, 4)) return u32(record + 8);
    }
    assert(0);
    return 0;
}

static void cmap_sentinel(base_arena *bank)
{
    font_bytes pinned = font_embedded_data();
    uint8_t *copy = malloc(pinned.len);
    assert(copy);
    memcpy(copy, pinned.data, pinned.len);
    uint8_t *cmap = copy + table(copy, "cmap");
    uint8_t *sentinel = NULL;
    for (size_t i = 0; i < u16(cmap + 2); ++i) {
        uint8_t *entry = cmap + 4 + 8 * i;
        uint8_t *map = cmap + u32(entry + 4);
        if (u16(map) == 4) sentinel = map;
        /* Select the pinned BMP map, which normally has a format 12 peer. */
        if (u16(map) == 12) entry[1] = 1;
    }
    assert(sentinel);
    uint32_t segments = u16(sentinel + 6) / 2;
    uint8_t *delta = sentinel + 16 + 6 * segments - 2;
    uint8_t *offset = delta + 2 * segments;
    delta[0] = 0x80;
    delta[1] = 1;
    char path[128]; /* Fixed prefix plus decimal pid. */
    int count = snprintf(path, sizeof path, "build/font-cmap-sentinel-%ld.ttf", (long)getpid());
    assert(count > 0 && (size_t)count < sizeof path);
    font_request req = {.file = {(const uint8_t *)path, (size_t)count}, .px = 16};
    size_t mark = base_arena_mark(bank);
    for (size_t variant = 0; variant < 2; ++variant) {
        if (variant) offset[0] = offset[1] = 0xff;
        FILE *f = fopen(path, "wb");
        assert(f && fwrite(copy, 1, pinned.len, f) == pinned.len && fclose(f) == 0);
        font_family *out;
        font_notice notice;
        font_rc rc = font_prepare(bank, &req, &room, NULL, &out, &notice);
        assert(unlink(path) == 0);
        assert(rc == FONT_OK && notice.primary == FONT_OK);
        base_arena_reset_to_mark(bank, mark);
    }
    free(copy);
    puts("font_selection: both OpenType U+FFFF sentinel spellings admit the primary");
}

static void blank_question(base_arena *bank)
{
    font_bytes pinned = font_embedded_data();
    uint8_t *copy = malloc(pinned.len);
    assert(copy);
    memcpy(copy, pinned.data, pinned.len);
    /* DejaVu Sans Mono ASCII cmap is glyph 3 at space, contiguous through
     * question mark. Preserve its mapping/advance, remove its contours. */
    uint32_t loca = table(copy, "loca"), glyf = table(copy, "glyf");
    bool long_loca = u16(copy + table(copy, "head") + 50) != 0;
    const char erase[] = "?!";
    for (size_t i = 0; i < sizeof erase - 1; ++i) {
        size_t gid = 3u + (size_t)(erase[i] - ' ');
        uint32_t at = glyf + (long_loca ? u32(copy + loca + 4 * gid) :
                                       2 * u16(copy + loca + 2 * gid));
        copy[at] = copy[at + 1] = 0;
    }
    char path[128]; /* Fixed prefix plus decimal pid. */
    int count = snprintf(path, sizeof path, "build/font-blank-question-%ld.ttf", (long)getpid());
    assert(count > 0 && (size_t)count < sizeof path);
    FILE *fixture = fopen(path, "wb");
    if (!fixture) {
        perror("font_selection_test: cannot create inkless-question fixture under build/");
        exit(1);
    }
    assert(fwrite(copy, 1, pinned.len, fixture) == pinned.len);
    assert(fclose(fixture) == 0);
    free(copy);

    font_request req = {.file = {(const uint8_t *)path, (size_t)count}, .px = 15};
    font_family *out = NULL;
    font_notice notice;
    font_rc rc = font_prepare(bank, &req, &room, NULL, &out, &notice);
    assert(unlink(path) == 0);
    assert(rc == FONT_OK && notice.primary == FONT_OK);
    const font_sheet *s = font_ascii(out);
    assert(s->r8.data != font_bootstrap(15)->r8.data);
    uint32_t x0 = s->cell.width, x1 = 0, y0 = s->cell.height, y1 = 0;
    for (uint32_t y = 0; y < s->cell.height; ++y) {
        const uint8_t *question = s->r8.data + y * s->stride + ('?' - ' ') * s->cell.width;
        assert(!memcmp(question, s->marker_r8[0].data + y * s->cell.width, s->cell.width));
        for (uint32_t x = 0; x < s->cell.width; ++x) {
            if (!question[x]) continue;
            if (x < x0) x0 = x;
            if (x + 1 > x1) x1 = x + 1;
            if (y < y0) y0 = y;
            if (y + 1 > y1) y1 = y + 1;
        }
        assert(!ink((font_bytes){s->marker_r8[1].data + (2 * y + 1) * s->cell.width,
                                s->cell.width}));
    }
    assert(ink(s->marker_r8[0]) && ink(s->marker_r8[1]));
    font_metric m = s->ascii_metrics['?' - ' '];
    assert(m.advance == (int32_t)s->cell.width && m.bearing_x == (int32_t)x0 &&
           m.bearing_y == (int32_t)y0 - (int32_t)s->cell.ascent &&
           m.width == x1 - x0 && m.height == y1 - y0);

    base_arena scratch;
    assert(base_arena_init(&scratch, room.scratch_bytes) == 0);
    uint8_t pixels[16 * 30]; /* One signed large cell. */
    font_key bang = {BYTES("!\xef\xb8\x8e"), 1, FONT_TEXT};
    assert(font_compose(&scratch, out, bang, pixels, s->cell.width, sizeof pixels) == FONT_MISSING);
    assert(!ink((font_bytes){pixels, (size_t)s->cell.width * s->cell.height}));
    assert(base_arena_mark(&scratch) == 0);
    base_arena_free(&scratch);
    puts("font_selection: changed bytes reject bake identity, blank question keeps both markers");
}

int main(void)
{
    base_arena bank;
    /* The face grant, two sheet buffers and the outline scratch fit in 1 MiB. */
    assert(base_arena_init(&bank, 1u << 20) == 0);
    test_prepare(&bank);
    cmap_sentinel(&bank);
    blank_question(&bank);
    base_arena_free(&bank);
}
