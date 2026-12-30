#include "layout/private.h"

static row_plan plan_at(const layout *l, const display_line *d, uint32_t row)
{
    const cluster *u = d->units;
    uint32_t i = l->wrap ? d->starts[row].unit : 0;
    bool last = row + 1 == d->rows;
    uint32_t j = last ? d->count : d->starts[row + 1].unit;
    row_plan r = {
        .cert = {.byte = d->byte + u[i].byte, .end = last ? d->end : d->byte + u[j].byte,
                 .next = last ? d->next : d->byte + u[j].byte,
                 .line_start = d->byte, .col = u[i].col,
                 .end_column = d->full ? u[j].col : UINT64_MAX,
                 .indent = i ? d->indent : 0,
                 .newline = last && d->newline, .continuation = i != 0, .approximate = d->synthetic},
        .hi = d->hi, .next_synthetic = d->next_synthetic,
        .draw = l->wrap ? d->byte + u[d->starts[row].draw].byte : d->end
    };
    return r;
}

static void breaker(layout *l, uint32_t i, uint32_t right, uint32_t width)
{
    METER(l, probes, 1);
    display_line *d = l->table.line;
    cluster *u = d->units;
    uint32_t end = d->count, j = right, draw = right;
    if (j < end && u[j].col == u[i].col) {
        j++;
        draw = j;
    }
    if (j < end) {
        if (u[j].col - u[i].col >= width && u[j].blank && j >= d->leading)
            j = u[j].run_end;
        else if (u[j].last_break > i)
            draw = j = u[j].last_break;
    }
    l->entries[i].next = j ? j : 1; /* an empty line's one row ends past it */
    l->entries[i].draw = draw;
}

/* For every cluster a row could start at, find where that row would end. The
 * right edge only ever moves right, so this is linear. The first row has no
 * indent and is measured apart. Then follow the starts from the first. */
static bool plan_line(layout *l, display_line *d, size_t *credit)
{
    if (!d)
        return false;
    if (!l->wrap) {
        d->rows = 1;
        return true;
    }
    if (d->planned)
        return true;
    if (!layout_load_clusters(l, d, UINT64_MAX, 0, credit))
        return false;
    row_table *p = &l->table;
    if (p->line != d) {
        *p = (row_table){.line = d, .phase = TABLE_PREP, .index = d->count};
        d->indent = (uint32_t)minimum(d->units[d->leading].col, l->wrap > 2 ? l->wrap / 2 : 0);
    }
    cluster *u = d->units;
    while (*credit && !d->planned) {
        --*credit;
        switch (p->phase) {
        case TABLE_PREP:
            if (p->index) {
                uint32_t i = --p->index;
                u[i].run_end = u[i].blank && i + 1 < d->count && u[i + 1].blank
                    ? u[i + 1].run_end : i + 1;
            } else {
                p->index = 1;
                p->right = 1;
                p->phase = TABLE_FIT;
            }
            break;
        case TABLE_FIT:
            if (p->index >= d->count) {
                p->right = 0;
                p->phase = TABLE_FIRST;
                break;
            }
            if (p->right < p->index)
                p->right = p->index;
            if (p->right < d->count && u[p->right + 1].col - u[p->index].col <= l->wrap - d->indent)
                ++p->right;
            else {
                breaker(l, p->index, p->right, l->wrap - d->indent);
                ++p->index;
            }
            break;
        case TABLE_FIRST:
            if (p->right < d->count && u[p->right + 1].col <= l->wrap) {
                ++p->right;
                break;
            }
            breaker(l, 0, p->right, l->wrap);
            p->index = 0;
            p->phase = TABLE_STARTS;
            break;
        case TABLE_STARTS: {
            METER(l, plan_visits, 1);
            uint32_t i = p->index;
            d->starts[d->rows++] = (row_start){i, l->entries[i].draw};
            p->index = l->entries[i].next;
            d->planned = p->index >= d->count;
            break;
        }
        }
    }
    return d->planned;
}

/* The row of a planned line that holds byte. */
static uint32_t row_index(const layout *l, const display_line *d, uint64_t byte, bool trailing)
{
    if (!l->wrap)
        return 0;
    uint64_t at = byte - (trailing && byte > d->byte);
    uint32_t lo = 0, hi = d->rows;
    while (lo + 1 < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (d->byte + d->units[d->starts[mid].unit].byte <= at)
            lo = mid;
        else
            hi = mid;
    }
    return lo;
}

