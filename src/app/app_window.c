#include "app/app_window.h"

#include <string.h>

#include "app/app_paint.h"
#include "app/private.h"
#include "cmd/cmd.h"
#include "config/config.h"
#include "font/font_async.h"
#include "layout/layout.h"
#include "plat/plat.h"
#include "plat/plat_native.h"
#include "render/render.h"
#include "tabs/tabs.h"
#include "utf8/utf8.h"

/* (P) app_paint's fixed slots: printable ASCII and one marker per span. */
#define SHEET_SLOTS (RENDER_ASCII_COUNT + RENDER_TILE_MAX_SPAN)
/* (G) Other glyphs held at once. A screen of nothing but CJK on 1920x1200
 * at 10 points holds fewer different characters than this. */
#define GLYPH_SLOTS 2048u
/* (G) docs/decisions/v2-4tr.2.md, Grants: the largest cell font_async
 * composes. The least one follows from FONT_PX_MIN: half as wide as high. */
#define CELL_W_MAX 32u
#define CELL_H_MAX 60u
#define FONT_PX_MIN 8u
#define CELL_W_MIN (FONT_PX_MIN / 2u)
#define CELL_H_MIN FONT_PX_MIN
/* (G) One layout or edit slice between two looks at the input: a quarter of
 * a 120 Hz frame (P: 8.3 ms). */
#define SLICE_NS UINT64_C(2000000)
/* (G) A closing window may wait this long for the X server, twice plat's
 * own limit; the process then ends without it. */
#define SHUT_NS UINT64_C(2000000000)
/* (G) The usual desktop settings. */
#define REPEAT_DELAY_MS 300u
#define REPEAT_RATE_HZ 40u
#define DOUBLE_CLICK_NS UINT64_C(400000000)
#define WHEEL_ROWS 3
/* (G) Bytes one step may scan for a line start or a column (P: 4 pages). */
#define LINE_SCAN_BYTES 16384u
#define FONT_POINTS_STEP 1.0
#define FONT_POINTS_MIN 5.0
#define FONT_POINTS_MAX 40.0

typedef enum window_phase {
    WINDOW_SURFACE,     /* the first size of the window */
    WINDOW_RENDER,      /* the renderer opening on its own thread */
    WINDOW_LIVE,
    WINDOW_SHUT_LAYOUT, WINDOW_SHUT_FONT, WINDOW_SHUT_RENDER, WINDOW_SHUT_PLAT
} window_phase;

/* What the pending frame's answer is for. Input behind a motion waits for
 * it, since the next command starts from its caret. */
typedef enum window_answer { ANSWER_VIEW, ANSWER_CARET, ANSWER_WALK } window_answer;

typedef enum window_frame {
    FRAME_CLEAN,
    FRAME_DUE,
    FRAME_PENDING,      /* begun: shows what held then */
    FRAME_AGAIN         /* begun, and another is due behind it */
} window_frame;

typedef enum window_quit {
    QUIT_NONE,
    QUIT_SAVING,        /* asked while a save ran: decided at its end */
    QUIT_REFUSED        /* the next request discards */
} window_quit;

struct app_window {
    base_arena memory;  /* holds this struct */
    app *a;
    window_phase phase;
    window_quit quit;
    uint64_t shut_by;

    plat *plat;
    plat_native_binding *lease;
    plat_surface surface;
    plat_event held;            /* received, not yet admitted */
    bool holding;
    bool drag;
    uint64_t click_ns, click_byte;
    unsigned clicks;

    base_arena layout_memory, paint_memory, font_memory, render_memory;
    work_pool reader, workers;
    bool reader_up, workers_up;
    os_wake wake;               /* the renderer's */
    layout *layout;
    tabs *tabs;
    app_paint *paint;
    font_async *font;
    render *render;
    render_limits limits;
    render_setup setup;
    render_binding binding;     /* the staged one */
    bool bind_due, bound;
    font_async_update face;
    double points;
    uint64_t font_serial, ink;

    window_frame frame;
    window_answer answer;
    cmd_id walk;
    viewport_intent intent;
    viewport_state view;
    uint64_t preferred;
    uint64_t owner;             /* the buffer the fields above speak of */
    uint64_t shown_ranks;
    uint32_t gutter;
    indent_style style;
    edit_change change;
    uint64_t change_from;
    uint64_t input_first, input_last;

    app_save_state seen_save;
    const char *message;        /* until the next command, or NULL */
    char text[160];             /* storage for a composed one */
    cmd_scratch scratch;
};

/* ---- messages ------------------------------------------------------------ */

/* Something shown changed, but not the pending answer. */
static void repaint(app_window *w)
{
    switch (w->frame) {
    case FRAME_CLEAN: w->frame = FRAME_DUE; break;
    case FRAME_PENDING: w->frame = FRAME_AGAIN; break;
    case FRAME_DUE:
    case FRAME_AGAIN: break;
    }
}

static void say(app_window *w, const char *message)
{
    w->message = message;
    repaint(w);
}

/* head, the diagnosis' own names, tail. */
static void say_why(app_window *w, const char *head, app_diagnosis why, const char *tail)
{
    const char *part[] = { head, app_code_name(why.origin, why.code), why.native ? " " : "",
                           why.native ? app_code_name(APP_ORIGIN_OS, why.native) : "", tail };
    size_t n = 0;
    for (size_t i = 0; i < sizeof part / sizeof *part; i++) {
        size_t k = strlen(part[i]), room = sizeof w->text - 1u - n;
        if (k > room) k = room;
        memcpy(w->text + n, part[i], k);
        n += k;
    }
    w->text[n] = 0;
    say(w, w->text);
}

static const char *status_message(const app_window *w, const app_buffer *b)
{
    if (w->message) return w->message;
    if (journal_state(w->a->log) != JOURNAL_HEALTHY)
        return "The crash journal cannot be written: typing is refused, saving still works";
    if (b->save == APP_SAVE_RUNNING) return "Saving";
    return NULL;
}

static void say_refused(app_window *w, app_diagnosis why)
{
    if (why.origin == APP_ORIGIN_JOURNAL || (why.origin == APP_ORIGIN_EDIT && why.code == EDIT_SUSPENDED))
        say(w, "That change was not made: the crash journal cannot be written. Saving still works");
    else
        say_why(w, "That change was not made: ", why, "");
}

