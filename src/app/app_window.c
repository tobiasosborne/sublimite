#include "app/app_window.h"

#include <string.h>

#include "app/app_paint.h"
#include "app/app_trail.h"
#include "app/private.h"
#include "cmd/cmd.h"
#include "config/config.h"
#include "font/font_async.h"
#include "layout/layout.h"
#include "plat/plat.h"
#include "plat/plat_native.h"
#include "render/render.h"
#include "tabs/tabs.h"
#include "trace/trace.h"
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
/* (P) What plat can have queued ahead of a size: PLAT_ORDINARY_CAP events, one
 * paused and the close. */
#define HELD 258u
_Static_assert(APP_TRAIL_CAP == 2u * HELD, "a held click follows the events before it");
/* (G) New bindings one frame may ask for before its motion is given up. */
#define FRAME_TRIES 3u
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
#define MARGIN_ROWS 2u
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

/* What the pending layout's answer is for. Input behind a motion waits for
 * it, since the next command starts from its caret; it does not wait for the
 * frame. */
typedef enum window_answer { ANSWER_VIEW, ANSWER_CARET, ANSWER_WALK } window_answer;

typedef enum window_frame {
    FRAME_CLEAN,
    FRAME_DUE,
    FRAME_PENDING,      /* begun: shows what held then */
    FRAME_AGAIN         /* begun, and another is due behind it */
} window_frame;

/* A question the status row asks. Ctrl+Enter alone answers it, pressed after
 * the question was presented: the key that asks never answers, however often
 * it comes, and the key that answers never asks. It is withdrawn with its
 * message. */
typedef enum window_ask {
    ASK_NONE,
    ASK_DISCARD,        /* end over unsaved texts, all of them */
    ASK_CLOSE,          /* close the text shown over what is not saved in it */
    ASK_REPLACE         /* save over the file, for all the buffer's needs */
} window_ask;

typedef enum window_title {
    TITLE_NONE,         /* not told yet */
    TITLE_PLAIN,
    TITLE_MARKED,       /* unsaved text */
    TITLE_LOST,         /* the text cannot be shown, the status row with it */
    TITLE_ASKS          /* nor can the question */
} window_title;

/* What the window has to show. */
typedef enum window_shows {
    SHOWS_NOTHING,      /* yet: a file is being opened */
    SHOWS_TEXT,
    SHOWS_DRAFT,        /* an empty page: unsaved text that cannot be rebuilt */
    SHOWS_CHECK         /* an empty page: recovery reads a file */
} window_shows;
#define CHECK_OWNER UINT64_MAX      /* the page's of SHOWS_CHECK; the journal gives no such one */

typedef enum window_quit {
    QUIT_NONE,
    QUIT_SAVING,        /* asked while a save ran: decided at its end */
    QUIT_RETURNING      /* the journal is offered to the disk first */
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
    plat_event held[HELD];      /* input in its order, the oldest at first_held */
    app_paint_hit seen[HELD];   /* of a pointer's event: what was on the screen there */
    app_trail trail;            /* the edits a held click may have to follow */
    unsigned first_held, held_count;
    uint64_t behind;            /* the last event the next frame waits for, or 0 */
    bool deaf;                  /* no room: plat is not listened to */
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
    double points, first_points;    /* now, and at the start */
    uint64_t font_serial, ink;

    window_frame frame;
    unsigned tries;             /* failed since the last accepted frame */
    window_answer answer;
    cmd_id walk;
    bool walk_again;            /* its edit waits for the journal: it is walked anew */
    viewport_intent intent;
    bool placed;                /* the intent's answer is in the view */
    viewport_state view;
    uint32_t margin;            /* rows kept between the caret and the edge */
    uint64_t preferred;
    uint64_t owner;             /* the text or page the fields above speak of */
    piece_tree *page;           /* the empty one */
    piece_snapshot *page_text;
    bool counted;               /* every line start is known */
    uint32_t gutter;
    indent_style style;
    edit_change change;
    uint64_t change_from;
    uint64_t input_first, input_last;

    char title[OS_NAME_MAX + 64u];
    window_title titled;        /* what the window shows */
    bool lost;                  /* the last frame met a changed mapping */
    uint64_t saver, seen_saves; /* the owner whose save is to be told, and its saves_ended before */
    app_places places;          /* as shown */
    journal_condition seen_log;
    care_step seen_care;
    bool seen_off;
    const char *message;        /* until the next command, or NULL */
    window_ask ask;
    uint64_t asks;              /* counts the questions */
    uint64_t frame_asks, shown_asks, title_asks;    /* the one the begun frame, the accepted one, the title shows, or 0 */
    uint64_t asked_ns;          /* since when it is known to be on the screen, or 0 */
    size_t asked_of;            /* the unsaved texts that ASK_DISCARD spoke of */
    unsigned agreed;            /* app_consent of the running save that Ctrl+Enter began */
    uint64_t due;               /* the owner whose save was asked for while one ran, or 0 */
    const char *path;           /* as given; NULL once its open has ended */
    bool raise;                 /* to the front, once plat takes it */
    bool telling;               /* message is the word on the damaged journal */
    bool frame_tells, shown_tells;  /* so in the begun frame, and the accepted one */
    bool frame_copies, shown_copies;    /* the same for the word on a copy of the journal */
    bool aside_told;
    bool drafts_told;
    const char *note;           /* of the settings, until the size is known */
    char text[256];             /* storage for a composed one */
    char progress[128];         /* of SHOWS_CHECK */
    char which[48];             /* of the begun frame */
    cmd_scratch scratch;

    app_measure *measure;
    uint64_t measured_from;     /* receipt of the key being measured, or 0 */
};

/* ---- measuring (--trace) ------------------------------------------------- */

static void measure_key(app_window *w, uint64_t t0)
{
    if (!w->measure || w->measured_from) return;
    w->measured_from = t0;
    base_malloc_guard_begin();
}

static void measure_submit(app_window *w)
{
    if (!w->measured_from) return;
    uint64_t now = os_now_ns();
    size_t other;
    w->measure->own += base_malloc_guard_end(&other);
    w->measure->other += other;
    w->measure->keys++;
    render_counters c;
    render_stats(w->render, &c);
    trace_record_at(w->measured_from, TRACE_T0_INGRESS, c.accepted.frame);
    trace_record_at(now, TRACE_T3_RENDER_DONE, c.accepted.frame);
    w->measured_from = 0;
}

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
    w->ask = ASK_NONE;
    w->asked_ns = 0;
    w->telling = false;
    repaint(w);
}

static void ask(app_window *w, window_ask what, const char *question)
{
    say(w, question);
    w->ask = what;
    w->asks++;
}

/* The window shows question number asks, all of it. */
static void asked(app_window *w, uint64_t asks)
{
    if (w->ask != ASK_NONE && asks == w->asks && !w->asked_ns) w->asked_ns = os_now_ns();
}

/* What the window showed went with its size or its place on the screen. The
 * question counts again with the next frame, or title, that has it. What an
 * unmapped window is given counts for nothing: no key comes before it is
 * mapped, and that comes through here. A window behind another one counts as
 * seen. */
static void unshown(app_window *w)
{
    w->asked_ns = 0;
    w->shown_asks = w->title_asks = 0;
}

static void withdraw(app_window *w)
{
    if (w->ask != ASK_NONE) say(w, NULL);
}

static size_t join(char *out, size_t cap, const char *const *part, size_t parts)
{
    size_t n = 0;
    for (size_t i = 0; i < parts; i++) {
        size_t k = strlen(part[i]), room = cap - 1u - n;
        if (k > room) k = room;
        memcpy(out + n, part[i], k);
        n += k;
    }
    out[n] = 0;
    return n;
}

/* The last field of a composed message is NULL. */
static void say_parts(app_window *w, const char *const *part)
{
    size_t n = 0;
    while (part[n]) n++;
    (void)join(w->text, sizeof w->text, part, n);
    say(w, w->text);
}

#define DECIMAL 21u     /* (P) the digits of a uint64_t and the end */
static const char *decimal(uint64_t n, char out[DECIMAL])
{
    char *at = out + DECIMAL - 1u;
    *at = 0;
    do *--at = (char)('0' + n % 10u); while (n /= 10u);
    return at;
}

