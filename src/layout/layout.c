#include "layout/private.h"

#include <stdalign.h>
#include <string.h>

#ifdef LAYOUT_TEST_HOOKS
layout_meter layout_test_meter(const layout *l)
{
    layout_meter meter = l->meter;
    meter.rank_wait = l->rank_wait;
    return meter;
}
#endif

static bool frame_equal(viewport_frame a, viewport_frame b)
{
    return a.width_px == b.width_px && a.height_px == b.height_px && a.row_px == b.row_px &&
           a.layout_rows == b.layout_rows && a.origin_y_q8 == b.origin_y_q8;
}

static void *prepay(base_arena *a, size_t count, size_t width, size_t align)
{
    if (count > SIZE_MAX / width)
        return NULL;
    size_t bytes = count * width;
    void *p = base_arena_alloc(a, bytes, align);
    if (p)
        memset(p, 0, bytes);
    return p;
}

#define PREPAY(a, n, type) prepay(a, n, sizeof(type), alignof(type))

layout_result layout_open(base_arena *arena, layout_limits limits, work_pool *reader, layout **out)
{
    /* Slot indices fit uint32_t. */
    if (!limits.rows || !limits.cols || !limits.quantum || limits.rows >= UINT32_MAX / PICTURES ||
        (size_t)limits.rows * PICTURES > SIZE_MAX / limits.cols || !reader || !out)
        return LAYOUT_CAPACITY;
    base_arena_mark_t mark = base_arena_mark(arena);
    layout *l = PREPAY(arena, 1, layout);
    if (!l)
        return LAYOUT_CAPACITY;
    l->limits = limits;
    l->reader = reader;
    l->motion = prepay(arena, 1, viewport_motion_size(), alignof(max_align_t));
    l->band = PREPAY(arena, (size_t)2 * limits.rows - 1, row_plan);
    l->entries = PREPAY(arena, VIEWPORT_DISPLAY_MAX + 1, entry);
    l->seam_slots = (size_t)2 * limits.rows + 2;
    l->seams = PREPAY(arena, l->seam_slots, grid_seam);
    size_t cells = (size_t)PICTURES * limits.rows * limits.cols;
    l->cells = PREPAY(arena, cells, render_cell);
    l->hits = PREPAY(arena, cells, layout_hit);
    if (!l->motion || !l->entries || !l->seams || !l->band || !l->cells || !l->hits)
        goto shortage;
    for (size_t i = 0; i < PICTURES; ++i) {
        l->pictures[i].directory = PREPAY(arena, limits.rows, row_slot);
        if (!l->pictures[i].directory)
            goto shortage;
    }
    for (size_t i = 0; i < LINE_BANKS; ++i) {
        display_line *data = &l->lines[i];
        data->bytes = PREPAY(arena, VIEWPORT_DISPLAY_MAX, uint8_t);
        data->units = PREPAY(arena, VIEWPORT_DISPLAY_MAX + 1, cluster);
        data->starts = PREPAY(arena, VIEWPORT_DISPLAY_MAX, row_start);
        if (!data->bytes || !data->units || !data->starts)
            goto shortage;
    }
    *out = l;
    return LAYOUT_READY;

shortage:
    base_arena_reset_to_mark(arena, mark);
    return LAYOUT_CAPACITY;
}

#undef PREPAY

static layout_result configure(layout *l, const layout_input *in)
{
    layout_geometry g = in->geometry;
    if (!g.cell_px || !g.row_px || !g.tab_cols || g.cols > l->limits.cols)
        return LAYOUT_CAPACITY;
    viewport_anchor a = in->intent.origin.top;
    a.subrow_q8 = (uint32_t)(a.subrow_q8 % ((uint64_t)g.row_px * RENDER_Q8_ONE));
    viewport_frame f;
    if (!viewport_plan(a, g.width_px, g.height_px, g.row_px, &f) || f.layout_rows > l->limits.rows)
        return LAYOUT_CAPACITY;
    l->gutter = (uint32_t)minimum(g.cols, g.gutter_cols ? (uint64_t)g.gutter_cols + 4 : 0);
    l->columns = g.cols - l->gutter - (uint32_t)minimum(g.cols - l->gutter, g.sidebar_cols);
    l->wrap = (uint32_t)minimum(l->columns, g.wrap_cols);
    l->frame = f;
    return LAYOUT_READY;
}

static void release_text(picture *p)
{
    if (p->source.snapshot)
        piece_snapshot_release(p->source.snapshot);
    p->source = (layout_source){0};
}

static void release_picture(picture *p)
{
    release_text(p);
    p->view.serial = 0;
}

void layout_cancel(layout *l)
{
    layout_load_abandon(l);
    l->reader_wait = l->rank_wait = false;
    if (l->input.source.snapshot)
        piece_snapshot_release(l->input.source.snapshot);
    l->input.source.snapshot = NULL;
    release_picture(candidate(l));
    l->phase = PH_IDLE;
}

