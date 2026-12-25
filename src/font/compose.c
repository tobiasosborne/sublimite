#include "font/private.h"
#include "utf8/utf8.h"
#include <string.h>

static bool ignorable(uint32_t cp)
{
    /* Unicode 15.1 Default_Ignorable_Code_Point. Keep visible Mn/Me/Mc
     * separate: zero cell width alone never implies invisible artwork. */
    return cp == 0xadu || cp == 0x34fu || cp == 0x61cu ||
           (cp >= 0x115fu && cp <= 0x1160u) ||
           (cp >= 0x17b4u && cp <= 0x17b5u) ||
           (cp >= 0x180bu && cp <= 0x180fu) ||
           (cp >= 0x200bu && cp <= 0x200fu) ||
           (cp >= 0x202au && cp <= 0x202eu) ||
           (cp >= 0x2060u && cp <= 0x206fu) || cp == 0x3164u ||
           (cp >= 0xfe00u && cp <= 0xfe0fu) || cp == 0xfeffu || cp == 0xffa0u ||
           (cp >= 0xfff0u && cp <= 0xfff8u) ||
           (cp >= 0x1bca0u && cp <= 0x1bca3u) ||
           (cp >= 0x1d173u && cp <= 0x1d17au) ||
           (cp >= 0xe0000u && cp <= 0xe0fffu);
}

/* The characters whose picture is a blank. */
static bool space(uint32_t cp)
{
    return cp == 0x20u || cp == 0xa0u || cp == 0x1680u || (cp >= 0x2000u && cp <= 0x200au) ||
           cp == 0x202fu || cp == 0x205fu || cp == 0x2800u || cp == 0x3000u;
}

static size_t shape(const font_face *face, font_key key, size_t *visits,
                    font_art *out)
{
    if (!face->gsub.count || face->color) return 0;
    uint16_t gids[FONT_GSUB_MAX_GLYPHS], skip[2];
    size_t count = 0, skips = 0;
    uint32_t vs15 = font_face_glyph(face, 0xfe0eu), vs16 = font_face_glyph(face, 0xfe0fu);
    if (vs15) skip[skips++] = (uint16_t)vs15;
    if (vs16) skip[skips++] = (uint16_t)vs16;
    for (size_t at = 0; at < key.cluster.len;) {
        utf8_step u = utf8_decode(key.cluster.data + at, key.cluster.len - at);
        at += u.len;
        uint32_t gid = font_face_glyph(face, u.cp);
        if (!gid && (u.cp == 0xfe0eu || u.cp == 0xfe0fu)) continue;
        if (!gid || count == FONT_GSUB_MAX_GLYPHS) return 0;
        gids[count++] = (uint16_t)gid;
    }
    if (font_gsub_apply(&face->gsub, gids, &count, skip, skips, visits) <= 0) return 0;

    uint32_t zwj = font_face_glyph(face, 0x200du), tones[5];
    for (size_t i = 0; i < sizeof tones / sizeof *tones; ++i)
        tones[i] = font_face_glyph(face, 0x1f3fbu + (uint32_t)i);
    int kind = utf8_cluster_emoji(key.cluster.data, key.cluster.len);
    size_t n = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t gid = gids[i];
        if (!gid || gid >= (uint32_t)face->info.numGlyphs) return 0;
        if (gid == zwj) {
            if (kind == UTF8_EMOJI_PICT) break;
            continue;
        }
        bool omit = gid == vs15 || gid == vs16;
        for (size_t j = 0; j < sizeof tones / sizeof *tones; ++j) omit |= gid == tones[j];
        if (!omit) out[n++] = (font_art){.face = face, .gid = gid};
    }
    return n;
}

static font_rc text_art(const font_family *family, uint32_t cp, size_t start,
                        size_t *visits, font_art *out)
{
    for (size_t i = start; i < family->count; ++i) {
        const font_face *face = family->faces + i;
        uint32_t gid;
        font_rc rc = font_face_text_glyph(face, cp, visits, &gid);
        if (rc == FONT_MISSING) continue;
        if (rc == FONT_OK) *out = (font_art){face, gid, cp};
        return rc;
    }
    return FONT_MISSING;
}

