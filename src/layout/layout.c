#include "layout/layout.h"

#include "os/os.h"
#include "utf8/utf8.h"

#include <stdalign.h>
#include <string.h>

#ifdef LAYOUT_TEST_HOOKS
#include "layout/layout_test.h"
#define METER(l, field, n) ((l)->meter.field += (n))
#else
#define METER(l, field, n) ((void)0)
#endif

enum { LINE_BANKS = 2, HALO = 3, READER_BYTES = UTF8_GRAPHEME_BUDGET };
enum { GRID = VIEWPORT_GRID_BYTES, SPAN = VIEWPORT_DISPLAY_MAX };

typedef enum { READ_BYTES, READ_RANK, READ_START, READ_VALIDATE } read_kind;
typedef enum { IO_IDLE, IO_ACTIVE, IO_ABANDONED, IO_COMPLETE } io_state;
typedef struct read_job {
    layout_source source;
    uint64_t attempt, point;
    size_t length;
    read_kind kind;
    layout_result result;
    viewport_evidence evidence;
    uint8_t bytes[READER_BYTES];
} read_job;

typedef struct cluster {
    uint64_t col;
    uint32_t byte, last_break, run_end;
    bool blank;
} cluster;

typedef struct display_line {
    uint8_t *bytes;
    cluster *units;
    uint64_t byte, end, next, lo, hi;
    uint32_t count, offset, leading;
    size_t paid;
    utf8_cseg segment;
    bool ready, synthetic, newline, full, next_synthetic;
} display_line;

typedef struct entry {
    uint32_t next, draw, depth, target, origin, jump;
} entry;

typedef struct row_plan {
    viewport_row_cert cert;
    uint64_t lo, hi, draw;
    bool next_synthetic;
} row_plan;

typedef struct row_slot {
    viewport_row_cert cert;
    uint64_t lo, hi, prefix_hi, draw;
    uint32_t slot;
} row_slot;

typedef struct picture {
    layout_view view;
    layout_geometry geometry;
    viewport_answer answer;
    layout_source source;
    uint64_t paint, revision, length;
    row_slot *directory;
    uint32_t real;
    bool revision_known;
} picture;

typedef struct grid_seam {
    uint64_t attempt, grid, cut;
    uint8_t bytes[2 * HALO];
} grid_seam;

typedef enum { LOAD_IDLE, LOAD_REVERSE, LOAD_REVERSE_SEAM, LOAD_RAW, LOAD_RAW_SEAM } load_phase;
typedef struct load_cursor {
    load_phase phase;
    display_line *line;
    uint64_t target, scan, grid;
    uint32_t halo_count;
    uint8_t halo[2 * HALO];
} load_cursor;

typedef enum { TABLE_IDLE, TABLE_PREP, TABLE_FIT, TABLE_FIRST, TABLE_DEPTH, TABLE_READY } table_phase;
typedef struct row_table {
    display_line *line;
    table_phase phase;
    uint32_t index, right;
    uint64_t target;
    uint32_t indent, jump_depth, jump_at;
    bool trailing;
} row_table;

typedef enum { PH_IDLE, PH_MOTION, PH_BAND, PH_PLACE, PH_REVEAL, PH_RANK, PH_EMIT,
               PH_VALIDATE, PH_CANDIDATE } layout_phase;
typedef enum { BAND_TARGET, BAND_BEFORE, BAND_AFTER, BAND_DONE } band_phase;
typedef enum { PORT_IDLE, PORT_LOCATE, PORT_BOUNDARY, PORT_PROJECT } port_phase;
typedef struct port_cursor {
    viewport_request request;
    port_phase phase;
    uint64_t byte, distance;
    bool trailing, backward, known, synthetic;
    row_plan plan;
} port_cursor;

struct layout {
#ifdef LAYOUT_TEST_HOOKS
    layout_meter meter;
#endif
    layout_limits limits;
    work_pool *reader;
    viewport_motion *motion;
    layout_input input;
    viewport_answer answer;
    viewport_frame frame;
    uint64_t serial, attempt, length, deadline;
    uint32_t gutter, columns, wrap, sidebar;
    layout_phase phase;
    layout_result error;
    bool indexed, rank_wait, closed;

    io_state io;
    work_handle handle;
    read_job job;
    uint8_t resident[READER_BYTES];
    uint64_t resident_off;
    size_t resident_length;

    display_line lines[LINE_BANKS];
    uint32_t replacement;
    load_cursor load;
    row_table table;
    entry *entries;
    grid_seam *seams;
    size_t seam_slots;
    port_cursor port;

    picture pictures[2];
    uint32_t active;
    render_cell *cells;
    layout_hit *hits;
    row_plan *band;
    band_phase band_phase;
    uint32_t middle, first, last, top, fill;
    uint32_t group_index, group_at, group_end;
    bool group_active;
    bool band_follow, exact, share_prefix, relabel_only, decorate_only;
    uint64_t band_point, origin_distance, rank;

    uint32_t cell, unit, part, part_end, cursor_cell;
    uint64_t style_end, paint_origin;
    render_cell style, ink;
    bool row_started, ink_ready;
};

#ifdef LAYOUT_TEST_HOOKS
layout_meter layout_test_meter(const layout *l)
{
    layout_meter meter = l->meter;
    meter.rank_wait = l->rank_wait;
    return meter;
}
#endif

static uint64_t minimum(uint64_t a, uint64_t b) { return a < b ? a : b; }

