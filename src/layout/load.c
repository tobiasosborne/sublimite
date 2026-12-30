#include "layout/private.h"

#include <string.h>

enum { GRID = VIEWPORT_GRID_BYTES, SPAN = VIEWPORT_DISPLAY_MAX };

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

void layout_load_retire(layout *l)
{
    if ((l->io != IO_ACTIVE && l->io != IO_ABANDONED) ||
        !work_handle_finished(l->reader, l->handle))
        return;
    piece_snapshot_release(l->job.source.snapshot);
    l->io = l->io == IO_ACTIVE && l->job.attempt == l->attempt ? IO_COMPLETE : IO_IDLE;
}

void layout_load_abandon(layout *l)
{
    if (l->io == IO_ACTIVE) {
        work_cancel(l->reader, l->handle);
        l->io = IO_ABANDONED;
    } else if (l->io == IO_COMPLETE) {
        l->io = IO_IDLE;
    }
    layout_load_retire(l);
}

bool layout_load_read(layout *l, read_kind kind, uint64_t point, size_t length)
{
    layout_load_retire(l);
    if (l->io == IO_COMPLETE) {
        if (l->job.kind == kind && l->job.point == point && l->job.length == length &&
            (kind == READ_BYTES || l->job.source.rank_serial == l->input.source.rank_serial)) {
            if (l->job.result != LAYOUT_READY)
                l->error = l->job.result;
            return l->job.result == LAYOUT_READY;
        }
        l->io = IO_IDLE;
    }
    l->reader_wait = true;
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
        l->error = LAYOUT_CAPACITY;
        return false;
    }
    l->io = IO_ACTIVE;
    if (kind == READ_BYTES)
        METER(l, copied_bytes, length);
    else if (kind == READ_RANK || kind == READ_START)
        METER(l, rank_queries, 1);
    return false;
}

/* Return a validated slice covering point. The worker's slot is adopted
 * only after the acquire observation of physical completion. */
bool layout_load_window(layout *l, uint64_t point, size_t *credit, viewport_evidence *e)
{
    if (!*credit || point >= l->length)
        return false;
    if (mapped(l)) {
        uint64_t off = point - point % READER_BYTES;
        size_t len = (size_t)minimum(READER_BYTES, l->length - off);
        if (!layout_load_read(l, READ_BYTES, off, len))
            return false;
        *e = (viewport_evidence){.bytes = l->job.bytes, .off = off, .len = len};
        return true;
    }
    if (point < l->resident_off || point - l->resident_off >= l->resident_length) {
        size_t len = (size_t)minimum(*credit, READER_BYTES);
        uint64_t off = point - point % len;
        len = (size_t)minimum(len, l->length - off);
        l->error = copy_extent(l->input.source, off, len, l->resident, NULL);
        if (l->error != LAYOUT_READY)
            return false;
        l->resident_off = off;
        l->resident_length = len;
        METER(l, copied_bytes, len);
        *credit -= len;
    }
    *e = (viewport_evidence){.bytes = l->resident, .off = l->resident_off, .len = l->resident_length};
    return true;
}

static bool fill_window(layout *l, uint64_t off, uint8_t *dst, uint32_t *used,
                        uint32_t need, size_t *credit, bool probe)
{
    while (*used < need) {
        viewport_evidence e;
        uint64_t point = off + *used;
        if (!layout_load_window(l, point, credit, &e) || !*credit)
            return false;
        size_t at = (size_t)(point - e.off);
        size_t n = (size_t)minimum(need - *used, minimum(*credit, e.len - at));
        memcpy(dst + *used, e.bytes + at, n);
        *used += (uint32_t)n;
        *credit -= n;
        if (probe)
            METER(l, raw_bytes, n);
    }
    return true;
}

