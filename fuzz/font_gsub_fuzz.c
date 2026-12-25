/* v1's exact-size Noto GSUB corpus and glyph arrays exercise validation,
 * chained lookups, extension unwrapping and the visit-bounded applier. */
#include "font/gsub.h"
#include <assert.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    font_gsub g;
    if (!font_gsub_parse(&g, (font_bytes){data, size}, NULL)) {
        assert(!g.count && !g.table);
        return 0;
    }
    assert(g.count && g.count <= FONT_GSUB_MAX_LOOKUPS);
    static const uint16_t fixed[][5] = {
        {606, 18, 691, 0, 0}, {578, 494, 0, 0, 0},
        {207, 227, 0, 0, 0}, {1878, 207, 0, 0, 0},
    };
    static const uint16_t skip[] = {19, 20};
    for (size_t i = 0; i < sizeof fixed / sizeof *fixed; ++i) {
        uint16_t glyphs[FONT_GSUB_MAX_GLYPHS] = {0};
        size_t n = 0;
        while (n < sizeof fixed[i] / sizeof *fixed[i] && fixed[i][n]) {
            glyphs[n] = fixed[i][n];
            ++n;
        }
        size_t visits = 23960; /* v1's 4 × 5,990 measured GSUB visits. */
        int subs = font_gsub_apply(&g, glyphs, &n, skip, sizeof skip / sizeof *skip, &visits);
        assert(subs >= -1 && n <= FONT_GSUB_MAX_GLYPHS && visits <= 23960);
    }

    /* Read up to one glyph array from the tail for layouts other than the
     * known fixture ligatures. The first input byte supplies a short grant. */
    uint16_t glyphs[FONT_GSUB_MAX_GLYPHS];
    size_t n = size / 2 < FONT_GSUB_MAX_GLYPHS ? size / 2 : FONT_GSUB_MAX_GLYPHS;
    for (size_t i = 0; i < n; ++i)
        glyphs[i] = (uint16_t)((uint16_t)data[size - 2 * i - 2] << 8 | data[size - 2 * i - 1]);
    size_t visits = data[0];
    int subs = font_gsub_apply(&g, glyphs, &n, skip, sizeof skip / sizeof *skip, &visits);
    assert(subs >= -1 && n <= FONT_GSUB_MAX_GLYPHS && visits <= data[0]);
    return 0;
}
