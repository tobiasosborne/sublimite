#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <string.h>

typedef struct font_stb_ctx font_stb_ctx;
static void *font_stb_alloc(size_t, void *);
static void font_stb_assert_fail(void);
#define STBTT_assert(x) ((x) ? (void)0 : font_stb_assert_fail())
#define STBTT_malloc(n, u) font_stb_alloc((size_t)(n), (u))
#define STBTT_free(p, u) ((void)(p), (void)(u))
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-function"
#include "font/private.h"
#pragma GCC diagnostic pop

struct font_stb_ctx {
    base_arena *arena;
    jmp_buf fail;
};

/* The donor assertion hook has no userdata. Its call-scoped target is local
 * to the invoking thread, including simultaneous raster calls on a face. */
static _Thread_local font_stb_ctx *font_stb_current;

static _Noreturn void font_stb_fail(font_rc rc)
{
    longjmp(font_stb_current->fail, (int)rc);
}

static void font_stb_assert_fail(void)
{
    font_stb_fail(FONT_INVALID);
}

static void *font_stb_alloc(size_t bytes, void *u)
{
    font_stb_ctx *ctx = u;
    if (!ctx || !ctx->arena) font_stb_assert_fail();
    void *ptr = base_arena_alloc(ctx->arena, bytes ? bytes : 1, _Alignof(max_align_t));
    if (!ptr) font_stb_fail(FONT_CAPACITY);
    return ptr;
}

static bool font_spend(size_t *left, size_t count)
{
    if (count > *left) return false;
    *left -= count;
    return true;
}

static bool in_buf(uint64_t len, uint64_t at, uint64_t count)
{
    return at <= len && count <= len - at;
}

static uint32_t rd16(const uint8_t *d, uint64_t at)
{
    return (uint32_t)d[at] << 8 | d[at + 1];
}

static uint32_t rd32(const uint8_t *d, uint64_t at)
{
    return rd16(d, at) << 16 | rd16(d, at + 2);
}

static int32_t rds16(const uint8_t *d, uint64_t at)
{
    uint32_t n = rd16(d, at);
    return n >= 0x8000u ? (int32_t)n - 0x10000 : (int32_t)n;
}

#include "font/cff_tables.h"
#include "font/cff_guard.h"

enum {
    /* Depth and component cap from the v1 TrueType preflight. */
    FONT_TT_DEPTH = 6, FONT_TT_COMPONENTS = 256,
    /* v1's guarded CFF load/raster interpreter cap. */
    FONT_CFF_LOAD_VISITS = STBTT_CFF_MAX_STEPS
};

static font_bytes sfnt_table(font_bytes b, uint64_t start, const char tag[4])
{
    uint32_t n = rd16(b.data, start + 4);
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t rec = start + 12u + 16u * i;
        if (!memcmp(b.data + rec, tag, 4))
            return (font_bytes){b.data + rd32(b.data, rec + 8), rd32(b.data, rec + 12)};
    }
    return (font_bytes){0};
}

static bool sfnt_offset(font_bytes b, uint32_t index, uint64_t *start)
{
    if (!b.data || b.len < 12 || b.len > INT_MAX) return false;
    uint32_t tag = rd32(b.data, 0);
    if (tag == 0x74746366u) { /* ttcf */
        uint32_t version = rd32(b.data, 4), count = rd32(b.data, 8);
        if ((version != 0x10000u && version != 0x20000u) || index >= count ||
            !in_buf(b.len, 12, 4 * (uint64_t)count)) return false;
        *start = rd32(b.data, 12 + 4 * (uint64_t)index);
        if (!in_buf(b.len, *start, 12)) return false;
        tag = rd32(b.data, *start);
    } else if (index) {
        return false;
    }
    if (tag != 0x10000u && tag != 0x74727565u && tag != 0x4f54544fu && tag != 0x74797031u)
        return false; /* 1.0, true, OTTO, typ1 */
    uint32_t n = rd16(b.data, *start + 4);
    if (!in_buf(b.len, *start + 12, 16u * n)) return false;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t rec = *start + 12u + 16u * i;
        if (!in_buf(b.len, rd32(b.data, rec + 8), rd32(b.data, rec + 12))) return false;
    }
    return true;
}

