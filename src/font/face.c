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
    font_draw_budget *budget;
    size_t point_capacity;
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
#include "font/flatten.h"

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

static bool cmap_format4(font_bytes m)
{
    const uint8_t *p = m.data;
    if (m.len < 16 || (rd16(p, 6) & 1u)) return false;
    uint32_t count = rd16(p, 6) / 2u, prev = 0;
    uint32_t first = 16 + 2 * count, range = first + 4 * count;
    if (!count || !in_buf(m.len, range, 2 * count)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t begin = rd16(p, first + 2 * i), end = rd16(p, 14 + 2 * i);
        uint32_t at = range + 2 * i, off = rd16(p, at);
        if (begin > end || (i && begin <= prev)) return false;
        /* OpenType's U+FFFF sentinel need not describe a valid glyph. */
        if (i + 1 == count && begin == 0xffffu) return true;
        if (off && ((off & 1u) || at + off < range + 2 * count ||
                    !in_buf(m.len, at + off, 2 * (end - begin + 1)))) return false;
        prev = end;
    }
    return prev == 0xffffu;
}

static bool cmap_groups(font_bytes m)
{
    if (m.len < 16) return false;
    uint32_t count = rd32(m.data, 12), prev = 0;
    if (!in_buf(m.len, 16, 12 * (uint64_t)count)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *r = m.data + 16u + 12u * i;
        uint32_t begin = rd32(r, 0), end = rd32(r, 4);
        if (begin > end || (i && begin <= prev) || end > 0x10ffffu) return false;
        prev = end;
    }
    return true;
}

static bool cmap_validate(font_bytes table, font_bytes *chosen)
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
        uint32_t format = rd16(s, 0);
        bool short_len = format == 0 || format == 4 || format == 6;
        if (!short_len && format != 12 && format != 13) continue;
        if (!in_buf(table.len, at, short_len ? 4 : 8)) return false;
        uint32_t len = short_len ? rd16(s, 2) : rd32(s, 4);
        if (len < (short_len ? 4u : 8u) || !in_buf(table.len, at, len)) return false;
        *chosen = (font_bytes){s, len};
    }
    /* Only the selected map can be queried. Walking its entries once avoids
     * charging repeated validation to arbitrarily aliased encoding records. */
    const uint8_t *s = chosen->data;
    size_t len = chosen->len;
    if (!s) return false;
    uint32_t fmt = rd16(s, 0);
    if (fmt == 4) return cmap_format4(*chosen);
    if (fmt == 12 || fmt == 13) return cmap_groups(*chosen);
    if (fmt == 0) return len >= 6u + 256u; /* Single-byte encoding. */
    return len >= 10 && in_buf(len, 10, 2u * rd16(s, 8));
}

