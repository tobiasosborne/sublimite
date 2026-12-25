#include "app/app_paint.h"

#include "utf8/utf8.h"

#include <string.h>

enum { SHEET_SLOTS = RENDER_ASCII_COUNT + RENDER_TILE_MAX_SPAN };
enum { TAB_ROW = 0, TEXT_ROW = 1, CHROME_ROWS = 2 };

/* Light tokens from v1 src/config/theme.c:46–63. v1's tab strip uses
 * editor.background (editor/paint.c:151–152). */
static const struct {
    uint32_t fg, bg, gutter, caret_fg, caret_bg, select_fg, select_bg;
    uint32_t chrome, status, active_tab, error, warning;
} colors = {
    .fg = 0x1d1d20, .bg = 0xfbfbff, .gutter = 0x9e9ea2,
    .caret_fg = 0xfbfbff, .caret_bg = 0x226bc0,
    .select_fg = 0x1d1d20, .select_bg = 0xccdbf3,
    .chrome = 0x636367, .status = 0xf4f4f8, .active_tab = 0x1d1d20,
    .error = 0xaf3c3a, .warning = 0x9d671c
};

typedef enum paint_phase { PAINT_IDLE, PAINT_LAYOUT, PAINT_SUBMIT, PAINT_RESTART } paint_phase;
typedef struct picture {
    layout_view view;
    viewport_answer answer;
    layout_geometry geometry;
    render_binding binding;
    render_cell *tabs, *status;
    bool whole_message, page;
    uint64_t *tab_owners;
} picture;

typedef struct tab_glyph {
    size_t len;
    uint8_t bytes[FONT_KEY_MAX_BYTES];
} tab_glyph;

struct app_paint {
    layout *layout;
    render *renderer;
    font_async *font;
    render_limits limits;
    uint32_t runtime_slots;
    render_binding binding;
    bool staged;
    paint_phase phase;
    app_paint_frame frame;
    layout_input input;
    render_cell ascii[RENDER_ASCII_COUNT];
    uint64_t ink, decoration, shown_rank, shown_ink, first, last;
    bool pressure, shown_pressure, pressure_retry;
    render_frame_id accepted;
    picture pictures[2];
    unsigned front;
    /* The picture before the front one, to be asked while the front one is
     * not shown yet. A row both have is read from the front one's, any other
     * is copied into past_hits, since the next layout writes over it. */
    picture past; /* view.serial 0: none */
    layout_row *past_row;
    layout_hit *past_hits;
    uint32_t past_rows;
    render_cell *rows;
    render_strip *runs;
    tab_glyph *tab_glyphs;
    uint32_t tab_glyph_count;
    render_offer offer;
};

static font_async_version version(render_generation g)
{
    return (font_async_version){g.owner, g.generation};
}

static bool same_font(render_generation a, render_generation b)
{
    return a.owner == b.owner && a.generation == b.generation;
}

static bool same_key(viewport_key a, viewport_key b)
{
    return a.buffer == b.buffer && a.text == b.text && a.geometry == b.geometry;
}

static bool same_frame(render_frame_id a, render_frame_id b)
{
    return a.frame == b.frame && a.epoch == b.epoch;
}

static uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }

static render_cell blank(uint32_t fg, uint32_t bg)
{
    return (render_cell){.atlas_slot = RENDER_NO_SLOT, .fg = fg, .bg = bg};
}

render_rc app_paint_open(base_arena *arena, layout *l, const render_limits *limits,
                         const font_async_caps *font, app_paint **out, render_need *need)
{
    if (need) *need = (render_need){0};
    if (!arena || !arena->base || !l || !limits || !font || !out || !limits->cols ||
        limits->cols > UINT32_MAX / 2 || limits->rows < CHROME_ROWS || limits->rows == UINT32_MAX)
        return RENDER_INVALID;
    size_t cols = limits->cols, rows = (size_t)limits->rows + 1, cell_bytes, tab_bytes;
    size_t count;
    if (__builtin_mul_overflow(cols, rows, &count))
        count = SIZE_MAX;
    size_t cell_limit = limits->cells < font->live_cells ? limits->cells : font->live_cells;
    if (count > cell_limit || __builtin_mul_overflow(count, sizeof(render_cell), &cell_bytes)) {
        if (need) *need = (render_need){RENDER_FIELD_CELLS, count, cell_limit};
        return RENDER_CAPACITY;
    }
    size_t slots = limits->runtime_slots;
    if (slots > RENDER_NO_SLOT - SHEET_SLOTS) slots = RENDER_NO_SLOT - SHEET_SLOTS;
    if (font->slots > slots) {
        if (need) *need = (render_need){RENDER_FIELD_RUNTIME, font->slots, slots};
        return RENDER_CAPACITY;
    }
    if (__builtin_mul_overflow(cols, 2 * sizeof(tab_glyph), &tab_bytes))
        return RENDER_CAPACITY;

    base_arena_mark_t mark = base_arena_mark(arena);
    app_paint *p = base_arena_alloc(arena, sizeof *p, _Alignof(app_paint));
    render_cell *grid = base_arena_alloc(arena, cell_bytes, _Alignof(render_cell));
    render_cell *chrome = base_arena_alloc(arena, 4 * cols * sizeof *chrome, _Alignof(render_cell));
    uint64_t *owners = base_arena_alloc(arena, 2 * cols * sizeof *owners, _Alignof(uint64_t));
    render_strip *runs = base_arena_alloc(arena, rows / 2 * sizeof *runs, _Alignof(render_strip));
    tab_glyph *keys = base_arena_alloc(arena, tab_bytes, _Alignof(tab_glyph));
    size_t past_bytes;
    bool fits = !__builtin_mul_overflow(count, sizeof(layout_hit), &past_bytes);
    layout_row *past_row = base_arena_alloc(arena, rows * sizeof *past_row, _Alignof(layout_row));
    layout_hit *past_hits = fits ? base_arena_alloc(arena, past_bytes, _Alignof(layout_hit)) : NULL;
    if (!p || !grid || !chrome || !owners || !runs || !keys || !past_row || !past_hits) {
        base_arena_reset_to_mark(arena, mark);
        return RENDER_CAPACITY;
    }
    *p = (app_paint){.layout = l, .limits = *limits, .runtime_slots = (uint32_t)font->slots,
        .rows = grid, .runs = runs, .tab_glyphs = keys, .past_row = past_row, .past_hits = past_hits};
    for (size_t i = 0; i < 2; ++i) {
        p->pictures[i].tabs = chrome + 2 * i * cols;
        p->pictures[i].status = p->pictures[i].tabs + cols;
        p->pictures[i].tab_owners = owners + i * cols;
    }
    memset(grid, 0, cell_bytes);
    memset(chrome, 0, 4 * cols * sizeof *chrome);
    memset(owners, 0, 2 * cols * sizeof *owners);
    memset(runs, 0, rows / 2 * sizeof *runs);
    memset(keys, 0, tab_bytes);
    *out = p;
    return RENDER_OK;
}

