#ifndef LAYOUT_LAYOUT_H
#define LAYOUT_LAYOUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/base.h"
#include "edit/edit.h"
#include "piece/piece.h"
#include "render/render_types.h"
#include "viewport/viewport.h"
#include "work/work.h"

/* One UI owner serializes calls. Layout has three pictures: the candidate,
 * the displayed one, and the past one that was displayed before it and is
 * still on the screen until the renderer shows its successor. A view names
 * one of them by owner, serial and buffer/text/geometry key. It and what is
 * borrowed through it expire when its picture is replaced or retired: the
 * candidate by cancel or begin, the past one by the next layout_present.
 * Serial exhaustion retires the owner. */
typedef struct layout layout;
typedef enum {
    LAYOUT_READY, LAYOUT_MORE, LAYOUT_WAIT, LAYOUT_STALE, LAYOUT_CONFLICT, LAYOUT_CAPACITY
} layout_result;
typedef enum {
    LAYOUT_BIND, LAYOUT_EDIT, LAYOUT_REFLOW, LAYOUT_DECORATE, LAYOUT_RELABEL
} layout_update;

typedef struct layout_limits {
    uint32_t rows, cols; /* allocated source rows (including overscan), total cells across */
    size_t quantum;      /* maximum shared work credit per layout_step */
} layout_limits;
typedef struct layout_geometry {
    /* cols includes gutter and sidebar. For a gutter, gutter_cols is its
     * digit count. Layout adds four cells of inset and gap. Zero disables it.
     * wrap_cols == 0 selects clip and must agree with intent.origin.wrap. */
    uint32_t cols, wrap_cols, gutter_cols, sidebar_cols, tab_cols;
    uint32_t cell_px, row_px, width_px, height_px, margin_rows;
} layout_geometry;
typedef struct layout_source {
    piece_snapshot *snapshot;
    piece_validate_fn validate;
    void *ctx;
    uint64_t rank_serial;
} layout_source;

/* All callbacks run on the UI. Their context and the immutable printable
 * ASCII sheet stay valid through the last consumer of that paint serial.
 * style_run sets only fg/bg/attrs and returns the exclusive end in
 * (byte, limit]. glyph is the generation-bound adapter. It receives an
 * entire original cluster and sets only glyph_index/atlas_slot. Layout
 * supplies colours, attributes, advance, wide halves and hits. */
typedef struct layout_paint {
    void *ctx;
    uint64_t serial;
    const render_cell *ascii;
    uint64_t (*style_run)(void *, uint64_t byte, uint64_t limit, render_cell *style);
    void (*glyph)(void *, const uint8_t *cluster, size_t len, uint32_t width, render_cell *);
} layout_paint;

typedef struct layout_input {
    viewport_intent intent;
    layout_source source;
    layout_geometry geometry;
    layout_paint paint;
    layout_update update;
    edit_change change; /* EDIT only, the envelope from the previous committed text */
} layout_input;
typedef struct layout_view {
    const layout *owner;
    viewport_key key;
    uint64_t serial;
    viewport_frame frame;
    uint32_t rows, cols; /* rows includes padding, which the caller paints blank */
} layout_view;
typedef struct layout_hit {
    uint64_t lo, hi; /* relative to cert.byte for TEXT, absolute otherwise. UINT64_MAX has no target. */
    uint32_t part, width; /* full original cell interval, even when clipped */
    enum { LAYOUT_TEXT, LAYOUT_INDENT, LAYOUT_GUTTER, LAYOUT_EOL } kind;
} layout_hit;
typedef struct layout_row {
    viewport_row_cert cert;
    const render_cell *cells;
    const layout_hit *hits;
} layout_row;

/* Prepay all storage in a caller-owned arena. On failure roll back and
 * leave out untouched. The caller keeps the arena and the dedicated
 * work_pool_init(reader,1,0) reader alive through close. This pool is
 * shared by layout owners and independent of application bulk work. */
layout_result layout_open(base_arena *, layout_limits, work_pool *navigation_reader, layout **);

/* Copy and retain the input. Snapshot bytes and paint/validation contexts
 * stay valid through private work, publication and any physical reader
 * retirement. Invalid or oversized input preserves the displayed view.
 * EDIT carries a consecutive change and an already rebased origin. The first
 * EDIT after a BIND of new text rebuilds all rows. Supply a caret on a cluster
 * edge (A34). An interior caret paints on its containing cluster.
 * RELABEL for a suspended rank request requires the same key and intent serial
 * and a strictly larger rank_serial, or returns STALE. RELABEL repeats the
 * request's action. Once its frame is presented, relabel with RESTORE and the
 * answer's top and selection. A repeated follow command would bring a
 * scrolled-off caret back. */
layout_result layout_begin(layout *, const layout_input *);

/* Advance by up to the shared credit and the admitted quantum. Zero credit
 * does no text work, but may retire a finished reader. Outputs are written
 * only on READY. MORE means call again now.
 * WAIT means wait for the navigation reader, a newer rank
 * observation via RELABEL, or a superseding begin. After a wake of a shared
 * reader, step every layout on it. Both retain cursors
 * and candidate storage. STALE/CONFLICT/CAPACITY preserve the accepted view. */
layout_result layout_step(layout *, size_t credit, viewport_answer *, layout_view *candidate);

/* Read a certified real row from a candidate, displayed or past view.
 * Padding has no certificate. A borrow lasts through nonreentrant UI
 * read/submit preparation. On false the output is unchanged. */
bool layout_row_at(const layout_view *, uint32_t row, layout_row *);

/* Resolve a hit against the displayed or the past picture, using its saved
 * clip-local Q8 transform. expected must be the view's key: pass the current
 * one to refuse any other text, or the view's own to get a byte in the text
 * of that picture. Reject expired views, candidates, chrome without a hit,
 * padding, and out-of-clip coordinates. Outputs are written only on success. */
bool layout_hit_at(const layout_view *, viewport_key expected,
                   int64_t x_q8, int64_t y_q8, uint64_t *byte, bool *trailing);

/* Commit an authenticated READY candidate after accepting its submit.
 * Refusal leaves the last displayed publication live. Cancel or begin again
 * after a refusal due to a backing fault. */
bool layout_present(layout *, const layout_view *accepted);

/* Discard private work, preserving the displayed view. A cancelled
 * reader keeps its argument, slab and snapshot until physical retirement. */
void layout_cancel(layout *);

/* Retire the owner. WAIT requires a reader wake and another check.
 * Only READY lets the caller release or rewind the arena. */
layout_result layout_close(layout *);

#endif