void app_window_refused(app_window *w, app_diagnosis why) { say_refused(w, why); }

/* ---- opening ------------------------------------------------------------- */

static bool memory_for(base_arena *arena, size_t size) { return base_arena_init(arena, size) == 0; }

static uint32_t em_px(const app_window *w)
{
    uint32_t px = plat_em_px(w->points, w->surface.dpi, CELL_H_MAX);
    return px < FONT_PX_MIN ? FONT_PX_MIN : px;
}

static void font_request_now(app_window *w)
{
    font_request r = { .px = em_px(w), .sizing = FONT_EM_PIXELS };
    if (font_async_request(w->font, ++w->font_serial, &r) != FONT_ASYNC_OK)
        say(w, "The font size cannot be changed");
    w->a->moved = true;
}

/* Everything whose size follows from the largest window this display can
 * show. Address space is reserved here; pages are touched when used. */
static app_result build(app_window *w)
{
    uint32_t width = w->surface.max_w_px > w->surface.pixel_w ? w->surface.max_w_px : w->surface.pixel_w;
    uint32_t height = w->surface.max_h_px > w->surface.pixel_h ? w->surface.max_h_px : w->surface.pixel_h;
    uint32_t cols = width / CELL_W_MIN, rows = height / CELL_H_MIN;
    if (rows < 3u) rows = 3u;
    if (!cols) cols = 1u;
    size_t tile = (size_t)RENDER_TILE_MAX_SPAN * CELL_W_MAX * CELL_H_MAX;
    size_t cells = (size_t)cols * (rows + 1u);
    /* (G) New glyphs per frame: a quarter of the slots. The rest follow in
     * the next frames. */
    size_t tiles = GLYPH_SLOTS / 4u;
    w->limits = (render_limits){ .cols = cols, .rows = rows, .cells = cells, .client_width = width,
        .client_height = height, .cell_width = CELL_W_MAX, .cell_height = CELL_H_MAX,
        .sheet_slots = SHEET_SLOTS, .runtime_slots = GLYPH_SLOTS,
        .atlas_bytes = (SHEET_SLOTS + GLYPH_SLOTS) * tile,
        .target_bytes = (size_t)width * height * sizeof(uint32_t),
        .tile_descriptors = tiles, .tile_bytes = tiles * tile };
    /* Faces and work bounds: docs/decisions/v2-4tr.2.md, Grants, but room for
     * the CJK collections of a desktop, tens of MiB each (G: 128 MiB). */
    font_async_caps caps = { .font = { .faces = 31, .face_bytes = (size_t)128 << 20,
        .scratch_bytes = (size_t)2 << 20, .max_outlines = 31, .max_edges = 512,
        .max_shape_visits = 32768, .max_cell_width = CELL_W_MAX, .max_cell_height = CELL_H_MAX },
        .slots = GLYPH_SLOTS, .live_cells = cells };
    size_t paint = (cells + 4u * (size_t)cols) * sizeof(render_cell) +
                   2u * (size_t)cols * (FONT_KEY_MAX_BYTES + 2u * sizeof(size_t) + sizeof(uint64_t)) +
                   (size_t)rows * sizeof(render_strip) + SHEET_SLOTS * sizeof(render_tile_view) +
                   4u * sizeof(tabs_tab) + 65536u;
    font_async_size size;
    const font_sheet *first = font_bootstrap(em_px(w) < 22u ? 15u : 30u);   /* the two bakes */
    app_result memory = app_refuse(APP_ORIGIN_OS, OS_E_NOMEM);
    if (!first || font_async_measure(&caps, &size) != FONT_ASYNC_OK) return memory;
    if (work_pool_init(&w->reader, 1, 0) != 0) return memory;
    w->reader_up = true;
    if (work_pool_init_foreground(&w->workers, 1, 0) != 0) return memory;
    w->workers_up = true;
    os_waitset *wait = &w->a->wait;
    if (os_waitset_add(wait, os_wake_fd(work_pool_wake(&w->reader)), OS_WAIT_IN, TAG_WINDOW) != OS_OK ||
        os_waitset_add(wait, os_wake_fd(work_pool_wake(&w->workers)), OS_WAIT_IN, TAG_WINDOW) != OS_OK)
        return memory;
    /* (E) Certified rows cost layout a few cells and hits each. */
    size_t planes = 8u * cells * (sizeof(render_cell) + sizeof(layout_hit));
    if (!memory_for(&w->layout_memory, (size_t)VIEWPORT_DISPLAY_MAX * 256u + planes) ||
        !memory_for(&w->paint_memory, paint) || !memory_for(&w->font_memory, size.service_bytes) ||
        !memory_for(&w->render_memory, 4u * (w->limits.atlas_bytes + cells * sizeof(render_cell) +
                                             w->limits.tile_bytes + w->limits.target_bytes)))
        return memory;
    if (layout_open(&w->layout_memory, (layout_limits){ rows - 1u, cols, UTF8_GRAPHEME_BUDGET },
                    &w->reader, &w->layout) != LAYOUT_READY ||
        !tabs_init(&w->paint_memory, 1, &w->tabs) ||
        app_paint_open(&w->paint_memory, w->layout, &w->limits, &caps, &w->paint, NULL) != RENDER_OK ||
        font_async_open(&w->font_memory, &w->workers, 1, &caps, app_paint_font_sources(w->paint),
                        first, &w->font) != FONT_ASYNC_OK)
        return memory;
    plat_result lent = plat_native_bind(w->plat, PLAT_NATIVE_XSHM, w->surface.id, &w->lease);
    if (lent.code != PLAT_OK) return app_refuse(APP_ORIGIN_PLAT, (int)lent.code);
    w->setup = (render_setup){ .limits = w->limits, .driver = render_driver_xshm(),
        .native = w->lease, .wake = &w->wake, .recovery_slots = GLYPH_SLOTS,
        .directory_ctx = w->paint, .directory = app_paint_identity };
    font_request_now(w);
    return app_ok();
}

