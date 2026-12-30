#include "layout/private.h"

static bool same_marks(const layout *l, const picture *p, viewport_row_cert r)
{
    viewport_selection a = l->answer.selection, b = p->answer.selection;
    bool here = owns(r, a.caret, l->answer.top.visual_end);
    bool there = owns(r, b.caret, p->answer.top.visual_end);
    if (here != there || (here && a.caret != b.caret))
        return false;
    uint64_t a_lo = minimum(a.caret, a.mark), a_hi = a.caret > a.mark ? a.caret : a.mark;
    uint64_t b_lo = minimum(b.caret, b.mark), b_hi = b.caret > b.mark ? b.caret : b.mark;
    if (a_lo < r.byte)
        a_lo = r.byte;
    if (b_lo < r.byte)
        b_lo = r.byte;
    a_hi = minimum(a_hi, r.end);
    b_hi = minimum(b_hi, r.end);
    return (a_lo >= a_hi && b_lo >= b_hi) || (a_lo == b_lo && a_hi == b_hi);
}

static bool in_slot(const picture *p, uint32_t i, uint32_t slot)
{
    return i < p->real && p->directory[i].slot == slot;
}

/* Two pictures can hold two of a row's slots, so one is free. */
static uint32_t writable_slot(const layout *l, uint32_t i)
{
    uint32_t slot = i;
    while (in_slot(&l->pictures[l->active], i, slot) || in_slot(past(l), i, slot))
        slot += l->limits.rows;
    return slot;
}

static render_cell blank_cell(void)
{
    return (render_cell){.atlas_slot = RENDER_NO_SLOT};
}

static void template_ink(render_cell *cell, const render_cell *sheet, uint8_t ascii)
{
    if (sheet) {
        cell->glyph_index = sheet[ascii - 0x20].glyph_index;
        cell->atlas_slot = sheet[ascii - 0x20].atlas_slot;
    }
}

static void store_cell(layout *l, uint32_t slot, uint32_t x, render_cell cell, layout_hit hit)
{
    size_t off = (size_t)slot * l->limits.cols + x;
    l->cells[off] = cell;
    l->hits[off] = hit;
    METER(l, cells, 1);
}

static render_cell gutter_cell(const layout *l, viewport_row_cert r, uint32_t x)
{
    render_cell cell = blank_cell();
    if (r.has_exact_line && !r.approximate && !r.continuation &&
        l->gutter >= 4 && x >= 2 && x < l->gutter - 2) {
        uint64_t n = r.exact_line + 1;
        for (uint32_t j = l->gutter - 3; j > x && n; --j)
            n /= 10;
        if (n)
            template_ink(&cell, l->input.paint.ascii, (uint8_t)('0' + n % 10));
    }
    return cell;
}

static void clear_cell(layout *l, uint32_t slot, viewport_row_cert r, uint32_t x)
{
    render_cell cell = blank_cell();
    layout_hit hit;
    if (x < l->gutter) {
        cell = gutter_cell(l, r, x);
        hit = (layout_hit){.lo = r.approximate || r.continuation ? UINT64_MAX : r.line_start,
                           .kind = LAYOUT_GUTTER};
    } else if (x >= l->gutter + l->columns) {
        hit = (layout_hit){.lo = UINT64_MAX, .kind = LAYOUT_GUTTER};
    } else if (x - l->gutter < r.indent) {
        hit = (layout_hit){.lo = r.byte, .kind = LAYOUT_INDENT};
    } else {
        hit = (layout_hit){.lo = r.end, .kind = LAYOUT_EOL};
    }
    if (x == l->cursor_cell)
        cell.attrs |= RENDER_ATTR_CURSOR;
    store_cell(l, slot, x, cell, hit);
}

static uint32_t first_visible(const display_line *d, uint32_t from, uint64_t origin)
{
    uint32_t hi = d->count;
    while (from < hi) {
        uint32_t mid = from + (hi - from) / 2;
        if (d->units[mid + 1].col <= origin)
            from = mid + 1;
        else
            hi = mid;
    }
    return from;
}