static picture *candidate(app_paint *p) { return &p->pictures[1 - p->front]; }

/* The renderer's overscan follows both chrome rows, while layout's extra
 * source row follows the visible text. */
static bool text_row(const picture *pic, uint32_t row, layout_row *out)
{
    uint32_t ordinal = row == pic->binding.rows ? row - CHROME_ROWS : row - TEXT_ROW;
    return layout_row_at(&pic->view, ordinal, out);
}

static size_t live_rows(void *ctx, font_async_version v)
{
    const app_paint *p = ctx;
    const picture *pic = &p->pictures[p->front];
    return pic->view.serial && same_font(pic->binding.font, (render_generation){v.owner, v.generation})
        ? (size_t)pic->binding.rows + 1 : 0;
}

static const render_cell *live_row(void *ctx, font_async_version v, size_t row, size_t *count)
{
    const app_paint *p = ctx;
    const picture *pic = &p->pictures[p->front];
    *count = 0;
    if (row >= live_rows(ctx, v)) return NULL;
    *count = pic->binding.cols;
    if (row == TAB_ROW) return pic->tabs;
    if (row == pic->binding.rows - 1) return pic->status;
    layout_row r;
    if (text_row(pic, (uint32_t)row, &r)) return r.cells;
    *count = 0;
    return NULL;
}

static void image_changed(void *ctx, font_async_version v, uint32_t slot)
{
    app_paint *p = ctx;
    if (p->renderer) render_image_changed(p->renderer, (render_generation){v.owner, v.generation}, slot);
}

font_async_sources app_paint_font_sources(app_paint *p)
{
    return (font_async_sources){p, live_rows, live_row, image_changed};
}

render_image_state app_paint_identity(void *ctx, render_generation g, uint32_t slot, render_image_id *id)
{
    const app_paint *p = ctx;
    return p->font && font_async_identity(p->font, version(g), slot, id)
        ? RENDER_IMAGE_INK : RENDER_IMAGE_VACANT;
}

static void forget_request(app_paint *p)
{
    if (p->frame.source.snapshot) piece_snapshot_release(p->frame.source.snapshot);
    p->frame.source.snapshot = NULL;
    p->phase = PAINT_IDLE;
}

void app_paint_cancel(app_paint *p)
{
    if (!p || p->phase == PAINT_IDLE) return;
    layout_cancel(p->layout);
    forget_request(p);
}

render_rc app_paint_bind(app_paint *p, render *renderer, font_async *font,
                        const render_binding *b, render_need *need)
{
    if (need) *need = (render_need){0};
    if (!p || !renderer || !font || !b || (p->renderer && p->renderer != renderer) ||
        (p->font && p->font != font) || b->overscan != 1 || b->rows < CHROME_ROWS ||
        b->sheet.first != 0 || b->sheet.count != SHEET_SLOTS || b->runtime.first != SHEET_SLOTS)
        return RENDER_INVALID;
    if (b->cols > p->limits.cols) {
        if (need) *need = (render_need){RENDER_FIELD_COLS, b->cols, p->limits.cols};
        return RENDER_CAPACITY;
    }
    if (b->rows > p->limits.rows) {
        if (need) *need = (render_need){RENDER_FIELD_ROWS, b->rows, p->limits.rows};
        return RENDER_CAPACITY;
    }
    if (b->runtime.count != p->runtime_slots) {
        if (need) *need = (render_need){RENDER_FIELD_RUNTIME, p->runtime_slots, b->runtime.count};
        return RENDER_INVALID;
    }

    font_async_version v = version(b->font);
    const font_sheet *s = font_async_sheet(font, v);
    if (!s) return RENDER_STALE;
    uint32_t w = s->cell.width, h = s->cell.height;
    if (w != b->cell_width || h != b->cell_height) return RENDER_INVALID;
    render_tile_view tiles[SHEET_SLOTS];
    for (uint32_t i = 0; i < RENDER_ASCII_COUNT; ++i)
        tiles[i] = (render_tile_view){{i, 1}, s->r8.data, s->r8.len, s->stride,
            RENDER_ASCII_COUNT * w, h, 1, {i * w, 0, w, h}};
    render_sheet sheet = {tiles, SHEET_SLOTS, RENDER_ASCII_COUNT, {{0}}};
    for (uint32_t i = 0; i < RENDER_TILE_MAX_SPAN; ++i) {
        uint32_t span = i + 1, width = span * w, slot = RENDER_ASCII_COUNT + i;
        font_bytes art = s->marker_r8[i];
        sheet.marker[i] = (render_image_id){slot, 1};
        tiles[slot] = (render_tile_view){sheet.marker[i], art.data, art.len, width,
            width, h, span, {0, 0, width, h}};
    }
    render_rc rc = render_bind(renderer, b, &sheet, need);
    if (rc != RENDER_OK) return rc;

    app_paint_cancel(p);
    p->binding = *b;
    p->font = font;
    p->renderer = renderer;
    p->staged = true;
    /* A new renderer epoch starts with an empty runtime atlas. Queue
     * resident images during binding so even an input-bearing first frame
     * can deliver them. The renderer deduplicates already delivered slots. */
    for (uint32_t i = 0; i < b->runtime.count; ++i)
        render_image_changed(renderer, b->font, b->runtime.first + i);
    for (uint32_t i = 0; i < RENDER_ASCII_COUNT; ++i) {
        render_image_id id;
        p->ascii[i] = blank(0, 0);
        if (font_async_identity(font, v, i, &id)) {
            p->ascii[i].glyph_index = id.version;
            p->ascii[i].atlas_slot = id.slot;
        }
    }
    return RENDER_OK;
}

