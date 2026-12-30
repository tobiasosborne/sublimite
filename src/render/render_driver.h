#ifndef RENDER_DRIVER_H
#define RENDER_DRIVER_H

/* Owner-side interface. The app uses render.h. */
#include <stdatomic.h>
#include "render/render.h"

/* An accepted packet, including its binding. Read-only until the claim is
 * released. Cells concatenate all complete rows in run order. The overscan row,
 * with overscan_count cells, follows the last run when overscan_dirty; pad its
 * absent columns with the surface background. RGB on REPLACE is tightly packed
 * RGB32 with stride region.width; KEEP and REMOVE carry none. Tile offsets
 * index packed R8 rows with stride delta.width; clip sampling to width and
 * height. sheet is present on the first full packet of its epoch. areas are the
 * rectangles that change whatever the rows do: the layers, the old and the new
 * clip, the old and the new region, or the whole client. damage is their
 * bounding rectangle. */
enum { RENDER_AREAS = 5 };
typedef struct render_packet {
    render_frame_id id;
    render_offer offer;
    render_binding binding;
    const render_sheet *sheet;
    render_rect damage, region, areas[RENDER_AREAS];
    const render_strip *runs;
    const render_cell *cells;
    const uint32_t *region_rgb;
    const render_delta *deltas;
    const uint8_t *r8;
    size_t overscan_count, tiles, area_count;
} render_packet;

typedef struct render_scene render_scene;
typedef struct render_resident { uint32_t version, width, height, frame; } render_resident;

/* Borrowed until the next apply or quiescence. cells are dense including the
 * extra row. Row and line flags hold the number of the last frame that changed
 * a source row or a pixel line of the client: a line without this packet's
 * frame looks as it did in the frame before, so a backend that keeps its pixels
 * may leave it. Damage bounds the changed lines. region_rgb is tightly packed
 * and meaningful for a nonempty region. */
typedef struct render_scene_view {
    const render_cell *cells;
    const render_resident *installed;
    const uint32_t *row_frames, *line_frames, *region_rgb;
    render_rect damage, region;
} render_scene_view;
/* The byte pointer is the tile's first byte: delta.offset is already applied. */
typedef render_rc (*render_install)(void *, size_t slot, render_delta, const uint8_t *);

/* Bytes of the largest tile of a cell size: the slot stride of a dense atlas.
 * False on overflow, which an applied binding cannot cause. */
static inline bool render_tile_capacity(uint32_t cell_width, uint32_t cell_height, size_t *bytes)
{
    return !__builtin_mul_overflow((size_t)cell_width * RENDER_TILE_MAX_SPAN, cell_height, bytes);
}

typedef enum render_command_state {
    RENDER_COMMAND_EMPTY, RENDER_COMMAND_READY, RENDER_COMMAND_TAKEN
} render_command_state;

typedef struct render_driver_port {
    _Atomic render_command_state command;
    const render_packet *packet;
    const os_wake *wake, *ui_wake;
    render_scene *scene;
    render_rc (*apply)(render_scene *, const render_packet *, render_install, void *, render_scene_view *);
    render_feedback feedback; /* UI mailbox view, installed during open; its rule is below at
                               * render_driver_ops */
} render_driver_port;

/* The owner drains the command wake, then claims READY once; it may read the
 * packet only after the claim. The UI can take back READY, while TAKEN belongs
 * to the owner. Keep the claim across retries and until every worker using the
 * packet has physically finished. Release exactly once and read the packet no
 * more. The release wakes the UI to recheck a quiesce; that wake is not
 * evidence. */
static inline const render_packet *render_driver_take(render_driver_port *p)
{
    render_command_state expected = RENDER_COMMAND_READY;
    if (!atomic_compare_exchange_strong_explicit(&p->command, &expected, RENDER_COMMAND_TAKEN,
                                                  memory_order_acquire, memory_order_relaxed)) return NULL;
    return p->packet;
}

static inline void render_driver_release(render_driver_port *p)
{
    const os_wake *wake = p->ui_wake;
    ASSERT(atomic_load_explicit(&p->command, memory_order_relaxed) == RENDER_COMMAND_TAKEN);
    atomic_store_explicit(&p->command, RENDER_COMMAND_EMPTY, memory_order_release);
    os_wake_signal(wake);
}

static inline bool render_driver_borrowed(const render_driver_port *p)
{
    return atomic_load_explicit(&p->command, memory_order_acquire) == RENDER_COMMAND_TAKEN;
}