static void title_of(const char *path, char *out, size_t cap)
{
    static const char tail[] = " \xe2\x80\x94 sublimit\xc3\xa9 v2 PREVIEW, no crash recovery";
    const char *leaf = path ? strrchr(path, '/') : NULL;
    leaf = !path ? "untitled" : leaf ? leaf + 1 : path;
    size_t n = strlen(leaf);
    if (n > cap - sizeof tail) n = cap - sizeof tail;
    memcpy(out, leaf, n);
    memcpy(out + n, tail, sizeof tail);
}

static void window_free(app_window *w)
{
    app *a = w->a;
    if (w->plat) {
        os_waitset_remove(&a->wait, plat_ready_fd(w->plat, PLAT_ORDERED_READY));
        os_waitset_remove(&a->wait, plat_ready_fd(w->plat, PLAT_REPLY_READY));
    }
    if (w->reader_up) {
        os_waitset_remove(&a->wait, os_wake_fd(work_pool_wake(&w->reader)));
        work_pool_shutdown(&w->reader);
    }
    if (w->workers_up) {
        os_waitset_remove(&a->wait, os_wake_fd(work_pool_wake(&w->workers)));
        work_pool_shutdown(&w->workers);
    }
    os_waitset_remove(&a->wait, os_wake_fd(&w->wake));
    os_wake_close(&w->wake);
    if (w->layout_memory.base) base_arena_free(&w->layout_memory);
    if (w->paint_memory.base) base_arena_free(&w->paint_memory);
    if (w->font_memory.base) base_arena_free(&w->font_memory);
    if (w->render_memory.base) base_arena_free(&w->render_memory);
    base_arena memory = w->memory;
    base_arena_free(&memory);
}

app_result app_window_open(app *a, const app_window_options *options)
{
    ASSERT(!a->window);
    base_arena memory = { 0 };
    if (base_arena_init(&memory, sizeof(app_window) + 64u) != 0) return app_refuse(APP_ORIGIN_OS, OS_E_NOMEM);
    app_window *w = base_arena_alloc(&memory, sizeof *w, 64);
    w->memory = memory;
    w->a = a;
    w->points = options->font_points;
    w->message = options->note;
    w->preferred = UINT64_MAX;
    char title[OS_NAME_MAX + 64u];
    title_of(options->path, title, sizeof title);
    if (os_wake_init(&w->wake) != OS_OK) {
        base_arena_free(&memory);
        return app_refuse(APP_ORIGIN_OS, OS_E_NOMEM);
    }
    plat_result opened = plat_open(&w->plat, &(plat_config){ .backend = PLAT_X11, .title = title });
    if (opened.code != PLAT_OK) {
        window_free(w);
        return app_refuse(APP_ORIGIN_PLAT, (int)opened.code);
    }
    a->window = w;
    os_waitset *wait = &a->wait;
    if (os_waitset_add(wait, os_wake_fd(&w->wake), OS_WAIT_IN, TAG_WINDOW) != OS_OK ||
        os_waitset_add(wait, plat_ready_fd(w->plat, PLAT_ORDERED_READY), OS_WAIT_IN, TAG_WINDOW) != OS_OK ||
        os_waitset_add(wait, plat_ready_fd(w->plat, PLAT_REPLY_READY), OS_WAIT_IN, TAG_WINDOW) != OS_OK)
        return app_refuse(APP_ORIGIN_OS, OS_E_NOMEM);
    (void)plat_window(w->plat, &(plat_window_cmd){ .op = PLAT_CURSOR, .u.cursor = PLAT_CURSOR_TEXT });
    (void)plat_window(w->plat, &(plat_window_cmd){ .op = PLAT_KEY_REPEAT,
                                                   .u.repeat = { REPEAT_DELAY_MS, REPEAT_RATE_HZ } });
    (void)plat_window(w->plat, &(plat_window_cmd){ .op = PLAT_MAP });
    a->moved = true;
    return app_buffers_open(a, options->path);
}

/* ---- the view ------------------------------------------------------------ */

/* The buffer the window shows once it can be read. */
static app_buffer *live(const app_window *w)
{
    const app *a = w->a;
    return a->active_state == ACTIVE_BUFFER && a->active->state == BUF_LIVE ? a->active : NULL;
}

/* A new action of the view. Its frame replaces a pending one. */
static void act(app_window *w, viewport_action action, window_answer answer)
{
    uint64_t serial = w->intent.serial + 1u;
    w->intent = (viewport_intent){ .serial = serial, .action = action };
    w->answer = answer;
    w->frame = FRAME_DUE;
}

void app_window_change(app_window *w, const app_buffer *b, const edit_change *c)
{
    if (b != live(w) || b->owner != w->owner) return;
    w->change = *c;
    w->change_from = c->revision;   /* text serials are revisions plus one */
    w->view.top.byte = viewport_rebase(w->view.top.byte, c->off, c->old_len, c->new_len, false);
    w->preferred = UINT64_MAX;
    act(w, VIEWPORT_FOLLOW, ANSWER_VIEW);
}

static void text_seek(void *it, uint64_t off) { piece_iter_seek(it, off); }
static size_t text_next(void *it, const uint8_t **p) { return piece_iter_next(it, p); }

/* The start of off's line, or false when it lies out of reach. */
static bool line_start(const piece_view *v, uint64_t off, uint64_t *start)
{
    uint64_t rank, before;
    if (piece_lines_before(v, off, &rank) && piece_lines_start(v, rank, start, &before)) return true;
    uint64_t from = off > LINE_SCAN_BYTES ? off - LINE_SCAN_BYTES : 0, at = from;
    bool found = from == 0;
    *start = from;
    piece_iter it;
    piece_iter_init(&it, v, from);
    while (at < off) {
        const uint8_t *p;
        size_t n = piece_iter_next(&it, &p);
        if (n > off - at) n = (size_t)(off - at);
        for (size_t i = n; i > 0; i--) {
            if (p[i - 1u] != '\n') continue;
            *start = at + i;
            found = true;
            break;
        }
        at += n;
    }
    return found;
}