/* Unicode 15.1 Emoji_Presentation, merged from vendor/ucd/emoji-data.txt.
 * L1 independently supplies the span, including wide default-text symbols. */
static bool default_emoji(uint32_t cp)
{
    static const uint32_t ranges[][2] = {
        {0x231a, 0x231b}, {0x23e9, 0x23ec}, {0x23f0, 0x23f0},
        {0x23f3, 0x23f3}, {0x25fd, 0x25fe}, {0x2614, 0x2615},
        {0x2648, 0x2653}, {0x267f, 0x267f}, {0x2693, 0x2693},
        {0x26a1, 0x26a1}, {0x26aa, 0x26ab}, {0x26bd, 0x26be},
        {0x26c4, 0x26c5}, {0x26ce, 0x26ce}, {0x26d4, 0x26d4},
        {0x26ea, 0x26ea}, {0x26f2, 0x26f3}, {0x26f5, 0x26f5},
        {0x26fa, 0x26fa}, {0x26fd, 0x26fd}, {0x2705, 0x2705},
        {0x270a, 0x270b}, {0x2728, 0x2728}, {0x274c, 0x274c},
        {0x274e, 0x274e}, {0x2753, 0x2755}, {0x2757, 0x2757},
        {0x2795, 0x2797}, {0x27b0, 0x27b0}, {0x27bf, 0x27bf},
        {0x2b1b, 0x2b1c}, {0x2b50, 0x2b50}, {0x2b55, 0x2b55},
        {0x1f004, 0x1f004}, {0x1f0cf, 0x1f0cf}, {0x1f18e, 0x1f18e},
        {0x1f191, 0x1f19a}, {0x1f1e6, 0x1f1ff}, {0x1f201, 0x1f201},
        {0x1f21a, 0x1f21a}, {0x1f22f, 0x1f22f}, {0x1f232, 0x1f236},
        {0x1f238, 0x1f23a}, {0x1f250, 0x1f251}, {0x1f300, 0x1f320},
        {0x1f32d, 0x1f335}, {0x1f337, 0x1f37c}, {0x1f37e, 0x1f393},
        {0x1f3a0, 0x1f3ca}, {0x1f3cf, 0x1f3d3}, {0x1f3e0, 0x1f3f0},
        {0x1f3f4, 0x1f3f4}, {0x1f3f8, 0x1f43e}, {0x1f440, 0x1f440},
        {0x1f442, 0x1f4fc}, {0x1f4ff, 0x1f53d}, {0x1f54b, 0x1f54e},
        {0x1f550, 0x1f567}, {0x1f57a, 0x1f57a}, {0x1f595, 0x1f596},
        {0x1f5a4, 0x1f5a4}, {0x1f5fb, 0x1f64f}, {0x1f680, 0x1f6c5},
        {0x1f6cc, 0x1f6cc}, {0x1f6d0, 0x1f6d2}, {0x1f6d5, 0x1f6d7},
        {0x1f6dc, 0x1f6df}, {0x1f6eb, 0x1f6ec}, {0x1f6f4, 0x1f6fc},
        {0x1f7e0, 0x1f7eb}, {0x1f7f0, 0x1f7f0}, {0x1f90c, 0x1f93a},
        {0x1f93c, 0x1f945}, {0x1f947, 0x1f9ff}, {0x1fa70, 0x1fa7c},
        {0x1fa80, 0x1fa88}, {0x1fa90, 0x1fabd}, {0x1fabf, 0x1fac5},
        {0x1face, 0x1fadb}, {0x1fae0, 0x1fae8}, {0x1faf0, 0x1faf8},
    };
    size_t lo = 0, hi = sizeof ranges / sizeof *ranges;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < ranges[mid][0]) hi = mid;
        else if (cp > ranges[mid][1]) lo = mid + 1;
        else return true;
    }
    return false;
}