static display_line *owning_line(layout *l, uint64_t point, bool trailing, size_t *credit)
{
    display_line *d = layout_load_line(l, point - (trailing && point != 0), false, false, credit);
    if (d && d->next == point && (!trailing || d->end != point))
        d = layout_load_line(l, point, true, d->next_synthetic, credit);
    return d;
}

static uint64_t at_column(const display_line *d, viewport_row_cert r, uint64_t x)
{
    if (x < r.indent)
        return r.byte;
    uint64_t col = x - r.indent;
    col = col > UINT64_MAX - r.col ? UINT64_MAX : col + r.col;
    uint32_t lo = at_byte(d, r.byte), hi = at_byte(d, r.end);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (d->units[mid].col < col)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (d->units[lo].col > col && d->byte + d->units[lo].byte > r.byte)
        --lo;
    return d->byte + d->units[lo].byte;
}

/* Go to the row asked for, line by line where it is in another one, then
 * project the byte or the column onto it. */
static viewport_progress row_query(layout *l, const viewport_request *q, size_t *credit,
                                   viewport_evidence *e)
{
    port_cursor *p = &l->port;
    if (p->phase == PORT_IDLE) {
        *p = (port_cursor){.request = *q, .phase = PORT_LOCATE};
        switch (q->kind) {
        case VP_ROW:
            p->byte = q->as.row.byte;
            p->trailing = q->as.row.trailing;
            break;
        case VP_NEIGHBOR: {
            int64_t delta = q->as.neighbor.displacement;
            p->byte = q->as.neighbor.byte;
            p->trailing = q->as.neighbor.trailing;
            p->backward = delta < 0;
            p->distance = delta < 0 ? (uint64_t)(-(delta + 1)) + 1 : (uint64_t)delta;
            break;
        }
        case VP_COLUMN:
            p->byte = q->as.column.row_byte;
            break;
        case VP_WINDOW: case VP_LOGICAL_RANK: case VP_LOGICAL_START:
            ASSERT(false);
            break;
        }
    }
    q = &p->request;
    while (*credit) {
        switch (p->phase) {
        case PORT_LOCATE: case PORT_BOUNDARY: {
            bool boundary = p->phase == PORT_BOUNDARY;
            display_line *d = boundary
                ? layout_load_line(l, p->byte, !p->backward, p->synthetic, credit)
                : owning_line(l, p->byte, p->trailing, credit);
            if (!plan_line(l, d, credit))
                return VP_MORE;
            uint32_t i = boundary ? (p->backward ? d->rows - 1 : 0)
                                  : row_index(l, d, p->byte, p->trailing);
            uint32_t available = p->backward ? i : d->rows - i - 1;
            if (p->distance > available && (p->backward ? d->byte != 0 : d->next != UINT64_MAX)) {
                if (!*credit)
                    return VP_MORE;
                --*credit;
                p->distance -= (uint64_t)available + 1;
                p->byte = p->backward ? d->byte - 1 : d->next;
                p->synthetic = d->next_synthetic;
                p->phase = PORT_BOUNDARY;
                break;
            }
            uint32_t delta = (uint32_t)minimum(p->distance, available);
            i = p->backward ? i - delta : i + delta;
            if (!*credit)
                return VP_MORE;
            --*credit;
            p->plan = plan_at(l, d, i);
            METER(l, intervals, 1);
            METER(l, motion_intervals, 1);
            p->phase = PORT_PROJECT;
            break;
        }
        case PORT_PROJECT: {
            viewport_row_cert r = p->plan.cert;
            display_line *d = l->wrap ? layout_load_at(l, r.line_start) : layout_load_clip(l, p->plan);
            ASSERT(d);
            if (q->kind == VP_ROW) {
                uint64_t t = minimum(r.end, q->as.row.byte);
                if (!layout_load_clusters(l, d, 0, minimum(t + 1, d->end), credit))
                    return VP_MORE;
                uint64_t col = d->units[at_byte(d, t)].col;
                e->screen_column = col - r.col + r.indent;
            } else if (q->kind == VP_COLUMN) {
                uint64_t x = q->as.column.screen_column;
                if (!layout_load_clusters(l, d, x, 0, credit))
                    return VP_MORE;
                e->point = at_column(d, r, x);
            }
            if (!*credit)
                return VP_MORE;
            --*credit;
            e->row = r;
            p->phase = PORT_IDLE;
            return VP_DONE;
        }
        case PORT_IDLE:
            break;
        }
    }
    return VP_MORE;
}

