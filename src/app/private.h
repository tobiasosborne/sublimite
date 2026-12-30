/* The application's own state, shared by its clusters (app_loop, app_buffers,
 * app_save, app_session). Nothing outside src/app/ includes it. */
#ifndef APP_PRIVATE_H
#define APP_PRIVATE_H

#include "app/app_buffers.h"
#include "app/app_conn.h"
#include "app/app_loop.h"
#include "app/app_save.h"
#include "app/app_session.h"
#include "base/base.h"
#include "edit/edit.h"
#include "file/file.h"
#include "work/work.h"

typedef enum count_state {
    COUNT_NONE,          /* nothing to count, or given up */
    COUNT_DUE,           /* to submit when the pool has room */
    COUNT_RUNNING,
    COUNT_ADOPTED        /* every chunk is in the tree's table */
} count_state;

/* One newline count of a mapped original. counts[0, through) is the worker's
 * finished part; the message that carries `through` publishes it. */
typedef struct app_count {
    struct app_count *next;     /* retiring list */
    work_handle handle;
    piece_backing backing;      /* one owner */
    base_arena storage;
    uint32_t *counts;
    uint64_t chunks, done;      /* worker */
    uint64_t through, adopted;  /* UI */
    uint32_t generation;
} app_count;

struct app_buffer {
    app *a;
    app_buffer *prev, *next;    /* session order */
    uint64_t owner;             /* 0 until live */
    app_entry_state state;
    app_call call;              /* OPENED, then CLOSED */
    file *acquiring;
    char open_path[OS_PATH_MAX];
    file_target binding;        /* path "" for untitled */
    piece_tree *tree;           /* owned until edit exists, then borrowed */
    file_source *source;
    edit_buffer *edit;
    uint64_t saved_id;          /* content of the file as last read or saved; 0: of no text known */
    app_save_state save;        /* the last request's */
    uint64_t saves_ended;       /* two in a row can end alike */
    app_diagnosis save_why;     /* of any end but APP_SAVE_SAVED */
    file_expectation found;     /* what APP_CONSENT_REPLACE replaces; with APP_SAVE_HELD */
    unsigned needs;             /* the same: app_consent, never empty */
    app_call save_call;
    count_state counting;
    app_count *count;           /* COUNT_RUNNING */
    bool maintain_due;
    uint64_t rank_serial;       /* counts the slices that may have made lines exact */
};

/* One save at a time, on a worker, from the published snapshot. The job
 * owns every field but handle until it is physically finished. */
typedef struct app_save_job {
    work_handle handle;         /* epoch 0: idle */
    app_buffer *b;
    piece_snapshot *text;
    uint64_t content_id;
    file_expectation expect, found;
    unsigned consent, needs;    /* app_consent */
    bool held;                  /* needs is why; err is then unused */
    int err;                    /* file_err */
    file_save_outcome out;
} app_save_job;

/* What the active slot means for input addressed to it. */
typedef enum app_active_state {
    ACTIVE_NONE, ACTIVE_BUFFER, ACTIVE_OPEN_FAILED
} app_active_state;

typedef enum app_turn { TURN_OUTSIDE, TURN_INSIDE } app_turn;

struct app {
    base_arena memory;          /* holds this struct too */
    app_turn turn;
    bool moved;                 /* this turn changed something */
    app_step_result end;        /* MORE until terminal */

    app_conn conn;
    os_waitset wait;
    unsigned conn_interest;     /* as registered; 0: not registered */
    work_pool *pool;
    piece_reserve *reserve;

    app_session_state session;
    app_call quit;

    app_window *window;         /* NULL: headless */
    app_save_job saving;

    base_pool entries, files, counts;
    app_buffer *first, *last;
    app_buffer *active;         /* ACTIVE_BUFFER only */
    app_active_state active_state;
    app_diagnosis active_why;   /* ACTIVE_OPEN_FAILED only */
    uint64_t owners;            /* given out, none twice */
    app_buffer *maintain_next;
    app_count *retiring;        /* cancelled or complete, job not yet gone */
    uint32_t generation;        /* tags jobs, never reused */
};

/* wait-set tags */
enum { TAG_CONN = 1, TAG_POOL, TAG_WINDOW };
#define APP_COUNT_MAIL UINT32_C(0x41504301)  /* "AP", count, 1 */

/* ---- results ---- */
static inline app_result app_ok(void) { return (app_result){ .status = APP_OK }; }
static inline app_result app_wait(void) { return (app_result){ .status = APP_WAIT }; }
static inline app_diagnosis app_why(app_origin origin, int code)
{
    return (app_diagnosis){ .origin = origin, .code = code };
}
static inline app_result app_refuse(app_origin origin, int code)
{
    return (app_result){ APP_REFUSED, app_why(origin, code) };
}
static inline app_result app_refuse_app(app_err e) { return app_refuse(APP_ORIGIN_APP, (int)e); }

/* ---- app_loop ---- */
void app_send(app *a, app_call *call, app_reply *r);          /* reply and finish */
void app_send_refused(app *a, app_call *call, app_diagnosis why);
void app_send_owner(app *a, app_call *call, const char *kind, uint64_t owner);
void app_fail(app *a, app_diagnosis why);

/* ---- app_save ---- */
void app_save_service(app *a);

/* ---- app_window ---- */
/* The input and paint share of a turn. */
void app_window_step(app_window *w);
/* b published c; the window rebases what it holds. */
void app_window_change(app_window *w, const app_buffer *b, const edit_change *c);
/* Retires the window and frees it; false until every owner has let go. */
bool app_window_shut(app_window *w);
uint64_t app_window_deadline_ns(const app_window *w);

/* ---- app_buffers ---- */
app_buffer *app_buffer_find(app *a, uint64_t owner);
void app_buffers_mail(app *a, const work_msg *m);
void app_buffers_abandon_opens(app *a, app_diagnosis why);
/* Ends everything b holds and removes it; false until its file lets go. No
 * save of b may be running. */
bool app_buffer_release(app_buffer *b);

#endif
