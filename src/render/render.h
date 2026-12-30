#ifndef RENDER_H
#define RENDER_H

#include <stdbool.h>
#include "base/base.h"
#include "os/os.h"
#include "render/render_types.h"

typedef struct render render;
struct work_pool;
typedef struct plat_native_binding plat_native_binding;
struct render_driver_ops;
typedef struct render_driver { const struct render_driver_ops *ops; } render_driver;

typedef enum render_rc {
    RENDER_OK, RENDER_MORE, RENDER_WAIT, RENDER_BUSY, RENDER_STALE, RENDER_INVALID,
    RENDER_CAPACITY, RENDER_UNSUPPORTED, RENDER_LOST
} render_rc;

typedef enum render_field {
    RENDER_FIELD_NONE, RENDER_FIELD_BINDING, RENDER_FIELD_STAMP, RENDER_FIELD_WIDTH,
    RENDER_FIELD_HEIGHT, RENDER_FIELD_COLS, RENDER_FIELD_ROWS, RENDER_FIELD_CELL_WIDTH,
    RENDER_FIELD_CELL_HEIGHT, RENDER_FIELD_CELLS, RENDER_FIELD_TARGET,
    RENDER_FIELD_SHEET, RENDER_FIELD_RUNTIME, RENDER_FIELD_ATLAS, RENDER_FIELD_RUNS,
    RENDER_FIELD_OVERSCAN, RENDER_FIELD_CELL, RENDER_FIELD_REGION_WIDTH,
    RENDER_FIELD_REGION_HEIGHT, RENDER_FIELD_REGION_PIXELS, RENDER_FIELD_REGION,
    RENDER_FIELD_TILE, RENDER_FIELD_TILE_DESCRIPTORS, RENDER_FIELD_TILE_BYTES,
    RENDER_FIELD_EPOCH
} render_field;
typedef struct render_need { render_field field; size_t required, supported; } render_need;

/* The most storage the service prepays. target_bytes includes the actual target
 * pitch. atlas_bytes covers slot count times the largest double-cell tile.
 * Backend caps state stricter native limits in the same fields. */
typedef struct render_limits {
    uint32_t client_width, client_height, cols, rows, cell_width, cell_height;
    size_t cells, target_bytes, sheet_slots, runtime_slots, atlas_bytes;
    size_t region_width, region_height, region_pixels, tile_descriptors, tile_bytes;
} render_limits;
typedef struct render_backend_caps { render_limits limits; bool synthetic; } render_backend_caps;

typedef enum render_image_state {
    RENDER_IMAGE_VACANT, RENDER_IMAGE_QUEUED, RENDER_IMAGE_EMPTY, RENDER_IMAGE_INK
} render_image_state;
typedef struct render_cell_span { const render_cell *cells; size_t count; } render_cell_span;

/* What the producer lends for one submit; the UI owns it and submit is not
 * reentrant. Each callback is a bounded, constant-time read. current returns
 * the live stamp for this candidate. Producer data stays unchanged until submit
 * returns. Only get_tile lends R8 bytes. */
typedef struct render_source {
    void *ctx;
    render_stamp (*current)(void *ctx);
    render_rc (*get_run)(void *ctx, size_t index, render_strip *out);
    render_rc (*get_row)(void *ctx, uint32_t source_row, render_cell_span *out);
    render_rc (*get_region)(void *ctx, render_region_view *out);
    render_image_state (*get_identity)(void *ctx, uint32_t slot, render_image_id *out);
    render_rc (*get_tile)(void *ctx, render_image_id expected, render_tile_view *out);
} render_source;

/* directory is the UI's lasting slot reader, used by image_changed and by
 * recovery; it reads the same directory as the source's get_identity and never
 * lends pixels. The caller keeps ctx, native binding, wake and workers alive
 * through close. wake is required: the driver signals it on progress for the
 * UI. recovery_slots is how many directory slots an accepted input-free offer
 * inspects; it must be positive when runtime slots are reserved. */
