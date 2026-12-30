#ifndef LAYOUT_PRIVATE_H
#define LAYOUT_PRIVATE_H

#include "layout/layout.h"

#include "os/os.h"
#include "utf8/utf8.h"

/* One request goes through the files in this order. load.c reads the text,
 * finds the display lines and decodes their clusters. plan.c breaks lines
 * into rows and chooses the rows of the picture. emit.c turns those rows
 * into cells and hits. layout.c owns the storage, the request and the
 * pictures, and drives the other three. */

#ifdef LAYOUT_TEST_HOOKS
#include "layout/layout_test.h"
#define METER(l, field, n) ((l)->meter.field += (n))
#else
#define METER(l, field, n) ((void)0)
#endif

enum { PICTURES = 3, LINE_BANKS = 2, HALO = 3, READER_BYTES = UTF8_GRAPHEME_BUDGET };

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

typedef struct row_start {
    uint32_t unit, draw;
} row_start;

typedef struct display_line {
    uint8_t *bytes;
    cluster *units;
    row_start *starts;
    uint64_t byte, end, next, hi;
    uint32_t count, offset, loaded, leading, rows, indent;
    size_t paid;
    utf8_cseg segment;
    bool ready, synthetic, newline, full, planned, next_synthetic;
} display_line;

typedef struct entry {
    uint32_t next, draw;
} entry;

typedef struct row_plan {
    viewport_row_cert cert;
    uint64_t hi, draw;
    bool next_synthetic;
} row_plan;

typedef struct row_slot {
    viewport_row_cert cert;
    uint64_t hi, draw;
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
    bool empty, aligned;
} grid_seam;

typedef enum { LOAD_IDLE, LOAD_REVERSE, LOAD_REVERSE_SEAM, LOAD_RAW, LOAD_RAW_SEAM } load_phase;
typedef struct load_cursor {
    load_phase phase;
    display_line *line;
    uint64_t target, scan, grid;
    uint32_t halo_count;
    uint8_t halo[2 * HALO];
    bool tail_cr;
} load_cursor;

typedef enum { TABLE_PREP, TABLE_FIT, TABLE_FIRST, TABLE_STARTS } table_phase;
typedef struct row_table {
    display_line *line;
    table_phase phase;
    uint32_t index, right;
} row_table;

typedef enum { PH_IDLE, PH_MOTION, PH_BAND, PH_PLACE, PH_REVEAL, PH_RANK, PH_EMIT,
               PH_VALIDATE, PH_CANDIDATE } layout_phase;
typedef enum { BAND_TARGET, BAND_BEFORE, BAND_AFTER } band_phase;
typedef enum { PORT_IDLE, PORT_LOCATE, PORT_BOUNDARY, PORT_PROJECT } port_phase;
typedef struct port_cursor {
    viewport_request request;
    port_phase phase;
    uint64_t byte, distance;
    bool trailing, backward, synthetic;
    row_plan plan;
} port_cursor;

struct layout {
#ifdef LAYOUT_TEST_HOOKS
    layout_meter meter;
#endif
    /* The request. */
    layout_limits limits;
    viewport_motion *motion;
    layout_input input;
    viewport_answer answer;
    viewport_frame frame;
    uint64_t serial, attempt, length, deadline;
    uint32_t gutter, columns, wrap;
    layout_phase phase;
    layout_result error;
    bool rank_wait, closed;

    /* load.c */
    work_pool *reader;
    io_state io;
    work_handle handle;
    read_job job;
    uint8_t resident[READER_BYTES];
    uint64_t resident_off;
    size_t resident_length;
    bool indexed, reader_wait;
    display_line lines[LINE_BANKS];
    uint32_t replacement;
    load_cursor load;
    grid_seam *seams;
    size_t seam_slots;

    /* plan.c */
    row_table table;
    entry *entries;
    port_cursor port;
    row_plan *band;
    band_phase band_phase;
    uint32_t middle, first, last, top;
    uint32_t group_written;
    bool band_follow;

