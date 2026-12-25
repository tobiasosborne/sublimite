#include <string.h>

#include "app/app_buffers.h"
#include "utf8/utf8.h"

#define LOOK ((uint64_t)UTF8_GRAPHEME_BUDGET)

/* Two adjacent ASCII bytes are always two clusters, except CR LF. */
static bool certain_edge(uint8_t before, uint8_t after)
{
    return before < 0x80 && after < 0x80 && !(before == '\r' && after == '\n');
}

uint64_t app_caret_snap(const piece_view *v, uint64_t off)
{
    uint64_t length = piece_length(v);
    ASSERT(off <= length);
    if (off == 0 || off == length) return off;
    if (certain_edge(piece_byte_at(v, off - 1u), piece_byte_at(v, off))) return off;

    uint8_t text[2u * UTF8_GRAPHEME_BUDGET];
    uint64_t from = off > LOOK ? off - LOOK : 0;
    uint64_t to = length - off > LOOK ? off + LOOK : length;
    size_t n = 0, at = (size_t)(off - from);
    piece_iter it;
    piece_iter_init(&it, v, from);
    while (n < to - from) {
        const uint8_t *p;
        size_t k = piece_iter_next(&it, &p);
        if (k > to - from - n) k = (size_t)(to - from - n);
        memcpy(text + n, p, k);
        n += k;
    }
    /* Segment forward from the nearest certain edge before the caret. */
    size_t start = at;
    while (start > 0 && !(start < at && certain_edge(text[start - 1u], text[start]))) start--;
    if (start == 0 && from > 0)
        while (start < at && (text[start] & 0xC0u) == 0x80u) start++;
    utf8_gseg g;
    utf8_gseg_init(&g);
    while (start < at) {
        size_t used = 0;
        int r = utf8_grapheme_step(&g, text + start, n - start, n, to == length, &used);
        start += used;
        if (r == UTF8_G_MORE) break;   /* the cluster outlasts the window */
    }
    return from + (start > at ? start : at);
}