typedef struct render_setup {
    render_limits limits;
    render_driver driver;
    plat_native_binding *native;
    struct work_pool *workers;
    const os_wake *wake;
    size_t recovery_slots;
    void *directory_ctx;
    render_image_state (*directory)(void *, render_generation, uint32_t, render_image_id *);
} render_setup;

/* Slot-ordered views. The first ascii_count entries are printable ASCII in code
 * order. A valid marker (the picture for a missing glyph) for each cell span
 * follows. Bind borrows these descriptors and pixels only for its call and
 * copies the checked sheet. */
#define RENDER_ASCII_COUNT (0x7eu - 0x20u + 1u)
typedef struct render_sheet {
    const render_tile_view *tiles;
    size_t count, ascii_count;
    render_image_id marker[RENDER_TILE_MAX_SPAN];
} render_sheet;

typedef enum render_mode { RENDER_PATCH, RENDER_FULL } render_mode;
/* Runs are full-width, sorted, disjoint and maximal. The extra row (which may
 * supply fewer than cols cells) is independent of the visible runs. FULL needs
 * one run over all visible rows, the overscan row if enabled, and REPLACE or
 * REMOVE for the region. layer_damage is a conservative physical rectangle
 * (empty is all zeros). The service itself adds the old and new region, both
 * clips after a scroll change, and the whole client after a background change.
 * Tile grants may be zero; a repair may submit zero runs and no new input. */
typedef struct render_offer {
    render_stamp stamp;
    render_mode mode;
    uint32_t cols, rows, background;
    size_t run_count, tile_descriptors, tile_bytes;
    bool overscan_dirty;
    render_region_mode region;
    render_rect layer_damage;
    render_scroll scroll;
} render_offer;

typedef enum render_state {
    RENDER_CLOSED, RENDER_OPENING, RENDER_UNBOUND, RENDER_IDLE_FULL, RENDER_IDLE,
    RENDER_ACCEPTED, RENDER_ISSUED, RENDER_RETIRING, RENDER_QUIESCING, RENDER_CLOSING
} render_state;
typedef enum render_device { RENDER_WAIT_FENCE, RENDER_DEVICE_DONE } render_device;
typedef enum render_presentation { RENDER_WAIT_DISPLAY, RENDER_PRESENTED, RENDER_DISCARDED } render_presentation;
typedef enum render_clock { RENDER_UNTIMED, RENDER_MONOTONIC, RENDER_SYNTHETIC } render_clock;
typedef enum render_notice_kind {
    RENDER_NOTICE_ISSUED, RENDER_NOTICE_DEVICE_DONE, RENDER_NOTICE_PRESENTED,
    RENDER_NOTICE_DISCARDED, RENDER_NOTICE_LOST
} render_notice_kind;

/* Report only evidence that belongs to this epoch, frame, native cookie and
 * clock. ISSUED and DEVICE_DONE require nonzero ns in MONOTONIC (native) or
 * SYNTHETIC (headless), matching the driver's caps; a timed PRESENTED uses the
 * same clocks. A display time that cannot be converted is PRESENTED with clock
 * UNTIMED and ns zero. DISCARDED and LOST are UNTIMED with ns zero. A LOST with
 * frame zero names the live epoch, also between frames; every other notice
 * names the live frame. A wake is no evidence. Device or display evidence that
 * comes before the issue is held back until the issue. */
typedef struct render_notice {
    render_notice_kind kind;
    render_frame_id id;
    render_clock clock;
    uint64_t ns;
} render_notice;

/* Optional typed driver mailbox. Only UI calls take, which copies one
 * notice on true, or returns false without evidence. Valid through close. */
typedef struct render_feedback {
    void *ctx;
    bool (*take)(void *, render_notice *);
} render_feedback;