static void start_paint(layout *l, const display_line *d, viewport_row_cert r)
{
    l->cell = 0;
    l->ink_ready = false;
    l->paint_origin = l->wrap ? r.col : l->answer.top.hscroll_cols;
    l->unit = first_visible(d, at_byte(d, r.byte), l->paint_origin);
    l->cursor_cell = UINT32_MAX;
    uint64_t caret = l->answer.selection.caret;
    if (owns(r, caret, l->answer.top.visual_end)) {
        uint64_t t = minimum(r.end, caret);
        if (t <= d->byte + d->units[d->count].byte) {
            uint64_t col = d->units[at_byte(d, t)].col;
            uint32_t width = l->wrap ? l->wrap : l->columns;
            if (col >= l->paint_origin) {
                uint64_t x = col - l->paint_origin + r.indent;
                if (l->wrap || x < width)
                    l->cursor_cell = l->gutter + (uint32_t)minimum(x, width - 1);
            }
        }
    }
    l->row_started = true;
}

static void cluster_ink(layout *l, const uint8_t *bytes, size_t n, uint64_t byte,
                        uint64_t limit, uint32_t width, bool clipped)
{
    layout_paint p = l->input.paint;
    if (byte >= l->style_end) {
        l->style = blank_cell();
        l->style_end = limit;
        if (p.style_run) {
            uint64_t next = p.style_run(p.ctx, byte, limit, &l->style);
            l->style_end = next > byte && next <= limit ? next : byte + 1;
        }
    }
    l->ink = blank_cell();
    l->ink.fg = l->style.fg & RENDER_RGB_MASK;
    l->ink.bg = l->style.bg & RENDER_RGB_MASK;
    l->ink.attrs = (uint16_t)(l->style.attrs & (RENDER_ATTR_BOLD | RENDER_ATTR_ITALIC |
                                              RENDER_ATTR_UNDERLINE | RENDER_ATTR_INVERSE));
    uint64_t a = l->answer.selection.caret, b = l->answer.selection.mark;
    if (a != b && byte < (a < b ? b : a) && (a < b ? a : b) < byte + n)
        l->ink.attrs |= RENDER_ATTR_SELECTION;
    uint8_t first = bytes[0];
    if (first == '	')
        return;
    if (n == 1 && first >= 0x20 && first < 0x7f)
        template_ink(&l->ink, p.ascii, first);
    else if (clipped || (n == 1 && first >= 0x80) || first < 0x20 || first == 0x7f) {
        template_ink(&l->ink, p.ascii, '?');
        if ((n == 1 && first >= 0x80) || first < 0x20 || first == 0x7f)
            l->ink.attrs |= RENDER_ATTR_INVERSE;
    }
    else if (p.glyph) {
        render_cell glyph = blank_cell();
        p.glyph(p.ctx, bytes, n, width, &glyph);
        l->ink.glyph_index = glyph.glyph_index;
        l->ink.atlas_slot = glyph.atlas_slot;
    }
}

static bool paint_row(layout *l, const display_line *d, row_plan r, uint32_t slot, size_t *credit)
{
    if (!l->row_started)
        start_paint(l, d, r.cert);
    while (*credit && l->cell < l->input.geometry.cols) {
        --*credit;
        clear_cell(l, slot, r.cert, l->cell++);
    }
    if (l->cell < l->input.geometry.cols)
        return false;
    uint64_t origin = l->paint_origin;
    uint32_t limit = l->wrap ? l->wrap : l->columns;
    uint64_t edge = origin + minimum(limit - r.cert.indent, UINT64_MAX - origin);
    const cluster *u = &d->units[l->unit];

    while (l->unit < d->count && d->byte + u->byte < r.draw && u->col < edge) {
        if (!*credit)
            return false;
        --*credit;
        if (!l->ink_ready) {
            if (l->input.paint.glyph && os_now_ns() >= l->deadline)
                return false;
            if (u[1].col == u->col || u[1].col <= origin) {
                ++l->unit;
                ++u;
                continue;
            }
            l->part = u->col < origin ? (uint32_t)(origin - u->col) : 0;
            l->part_end = (uint32_t)(minimum(u[1].col, edge) - u->col);
            uint32_t width = (uint32_t)(u[1].col - u->col);
            cluster_ink(l, d->bytes + u->byte, u[1].byte - u->byte, d->byte + u->byte,
                        d->end, width, l->part != 0 || l->part_end != width);
            l->ink_ready = true;
            continue;
        }
        uint32_t width = (uint32_t)(u[1].col - u->col);
        uint32_t x = l->gutter + (uint32_t)(u->col + l->part - origin + r.cert.indent);
        render_cell cell = l->ink;
        bool wide = width == 2 && l->part_end == 2 && l->part < 2 && d->bytes[u->byte] != '	' &&
                    u->col >= origin;
        if (x == l->cursor_cell ||
            (wide && l->part == 1 && x - 1 == l->cursor_cell) ||
            (wide && l->part == 0 && x + 1 == l->cursor_cell))
            cell.attrs |= RENDER_ATTR_CURSOR;
        if (wide) {
            cell.attrs |= l->part ? RENDER_ATTR_WIDE_RIGHT : RENDER_ATTR_WIDE_LEFT;
            if (l->part) {
                cell.atlas_slot = RENDER_NO_SLOT;
                cell.glyph_index = 0;
            }
        }
        layout_hit hit = {d->byte + u->byte - r.cert.byte, d->byte + u[1].byte - r.cert.byte,
                          l->part, width, LAYOUT_TEXT};
        store_cell(l, slot, x, cell, hit);
        if (++l->part == l->part_end) {
            ++l->unit;
            ++u;
            l->ink_ready = false;
        }
    }
    return true;
}

