#include "font/private.h"
#include "../fuzz/font_cffseed.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static uint32_t big32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void big32_put(uint8_t *p, uint32_t v)
{
    for (size_t i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (24u - 8u * i));
}

static size_t record(font_bytes font, const char tag[4])
{
    unsigned count = (unsigned)font.data[4] * 256u + font.data[5];
    for (size_t i = 0; i < count; ++i) {
        size_t at = 12u + 16u * i;
        if (!memcmp(font.data + at, tag, 4)) return at;
    }
    assert(0);
    return 0;
}

static void bounds(font_bytes raw)
{
    font_face face;
    assert(font_face_validate(&face, raw, 0, NULL) == FONT_OK);
    assert(font_face_glyph(&face, 'A'));
    for (size_t n = 0; n < 12; ++n)
        assert(font_face_validate(&face, (font_bytes){raw.data, n}, 0, NULL) == FONT_INVALID);
    assert(font_face_validate(&face, (font_bytes){raw.data, raw.len - 4}, 0, NULL) == FONT_INVALID);
    assert(font_face_validate(&face, raw, 1, NULL) == FONT_INVALID);
    uint8_t *bad = malloc(raw.len);
    assert(bad);
    memcpy(bad, raw.data, raw.len);
    size_t loca = record(raw, "loca");
    big32_put(bad + loca + 12, 1);
    assert(font_face_validate(&face, (font_bytes){bad, raw.len}, 0, NULL) == FONT_INVALID);
    memcpy(bad, raw.data, raw.len);
    size_t cmap = big32(raw.data + record(raw, "cmap") + 8);
    big32_put(bad + cmap + 8, UINT32_MAX);
    assert(font_face_validate(&face, (font_bytes){bad, raw.len}, 0, NULL) == FONT_INVALID);
    free(bad);
    puts("font_bounds: sfnt, cmap and loca extents");
}

static void collection(font_bytes raw)
{
    /* A two-entry TTC shares the directory and all tables. Offsets in the
     * contained sfnt directory are relative to the collection beginning. */
    const uint32_t header = 20;
    uint8_t *ttc = malloc(raw.len + header);
    assert(ttc);
    memcpy(ttc, "ttcf", 4);
    big32_put(ttc + 4, 0x10000);
    big32_put(ttc + 8, 2);
    big32_put(ttc + 12, header);
    big32_put(ttc + 16, header);
    memcpy(ttc + header, raw.data, raw.len);
    unsigned count = (unsigned)raw.data[4] * 256u + raw.data[5];
    for (size_t i = 0; i < count; ++i) {
        uint8_t *off = ttc + header + 12 + 16 * i + 8;
        big32_put(off, big32(off) + header);
    }
    font_bytes bytes = {ttc, raw.len + header};
    font_face face;
    assert(font_face_validate(&face, bytes, 1, NULL) == FONT_OK && face.index == 1);
    assert(font_face_validate(&face, bytes, 2, NULL) == FONT_INVALID);
    big32_put(ttc + 16, UINT32_MAX);
    assert(font_face_validate(&face, bytes, 1, NULL) == FONT_INVALID);
    assert(font_face_validate(&face, bytes, 0, NULL) == FONT_OK && face.index == 0);
    free(ttc);
    puts("font_bounds: TTC index and selected face extent");
}

static void cff(void)
{
    /* Buffer for the three tiny v1 CFF donor faces. */
    uint8_t bytes[4096];
    cffseed_layout layout;
    font_face face;
    for (int kind = 0; kind <= 2; kind += 2) {
        size_t n = cffseed_build(bytes, sizeof bytes, kind, &layout);
        assert(n && font_face_validate(&face, (font_bytes){bytes, n}, 0, NULL) == FONT_OK);
        assert(font_face_glyph(&face, 'B') == 2);
        assert(font_face_validate(&face, (font_bytes){bytes, n - 1}, 0, NULL) == FONT_INVALID);
        big32_put(bytes + layout.cs_off_pos, UINT32_MAX);
        assert(font_face_validate(&face, (font_bytes){bytes, n}, 0, NULL) == FONT_INVALID);
    }
    puts("font_bounds: plain and CID CFF table and INDEX bounds");
}

int main(void)
{
    font_bytes raw = font_embedded_data();
    bounds(raw);
    collection(raw);
    cff();
}