typedef struct render_wake {
    const os_wake *wake;
    render_feedback feedback;
    bool runnable, waiting, recovery, delivery;
} render_wake;
typedef struct render_counters {
    render_state state;
    render_device device;
    render_presentation presentation;
    render_clock issue_clock, device_clock, presentation_clock;
    render_frame_id accepted;
    render_stamp stamp;
    uint64_t t4, t5, t6, watermark;
    size_t queued, recovery_inspections;
    size_t rows, runs, cells, region_pixels, tile_inspections, tiles, tile_bytes;
    render_rc rejected;
    render_need rejection;
} render_counters;

/* All service functions run on the UI thread. No call may reenter the service
 * from a source or driver callback. Inputs are borrowed for the call, except
 * the setup lifetimes and a bind in progress. need receives the error detail
 * and may be NULL.
 *
 * render_measure says whether the limits hold the binding: V = cols * (rows +
 * overscan) cells, ceil(rows / 2) runs, region_pixels RGB32 elements,
 * tile_bytes and tile_descriptors. A binding with runtime slots needs room for
 * at least one tile of 2 * cell_width * cell_height bytes. Use the actual
 * target stride. */
render_rc render_measure(const render_binding *, const render_limits *,
                         const render_backend_caps *, render_need *);
/* Prepays and touches all storage, off the input path. Set *out = NULL for the
 * first call. MORE/WAIT returns an OPENING handle: retry with the same inputs
 * after progress, or close it. A terminal initial error restores the arena mark
 * and clears the handle. Nothing else may allocate from the arena between open
 * and close. */
render_rc render_open(base_arena *, const render_setup *, render **);
/* Stages a binding beside the active one; its first accepted FULL offer makes
 * it active. A rejected bind or submit keeps the active binding and its tiles.
 * A client of zero size waits for configure. After a loss, retry bind when the
 * wake comes. */
render_rc render_bind(render *, const render_binding *, const render_sheet *, render_need *);
/* Call at a UI boundary for every slot whose image settled, was reassigned or
 * was removed. Generations other than the active or staged one are ignored. A
 * slot is queued once; replacing an owed tile keeps its place, and a slot
 * without ink leaves the queue. */
void render_image_changed(render *, render_generation, uint32_t slot);
/* Validates and copies one offer. A refusal changes nothing but the
 * diagnostics: keep the producer's marks and offer again. On OK make the layout
 * and the pointer mapping of this frame current in the same UI step. The first
 * picture, a rebind and a change of buffer need a FULL offer. A cell that names
 * an image which is not resident shows its background; sanitizer and
 * RENDER_ASSERT_IDENTITIES builds refuse a cell whose slot or version is not
 * current.
 *
 * Cost: 20 B per changed cell, 4 B per region pixel and the bytes of the tiles
 * granted (P). render_pending tells when a repair with a positive tile grant is
 * owed. */
render_rc render_submit(render *, const render_offer *, const render_source *,
                        render_frame_id *out, render_need *);
/* Takes one authenticated notice on the UI thread. Device and presentation
 * finish independently. t5 = max(t4, fence), t6 = max(t4, display) when the
 * display time is known. A discard or an uncorrelated presentation has no time,
 * and a loss makes up none. Frame numbers increase across epochs; when they run
 * out the service retires. */
render_rc render_event(render *, const render_notice *);
/* WAIT uses the setup wake: drain it, then take all available feedback and pass
 * each notice to render_event. Recheck after each wake, retrying open, submit,
 * bind or close as applicable. recovery or delivery while idle asks for an
 * input-free repair. */
bool render_pending(const render *, render_wake *);
/* Counts describe the last accepted frame; rejected and rejection describe the
 * most recent refused submit. stats(NULL) is CLOSED. */
void render_stats(const render *, render_counters *);
/* Retry on MORE/WAIT until the driver has physically stopped. The final OK
 * releases the arena interval and invalidates the handle. NULL is fine. */
render_rc render_close(render *);

/* Null draws nothing on a display and reports synthetic times. gl33 has no
 * implementation yet: linking it fails. */
render_driver render_driver_null(void);
render_driver render_driver_xshm(void);
render_driver render_driver_gl33(void);
#endif