/* One-based line and character for the status row. */
static void place(const piece_view *v, uint64_t caret, uint64_t *line, uint64_t *column)
{
    uint64_t rank, start;
    *line = *column = 0;
    if (!piece_lines_before(v, caret, &rank) || !line_start(v, caret, &start)) return;
    *line = rank + 1u;
    uint8_t bytes[LINE_SCAN_BYTES];
    if (caret - start > sizeof bytes) return;
    size_t n = 0, want = (size_t)(caret - start);
    piece_iter it;
    piece_iter_init(&it, v, start);
    while (n < want) {
        const uint8_t *p;
        size_t k = piece_iter_next(&it, &p);
        if (k > want - n) k = want - n;
        memcpy(bytes + n, p, k);
        n += k;
    }
    uint64_t count = 1;
    for (size_t at = 0; at < n; count++) {
        utf8_cseg seg = { 0 };
        size_t used;
        int width;
        (void)utf8_cluster_step(&seg, bytes + at, n - at, n - at, true, &used, &width);
        at += used;
    }
    *column = count;
}

static uint32_t digits(uint64_t n)
{
    uint32_t d = 1;
    while (n /= 10u) d++;
    return d;
}

/* The view's first look at a buffer. */
static void adopt(app_window *w, app_buffer *b)
{
    if (w->owner == b->owner) return;
    edit_boundary at;
    edit_read(b->edit, &at);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    const char *path = b->binding.path, *leaf = path[0] ? strrchr(path, '/') + 1 : "untitled";
    tabs_view unused;
    if (tabs_count(w->tabs)) (void)tabs_close(w->tabs, 0, &unused);
    (void)tabs_open(w->tabs, b->owner, (const uint8_t *)leaf, strlen(leaf), false, (tabs_view){ 0 }, &unused);
    piece_iter it;
    piece_iter_init(&it, v, 0);
    w->style = indent_detect(&(indent_text){ text_seek, text_next, &it, piece_length(v) });
    w->owner = b->owner;
    w->view = (viewport_state){ .wrap = viewport_wrap_default(path[0] ? path : NULL) };
    w->preferred = UINT64_MAX;
    w->seen_save = b->save;
    w->change = (edit_change){ 0 };
    act(w, VIEWPORT_RESTORE, ANSWER_VIEW);
}

/* ---- commands ------------------------------------------------------------ */

typedef enum window_run { RUN_DONE, RUN_AGAIN } window_run;   /* AGAIN: hold the event */

static const char *absent(cmd_id id)
{
    switch (id) {
    case CMD_CUT: case CMD_COPY: case CMD_PASTE: return "The clipboard is not in the preview yet";
    case CMD_NEW: case CMD_OPEN: return "Opening another file is not in the preview yet";
    case CMD_SAVE_AS: return "Save As is not in the preview yet";
    case CMD_CLOSE_TAB: case CMD_TAB_NUMBER: case CMD_TAB_LEFT: case CMD_TAB_RIGHT:
    case CMD_RECENT_NEXT: case CMD_RECENT_PREVIOUS: return "Tabs are not in the preview yet";
    case CMD_FIND: case CMD_FIND_NEXT: case CMD_FIND_PREVIOUS: return "Find is not in the preview yet";
    case CMD_NONE: case CMD_INSERT: case CMD_NEWLINE: case CMD_TAB: case CMD_UNINDENT:
    case CMD_BACKSPACE: case CMD_DELETE: case CMD_WORD_BACKSPACE: case CMD_WORD_DELETE:
    case CMD_UNDO: case CMD_REDO: case CMD_SELECT_ALL: case CMD_LEFT: case CMD_RIGHT:
    case CMD_UP: case CMD_DOWN: case CMD_WORD_LEFT: case CMD_WORD_RIGHT: case CMD_LINE_START:
    case CMD_LINE_END: case CMD_PAGE_UP: case CMD_PAGE_DOWN: case CMD_DOC_START: case CMD_DOC_END:
    case CMD_SAVE: case CMD_QUIT: case CMD_RECENT_END: case CMD_FONT_LARGER:
    case CMD_FONT_SMALLER: case CMD_FONT_RESET: case CMD_ESCAPE: break;
    }
    return NULL;
}

static bool motion_of(cmd_id id, viewport_action *action)
{
    static const struct { cmd_id id; viewport_action action; } table[] = {
        { CMD_LEFT, VIEWPORT_LEFT }, { CMD_RIGHT, VIEWPORT_RIGHT }, { CMD_UP, VIEWPORT_UP },
        { CMD_DOWN, VIEWPORT_DOWN }, { CMD_WORD_LEFT, VIEWPORT_WORD_LEFT },
        { CMD_WORD_RIGHT, VIEWPORT_WORD_RIGHT }, { CMD_LINE_START, VIEWPORT_HOME },
        { CMD_LINE_END, VIEWPORT_END }, { CMD_PAGE_UP, VIEWPORT_PAGE_UP },
        { CMD_PAGE_DOWN, VIEWPORT_PAGE_DOWN }, { CMD_DOC_START, VIEWPORT_DOC_HOME },
        { CMD_DOC_END, VIEWPORT_DOC_END }, { CMD_SELECT_ALL, VIEWPORT_SELECT_ALL } };
    for (size_t i = 0; i < sizeof table / sizeof *table; i++) {
        if (table[i].id != id) continue;
        *action = table[i].action;
        return true;
    }
    return false;
}

/* A grouped edit goes on in slices; what a slice leaves, the next turns do. */
static window_run edited(app_window *w, app_buffer *b, app_result r)
{
    uint64_t until = os_now_ns() + SLICE_NS;
    if (r.status == APP_WAIT) return RUN_AGAIN;
    while (r.status == APP_OK && app_buffer_editing(b) && journal_state(w->a->log) == JOURNAL_HEALTHY &&
           os_now_ns() < until)
        r = app_buffer_continue(b);
    if (r.status == APP_REFUSED) say_refused(w, r.why);
    return RUN_DONE;
}

static window_run splice(app_window *w, app_buffer *b, const cmd_edit *e)
{
    edit_splice s = { .off = e->off, .remove = e->remove, .bytes = e->bytes, .length = e->length };
    return edited(w, b, app_buffers_splice(b, &s, (edit_selection){ e->caret, e->mark }));
}

/* The text an editing key reads: a mapped original can change underneath. */
static bool readable(app_window *w, const piece_view *v)
{
    const piece_backing *backing = piece_view_backing(v);
    if (!backing || file_backing_validate(NULL, backing)) return true;
    say(w, "The file was changed on disk under the open text: nothing was typed");
    return false;
}