static bool cmap_format4(font_bytes m, uint32_t glyphs)
{
    const uint8_t *p = m.data;
    if (m.len < 16 || (rd16(p, 6) & 1u)) return false;
    uint32_t count = rd16(p, 6) / 2u, prev = 0;
    uint32_t first = 16 + 2 * count, delta = first + 2 * count, range = delta + 2 * count;
    if (!count || !in_buf(m.len, range, 2 * count)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t begin = rd16(p, first + 2 * i), end = rd16(p, 14 + 2 * i);
        uint32_t at = range + 2 * i, off = rd16(p, at), d = rd16(p, delta + 2 * i);
        if (begin > end || (i && begin <= prev)) return false;
        if (off && ((off & 1u) || at + off < range + 2 * count ||
                    !in_buf(m.len, at + off, 2 * (end - begin + 1)))) return false;
        for (uint32_t cp = begin; cp <= end; ++cp) {
            uint32_t gid = off ? rd16(p, at + off + 2 * (cp - begin)) : cp;
            if ((!off || gid) && ((gid + d) & 0xffffu) >= glyphs) return false;
        }
        prev = end;
    }
    return prev == 0xffffu;
}

static bool cmap_groups(font_bytes m, uint32_t fmt, uint32_t glyphs)
{
    if (m.len < 16) return false;
    uint32_t count = rd32(m.data, 12), prev = 0;
    if (!in_buf(m.len, 16, 12 * (uint64_t)count)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *r = m.data + 16u + 12u * i;
        uint32_t begin = rd32(r, 0), end = rd32(r, 4), gid = rd32(r, 8);
        if (begin > end || (i && begin <= prev) || end > 0x10ffffu || gid >= glyphs ||
            (fmt == 12 && end - begin >= glyphs - gid)) return false;
        prev = end;
    }
    return true;
}

static bool cmap_validate(font_bytes table, uint32_t glyphs, font_bytes *chosen)
{
    const uint8_t *p = table.data;
    if (table.len < 4 || rd16(p, 0) != 0) return false;
    uint32_t n = rd16(p, 2);
    if (!in_buf(table.len, 4, 8u * n)) return false;
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *r = p + 4 + 8u * i;
        uint32_t platform = rd16(r, 0), enc = rd16(r, 2), at = rd32(r, 4);
        if (!in_buf(table.len, at, 2)) return false;
        if (platform != 0 && !(platform == 3 && (enc == 1 || enc == 10))) continue;
        const uint8_t *s = p + at;
        uint32_t fmt = rd16(s, 0);
        bool short_len = fmt == 0 || fmt == 4 || fmt == 6;
        if (!short_len && fmt != 12 && fmt != 13) continue;
        if (!in_buf(table.len, at, short_len ? 4 : 8)) return false;
        uint32_t len = short_len ? rd16(s, 2) : rd32(s, 4);
        if (len < (short_len ? 4u : 8u) || !in_buf(table.len, at, len)) return false;
        font_bytes map = {s, len};
        /* Select in donor order, validating only once if adjacent encoding
         * records alias the same subtable. */
        if (chosen->data == s) continue;
        if (fmt == 4 && !cmap_format4(map, glyphs)) return false;
        if ((fmt == 12 || fmt == 13) && !cmap_groups(map, fmt, glyphs)) return false;
        if (fmt == 0) {
            if (len < 6u + 256u) return false; /* single-byte encoding */
            for (size_t j = 0; j < 256; ++j)
                if (s[6 + j] >= glyphs) return false;
        }
        if (fmt == 6) {
            if (len < 10 || !in_buf(len, 10, 2u * rd16(s, 8))) return false;
            for (uint32_t j = 0; j < rd16(s, 8); ++j)
                if (rd16(s, 10u + 2u * j) >= glyphs) return false;
        }
        *chosen = map;
    }
    return chosen->data != NULL;
}