layout_result layout_begin(layout *l, const layout_input *in)
{
    if (!l || !in || l->closed || !in->source.snapshot || l->attempt == UINT64_MAX ||
        l->serial == UINT64_MAX)
        return LAYOUT_STALE;
    bool waiting = l->phase >= PH_MOTION && l->phase <= PH_RANK;
    bool same_request = key_equal(l->input.intent.key, in->intent.key) &&
                        l->input.intent.serial == in->intent.serial;
    if (in->update == LAYOUT_RELABEL && waiting && (same_request || l->rank_wait)) {
        if (!same_request || in->source.rank_serial <= l->input.source.rank_serial ||
            piece_length(piece_snapshot_view(in->source.snapshot)) != l->length)
            return LAYOUT_STALE;
        piece_snapshot_retain(in->source.snapshot);
        piece_snapshot_release(l->input.source.snapshot);
        l->input.source = in->source;
        l->rank_wait = false;
        return LAYOUT_READY;
    }
    const picture *old = &l->pictures[l->active];
    if (in->update == LAYOUT_RELABEL && old->view.serial &&
        in->intent.key.buffer == old->view.key.buffer && in->intent.key.text == old->view.key.text &&
        in->source.rank_serial <= old->source.rank_serial)
        return LAYOUT_STALE;
    layout_result result = configure(l, in);
    if (result != LAYOUT_READY)
        return result;
    layout_cancel(l);
    ++l->attempt;
#ifdef LAYOUT_TEST_HOOKS
    l->meter = (layout_meter){0};
#endif
    l->input = *in;
    piece_snapshot_retain(l->input.source.snapshot);
    l->length = piece_length(piece_snapshot_view(in->source.snapshot));
    l->error = LAYOUT_READY;
    l->resident_length = 0;
    l->load = (load_cursor){0};
    l->table = (row_table){0};
    l->port = (port_cursor){0};
    for (size_t i = 0; i < LINE_BANKS; ++i)
        l->lines[i].ready = false;
    viewport_motion_begin(l->motion, &l->input.intent, l->frame, l->length);
    l->phase = PH_MOTION;
    return LAYOUT_READY;
}

static bool same_geometry(layout_geometry a, layout_geometry b)
{
    return a.cols == b.cols && a.wrap_cols == b.wrap_cols && a.gutter_cols == b.gutter_cols &&
           a.sidebar_cols == b.sidebar_cols && a.tab_cols == b.tab_cols && a.cell_px == b.cell_px &&
           a.row_px == b.row_px && a.width_px == b.width_px && a.height_px == b.height_px &&
           a.margin_rows == b.margin_rows;
}

static bool consecutive_edit(const layout *l, const picture *p)
{
    edit_change c = l->input.change;
    return l->input.update == LAYOUT_EDIT && p->view.serial && p->revision_known &&
           p->revision < UINT64_MAX && c.revision == p->revision + 1 &&
           p->view.key.buffer == l->input.intent.key.buffer &&
           p->view.key.text != l->input.intent.key.text &&
           c.off <= p->length && c.old_len <= p->length - c.off &&
           c.new_len <= l->length && p->length - c.old_len == l->length - c.new_len;
}

static void seal_picture(layout *l)
{
    picture *p = candidate(l);
    p->view = (layout_view){l, l->answer.key, ++l->serial, l->frame,
                            l->frame.layout_rows, l->input.geometry.cols};
    p->geometry = l->input.geometry;
    p->source = l->input.source;
    piece_snapshot_retain(p->source.snapshot);
    p->answer = l->answer;
    p->paint = l->input.paint.serial;
    p->length = l->length;
    const picture *old = &l->pictures[l->active];
    bool same_text = p->view.key.buffer == old->view.key.buffer &&
                     p->view.key.text == old->view.key.text;
    p->revision_known = l->input.update == LAYOUT_EDIT || (same_text && old->revision_known);
    p->revision = l->input.update == LAYOUT_EDIT ? l->input.change.revision : old->revision;
    l->phase = PH_CANDIDATE;
}

static bool follow_action(viewport_action action)
{
    switch (action) {
    case VIEWPORT_RESTORE: case VIEWPORT_REFLOW: case VIEWPORT_SEEK_BYTE:
    case VIEWPORT_SEEK_LINE: case VIEWPORT_SCROLL_Q8:
        return false;
    case VIEWPORT_FOLLOW: case VIEWPORT_LEFT: case VIEWPORT_RIGHT:
    case VIEWPORT_WORD_LEFT: case VIEWPORT_WORD_RIGHT: case VIEWPORT_UP: case VIEWPORT_DOWN:
    case VIEWPORT_PAGE_UP: case VIEWPORT_PAGE_DOWN: case VIEWPORT_HOME: case VIEWPORT_END:
    case VIEWPORT_DOC_HOME: case VIEWPORT_DOC_END: case VIEWPORT_SELECT_ALL:
    case VIEWPORT_SELECT_WORD: case VIEWPORT_SELECT_LINE:
        return true;
    }
    return false;
}

