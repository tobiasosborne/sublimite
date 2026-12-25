#include "font/private.h"
#include "utf8/utf8.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }
#define NOTO "tests/fixtures/fonts/NotoEmoji-wght.ttf"

static const font_limits room = {
    /* One primary and one donor Emoji face. Bytes cover the fixture and
     * scratch covers v1's bounded vertices, edges and donor scan rows. */
    2, 1982596u, 1u << 16, 8, 512, 32768, 16, 30
};

static bool ink(const uint8_t *tile, size_t n)
{
    for (size_t i = 0; i < n; ++i) if (tile[i]) return true;
    return false;
}

static bool nonempty(font_rc rc)
{
    return rc == FONT_OK || rc == FONT_EMPTY || rc == FONT_NEED_FACE;
}

static void test_caps(base_arena *scratch, font_family *family)
{
    const font_sheet *s = font_ascii(family);
    size_t width = s->cell.width, h = s->cell.height, extent = (width + 1) * h;
    uint8_t pixels[16 * 30 + 30]; /* One signed large cell plus row sentinels. */
    assert(base_arena_alloc(scratch, 1, 1));
    size_t before = base_arena_mark(scratch);
    font_key space = {BYTES(" "), 1, FONT_TEXT};
    memset(pixels, 0xab, sizeof pixels);
    assert(font_compose(scratch, family, space, pixels, width + 1, extent) == FONT_EMPTY);
    /* Only a space may be blank: whatever else leaves no ink wants the marker. */
    const font_key hidden[] = {
        {BYTES("\xf3\xa0\x80\x81"), 1, FONT_TEXT},    /* U+E0001 */
        {BYTES("\xe2\x80\x8b"), 1, FONT_TEXT},        /* U+200B */
        {BYTES("\xc2\xad"), 1, FONT_TEXT},            /* U+00AD */
        {BYTES("\xe2\x80\xae"), 1, FONT_TEXT},        /* U+202E */
        {BYTES("\xef\xbb\xbf"), 1, FONT_TEXT},        /* U+FEFF */
    };
    for (size_t i = 0; i < sizeof hidden / sizeof *hidden; ++i)
        assert(font_compose(scratch, family, hidden[i], pixels, width + 1, extent) == FONT_MISSING);
    /* A control is no text, though a symbol font may have a picture there. */
    const font_key c1 = {BYTES("\xc2\x85"), 1, FONT_TEXT};
    assert(font_compose(scratch, family, c1, pixels, width + 1, extent) == FONT_INVALID);
    for (size_t y = 0; y < h; ++y) {
        assert(!ink(pixels + y * (width + 1), width));
        assert(pixels[y * (width + 1) + width] == 0xab);
    }
    assert(base_arena_mark(scratch) == before);
    font_key missing = {BYTES("\xf4\x8f\xbf\xbf"), 1, FONT_TEXT}; /* U+10FFFF noncharacter. */
    assert(font_compose(scratch, family, missing, pixels, width + 1, extent) == FONT_NEED_FACE);
    font_key key = {BYTES("a\xcc\x81"), 1, FONT_TEXT};
    assert(font_compose(scratch, family, key, pixels, width + 1, extent) == FONT_OK);
    assert(ink(pixels, extent) && base_arena_mark(scratch) == before);
    assert(font_compose(scratch, family, key, pixels, width, width * h - 1) == FONT_CAPACITY);
    assert(font_compose(scratch, family, (font_key){{NULL, FONT_KEY_MAX_BYTES + 1}, 1, FONT_TEXT},
                        pixels, width, extent) == FONT_LIMIT);
    uint8_t exact[FONT_KEY_MAX_BYTES];
    size_t n = utf8_encode(0x1e900, exact); /* Adlam starter and supplementary non-starters. */
    while (n < sizeof exact) n += utf8_encode(0x1e944, exact + n);
    assert(n == sizeof exact);
    assert(font_compose(scratch, family, (font_key){{exact, n}, 1, FONT_TEXT},
                        pixels, width, extent) == FONT_NEED_FACE);
    assert(base_arena_mark(scratch) == before);

    /* A base and a known combining mark require two drawable outlines. */
    font_family limited = *family;
    limited.limits.max_outlines = 1;
    assert(font_compose(scratch, &limited, key, pixels, width, extent) == FONT_LIMIT);
    assert(base_arena_mark(scratch) == before);
    limited = *family;
    limited.limits.max_edges = 1; /* A closed ink contour needs multiple points. */
    assert(font_compose(scratch, &limited, key, pixels, width, extent) == FONT_LIMIT);
    assert(base_arena_mark(scratch) == before);
    limited = *family;
    limited.limits.max_shape_visits = 1; /* Root plus at least one source point. */
    assert(font_compose(scratch, &limited, key, pixels, width, extent) == FONT_LIMIT);
    assert(base_arena_mark(scratch) == before);
    limited = *family;
    limited.limits.scratch_bytes = 1; /* One byte cannot store a donor vertex. */
    assert(font_compose(scratch, &limited, key, pixels, width, extent) == FONT_CAPACITY);
    assert(base_arena_mark(scratch) == before);
    puts("font_compose: EMPTY, NEED_FACE, extents and four count-based work refusals");
}

