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
#include "journal/journal.h"
#include "work/work.h"

/* One record or barrier this app waits for. NULL is none. */
typedef enum app_effect {
    EFFECT_NONE, EFFECT_PENDING, EFFECT_DONE, EFFECT_FAILED
} app_effect;

/* What an OPENING entry waits for, in order. Each step issues at most one
 * record, so other producers keep their turns. */
typedef enum open_step {
    OPEN_ACQUIRE,        /* the file worker, or a twin to settle */
    OPEN_REGISTER,       /* an owner and its source's key */
    OPEN_DECLARE,        /* the source's GENERATION */
    OPEN_BASE, OPEN_TARGET,
    OPEN_LISTED,         /* the TABS decision that names it */
    OPEN_FAILED          /* physical retirement, then removal */
} open_step;

typedef enum close_step {
    CLOSE_SETTLE,        /* edits, saves, protection */
    CLOSE_OMIT,          /* TABS without it */
    CLOSE_SYNC,          /* that omission durable */
    CLOSE_RETIRE         /* borrowers, then removal */
} close_step;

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
    uint64_t owner;             /* 0 until registered */
    app_entry_state state;
    open_step open;
    close_step close;
    app_diagnosis why;          /* of a failed open */
    app_call call;              /* OPENED, then CLOSED */
    journal_request *effect;    /* the open's or close's record or barrier */
    file *acquiring;
    char open_path[OS_PATH_MAX];
    file_target binding;        /* path "" for untitled */
    piece_tree *tree;           /* owned until edit exists, then borrowed */
    file_source *source;
    uint64_t origin;            /* its bytes' generation, 0 for none */
    edit_buffer *edit;
    uint64_t saved_id;          /* content of the file as last read or saved */
    app_save_state save;        /* the last request's */
    uint64_t saves_ended;       /* two in a row can end alike */
    app_diagnosis save_why;     /* of any end but APP_SAVE_SAVED */
    file_expectation found;     /* what APP_CONSENT_REPLACE replaces; with APP_SAVE_HELD */
    unsigned needs;             /* the same: app_consent, never empty */
    app_call edit_call;         /* an edit held by the journal, reported */
    count_state counting;
    app_count *count;           /* COUNT_RUNNING */
    bool maintain_due;
    uint64_t listed;            /* the TABS version an open or close waits for */
    journal_request *view_request;
    edit_selection view;        /* as last recorded */
    app_call save_call;
    uint64_t rank_serial;       /* counts the slices that may have made lines exact */
};

/* The members of one published TABS decision. */
typedef struct app_tabs {
    uint64_t version, active;
    size_t count;
    uint64_t owner[APP_BUFFERS_MAX];
} app_tabs;

/* A reply owed once a TABS version is effective. */
typedef struct app_tabs_call {
    app_call call;
    uint64_t version, owner;
    const char *kind;
} app_tabs_call;

typedef enum drain_step {
    DRAIN_WINDOW, DRAIN_SETTLE, DRAIN_RECORD, DRAIN_SYNC, DRAIN_RETIRE, DRAIN_CLOSE
} drain_step;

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
    bool bookmarked;            /* edit holds the cutoff */
    int err;                    /* file_err */
    file_save_outcome out;
} app_save_job;