/* (G) A name in a message has to leave the message its room. */
#define SHORT_NAME 40u
typedef struct short_name { char text[SHORT_NAME + sizeof "\xe2\x80\xa6"]; } short_name;

static const char *leaf_of(const char *path)
{
    const char *slash = path ? strrchr(path, '/') : NULL;
    return !path || !path[0] ? "untitled" : slash ? slash + 1 : path;
}

static const char *shortened(const char *path, short_name *out)
{
    const char *leaf = leaf_of(path);
    size_t n = strlen(leaf);
    if (n <= SHORT_NAME) return leaf;
    for (n = SHORT_NAME; n && ((unsigned char)leaf[n] & 0xc0u) == 0x80u;) n--;
    memcpy(out->text, leaf, n);
    memcpy(out->text + n, "\xe2\x80\xa6", sizeof "\xe2\x80\xa6");
    return out->text;
}

/* Of the text b, which is named when the window shows another one. */
static void say_of(app_window *w, const app_buffer *b, const char *head, const char *middle, const char *tail)
{
    short_name name;
    bool here = b->owner == w->owner;
    say_parts(w, (const char *const[]){ here ? "" : shortened(b->binding.path, &name), here ? "" : ": ",
                                        head, middle, tail, NULL });
}

/* head, the diagnosis' own names, tail. */
static void say_why(app_window *w, const char *head, app_diagnosis why, const char *tail)
{
    say_parts(w, (const char *const[]){ head, app_code_name(why.origin, why.code), why.native ? " " : "",
                                        why.native ? app_code_name(APP_ORIGIN_OS, why.native) : "", tail, NULL });
}

/* Why the draft's page is empty. */
static const char *draft_message(const app_buffer *b)
{
    if (b->why.origin == APP_ORIGIN_APP && b->why.code == APP_ERR_FILE_GONE)
        return "Unsaved text, not shown: its file is gone. Ctrl+W gives it up";
    if (b->why.origin == APP_ORIGIN_APP && b->why.code == APP_ERR_FILE_CHANGED)
        return "Unsaved text, not shown: its file has changed. Ctrl+W gives it up";
    if (b->why.origin == APP_ORIGIN_APP && b->why.code == APP_ERR_FILE_TOUCHED)
        return "Unsaved text, not shown: its file may have changed. Ctrl+W gives it up";
    if (b->why.origin == APP_ORIGIN_JOURNAL && b->why.code == JOURNAL_LIMIT)
        return "Unsaved text, not shown: not enough memory. Ctrl+W gives it up";
    return "Unsaved text, not shown: it cannot be rebuilt now. Ctrl+W gives it up";
}

/* The buffer the window shows once it can be read. */
static app_buffer *live(const app_window *w)
{
    const app *a = w->a;
    return a->active_state == ACTIVE_BUFFER && a->active->state == BUF_LIVE ? a->active : NULL;
}

static window_shows shows(const app_window *w)
{
    const app *a = w->a;
    journal_checking c;
    if (a->session == SESSION_RECOVERING) return app_session_checking(a, &c) ? SHOWS_CHECK : SHOWS_NOTHING;
    if (live(w)) return SHOWS_TEXT;
    return a->active_state == ACTIVE_BUFFER && app_buffer_draft(a->active) ? SHOWS_DRAFT : SHOWS_NOTHING;
}

static uint64_t shown_owner(const app_window *w)
{
    switch (shows(w)) {
    case SHOWS_NOTHING: break;
    case SHOWS_TEXT:
    case SHOWS_DRAFT: return w->a->active->owner;
    case SHOWS_CHECK: return CHECK_OWNER;
    }
    return 0;
}

/* Why the disk was left. */
#define OFF "Crash recovery is off: "
#define SAVED_OFF "Saved. " OFF
static const char *off_message(const app *a)
{
    switch ((os_err)a->care.native) {
    case OS_E_NOSPC: return SAVED_OFF "the disk is full";
    case OS_E_ACCESS: return SAVED_OFF "access to its file is denied";
    case OS_E_IO: return SAVED_OFF "the disk reports errors";
    case OS_OK: case OS_E_NOENT: case OS_E_EXIST: case OS_E_BUSY: case OS_E_LOOP: case OS_E_NOTDIR:
    case OS_E_ISDIR: case OS_E_XDEV: case OS_E_NAMETOOLONG: case OS_E_INVAL: case OS_E_NOTSUP:
    case OS_E_AGAIN: case OS_E_TIMEDOUT: case OS_E_NOMEM: case OS_E_RANGE: case OS_E_INTR:
    case OS_E_REFUSED: case OS_E_OVERFLOW: break;
    }
    return SAVED_OFF "its file cannot be written";
}

/* The word on a copy of the journal, unless a question stands. */
static const char *copy_message(const app_window *w)
{
    if (w->ask != ASK_NONE) return NULL;
    switch (app_journal_copy(w->a)) {
    case APP_COPY_NONE: break;
    case APP_COPY_TO_MEMORY: return "The crash journal moves into memory. Typing goes on in a moment";
    case APP_COPY_TO_DISK: return "The crash journal is written to the disk. Typing goes on in a moment";
    }
    return NULL;
}

static const char *status_message(const app_window *w)
{
    const char *copy = copy_message(w);
    if (copy) return copy;
    if (w->message) return w->message;
    const app_buffer *b = live(w);
    if (!b) return w->owner == CHECK_OWNER ? w->progress : draft_message(w->a->active);
    if (app_journal_down(w->a))
        return "The crash journal cannot be written: typing is refused, saving still works";
    if (b->save == APP_SAVE_RUNNING) return "Saving";
    return w->a->care.off ? off_message(w->a) + sizeof "Saved. " - 1u : NULL;
}

static void say_refused(app_window *w, app_diagnosis why)
{
    /* No text and no edit comes near edit's own limits. */
    if ((why.origin == APP_ORIGIN_EDIT && why.code == EDIT_LIMIT) ||
        (why.origin == APP_ORIGIN_JOURNAL && why.code == JOURNAL_LIMIT))
        say(w, "That change was not made: the crash journal is full. Save and start again");
    else if (why.origin == APP_ORIGIN_JOURNAL || (why.origin == APP_ORIGIN_EDIT && why.code == EDIT_SUSPENDED))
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

/* The nearest size the display and the cells allow. */
static double points_fit(const app_window *w, double points)
{
    ASSERT(w->surface.dpi > 0);     /* display.c falls back to 96 */
    double least = FONT_PX_MIN * 72.0 / w->surface.dpi, most = CELL_H_MAX * 72.0 / w->surface.dpi;
    if (least < FONT_POINTS_MIN) least = FONT_POINTS_MIN;
    if (most > FONT_POINTS_MAX) most = FONT_POINTS_MAX;
    if (least > most) least = most;
    return points > most ? most : points < least ? least : points;
}

/* head and the size, to a tenth of a point. */
static void say_size(app_window *w, const char *head)
{
    char out[24], *at = out + sizeof out;
    unsigned tenths = (unsigned)(w->points * 10.0 + 0.5), left = tenths / 10u;
    *--at = 0;
    if (tenths % 10u) {
        *--at = (char)('0' + tenths % 10u);
        *--at = '.';
    }
    do *--at = (char)('0' + left % 10u); while (left /= 10u);
    size_t n = strlen(head), k = strlen(at);
    ASSERT(n + k + sizeof " pt" <= sizeof w->text);
    memcpy(w->text, head, n);
    memcpy(w->text + n, at, k);
    memcpy(w->text + n + k, " pt", sizeof " pt");
    say(w, w->text);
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
    if (width < CELL_W_MAX) width = CELL_W_MAX;
    if (height < 3u * CELL_H_MAX) height = 3u * CELL_H_MAX;
    uint32_t cols = width / CELL_W_MIN, rows = height / CELL_H_MIN;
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
                   (size_t)rows * sizeof(render_strip) + cells * sizeof(layout_hit) +
                   (rows + 1u) * sizeof(layout_row) + SHEET_SLOTS * sizeof(render_tile_view) +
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
        piece_open_copy(w->a->reserve, NULL, 0, &w->page) != PIECE_OK ||
        piece_snapshot_take(w->page, &w->page_text) != PIECE_OK ||
        !tabs_init(&w->paint_memory, 1, &w->tabs) ||
        app_paint_open(&w->paint_memory, w->layout, &w->limits, &caps, &w->paint, NULL) != RENDER_OK ||
        font_async_open(&w->font_memory, &w->workers, 1, &caps, app_paint_font_sources(w->paint),
                        first, &w->font) != FONT_ASYNC_OK)
        return memory;
    w->setup = (render_setup){ .limits = w->limits, .driver = render_driver_xshm(),
        .native = w->lease, .wake = &w->wake, .recovery_slots = GLYPH_SLOTS,
        .directory_ctx = w->paint, .directory = app_paint_identity };
    w->points = points_fit(w, w->points);
    font_request_now(w);
    if (w->note && !w->message) say_size(w, w->note);
    return app_ok();
}