static inline bool render_has_slot(render_slot_range r, uint32_t slot)
{
    return slot >= r.first && slot - r.first < r.count;
}
/* Dense destination of a slot already checked against the binding. */
static inline size_t render_atlas_index(const render_binding *b, uint32_t slot)
{
    return render_has_slot(b->sheet, slot) ? slot - b->sheet.first :
        (size_t)b->sheet.count + (slot - b->runtime.first);
}

/* Shared ink lookup. A right half samples its left owner with a cell
 * offset. A false result contributes zero ink and keeps the footprint.
 * Call with a checked cell index in the applied binding. */
static inline bool render_scene_ink(const render_scene_view *s, const render_binding *b,
                                    size_t index, size_t *slot, uint32_t *x)
{
    bool right = (s->cells[index].attrs & RENDER_ATTR_WIDE_RIGHT) != 0;
    render_cell owner = s->cells[index - (size_t)right];
    *x = right ? b->cell_width : 0;
    if (owner.atlas_slot == RENDER_NO_SLOT) return false;
    *slot = render_atlas_index(b, owner.atlas_slot);
    render_resident v = s->installed[*slot];
    return v.version == owner.glyph_index && *x < v.width;
}

typedef enum render_quiescence { RENDER_RETIRE_FRAME, RENDER_STOP_EPOCH } render_quiescence;

/* The service calls query_caps, open, quiesce and close, all on the UI. It
 * never calls bind, consume or poll: the driver starts its own owner thread
 * during open, and that owner runs them for each packet it takes.
 *
 * query_caps and open: a terminal open error releases any partial native
 * resources. MORE retries when runnable, WAIT after the UI wake. Set *state
 * before returning MORE or WAIT with anything held: close skips a driver whose
 * state is NULL.
 * bind sizes the atlas for a packet that carries a sheet and uploads nothing.
 * consume calls the port's apply before drawing, which installs the sheet and
 * then the packet's tiles through the install callback; it then issues one
 * present. On MORE/WAIT keep the claim and the current phase and resume there;
 * never upload or issue again what is done. A terminal failure after acceptance
 * is LOST.
 * poll returns one notice on OK, MORE for runnable work, WAIT when no notice is
 * ready.
 * quiesce is a nonblocking UI control. RETIRE_FRAME waits until the packet is
 * released. STOP_EPOCH also halts native use, unregisters observers and drains
 * stale sources. WAIT arranges a UI wake. OK means that the owner has released
 * the claim and stopped using the affected storage.
 * close follows STOP_EPOCH and joins the owner thread before freeing its
 * storage.
 *
 * Withhold a frame's notices from the UI until its claim is released and
 * RETIRE_FRAME would return OK. The service rechecks a WAIT only on the next
 * submit, bind or close, and render_pending cannot see that it has cleared, so
 * an earlier notice leaves an owed tile unoffered. Timestamps keep the original
 * evidence time.
 *
 * Pool jobs: park an unpublished mailbox result with work_continue and retry
 * only publication; keep the leased argument until work_handle_finished; check
 * work_should_stop at least every 5 ms CPU (work.h).
 *
 * Waiting: put command, cancellation and native readiness on the owner's root
 * wait set. After the issue, arm an absolute deadline for missing device or
 * display evidence. A disconnect or an expired deadline yields LOST, but only
 * physical quiescence permits reuse.
 *
 * Evidence: ISSUED means that the native present was submitted. DEVICE_DONE
 * needs a server fence triggered after the uploads on the presentation
 * connection; a finished raster job does not establish it. PRESENTED or
 * DISCARDED needs the display event that matches this present. Notices follow
 * the clock rules of render.h.
 *
 * Pixels, the same in every backend: integer RGB, inverse after styling,
 * underline on the last scanline of the cell. Per channel (fg*a + bg*(255-a) +
 * 127) / 255. At q = -origin_y_q8 sample resolved text at y + floor(q / 256),
 * and the row below only for nonzero f = q mod 256, mixed as ((256-f)*c0 + f*c1
 * + 128) / 256. Clip to the client, paint margins in background, then the fixed
 * layers without the text's shift. */
typedef struct render_driver_ops {
    render_backend_caps (*query_caps)(const render_setup *);
    render_rc (*open)(void **, base_arena *, const render_setup *, render_driver_port *);
    render_rc (*bind)(void *, const render_binding *, const render_sheet *);
    render_rc (*consume)(void *, const render_packet *);
    render_rc (*poll)(void *, render_notice *);
    render_rc (*quiesce)(void *, render_quiescence);
    void (*close)(void *);
} render_driver_ops;
#endif