static window_run edit_key(app_window *w, app_buffer *b, const cmd *c, uint64_t walked, uint64_t t0)
{
    edit_boundary at;
    edit_read(b->edit, &at);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    uint64_t caret = at.selection.active.cursor, mark = at.selection.active.anchor;
    uint64_t low = caret < mark ? caret : mark;
    piece_iter it;
    piece_iter_init(&it, v, 0);
    indent_text text = { text_seek, text_next, &it, piece_length(v) };
    cmd_place from = { .text = &text, .caret = caret, .mark = mark, .style = w->style };
    if (!line_start(v, low, &from.line_start)) from.line_start = low;
    cmd_edit e = { .kind = CMD_EDIT_NONE };
    if (c->id == CMD_INSERT) e = cmd_insert(&from, c->text, c->len);
    else if (c->id == CMD_NEWLINE) e = cmd_newline(&from, &w->scratch);
    else if (c->id == CMD_TAB) e = cmd_tab(&from, &w->scratch);
    else if (c->id == CMD_UNINDENT) e = cmd_unindent(&from, &w->scratch);
    else if (c->id == CMD_BACKSPACE) e = cmd_backspace(&from);
    else if (c->id == CMD_DELETE) e = cmd_delete(&from);
    else e = cmd_word_delete(&from, walked);
    if (!readable(w, v)) return RUN_DONE;
    switch (e.kind) {
    case CMD_EDIT_NONE: return RUN_DONE;
    case CMD_EDIT_TOO_LONG:
        say(w, "Too long a selection to indent in one step");
        return RUN_DONE;
    case CMD_EDIT_SPLICE: break;
    }
    /* The three kinds that join into one undo step while typed quickly. */
    if (c->id == CMD_INSERT && e.off == low && e.length == c->len)
        return edited(w, b, app_buffers_type(b, e.bytes, e.length, t0));
    if (c->id == CMD_BACKSPACE && caret == mark)
        return edited(w, b, app_buffers_backspace(b, e.off, e.remove, t0));
    if (c->id == CMD_DELETE && caret == mark)
        return edited(w, b, app_buffers_delete(b, e.off, e.remove, t0));
    return splice(w, b, &e);
}

static bool unsaved(const app_buffer *b)
{
    edit_boundary at;
    if (!b || !b->edit) return false;
    return app_buffer_editing(b) || (edit_read(b->edit, &at), at.content_id != b->saved_id);
}

static void quit(app_window *w)
{
    app *a = w->a;
    if (a->session == SESSION_DRAINING) return;
    if (a->saving.b) {
        w->quit = QUIT_SAVING;
        say(w, "Saving, then closing");
    } else if (w->quit != QUIT_REFUSED && unsaved(live(w))) {
        w->quit = QUIT_REFUSED;
        say(w, "Unsaved changes. Save, or close again to discard.");
    } else {
        app_session_shutdown(a);
    }
}

static void font_size(app_window *w, double points)
{
    if (points < FONT_POINTS_MIN || points > FONT_POINTS_MAX) return;
    w->points = points;
    font_request_now(w);
}

static void save(app_window *w, app_buffer *b)
{
    app_result r = app_save_request(b);
    if (r.status == APP_OK) return;
    if (r.why.origin == APP_ORIGIN_APP && r.why.code == APP_ERR_NOT_BOUND)
        say(w, "This text has no file name, and Save As is not in the preview yet");
    else if (r.why.origin == APP_ORIGIN_APP && r.why.code == APP_ERR_BUSY)
        say(w, "A save is still running");
    else
        say_why(w, "Not saved: ", r.why, "");
}

static window_run run(app_window *w, app_buffer *b, const cmd *c, uint64_t t0)
{
    viewport_action action;
    if (motion_of(c->id, &action)) {
        act(w, action, ANSWER_CARET);
        w->intent.extend = c->extend;
        return RUN_DONE;
    }
    const char *no = absent(c->id);
    if (no) {
        say(w, no);
        return RUN_DONE;
    }
    edit_boundary at;
    edit_read(b->edit, &at);
    bool selected = at.selection.active.cursor != at.selection.active.anchor;
    switch (c->id) {
    case CMD_WORD_BACKSPACE:
    case CMD_WORD_DELETE:
        if (selected) return edit_key(w, b, c, at.selection.active.cursor, t0);
        /* viewport alone knows words: walk there, then delete on its answer. */
        act(w, c->id == CMD_WORD_DELETE ? VIEWPORT_WORD_RIGHT : VIEWPORT_WORD_LEFT, ANSWER_WALK);
        w->walk = c->id;
        return RUN_DONE;
    case CMD_INSERT: case CMD_NEWLINE: case CMD_TAB: case CMD_UNINDENT: case CMD_BACKSPACE:
    case CMD_DELETE: return edit_key(w, b, c, 0, t0);
    case CMD_UNDO: return edited(w, b, app_buffers_replay(b, UNDO_REPLAY_UNDO));
    case CMD_REDO: return edited(w, b, app_buffers_replay(b, UNDO_REPLAY_REDO));
    case CMD_SAVE: save(w, b); return RUN_DONE;
    case CMD_FONT_LARGER: font_size(w, w->points + FONT_POINTS_STEP); return RUN_DONE;
    case CMD_FONT_SMALLER: font_size(w, w->points - FONT_POINTS_STEP); return RUN_DONE;
    case CMD_FONT_RESET: font_size(w, CONFIG_FONT_POINTS); return RUN_DONE;
    case CMD_NONE: case CMD_QUIT: case CMD_ESCAPE: case CMD_RECENT_END:
    case CMD_CUT: case CMD_COPY: case CMD_PASTE: case CMD_SELECT_ALL: case CMD_LEFT: case CMD_RIGHT:
    case CMD_UP: case CMD_DOWN: case CMD_WORD_LEFT: case CMD_WORD_RIGHT: case CMD_LINE_START:
    case CMD_LINE_END: case CMD_PAGE_UP: case CMD_PAGE_DOWN: case CMD_DOC_START: case CMD_DOC_END:
    case CMD_NEW: case CMD_OPEN: case CMD_SAVE_AS: case CMD_CLOSE_TAB: case CMD_RECENT_NEXT:
    case CMD_RECENT_PREVIOUS: case CMD_TAB_NUMBER: case CMD_TAB_LEFT: case CMD_TAB_RIGHT:
    case CMD_FIND: case CMD_FIND_NEXT: case CMD_FIND_PREVIOUS: break;
    }
    return RUN_DONE;
}

