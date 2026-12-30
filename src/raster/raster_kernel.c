#include "raster/raster_kernel.h"

#include <emmintrin.h>
#include <string.h>

static void fill(uint32_t *dst, uint32_t n, uint32_t value)
{
    for (uint32_t x = 0; x < n; ++x) dst[x] = value;
}

static uint32_t blend(uint32_t fg, uint32_t bg, uint32_t a)
{
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8)
        rgb |= ((((fg >> shift) & 255u) * a + ((bg >> shift) & 255u) * (255u - a) + 127u) / 255u)
            << shift;
    return rgb;
}

/* Four pixels at once: (fg*a + bg*(255-a) + 127) / 255. The numerator fits u16
 * even with a modular signed difference. Round exactly via t=n+128 and
 * (t+(t>>8))>>8 for every numerator in [0, 255*255]. */
static inline __m128i divide255(__m128i n)
{
    __m128i t = _mm_add_epi16(n, _mm_set1_epi16(128));
    return _mm_srli_epi16(_mm_add_epi16(t, _mm_srli_epi16(t, 8)), 8);
}

static void ink(uint32_t *dst, const uint8_t *src, uint32_t n,
                uint32_t fg, uint32_t bg, uint32_t alpha, bool sse2)
{
    uint32_t x = 0;
    if (sse2 && n >= 4) {
        const __m128i zero = _mm_setzero_si128();
        __m128i fg4 = _mm_set1_epi32((int)fg), bg4 = _mm_set1_epi32((int)bg);
        __m128i fg16 = _mm_unpacklo_epi8(fg4, zero), bg16 = _mm_unpacklo_epi8(bg4, zero);
        __m128i diff = _mm_sub_epi16(fg16, bg16);
        __m128i base = _mm_mullo_epi16(bg16, _mm_set1_epi16(255));
        __m128i opaque = _mm_set1_epi32((int)alpha);
        for (; x + 4 <= n; x += 4) {
            uint32_t cov;
            memcpy(&cov, src + x, sizeof cov);
            __m128i a = _mm_cvtsi32_si128((int)cov);
            a = _mm_unpacklo_epi8(a, a);
            a = _mm_unpacklo_epi16(a, a);
            __m128i lo = _mm_add_epi16(base, _mm_mullo_epi16(diff, _mm_unpacklo_epi8(a, zero)));
            __m128i hi = _mm_add_epi16(base, _mm_mullo_epi16(diff, _mm_unpackhi_epi8(a, zero)));
            __m128i pixels = _mm_packus_epi16(divide255(lo), divide255(hi));
            _mm_storeu_si128((__m128i *)(void *)(dst + x), _mm_or_si128(pixels, opaque));
        }
    }
    for (; x < n; ++x) dst[x] = blend(fg, bg, src[x]) | alpha;
}

static void cells(const raster_scene *s, uint32_t *dst, uint32_t start, uint32_t end,
                  uint32_t row, uint32_t local_y, bool sse2)
{
    const render_binding *b = s->binding;
    uint32_t col = start / b->cell_width, local_x = start % b->cell_width;
    while (start < end) {
        size_t at = (size_t)row * b->cols + col;
        render_cell c = s->view.cells[at];
        uint32_t span = b->cell_width - local_x;
        if (span > end - start) span = end - start;
        bool inverse = (c.attrs & RENDER_ATTR_INVERSE) != 0;
        uint32_t fg = inverse ? c.bg : c.fg, bg = inverse ? c.fg : c.bg;
        uint32_t covered = 0, dx;
        size_t slot;
        if ((c.attrs & RENDER_ATTR_UNDERLINE) && local_y + 1 == b->cell_height) {
            bg = fg;
        } else if (render_scene_ink(&s->view, b, at, &slot, &dx)) {
            render_resident tile = s->view.installed[slot];
            dx += local_x;
            if (local_y < tile.height && dx < tile.width) {
                covered = tile.width - dx;
                if (covered > span) covered = span;
                const uint8_t *src = s->atlas + slot * s->tile_stride + (size_t)local_y * tile.width + dx;
                ink(dst, src, covered, fg, bg, s->alpha, sse2);
            }
        }
        fill(dst + covered, span - covered, bg | s->alpha);
        start += span;
        dst += span;
        local_x = 0;
        ++col;
    }
}

static void physical(const raster_scene *s, uint32_t *dst, uint32_t lo, uint32_t hi,
                     uint32_t y, bool sse2)
{
    const render_binding *b = s->binding;
    uint32_t row = y / b->cell_height;
    uint32_t end = b->cols * b->cell_width;
    if (end > hi) end = hi;
    if (row < b->rows && lo < end) {
        cells(s, dst + lo, lo, end, row, y % b->cell_height, sse2);
        lo = end;
    }
    fill(dst + lo, hi - lo, s->background | s->alpha);
}

static void text(const raster_scene *s, uint32_t *dst, uint32_t y, bool sse2)
{
    uint32_t h = s->binding->cell_height, row = y / h;
    uint32_t source = row == s->scroll.source_rows ? s->scroll.overscan_row : s->scroll.first_source_row + row;
    cells(s, dst, 0, s->scroll.clip.width, source, y % h, sse2);
}

static uint32_t mix(uint32_t a, uint32_t b, uint32_t f)
{
    uint32_t rgb = 0;
    for (unsigned shift = 0; shift < 24; shift += 8)
        rgb |= ((((a >> shift) & 255u) * (256u - f) + ((b >> shift) & 255u) * f + 128u) / 256u)
            << shift;
    return rgb;
}

void raster_draw_row(const raster_scene *s, uint32_t y, uint32_t *dst, uint32_t *scratch, bool sse2)
{
    render_rect c = s->scroll.clip;
    uint32_t width = s->binding->client_width;
    if (y - c.y < c.height) {
        uint32_t q = (uint32_t)(-s->scroll.origin_y_q8);
        uint32_t line = y - c.y + q / RENDER_Q8_ONE, fraction = q % RENDER_Q8_ONE;
        physical(s, dst, 0, c.x, y, sse2);
        physical(s, dst, c.x + c.width, width, y, sse2);
        text(s, dst + c.x, line, sse2);
        if (fraction) {
            text(s, scratch, line + 1, sse2);
            for (uint32_t x = 0; x < c.width; ++x)
                dst[c.x + x] = mix(dst[c.x + x], scratch[x], fraction) | s->alpha;
        }
    } else {
        physical(s, dst, 0, width, y, sse2);
    }

    render_rect r = s->view.region;
    if (y - r.y < r.height) {
        const uint32_t *src = s->view.region_rgb + (size_t)(y - r.y) * r.width;
        for (uint32_t x = 0; x < r.width; ++x) dst[r.x + x] = src[x] | s->alpha;
    }
}