static bool key_equal(viewport_key a, viewport_key b)
{
    return a.buffer == b.buffer && a.text == b.text && a.geometry == b.geometry;
}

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
    /* Two directories and two surfaces. Slot indices fit uint32_t. */
    if (!limits.rows || !limits.cols || !limits.quantum || limits.rows >= UINT32_MAX / 2 ||
        (size_t)limits.rows * 2 > SIZE_MAX / limits.cols || !reader || !out)
        return LAYOUT_CAPACITY;
    base_arena_mark_t mark = base_arena_mark(arena);
    layout *l = PREPAY(arena, 1, layout);
    if (!l)
        return LAYOUT_CAPACITY;
    l->limits = limits;
    l->reader = reader;
    l->motion = prepay(arena, 1, viewport_motion_size(), alignof(max_align_t));
    l->band = PREPAY(arena, (size_t)2 * limits.rows - 1, row_plan);
    l->entries = PREPAY(arena, SPAN + 1, entry);
    l->seam_slots = (size_t)2 * limits.rows + 2;
    l->seams = PREPAY(arena, l->seam_slots, grid_seam);
    size_t cells = (size_t)2 * limits.rows * limits.cols;
    l->cells = PREPAY(arena, cells, render_cell);
    l->hits = PREPAY(arena, cells, layout_hit);
    if (!l->motion || !l->entries || !l->seams || !l->band || !l->cells || !l->hits)
        goto shortage;
    for (size_t i = 0; i < 2; ++i) {
        l->pictures[i].directory = PREPAY(arena, limits.rows, row_slot);
        if (!l->pictures[i].directory)
            goto shortage;
    }
    for (size_t i = 0; i < LINE_BANKS; ++i) {
        display_line *data = &l->lines[i];
        data->bytes = PREPAY(arena, VIEWPORT_DISPLAY_MAX, uint8_t);
        data->units = PREPAY(arena, VIEWPORT_DISPLAY_MAX + 1, cluster);
        if (!data->bytes || !data->units)
            goto shortage;
    }
    *out = l;
    return LAYOUT_READY;

shortage:
    base_arena_reset_to_mark(arena, mark);
    return LAYOUT_CAPACITY;
}

#undef PREPAY
static bool fault_clear(const piece_backing *backing)
{
    uint64_t epoch;
    return !backing || (os_fault_poll(backing->fault, &epoch) == OS_OK && !epoch);
}

static bool validate_source(layout_source source)
{
    const piece_backing *backing = piece_view_backing(piece_snapshot_view(source.snapshot));
    return !backing || (source.validate && source.validate(source.ctx, backing) && fault_clear(backing));
}

static layout_result copy_extent(layout_source source, uint64_t off, size_t size, uint8_t *dst,
                                 const work_ctx *worker)
{
    piece_iter iterator;
    piece_iter_init(&iterator, piece_snapshot_view(source.snapshot), off);
    piece_span span;
    size_t at = 0;
    while (piece_iter_next_span(&iterator, off + size, &span, NULL)) {
        uint64_t skip = 0;
        while (skip < span.len) {
            if (worker && work_should_stop(worker))
                return LAYOUT_STALE;
            size_t written;
            piece_read_result result = piece_snapshot_read_span(source.snapshot, span, skip,
                dst + at, size - at, &written, source.validate, source.ctx);
            if (result != PIECE_READ_OK)
                return result == PIECE_READ_CONFLICT ? LAYOUT_CONFLICT : LAYOUT_STALE;
            skip += written;
            at += written;
        }
    }
    return at == size && validate_source(source) ? LAYOUT_READY : LAYOUT_CONFLICT;
}

static void reader_job(work_ctx *worker)
{
    read_job *job = worker->arg;
    const piece_view *text = piece_snapshot_view(job->source.snapshot);
    viewport_evidence *e = &job->evidence;
    switch (job->kind) {
    case READ_BYTES:
        job->result = copy_extent(job->source, job->point, job->length, job->bytes, worker);
        return;
    case READ_RANK:
        e->exact = piece_lines_before(text, job->point, &e->count);
        break;
    case READ_START:
        e->exact = piece_lines_start(text, job->point, &e->off, &e->count);
        break;
    case READ_VALIDATE:
        break;
    }
    job->result = validate_source(job->source) ? LAYOUT_READY : LAYOUT_CONFLICT;
}

static void retire_reader(layout *l)
{
    if ((l->io != IO_ACTIVE && l->io != IO_ABANDONED) ||
        !work_handle_finished(l->reader, l->handle))
        return;
    piece_snapshot_release(l->job.source.snapshot);
    l->io = l->io == IO_ACTIVE && l->job.attempt == l->attempt ? IO_COMPLETE : IO_IDLE;
}

static void abandon_reader(layout *l)
{
    if (l->io == IO_ACTIVE) {
        work_cancel(l->reader, l->handle);
        l->io = IO_ABANDONED;
    } else if (l->io == IO_COMPLETE) {
        l->io = IO_IDLE;
    }
    retire_reader(l);
}

static bool read_async(layout *l, read_kind kind, uint64_t point, size_t length)
{
    retire_reader(l);
    if (l->io == IO_COMPLETE) {
        if (l->job.kind == kind && l->job.point == point && l->job.length == length &&
            (kind == READ_BYTES || l->job.source.rank_serial == l->input.source.rank_serial)) {
            if (l->job.result != LAYOUT_READY)
                l->error = l->job.result;
            return l->job.result == LAYOUT_READY;
        }
        l->io = IO_IDLE;
    }
    if (l->io != IO_IDLE)
        return false;
    l->job.kind = kind;
    l->job.point = point;
    l->job.length = length;
    l->job.attempt = l->attempt;
    l->job.source = l->input.source;
    l->job.result = LAYOUT_STALE;
    l->job.evidence = (viewport_evidence){0};
    piece_snapshot_retain(l->job.source.snapshot);
    l->handle = work_submit(l->reader, (work_job){.fn = reader_job, .arg = &l->job, .cls = WORK_BULK});
    if (!l->handle.epoch) {
        piece_snapshot_release(l->job.source.snapshot);
        return false;
    }
    l->io = IO_ACTIVE;
    if (kind == READ_BYTES)
        METER(l, copied_bytes, length);
    else if (kind == READ_RANK || kind == READ_START)
        METER(l, rank_queries, 1);
    return false;
}