uint32_t font_face_glyph(const font_face *f, uint32_t cp)
{
    const uint8_t *d = f->cmap.data;
    switch (rd16(d, 0)) {
    case 0:
        return cp < 256u ? d[6 + cp] : 0;
    case 6: {
        uint32_t begin = rd16(d, 6), count = rd16(d, 8);
        return cp >= begin && cp - begin < count ? rd16(d, 10u + 2u * (cp - begin)) : 0;
    }
    case 4: {
        if (cp > 0xffffu) return 0;
        uint32_t count = rd16(d, 6) / 2u, lo = 0, hi = count;
        while (lo < hi) {
            uint32_t i = lo + (hi - lo) / 2u;
            if (rd16(d, 14u + 2u * i) < cp) lo = i + 1; else hi = i;
        }
        uint32_t begin = rd16(d, 16u + 2u * (count + lo));
        if (cp < begin) return 0;
        uint32_t at = 16u + 2u * (3u * count + lo), off = rd16(d, at);
        uint32_t gid = off ? rd16(d, at + off + 2 * (cp - begin)) : cp;
        return !off || gid ? (gid + rd16(d, 16u + 2u * (2u * count + lo))) & 0xffffu : 0;
    }
    case 12:
    case 13: {
        uint32_t count = rd32(d, 12), lo = 0, hi = count;
        while (lo < hi) {
            uint32_t i = lo + (hi - lo) / 2u;
            if (rd32(d, 20u + 12u * i) < cp) lo = i + 1; else hi = i;
        }
        if (lo == count) return 0;
        const uint8_t *r = d + 16u + 12u * lo;
        uint32_t begin = rd32(r, 0);
        return cp < begin ? 0 : rd32(r, 8) + (rd16(d, 0) == 12 ? cp - begin : 0);
    }
    default:
        return 0;
    }
}

static uint32_t loca_offset(const stbtt_fontinfo *info, uint32_t g)
{
    const uint8_t *loca = info->data + info->loca;
    return info->indexToLocFormat ? rd32(loca, 4u * g) : 2u * rd16(loca, 2u * g);
}

static font_bytes tt_glyph(const stbtt_fontinfo *info, uint32_t g)
{
    uint32_t start = loca_offset(info, g), end = loca_offset(info, g + 1);
    return (font_bytes){info->data + info->glyf + start, end - start};
}

static bool tt_simple(font_bytes b, uint32_t contours)
{
    const uint8_t *d = b.data;
    uint32_t at = 10u + 2u * contours;
    if (!in_buf(b.len, at, 2)) return false;
    uint32_t prev = 0;
    for (uint32_t c = 0; c < contours; ++c) {
        uint32_t end = rd16(d, 10u + 2u * c);
        if (c && end <= prev) return false;
        prev = end;
    }
    uint32_t points = prev + 1;
    uint32_t last_start = contours > 1 ? rd16(d, at - 4) + 1u : 0;
    at += 2u + rd16(d, at);
    uint32_t xbytes = 0, ybytes = 0, flags = 0, repeat = 0;
    for (uint32_t i = 0; i < points; ++i) {
        if (repeat) {
            --repeat;
        } else {
            if (at >= b.len) return false;
            flags = d[at++];
            if (flags & 8u) {
                if (at >= b.len) return false;
                repeat = d[at++];
                if (repeat >= points - i) return false;
            }
        }
        xbytes += (flags & 2u) ? 1u : (flags & 16u) ? 0u : 2u;
        ybytes += (flags & 4u) ? 1u : (flags & 32u) ? 0u : 2u;
        if (i == last_start && i + 1 == points && !(flags & 1)) return false;
    }
    return in_buf(b.len, at, xbytes + ybytes);
}

static uint32_t tt_component_size(uint32_t flags)
{
    uint32_t transform = flags & 8u ? 2u : flags & 64u ? 4u : flags & 128u ? 8u : 0;
    return 4u + (flags & 1u ? 4u : 2u) + transform;
}

static bool tt_structure(const stbtt_fontinfo *info, font_bytes b)
{
    if (!b.len) return true;
    if (b.len < 10 || rds16(b.data, 2) > rds16(b.data, 6) ||
        rds16(b.data, 4) > rds16(b.data, 8)) return false;
    int32_t n = rds16(b.data, 0);
    if (n >= 0) return n == 0 || tt_simple(b, (uint32_t)n);
    uint32_t flags, at = 10;
    do {
        if (!in_buf(b.len, at, 4)) return false;
        flags = rd16(b.data, at);
        if (!(flags & 2u) || rd16(b.data, at + 2) >= (uint32_t)info->numGlyphs) return false;
        at += tt_component_size(flags);
        if (at > b.len) return false;
    } while (flags & 32u);
    return !(flags & 256u) ||
        (in_buf(b.len, at, 2) && in_buf(b.len, at + 2u, rd16(b.data, at)));
}