/* ---- events -------------------------------------------------------------- */

/* A command may start: the text is open and the last answer is in. An edit
 * the journal holds does not block what it cannot spoil. */
static app_buffer *ready(const app_window *w)
{
    app_buffer *b = live(w);
    if (w->phase != WINDOW_LIVE || !b || b->owner != w->owner || w->answer != ANSWER_VIEW) return NULL;
    if (app_buffer_editing(b) && journal_state(w->a->log) == JOURNAL_HEALTHY) return NULL;
    return b;
}

static window_run key(app_window *w, const plat_event *e)
{
    const plat_key *k = &e->u.key;
    if (k->action == PLAT_RELEASE) return RUN_DONE;
    cmd c = cmd_key(k->keysym, k->mods, k->utf8, k->text == PLAT_TEXT_INLINE ? k->len : 0);
    if (c.id == CMD_NONE) return RUN_DONE;
    if (c.id == CMD_QUIT) {
        if (k->action == PLAT_PRESS) quit(w);   /* a held key is one request */
        return RUN_DONE;
    }
    app_buffer *b = ready(w);
    if (!b) return RUN_AGAIN;
    w->quit = QUIT_NONE;
    if (w->message) say(w, NULL);
    window_run r = run(w, b, &c, e->t0_ns);
    if (r == RUN_DONE) {
        if (!w->input_first) w->input_first = e->seq;
        w->input_last = e->seq;
        repaint(w);
    }
    return r;
}

static window_run button(app_window *w, const plat_event *e)
{
    const plat_pointer *p = &e->u.pointer;
    bool move = e->kind == PLAT_EV_MOTION;
    if (move && !w->drag) return RUN_DONE;
    if (!move && p->button != 1u) return RUN_DONE;
    if (!move && !p->down) {
        w->drag = false;
        return RUN_DONE;
    }
    app_buffer *b = ready(w);
    if (!b) return move ? RUN_DONE : RUN_AGAIN;
    app_paint_hit hit = app_paint_hit_at(w->paint, (int64_t)p->x_px * RENDER_Q8_ONE,
                                         (int64_t)p->y_px * RENDER_Q8_ONE);
    if (hit.kind != APP_PAINT_TEXT && (hit.kind != APP_PAINT_GUTTER || hit.byte == UINT64_MAX))
        return RUN_DONE;
    edit_boundary at;
    edit_read(b->edit, &at);
    if (hit.key.buffer != b->owner || hit.key.text != at.revision + 1u) return RUN_DONE;
    if (!move) {
        bool again = e->t0_ns - w->click_ns < DOUBLE_CLICK_NS && hit.byte == w->click_byte;
        w->clicks = again ? w->clicks % 3u + 1u : 1u;
        w->click_ns = e->t0_ns;
        w->click_byte = hit.byte;
        w->drag = w->clicks == 1u;
        if (w->message) say(w, NULL);
    }
    bool extend = move || (p->mods & PLAT_MOD_SHIFT);
    if (app_buffers_caret(b, hit.byte, extend ? at.selection.active.anchor : hit.byte).status != APP_OK)
        return RUN_DONE;
    w->preferred = UINT64_MAX;
    w->view.top.visual_end = hit.trailing;
    if (w->clicks > 1u && !move) act(w, w->clicks == 2u ? VIEWPORT_SELECT_WORD : VIEWPORT_SELECT_LINE, ANSWER_CARET);
    else act(w, VIEWPORT_RESTORE, ANSWER_VIEW);
    if (!w->input_first) w->input_first = e->seq;
    w->input_last = e->seq;
    return RUN_DONE;
}

static void surface(app_window *w, const plat_surface *s)
{
    w->surface = *s;
    if (w->phase == WINDOW_SURFACE) {
        app_result r = build(w);
        if (r.status == APP_OK) w->phase = WINDOW_RENDER;
        else app_fail(w->a, r.why);
        return;
    }
    w->bind_due = true;
}

static window_run event(app_window *w, const plat_event *e)
{
    switch (e->kind) {
    case PLAT_EV_KEY: return key(w, e);
    case PLAT_EV_BUTTON:
    case PLAT_EV_MOTION: return button(w, e);
    case PLAT_EV_SURFACE: surface(w, &e->u.surface); break;
    case PLAT_EV_EXPOSE: w->bind_due = true; break;    /* a full picture */
    case PLAT_EV_CLOSE: quit(w); break;
    case PLAT_EV_LOST: app_fail(w->a, app_why(APP_ORIGIN_PLAT, (int)e->u.loss.code)); break;
    case PLAT_EV_FOCUS: if (!e->u.focused) w->drag = false; break;
    case PLAT_EV_WHEEL: case PLAT_EV_KEYMAP: case PLAT_EV_LEAVE: case PLAT_EV_BLINK:
    case PLAT_EV_TRANSFER: break;
    }
    return RUN_DONE;
}

static bool next_event(app_window *w, plat_event *e)
{
    if (w->holding) {
        *e = w->held;
        w->holding = false;
        return true;
    }
    return plat_poll(w->plat, e).code == PLAT_OK;
}

static void hold(app_window *w, const plat_event *e)
{
    w->held = *e;
    w->holding = true;
}

/* Every event up to one that must wait. A run of wheel events is one
 * scroll. */
static void input(app_window *w)
{
    plat_event e;
    int64_t wheel = 0;
    uint64_t first = 0, last = 0;
    while (w->a->end.step == APP_STEP_MORE && next_event(w, &e)) {
        w->a->moved = true;
        if (e.kind == PLAT_EV_WHEEL) {
            if (!ready(w)) {
                hold(w, &e);
                break;
            }
            wheel += e.u.pointer.dy_q8;
            if (!first) first = e.seq;
            last = e.seq;
            continue;
        }
        if (wheel || event(w, &e) == RUN_AGAIN) {
            hold(w, &e);
            break;
        }
    }
    if (!wheel) return;
    act(w, VIEWPORT_SCROLL_Q8, ANSWER_CARET);
    w->intent.pixels_q8 = wheel * WHEEL_ROWS * w->binding.cell_height;
    if (!w->input_first) w->input_first = first;
    w->input_last = last;
}