static uint64_t cmap_glyph(const uint8_t *d, uint32_t cp)
{
    uint32_t fmt = rd16(d, 0);
    if (fmt == 0) return cp < 256u ? d[6 + cp] : 0;
    if (fmt == 6) {
        uint32_t begin = rd16(d, 6), count = rd16(d, 8);
        return cp >= begin && cp - begin < count ? rd16(d, 10u + 2u * (cp - begin)) : 0;
    }
    if (fmt == 4) {
        if (cp >= 0xffffu) return 0;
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
    uint32_t count = rd32(d, 12), lo = 0, hi = count;
    while (lo < hi) {
        uint32_t i = lo + (hi - lo) / 2u;
        if (rd32(d, 20u + 12u * i) < cp) lo = i + 1; else hi = i;
    }
    if (lo == count) return 0;
    const uint8_t *r = d + 16u + 12u * lo;
    uint32_t begin = rd32(r, 0);
    return cp < begin ? 0 : (uint64_t)rd32(r, 8) + (fmt == 12 ? cp - begin : 0);
}

uint32_t font_face_glyph(const font_face *f, uint32_t cp)
{
    uint64_t gid = cmap_glyph(f->cmap.data, cp);
    return gid < (uint32_t)f->info.numGlyphs ? (uint32_t)gid : 0;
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

static font_rc cff_program(const stbtt_fontinfo *info, uint32_t gid, size_t *visits,
                           stbtt__csctx *bounds)
{
    font_stb_ctx ctx = {0};
    int jumped = setjmp(ctx.fail);
    if (jumped) {
        font_stb_current = NULL;
        return (font_rc)jumped;
    }
    font_stb_current = &ctx;
    int ok = font_cff_run(info, (int)gid, bounds, visits, INT_MAX);
    font_stb_current = NULL;
    return ok ? FONT_OK : FONT_INVALID;
}

/* Colour faces may keep a cmap entry but supply only layered/bitmap art.
 * Prove there is a drawable outline before they can claim text coverage. */
static font_rc tt_ink(const stbtt_fontinfo *info, uint32_t gid, size_t *visits)
{
    if (!font_spend(visits, 1)) return FONT_LIMIT;
    font_bytes b = tt_glyph(info, gid);
    if (!b.len || rds16(b.data, 2) == rds16(b.data, 6) ||
        rds16(b.data, 4) == rds16(b.data, 8)) return FONT_MISSING;
    int32_t contours = rds16(b.data, 0);
    if (contours >= 0) return contours ? FONT_OK : FONT_MISSING;
    uint32_t flags, at = 10;
    do {
        flags = rd16(b.data, at);
        font_rc rc = tt_ink(info, rd16(b.data, at + 2), visits);
        if (rc != FONT_MISSING) return rc;
        at += tt_component_size(flags);
    } while (flags & 32u);
    return FONT_MISSING;
}

/* Space separators (Unicode general category Zs) and the blank braille
 * pattern: no ink is their right picture. */
static bool blank_scalar(uint32_t cp)
{
    return cp == 0x20u || cp == 0xa0u || cp == 0x1680u || (cp >= 0x2000u && cp <= 0x200au) ||
           cp == 0x202fu || cp == 0x205fu || cp == 0x2800u || cp == 0x3000u;
}

font_rc font_face_text_glyph(const font_face *face, uint32_t cp, size_t *visits, uint32_t *gid)
{
    *gid = font_face_glyph(face, cp);
    if (!*gid) return FONT_MISSING;
    if (!face->color || blank_scalar(cp)) return FONT_OK;
    if (!face->info.cff.size) return tt_ink(&face->info, *gid, visits);
    stbtt__csctx bounds = STBTT__CSCTX_INIT(1);
    font_rc rc = cff_program(&face->info, *gid, visits, &bounds);
    if (rc != FONT_OK) return rc;
    return bounds.min_x < bounds.max_x && bounds.min_y < bounds.max_y ? FONT_OK : FONT_MISSING;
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
    font_face candidate = {.bytes = b, .index = index};
    stbtt_fontinfo *info = &candidate.info;
    if (!cmap_validate(cmap, &candidate.cmap)) return FONT_INVALID;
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
        if (!cff_validate(info, cff.data, cff.len, ng, worker))
            return worker && work_should_stop(worker) ? FONT_CANCELLED : FONT_INVALID;
        /* Review census over 554 CFF faces: at most 3.09 interpreter
         * visits per byte. Allow eight per byte plus one donor glyph grant. */
        uint64_t remaining = 8 * (uint64_t)cff.len + FONT_CFF_LOAD_VISITS;
        for (uint32_t g = 0; g < ng; ++g) {
            if (worker && work_should_stop(worker)) return FONT_CANCELLED;
            size_t grant = remaining < FONT_CFF_LOAD_VISITS ? (size_t)remaining : FONT_CFF_LOAD_VISITS;
            size_t left = grant;
            stbtt__csctx bounds = STBTT__CSCTX_INIT(1);
            font_rc rc = cff_program(info, g, &left, &bounds);
            if (rc != FONT_OK) return rc;
            remaining -= grant - left;
        }
    }
    (void)font_gsub_parse(&candidate.gsub, sfnt_table(b, start, "GSUB"), worker);
    if (worker && work_should_stop(worker)) return FONT_CANCELLED;
    candidate.color = sfnt_table(b, start, "COLR").data || sfnt_table(b, start, "CBDT").data ||
                      sfnt_table(b, start, "sbix").data || sfnt_table(b, start, "SVG ").data;
    /* Use the donor's monochrome emoji discovery representative for
     * typeface eligibility, and also accept a whole-cluster substitution
     * as evidence for that particular key. */
    candidate.emoji = !candidate.color && font_face_glyph(&candidate, 0x1f600u) != 0;
    *out = candidate;
    return FONT_OK;
}

static int32_t font_round(float x)
{
    return (int32_t)(x >= 0 ? x + 0.5f : x - 0.5f);
}

font_rc font_face_size(font_face *f, uint32_t px, font_sizing sizing)
{
    if (!px || px > 4096u) return FONT_LIMIT; /* Donor maximum physical size. */
    switch (sizing) {
    case FONT_PIXEL_HEIGHT:
        f->scale = stbtt_ScaleForPixelHeight(&f->info, (float)px);
        return FONT_OK;
    case FONT_EM_PIXELS:
        f->scale = stbtt_ScaleForMappingEmToPixels(&f->info, (float)px);
        return FONT_OK;
    }
    return FONT_INVALID;
}

static int32_t font_advance(const font_face *f, uint32_t g)
{
    uint32_t count = rd16(f->info.data, (uint32_t)f->info.hhea + 34u);
    uint32_t index = g < count ? g : count - 1;
    return (int32_t)rd16(f->info.data, (uint32_t)f->info.hmtx + 4u * index);
}

font_rc font_face_cell(const font_face *f, font_cell *out)
{
    int a, d;
    stbtt_GetFontVMetrics(&f->info, &a, &d, NULL);
    uint32_t ascent = (uint32_t)font_round((float)a * f->scale);
    uint32_t descent = (uint32_t)font_round(-(float)d * f->scale);
    int32_t advance = 0;
    for (uint32_t i = 0; i < FONT_ASCII_COUNT; ++i) {
        uint32_t g = font_face_glyph(f, FONT_ASCII_FIRST + i);
        if (!g) return FONT_MISSING;
        int32_t w = font_advance(f, g);
        if (w == 0 || (i && w != advance)) return FONT_INVALID;
        advance = w;
    }
    uint32_t width = (uint32_t)font_round((float)advance * f->scale);
    if (!width || !(ascent + descent)) return FONT_LIMIT;
    *out = (font_cell){width, ascent + descent, ascent, descent};
    return FONT_OK;
}

static int16_t tt_coord(float x)
{
    /* The stb composite formula can produce out-of-range values even with
     * valid 16-bit operands. Guard the conversion before storing vertices. */
    if (!(x > -32769.0f && x < 32768.0f)) font_stb_assert_fail();
    return (int16_t)x;
}

static void tt_transform(stbtt_vertex *v, const float m[6], float sx, float sy)
{
    int16_t x = v->x, y = v->y;
    v->x = tt_coord(sx * (m[0] * x + m[2] * y + m[4]));
    v->y = tt_coord(sy * (m[1] * x + m[3] * y + m[5]));
    x = v->cx;
    y = v->cy;
    v->cx = tt_coord(sx * (m[0] * x + m[2] * y + m[4]));
    v->cy = tt_coord(sy * (m[1] * x + m[3] * y + m[5]));
}

static int tt_vertices(const stbtt_fontinfo *info, uint32_t gid, stbtt_vertex **out,
                       font_stb_ctx *ctx)
{
    font_work(); /* Includes components whose glyphs have no points. */
    font_bytes b = tt_glyph(info, gid);
    *out = NULL;
    if (!b.len) return 0;
    int32_t contours = rds16(b.data, 0);
    if (!contours) return 0;
    if (contours > 0) {
        size_t points = 1u + rd16(b.data, 8u + 2u * (uint32_t)contours);
        if (!font_spend(&ctx->budget->visits, points)) font_stb_fail(FONT_LIMIT);
        return stbtt__GetGlyphShapeTT(info, (int)gid, out);
    }

    int count = 0;
    uint32_t flags, at = 10;
    do {
        const uint8_t *part = b.data + at;
        flags = rd16(part, 0);
        uint32_t child = rd16(part, 2), pos = 4;
        float m[6] = {1, 0, 0, 1, 0, 0};
        if (flags & 1u) {
            m[4] = (float)rds16(part, 4);
            m[5] = (float)rds16(part, 6);
            pos += 4;
        } else {
            m[4] = (float)(int8_t)part[4];
            m[5] = (float)(int8_t)part[5];
            pos += 2;
        }
        if (flags & 8u) {
            m[0] = m[3] = (float)rds16(part, pos) / 16384.0f;
        } else if (flags & 64u) {
            m[0] = (float)rds16(part, pos) / 16384.0f;
            m[3] = (float)rds16(part, pos + 2) / 16384.0f;
        } else if (flags & 128u) {
            for (size_t j = 0; j < 4; ++j)
                m[j] = (float)rds16(part, pos + 2 * j) / 16384.0f;
        }
        stbtt_vertex *vertices;
        int added = tt_vertices(info, child, &vertices, ctx);
        if (added) {
            if (added > INT_MAX - count ||
                !font_spend(&ctx->budget->visits, (size_t)count + (size_t)added * 2u))
                font_stb_fail(FONT_LIMIT);
            float sx = (float)STBTT_sqrt(m[0] * m[0] + m[1] * m[1]);
            float sy = (float)STBTT_sqrt(m[2] * m[2] + m[3] * m[3]);
            for (int i = 0; i < added; ++i) tt_transform(vertices + i, m, sx, sy);
            if (count) {
                stbtt_vertex *merged = font_stb_alloc((size_t)(count + added) * sizeof *merged, ctx);
                memcpy(merged, *out, (size_t)count * sizeof *merged);
                memcpy(merged + count, vertices, (size_t)added * sizeof *merged);
                *out = merged;
            } else {
                *out = vertices;
            }
            count += added;
        }
        at += tt_component_size(flags);
    } while (flags & 32u);
    return count;
}

static int clip(int v, int bound)
{
    return v < 0 ? 0 : v > bound ? bound : v;
}

static bool font_draw(const font_face *f, uint32_t gid, const font_cell *cell,
                      uint8_t *tile, int width, size_t stride, font_stb_ctx *ctx,
                      font_metric *metric)
{
    stbtt_fontinfo info = f->info;
    info.userdata = ctx;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_vertex *vertices = NULL;
    int count;
    if (!info.cff.size) {
        stbtt_GetGlyphBox(&info, (int)gid, &x0, &y0, &x1, &y1);
        count = tt_vertices(&info, gid, &vertices, ctx);
    } else {
        stbtt__csctx bounds = STBTT__CSCTX_INIT(1);
        if (!font_cff_run(&info, (int)gid, &bounds, &ctx->budget->visits, INT_MAX))
            font_stb_assert_fail();
        x0 = bounds.min_x;
        y0 = bounds.min_y;
        x1 = bounds.max_x;
        y1 = bounds.max_y;
        count = bounds.num_vertices;
        if (count) {
            vertices = font_stb_alloc((size_t)count * sizeof *vertices, ctx);
            stbtt__csctx output = STBTT__CSCTX_INIT(0);
            output.pvertices = vertices;
            if (!font_cff_run(&info, (int)gid, &output, &ctx->budget->visits, (size_t)count))
                font_stb_assert_fail();
        }
    }

    /* Design coordinates are int16 and scale <= 4096. Both clipped and
     * unscaled bitmap extrema are representable without a pixel allocation. */
    int left = (int)floorf((float)x0 * f->scale), right = (int)ceilf((float)x1 * f->scale);
    int top = (int)floorf(-(float)y1 * f->scale), bottom = (int)ceilf(-(float)y0 * f->scale);
    if (metric) *metric = (font_metric){font_round((float)font_advance(f, gid) * f->scale),
        left, top, (uint32_t)(right - left), (uint32_t)(bottom - top)};
    int ascent = (int)cell->ascent, height = (int)cell->height;
    int x = clip(left, width), y = clip(top + ascent, height);
    int w = clip(right, width) - x, h = clip(bottom + ascent, height) - y;
    if (!count || w <= 0 || h <= 0) return false;

    int contours = 0;
    for (int i = 0; i < count; ++i)
        if (vertices[i].type == STBTT_vmove) ++contours;
    if (!contours) return false;
    int *lengths = font_stb_alloc((size_t)contours * sizeof *lengths, ctx);
    ctx->point_capacity = (ctx->arena->size - ctx->arena->used) / sizeof(stbtt__point);
    float flatness = 0.35f / f->scale; /* Signed bakes use the donor's 0.35 px. */
    int points = font_flatten_pass(vertices, count, flatness * flatness, NULL, lengths);
    stbtt__point *flat = font_stb_alloc((size_t)points * sizeof *flat, ctx);
    font_flatten_pass(vertices, count, flatness * flatness, flat, lengths);
    uint8_t *pixels = font_stb_alloc((size_t)w * (size_t)h, ctx);
    memset(pixels, 0, (size_t)w * (size_t)h);
    stbtt__bitmap bitmap = {w, h, w, pixels};
    stbtt__rasterize(&bitmap, flat, lengths, contours, f->scale, f->scale,
                    0, 0, x, y - ascent, 1, ctx);
    bool ink = false;
    for (int row = 0; row < h; ++row) {
        uint8_t *dst = tile + (size_t)(y + row) * stride + (size_t)x;
        const uint8_t *src = pixels + (size_t)row * (size_t)w;
        for (int i = 0; i < w; ++i) {
            if (src[i] > dst[i]) dst[i] = src[i];
            ink |= src[i] != 0;
        }
    }
    return ink;
}

font_rc font_face_draw(const font_face *f, uint32_t gid, const font_cell *cell,
                       uint8_t *tile, size_t width, size_t stride, base_arena *scratch,
                       font_draw_budget *budget, font_metric *metric)
{
    if (!gid || gid >= (uint32_t)f->info.numGlyphs) return FONT_MISSING;
    if (!font_spend(&budget->outlines, 1)) return FONT_LIMIT;
    base_arena_mark_t mark = base_arena_mark(scratch);
    font_stb_ctx ctx = {.arena = scratch, .budget = budget};
    int jumped = setjmp(ctx.fail);
    if (!jumped) {
        font_stb_current = &ctx;
        bool ink = font_draw(f, gid, cell, tile, (int)width, stride, &ctx, metric);
        if (!ink && f->color) jumped = FONT_EMPTY;
    }
    font_stb_current = NULL;
    base_arena_reset_to_mark(scratch, mark);
    return (font_rc)jumped;
}