bool layout_emit_row(layout *l, picture *p, size_t *credit)
{
    const picture *old = &l->pictures[l->active];
    uint32_t i = l->fill;
    const row_slot *prior = i < old->real ? &old->directory[i] : NULL;
    row_plan r = l->reuse_rows
        ? (row_plan){.cert = prior->cert, .hi = prior->hi, .draw = prior->draw}
        : l->band[l->top + i];
    if (l->share_prefix) {
        uint64_t edit = l->input.change.off;
        l->share_prefix = prior && edit > prior->hi && prior->cert.byte == r.cert.byte &&
                          prior->cert.next == r.cert.next && same_marks(l, old, r.cert);
    }
    bool share = l->share_prefix ||
        (l->reuse_rows && old->paint == l->input.paint.serial && same_marks(l, old, r.cert));
    if (share)
        r.cert = prior->cert;
    r.cert.ordinal = i;
    r.cert.exact_line = l->rank;
    r.cert.has_exact_line = l->exact;
    uint32_t slot = writable_slot(l, i);
    if (share && l->gutter &&
        (prior->cert.has_exact_line != l->exact || prior->cert.exact_line != l->rank)) {
        size_t off = (size_t)prior->slot * l->limits.cols;
        while (*credit && l->cell < l->input.geometry.cols) {
            --*credit;
            uint32_t x = l->cell++;
            render_cell cell = x < l->gutter ? gutter_cell(l, r.cert, x) : l->cells[off + x];
            store_cell(l, slot, x, cell, l->hits[off + x]);
        }
        if (l->cell < l->input.geometry.cols)
            return false;
    } else if (share) {
        slot = prior->slot;
    } else {
        display_line *d = l->wrap
            ? layout_load_line(l, r.cert.line_start, true, r.cert.approximate, credit) : layout_load_clip(l, r);
        uint64_t origin = l->answer.top.hscroll_cols;
        uint64_t edge = origin + minimum(l->columns, UINT64_MAX - origin);
        if (!d || !layout_load_clusters(l, d, l->wrap ? UINT64_MAX : edge, 0, credit))
            return false;
        if (!l->wrap) {
            uint32_t n = d->count;
            /* A private column query may have read zero-width clusters
             * whose start is exactly at the canonical clip edge. */
            bool reached = d->full && (!n || d->units[n - 1].col < edge);
            r.cert.end_column = reached ? d->units[n].col : UINT64_MAX;
        }
        if (!paint_row(l, d, r, slot, credit))
            return false;
    }
    if (!*credit)
        return false;
    --*credit;
    l->rank += r.cert.newline;
    if (!share)
        METER(l, rows, 1);
    uint64_t hi = share ? prior->hi : r.hi;
    p->directory[i] = (row_slot){r.cert, hi, share ? prior->draw : r.draw, slot};
    l->row_started = false;
    l->cell = 0;
    ++l->fill;
    return true;
}