/* The mark, which an unmodified text's title starts behind. */
#define TITLE_MARK "\xe2\x80\xa2 "

static void title_of(const char *path, char *out, size_t cap)
{
    static const char tail[] = " \xe2\x80\x94 sublimit\xc3\xa9 v2 PREVIEW";
    const char *leaf = leaf_of(path);
    size_t n = strlen(leaf);
    if (n > cap - sizeof tail) n = cap - sizeof tail;
    memcpy(out, leaf, n);
    memcpy(out + n, tail, sizeof tail);
}

static void window_free(app_window *w)
{
    app *a = w->a;
    if (w->measured_from) (void)base_malloc_guard_end(NULL);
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
    w->points = w->first_points = options->font_points;
    w->note = options->note;
    w->path = options->path;
    w->titled = TITLE_PLAIN;    /* plat_open's */
    w->measure = options->measure;
    w->preferred = UINT64_MAX;
    memcpy(w->title, TITLE_MARK, sizeof TITLE_MARK);
    title_of(options->path, w->title + sizeof TITLE_MARK - 1u, sizeof w->title - (sizeof TITLE_MARK - 1u));
    if (os_wake_init(&w->wake) != OS_OK) {
        base_arena_free(&memory);
        return app_refuse(APP_ORIGIN_OS, OS_E_NOMEM);
    }
    plat_result opened = plat_open(&w->plat, &(plat_config){ .backend = PLAT_X11, .title = w->title + sizeof TITLE_MARK - 1u });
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

/* A new action of the view. Its frame replaces a pending one. */
static void act(app_window *w, viewport_action action, window_answer answer)
{
    uint64_t serial = w->intent.serial + 1u;
    w->intent = (viewport_intent){ .serial = serial, .action = action };
    w->placed = false;
    w->margin = MARGIN_ROWS;
    w->answer = answer;
    w->frame = FRAME_DUE;
}

/* Where the place hit was found at is in the present text. The left half of
 * a character stays before it, the right half behind it. */
static uint64_t followed(const app_window *w, const app_paint_hit *hit)
{
    app_trail_hold hold = hit->kind == APP_PAINT_GUTTER ? APP_TRAIL_LINE_START :
                          hit->lo == hit->hi ? APP_TRAIL_LINE_END :
                          hit->byte == hit->lo ? APP_TRAIL_NEXT : APP_TRAIL_PREVIOUS;
    return app_trail_follow(&w->trail, hit->key.text, hit->byte, hold);
}

void app_window_change(app_window *w, const app_buffer *b, const edit_change *c)
{
    if (b != live(w) || b->owner != w->owner) return;
    edit_boundary at;
    edit_read(b->edit, &at);
    app_trail_add(&w->trail, c, piece_snapshot_view(at.snapshot), at.revision + 1u);
    w->change = *c;
    w->change_from = c->revision;   /* text serials are revisions plus one */
    w->view.top.byte = viewport_rebase(w->view.top.byte, c->off, c->old_len, c->new_len, false);
    w->preferred = UINT64_MAX;
    act(w, VIEWPORT_FOLLOW, ANSWER_VIEW);
    withdraw(w);        /* it was asked about another text */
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
static uint32_t digits(uint64_t n)
{
    uint32_t d = 1;
    while (n /= 10u) d++;
    return d;
}

/* The window and its strip carry path's name from now on; false: they did. */
static bool name(app_window *w, const char *path)
{
    char title[sizeof w->title];
    const char *leaf = leaf_of(path);
    memcpy(title, TITLE_MARK, sizeof TITLE_MARK);
    title_of(path, title + sizeof TITLE_MARK - 1u, sizeof title - (sizeof TITLE_MARK - 1u));
    (void)tabs_rename(w->tabs, 0, (const uint8_t *)leaf, strlen(leaf));
    if (strcmp(title, w->title) == 0) return false;
    memcpy(w->title, title, sizeof title);
    w->titled = TITLE_NONE;
    repaint(w);
    return true;
}

#define SAYS_BESIDE "Unsaved text. The file has changed since. Ctrl+S saves it as .recovered"
#define SAYS_BEHIND "Unsaved text of this file is kept. Ctrl+PageDown shows it"
#define SAYS_BACK "Unsaved text is back"
#define SAYS_DRAFT "Unsaved text that cannot be shown is kept. Ctrl+PageDown leads to it"

/* What the last run has to do with b. */
static void greet(app_window *w, const app_buffer *b)
{
    if (b->beside) say(w, SAYS_BESIDE);
    else if (b->next && b->next->beside && strcmp(b->next->binding.path, b->binding.path) == 0) say(w, SAYS_BEHIND);
    else if (b->kept && !b->looked_at) say(w, SAYS_BACK);
}

/* The window turns to another text, or to a page. */
static void adopt(app_window *w)
{
    uint64_t owner = shown_owner(w);
    if (!owner || w->owner == owner) return;
    app_buffer *b = live(w), *old = app_buffer_find(w->a, w->owner);
    if (old && w->owner != CHECK_OWNER) {
        old->scrolled = w->view;
        old->preferred = w->preferred;
        old->looked_at = true;
    }
    edit_boundary at = { .snapshot = w->page_text };
    if (b) edit_read(b->edit, &at);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    const char *path = owner == CHECK_OWNER ? w->path : w->a->active->binding.path;
    tabs_view unused;
    if (tabs_count(w->tabs)) (void)tabs_close(w->tabs, 0, &unused);
    (void)tabs_open(w->tabs, owner, NULL, 0, false, (tabs_view){ 0 }, &unused);
    piece_iter it;
    piece_iter_init(&it, v, 0);
    w->style = indent_detect(&(indent_text){ text_seek, text_next, &it, piece_length(v) });
    w->owner = owner;
    (void)name(w, path);
    bool known = b && b->looked_at;
    w->view = known ? b->scrolled : (viewport_state){ .wrap = viewport_wrap_default(path && path[0] ? path : NULL) };
    w->preferred = known ? b->preferred : UINT64_MAX;
    w->change = (edit_change){ 0 };
    w->change_from = 0;
    w->gutter = 0;
    w->counted = w->lost = w->drag = false;
    app_trail_clear(&w->trail);
    act(w, known || !at.selection.active.cursor ? VIEWPORT_RESTORE : VIEWPORT_FOLLOW, ANSWER_VIEW);
    withdraw(w);        /* it was asked about another text */
    if (!b) return;
    w->path = NULL;
    greet(w, b);
}

/* ---- commands ------------------------------------------------------------ */

typedef enum window_run { RUN_DONE, RUN_AGAIN } window_run;   /* AGAIN: hold the event */

static const char *absent(cmd_id id)
{
    switch (id) {
    case CMD_CUT: case CMD_COPY: case CMD_PASTE: return "The clipboard is not in the preview yet";
    case CMD_NEW: case CMD_OPEN: return "Opening another file is not in the preview yet";
    case CMD_SAVE_AS: return "Save As is not in the preview yet";
    case CMD_TAB_NUMBER: case CMD_RECENT_NEXT: case CMD_RECENT_PREVIOUS:
        return "Not in the preview yet. Ctrl+PageDown and Ctrl+PageUp go to the other texts";
    case CMD_FIND: case CMD_FIND_NEXT: case CMD_FIND_PREVIOUS: return "Find is not in the preview yet";
    case CMD_NONE: case CMD_INSERT: case CMD_NEWLINE: case CMD_TAB: case CMD_UNINDENT:
    case CMD_BACKSPACE: case CMD_DELETE: case CMD_WORD_BACKSPACE: case CMD_WORD_DELETE:
    case CMD_UNDO: case CMD_REDO: case CMD_SELECT_ALL: case CMD_LEFT: case CMD_RIGHT:
    case CMD_UP: case CMD_DOWN: case CMD_WORD_LEFT: case CMD_WORD_RIGHT: case CMD_LINE_START:
    case CMD_LINE_END: case CMD_PAGE_UP: case CMD_PAGE_DOWN: case CMD_DOC_START: case CMD_DOC_END:
    case CMD_SAVE: case CMD_QUIT: case CMD_RECENT_END: case CMD_FONT_LARGER:
    case CMD_FONT_SMALLER: case CMD_FONT_RESET: case CMD_ESCAPE: case CMD_CLOSE_TAB:
    case CMD_TAB_LEFT: case CMD_TAB_RIGHT: break;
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
    if (r.status == APP_WAIT) {
        if (!app_journal_down(w->a)) return RUN_AGAIN;
        say_refused(w, app_journal_why(w->a));
        return RUN_DONE;
    }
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

static void quit_now(app_window *w, bool discard)
{
    app *a = w->a;
    if (a->session == SESSION_DRAINING) return;
    if (a->saving.b) {
        w->quit = QUIT_SAVING;
        say(w, "Saving, then closing");
        return;
    }
    size_t left = app_buffers_places(a).unsaved;
    if (left && !discard) {
        const app_buffer *b = live(w);
        const char *question = "Unsaved changes in another text. Ctrl+Enter discards them and closes";
        char n[DECIMAL];
        if (left > 1u) {
            (void)join(w->text, sizeof w->text, (const char *const[]){ "Unsaved changes in ", decimal(left, n),
                       " texts. Ctrl+Enter discards them and closes" }, 3);
            question = w->text;
        } else if (b && app_buffer_unsaved(b)) {
            question = "Unsaved changes. Ctrl+Enter discards them and closes, Ctrl+S saves";
        }
        w->asked_of = left;
        ask(w, ASK_DISCARD, question);
        return;
    }
    if (discard) app_session_discard(a);
    app_session_shutdown(a);
}

static void quit(app_window *w, bool discard)
{
    app *a = w->a;
    if (!discard && a->session != SESSION_DRAINING && !a->saving.b && app_journal_return(a)) w->quit = QUIT_RETURNING;
    else quit_now(w, discard);
}

/* Closes the text or draft shown. */
static void close_text(app_window *w, app_buffer *b, bool discard)
{
    app *a = w->a;
    bool alone = w->places.count < 2u;
    if (a->saving.b == b) {
        say(w, "A save is still running");
    } else if (alone && !app_buffer_draft(b) && !b->binding.path[0] && !app_buffer_unsaved(b)) {
        say(w, "There is no other text. Ctrl+Q closes the editor");
    } else if (alone && app_journal_down(a)) {
        /* The empty text to follow it needs a record. */
        say(w, "The crash journal cannot be written: the only text stays open");
    } else if (!discard && app_buffer_draft(b)) {
        ask(w, ASK_CLOSE, "It is lost for good then. Ctrl+Enter gives this unsaved text up");
    } else if (!discard && app_buffer_unsaved(b)) {
        ask(w, ASK_CLOSE, "Unsaved changes. Ctrl+Enter discards them and closes this text");
    } else {
        app_result r = app_buffers_close(b);
        if (r.status != APP_OK) say_why(w, "Not closed: ", r.why, "");
    }
}

static void turn(app_window *w, bool back)
{
    if (!app_buffers_turn(w->a, back)) say(w, "There is no other text");
}

static void font_size(app_window *w, double points)
{
    w->points = points_fit(w, points);
    say_size(w, "Font size ");
    font_request_now(w);
}

static void save(app_window *w, app_buffer *b, unsigned consent)
{
    app_result r = app_save_request(b, consent);
    if (r.status == APP_OK) {
        w->agreed = consent;
        w->saver = b->owner;
        w->seen_saves = b->saves_ended;
        return;
    }
    if (r.why.origin == APP_ORIGIN_APP && r.why.code == APP_ERR_NOT_BOUND)
        say(w, "This text has no file name, and Save As is not in the preview yet");
    else if (r.why.origin == APP_ORIGIN_APP && r.why.code == APP_ERR_BUSY)
        say(w, "A save is still running");
    else
        say_why(w, "Not saved: ", r.why, "");
}

/* Ctrl+S while a save runs: one more can wait for its end. */
static void save_next(app_window *w, const app_buffer *b)
{
    if (w->due && w->due != b->owner) say(w, "A save is still running");
    else w->due = b->owner;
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
    case CMD_SAVE:
        if (w->a->saving.b) save_next(w, b);
        else save(w, b, APP_CONSENT_NONE);
        return RUN_DONE;
    case CMD_FONT_LARGER: font_size(w, w->points + FONT_POINTS_STEP); return RUN_DONE;
    case CMD_FONT_SMALLER: font_size(w, w->points - FONT_POINTS_STEP); return RUN_DONE;
    case CMD_FONT_RESET: font_size(w, w->first_points); return RUN_DONE;
    case CMD_TAB_LEFT: turn(w, true); return RUN_DONE;
    case CMD_TAB_RIGHT: turn(w, false); return RUN_DONE;
    case CMD_CLOSE_TAB: close_text(w, b, false); return RUN_DONE;
    case CMD_NONE: case CMD_QUIT: case CMD_ESCAPE: case CMD_RECENT_END:
    case CMD_CUT: case CMD_COPY: case CMD_PASTE: case CMD_SELECT_ALL: case CMD_LEFT: case CMD_RIGHT:
    case CMD_UP: case CMD_DOWN: case CMD_WORD_LEFT: case CMD_WORD_RIGHT: case CMD_LINE_START:
    case CMD_LINE_END: case CMD_PAGE_UP: case CMD_PAGE_DOWN: case CMD_DOC_START: case CMD_DOC_END:
    case CMD_NEW: case CMD_OPEN: case CMD_SAVE_AS: case CMD_RECENT_NEXT:
    case CMD_RECENT_PREVIOUS: case CMD_TAB_NUMBER: case CMD_FIND: case CMD_FIND_NEXT: case CMD_FIND_PREVIOUS: break;
    }
    return RUN_DONE;
}

/* ---- events -------------------------------------------------------------- */

/* A command may start: the text is open and the last answer is in. An edit
 * that no journal takes does not block what it cannot spoil. */
static app_buffer *ready(const app_window *w)
{
    app_buffer *b = live(w);
    if (w->phase != WINDOW_LIVE || !b || b->owner != w->owner || w->answer != ANSWER_VIEW || w->walk_again) return NULL;
    if (app_buffer_editing(b) && !app_journal_down(w->a)) return NULL;
    return b;
}

/* What no ready() text means for an event: every wait there ends by itself,
 * but an open that the journal cannot record. A draft's page has no use for
 * it. */
static window_run waits(const app_window *w)
{
    if (shows(w) == SHOWS_DRAFT && shown_owner(w) == w->owner) return RUN_DONE;
    return live(w) || !app_journal_down(w->a) ? RUN_AGAIN : RUN_DONE;
}

/* The keys that mean something on a draft's page. */
static window_run on_draft(app_window *w, cmd_id id)
{
    app_buffer *b = w->a->active;
    if (b->owner != w->owner) return RUN_AGAIN;     /* it is shown first */
    w->quit = QUIT_NONE;
    if (w->message) say(w, NULL);
    if (id == CMD_TAB_LEFT || id == CMD_TAB_RIGHT) turn(w, id == CMD_TAB_LEFT);
    if (id == CMD_CLOSE_TAB) close_text(w, b, false);
    return RUN_DONE;
}

/* A word on its way out counts as a change. */
static window_run leave(app_window *w)
{
    if (w->answer == ANSWER_WALK) return RUN_AGAIN;
    quit(w, false);
    return RUN_DONE;
}

/* Either Enter key, whatever is held with it. */
static bool enters(const plat_key *k) { return cmd_key(k->keysym, 0, NULL, 0).id == CMD_NEWLINE; }

/* Ctrl+Enter answers the question that was presented before the key went
 * down. While one stands that was not, it does nothing at all. */
static window_run agree(app_window *w, uint64_t received_ns)
{
    if (w->ask == ASK_NONE || !w->asked_ns || received_ns < w->asked_ns) return RUN_DONE;
    if (w->ask == ASK_DISCARD) {
        withdraw(w);
        quit(w, true);
        return RUN_DONE;
    }
    if (w->ask == ASK_CLOSE) {
        app_buffer *b = w->a->active;
        withdraw(w);
        if (b && b->owner == w->owner) close_text(w, b, true);
        return RUN_DONE;
    }
    app_buffer *b = ready(w);
    if (!b) return waits(w);
    withdraw(w);
    save(w, b, b->needs);
    return RUN_DONE;
}

static window_run key(app_window *w, const plat_event *e)
{
    const plat_key *k = &e->u.key;
    if (enters(k)) {
        /* A stale press may be of a key that went down in another window. */
        unsigned mods = k->mods & ~(unsigned)(PLAT_MOD_CAPS | PLAT_MOD_NUM);
        if (k->action == PLAT_PRESS && !k->stale && mods == PLAT_MOD_CTRL) return agree(w, e->t0_ns);
    }
    if (k->action == PLAT_RELEASE) return RUN_DONE;
    cmd c = cmd_key(k->keysym, k->mods, k->utf8, k->text == PLAT_TEXT_INLINE ? k->len : 0);
    if (c.id == CMD_NONE) return RUN_DONE;
    /* A held key is one request. */
    if (k->action == PLAT_REPEAT && (c.id == CMD_QUIT || c.id == CMD_SAVE || c.id == CMD_CLOSE_TAB)) return RUN_DONE;
    if (c.id == CMD_QUIT) return leave(w);
    if (shows(w) == SHOWS_DRAFT) return on_draft(w, c.id);
    app_buffer *b = ready(w);
    if (!b) return waits(w);
    w->quit = QUIT_NONE;
    if (w->message) say(w, NULL);
    measure_key(w, e->t0_ns);
    window_run r = run(w, b, &c, e->t0_ns);
    if (r == RUN_DONE) {
        if (!w->input_first) w->input_first = e->seq;
        w->input_last = e->seq;
        repaint(w);
    }
    return r;
}

/* The view shows the text hit was found in, at the same place. */
static bool still(const app_window *w, const app_paint_hit *hit, uint64_t text)
{
    const viewport_anchor *a = &hit->top, *b = &w->view.top;
    return hit->key.text == text && a->byte == b->byte && a->hscroll_cols == b->hscroll_cols &&
           a->subrow_q8 == b->subrow_q8;
}

/* hit is what e's place showed when it came. */
static window_run button(app_window *w, const plat_event *e, const app_paint_hit *hit)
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
    if (!b) return waits(w);
    if (hit->kind != APP_PAINT_TEXT && (hit->kind != APP_PAINT_GUTTER || hit->byte == UINT64_MAX))
        return RUN_DONE;
    if (hit->key.buffer != b->owner) return RUN_DONE;
    edit_boundary at;
    edit_read(b->edit, &at);
    uint64_t byte = followed(w, hit);
    if (!move) {
        bool again = e->t0_ns - w->click_ns < DOUBLE_CLICK_NS && byte == w->click_byte;
        w->clicks = again ? w->clicks % 3u + 1u : 1u;
        w->click_ns = e->t0_ns;
        w->click_byte = byte;
        w->drag = w->clicks == 1u;
        if (w->message) say(w, NULL);
    }
    bool extend = move || (p->mods & PLAT_MOD_SHIFT);
    if (app_buffers_caret(b, byte, extend ? at.selection.active.anchor : byte).status != APP_OK)
        return RUN_DONE;
    w->preferred = UINT64_MAX;
    w->view.top.visual_end = hit->trailing;
    if (w->clicks > 1u && !move) act(w, w->clicks == 2u ? VIEWPORT_SELECT_WORD : VIEWPORT_SELECT_LINE, ANSWER_CARET);
    else if (still(w, hit, at.revision + 1u)) act(w, VIEWPORT_RESTORE, ANSWER_VIEW);
    else {
        act(w, VIEWPORT_FOLLOW, ANSWER_VIEW);   /* its text may be out of the view by now */
        w->margin = 0;
    }
    if (!w->input_first) w->input_first = e->seq;
    w->input_last = e->seq;
    return RUN_DONE;
}

static void surface(app_window *w, const plat_surface *s)
{
    w->surface = *s;
    unshown(w);
    if (w->phase != WINDOW_SURFACE) {
        w->bind_due = true;
        return;
    }
    plat_result lent = plat_native_bind(w->plat, PLAT_NATIVE_XSHM, s->id, &w->lease);
    /* The window has a newer size, and plat numbers a size and queues its
     * event as one: that event is on its way and tries again. */
    if (lent.code == PLAT_STALE) return;
    app_result r = lent.code == PLAT_OK ? build(w) : app_refuse(APP_ORIGIN_PLAT, (int)lent.code);
    if (r.status == APP_OK) w->phase = WINDOW_RENDER;
    else app_fail(w->a, r.why);
}

static window_run event(app_window *w, const plat_event *e, const app_paint_hit *hit)
{
    switch (e->kind) {
    case PLAT_EV_KEY: return key(w, e);
    case PLAT_EV_BUTTON:
    case PLAT_EV_MOTION: return button(w, e, hit);
    case PLAT_EV_CLOSE: return leave(w);
    case PLAT_EV_SURFACE: case PLAT_EV_EXPOSE: case PLAT_EV_LOST: break;    /* receive's */
    case PLAT_EV_FOCUS: if (!e->u.focused) w->drag = false; break;
    case PLAT_EV_WHEEL: case PLAT_EV_KEYMAP: case PLAT_EV_LEAVE: case PLAT_EV_BLINK:
    case PLAT_EV_TRANSFER: break;
    }
    return RUN_DONE;
}

static void enqueue(app_window *w, const plat_event *e)
{
    /* Before the first surface plat is read past a full queue, because the
     * surface may stand behind it. */
    if (w->held_count == HELD || (w->held_count == HELD - 1u && e->kind != PLAT_EV_CLOSE)) return;
    /* Of moves in a row only the last counts. */
    bool again = w->held_count && e->kind == PLAT_EV_MOTION &&
                 w->held[(w->first_held + w->held_count - 1u) % HELD].kind == PLAT_EV_MOTION;
    if (!again) w->held_count++;
    unsigned at = (w->first_held + w->held_count - 1u) % HELD;
    w->held[at] = *e;
    if (e->kind == PLAT_EV_BUTTON || e->kind == PLAT_EV_MOTION)
        w->seen[at] = app_paint_hit_at(w->paint, (int64_t)e->u.pointer.x_px * RENDER_Q8_ONE,
                                       (int64_t)e->u.pointer.y_px * RENDER_Q8_ONE);
}

/* The window's size and its damage are state: they count at once, whatever
 * input waits before them. The input, and the close with it, keeps its
 * order. */
static void receive(app_window *w)
{
    app *a = w->a;
    plat_event e;
    while (a->end.step == APP_STEP_MORE && (w->held_count < HELD - 1u || w->phase == WINDOW_SURFACE) &&
           plat_poll(w->plat, &e).code == PLAT_OK) {
        switch (e.kind) {
        case PLAT_EV_SURFACE:
            surface(w, &e.u.surface);
            a->moved = true;
            break;
        case PLAT_EV_EXPOSE:            /* a full picture */
            w->bind_due = true;
            a->moved = true;
            break;
        case PLAT_EV_LOST: app_fail(a, app_why(APP_ORIGIN_PLAT, (int)e.u.loss.code)); break;
        case PLAT_EV_KEY: case PLAT_EV_BUTTON: case PLAT_EV_MOTION: case PLAT_EV_CLOSE:
        case PLAT_EV_FOCUS: case PLAT_EV_WHEEL: case PLAT_EV_KEYMAP: case PLAT_EV_LEAVE:
        case PLAT_EV_BLINK: case PLAT_EV_TRANSFER: enqueue(w, &e); break;
        }
    }
    /* What plat still has would wake every wait for the input before it. */
    bool deaf = w->held_count >= HELD - 1u;
    if (deaf == w->deaf) return;
    int fd = plat_ready_fd(w->plat, PLAT_ORDERED_READY);
    if (deaf) os_waitset_remove(&a->wait, fd);
    else if (os_waitset_add(&a->wait, fd, OS_WAIT_IN, TAG_WINDOW) != OS_OK)
        app_fail(a, app_why(APP_ORIGIN_OS, OS_E_NOMEM));
    w->deaf = deaf;
}

/* Every event up to one that must wait. That one stays, and only what was
 * taken counts as progress. A run of wheel events is one scroll. */
static void input(app_window *w)
{
    int64_t wheel = 0;
    uint64_t first = 0, last = 0;
    receive(w);
    if (w->phase == WINDOW_SURFACE) return;
    while (w->a->end.step == APP_STEP_MORE && w->held_count) {
        const plat_event *e = &w->held[w->first_held];
        if (e->kind == PLAT_EV_WHEEL) {
            bool scrolls = ready(w) != NULL;
            if (!scrolls && waits(w) == RUN_AGAIN) break;
            if (scrolls) wheel += e->u.pointer.dy_q8;
            if (scrolls && !first) first = e->seq;
            if (scrolls) last = e->seq;
        } else if (wheel || event(w, e, &w->seen[w->first_held]) == RUN_AGAIN) {
            break;
        }
        w->first_held = (w->first_held + 1u) % HELD;
        w->held_count--;
        w->a->moved = true;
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
    if (!cw || !ch) return;     /* the font is on its way */
    /* Two chrome rows and one of text, also where the window has less: every
     * motion gets its answer, and what waits behind it its turn. */
    if (pw < cw) pw = cw;
    if (ph < 3u * ch) ph = 3u * ch;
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
    case RENDER_MORE: w->a->moved = true; return;
    case RENDER_WAIT: case RENDER_BUSY: case RENDER_STALE: case RENDER_LOST:
        return;     /* again after the renderer's or the font's wake */
    case RENDER_INVALID: case RENDER_CAPACITY: case RENDER_UNSUPPORTED:
        w->bind_due = false;
        w->bound = false;
        app_fail(w->a, app_why(APP_ORIGIN_PLAT, PLAT_CAPACITY));
        return;
    }
}

/* The text shown, or with b NULL the page. */
static layout_result begin(app_window *w, app_buffer *b)
{
    edit_boundary at = { .snapshot = w->page_text };
    if (b) edit_read(b->edit, &at);
    bool modified = b ? app_buffer_unsaved(b) : w->owner != CHECK_OWNER;
    char of[DECIMAL], n[DECIMAL];
    (void)join(w->which, sizeof w->which, (const char *const[]){ decimal(w->places.at, of), "/",
               decimal(w->places.count, n) }, 3);
    const piece_view *v = piece_snapshot_view(at.snapshot);
    uint64_t lines;
    (void)piece_lines_before(v, piece_length(v), &lines);
    uint32_t wide = digits(lines + 1u);
    if (wide < 3u) wide = 3u;       /* (G) no jump at the tenth and hundredth line */
    if (wide > w->gutter) w->gutter = wide;
    (void)tabs_set_modified(w->tabs, 0, modified);
    w->intent.key = (viewport_key){ w->owner, at.revision + 1u, w->binding.geometry };
    w->intent.origin = w->view;
    w->intent.selection = (viewport_selection){ at.selection.active.cursor, at.selection.active.anchor,
                                                w->preferred };
    viewport_intent intent = w->intent;
    if (w->placed) intent.action = VIEWPORT_RESTORE;    /* it has moved the view already */
    app_paint_frame f = { .intent = intent,
        .source = { .snapshot = at.snapshot, .validate = file_backing_validate,
                    .rank_serial = b ? b->rank_serial : 1u },
        .previous_text = w->change_from, .change = w->change, .tabs = w->tabs,
        .status = { .modified = modified, .message = status_message(w), .page = !b,
                    .which = w->places.count > 1u ? w->which : NULL,
                    .narrow = w->ask == ASK_NONE ? NULL : "Widen the window to answer" },
        .gutter_cols = b ? w->gutter : 0u, .tab_cols = w->style.width, .margin_rows = w->margin,
        .input_first = w->input_first, .input_last = w->input_last };
    w->ink = font_async_paint_serial(w->font, w->face.version);
    w->frame_asks = w->ask == ASK_NONE ? 0 : w->asks;
    w->frame_copies = copy_message(w) != NULL;
    w->frame_tells = w->telling && !w->frame_copies;
    return app_paint_begin(w->paint, &f);
}

/* The layout's answer becomes the state, painted or not. */
static void install(app_window *w, app_buffer *b, const viewport_answer *answer)
{
    edit_boundary at = { 0 };
    if (b) edit_read(b->edit, &at);
    viewport_selection s = w->intent.selection;
    window_answer kind = w->answer;
    w->answer = ANSWER_VIEW;
    w->placed = true;
    if (!viewport_accept(&w->view, &s, &w->intent, answer) || !b) return;
    if (kind == ANSWER_WALK) {
        cmd c = { .id = w->walk };
        w->walk_again = edit_key(w, b, &c, s.caret, os_now_ns()) == RUN_AGAIN;
        return;
    }
    w->preferred = s.preferred_col;
    if (kind == ANSWER_CARET &&
        (s.caret != at.selection.active.cursor || s.mark != at.selection.active.anchor))
        (void)app_buffers_caret(b, s.caret, s.mark);
}

/* The binding or the source moved on: the frame begins again on a new
 * binding. One that fails on every binding must not hold the input: its
 * motion is given up, and the next key begins another. */
static void again(app_window *w)
{
    w->a->moved = true;
    if (++w->tries < FRAME_TRIES) {
        w->bind_due = true;
        return;
    }
    w->tries = 0;
    w->answer = ANSWER_VIEW;
    w->frame = FRAME_CLEAN;
}

/* No frame of this text can be painted, one with a message neither: the
 * title tells it. The next key tries again. */
static void unreadable(app_window *w)
{
    w->lost = true;
    w->a->moved = true;
    w->answer = ANSWER_VIEW;
    w->frame = FRAME_CLEAN;
}

/* Input that came while the frame was laid out goes before it: what is
 * painted is the latest state. Only what stood in the queue when that began
 * does, so that a stream of input cannot hold every frame back. */
static bool catches_up(app_window *w)
{
    if (!w->held_count) return false;
    if (!w->behind) w->behind = w->held[(w->first_held + w->held_count - 1u) % HELD].seq;
    return w->held[w->first_held].seq <= w->behind;
}

static void paint(app_window *w)
{
    app_buffer *b = live(w);
    if (!w->owner || shown_owner(w) != w->owner || !w->bound || w->frame == FRAME_CLEAN) return;
    if (w->tries && w->bind_due) return;    /* the renderer's or the font's wake */
    uint64_t until = os_now_ns() + SLICE_NS;
    do {
        if (w->frame == FRAME_DUE) {
            layout_result begun = begin(w, b);
            if (begun != LAYOUT_READY) {
                again(w);
                return;
            }
            w->frame = FRAME_PENDING;
        }
        viewport_answer answer;
        switch (app_paint_layout(w->paint, UTF8_GRAPHEME_BUDGET, &answer)) {
        case LAYOUT_MORE: continue;
        case LAYOUT_WAIT: return;       /* the reader's wake */
        case LAYOUT_STALE:
        case LAYOUT_CAPACITY:
            again(w);
            return;
        case LAYOUT_CONFLICT:
            unreadable(w);
            return;
        case LAYOUT_READY: break;
        }
        install(w, b, &answer);
        if (catches_up(w)) {
            input(w);
            if (w->a->session == SESSION_DRAINING || w->a->end.step != APP_STEP_MORE || shown_owner(w) != w->owner) return;
        }
        if (w->frame == FRAME_DUE) continue;    /* a newer state takes the frame's place */
        receive(w);     /* what came until now was meant for the picture before this one */
        if (w->a->end.step != APP_STEP_MORE) return;
        app_paint_result r = app_paint_step(w->paint, UTF8_GRAPHEME_BUDGET);
        if (r.layout == LAYOUT_CONFLICT) {
            unreadable(w);
            return;
        }
        ASSERT(r.layout == LAYOUT_READY);
        switch (r.render) {
        case RENDER_OK:
            measure_submit(w);
            /* bind gives a low window more rows than it has. A size or map
             * taken just before the submit is not in this frame: the next
             * binding's counts. No test holds the window at that point. */
            w->shown_asks = r.whole_message && !w->bind_due && w->binding.client_height <= w->surface.pixel_h
                          ? w->frame_asks : 0;
            if (!w->shown_asks) w->asked_ns = 0;    /* it was in the picture before */
            w->shown_tells = w->frame_tells;
            w->shown_copies = w->frame_copies;
            w->lost = false;
            w->tries = 0;
            w->frame = r.retry_pressure || w->frame == FRAME_AGAIN ? FRAME_DUE : FRAME_CLEAN;
            w->input_first = w->input_last = 0;
            w->behind = 0;
            w->a->moved = true;
            return;
        case RENDER_MORE: continue;
        case RENDER_STALE: continue;
        case RENDER_WAIT:
        case RENDER_BUSY: return;       /* the renderer's wake */
        case RENDER_LOST:
        case RENDER_INVALID:
        case RENDER_CAPACITY:
        case RENDER_UNSUPPORTED:
            again(w);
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
    } else if (rc == FONT_ASYNC_MORE) {
        w->a->moved = true;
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
        render_counters shown;
        render_stats(w->render, &shown);
        if (shown.presentation == RENDER_PRESENTED) asked(w, w->shown_asks);
        if (shown.presentation == RENDER_PRESENTED && w->telling && w->shown_tells) {
            w->telling = false;
            app_session_told(w->a);
        }
        if (shown.presentation == RENDER_PRESENTED && w->shown_copies) app_journal_copy_shown(w->a);
        if (w->frame == FRAME_CLEAN &&
            (font_async_paint_serial(w->font, w->face.version) != w->ink || pending.recovery ||
             pending.delivery))
            w->frame = FRAME_DUE;
    }
}

static void title(app_window *w)
{
    const app_buffer *b = live(w);
    bool marked = b ? app_buffer_unsaved(b) : w->owner != CHECK_OWNER;
    window_title want = w->lost ? w->ask != ASK_NONE ? TITLE_ASKS : TITLE_LOST
                                : marked ? TITLE_MARKED : TITLE_PLAIN;
    if (want == w->titled && (want != TITLE_ASKS || w->title_asks == w->asks)) return;
    plat_window_cmd c = { .op = PLAT_TITLE };
    switch (want) {
    case TITLE_NONE:
    case TITLE_PLAIN: c.u.title = w->title + sizeof TITLE_MARK - 1u; break;
    case TITLE_MARKED: c.u.title = w->title; break;
    case TITLE_LOST:
        c.u.title = "The file was changed by another program: its text cannot be shown or saved";
        break;
    case TITLE_ASKS:
        c.u.title = w->ask == ASK_DISCARD && w->asked_of == 1u && marked ? "Unsaved changes, and the file was changed by another program: they cannot be "
                                            "shown or saved. Ctrl+Enter discards them and closes" : w->message;
        break;
    }
    if (plat_window(w->plat, &c).code == PLAT_OK) {
        w->titled = want;
        w->title_asks = want == TITLE_ASKS ? w->asks : 0;
        asked(w, w->title_asks);
    }
    else w->a->moved = true;    /* the window's thread is at the one before */
}

/* The question for everything a request has to agree to. */
static const char *held_by(unsigned needs)
{
    bool draft = needs & APP_CONSENT_DRAFT;
    if (needs & APP_CONSENT_REPLACE && needs & APP_CONSENT_PROTECTED)
        return draft ? "Changed on disk, write-protected, and an unrecovered draft needs it. Ctrl+Enter replaces it"
                     : "Changed on disk and write-protected. Ctrl+Enter replaces it";
    if (needs & APP_CONSENT_REPLACE)
        return draft ? "Changed on disk, and an unrecovered draft needs it. Ctrl+Enter replaces it"
                     : "Changed on disk. Ctrl+Enter replaces it";
    if (needs & APP_CONSENT_PROTECTED)
        return draft ? "Write-protected, and an unrecovered draft needs it. Ctrl+Enter replaces it"
                     : "Write-protected. Ctrl+Enter replaces it";
    return "An unrecovered draft still needs this file's old content. Ctrl+Enter saves anyway";
}

/* What an answered save found beyond the agreed facts. */
static const char *news(const app_buffer *b, unsigned agreed)
{
    if (b->found.presence == FILE_ABSENT) return "Deleted on disk, nothing written. Ctrl+S asks again";
    if (b->needs & ~agreed & APP_CONSENT_PROTECTED)
        return "Now write-protected, nothing replaced. Ctrl+S asks again";
    if (b->needs & ~agreed & APP_CONSENT_DRAFT)
        return "An unrecovered draft needs this file, nothing replaced. Ctrl+S asks again";
    if (agreed & APP_CONSENT_REPLACE) return "Changed on disk again, nothing replaced. Ctrl+S asks again";
    return "Changed on disk, nothing replaced. Ctrl+S asks again";
}

static void say_failed(app_window *w, const app_buffer *b)
{
    app_diagnosis why = b->save_why;
    const app_buffer *other = why.origin == APP_ORIGIN_APP && why.code == APP_ERR_OTHER_DEPENDENT ?
                              app_buffer_find(w->a, why.blocker) : NULL;
    short_name name;
    if (other && app_buffer_draft(other)) {
        say_of(w, b, "Not saved: a draft needs this file while crash recovery is off. Ctrl+W on it gives it up", "", "");
    } else if (other) {
        const char *its = shortened(other->binding.path, &name);
        short_name own;
        bool here = b->owner == w->owner;
        say_parts(w, (const char *const[]){ here ? "" : shortened(b->binding.path, &own), here ? "" : ": ", "The text in ", its, " still reads from this file. ",
                  app_buffer_unsaved(other) ? "Save and close " : "Close ", its, " first", NULL });
    } else if (why.origin == APP_ORIGIN_FILE && why.code == FILE_ERR_NOTREG) {
        say_of(w, b, "No longer a regular file, nothing replaced", "", "");
    } else if (why.native == OS_E_NOENT) {
        say_of(w, b, "Not saved: its directory does not exist", "", "");
    } else {
        say_of(w, b, "Not saved: ", app_code_name(why.origin, why.code), "");
        if (why.native) {
            char head[sizeof w->text];
            memcpy(head, w->text, sizeof head);
            say_parts(w, (const char *const[]){ head, " ", app_code_name(APP_ORIGIN_OS, why.native), NULL });
        }
    }
}

/* The end of the last save, of whatever text. A question belongs to the text
 * that is shown; to another one the user has to go first. */
static void told_save(app_window *w)
{
    app *a = w->a;
    app_buffer *b = w->saver ? app_buffer_find(a, w->saver) : NULL;
    if (!b || b->saves_ended == w->seen_saves) return;
    bool here = b == live(w) && b->owner == w->owner, due = w->due == b->owner;
    w->seen_saves = b->saves_ended;
    repaint(w);
    if (due) w->due = 0;
    if (due && (b->save == APP_SAVE_FAILED || (b->save == APP_SAVE_SAVED && app_buffer_unsaved(b)))) {
        save(w, b, APP_CONSENT_NONE);
        if (!a->saving.b) w->quit = QUIT_NONE;  /* a close that waits waits for this one */
        return;
    }
    switch (b->save) {
    case APP_SAVE_NONE:
    case APP_SAVE_RUNNING: return;
    case APP_SAVE_SAVED: {
        bool renamed = here && name(w, b->binding.path);
        if (app_journal_down(a) || a->care.off) say_of(w, b, off_message(a), "", "");
        else if (b->split) say_of(w, b, "Saved; other hard links keep the old text", "", "");
        else if (renamed) say_of(w, b, "Saved as ", leaf_of(b->binding.path), "");
        else say_of(w, b, "Saved", "", "");
        break;
    }
    case APP_SAVE_HELD:
        /* Ctrl+S or a close since the answer asks; the answer itself never. */
        if (!here) say_of(w, b, "Not saved. Go to it and press Ctrl+S for the question", "", "");
        else if (w->agreed && !due && w->quit == QUIT_NONE) say(w, news(b, w->agreed));
        else ask(w, ASK_REPLACE, held_by(b->needs));
        break;
    case APP_SAVE_FAILED: say_failed(w, b); break;
    }
    w->agreed = APP_CONSENT_NONE;
    app_buffer *next = w->due ? app_buffer_find(a, w->due) : NULL;
    w->due = 0;
    if (next && next->state == BUF_LIVE) save(w, next, APP_CONSENT_NONE);
    if (w->quit == QUIT_SAVING && !a->saving.b) {
        w->quit = QUIT_NONE;
        if (b->save == APP_SAVE_SAVED) quit(w, false);
    }
}

/* (G) From here on a size is told in MB. */
#define IN_MB UINT64_C(10000000)

static void progress(app_window *w)
{
    journal_checking c;
    char path[OS_PATH_MAX], now[sizeof w->progress], done[DECIMAL], size[DECIMAL];
    short_name name_of;
    if (!app_session_checking(w->a, &c)) return;
    size_t n = c.path_len < sizeof path ? c.path_len : sizeof path - 1u;
    memcpy(path, c.path, n);
    path[n] = 0;
    uint64_t unit = c.size < IN_MB ? 1000u : 1000000u;
    (void)join(now, sizeof now, (const char *const[]){ "Checking ", shortened(path, &name_of), " for unsaved text: ",
               decimal(c.done / unit, done), " of ", decimal(c.size / unit, size), unit == 1000u ? " kB" : " MB" }, 7);
    if (strcmp(now, w->progress) == 0) return;
    memcpy(w->progress, now, sizeof now);
    repaint(w);
}

/* What the start has to say, one thing after the other as the row is free. */
static void notes(app_window *w)
{
    size_t images;
    if (w->message || !live(w)) return;
    const char *copy = app_session_damaged(w->a, &images);
    if (copy) {
        if (w->a->care.foreign)
            say_parts(w, (const char *const[]){ "The recovery file cannot be used and was left as it is: ", copy, NULL });
        else
            say_parts(w, (const char *const[]){ "The crash journal was damaged. A copy is kept: ", leaf_of(copy), NULL });
        w->telling = true;
    } else if (w->a->care.aside && !w->aside_told) {
        say_parts(w, (const char *const[]){ "The recovery file that could not be used was kept as ", w->a->care.aside, NULL });
        w->aside_told = true;
    } else if (!w->drafts_told && w->places.drafts) {
        say(w, SAYS_DRAFT);
        w->drafts_told = true;
    }
}

/* What changes the picture without a key: the end of a save or of the line
 * count, the state of the journal, and texts that come and go. */
static void outcomes(app_window *w)
{
    const app_buffer *b = live(w);
    uint64_t lines;
    if (b) {
        edit_boundary at;
        edit_read(b->edit, &at);
        const piece_view *v = piece_snapshot_view(at.snapshot);
        bool counted = piece_lines_before(v, piece_length(v), &lines);
        if (counted != w->counted) repaint(w);     /* the rows get their numbers */
        w->counted = counted;
    }
    journal_condition log = journal_state(w->a->log);
    if (log != w->seen_log || w->a->care.step != w->seen_care || w->a->care.off != w->seen_off) repaint(w);
    w->seen_log = log;
    w->seen_care = w->a->care.step;
    if (w->seen_off && !w->a->care.off && w->message && strstr(w->message, OFF)) w->message = NULL;
    w->seen_off = w->a->care.off;
    if (w->quit == QUIT_RETURNING && !app_journal_returning(w->a)) {
        w->quit = QUIT_NONE;
        quit_now(w, false);
    }
    if (w->walk_again && b && log == JOURNAL_HEALTHY && !app_journal_busy(w->a)) {
        w->walk_again = false;
        act(w, w->walk == CMD_WORD_DELETE ? VIEWPORT_WORD_RIGHT : VIEWPORT_WORD_LEFT, ANSWER_WALK);
    }
    app_places now = app_buffers_places(w->a);
    if (now.at != w->places.at || now.count != w->places.count) repaint(w);
    w->places = now;
    if (w->ask == ASK_DISCARD && w->asked_of != now.unsaved) withdraw(w);
    progress(w);
    told_save(w);
    notes(w);
}

/* The file could not be opened. One that does not exist is one to come;
 * otherwise the text has no name, and the window claims none. */
static void open_other(app_window *w, app_diagnosis why)
{
    const char *path = w->path;
    w->path = NULL;
    if (path && why.origin == APP_ORIGIN_FILE && why.native == OS_E_NOENT) {
        app_result r = app_buffers_open_absent(w->a, path);
        if (r.status == APP_OK) {
            say(w, "New file");
            return;
        }
        why = r.why;
    }
    say_why(w, "Not opened: ", why, ". This is an empty text");
    (void)app_buffers_open(w->a, NULL);
}

void app_window_unopened(app_window *w, const char *path, app_diagnosis why)
{
    short_name name;
    say_parts(w, (const char *const[]){ shortened(path, &name), " was not opened: ",
              app_code_name(why.origin, why.code), why.native ? " " : "",
              why.native ? app_code_name(APP_ORIGIN_OS, why.native) : "", NULL });
}

void app_window_raise(app_window *w) { w->raise = true; }

bool app_window_input(const app_window *w) { return w->held_count || w->answer != ANSWER_VIEW || w->walk_again; }

/* The session has nothing to show: a text to come, or an empty one. Without
 * the journal none could be opened; its repair comes back here. */
static void fill(app_window *w)
{
    app *a = w->a;
    if (a->session != SESSION_SERVING || journal_state(a->log) != JOURNAL_HEALTHY) return;
    if (a->active_state == ACTIVE_OPEN_FAILED) open_other(w, a->active_why);
    else if (a->active_state == ACTIVE_NONE) (void)app_buffers_open(a, NULL);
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
    if (w->raise) {
        w->raise = plat_window(w->plat, &(plat_window_cmd){ .op = PLAT_ACTIVATE }).code != PLAT_OK;
        if (w->raise) a->moved = true;
    }
    fill(w);
    if (w->phase == WINDOW_LIVE) {
        adopt(w);
        if (w->owner) outcomes(w);
        if (w->owner && w->owner == shown_owner(w)) title(w);
    }
    input(w);
    if (a->session == SESSION_DRAINING || a->end.step != APP_STEP_MORE || w->phase != WINDOW_LIVE) return;
    if (w->bind_due) bind(w);
    paint(w);
}

uint64_t app_window_deadline_ns(const app_window *w)
{
    /* The steps before the renderer's end by themselves, not by the clock. */
    return w->phase >= WINDOW_SHUT_RENDER ? w->shut_by : OS_DEADLINE_NEVER;
}

/* ---- closing ------------------------------------------------------------- */

bool app_window_shut(app_window *w)
{
    if (!w->shut_by) {
        w->shut_by = os_now_ns() + SHUT_NS;
        /* Nobody reads its events any more; they would wake every wait. */
        os_waitset_remove(&w->a->wait, plat_ready_fd(w->plat, PLAT_ORDERED_READY));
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
        if (w->page_text) piece_snapshot_release(w->page_text);
        if (w->page) piece_close(w->page);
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