static bool mapped(const layout *l)
{
    return piece_view_backing(piece_snapshot_view(l->input.source.snapshot)) != NULL;
}

/* Return a validated slice covering point. The worker's slot is adopted
 * only after the acquire observation of physical completion. */
static size_t window(layout *l, uint64_t point, size_t *credit, const uint8_t **p)
{
    if (!*credit || point >= l->length)
        return 0;
    if (mapped(l)) {
        uint64_t off = point - point % READER_BYTES;
        size_t len = (size_t)minimum(READER_BYTES, l->length - off);
        if (!read_async(l, READ_BYTES, off, len))
            return 0;
        *p = l->job.bytes + (point - off);
        return len - (size_t)(point - off);
    }
    if (point < l->resident_off || point - l->resident_off >= l->resident_length) {
        size_t len = (size_t)minimum(*credit, READER_BYTES);
        uint64_t off = point - point % len;
        len = (size_t)minimum(len, l->length - off);
        l->error = copy_extent(l->input.source, off, len, l->resident, NULL);
        if (l->error != LAYOUT_READY)
            return 0;
        l->resident_off = off;
        l->resident_length = len;
        METER(l, copied_bytes, len);
        *credit -= len;
    }
    *p = l->resident + (point - l->resident_off);
    return l->resident_length - (size_t)(point - l->resident_off);
}

static bool read_byte(layout *l, uint64_t at, size_t *credit, uint8_t *out)
{
    const uint8_t *p;
    if (!window(l, at, credit, &p) || !*credit)
        return false;
    --*credit;
    *out = *p;
    METER(l, raw_bytes, 1);
    return true;
}

static bool logical(layout *l, read_kind kind, uint64_t point, size_t *credit, viewport_evidence *e)
{
    if (!*credit)
        return false;
    if (mapped(l)) {
        if (!read_async(l, kind, point, 0))
            return false;
        *e = l->job.evidence;
    } else {
        if (l->indexed)
            return false;
        const piece_view *v = piece_snapshot_view(l->input.source.snapshot);
        *e = (viewport_evidence){0};
        if (kind == READ_START)
            e->exact = piece_lines_start(v, point, &e->off, &e->count);
        else
            e->exact = piece_lines_before(v, point, &e->count);
        l->indexed = true;
        METER(l, rank_queries, 1);
    }
    --*credit;
    return true;
}

/* The raw grid predicate has already been proved by the caller. A full
 * halo also distinguishes CRLF and truncated/stray UTF-8 at the cut. */
static bool aligned_grid(layout *l, size_t *credit, uint64_t *cut)
{
    load_cursor *c = &l->load;
    grid_seam *saved = &l->seams[(c->grid / GRID) % l->seam_slots];
    if (saved->attempt == l->attempt && saved->grid == c->grid) {
        if (!*credit)
            return false;
        --*credit;
        *cut = saved->cut;
        memcpy(c->halo, saved->bytes, sizeof c->halo);
        return true;
    }
    uint64_t start = c->grid - HALO;
    uint32_t n = (uint32_t)minimum(sizeof c->halo, l->length - start);
    while (c->halo_count < n) {
        if (!read_byte(l, start + c->halo_count, credit, &c->halo[c->halo_count]))
            return false;
        ++c->halo_count;
    }
    if (!*credit)
        return false;
    --*credit;
    *cut = c->grid;
    for (uint32_t i = 0; i < HALO; ++i) {
        METER(l, seam_decodes, 1);
        utf8_step u = utf8_decode(c->halo + i, n - i);
        if (u.valid && i + u.len > HALO) {
            *cut = start + i + u.len;
            break;
        }
    }
    saved->attempt = l->attempt;
    saved->grid = c->grid;
    saved->cut = *cut;
    memcpy(saved->bytes, c->halo, sizeof c->halo);
    return true;
}

static void start_raw(layout *l, uint64_t byte, bool synthetic)
{
    load_cursor *c = &l->load;
    display_line *d = c->line;
    d->byte = byte;
    d->synthetic = synthetic;
    d->lo = synthetic ? byte - byte % GRID - GRID : byte - (byte != 0);
    c->scan = byte;
    c->grid = byte - byte % GRID + GRID;
    if (!synthetic && byte > c->grid - GRID)
        c->grid += GRID; /* The preceding LF blocks the first raw grid. */
    c->phase = LOAD_RAW;
}

static void seal_line(layout *l, uint64_t end, uint64_t next, bool lf, bool synthetic)
{
    display_line *d = l->load.line;
    d->end = end;
    d->next = next;
    d->newline = lf;
    d->next_synthetic = synthetic;
    d->hi = synthetic ? minimum(l->length, l->load.grid + HALO) : l->load.scan;
    d->ready = true;
    METER(l, line_stages, 1);
    d->units[0] = (cluster){0};
    l->load.phase = LOAD_IDLE;
}

static bool contains_line(const display_line *d, uint64_t t)
{
    return d->ready && t >= d->byte && t < d->next;
}

/* Seek by reverse raw blocks, then stage the canonical display line.
 * Successors already have a proved start from the preceding line. */