static bool tt_tree(const stbtt_fontinfo *info, uint32_t gid, size_t depth, size_t *visits)
{
    if (!font_spend(visits, 1)) return false;
    font_bytes b = tt_glyph(info, gid);
    if (!b.len || rds16(b.data, 0) >= 0) return true;
    if (depth == FONT_TT_DEPTH) return false;
    uint32_t flags, at = 10;
    do {
        flags = rd16(b.data, at);
        if (!tt_tree(info, rd16(b.data, at + 2), depth + 1, visits)) return false;
        at += tt_component_size(flags);
    } while (flags & 32u);
    return true;
}

static font_rc cff_program(const stbtt_fontinfo *info, uint32_t gid)
{
    font_stb_ctx ctx = {0};
    int jumped = setjmp(ctx.fail);
    if (jumped) {
        font_stb_current = NULL;
        return (font_rc)jumped;
    }
    font_stb_current = &ctx;
    size_t visits = FONT_CFF_LOAD_VISITS;
    stbtt__csctx bounds = STBTT__CSCTX_INIT(1);
    int ok = font_cff_run(info, (int)gid, &bounds, &visits, INT_MAX);
    font_stb_current = NULL;
    return ok ? FONT_OK : FONT_INVALID;
}

font_rc font_face_validate(font_face *out, font_bytes b, uint32_t index, work_ctx *worker)
{
    if (worker && work_should_stop(worker)) return FONT_CANCELLED;
    uint64_t start = 0;
    if (!sfnt_offset(b, index, &start)) return FONT_INVALID;
    font_bytes head = sfnt_table(b, start, "head"), hhea = sfnt_table(b, start, "hhea");
    font_bytes hmtx = sfnt_table(b, start, "hmtx"), maxp = sfnt_table(b, start, "maxp");
    font_bytes glyf = sfnt_table(b, start, "glyf"), loca = sfnt_table(b, start, "loca");
    font_bytes cff = sfnt_table(b, start, "CFF "), cmap = sfnt_table(b, start, "cmap");
    if (head.len < 54 || hhea.len < 36 || maxp.len < 6 ||
        !rd16(head.data, 18) || rds16(hhea.data, 4) <= 0 || rds16(hhea.data, 6) > 0)
        return FONT_INVALID;
    uint32_t ng = rd16(maxp.data, 4), nh = rd16(hhea.data, 34), fmt = rd16(head.data, 50);
    if (!nh || nh > ng || hmtx.len < 4u * nh + 2u * (ng - nh) || fmt > 1u ||
        (glyf.data != NULL) != (loca.data != NULL)) return FONT_INVALID;
    font_face candidate = {.bytes = b, .index = index, .gsub = sfnt_table(b, start, "GSUB")};
    stbtt_fontinfo *info = &candidate.info;
    if (!cmap_validate(cmap, ng, &candidate.cmap)) return FONT_INVALID;
    /* Set only the donor fields used by the admitted primitives. In
     * particular, CFF ranges carry their actual lengths. */
    info->data = (uint8_t *)b.data;
    info->numGlyphs = (int)ng;
    info->head = (int)(head.data - b.data);
    info->hhea = (int)(hhea.data - b.data);
    info->hmtx = (int)(hmtx.data - b.data);
    if (glyf.data) {
        if (loca.len < (ng + 1u) * (fmt ? 4u : 2u)) return FONT_INVALID;
        info->indexToLocFormat = (int)fmt;
        info->loca = (int)(loca.data - b.data);
        info->glyf = (int)(glyf.data - b.data);
        uint32_t prev = 0;
        for (uint32_t g = 0; g <= ng; ++g) {
            uint32_t at = loca_offset(info, g);
            if (at < prev || at > glyf.len) return FONT_INVALID;
            prev = at;
        }
        for (uint32_t g = 0; g < ng; ++g) {
            if (worker && work_should_stop(worker)) return FONT_CANCELLED;
            if (!tt_structure(info, tt_glyph(info, g))) return FONT_INVALID;
        }
        for (uint32_t g = 0; g < ng; ++g) {
            if (worker && work_should_stop(worker)) return FONT_CANCELLED;
            size_t visits = 1u + FONT_TT_COMPONENTS;
            if (!tt_tree(info, g, 0, &visits)) return FONT_LIMIT;
        }
    } else {
        if (!cff_validate(info, cff.data, cff.len, ng)) return FONT_INVALID;
        for (uint32_t g = 0; g < ng; ++g) {
            if (worker && work_should_stop(worker)) return FONT_CANCELLED;
            font_rc rc = cff_program(info, g);
            if (rc != FONT_OK) return rc;
        }
    }
    *out = candidate;
    return FONT_OK;
}
