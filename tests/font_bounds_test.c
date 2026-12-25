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

static void cff_face_visits(void)
{
    /* Largest CFF INDEX count. Every glyph invokes one short, identical
     * master. The two samples straddle the proportional budget by a single
     * extra zero-distance move in the master. */
    const uint32_t glyphs = UINT16_MAX;
    uint8_t seed[4096];
    cffseed_layout layout;
    size_t len = cffseed_build(seed, sizeof seed, 0, &layout);
    assert(len && layout.cff_off + layout.cff_len == len);
    size_t cap = len + (size_t)glyphs * 6 + 512;
    uint8_t *bytes = calloc(cap, 1);
    assert(bytes);
    for (unsigned moves = 15; moves <= 16; ++moves) {
        memcpy(bytes, seed, layout.cs_idx);
        cffseed_w w = {bytes, layout.cs_idx, cap, 0};
        size_t source = layout.cs_idx;
        cs_w16(&w, glyphs);
        cs_w8(&w, 3); /* The last offset is 1 + 3 × glyphs. */
        for (uint32_t g = 0; g <= glyphs; ++g) {
            uint32_t offset = 1u + 3u * g;
            cs_w8(&w, offset >> 16);
            cs_w16(&w, offset & 0xffffu);
        }
        for (uint32_t g = 0; g < glyphs; ++g) {
            cs_w8(&w, 32);   /* Type 2 local subroutine 0 with bias 107. */
            cs_w8(&w, 0x0a); /* callsubr */
            cs_w8(&w, 0x0e); /* endchar */
        }
        /* The seed's last top-DICT operator sets the Private offset. */
        big32_put(bytes + layout.cs_off_pos + 11, (uint32_t)(w.n - layout.cff_off));
        cs_wb(&w, seed + layout.priv_pos, layout.subr_idx - layout.priv_pos);
        cs_w16(&w, 1);
        cs_w8(&w, 1);
        cs_w8(&w, 1);
        cs_w8(&w, 2u + 3u * moves);
        for (unsigned i = 0; i < moves; ++i) {
            cs_w8(&w, 139);
            cs_w8(&w, 139);
            cs_w8(&w, 0x15); /* rmoveto (zero, zero) */
        }
        cs_w8(&w, 0x0b); /* return */
        assert(!w.bad && source == big32(bytes + layout.cs_off_pos) + layout.cff_off);
        uint32_t cff_len = (uint32_t)(w.n - layout.cff_off);
        big32_put(bytes + layout.rec_cff + 12, cff_len);
        size_t maxp = big32(bytes + record((font_bytes){bytes, w.n}, "maxp") + 8);
        bytes[maxp + 4] = bytes[maxp + 5] = 0xff;

        /* One long hmetric and glyphs-1 bearings fit in a separate extent
         * after CFF. The load test never sizes or draws this face. */
        size_t hr = record((font_bytes){bytes, w.n}, "hmtx");
        size_t hhea = big32(bytes + record((font_bytes){bytes, w.n}, "hhea") + 8);
        bytes[hhea + 35] = 1;
        size_t hmtx = 4u + 2u * (glyphs - 1u);
        uint8_t *full = realloc(bytes, w.n + hmtx);
        assert(full);
        bytes = full;
        memset(bytes + w.n, 0, hmtx);
        big32_put(bytes + hr + 8, (uint32_t)w.n);
        big32_put(bytes + hr + 12, (uint32_t)hmtx);

        uint64_t visits = (uint64_t)glyphs * (4u + 3u * moves);
        uint64_t ceiling = 8u * (uint64_t)cff_len + 100000u;
        assert((moves == 15) == (visits <= ceiling));
        font_face face;
        font_rc rc = font_face_validate(&face, (font_bytes){bytes, w.n + hmtx}, 0, NULL);
        printf("font_bounds: CFF face visits needed %llu, ceiling %llu, rc %d\n",
               (unsigned long long)visits, (unsigned long long)ceiling, (int)rc);
        fflush(stdout);
        assert(rc == (visits <= ceiling ? FONT_OK : FONT_LIMIT));
    }
    free(bytes);
}

int main(void)
{
    font_bytes raw = font_embedded_data();
    bounds(raw);
    collection(raw);
    cff();
    cff_face_visits();
}