static display_line *load_line(layout *l, uint64_t t, bool known, bool synthetic, size_t *credit)
{
    load_cursor *c = &l->load;
    if (c->phase == LOAD_IDLE) {
        for (size_t i = 0; i < LINE_BANKS; ++i) {
            display_line *d = &l->lines[i];
            if (contains_line(d, t)) {
                l->replacement = (uint32_t)(1 - i);
                return d;
            }
        }
        display_line *d = &l->lines[l->replacement];
        l->replacement = 1 - l->replacement;
        if (l->table.line == d)
            l->table = (row_table){0};
        *d = (display_line){.bytes = d->bytes, .units = d->units};
        *c = (load_cursor){.line = d, .target = t, .scan = t,
                           .grid = t - t % GRID, .phase = LOAD_REVERSE};
        if (c->grid == l->length && c->grid)
            c->grid -= GRID;
        if (known || !t)
            start_raw(l, t, synthetic);
    }
    display_line *d = c->line;
    while (*credit && c->phase != LOAD_IDLE) {
        uint8_t byte;
        uint64_t cut;
        switch (c->phase) {
        case LOAD_REVERSE: {
            uint64_t floor = c->grid ? c->grid - GRID : 0;
            if (c->scan == floor) {
                if (!c->grid)
                    start_raw(l, 0, false);
                else {
                    c->phase = LOAD_REVERSE_SEAM;
                    c->halo_count = 0;
                }
                break;
            }
            if (!read_byte(l, c->scan - 1, credit, &byte))
                return NULL;
            --c->scan;
            if (byte == '\n')
                start_raw(l, c->scan + 1, false);
            break;
        }
        case LOAD_REVERSE_SEAM:
            if (!aligned_grid(l, credit, &cut))
                return NULL;
            if (cut < l->length && cut <= c->target &&
                !(cut == c->grid && c->halo[HALO - 1] == '\r' && c->halo[HALO] == '\n'))
                start_raw(l, cut, true);
            else {
                c->grid -= GRID;
                c->phase = LOAD_REVERSE;
            }
            break;
        case LOAD_RAW:
            if (c->scan == l->length) {
                seal_line(l, c->scan, UINT64_MAX, false, false);
                break;
            }
            if (c->scan == c->grid) {
                c->phase = LOAD_RAW_SEAM;
                c->halo_count = 0;
                break;
            }
            if (!read_byte(l, c->scan, credit, &byte))
                return NULL;
            if (byte == '\n') {
                uint64_t end = c->scan;
                if (end > d->byte && d->bytes[end - d->byte - 1] == '\r')
                    --end;
                seal_line(l, end, ++c->scan, true, false);
                break;
            }
            ASSERT(c->scan - d->byte < SPAN);
            d->bytes[c->scan - d->byte] = byte;
            ++c->scan;
            break;
        case LOAD_RAW_SEAM:
            if (!aligned_grid(l, credit, &cut))
                return NULL;
            if (cut == c->grid && c->halo[HALO - 1] == '\r' && c->halo[HALO] == '\n') {
                seal_line(l, cut - 1, cut + 1, true, false);
                d->hi = cut + 1;
            } else {
                c->grid += GRID;
                while (c->scan < cut) {
                    ASSERT(c->scan - d->byte < SPAN);
                    d->bytes[c->scan - d->byte] = c->halo[HALO + c->scan % GRID];
                    ++c->scan;
                }
                if (cut < l->length) {
                    c->grid -= GRID;
                    seal_line(l, cut, cut, false, true);
                } else {
                    seal_line(l, cut, UINT64_MAX, false, false);
                }
            }
            break;
        case LOAD_IDLE:
            break;
        }
    }
    return d->ready ? d : NULL;
}

static bool pay(size_t units, size_t *paid, size_t *credit)
{
    size_t take = (size_t)minimum(units - *paid, *credit);
    *paid += take;
    *credit -= take;
    if (*paid != units)
        return false;
    *paid = 0;
    return true;
}

/* L1's consuming and lookahead steps have the entire staged segment,
 * including the complete next UTF-8 unit. No refill manufactures EOF. */
static bool summaries(layout *l, display_line *d, uint64_t column, uint64_t byte, size_t *credit)
{
    uint32_t end = (uint32_t)(d->end - d->byte);
    uint32_t tab = l->input.geometry.tab_cols;
    cluster *u = &d->units[d->count];
    while (!d->full) {
        if (u->byte == end) {
            d->full = true;
            break;
        }
        if (u->col >= column && d->byte + u->byte >= byte)
            return true;
        size_t n = end - d->offset;
        const uint8_t *p = d->bytes + d->offset;
        bool ascii = d->offset == u->byte && p[0] < 0x80 && (n == 1 || p[1] < 0x80);
        if (!pay(ascii ? 1 : (size_t)minimum(n, 4), &d->paid, credit))
            return false;
        size_t used = 1;
        int width = 1;
        int result = ascii ? UTF8_G_END : utf8_cluster_step(&d->segment, p, n, 1, 1, &used, &width);
        if (!ascii)
            METER(l, decoder_steps, 1);
        METER(l, staged_bytes, used);
        d->offset += (uint32_t)used;
        if (result != UTF8_G_END)
            continue;
        uint8_t first = d->bytes[u->byte];
        u->blank = d->offset - u->byte == 1 && (first == ' ' || first == '\t');
        if (u->blank && d->leading == d->count)
            ++d->leading;
        uint64_t advance = first == '\t' ? tab - u->col % tab : (uint64_t)width;
        ++d->count;
        u[1] = (cluster){.byte = d->offset, .col = u->col + advance,
                         .last_break = u->blank && d->count > d->leading
                             ? d->count : u->last_break};
        ++u;
    }
    return true;
}