static void test_presentation(base_arena *scratch, font_family *family)
{
    const font_cell c = font_ascii(family)->cell;
    size_t stride = 2 * c.width, len = stride * c.height;
    uint8_t text[2 * 16 * 30], emoji[sizeof text], expected[sizeof text];
    font_key copyright = {BYTES("©"), 1, FONT_TEXT};
    assert(font_compose(scratch, family, copyright, text, c.width, len) == FONT_OK);
    copyright.cluster = (font_bytes)BYTES("©︎");
    assert(font_compose(scratch, family, copyright, emoji, c.width, len) == FONT_OK);
    assert(!memcmp(text, emoji, (size_t)c.width * c.height));
    /* Use the registered pinned Unicode property source. One byte per scalar
     * distinguishes the two properties without hand-picked exclusions. */
    uint8_t *props = calloc(0x110000u, 1);
    FILE *source = fopen("vendor/ucd/emoji-data.txt", "r");
    if (!source || !props) {
        fprintf(stderr, "font_compose: missing vendor/ucd/emoji-data.txt or property storage\n");
        exit(1);
    }
    char line[1024]; /* Covers the pinned source's longest property row. */
    while (fgets(line, sizeof line, source)) {
        uint32_t first, last;
        if (sscanf(line, "%x", &first) != 1) continue;
        if (sscanf(line, "%x..%x", &first, &last) != 2) last = first;
        const char *prop = strchr(line, ';');
        assert(prop && last < 0x110000u);
        uint8_t flag = strstr(prop, "Extended_Pictographic") ? 1 :
                       strstr(prop, "Emoji_Presentation") ? 2 : 0;
        for (uint32_t cp = first; cp <= last; ++cp) props[cp] |= flag;
    }
    assert(!ferror(source) && fclose(source) == 0);
    size_t enumerated = 0, paired = 0, already_wide = 0;
    for (uint32_t cp = 0; cp < 0x110000u; ++cp) {
        if (props[cp] != 1) continue;
        ++enumerated;
        uint8_t cluster[8]; /* One code point and one variation selector. */
        size_t n = utf8_encode(cp, cluster);
        utf8_cseg cseg;
        utf8_cseg_init(&cseg);
        size_t used;
        int bare_width, emoji_width;
        assert(utf8_cluster_step(&cseg, cluster, n, sizeof cluster, 1, &used, &bare_width) == UTF8_G_END);
        assert(used == n);
        size_t full = n + utf8_encode(0xfe0f, cluster + n);
        assert(utf8_cluster_step(&cseg, cluster, full, sizeof cluster, 1, &used, &emoji_width) == UTF8_G_END);
        assert(used == full);
        if (bare_width == 2) ++already_wide;
        assert(emoji_width == 2 || bare_width == 0);
        if (!bare_width) continue;
        font_key key = {{cluster, n}, (uint32_t)bare_width, FONT_TEXT};
        assert(nonempty(font_compose(scratch, family, key, text, stride, len)));
        key = (font_key){{cluster, full}, (uint32_t)emoji_width, FONT_EMOJI};
        assert(nonempty(font_compose(scratch, family, key, emoji, stride, len)));
        uint32_t a = font_face_glyph(&family->faces[0], cp), b = font_face_glyph(&family->faces[1], cp);
        if (!a || !b) continue;
        ++paired;
        memset(expected, 0, len);
        font_draw_budget budget = {room.max_outlines, room.max_edges, room.max_shape_visits};
        assert(font_face_draw(&family->faces[0], a, &c, expected, (size_t)bare_width * c.width,
                              stride, scratch, &budget, NULL) == FONT_OK);
        for (size_t y = 0; y < c.height; ++y)
            assert(!memcmp(text + y * stride, expected + y * stride, (size_t)bare_width * c.width));
        memset(expected, 0, len);
        budget = (font_draw_budget){room.max_outlines, room.max_edges, room.max_shape_visits};
        assert(font_face_draw(&family->faces[1], b, &c, expected, stride, stride,
                              scratch, &budget, NULL) == FONT_OK);
        assert(!memcmp(emoji, expected, len));
    }
    free(props);
    assert(paired > 0);
    printf("font_compose: A16 %zu default-text pictographs, %zu overlapping face choices, %zu already wide in L1\n",
           enumerated, paired, already_wide);
}

int main(void)
{
    FILE *fixture = fopen(NOTO, "rb");
    if (!fixture) {
        perror("font_compose_test: " NOTO);
        return 1;
    }
    assert(fclose(fixture) == 0);
    base_arena bank, scratch;
    assert(base_arena_init(&bank, 4u << 20) == 0);
    assert(base_arena_init(&scratch, room.scratch_bytes) == 0);
    font_request req = {.px = 15, .fallback_chain = BYTES("file:" NOTO)};
    font_family *family;
    font_notice notice;
    assert(font_prepare(&bank, &req, &room, NULL, &family, &notice) == FONT_OK);
    assert(notice.skipped_fallbacks == 0 && family->count == 2);
    test_caps(&scratch, family);
    test_presentation(&scratch, family);
    base_arena_free(&scratch);
    base_arena_free(&bank);
}