static font_presentation presentation(const uint8_t *bytes, size_t n, uint32_t span)
{
    if (span != 2 || n > FONT_KEY_MAX_BYTES) return FONT_TEXT;
    bool base = false, pict = false, joined = false, zwj = false, emoji = false;
    for (size_t i = 0; i < n;) {
        utf8_step u = utf8_decode(bytes + i, n - i);
        if (u.cp == 0xfe0e) return FONT_TEXT;
        if (!base) {
            utf8_cseg seg = {0};
            int width;
            size_t used;
            (void)utf8_cluster_step(&seg, bytes + i, u.len, u.len, true, &used, &width);
            if (width) {
                base = true;
                pict = utf8_emoji_class(u.cp) == UTF8_EMOJI_PICT;
                emoji = default_emoji(u.cp);
            }
        } else {
            if (pict && (u.cp == 0xfe0f || (zwj && utf8_emoji_class(u.cp) == UTF8_EMOJI_PICT)))
                joined = true;
            if (u.cp == 0x20e3) joined = true;
        }
        zwj = u.cp == 0x200d;
        i += u.len;
    }
    return emoji || joined ? FONT_EMOJI : FONT_TEXT;
}

static void glyph(void *ctx, const uint8_t *bytes, size_t n, uint32_t span, render_cell *c)
{
    app_paint *p = ctx;
    font_key key = {{bytes, n}, span, presentation(bytes, n, span)};
    font_async_rc rc = font_async_lookup(p->font, version(p->binding.font), key, c);
    p->pressure |= rc == FONT_ASYNC_PRESSURE;
}

/* tabs_strip can draw the modified bullet before the title and erase a
 * clipped title cell for ellipsis. Resolve only its surviving cells, in order. */
static void tab_token(void *ctx, const uint8_t *bytes, size_t n, uint32_t span, render_cell *c)
{
    app_paint *p = ctx;
    /* At most one painted cluster per strip cell plus one replacement
     * ellipsis per tab. Two entries per column cover both calls. */
    ASSERT(p->tab_glyph_count < 2 * p->binding.cols);
    tab_glyph *key = &p->tab_glyphs[p->tab_glyph_count++];
    key->len = n;
    if (n <= sizeof key->bytes) memcpy(key->bytes, bytes, n);
    c->glyph_index = p->tab_glyph_count;
    c->atlas_slot = span;
}

static void draw_tabs(app_paint *p, picture *pic)
{
    const tabs *t = p->frame.tabs;
    uint32_t cols = p->binding.cols;
    p->tab_glyph_count = 0;
    if (t) {
        tabs_paint paint = {p, tab_token, colors.chrome, colors.bg, colors.active_tab, colors.bg};
        tabs_strip(t, &paint, pic->tabs, cols);
    }
    for (uint32_t x = 0; x < cols; ++x) {
        render_cell *c = &pic->tabs[x];
        const tabs_tab *tab = t ? tabs_at(t, tabs_hit(t, cols, x)) : NULL;
        pic->tab_owners[x] = tab ? tab->owner : 0;
        if (!t) *c = blank(colors.chrome, colors.bg);
        if (c->glyph_index) {
            const tab_glyph *key = &p->tab_glyphs[c->glyph_index - 1];
            uint32_t span = c->atlas_slot;
            c->glyph_index = 0;
            c->atlas_slot = RENDER_NO_SLOT;
            glyph(p, key->bytes, key->len, span, c);
        }
    }
}

static layout_geometry geometry(const render_binding *b, const app_paint_frame *f)
{
    uint32_t gutter = f->gutter_cols ? min32(b->cols, f->gutter_cols + 4) : 0;
    uint32_t text = b->cols - gutter;
    return (layout_geometry){.cols = b->cols, .wrap_cols = f->intent.origin.wrap ? text : 0,
        .gutter_cols = f->gutter_cols, .tab_cols = f->tab_cols, .cell_px = b->cell_width,
        .row_px = b->cell_height, .width_px = b->cols * b->cell_width,
        .height_px = (b->rows - CHROME_ROWS) * b->cell_height, .margin_rows = f->margin_rows};
}

static layout_result begin_layout(app_paint *p, const app_paint_frame *f, bool resume)
{
    const picture *old = &p->pictures[p->front];
    layout_geometry geo = geometry(&p->binding, f);
    layout_input in = {.intent = f->intent, .source = f->source, .geometry = geo,
        .paint = {p, p->decoration, p->ascii, NULL, glyph},
        .update = LAYOUT_BIND, .change = f->change};
    viewport_key key = in.intent.key, old_key = old->view.key;
    uint64_t ink = font_async_paint_serial(p->font, version(p->binding.font));
    bool same = old->view.serial && key.buffer == old_key.buffer && key.text == old_key.text;
    if (resume) {
        in = p->input;
        in.source = f->source;
        in.update = LAYOUT_RELABEL;
    } else {
        if (same && key.geometry == old_key.geometry && in.intent.serial == old->answer.intent_serial) {
            in.intent.action = VIEWPORT_RESTORE;
            in.intent.origin.top = old->answer.top;
            in.intent.selection = old->answer.selection;
        }
        if (old->view.serial && key.buffer == old_key.buffer) {
            if (key.geometry != old_key.geometry) {
                in.update = LAYOUT_REFLOW;
                if (geo.wrap_cols != old->geometry.wrap_cols || geo.width_px != old->geometry.width_px)
                    in.intent.selection.preferred_col = UINT64_MAX;
            } else if (same) {
                in.update = f->source.rank_serial > p->shown_rank ? LAYOUT_RELABEL : LAYOUT_DECORATE;
            } else if (f->change.revision && f->previous_text == old_key.text) {
                in.update = LAYOUT_EDIT;
            }
        }
        if (!p->decoration || p->ink != ink || p->staged || p->pressure || p->shown_pressure) {
            if (p->decoration == UINT64_MAX || !ink) return LAYOUT_STALE;
            in.paint.serial = p->decoration + 1;
        }
    }
    /* RELABEL against pending work is a rank update for that request.
     * A fresh relabel must target the displayed view. Ready candidates
     * have left layout's resume phases and can be superseded directly. */
    if (!resume && in.update == LAYOUT_RELABEL && p->phase == PAINT_LAYOUT)
        layout_cancel(p->layout);
    layout_result rc = layout_begin(p->layout, &in);
    if (rc != LAYOUT_READY) return rc;
    if (resume) {
        p->input.source = in.source;
    } else {
        p->input = in;
        p->ink = ink;
        p->decoration = in.paint.serial;
        p->pressure = false;
    }
    app_paint_frame frame = *f;
    piece_snapshot_retain(frame.source.snapshot);
    forget_request(p);
    p->frame = frame;
    p->pressure_retry = p->shown_pressure && !p->first && same_key(key, old_key) &&
        frame.intent.serial == old->answer.intent_serial && frame.source.rank_serial == p->shown_rank &&
        p->ink == p->shown_ink && !p->staged;
    p->phase = PAINT_LAYOUT;
    picture *pic = candidate(p);
    pic->binding = p->binding;
    pic->geometry = geo;
    draw_tabs(p, pic);
    return LAYOUT_READY;
}