static row_plan plan_at(const layout *l, const display_line *d, uint32_t i)
{
    const cluster *u = d->units;
    uint32_t j = l->wrap ? l->entries[i].next : d->count;
    bool last = j >= d->count;
    row_plan r = {
        .cert = {.byte = d->byte + u[i].byte, .end = last ? d->end : d->byte + u[j].byte,
                 .next = last ? d->next : d->byte + u[j].byte,
                 .line_start = d->byte, .col = u[i].col,
                 .end_column = d->full ? u[j > d->count ? d->count : j].col : UINT64_MAX,
                 .indent = i ? l->table.indent : 0,
                 .newline = last && d->newline, .continuation = i != 0, .approximate = d->synthetic},
        .lo = d->lo, .hi = d->hi, .next_synthetic = d->next_synthetic,
        .draw = l->wrap ? d->byte + u[l->entries[i].draw].byte : d->end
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
    l->entries[i].next = j ? j : 1; /* Empty line uses the sentinel at one. */
    l->entries[i].draw = draw;
}

/* A monotone fitting edge for all continuation starts, then the wider
 * first row. No hypothetical successor ever materializes a row. */
static bool table(layout *l, display_line *d, uint64_t target, bool trailing, size_t *credit)
{
    row_table *p = &l->table;
    if (p->line != d) {
        *p = (row_table){.line = d, .phase = TABLE_PREP, .index = d->count,
                         .indent = (uint32_t)minimum(d->units[d->leading].col,
                                                    l->wrap > 2 ? l->wrap / 2 : 0)};
    }
    if (p->phase == TABLE_READY && (p->target != target || p->trailing != trailing)) {
        p->index = d->count ? d->count : 1;
        p->phase = TABLE_DEPTH;
    }
    p->target = target;
    p->trailing = trailing;
    cluster *u = d->units;
    while (*credit && p->phase != TABLE_READY) {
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
            if (p->right < d->count && u[p->right + 1].col - u[p->index].col <= l->wrap - p->indent) {
                ++p->right;
            } else {
                breaker(l, p->index, p->right, l->wrap - p->indent);
                ++p->index;
            }
            break;
        case TABLE_FIRST:
            if (p->right < d->count && u[p->right + 1].col <= l->wrap) {
                ++p->right;
                break;
            }
            breaker(l, 0, p->right, l->wrap);
            p->index = d->count ? d->count : 1;
            l->entries[p->index] = (entry){.target = UINT32_MAX, .origin = UINT32_MAX};
            p->phase = TABLE_DEPTH;
            break;
        case TABLE_DEPTH: {
            uint32_t i = --p->index;
            entry *at = &l->entries[i];
            entry after = l->entries[at->next];
            at->depth = after.depth + 1;
            uint64_t start = d->byte + u[i].byte;
            uint64_t end = at->next < d->count ? d->byte + u[at->next].byte : d->next;
            bool shared = at->next < d->count || d->end == d->next;
            at->target = target >= start && (target < end || (trailing && shared && target == end))
                ? at->depth : after.target;
            uint64_t origin = l->input.intent.origin.top.byte;
            at->origin = origin >= start && origin < end ? at->depth : after.origin;
            if (!i)
                p->phase = TABLE_READY;
            break;
        }
        case TABLE_IDLE: case TABLE_READY:
            break;
        }
    }
    return p->phase == TABLE_READY;
}

static bool jump(layout *l, uint32_t depth, uint32_t *index, size_t *credit)
{
    row_table *p = &l->table;
    if (p->jump_depth != depth) {
        p->jump_depth = depth;
        p->jump_at = p->line->count ? p->line->count : 1;
    }
    while (p->jump_at && *credit) {
        --*credit;
        entry *at = &l->entries[--p->jump_at];
        if (at->depth >= depth)
            at->jump = at->depth == depth ? p->jump_at : l->entries[at->next].jump;
    }
    if (p->jump_at)
        return false;
    *index = l->entries[0].jump;
    return true;
}

static display_line *owning_line(layout *l, uint64_t point, bool trailing, size_t *credit)
{
    display_line *d = load_line(l, point - (trailing && point != 0), false, false, credit);
    if (d && d->next == point && (!trailing || d->end != point))
        d = load_line(l, point, true, d->next_synthetic, credit);
    return d;
}

static bool owns(viewport_row_cert r, uint64_t t, bool trailing)
{
    bool shared_start = r.continuation || r.approximate;
    return t >= r.byte && (t < r.next || (trailing && t == r.next && r.end == r.next)) &&
           !(trailing && t == r.byte && shared_start);
}

/* Return the cluster containing byte, or the boundary at drawable end. */
static uint32_t at_byte(const display_line *d, uint64_t byte)
{
    uint32_t lo = 0, hi = d->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo + 1) / 2;
        if (d->byte + d->units[mid].byte <= byte)
            lo = mid;
        else
            hi = mid - 1;
    }
    return lo;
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

