#ifndef APP_PAINT_H
#define APP_PAINT_H

#include "font/font_async.h"
#include "layout/layout.h"
#include "render/render.h"
#include "tabs/tabs.h"

/* One UI thread, one painter and one dedicated layout owner per window.
 * Keep the arena and painter alive through layout, font and render close.
 * The layout owners of different windows may share a navigation reader. */
typedef struct app_paint app_paint;

typedef enum app_paint_notice {
    APP_PAINT_NOTICE_NONE, APP_PAINT_SAVE_FAILED, APP_PAINT_DISK_CHANGED,
    APP_PAINT_SAVED_IN_PLACE
} app_paint_notice;

typedef struct app_paint_status {
    uint64_t caret;
    const char *which; /* "2/3", in front of the position, or NULL; as message */
    bool page; /* no text but an empty page: no position and no caret */
    uint64_t line, column; /* one-based caller facts; omit to use visible layout evidence */
    bool modified;
    app_paint_notice notice;
    const char *message; /* UTF-8 in place of notice, or NULL; lives as long as tabs */
    const char *narrow; /* in place of a message that does not fit, or NULL to cut it; as message */
} app_paint_status;

typedef struct app_paint_frame {
    viewport_intent intent; /* committed key, rebased origin, snapped selection */
    layout_source source;
    uint64_t previous_text; /* text serial immediately before change */
    edit_change change; /* nonzero revision if the envelope is known */
    const tabs *tabs; /* title by buffer owner; NULL draws an empty strip */
    app_paint_status status;
    uint32_t gutter_cols, tab_cols, margin_rows;
    uint64_t input_first, input_last; /* both zero for an input-free frame */
} app_paint_frame;

typedef struct app_paint_result {
    layout_result layout;
    render_rc render; /* consulted once layout is READY */
    render_need need;
    render_frame_id frame; /* nonzero on render acceptance */
    viewport_answer answer; /* the accepted frame's */
    bool retry_pressure; /* accepted changes may have released a visible glyph */
    bool whole_message; /* the accepted frame's status row holds all of status.message */
} app_paint_result;

typedef enum app_paint_hit_kind {
    APP_PAINT_NOWHERE, APP_PAINT_TAB, APP_PAINT_TEXT, APP_PAINT_GUTTER
} app_paint_hit_kind;

typedef struct app_paint_hit {
    app_paint_hit_kind kind;
    viewport_key key;
    uint64_t tab; /* stable tab owner */
    uint64_t byte, lo, hi; /* raw boundary and cluster interval; absent gutter byte is UINT64_MAX */
    bool trailing; /* row-seam affinity for viewport */
    viewport_anchor top; /* of the picture it was found in */
} app_paint_hit;

/* Prepay the largest configured grid, including both chrome rows and
 * the extra text row. Pass the same font caps the caller uses at font open.
 * A cell/slot shortfall is RENDER_CAPACITY with required and supported
 * counts in need. Failure preserves the arena and out. */
render_rc app_paint_open(base_arena *, layout *, const render_limits *, const font_async_caps *,
                         app_paint **, render_need *);
font_async_sources app_paint_font_sources(app_paint *);
render_image_state app_paint_identity(void *, render_generation, uint32_t slot, render_image_id *);

/* Stage a binding with one overscan row and two fixed chrome rows.
 * Sheet slots start at zero and runtime slots immediately follow the sheet.
 * Rebind before beginning after resize or a font replacement. */
render_rc app_paint_bind(app_paint *, render *, font_async *, const render_binding *, render_need *);

/* Begin or supersede. The painter holds the snapshot while work is pending.
 * Validation context follows layout's contract. The tab set lives and stays
 * unchanged through acceptance, cancellation or the next successful begin.
 * A new action needs a new intent serial. To repair chrome, ink or rank
 * for a presented intent, reuse its key and serial. */
layout_result app_paint_begin(app_paint *, const app_paint_frame *);
/* Lay the begun frame out, no more: nothing is submitted. On READY the
 * answer is the intent's, true whether its frame is ever painted or not.
 * The caller may install it and begin the next intent from it, which
 * supersedes the frame, or go on to app_paint_step, which submits it.
 * Other results are as in app_paint_step. */
layout_result app_paint_layout(app_paint *, size_t credit, viewport_answer *);
/* Advance once. MORE is runnable. On layout WAIT, service the shared reader
 * wake or supply a newer rank snapshot with begin. On render WAIT/BUSY,
 * route feedback and step again, or supersede with a newer committed frame.
 * STALE can retry immediately when the paint or renderer ancestry changed.
 * If layout reports CONFLICT with a frame, a backing fault raced acceptance. */
app_paint_result app_paint_step(app_paint *, size_t credit);
/* After a shared reader wake, step every painter on it before sleeping. */
bool app_paint_step_all(app_paint *const *, size_t count, size_t credit, app_paint_result *);
/* Release pending work before closing layout. Keep owed input for a new begin. */
void app_paint_cancel(app_paint *);
/* Q8 physical window pixel coordinates against the picture on the screen:
 * the last accepted frame once the renderer reports it shown, until then
 * the one before. Text, gutter and key are that picture's, which the caller
 * brings to the present text; tabs are the accepted frame's. */
app_paint_hit app_paint_hit_at(const app_paint *, int64_t x_q8, int64_t y_q8);

#endif