layout_result app_paint_begin(app_paint *p, const app_paint_frame *f)
{
    if (!p || !p->renderer || !f || !f->source.snapshot || !f->intent.key.buffer ||
        f->intent.key.geometry != p->binding.geometry || !f->intent.serial || !f->tab_cols ||
        f->gutter_cols > UINT32_MAX - 4 || (f->input_first == 0) != (f->input_last == 0) ||
        f->input_first > f->input_last)
        return LAYOUT_STALE;
    if (f->input_first && (!p->first || f->input_first < p->first)) p->first = f->input_first;
    if (f->input_last > p->last) p->last = f->input_last;
    bool resume = p->phase == PAINT_LAYOUT && same_key(p->input.intent.key, f->intent.key) &&
        p->input.intent.serial == f->intent.serial && f->source.rank_serial > p->input.source.rank_serial;
    layout_result rc = begin_layout(p, f, resume);
    if (rc != LAYOUT_READY) app_paint_cancel(p);
    return rc;
}

static uint8_t *number(uint8_t *out, uint64_t n)
{
    uint8_t digits[20]; /* ceil(log10(2^64)) */
    size_t i = sizeof digits;
    do {
        digits[--i] = (uint8_t)('0' + n % 10);
        n /= 10;
    } while (n);
    size_t len = sizeof digits - i;
    memcpy(out, digits + i, len);
    return out + len;
}

static void status_text(app_paint *p, render_cell *out, uint32_t cols,
                        const uint8_t *bytes, size_t n, uint32_t fg)
{
    static const uint8_t replacement[] = "\xef\xbf\xbd";
    for (uint32_t x = 0; n && x < cols;) {
        utf8_cseg seg = {0};
        size_t used;
        int span;
        (void)utf8_cluster_step(&seg, bytes, n, n, true, &used, &span);
        if ((uint32_t)span > cols - x) break;
        if (span) {
            utf8_step u = utf8_decode(bytes, used);
            bool unsafe = !u.valid || u.cp < 0x20 || (u.cp >= 0x7f && u.cp < 0xa0);
            out[x].fg = fg;
            glyph(p, unsafe ? replacement : bytes, unsafe ? sizeof replacement - 1 : used,
                  (uint32_t)span, &out[x]);
            if (span == 2) {
                out[x].attrs = RENDER_ATTR_WIDE_LEFT;
                out[x + 1].attrs = RENDER_ATTR_WIDE_RIGHT;
                out[x + 1].fg = fg;
            }
            x += (uint32_t)span;
        }
        bytes += used;
        n -= used;
    }
}

static uint32_t gutter_width(const picture *pic)
{
    uint32_t digits = pic->geometry.gutter_cols;
    return digits ? min32(pic->binding.cols, digits + 4) : 0;
}

/* Read the caret's logical position without walking the backing text.
 * Hit parts recover the column of the whole cluster through either clip,
 * and the certified end column also covers CRLF and trailing wrap affinity. */
static void status_location(const picture *pic, uint64_t *line, uint64_t *column)
{
    uint64_t caret = pic->answer.selection.caret;
    bool trailing = pic->answer.top.visual_end;
    layout_row row;
    for (uint32_t y = 0; layout_row_at(&pic->view, y, &row); ++y) {
        viewport_row_cert c = row.cert;
        if (caret < c.byte || caret > c.next ||
            (caret == c.next && !(trailing && caret == c.end)) ||
            (caret == c.byte && trailing && (c.continuation || c.approximate)))
            continue;
        if (!c.has_exact_line) return;
        *line = c.exact_line + 1;
        if (c.approximate) return; /* columns are relative to the synthetic line start */
        if (caret == c.byte) {
            *column = c.col + 1;
            return;
        }
        if (caret >= c.end && c.end_column != UINT64_MAX) {
            *column = c.end_column + 1;
            return;
        }
        bool wrap = pic->geometry.wrap_cols != 0;
        uint64_t origin = wrap ? c.col : pic->answer.top.hscroll_cols;
        uint64_t left = (uint64_t)gutter_width(pic) + c.indent;
        for (uint64_t x = left; x < pic->view.cols; ++x) {
            layout_hit h = row.hits[x];
            uint64_t screen = origin + (x - left);
            if (h.kind == LAYOUT_TEXT && h.lo <= caret - c.byte && caret - c.byte < h.hi) {
                *column = screen - h.part + 1;
                return;
            }
            /* A zero-width cluster has no hit. A wrap-end cursor at the
             * edge can be clamped and cannot prove an unseen column. */
            uint16_t attrs = row.cells[x].attrs;
            if ((attrs & RENDER_ATTR_CURSOR) && !(attrs & RENDER_ATTR_WIDE_RIGHT) &&
                (!wrap || x + 1 < pic->view.cols))
                *column = screen + 1;
        }
        return;
    }
}