static bool warm_neighbor(const layout *l, const viewport_request *q, viewport_evidence *e)
{
    const picture *p = &l->pictures[l->active];
    if (!p->view.serial || !key_equal(p->view.key, l->input.intent.key))
        return false;
    uint64_t byte = q->as.neighbor.byte;
    bool trailing = q->as.neighbor.trailing;
    uint32_t lo = 0, hi = p->real;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        viewport_row_cert r = p->directory[mid].cert;
        if (owns(r, byte, trailing)) {
            int64_t delta = q->as.neighbor.displacement;
            if (delta < -(int64_t)mid || delta >= (int64_t)(p->real - mid))
                return false;
            e->row = p->directory[(uint32_t)((int64_t)mid + delta)].cert;
            return true;
        }
        if (r.byte >= byte)
            hi = mid;
        else
            lo = mid + 1;
    }
    return false;
}

viewport_progress layout_plan_query(void *ctx, const viewport_request *q, size_t *credit,
                                  viewport_evidence *e)
{
    layout *l = ctx;
    switch (q->kind) {
    case VP_NEIGHBOR:
        if (l->port.phase == PORT_IDLE && warm_neighbor(l, q, e)) {
            --*credit;
            METER(l, intervals, 1);
            METER(l, motion_intervals, 1);
            return VP_DONE;
        }
        return row_query(l, q, credit, e);
    case VP_ROW: case VP_COLUMN:
        return row_query(l, q, credit, e);
    case VP_WINDOW: {
        uint64_t point = q->as.window.byte;
        if (!layout_load_window(l, point, credit, e) || !*credit)
            return VP_MORE;
        size_t len = (size_t)minimum(e->len, *credit);
        size_t at = (size_t)(point - e->off);
        size_t start = (size_t)minimum(at - at % len, e->len - len);
        e->bytes += start;
        e->off += start;
        e->len = len;
        *credit -= len;
        METER(l, window_bytes, len);
        return VP_DONE;
    }
    case VP_LOGICAL_RANK: case VP_LOGICAL_START: {
        bool rank = q->kind == VP_LOGICAL_RANK;
        uint64_t point = rank ? q->as.logical_rank.byte : q->as.logical_start.line;
        return layout_load_logical(l, rank ? READ_RANK : READ_START, point, credit, e) ? VP_DONE : VP_MORE;
    }
    }
    return VP_MORE;
}

/* Write n rows of a planned line, from row on, into the band at at. */
static bool band_group(layout *l, display_line *d, uint32_t row, uint32_t at,
                       uint32_t n, size_t *credit)
{
    while (*credit && l->group_written < n) {
        --*credit;
        uint32_t i = l->group_written++;
        l->band[at + i] = plan_at(l, d, row + i);
        METER(l, intervals, 1);
    }
    if (l->group_written < n)
        return false;
    l->group_written = 0;
    return true;
}