/* ---- painting ------------------------------------------------------------ */

static void bind(app_window *w)
{
    uint32_t cw = w->face.cell.width, ch = w->face.cell.height;
    uint32_t pw = w->surface.pixel_w < w->limits.client_width ? w->surface.pixel_w : w->limits.client_width;
    uint32_t ph = w->surface.pixel_h < w->limits.client_height ? w->surface.pixel_h : w->limits.client_height;
    /* Two chrome rows and one of text, or there is nothing to show. */
    if (!cw || !ch || pw < cw || ph < 3u * ch) {
        w->bound = false;
        return;
    }
    render_binding b = { .surface = w->surface.id.incarnation, .geometry = w->binding.geometry + 1u,
        .font = { w->face.version.owner, w->face.version.generation }, .client_width = pw,
        .client_height = ph, .cols = pw / cw, .rows = ph / ch, .cell_width = cw, .cell_height = ch,
        .target_stride = (size_t)pw * sizeof(uint32_t), .sheet = { 0, SHEET_SLOTS },
        .runtime = { SHEET_SLOTS, GLYPH_SLOTS }, .overscan = 1 };
    render_need need;
    render_rc rc = app_paint_bind(w->paint, w->render, w->font, &b, &need);
    switch (rc) {
    case RENDER_OK:
        w->binding = b;
        w->bound = true;
        w->bind_due = false;
        if (w->answer == ANSWER_VIEW) {
            bool first = !w->intent.serial || w->intent.action == VIEWPORT_FOLLOW;
            act(w, first ? VIEWPORT_FOLLOW : VIEWPORT_REFLOW, ANSWER_VIEW);
        }
        w->frame = FRAME_DUE;
        return;
    case RENDER_MORE: case RENDER_WAIT: case RENDER_BUSY: case RENDER_STALE: case RENDER_LOST:
        return;     /* again after the renderer's or the font's wake */
    case RENDER_INVALID: case RENDER_CAPACITY: case RENDER_UNSUPPORTED:
        w->bind_due = false;
        w->bound = false;
        app_fail(w->a, app_why(APP_ORIGIN_PLAT, PLAT_CAPACITY));
        return;
    }
}

static layout_result begin(app_window *w, app_buffer *b)
{
    edit_boundary at;
    edit_read(b->edit, &at);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    uint64_t lines;
    (void)piece_lines_before(v, piece_length(v), &lines);
    uint32_t wide = digits(lines + 1u);
    if (wide < 3u) wide = 3u;       /* (G) no jump at the tenth and hundredth line */
    if (wide > w->gutter) w->gutter = wide;
    (void)tabs_set_modified(w->tabs, 0, unsaved(b));
    w->intent.key = (viewport_key){ b->owner, at.revision + 1u, w->binding.geometry };
    w->intent.origin = w->view;
    w->intent.selection = (viewport_selection){ at.selection.active.cursor, at.selection.active.anchor,
                                                w->preferred };
    app_paint_frame f = { .intent = w->intent,
        .source = { .snapshot = at.snapshot, .validate = file_backing_validate,
                    .rank_serial = b->rank_serial },
        .previous_text = w->change_from, .change = w->change, .tabs = w->tabs,
        .status = { .modified = unsaved(b), .message = status_message(w, b) }, .place = place,
        .gutter_cols = w->gutter, .tab_cols = w->style.width, .margin_rows = 2,
        .input_first = w->input_first, .input_last = w->input_last };
    w->ink = font_async_paint_serial(w->font, w->face.version);
    w->shown_ranks = b->rank_serial;
    return app_paint_begin(w->paint, &f);
}

/* The accepted frame's answer becomes the state. */
static void install(app_window *w, app_buffer *b, const viewport_answer *answer)
{
    edit_boundary at;
    edit_read(b->edit, &at);
    viewport_selection s = w->intent.selection;
    window_answer kind = w->answer;
    w->answer = ANSWER_VIEW;
    if (!viewport_accept(&w->view, &s, &w->intent, answer)) return;
    if (kind == ANSWER_WALK) {
        cmd c = { .id = w->walk };
        if (edit_key(w, b, &c, s.caret, os_now_ns()) == RUN_AGAIN) say(w, "That word was not deleted: try again");
        return;
    }
    w->preferred = s.preferred_col;
    if (kind == ANSWER_CARET &&
        (s.caret != at.selection.active.cursor || s.mark != at.selection.active.anchor))
        (void)app_buffers_caret(b, s.caret, s.mark);
}

static void paint(app_window *w)
{
    app_buffer *b = live(w);
    if (!b || !w->bound || w->frame == FRAME_CLEAN) return;
    uint64_t until = os_now_ns() + SLICE_NS;
    do {
        if (w->frame == FRAME_DUE) {
            layout_result begun = begin(w, b);
            if (begun != LAYOUT_READY) {
                /* The binding or the source moved on: stage the present one. */
                w->bind_due = true;
                return;
            }
            w->frame = FRAME_PENDING;
        }
        app_paint_result r = app_paint_step(w->paint, UTF8_GRAPHEME_BUDGET);
        switch (r.layout) {
        case LAYOUT_MORE: continue;
        case LAYOUT_WAIT: return;       /* the reader's wake */
        case LAYOUT_STALE:
        case LAYOUT_CAPACITY:
            w->bind_due = true;
            return;
        case LAYOUT_CONFLICT:
            say(w, "The file was changed on disk under the open text");
            w->answer = ANSWER_VIEW;
            w->frame = FRAME_CLEAN;
            return;
        case LAYOUT_READY: break;
        }
        switch (r.render) {
        case RENDER_OK:
            w->frame = r.retry_pressure || w->frame == FRAME_AGAIN ? FRAME_DUE : FRAME_CLEAN;
            w->input_first = w->input_last = 0;
            w->a->moved = true;
            install(w, b, &r.answer);
            return;
        case RENDER_MORE: continue;
        case RENDER_STALE: continue;
        case RENDER_WAIT:
        case RENDER_BUSY: return;       /* the renderer's wake */
        case RENDER_LOST:
        case RENDER_INVALID:
        case RENDER_CAPACITY:
        case RENDER_UNSUPPORTED:
            w->bind_due = true;
            return;
        }
    } while (os_now_ns() < until);
    w->a->moved = true;
}