static void draw_status(app_paint *p, picture *pic)
{
    const app_paint_status *s = &p->frame.status;
    const tabs *t = p->frame.tabs;
    const tabs_tab *tab = t ? tabs_at(t, tabs_find(t, pic->view.key.buffer)) : NULL;
    static const uint8_t untitled[] = "[untitled]", unknown[] = "Line/column unknown";
    const uint8_t *title = tab && tab->title_len ? tab->title : untitled;
    size_t title_len = tab && tab->title_len ? tab->title_len : sizeof untitled - 1;

    uint8_t place[2u * 20u + 4u + sizeof "Ln , Col " - 1 + 2 * 20]; /* four uint64_t decimal fields */
    const uint8_t *position = unknown;
    size_t position_len = sizeof unknown - 1;
    uint64_t line = 0, column = 0;
    if (s->line && s->column && s->caret == pic->answer.selection.caret) {
        line = s->line;
        column = s->column;
    } else {
        status_location(pic, &line, &column);
    }
    if (line) {
        memcpy(place, "Ln ", sizeof "Ln " - 1);
        uint8_t *end = number(place + sizeof "Ln " - 1, line);
        memcpy(end, ", Col ", sizeof ", Col " - 1);
        end += sizeof ", Col " - 1;
        if (column) end = number(end, column);
        else *end++ = '?';
        position = place;
        position_len = (size_t)(end - place);
    }
    pic->page = s->page;
    if (s->page) position_len = 0;
    if (s->which) {
        uint8_t line_at[sizeof place];
        size_t n = strlen(s->which), gap = position_len ? 2u : 0u;
        ASSERT(n + gap + position_len <= sizeof place);
        memcpy(line_at, position, position_len);
        memcpy(place, s->which, n);
        memcpy(place + n, "  ", gap);
        memcpy(place + n + gap, line_at, position_len);
        position = place;
        position_len += n + gap;
    }

    const char *notice = "";
    uint32_t fg = colors.warning;
    switch (s->notice) {
    case APP_PAINT_NOTICE_NONE: break;
    case APP_PAINT_SAVE_FAILED: notice = "Save failed"; fg = colors.error; break;
    case APP_PAINT_DISK_CHANGED: notice = "File changed on disk"; break;
    case APP_PAINT_SAVED_IN_PLACE: notice = "Saved in place without crash safety"; break;
    }
    if (s->message) notice = s->message;

    uint32_t cols = pic->binding.cols;
    for (uint32_t x = 0; x < cols; ++x) pic->status[x] = blank(colors.chrome, colors.status);
    /* Keep a name cell and, when needed, its modified mark. Give each
     * following field a separating cell and fit their text independently. */
    uint32_t mark = s->modified && cols > 1, room = cols - 1 - mark;
    uint32_t most = room > 3 ? room - 3 : 0;
    pic->whole_message = !s->message || strlen(notice) <= most;
    if (!pic->whole_message && s->narrow) notice = s->narrow;
    uint32_t n_notice = min32((uint32_t)strlen(notice), most);
    room -= n_notice ? n_notice + 1 : 0;
    uint32_t n_pos = room > 1 ? min32((uint32_t)position_len, room - 1) : 0;
    uint32_t notice_at = cols - n_notice;
    uint32_t place_at = notice_at - (n_notice != 0) - n_pos;
    uint32_t mark_at = place_at - (n_pos != 0) - mark;
    status_text(p, pic->status, mark_at, title, title_len, colors.fg);
    if (mark) status_text(p, pic->status + mark_at, 1, (const uint8_t *)"*", 1, colors.chrome);
    status_text(p, pic->status + place_at, n_pos, position, position_len, colors.chrome);
    status_text(p, pic->status + notice_at, n_notice, (const uint8_t *)notice, strlen(notice), fg);
}

static void style_row(render_cell *out, const render_cell *src, uint32_t cols, uint32_t gutter, bool caret)
{
    for (uint32_t x = 0; x < cols; ++x) {
        render_cell c = src ? src[x] : blank(0, 0);
        c.fg = x < gutter ? colors.gutter : colors.fg;
        c.bg = colors.bg;
        if (c.attrs & RENDER_ATTR_INVERSE) {
            uint32_t fg = c.fg;
            c.fg = c.bg;
            c.bg = fg;
            c.attrs &= (uint16_t)~RENDER_ATTR_INVERSE;  /* the presenter would swap them again */
        }
        if (c.attrs & RENDER_ATTR_SELECTION) {
            c.fg = colors.select_fg;
            c.bg = colors.select_bg;
        }
        if (!caret) c.attrs &= (uint16_t)~RENDER_ATTR_CURSOR;
        if (c.attrs & RENDER_ATTR_CURSOR) {
            c.fg = colors.caret_fg;
            c.bg = colors.caret_bg;
        }
        out[x] = c;
    }
}