bool layout_plan_band(layout *l, size_t *credit)
{
    uint32_t radius = l->frame.layout_rows - 1;
    bool trailing = l->band_follow && l->answer.top.visual_end;
    uint64_t point = l->band_follow ? l->answer.selection.caret : l->answer.top.byte;
    display_line *d;
    uint32_t before, after, row;
    while (*credit) {
        switch (l->band_phase) {
        case BAND_TARGET:
            d = owning_line(l, point, trailing, credit);
            if (!plan_line(l, d, credit))
                return false;
            row = row_index(l, d, point, trailing);
            before = (uint32_t)minimum(row, radius);
            after = (uint32_t)minimum(d->rows - row - 1, radius);
            if (!band_group(l, d, row - before, l->middle - before, before + 1 + after, credit))
                return false;
            l->first = l->middle - before;
            l->last = l->middle + 1 + after;
            l->band_phase = BAND_AFTER;
            break;
        case BAND_AFTER: {
            row_plan r = l->band[l->last - 1];
            if (l->last == l->middle + 1 + radius || r.cert.next == UINT64_MAX) {
                l->band_phase = BAND_BEFORE;
                break;
            }
            d = layout_load_line(l, r.cert.next, true, r.next_synthetic, credit);
            if (!plan_line(l, d, credit))
                return false;
            after = (uint32_t)minimum(d->rows, l->middle + 1 + radius - l->last);
            if (!band_group(l, d, 0, l->last, after, credit))
                return false;
            l->last += after;
            break;
        }
        case BAND_BEFORE: {
            row_plan r = l->band[l->first];
            uint32_t need = l->band_follow ? radius : radius - (l->last - l->middle - 1);
            if (l->middle - l->first >= need || !r.cert.byte)
                return true;
            d = layout_load_line(l, r.cert.byte - 1, false, false, credit);
            if (!plan_line(l, d, credit))
                return false;
            before = (uint32_t)minimum(d->rows, need - (l->middle - l->first));
            if (!band_group(l, d, d->rows - before, l->first - before, before, credit))
                return false;
            l->first -= before;
            break;
        }
        }
    }
    return false;
}

static uint32_t find_band(const layout *l, uint64_t point)
{
    uint32_t lo = l->first, hi = l->last;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (l->band[mid].cert.byte <= point)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo == l->first ? lo : lo - 1;
}

void layout_plan_place(layout *l)
{
    uint32_t top = l->middle;
    if (l->band_follow) {
        uint64_t h = (uint64_t)l->frame.row_px * RENDER_Q8_ONE;
        uint32_t partial = l->answer.top.subrow_q8 != 0;
        uint32_t full = (uint32_t)(((uint64_t)l->frame.height_px * RENDER_Q8_ONE +
                                    l->answer.top.subrow_q8) / h);
        full = full > partial ? full - partial : 0;
        uint32_t margin = full ? (uint32_t)minimum(l->input.geometry.margin_rows, (full - 1) / 2) : 0;
        uint32_t near = full ? full - 1 + partial - margin : 0;
        uint32_t first = l->middle > near ? l->middle - near : l->first;
        if (first < l->first)
            first = l->first;
        uint32_t last = l->middle - (uint32_t)minimum(l->middle - l->first, margin + partial);
        uint32_t original = find_band(l, l->answer.top.byte);
        top = original < first ? first : (uint32_t)minimum(original, last);
        if (top == l->middle && partial)
            l->answer.top.subrow_q8 = 0;
    }
    uint32_t settled = l->frame.height_px / l->frame.row_px;
    if (!settled)
        settled = 1;
    uint32_t remaining = l->last - top;
    if (l->band[l->last - 1].cert.next == UINT64_MAX &&
        (remaining < settled || (remaining == settled && l->answer.top.subrow_q8))) {
        l->answer.top.subrow_q8 = 0;
        top = l->last - (uint32_t)minimum(settled, l->last - l->first);
    }
    l->top = top;
    l->answer.top.byte = l->band[top].cert.byte;
}

bool layout_plan_reveal(layout *l, size_t *credit)
{
    if (l->wrap || !l->band_follow)
        return true;
    row_plan r = l->band[l->middle];
    display_line *d = layout_load_clip(l, r);
    uint64_t t = minimum(r.cert.end, l->answer.selection.caret);
    if (!layout_load_clusters(l, d, 0, minimum(t + 1, d->end), credit))
        return false;
    uint32_t i = at_byte(d, t);
    uint64_t col = d->units[i].col, width = 1;
    if (i < d->count && d->units[i + 1].col > col)
        width = d->units[i + 1].col - col;
    uint64_t *origin = &l->answer.top.hscroll_cols;
    /* Home shows the line from its first column where its target, whole,
     * fits there. The others scroll no more than they must. */
    if (l->input.intent.action == VIEWPORT_HOME && col + width <= l->columns) {
        *origin = 0;
        return true;
    }
    if (*origin > col)
        *origin = col;
    else if (col - *origin >= l->columns)
        *origin = col - l->columns + 1;
    return true;
}