font_rc font_plan_key(const font_family *family, font_key key, size_t *visits, font_plan *plan)
{
    if (key.cluster.len > FONT_KEY_MAX_BYTES) return FONT_LIMIT;
    if (!key.cluster.data || !key.cluster.len || key.span < 1 || key.span > 2 ||
        (key.presentation != FONT_TEXT && key.presentation != FONT_EMOJI)) return FONT_INVALID;
    uint32_t cp[FONT_KEY_MAX_BYTES];
    utf8_artwork_state art = {0};
    size_t count = 0;
    bool stopped = false;
    plan->count = 0;
    plan->query = 0;
    for (size_t at = 0; at < key.cluster.len;) {
        utf8_step u = utf8_decode(key.cluster.data + at, key.cluster.len - at);
        if (!u.valid || u.cp < 0x20u || (u.cp >= 0x7fu && u.cp < 0xa0u)) return FONT_INVALID;
        at += u.len;
        if (stopped) continue;
        int decision = utf8_artwork_step(&art, u.cp);
        stopped = decision < 0;
        if (decision > 0 && !ignorable(u.cp)) cp[count++] = u.cp;
    }
    if (!count) return FONT_MISSING;    /* only ignorable ones: the marker tells of them */
    if (key.presentation == FONT_TEXT) {
        for (size_t i = 0; i < count; ++i) {
            font_rc rc = text_art(family, cp[i], 0, visits, plan->glyphs + plan->count);
            if (rc == FONT_MISSING) {
                plan->query = cp[i];
                return FONT_NEED_FACE;
            }
            if (rc != FONT_OK) return rc;
            ++plan->count;
        }
        return FONT_OK;
    }

    /* Emoji shaping uses the original key, then projects only if no
     * supported substitution settles the key for that eligible face. */
    size_t best_prefix = 0;
    plan->query = cp[0];
    for (size_t i = 0; i < family->count; ++i) {
        const font_face *face = family->faces + i;
        size_t n = shape(face, key, visits, plan->glyphs);
        if (n) {
            plan->count = n;
            return FONT_OK;
        }
        if (!face->emoji) continue;
        size_t j = 0;
        for (; j < count; ++j) {
            uint32_t glyph = font_face_glyph(face, cp[j]);
            if (!glyph) break;
            plan->glyphs[j] = (font_art){.face = face, .gid = glyph};
        }
        if (j == count) {
            plan->count = count;
            return FONT_OK;
        }
        if (j > best_prefix) {
            best_prefix = j;
            plan->query = cp[j];
        }
    }
    return FONT_NEED_FACE;
}

font_rc font_compose(base_arena *scratch, const font_family *family, font_key key,
                    uint8_t *tile, size_t stride, size_t extent)
{
    if (key.cluster.len > FONT_KEY_MAX_BYTES) return FONT_LIMIT;
    if (!scratch || !scratch->base || !family || !tile || key.span < 1 || key.span > 2)
        return FONT_INVALID;
    const font_cell c = family->sheet.cell;
    size_t width = (size_t)key.span * c.width;
    if (stride < width || (c.height > 1 && stride > (SIZE_MAX - width) / (c.height - 1u)) ||
        (c.height - 1u) * stride + width > extent)
        return FONT_CAPACITY;
    /* The ASCII question mark may be synthesized during sheet preparation
     * so literal text and the settled marker share exactly the S7 art. */
    if (key.cluster.data && key.cluster.len == 1 && key.cluster.data[0] == '?' &&
        key.presentation == FONT_TEXT) {
        font_bytes marker = family->sheet.marker_r8[key.span - 1];
        for (size_t y = 0; y < c.height; ++y) memcpy(tile + y * stride, marker.data + y * width, width);
        return FONT_OK;
    }
    size_t mark = base_arena_mark(scratch);
    base_arena draw = *scratch;
    const font_limits *lim = &family->limits;
    if (lim->scratch_bytes < draw.size - mark) draw.size = mark + lim->scratch_bytes;
    font_draw_budget budget = {lim->max_outlines, lim->max_edges, lim->max_shape_visits};
    font_plan plan;
    font_rc rc = font_plan_key(family, key, &budget.visits, &plan);
    if (rc != FONT_OK && rc != FONT_EMPTY) return rc;
    if (plan.count > budget.outlines) return FONT_LIMIT;
    for (size_t y = 0; y < c.height; ++y) memset(tile + y * stride, 0, width);
    for (size_t i = 0; i < plan.count; ++i) {
        font_art glyph = plan.glyphs[i];
        for (;;) {
            rc = font_face_draw(glyph.face, glyph.gid, &c, tile, width, stride, &draw, &budget, NULL);
            if (rc == FONT_OK) break;
            if (rc != FONT_EMPTY) return rc;
            /* A colour face can have a base outline yet rasterize to no
             * coverage. Continue after it, with the original work budget. */
            size_t start = (size_t)(glyph.face - family->faces) + 1;
            rc = text_art(family, glyph.cp, start, &budget.visits, &glyph);
            if (rc == FONT_MISSING) break;
            if (rc != FONT_OK) return rc;
        }
    }
    for (size_t y = 0; y < c.height; ++y)
        for (size_t x = 0; x < width; ++x)
            if (tile[y * stride + x]) return FONT_OK;
    for (size_t at = 0; at < key.cluster.len;) {
        utf8_step u = utf8_decode(key.cluster.data + at, key.cluster.len - at);
        if (space(u.cp)) return FONT_EMPTY;
        at += u.len;
    }
    return FONT_MISSING;
}