static bool compose_row(app_paint *p, const picture *pic, const picture *old, uint32_t row, bool full)
{
    const render_cell *cells = NULL, *before = NULL;
    uint32_t cols = pic->binding.cols;
    size_t bytes = cols * sizeof *cells;
    if (row == TAB_ROW) return full || memcmp(pic->tabs, old->tabs, bytes);
    if (row == pic->binding.rows - 1) return full || memcmp(pic->status, old->status, bytes);
    layout_row r;
    if (text_row(pic, row, &r)) cells = r.cells;
    if (!full && text_row(old, row, &r)) before = r.cells;
    uint32_t gutter = gutter_width(pic);
    if (!full && gutter == gutter_width(old) &&
        (cells == before || (cells && before && !memcmp(cells, before, bytes))))
        return false;
    style_row(p->rows + (size_t)row * p->limits.cols, cells, cols, gutter, !pic->page);
    return true;
}

static void prepare(app_paint *p, const picture *pic)
{
    const picture *old = &p->pictures[p->front];
    render_counters counters;
    render_stats(p->renderer, &counters);
    const render_binding *b = &pic->binding;
    bool full = p->staged || !old->view.serial || !same_frame(p->accepted, counters.accepted) ||
        old->view.key.buffer != pic->view.key.buffer || old->view.key.geometry != pic->view.key.geometry ||
        (old->view.key.text != pic->view.key.text && p->input.update != LAYOUT_EDIT);
    render_scroll scroll = {.overscan_row = RENDER_NO_ROW};
    if (b->rows > CHROME_ROWS) {
        scroll = (render_scroll){.clip = {0, b->cell_height, pic->view.frame.width_px,
                                          pic->view.frame.height_px},
            .first_source_row = TEXT_ROW, .source_rows = b->rows - CHROME_ROWS,
            .overscan_row = b->rows, .origin_y_q8 = pic->view.frame.origin_y_q8};
    }
    p->offer = (render_offer){.stamp = {.surface = b->surface, .geometry = b->geometry,
        .font = b->font, .buffer = pic->view.key.buffer, .text = pic->view.key.text,
        .layout_owner = (uint64_t)(uintptr_t)pic->view.owner, .layout_serial = pic->view.serial,
        .layout_top = pic->answer.top.byte, .paint = p->ink,
        .composition = counters.stamp.composition == UINT64_MAX ? 0 : counters.stamp.composition + 1,
        .base = counters.accepted, .input_first = p->first, .input_last = p->last},
        .mode = full ? RENDER_FULL : RENDER_PATCH, .cols = b->cols, .rows = b->rows,
        .background = colors.bg, .tile_descriptors = b->runtime.count ? p->limits.tile_descriptors : 0,
        .tile_bytes = b->runtime.count ? p->limits.tile_bytes : 0,
        .region = full ? RENDER_REMOVE : RENDER_KEEP, .scroll = scroll};
    for (uint32_t row = 0; row < b->rows; ++row) {
        if (!compose_row(p, pic, old, row, full)) continue;
        size_t n = p->offer.run_count;
        if (n && row == p->runs[n - 1].first_row + p->runs[n - 1].row_count)
            ++p->runs[n - 1].row_count;
        else
            p->runs[p->offer.run_count++] = (render_strip){row, 1};
    }
    p->offer.overscan_dirty = compose_row(p, pic, old, b->rows, full);
}

static render_stamp current(void *ctx)
{
    app_paint *p = ctx;
    render_stamp stamp = p->offer.stamp;
    stamp.paint = font_async_paint_serial(p->font, version(stamp.font));
    return stamp;
}

static render_rc get_run(void *ctx, size_t i, render_strip *out)
{
    app_paint *p = ctx;
    *out = p->runs[i];
    return RENDER_OK;
}

static render_rc get_row(void *ctx, uint32_t row, render_cell_span *out)
{
    app_paint *p = ctx;
    const picture *pic = candidate(p);
    const render_cell *cells = row == TAB_ROW ? pic->tabs : row == pic->binding.rows - 1
        ? pic->status : p->rows + (size_t)row * p->limits.cols;
    *out = (render_cell_span){cells, pic->binding.cols};
    return RENDER_OK;
}

static render_rc get_region(void *ctx, render_region_view *out)
{
    const app_paint *p = ctx;
    *out = (render_region_view){.mode = p->offer.region};
    return RENDER_OK;
}

static render_image_state get_identity(void *ctx, uint32_t slot, render_image_id *id)
{
    const app_paint *p = ctx;
    return app_paint_identity(ctx, p->binding.font, slot, id);
}

static render_rc get_tile(void *ctx, render_image_id id, render_tile_view *out)
{
    const app_paint *p = ctx;
    return font_async_tile(p->font, version(p->binding.font), id, out) == FONT_ASYNC_OK
        ? RENDER_OK : RENDER_STALE;
}

/* Between the acceptance of next and its presentation in layout, where the
 * rows of both can be read. */
static void keep_past(app_paint *p, const picture *next)
{
    p->past = p->pictures[p->front];
    p->past_rows = 0;
    if (!p->past.view.serial) return;
    layout_row old, new;
    for (uint32_t y = 0; layout_row_at(&p->past.view, y, &old); ++y) {
        if (!layout_row_at(&next->view, y, &new) || new.hits != old.hits) {
            layout_hit *copy = p->past_hits + (size_t)y * p->limits.cols;
            memcpy(copy, old.hits, p->past.view.cols * sizeof *copy);
            old.hits = copy;
        }
        p->past_row[p->past_rows++] = old;
    }
}