/* The displayed picture looks at the same place through the same window. */
static bool same_place(const layout *l, const picture *old)
{
    const viewport_anchor *a = &l->answer.top, *b = &old->answer.top;
    return same_geometry(l->input.geometry, old->geometry) && frame_equal(l->frame, old->view.frame) &&
           a->byte == b->byte && a->hscroll_cols == b->hscroll_cols;
}

/* The rows above an edit may be the displayed ones. */
static bool shares_prefix(const layout *l)
{
    const picture *old = &l->pictures[l->active];
    return consecutive_edit(l, old) && l->input.paint.serial == old->paint &&
           l->input.intent.key.geometry == old->view.key.geometry && same_place(l, old);
}

/* The motion is answered. Its rows are planned anew, or are the displayed
 * ones where only ink or line numbers are new. */
static bool start_picture(layout *l, picture *p)
{
    if (!viewport_plan(l->answer.top, l->frame.width_px, l->frame.height_px, l->frame.row_px,
                       &l->frame) || l->frame.layout_rows > l->limits.rows) {
        l->error = LAYOUT_CAPACITY;
        return false;
    }
    l->band_follow = follow_action(l->input.intent.action);
    l->middle = l->frame.layout_rows ? l->frame.layout_rows - 1 : 0;
    l->band_phase = BAND_TARGET;
    l->group_written = 0;
    l->fill = 0;
    l->cell = 0;
    l->row_started = false;
    l->style_end = 0;
    p->real = 0;
    l->share_prefix = false;
    const picture *old = &l->pictures[l->active];
    /* A follow command still needs its reveal, also when only the
     * rank of its unpresented frame is new. */
    l->reuse_rows = !l->band_follow &&
        (l->input.update == LAYOUT_RELABEL || l->input.update == LAYOUT_DECORATE) &&
        old->view.serial && key_equal(l->input.intent.key, old->view.key) && same_place(l, old);
    l->phase = l->frame.layout_rows && l->columns ? PH_BAND : PH_VALIDATE;
    if (l->reuse_rows && old->real) {
        p->real = old->real;
        l->phase = PH_RANK;
    }
    return true;
}

layout_result layout_step(layout *l, size_t credit, viewport_answer *answer, layout_view *view)
{
    if (!l || l->closed)
        return LAYOUT_STALE;
    if (l->rank_wait)
        return LAYOUT_WAIT;
    layout_load_retire(l);
    if (l->reader_wait && (l->io == IO_ACTIVE || l->io == IO_ABANDONED))
        return LAYOUT_WAIT;
    if (!credit)
        return LAYOUT_MORE;
    l->reader_wait = false;
    l->indexed = false;
    credit = (size_t)minimum(credit, minimum(l->limits.quantum, UTF8_GRAPHEME_BUDGET));
    /* (G) 0.5 ms, the longest the UI thread works between two looks at its input. */
    l->deadline = os_now_ns() + UINT64_C(500000);
    do {
        picture *p = candidate(l);
        switch (l->phase) {
        case PH_IDLE:
            return LAYOUT_STALE;
        case PH_MOTION: {
            viewport_port port = {.ctx = l, .query = layout_plan_query};
            viewport_progress progress = viewport_motion_step(l->motion, &port, &credit, &l->answer);
            if (progress != VP_DONE) {
                l->rank_wait = progress == VP_WAIT;
                goto yield;
            }
            if (!start_picture(l, p))
                goto yield;
            break;
        }
        case PH_BAND:
            if (!layout_plan_band(l, &credit))
                goto yield;
            l->phase = PH_PLACE;
            break;
        case PH_PLACE:
            --credit;
            layout_plan_place(l);
            /* It fitted before, and placement can only shrink the remainder. */
            ASSERT(viewport_plan(l->answer.top, l->frame.width_px, l->frame.height_px,
                                 l->frame.row_px, &l->frame));
            p->real = (uint32_t)minimum(l->frame.layout_rows, l->last - l->top);
            l->phase = PH_REVEAL;
            break;
        case PH_REVEAL:
            if (!layout_plan_reveal(l, &credit))
                goto yield;
            l->share_prefix = shares_prefix(l);
            l->phase = PH_RANK;
            break;
        case PH_RANK: {
            viewport_evidence evidence;
            if (!layout_load_logical(l, READ_RANK, l->answer.top.byte, &credit, &evidence))
                goto yield;
            l->exact = evidence.exact;
            l->rank = evidence.count;
            l->phase = PH_EMIT;
            break;
        }
        case PH_EMIT:
            if (l->fill < p->real) {
                if (!layout_emit_row(l, p, &credit))
                    goto yield;
            } else {
                l->phase = PH_VALIDATE;
            }
            break;
        case PH_VALIDATE:
            if (mapped(l) && !layout_load_read(l, READ_VALIDATE, 0, 0))
                goto yield;
            if (!fault_clear(piece_view_backing(piece_snapshot_view(l->input.source.snapshot)))) {
                l->error = LAYOUT_CONFLICT;
                goto yield;
            }
            seal_picture(l);
            goto ready;
        case PH_CANDIDATE:
        ready:
            *answer = l->answer;
            *view = p->view;
            return LAYOUT_READY;
        }
    } while (credit && l->error == LAYOUT_READY && os_now_ns() < l->deadline);
yield:
    if (l->error == LAYOUT_READY)
        return l->rank_wait || l->reader_wait ? LAYOUT_WAIT : LAYOUT_MORE;
    layout_result error = l->error;
    layout_cancel(l);
    return error;
}

