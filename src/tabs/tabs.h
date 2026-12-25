#ifndef TABS_TABS_H
#define TABS_TABS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/base.h"
#include "render/render_types.h"
#include "viewport/viewport.h"

/* The set of open tabs, one per buffer, named by the buffer's nonzero owner
 * id. UI thread only. Pointers are non-null unless said otherwise.
 *
 * Every bool result: true did the whole operation, false refused it and
 * changed neither the set nor an output. An index is a position in tab order.
 * TABS_NONE is a refused index everywhere, so
 * tabs_select(t, tabs_find(t, owner), &live) selects by owner. */
typedef struct tabs tabs;

#define TABS_NONE UINT32_MAX
#define TABS_TITLE_MAX 256u /* bytes (G), docs/briefs/W2-tabs.md point 4 */
/* Columns per tab. The minimum is v1's fixed width in daily use (M, main:
 * src/editor/paint.c:151). A crowded strip gives each tab less than twice the
 * minimum (P), so the maximum only bounds a strip with room to spare. */
#define TABS_COLS_MIN 16u
#define TABS_COLS_MAX (2u * TABS_COLS_MIN)

/* What a switch saves and loads. The edit kernel owns caret and mark, and
 * layout rebuilds certified rows. preferred_col UINT64_MAX is unset. */
typedef struct tabs_view {
    viewport_state state;
    uint64_t preferred_col;
} tabs_view;

typedef struct tabs_tab {
    uint64_t owner;
    tabs_view view; /* of the active tab: as of its last activation, live is newer */
    bool modified, title_cut; /* title_cut: the given title was longer than the kept one */
    uint16_t title_len;
    uint8_t title[TABS_TITLE_MAX]; /* any bytes, no terminator */
} tabs_tab;

/* Takes all storage for capacity (nonzero) tabs from the arena, which must
 * outlive the set. Nothing allocates afterwards. Refusal rolls the arena back. */
bool tabs_init(base_arena *, uint32_t capacity, tabs **);

uint32_t tabs_count(const tabs *);
uint32_t tabs_active(const tabs *);               /* TABS_NONE when empty */
uint32_t tabs_find(const tabs *, uint64_t owner); /* TABS_NONE when not open */
/* NULL past the end. The borrow ends at the next call that takes a tabs *. */
const tabs_tab *tabs_at(const tabs *, uint32_t index);

/* live is the caller's current view. A call that changes the active tab saves
 * it to the outgoing tab and loads the incoming one. open appends, activates
 * and starts at view. It refuses a full set, owner 0 and an owner already
 * open. The title is copied and cut at a cluster edge to TABS_TITLE_MAX bytes.
 * It may be NULL when len is 0. */
bool tabs_open(tabs *, uint64_t owner, const uint8_t *title, size_t len, bool modified,
               tabs_view view, tabs_view *live);
bool tabs_select(tabs *, uint32_t index, tabs_view *live);
/* Closing the active tab activates the most recently used survivor. Closing
 * the last one leaves live zero with preferred_col unset. */
bool tabs_close(tabs *, uint32_t index, tabs_view *live);
bool tabs_reorder(tabs *, uint32_t from, uint32_t to); /* to is the final index */
bool tabs_rename(tabs *, uint32_t index, const uint8_t *title, size_t len);
bool tabs_set_modified(tabs *, uint32_t index, bool modified);

/* Ctrl+Tab: activate the next older tab (reverse: newer), wrapping. The order
 * stays frozen until release promotes the final choice. A successful open,
 * select, close or reorder releases first. A rename or a finished save does not
 * end the hold. step refuses an empty set, and release without a hold does nothing. */
bool tabs_step(tabs *, bool reverse, tabs_view *live);
void tabs_release(tabs *);

/* glyph is the adapter of layout_paint: it gets one whole cluster, one or two
 * cells wide, and sets only glyph_index and atlas_slot. It also gets U+2022,
 * U+2026 and, for an invalid byte or a control character, U+FFFD. */
typedef struct tabs_paint {
    void *ctx;
    void (*glyph)(void *, const uint8_t *cluster, size_t len, uint32_t width, render_cell *);
    uint32_t fg, bg, active_fg, active_bg;
} tabs_paint;

/* Writes all cols cells, a function of the set, cols and paint alone. Tabs
 * share one width. When they do not all fit, the strip shows the page of whole
 * tabs that holds the active one, so selecting a visible tab moves nothing. */
void tabs_strip(const tabs *, const tabs_paint *, render_cell *cells, uint32_t cols);
/* The tab drawn at col of a strip cols wide, or TABS_NONE. */
uint32_t tabs_hit(const tabs *, uint32_t cols, uint32_t col);

#endif
