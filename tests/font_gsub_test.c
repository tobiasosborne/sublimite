#include "font/private.h"
#include "utf8/utf8.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define NOTO "tests/fixtures/fonts/NotoEmoji-wght.ttf"
#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }

static void witness(base_arena *scratch, const font_family *family, font_bytes key, uint32_t want)
{
    size_t visits = family->limits.max_shape_visits;
    font_plan plan;
    assert(font_plan_key(family, (font_key){key, 2, FONT_EMOJI}, &visits, &plan) == FONT_OK);
    assert(plan.count == 1 && plan.glyphs[0].face == family->faces + 1 && plan.glyphs[0].gid == want);
    assert(visits < family->limits.max_shape_visits);
    const font_cell c = font_ascii(family)->cell;
    size_t stride = 2 * c.width, extent = stride * c.height;
    uint8_t pixels[2 * 16 * 30], expected[sizeof pixels]; /* Both spans of the larger bake. */
    memset(expected, 0, sizeof expected);
    font_draw_budget counts = {family->limits.max_outlines, family->limits.max_edges, visits};
    assert(font_face_draw(family->faces + 1, want, &c, expected, stride, stride,
                          scratch, &counts, NULL) == FONT_OK);
    assert(font_compose(scratch, family, (font_key){key, 2, FONT_EMOJI}, pixels, stride, extent) == FONT_OK);
    assert(!memcmp(pixels, expected, extent));
    assert(base_arena_mark(scratch) == 0);

    const font_face *face = family->faces + 1;
    uint16_t gids[FONT_GSUB_MAX_GLYPHS];
    size_t n = 0;
    for (size_t i = 0; i < key.len;) {
        utf8_step u = utf8_decode(key.data + i, key.len - i);
        i += u.len;
        assert(font_face_glyph(face, u.cp));
        gids[n++] = (uint16_t)font_face_glyph(face, u.cp);
    }
    visits = 1; /* Enough to enter one lookup, too little to inspect its subtable. */
    assert(font_gsub_apply(&face->gsub, gids, &n, NULL, 0, &visits) < 0 && visits == 0);
}

int main(void)
{
    FILE *fixture = fopen(NOTO, "rb");
    if (!fixture) {
        perror("font_gsub_test: " NOTO);
        return 1;
    }
    assert(fclose(fixture) == 0);
    base_arena bank, scratch;
    /* The committed 1,982,596-byte Noto face, the bank's 136 KiB character
     * set (v2-cac) and the face metadata pass 2 MiB, so the bank has 3.
     * Apply grants follow the v1 16 enabled lookup / 23,960 visit caps. */
    font_limits limits = {2, 1982596u, 1u << 16, 8, 512, 32768, 16, 30};
    assert(base_arena_init(&bank, 3u << 20) == 0);
    assert(base_arena_init(&scratch, limits.scratch_bytes) == 0);
    font_request req = {.px = 15, .fallback_chain = BYTES("file:" NOTO)};
    font_family *family;
    font_notice notice;
    assert(font_prepare(&bank, &req, &limits, NULL, &family, &notice) == FONT_OK);
    assert(!notice.skipped_fallbacks && family->count == 2);
    /* Glyph IDs from the v1 Noto fixture's fontTools inventory. */
    witness(&scratch, family, (font_bytes)BYTES("👩‍💻"), 1455);
    witness(&scratch, family, (font_bytes)BYTES("🇦🇺"), 1626);
    puts("font_gsub: woman technologist and Australian flag, exact glyphs, pixels and visit refusal");
    base_arena_free(&scratch);
    base_arena_free(&bank);
}