    /* emit.c */
    uint32_t fill, cell, unit, part, part_end, cursor_cell;
    uint64_t rank, style_end, paint_origin;
    render_cell style, ink;
    bool exact, share_prefix, reuse_rows, row_started, ink_ready;

    /* The displayed picture, the one displayed before it and the candidate,
     * in turn. A row stands at the same index in one of PICTURES planes of
     * cells and hits, and pictures share the rows they have in common. */
    picture pictures[PICTURES];
    uint32_t active;
    render_cell *cells;
    layout_hit *hits;
};

static inline uint64_t minimum(uint64_t a, uint64_t b) { return a < b ? a : b; }

static inline bool key_equal(viewport_key a, viewport_key b)
{
    return a.buffer == b.buffer && a.text == b.text && a.geometry == b.geometry;
}

static inline picture *candidate(layout *l) { return &l->pictures[(l->active + 1) % PICTURES]; }
static inline const picture *past(const layout *l) { return &l->pictures[(l->active + 2) % PICTURES]; }

static inline bool fault_clear(const piece_backing *backing)
{
    uint64_t epoch;
    return !backing || (os_fault_poll(backing->fault, &epoch) == OS_OK && !epoch);
}

static inline bool mapped(const layout *l)
{
    return piece_view_backing(piece_snapshot_view(l->input.source.snapshot)) != NULL;
}

static inline bool owns(viewport_row_cert r, uint64_t t, bool trailing)
{
    bool shared_start = r.continuation || r.approximate;
    return t >= r.byte && (t < r.next || (trailing && t == r.next && r.end == r.next)) &&
           !(trailing && t == r.byte && shared_start);
}

/* Return the cluster containing byte, or the boundary at drawable end. */
static inline uint32_t at_byte(const display_line *d, uint64_t byte)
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

/* Work that spends *credit returns false, NULL or VP_MORE when it is gone or
 * the reader has to be waited for. Call again with the same arguments. A
 * failure is in l->error. */

/* Take back a finished reader, or give up what it reads. */
void layout_load_retire(layout *);
void layout_load_abandon(layout *);
/* True once the reader has done just this. Its result is in l->job. */
bool layout_load_read(layout *, read_kind, uint64_t point, size_t length);
/* Validated bytes covering point, lent until the next load call. */
bool layout_load_window(layout *, uint64_t point, size_t *credit, viewport_evidence *);
/* READ_RANK of a byte or READ_START of a line, exact only where it is indexed. */
bool layout_load_logical(layout *, read_kind, uint64_t point, size_t *credit, viewport_evidence *);
/* The display line holding byte. If known, byte is its start, and synthetic
 * says whether a grid cut made it. The line lasts until two others are loaded. */
display_line *layout_load_line(layout *, uint64_t byte, bool known, bool synthetic, size_t *credit);
/* The line of a planned clip row, and the one holding byte if loaded, else NULL. */
display_line *layout_load_clip(layout *, row_plan);
display_line *layout_load_at(layout *, uint64_t byte);
/* Decode clusters from the line's start until one is at both column and byte. */
bool layout_load_clusters(layout *, display_line *, uint64_t column, uint64_t byte, size_t *credit);

/* The port of viewport's motion: rows, columns, bytes and line ranks. */
viewport_progress layout_plan_query(void *layout, const viewport_request *, size_t *credit,
                                    viewport_evidence *);
/* Plan the rows on both sides of the answered place into l->band, choose
 * l->top among them, and scroll a clipped row to its caret. */
bool layout_plan_band(layout *, size_t *credit);
void layout_plan_place(layout *);
bool layout_plan_reveal(layout *, size_t *credit);

/* Write row l->fill of the candidate, or share the displayed picture's. */
bool layout_emit_row(layout *, picture *candidate, size_t *credit);

#endif