/* A neighbor stays on the same display-line plan until its displacement
 * crosses a display-line boundary. Crossing a line skips its row count. */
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
                ? load_line(l, p->byte, p->known, p->synthetic, credit)
                : owning_line(l, p->byte, p->trailing, credit);
            if (!d)
                return VP_MORE;
            uint32_t rows = 1, depth = 1, i = 0;
            if (l->wrap) {
                uint64_t target = boundary && p->backward ? d->end : p->byte;
                if (!summaries(l, d, UINT64_MAX, 0, credit) ||
                    !table(l, d, target, p->trailing, credit))
                    return VP_MORE;
                rows = l->entries[0].depth;
                depth = boundary ? (p->backward ? 1 : rows) : l->entries[0].target;
                ASSERT(depth <= rows);
            }
            uint32_t available = p->backward ? rows - depth : depth - 1;
            if (p->distance > available && (p->backward ? d->byte != 0 : d->next != UINT64_MAX)) {
                if (!*credit)
                    return VP_MORE;
                --*credit;
                p->distance -= (uint64_t)available + 1;
                p->byte = p->backward ? d->byte - 1 : d->next;
                p->known = !p->backward;
                p->synthetic = d->next_synthetic;
                p->phase = PORT_BOUNDARY;
                break;
            }
            uint32_t delta = (uint32_t)minimum(p->distance, available);
            depth = p->backward ? depth + delta : depth - delta;
            if (l->wrap && depth != rows && !jump(l, depth, &i, credit))
                return VP_MORE;
            if (!*credit)
                return VP_MORE;
            --*credit;
            p->plan = plan_at(l, d, i);
            p->phase = PORT_PROJECT;
            break;
        }
        case PORT_PROJECT: {
            viewport_row_cert r = p->plan.cert;
            display_line *d = load_line(l, r.line_start, true, r.approximate, credit);
            if (!d)
                return VP_MORE;
            if (q->kind == VP_ROW) {
                uint64_t t = minimum(r.end, q->as.row.byte);
                if (!summaries(l, d, 0, minimum(t + 1, d->end), credit))
                    return VP_MORE;
                uint64_t col = d->units[at_byte(d, t)].col;
                e->screen_column = col - r.col + r.indent;
            } else if (q->kind == VP_COLUMN) {
                uint64_t x = q->as.column.screen_column;
                if (!summaries(l, d, x, 0, credit))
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

static viewport_progress provider(void *ctx, const viewport_request *q, size_t *credit,
                                  viewport_evidence *e)
{
    layout *l = ctx;
    switch (q->kind) {
    case VP_NEIGHBOR:
        if (l->port.phase == PORT_IDLE && warm_neighbor(l, q, e)) {
            --*credit;
            return VP_DONE;
        }
        return row_query(l, q, credit, e);
    case VP_ROW: case VP_COLUMN:
        return row_query(l, q, credit, e);
    case VP_WINDOW: {
        const uint8_t *bytes;
        uint64_t point = q->as.window.byte;
        size_t n = window(l, point, credit, &bytes);
        n = (size_t)minimum(n, *credit);
        if (!n)
            return VP_MORE;
        *credit -= n;
        *e = (viewport_evidence){.bytes = bytes, .off = point, .len = n};
        return VP_DONE;
    }
    case VP_LOGICAL_RANK: case VP_LOGICAL_START: {
        bool rank = q->kind == VP_LOGICAL_RANK;
        uint64_t point = rank ? q->as.logical_rank.byte : q->as.logical_start.line;
        return logical(l, rank ? READ_RANK : READ_START, point, credit, e) ? VP_DONE : VP_MORE;
    }
    }
    return VP_MORE;
}

/* Retain a contiguous band. The first jump lands on the retained suffix,
 * and only its actual row intervals are enumerated. */
static bool band_group(layout *l, display_line *d, uint32_t depth, uint32_t at,
                       uint32_t n, size_t *credit)
{
    if (!l->group_active) {
        uint32_t index = 0;
        if (l->wrap && depth != l->entries[0].depth && !jump(l, depth, &index, credit))
            return false;
        l->group_index = index;
        l->group_at = at;
        l->group_end = at + n;
        l->group_active = true;
    }
    while (*credit && l->group_at < l->group_end) {
        --*credit;
        uint32_t i = l->group_index;
        l->band[l->group_at++] = plan_at(l, d, i);
        METER(l, intervals, 1);
        if (l->wrap)
            l->group_index = l->entries[i].next;
    }
    if (l->group_at != l->group_end)
        return false;
    l->group_active = false;
    return true;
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

static bool make_band(layout *l, size_t *credit)
{
    uint32_t radius = l->frame.layout_rows - 1;
    bool trailing = l->band_follow && l->answer.top.visual_end;
    display_line *d;
    uint32_t before, after, rows, depth;
    while (*credit) {
        switch (l->band_phase) {
        case BAND_TARGET:
            d = owning_line(l, l->band_point, trailing, credit);
            if (!d || (l->wrap && (!summaries(l, d, UINT64_MAX, 0, credit) ||
                                  !table(l, d, l->band_point, trailing, credit))))
                return false;
            rows = l->wrap ? l->entries[0].depth : 1;
            depth = l->wrap ? l->entries[0].target : 1;
            ASSERT(depth <= rows);
            if (l->wrap && l->entries[0].origin <= rows && l->entries[0].origin >= depth)
                l->origin_distance = l->entries[0].origin - depth;
            before = (uint32_t)minimum(rows - depth, radius);
            after = (uint32_t)minimum(depth - 1, radius);
            if (!band_group(l, d, depth + before, l->middle - before, before + 1 + after, credit))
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
            d = load_line(l, r.cert.next, true, r.next_synthetic, credit);
            if (!d || (l->wrap && (!summaries(l, d, UINT64_MAX, 0, credit) ||
                                  !table(l, d, d->byte, false, credit))))
                return false;
            rows = l->wrap ? l->entries[0].depth : 1;
            after = (uint32_t)minimum(rows, l->middle + 1 + radius - l->last);
            if (!band_group(l, d, rows, l->last, after, credit))
                return false;
            l->last += after;
            break;
        }
        case BAND_BEFORE: {
            row_plan r = l->band[l->first];
            uint32_t need = l->band_follow ? radius : radius - (l->last - l->middle - 1);
            if (l->middle - l->first >= need || !r.cert.byte) {
                l->band_phase = BAND_DONE;
                break;
            }
            d = load_line(l, r.cert.byte - 1, false, false, credit);
            if (!d || (l->wrap && (!summaries(l, d, UINT64_MAX, 0, credit) ||
                                  !table(l, d, d->end, true, credit))))
                return false;
            rows = l->wrap ? l->entries[0].depth : 1;
            if (l->wrap && l->entries[0].origin <= rows)
                l->origin_distance = (uint64_t)(l->middle - l->first) + l->entries[0].origin;
            before = (uint32_t)minimum(rows, need - (l->middle - l->first));
            if (!band_group(l, d, before, l->first - before, before, credit))
                return false;
            l->first -= before;
            break;
        }
        case BAND_DONE:
            return true;
        }
    }
    return l->band_phase == BAND_DONE;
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

/* A prefix proof from the accepted picture can connect the earliest
 * retained candidate to the origin without planning extra rows above it. */
static uint64_t accepted_distance(const layout *l)
{
    const picture *p = &l->pictures[l->active];
    viewport_key key = l->input.intent.key;
    if (!p->view.serial || p->view.key.buffer != key.buffer || p->view.key.geometry != key.geometry ||
        p->answer.top.byte != l->answer.top.byte)
        return UINT64_MAX;
    uint64_t byte = l->band[l->first].cert.byte;
    uint32_t lo = 0, hi = p->real;
    while (lo < hi) {
        uint32_t i = lo + (hi - lo) / 2;
        uint64_t prior = p->directory[i].cert.byte;
        if (prior == byte) {
            if (i && p->directory[i - 1].prefix_hi < l->input.change.off)
                return (uint64_t)i + l->middle - l->first;
            break;
        }
        if (prior < byte)
            lo = i + 1;
        else
            hi = i;
    }
    return UINT64_MAX;
}

static void place(layout *l)
{
    uint32_t rows = l->frame.layout_rows;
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
        uint64_t origin = l->answer.top.byte;
        uint32_t original = find_band(l, origin);
        if (!owns(l->band[l->first].cert, origin, false) && origin < l->band[l->first].cert.byte) {
            /* The pinned wrapped edit policy reveals up to a page beyond
             * the old bottom. Remaining-row counts prove this distance
             * even when the origin itself is outside the retained band. */
            uint64_t near_edit = full ? (uint64_t)2 * (full - 1) : 0;
            top = first;
            if (l->wrap && l->input.update == LAYOUT_EDIT && l->origin_distance > near_edit &&
                accepted_distance(l) > near_edit)
                top = last;
        } else if (original < first) {
            top = first;
        } else {
            top = original > last ? last : original;
        }
        if (top == l->middle && partial)
            l->answer.top.subrow_q8 = 0;
    }
    if (l->band[l->last - 1].cert.next == UINT64_MAX && l->last - top < rows) {
        l->answer.top.subrow_q8 = 0;
        uint64_t settled = ((uint64_t)l->frame.height_px + l->frame.row_px - 1) / l->frame.row_px;
        top = l->last - (uint32_t)minimum(settled, l->last - l->first);
    }
    l->top = top;
    l->answer.top.byte = l->band[top].cert.byte;
}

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
    l->sidebar = (uint32_t)minimum(g.cols - l->gutter, g.sidebar_cols);
    l->columns = g.cols - l->gutter - l->sidebar;
    l->wrap = (uint32_t)minimum(l->columns, g.wrap_cols);
    l->frame = f;
    return LAYOUT_READY;
}

static picture *candidate(layout *l) { return &l->pictures[1 - l->active]; }

static void release_picture(picture *p)
{
    if (p->source.snapshot)
        piece_snapshot_release(p->source.snapshot);
    p->source = (layout_source){0};
    p->view.serial = 0;
}

void layout_cancel(layout *l)
{
    abandon_reader(l);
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
    l->rank_wait = false;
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

static bool same_paint(const layout *l, const picture *p)
{
    return p->paint == l->input.paint.serial &&
           p->answer.selection.caret == l->answer.selection.caret &&
           p->answer.selection.mark == l->answer.selection.mark &&
           p->answer.top.visual_end == l->answer.top.visual_end &&
           p->answer.top.hscroll_cols == l->answer.top.hscroll_cols;
}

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

static uint32_t writable_slot(const layout *l, uint32_t i)
{
    const picture *p = &l->pictures[l->active];
    if (i < p->real)
        return p->directory[i].slot < l->limits.rows
            ? p->directory[i].slot + l->limits.rows : p->directory[i].slot - l->limits.rows;
    return (1 - l->active) * l->limits.rows + i;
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

static bool reveal_horizontal(layout *l, size_t *credit)
{
    if (l->wrap) {
        l->answer.top.hscroll_cols = 0;
        return true;
    }
    if (!l->band_follow)
        return true;
    row_plan r = l->band[l->middle];
    display_line *d = load_line(l, r.cert.line_start, true, r.cert.approximate, credit);
    if (!d)
        return false;
    uint64_t t = minimum(r.cert.end, l->answer.selection.caret);
    if (!summaries(l, d, 0, minimum(t + 1, d->end), credit))
        return false;
    uint64_t col = d->units[at_byte(d, t)].col;
    uint64_t *origin = &l->answer.top.hscroll_cols;
    if (*origin > col)
        *origin = col;
    else if (col - *origin >= l->columns)
        *origin = col - l->columns + 1;
    return true;
}

static bool emit_row(layout *l, picture *p, size_t *credit)
{
    const picture *old = &l->pictures[l->active];
    uint32_t i = l->fill;
    const row_slot *prior = i < old->real ? &old->directory[i] : NULL;
    row_plan r = l->relabel_only || l->decorate_only
        ? (row_plan){.cert = prior->cert, .lo = prior->lo, .hi = prior->hi, .draw = prior->draw}
        : l->band[l->top + i];
    if (l->share_prefix && !l->relabel_only) {
        uint64_t edit = l->input.change.off;
        l->share_prefix = prior && edit > prior->hi && prior->cert.byte == r.cert.byte &&
                          prior->cert.next == r.cert.next && same_marks(l, old, r.cert);
    }
    bool share = l->share_prefix || l->relabel_only ||
        (l->decorate_only && old->paint == l->input.paint.serial && same_marks(l, old, r.cert));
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
        display_line *d = load_line(l, r.cert.line_start, true, r.cert.approximate, credit);
        uint64_t origin = l->answer.top.hscroll_cols;
        uint64_t edge = origin + minimum(l->columns, UINT64_MAX - origin);
        if (!d || !summaries(l, d, l->wrap ? UINT64_MAX : edge, 0, credit))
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
    uint64_t prefix = i && p->directory[i - 1].prefix_hi > hi ? p->directory[i - 1].prefix_hi : hi;
    p->directory[i] = (row_slot){r.cert, share ? prior->lo : r.lo, hi, prefix,
                                 share ? prior->draw : r.draw, slot};
    l->row_started = false;
    l->cell = 0;
    ++l->fill;
    return true;
}

layout_result layout_step(layout *l, size_t credit, viewport_answer *answer, layout_view *view)
{
    if (!l || l->closed)
        return LAYOUT_STALE;
    if (!credit)
        return LAYOUT_MORE;
    retire_reader(l);
    l->indexed = false;
    credit = (size_t)minimum(credit, minimum(l->limits.quantum, UTF8_GRAPHEME_BUDGET));
    /* G1's UI slice cap, cited with the landed decoder grant in utf8.h. */
    l->deadline = os_now_ns() + UINT64_C(500000);
    do {
        picture *p = candidate(l);
        switch (l->phase) {
        case PH_IDLE:
            return LAYOUT_STALE;
        case PH_MOTION: {
            if (l->rank_wait)
                return LAYOUT_MORE;
            viewport_port port = {.ctx = l, .query = provider};
            viewport_progress progress = viewport_motion_step(l->motion, &port, &credit, &l->answer);
            if (progress != VP_DONE) {
                l->rank_wait = progress == VP_WAIT;
                goto yield;
            }
            if (!viewport_plan(l->answer.top, l->frame.width_px, l->frame.height_px, l->frame.row_px,
                               &l->frame) || l->frame.layout_rows > l->limits.rows) {
                l->error = LAYOUT_CAPACITY;
                goto yield;
            }
            l->band_follow = follow_action(l->input.intent.action);
            l->band_point = l->band_follow ? l->answer.selection.caret : l->answer.top.byte;
            l->origin_distance = UINT64_MAX;
            l->middle = l->frame.layout_rows ? l->frame.layout_rows - 1 : 0;
            l->band_phase = BAND_TARGET;
            l->group_active = false;
            l->fill = 0;
            l->cell = 0;
            l->row_started = false;
            l->style_end = 0;
            p->real = 0;
            l->share_prefix = false;
            const picture *old = &l->pictures[l->active];
            bool same_picture = old->view.serial && key_equal(l->input.intent.key, old->view.key) &&
                same_geometry(l->input.geometry, old->geometry) &&
                l->answer.top.byte == old->answer.top.byte && frame_equal(l->frame, old->view.frame) &&
                l->answer.top.hscroll_cols == old->answer.top.hscroll_cols;
            l->relabel_only = same_picture && l->input.update == LAYOUT_RELABEL && same_paint(l, old);
            l->decorate_only = same_picture && l->input.update == LAYOUT_DECORATE && !l->band_follow;
            l->phase = l->frame.layout_rows && l->columns ? PH_BAND : PH_VALIDATE;
            if ((l->relabel_only || l->decorate_only) && old->real) {
                p->real = old->real;
                l->phase = PH_RANK;
            }
            break;
        }
        case PH_BAND:
            if (!make_band(l, &credit))
                goto yield;
            l->phase = PH_PLACE;
            break;
        case PH_PLACE:
            --credit;
            place(l);
            if (!viewport_plan(l->answer.top, l->frame.width_px, l->frame.height_px, l->frame.row_px,
                               &l->frame))
                return LAYOUT_CAPACITY;
            p->real = (uint32_t)minimum(l->frame.layout_rows, l->last - l->top);
            l->phase = PH_REVEAL;
            break;
        case PH_REVEAL: {
            if (!reveal_horizontal(l, &credit))
                goto yield;
            const picture *prior = &l->pictures[l->active];
            l->share_prefix = consecutive_edit(l, prior) && l->input.paint.serial == prior->paint &&
                l->answer.top.hscroll_cols == prior->answer.top.hscroll_cols &&
                l->input.intent.key.geometry == prior->view.key.geometry &&
                same_geometry(l->input.geometry, prior->geometry) &&
                l->answer.top.byte == prior->answer.top.byte &&
                frame_equal(l->frame, prior->view.frame);
            l->phase = PH_RANK;
            break;
        }
        case PH_RANK: {
            viewport_evidence evidence;
            if (!logical(l, READ_RANK, l->answer.top.byte, &credit, &evidence))
                goto yield;
            l->exact = evidence.exact;
            l->rank = evidence.count;
            l->phase = PH_EMIT;
            break;
        }
        case PH_EMIT:
            if (l->fill < p->real) {
                if (!emit_row(l, p, &credit))
                    goto yield;
            } else if (l->fill < l->frame.layout_rows) {
                uint32_t slot = writable_slot(l, l->fill);
                while (credit && l->cell < l->input.geometry.cols) {
                    --credit;
                    store_cell(l, slot, l->cell++, blank_cell(), (layout_hit){.kind = LAYOUT_EOL});
                }
                if (l->cell == l->input.geometry.cols) {
                    ++l->fill;
                    l->cell = 0;
                }
            } else {
                l->phase = PH_VALIDATE;
            }
            break;
        case PH_VALIDATE:
            if (mapped(l) && !read_async(l, READ_VALIDATE, 0, 0))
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
        return LAYOUT_MORE;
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

bool layout_row_at(const layout_view *v, uint32_t row, layout_row *out)
{
    if (!v || !v->owner || !out)
        return false;
    const layout *l = v->owner;
    const picture *p = &l->pictures[l->active];
    if (!view_equal(p, v)) {
        p = &l->pictures[1 - l->active];
        if (l->phase != PH_CANDIDATE || !view_equal(p, v))
            return false;
    }
    if (row >= p->real)
        return false;
    row_slot s = p->directory[row];
    size_t off = (size_t)s.slot * l->limits.cols;
    *out = (layout_row){s.cert, l->cells + off, l->hits + off};
    return true;
}

bool layout_hit_at(const layout_view *v, viewport_key current, int64_t x_q8, int64_t y_q8,
                   uint64_t *byte, bool *trailing)
{
    if (!v || !v->owner || !byte || !trailing || !key_equal(v->key, current))
        return false;
    const layout *l = v->owner;
    const picture *p = &l->pictures[l->active];
    uint32_t y, within;
    if (!view_equal(p, v) || x_q8 < 0 || x_q8 >= (int64_t)v->frame.width_px * RENDER_Q8_ONE ||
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
    l->active = 1 - l->active;
    layout_cancel(l);
    return true;
}

layout_result layout_close(layout *l)
{
    if (!l || l->closed)
        return LAYOUT_READY;
    layout_cancel(l);
    release_picture(&l->pictures[l->active]);
    if (l->io == IO_ABANDONED)
        return LAYOUT_MORE;
    l->closed = true;
    return LAYOUT_READY;
}