static bool view_equal(const picture *p, const layout_view *v)
{
    return v && p->view.serial && p->view.owner == v->owner && p->view.serial == v->serial &&
           key_equal(p->view.key, v->key) && frame_equal(p->view.frame, v->frame) &&
           p->view.rows == v->rows && p->view.cols == v->cols;
}

/* The picture v names, or NULL when layout no longer has it. A candidate
 * has a serial once it is READY. */
static const picture *find_picture(const layout_view *v)
{
    if (!v || !v->owner)
        return NULL;
    for (size_t i = 0; i < PICTURES; ++i)
        if (view_equal(&v->owner->pictures[i], v))
            return &v->owner->pictures[i];
    return NULL;
}

bool layout_row_at(const layout_view *v, uint32_t row, layout_row *out)
{
    const picture *p = find_picture(v);
    if (!p || !out || row >= p->real)
        return false;
    const layout *l = v->owner;
    row_slot s = p->directory[row];
    size_t off = (size_t)s.slot * l->limits.cols;
    *out = (layout_row){s.cert, l->cells + off, l->hits + off};
    return true;
}

bool layout_hit_at(const layout_view *v, viewport_key expected, int64_t x_q8, int64_t y_q8,
                   uint64_t *byte, bool *trailing)
{
    const picture *p = find_picture(v);
    if (!p || !byte || !trailing || !key_equal(v->key, expected))
        return false;
    const layout *l = v->owner;
    uint32_t y, within;
    bool displayed = p->view.serial <= l->pictures[l->active].view.serial;
    if (!displayed || x_q8 < 0 || x_q8 >= (int64_t)v->frame.width_px * RENDER_Q8_ONE ||
        !viewport_pixel_row(&p->view.frame, y_q8, &y, &within) || y >= p->real)
        return false;
    uint64_t cell_q8 = (uint64_t)p->geometry.cell_px * RENDER_Q8_ONE;
    uint64_t x = (uint64_t)x_q8 / cell_q8;
    if (x >= v->cols)
        return false;
    const row_slot *r = &p->directory[y];
    layout_hit h = l->hits[(size_t)r->slot * l->limits.cols + x];
    uint64_t point = h.lo;
    switch (h.kind) {
    case LAYOUT_TEXT: {
        uint32_t mid = h.width / 2;
        bool after = h.part > mid || (h.part == mid &&
            (!(h.width % 2) || (uint64_t)x_q8 % cell_q8 >= cell_q8 / 2));
        point = r->cert.byte + (after ? h.hi : h.lo);
        break;
    }
    case LAYOUT_GUTTER:
        if (point == UINT64_MAX)
            return false;
        break;
    case LAYOUT_INDENT: case LAYOUT_EOL:
        break;
    }
    *byte = point;
    *trailing = point == r->cert.end && point == r->cert.next;
    return true;
}

bool layout_present(layout *l, const layout_view *accepted)
{
    if (!l || l->phase != PH_CANDIDATE || !view_equal(candidate(l), accepted))
        return false;
    const piece_view *source = piece_snapshot_view(candidate(l)->source.snapshot);
    if (!fault_clear(piece_view_backing(source)))
        return false;
    release_text(&l->pictures[l->active]); /* the hits of a past picture need no text */
    l->active = (l->active + 1) % PICTURES;
    layout_cancel(l);
    return true;
}

layout_result layout_close(layout *l)
{
    if (!l || l->closed)
        return LAYOUT_READY;
    layout_cancel(l);
    for (size_t i = 0; i < PICTURES; ++i)
        release_picture(&l->pictures[i]);
    if (l->io == IO_ABANDONED)
        return LAYOUT_WAIT;
    l->closed = true;
    return LAYOUT_READY;
}