/* ---- the turn ------------------------------------------------------------ */

static void to_font(const work_msg *m, void *ud)
{
    app_window *w = ud;
    (void)font_async_event(w->font, m);
}
static void to_nobody(const work_msg *m, void *ud) { (void)m; (void)ud; }

static void services(app_window *w)
{
    os_wake_drain(&w->wake);
    if (!w->font) return;
    (void)work_mailbox_drain(&w->reader, to_nobody, NULL);
    (void)work_mailbox_drain(&w->workers, to_font, w);
    font_async_update got = { 0 };
    font_async_rc rc = font_async_step(w->font, GLYPH_SLOTS, &got);
    if (rc == FONT_ASYNC_OK && got.version.generation) {
        bool other = got.version.generation != w->face.version.generation;
        w->face = got;
        if (other) w->bind_due = true;
    } else if (rc == FONT_ASYNC_CAPACITY || rc == FONT_ASYNC_LIMIT) {
        say(w, "The font cannot be shown at that size");
    }
    if (w->phase == WINDOW_LIVE) {
        render_wake pending;
        render_notice notice;
        (void)render_pending(w->render, &pending);
        while (pending.feedback.take && pending.feedback.take(pending.feedback.ctx, &notice)) {
            render_rc seen = render_event(w->render, &notice);
            if (seen == RENDER_LOST) w->bind_due = true;
            w->a->moved = true;
        }
        if (w->frame == FRAME_CLEAN &&
            (font_async_paint_serial(w->font, w->face.version) != w->ink || pending.recovery ||
             pending.delivery))
            w->frame = FRAME_DUE;
    }
}

/* What a save or the open ended with. */
static void outcomes(app_window *w, app_buffer *b)
{
    if (b->save == w->seen_save) return;
    w->seen_save = b->save;
    repaint(w);
    switch (b->save) {
    case APP_SAVE_NONE:
    case APP_SAVE_RUNNING: return;
    case APP_SAVE_SAVED: say(w, "Saved"); break;
    case APP_SAVE_CHANGED: say(w, "The file changed on disk. Save again to replace it"); break;
    case APP_SAVE_FAILED: say_why(w, "Not saved: ", b->save_why, ""); break;
    }
    if (w->quit == QUIT_SAVING) {
        w->quit = QUIT_NONE;
        if (b->save == APP_SAVE_SAVED) quit(w);
    }
}

void app_window_step(app_window *w)
{
    app *a = w->a;
    if (w->phase >= WINDOW_SHUT_LAYOUT) return;
    services(w);
    if (w->phase == WINDOW_RENDER) {
        render_rc rc = render_open(&w->render_memory, &w->setup, &w->render);
        if (rc == RENDER_OK) {
            w->phase = WINDOW_LIVE;
            w->bind_due = true;
        } else if (rc != RENDER_MORE && rc != RENDER_WAIT) {
            app_fail(a, app_why(APP_ORIGIN_PLAT, PLAT_UNSUPPORTED));
            return;
        } else if (rc == RENDER_MORE) {
            a->moved = true;
        }
    }
    if (a->active_state == ACTIVE_OPEN_FAILED && a->session == SESSION_SERVING) {
        say_why(w, "Not opened: ", a->active_why, ". This is an empty text");
        (void)app_buffers_open(a, NULL);
    }
    app_buffer *b = live(w);
    if (b && w->phase == WINDOW_LIVE) {
        adopt(w, b);
        outcomes(w, b);
    }
    input(w);
    if (a->session == SESSION_DRAINING || a->end.step != APP_STEP_MORE || w->phase != WINDOW_LIVE) return;
    if (w->bind_due) bind(w);
    paint(w);
}

uint64_t app_window_deadline_ns(const app_window *w)
{
    return w->shut_by ? w->shut_by : OS_DEADLINE_NEVER;
}

/* ---- closing ------------------------------------------------------------- */

bool app_window_shut(app_window *w)
{
    if (!w->shut_by) {
        w->shut_by = os_now_ns() + SHUT_NS;
        if (w->paint) app_paint_cancel(w->paint);
        w->phase = WINDOW_SHUT_LAYOUT;
    }
    os_wake_drain(&w->wake);
    if (w->reader_up) (void)work_mailbox_drain(&w->reader, to_nobody, NULL);
    if (w->workers_up) (void)work_mailbox_drain(&w->workers, to_font, w);
    switch (w->phase) {
    case WINDOW_SURFACE:
    case WINDOW_RENDER:
    case WINDOW_LIVE:
    case WINDOW_SHUT_LAYOUT:
        if (w->layout && layout_close(w->layout) != LAYOUT_READY) break;
        w->phase = WINDOW_SHUT_FONT;
        /* fall through */
    case WINDOW_SHUT_FONT:
        if (w->font && font_async_close(w->font) != FONT_ASYNC_OK) break;
        w->font = NULL;
        w->phase = WINDOW_SHUT_RENDER;
        /* fall through */
    case WINDOW_SHUT_RENDER: {
        render_rc rc = render_close(w->render);
        if (rc == RENDER_MORE) w->a->moved = true;
        if (rc != RENDER_OK) break;
        w->render = NULL;
        if (w->lease && plat_native_unbind(&w->lease).code != PLAT_OK) break;
        w->phase = WINDOW_SHUT_PLAT;
        os_waitset_remove(&w->a->wait, plat_ready_fd(w->plat, PLAT_ORDERED_READY));
    }
        /* fall through */
    case WINDOW_SHUT_PLAT: {
        int reply = plat_ready_fd(w->plat, PLAT_REPLY_READY);
        os_waitset_remove(&w->a->wait, reply);
        if (plat_close(&w->plat).code == PLAT_OK) {
            w->plat = NULL;
            window_free(w);
            return true;
        }
        (void)os_waitset_add(&w->a->wait, reply, OS_WAIT_IN, TAG_WINDOW);
        break;
    }
    }
    /* The X server does not answer. The text's snapshots went with layout;
     * the rest belongs to threads that may still run, and goes with the
     * process. */
    return w->phase >= WINDOW_SHUT_RENDER && os_now_ns() >= w->shut_by;
}