/* The idle barrier of the crash journal. */
typedef enum app_barrier {
    BARRIER_NONE,               /* no text since the last one */
    BARRIER_DUE,                /* at barrier_at */
    BARRIER_VIEW,               /* the record whose position it will cover */
    BARRIER_SYNC
} app_barrier;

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
    drain_step drain;
    journal *log;
    os_dir journal_dir;         /* and its leaf: this run's image, removed at a clean end */
    char journal_name[OS_NAME_MAX];
    app_call quit;
    bool quit_told;             /* SUSPENDED sent for the present obstacle */
    uint64_t drain_version;
    journal_request *final_sync;
    app_barrier barrier;
    uint64_t barrier_at;
    journal_request *barrier_request;

    app_window *window;         /* NULL: headless */
    app_save_job saving;

    base_pool entries, files, counts;
    app_buffer *first, *last;
    app_buffer *active;         /* ACTIVE_BUFFER only */
    app_active_state active_state;
    app_diagnosis active_why;   /* ACTIVE_OPEN_FAILED only */
    app_buffer *running;        /* the head's edit, admitted and unfinished */
    app_buffer *maintain_next;
    app_count *retiring;        /* cancelled or complete, job not yet gone */
    uint32_t generation;        /* tags jobs, never reused */

    uint64_t tabs_wanted;
    journal_request *tabs_request;
    app_tabs tabs_writing, tabs;/* the second one is effective */
    journal_position tabs_at;   /* of the effective one */
    app_tabs_call tabs_calls[APP_FIFO_CAP];
    size_t tabs_call_count;
    journal_tabs_entry tab_entries[APP_BUFFERS_MAX];
    /* (P) Holds TABS at its largest, TARGET and GENERATION. */
    unsigned char payload[40u + JOURNAL_TABS_ENTRY_BYTES * APP_BUFFERS_MAX + JOURNAL_PATH_MAX_BYTES + 72u];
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
void app_send_apply(app *a, app_call *call, const app_buffer *b);
void app_send_suspended(app *a, app_call *call, app_diagnosis why);   /* interim */
void app_fail(app *a, app_diagnosis why);

/* ---- app_session ---- */
/* Appends one control record; *slot must be empty. OK, WAIT (retry on the
 * next turn) or REFUSED. */
app_result app_record(app *a, journal_record_type type, uint64_t owner,
                      const unsigned char *payload, size_t n, journal_request **slot);
/* Where *slot stands; DONE and FAILED release it. DONE is VISIBLE, or
 * DURABLE for a barrier. */
app_effect app_effect_poll(app *a, journal_request **slot, journal_result *out);
app_result app_sync(app *a, journal_position through, journal_request **slot);
/* A new membership or selection to publish; its version. */
uint64_t app_tabs_change(app *a);
/* Answers call with kind and owner once version is effective. The caller
 * has checked tabs_call_count. */
void app_tabs_promise(app *a, app_call *call, const char *kind, uint64_t owner, uint64_t version);
app_diagnosis app_journal_why(const app *a);
void app_target_of(const file_target *t, journal_target *out);

/* The selection of b, recorded when it changed since the last record. */
void app_view_record(app_buffer *b);
/* Text changed: a barrier becomes due. */
void app_session_text(app *a);

/* ---- app_save ---- */
void app_save_service(app *a);

/* ---- app_window ---- */
/* The input and paint share of a turn. */
void app_window_step(app_window *w);
/* b published c; the window rebases what it holds. */
void app_window_change(app_window *w, const app_buffer *b, const edit_change *c);
/* An admitted edit of b ended without effect after its call had returned. */
void app_window_refused(app_window *w, app_diagnosis why);
/* Retires the window and frees it; false until every owner has let go. */
bool app_window_shut(app_window *w);
uint64_t app_window_deadline_ns(const app_window *w);

/* ---- app_buffers ---- */
void app_identity_of(const os_stat *st, journal_wire_identity *out);
app_buffer *app_buffer_find(app *a, uint64_t owner);
/* An edit is admitted and unfinished. */
bool app_buffer_editing(const app_buffer *b);
/* Advances an admitted edit by one slice; OK, or REFUSED with the text as
 * it was. */
app_result app_buffer_continue(app_buffer *b);
void app_buffers_mail(app *a, const work_msg *m);
void app_buffers_abandon_opens(app *a, app_diagnosis why);
/* A member of the next TABS decision. */
bool app_buffer_member(const app_buffer *b);
/* Ends counts and editor of b; true when nothing is left. */
bool app_buffer_retire(app_buffer *b);
void app_buffer_remove(app_buffer *b);

#endif