layout_result app_paint_layout(app_paint *p, size_t credit, viewport_answer *answer)
{
    if (!p) return LAYOUT_STALE;
    picture *pic = candidate(p);
    layout_result rc;
    switch (p->phase) {
    case PAINT_IDLE:
        return LAYOUT_STALE;
    case PAINT_RESTART:
        rc = begin_layout(p, &p->frame, false);
        if (rc != LAYOUT_READY) {
            app_paint_cancel(p);
            return rc;
        }
        /* fall through */
    case PAINT_LAYOUT:
        rc = layout_step(p->layout, credit, &pic->answer, &pic->view);
        if (rc != LAYOUT_READY) {
            if (rc != LAYOUT_MORE && rc != LAYOUT_WAIT) forget_request(p);
            return rc;
        }
        draw_status(p, pic);
        p->phase = PAINT_SUBMIT;
        break;
    case PAINT_SUBMIT:
        break;
    }
    *answer = pic->answer;
    return LAYOUT_READY;
}

app_paint_result app_paint_step(app_paint *p, size_t credit)
{
    app_paint_result r = {0};
    viewport_answer answer;
    r.layout = app_paint_layout(p, credit, &answer);
    if (r.layout != LAYOUT_READY) return r;
    picture *pic = candidate(p);
    prepare(p, pic);
    render_source source = {p, current, get_run, get_row, get_region, get_identity, get_tile};
    r.render = render_submit(p->renderer, &p->offer, &source, &r.frame, &r.need);
    if (r.render != RENDER_OK) {
        if (r.render == RENDER_STALE && current(p).paint != p->ink) p->phase = PAINT_RESTART;
        return r;
    }

    p->accepted = r.frame;
    p->first = p->last = 0;
    p->staged = false;
    font_async_activate(p->font, version(pic->binding.font));
    keep_past(p, pic);
    if (layout_present(p->layout, &pic->view)) {
        p->front = 1 - p->front;
        p->shown_rank = p->frame.source.rank_serial;
        p->shown_ink = p->ink;
        p->shown_pressure = p->pressure;
        r.answer = pic->answer;
        r.whole_message = pic->whole_message;
        r.retry_pressure = p->pressure && !p->pressure_retry;
    } else {
        /* A mapped backing may fault between submit and the signed commit. */
        p->pictures[p->front].view.serial = p->past.view.serial = 0;
        layout_cancel(p->layout);
        r.layout = LAYOUT_CONFLICT;
    }
    forget_request(p);
    return r;
}

bool app_paint_step_all(app_paint *const *painters, size_t count, size_t credit, app_paint_result *results)
{
    bool more = false;
    for (size_t i = 0; i < count; ++i) {
        results[i] = app_paint_step(painters[i], credit);
        more |= results[i].layout == LAYOUT_MORE || (results[i].layout == LAYOUT_READY &&
            (results[i].render == RENDER_MORE || (results[i].render == RENDER_STALE &&
                                                  painters[i]->phase == PAINT_RESTART)));
    }
    return more;
}

/* layout_hit_at for a picture layout no longer has. */
static void past_point(const picture *pic, const layout_row *r, layout_hit h, int64_t x, app_paint_hit *hit)
{
    int64_t cell = (int64_t)pic->binding.cell_width * RENDER_Q8_ONE;
    hit->byte = h.lo;
    if (h.kind == LAYOUT_TEXT) {
        uint32_t mid = h.width / 2;
        bool after = h.part > mid || (h.part == mid && (!(h.width % 2) || x % cell >= cell / 2));
        hit->byte = r->cert.byte + (after ? h.hi : h.lo);
    }
    hit->trailing = hit->byte == r->cert.end && hit->byte == r->cert.next;
}

static bool front_is_shown(const app_paint *p)
{
    render_counters c;
    render_stats(p->renderer, &c);
    return c.presentation == RENDER_PRESENTED || !same_frame(c.accepted, p->accepted);
}

app_paint_hit app_paint_hit_at(const app_paint *p, int64_t x, int64_t y)
{
    app_paint_hit hit = {0};
    if (!p || x < 0 || y < 0) return hit;
    const picture *pic = &p->pictures[p->front];
    if (!pic->view.serial) return hit;
    bool past = p->past.view.serial && !front_is_shown(p);
    const uint64_t *tab_owners = pic->tab_owners;
    if (past) pic = &p->past;
    uint32_t cols = pic->binding.cols;
    uint64_t col = (uint64_t)x / ((uint64_t)pic->binding.cell_width * RENDER_Q8_ONE);
    int64_t row_q8 = (int64_t)pic->binding.cell_height * RENDER_Q8_ONE;
    if (col >= cols) return hit;
    if (y < row_q8) {
        uint64_t tab = tab_owners[col];
        if (tab) return (app_paint_hit){.kind = APP_PAINT_TAB, .key = pic->view.key, .tab = tab};
        return hit;
    }
    y -= row_q8;
    uint32_t row, within;
    if (!viewport_pixel_row(&pic->view.frame, y, &row, &within)) return hit;
    layout_row r;
    if (past) {
        if (row >= p->past_rows) return hit;
        r = p->past_row[row];
    } else if (!layout_row_at(&pic->view, row, &r)) return hit;
    layout_hit h = r.hits[col];
    if (h.kind == LAYOUT_GUTTER)
        return (app_paint_hit){.kind = APP_PAINT_GUTTER, .key = pic->view.key,
            .byte = h.lo, .lo = h.lo, .hi = h.lo, .top = pic->answer.top};
    if (past) past_point(pic, &r, h, x, &hit);
    else if (!layout_hit_at(&pic->view, pic->view.key, x, y, &hit.byte, &hit.trailing))
        return (app_paint_hit){0};
    hit.top = pic->answer.top;
    hit.kind = APP_PAINT_TEXT;
    hit.key = pic->view.key;
    hit.lo = h.kind == LAYOUT_TEXT ? r.cert.byte + h.lo : hit.byte;
    hit.hi = h.kind == LAYOUT_TEXT ? r.cert.byte + h.hi : hit.byte;
    return hit;
}