bool layout_load_logical(layout *l, read_kind kind, uint64_t point, size_t *credit, viewport_evidence *e)
{
    if (!*credit)
        return false;
    if (mapped(l)) {
        if (!layout_load_read(l, kind, point, 0))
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

static grid_seam *cached_grid(layout *l, uint64_t grid)
{
    grid_seam *saved = &l->seams[(grid / GRID) % l->seam_slots];
    if (saved->attempt != l->attempt || saved->grid != grid)
        *saved = (grid_seam){.attempt = l->attempt, .grid = grid};
    return saved;
}

/* Raw discovery has proved the preceding grid block contains no LF. */
static bool aligned_grid(layout *l, size_t *credit, uint64_t *cut)
{
    load_cursor *c = &l->load;
    grid_seam *saved = cached_grid(l, c->grid);
    saved->empty = true;
    if (saved->aligned) {
        if (!*credit)
            return false;
        --*credit;
        *cut = saved->cut;
        memcpy(c->halo, saved->bytes, sizeof c->halo);
        return true;
    }
    uint64_t start = c->grid - HALO;
    uint32_t n = (uint32_t)minimum(sizeof c->halo, l->length - start);
    if (!fill_window(l, start, c->halo, &c->halo_count, n, credit, true) || !*credit)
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
    saved->aligned = true;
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
    c->scan = byte;
    c->tail_cr = false;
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
    d->loaded = l->wrap ? (uint32_t)(end - d->byte) : 0;
    METER(l, line_stages, 1);
    d->units[0] = (cluster){0};
    l->load.phase = LOAD_IDLE;
}

static bool contains_line(const display_line *d, uint64_t t)
{
    return d->ready && t >= d->byte && t < d->next;
}

display_line *layout_load_at(layout *l, uint64_t byte)
{
    for (size_t i = 0; i < LINE_BANKS; ++i) {
        if (contains_line(&l->lines[i], byte)) {
            l->replacement = (uint32_t)(1 - i);
            return &l->lines[i];
        }
    }
    return NULL;
}

static display_line *line_bank(layout *l)
{
    display_line *d = &l->lines[l->replacement];
    l->replacement = 1 - l->replacement;
    if (l->table.line == d)
        l->table = (row_table){0};
    *d = (display_line){.bytes = d->bytes, .units = d->units, .starts = d->starts};
    return d;
}

static const uint8_t *last_lf(const uint8_t *p, size_t n)
{
    const uint8_t *last = NULL, *end = p + n;
    while ((p = memchr(p, '\n', n))) {
        last = p++;
        n = (size_t)(end - p);
    }
    return last;
}

/* Seek by reverse raw blocks, then stage the canonical display line.
 * Successors already have a proved start from the preceding line. */
display_line *layout_load_line(layout *l, uint64_t t, bool known, bool synthetic, size_t *credit)
{
    load_cursor *c = &l->load;
    if (c->phase == LOAD_IDLE) {
        display_line *d = layout_load_at(l, t);
        if (d)
            return d;
        d = line_bank(l);
        *c = (load_cursor){.line = d, .target = t, .scan = t,
                           .grid = t - t % GRID, .phase = LOAD_REVERSE};
        if (c->grid == l->length && c->grid)
            c->grid -= GRID;
        if (known || !t)
            start_raw(l, t, known && synthetic);
    }
    display_line *d = c->line;
    while (*credit && c->phase != LOAD_IDLE) {
        viewport_evidence e;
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
            if (c->grid && c->scan <= c->grid && cached_grid(l, c->grid)->empty) {
                --*credit;
                c->scan = floor;
                break;
            }
            if (!layout_load_window(l, c->scan - 1, credit, &e) || !*credit)
                return NULL;
            uint64_t stop = c->scan > c->grid && c->grid ? c->grid : floor;
            size_t n = (size_t)minimum(*credit, minimum(c->scan - stop, c->scan - e.off));
            const uint8_t *p = e.bytes + (c->scan - e.off - n);
            const uint8_t *lf = last_lf(p, n);
            c->scan -= n;
            *credit -= n;
            METER(l, raw_bytes, n);
            if (lf)
                start_raw(l, c->scan + (uint64_t)(lf - p) + 1, false);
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
        case LOAD_RAW: {
            if (c->scan == l->length) {
                seal_line(l, c->scan, UINT64_MAX, false, false);
                break;
            }
            if (c->scan == c->grid) {
                c->phase = LOAD_RAW_SEAM;
                c->halo_count = 0;
                break;
            }
            uint64_t limit = minimum(c->grid, l->length);
            bool empty = c->grid < l->length && c->scan >= c->grid - GRID &&
                         cached_grid(l, c->grid)->empty;
            if (empty && !l->wrap) {
                --*credit;
                c->scan = limit;
                break;
            }
            if (!layout_load_window(l, c->scan, credit, &e) || !*credit)
                return NULL;
            size_t at = (size_t)(c->scan - e.off);
            const uint8_t *p = e.bytes + at;
            size_t n = (size_t)minimum(*credit, minimum(e.len - at, limit - c->scan));
            const uint8_t *lf = empty ? NULL : memchr(p, '\n', n);
            size_t len = lf ? (size_t)(lf - p) : n;
            size_t inspected = len + (lf != NULL);
            *credit -= inspected;
            if (!empty)
                METER(l, raw_bytes, inspected);
            ASSERT(c->scan - d->byte + len <= SPAN);
            if (l->wrap)
                memcpy(d->bytes + (c->scan - d->byte), p, len);
            if (len)
                c->tail_cr = p[len - 1] == '\r';
            c->scan += len;
            if (lf) {
                uint64_t end = c->scan - c->tail_cr;
                seal_line(l, end, ++c->scan, true, false);
            }
            break;
        }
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
                    if (l->wrap)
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

/* A certified clip row already proves its end. Reload only the
 * prefix needed by column lookup or paint when its bank was evicted. */
display_line *layout_load_clip(layout *l, row_plan r)
{
    display_line *d = layout_load_at(l, r.cert.byte);
    if (!d) {
        d = line_bank(l);
        d->byte = r.cert.byte;
        d->end = r.cert.end;
        d->next = r.cert.next;
        d->hi = r.hi;
        d->synthetic = r.cert.approximate;
        d->newline = r.cert.newline;
        d->next_synthetic = r.next_synthetic;
        d->ready = true;
        d->units[0] = (cluster){0};
    }
    return d;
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
bool layout_load_clusters(layout *l, display_line *d, uint64_t column, uint64_t byte, size_t *credit)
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
        uint32_t need = d->offset + (uint32_t)minimum(end - d->offset, 4);
        if (!fill_window(l, d->byte, d->bytes, &d->loaded, need, credit, false))
            return false;
        size_t n = d->loaded - d->offset;
        const uint8_t *p = d->bytes + d->offset;
        bool ascii = d->offset == u->byte && p[0] < 0x80 && (n == 1 || p[1] < 0x80);
        if (!pay(ascii ? 1 : (size_t)minimum(n, 4), &d->paid, credit))
            return false;
        size_t used = 1;
        int width = 1;
        int result = ascii ? UTF8_G_END : utf8_cluster_step(&d->segment, p, n, 1, d->loaded == end, &used, &width);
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
