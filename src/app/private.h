/* The application's own state, shared by its clusters (app_loop, app_buffers,
 * app_save, app_session, app_journal). Nothing outside src/app/ includes it. */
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
#include "ipc/ipc.h"
#include "journal/journal.h"
#include "savectl/savectl.h"
#include "viewport/viewport.h"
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
    OPEN_SETTLE,         /* a recovered text: the end of the save it was in */
    OPEN_COMPARE,        /* and what its file holds now */
    OPEN_DRAFT,          /* a recovered text that cannot be shown: it stays */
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

/* One by-value checkpoint that makes unsaved text independent of its file
 * (wave1-app-spec.md, erratum 9). */
typedef enum cover_step {
    COVER_NONE,
    COVER_DUE,           /* at the next idle moment of text, save and journal */
    COVER_RUNNING
} cover_step;

/* A VIEW record's opaque bytes, version 1 (G, first): cursor and anchor, u64
 * little-endian each. */
#define APP_VIEW_VERSION 1u
#define APP_VIEW_BYTES 16u
/* (G) edit.h: the first nonzero identity of an incarnation. */
#define APP_FIRST_ID UINT64_C(1)

/* What the file of a recovered text is. */
typedef enum compare_result {
    COMPARE_NONE,        /* the recorded version, gone, or not to be read */
    COMPARE_EQUAL,       /* another version, with exactly the text */
    COMPARE_OTHER
} compare_result;

/* One at a time. While handle names a job it owns the rest. */
typedef struct app_compare {
    app_buffer *b;              /* NULL: idle */
    work_handle handle;
    piece_snapshot *text;
    file_expectation was;       /* as recorded */
    compare_result got;
    char path[OS_PATH_MAX];
} app_compare;

struct app_buffer {
    app *a;
    app_buffer *prev, *next;    /* session order */
    app_buffer *asked_next;     /* while a recovery is installed */
    uint64_t owner;             /* 0 until registered */
    app_entry_state state;
    open_step open;
    close_step close;
    app_diagnosis why;          /* of a failed open or a draft */
    app_call call;              /* OPENED, then CLOSED */
    journal_request *effect;    /* the open's or close's record or barrier */
    file *acquiring;
    char open_path[OS_PATH_MAX];    /* then the destination of the last save */
    os_identity rests_on;       /* a draft whose file is sound: that file, else zero */
    uint64_t was;               /* the owner that TABS names until this open is listed */
    bool handed;                /* by a second start: it may name a file to come */
    bool kept;                  /* owner is one of the last run, with unsaved text */
    bool beside;                /* its file is another version now: binding names what the
                                 * journal does, and a save goes to a name of its own */
    bool unasked;               /* the file that a text is beside: nobody waits for it */
    bool compared;              /* OPEN_COMPARE has its result: */
    compare_result file_is;
    bool discarded;             /* the user has given the text up */
    bool omitted;               /* the session ends without it */
    uint64_t found_id;          /* the content the edit starts with */
    edit_selection view_due;    /* and its selection, to clamp and snap */
    journal_cutoff *pending;    /* of the save that prepared names */
    journal_save prepared;      /* its path is open_path */
    file_target binding;        /* path "" for untitled; the version of the file
                                 * that the user knows */
    piece_tree *tree;           /* owned until edit exists, then borrowed */
    file_source *source;
    uint64_t origin;            /* its bytes' generation, 0 for none */
    edit_buffer *edit;
    uint64_t saved_id;          /* content of the file as last read or saved */

    savectl *ctl;               /* NULL before the edit, and after a refused claim */
    uint64_t ctl_saved;         /* its saved ID as last seen */
    uint64_t key;               /* the declared generation at the binding's name */
    bool marked;                /* edit holds the cutoff of ctl's save */
    bool settled;               /* ctl's save has ended; edit has not heard */
    unsigned resolves;          /* taken by the transaction being ended */
    bool apart;                 /* saved without ctl, which knows an older file */
    bool emptied;               /* the text was given up and is gone */
    bool leans;                 /* recovery of the text needs its file as it was */
    cover_step cover;
    journal_request *cover_request;

    app_save_state save;        /* the last request's */
    bool split;                 /* the last one left other hard links with the old text */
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
    bool looked_at;             /* by the window, which left it so: */
    viewport_state scrolled;
    uint64_t preferred;
};

/* The members of one published TABS decision. */
typedef struct app_tabs {
    uint64_t version, active;
    size_t count;
    uint64_t owner[APP_BUFFERS_MAX];
    bool draft[APP_BUFFERS_MAX];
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

/* What a save waits for, in order. */
typedef enum save_step {
    SAVE_SETTLE,         /* the controller's last transaction, which a failure left */
    SAVE_LOOK,           /* a worker's look at the file */
    SAVE_COVER,          /* the text in the journal, before its file is given up */
    SAVE_ADMIT,          /* a moment at which the controller admits it */
    SAVE_REPLACE,        /* a controller for the version agreed to */
    SAVE_RUN,            /* the controller's transaction */
    SAVE_PROVE,          /* a worker's proof of what the rename left, without the journal */
    SAVE_DIRECT          /* a worker's write, without the journal */
} save_step;

/* One save at a time. While handle names a job it owns text, accept, found,
 * err, native and out. */
typedef struct app_save_job {
    app_buffer *b;              /* NULL: idle */
    save_step step;
    work_handle handle;         /* epoch 0: no job is out */
    unsigned consent, needs;    /* app_consent */
    file_expectation found;     /* by the look */
    file_expectation accept;    /* the version to replace */
    char to[OS_PATH_MAX];       /* the destination */
    uint64_t token;             /* of the admitted transaction, else 0 */
    piece_snapshot *admitted;   /* its text, content_id its content */
    os_identity incoming;       /* and the inode it renames */
    piece_snapshot *text;       /* SAVE_DIRECT */
    uint64_t content_id;
    bool bookmarked;            /* edit holds the cutoff of a direct write */
    uint64_t moves;             /* care's, as this save has allowed for them */
    int err;                    /* file_err */
    os_err native;
    file_save_outcome out;
} app_save_job;

/* The idle barrier of the crash journal. */
typedef enum app_barrier {
    BARRIER_NONE,               /* no text since the last one */
    BARRIER_DUE,                /* at barrier_at */
    BARRIER_VIEW,               /* the record whose position it will cover */
    BARRIER_SYNC
} app_barrier;

/* What is done for the crash journal now. */
typedef enum care_step {
    CARE_IDLE,                  /* nothing: it serves, on the disk or in memory */
    CARE_REPAIR,                /* the disk is asked once more */
    CARE_TELL_LEAVING,          /* the row says what is about to happen */
    CARE_LEAVING,               /* into memory */
    CARE_DOWN,                  /* memory is refused too: so is text, until the next attempt */
    CARE_TELL_RETURNING,
    CARE_RETURNING              /* back to the disk */
} care_step;

typedef struct app_care {
    care_step step;
    bool off;                   /* crash recovery is: the image is in memory */
    bool stays;                 /* there is no way back in this session */
    bool foreign;               /* the file under the journal's name is not this session's to remove */
    bool hurry;                 /* the end waits for one attempt at the way back */
    bool told;                  /* the row has said it, or need not */
    int native;                 /* why the disk was left, an os_err or 0 */
    uint64_t until;             /* of the wait for the row */
    uint64_t at, interval;      /* the next attempt at an image, and to the one after */
    uint64_t moves;             /* into memory, as counted by a save */
    const char *aside;          /* the foreign image's new name, to be told; the journal's */
    journal_position seen;      /* the largest end told by a result */
    uint64_t rotated;           /* the end right after the last rotation; 0 since the start */
    journal_request *rotation;
    app_call compact;
    uint64_t rotate_at, rotate_interval;    /* after a failure */
    uint64_t blocked, blocked_saves;        /* the buffer that the last rotation could not carry, or 0 */
    bool covering;                          /* its text is on the way into the image */
    uint64_t covered, covered_saves;        /* the last one so written */
} app_care;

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
    os_file lock;               /* beside the journal, held as long as it is ours */
    ipc_server ipc;             /* listening only */
    bool listening;
    journal *log;
    journal_request *recovery;  /* until its items and its damage are told */
    const char *damaged_name;   /* borrows it: the first image set aside */
    size_t damaged, damaged_told;
    app_care care;
    bool unopened;              /* the end came before the journal was read */
    bool keep_image;            /* it holds text for the next start */
    os_dir journal_dir;         /* and its leaf: this run's image, removed at a clean end */
    char journal_name[OS_NAME_MAX];
    char journal_path[OS_PATH_MAX];
    app_call quit;
    bool return_tried;          /* one attempt to have the journal on the disk at the end */
    bool quit_told;             /* SUSPENDED is sent, once for a QUIT */
    uint64_t drain_version;
    journal_request *final_sync;
    app_barrier barrier;
    uint64_t barrier_at;
    journal_request *barrier_request;

    app_window *window;         /* NULL: headless */
    app_save_job saving;
    app_compare comparing;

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
enum { TAG_CONN = 1, TAG_POOL, TAG_WINDOW, TAG_IPC };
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

/* ---- app_beside ---- */
/* What the file at b's binding is to b's tree; false while a worker looks. */
bool app_compare_step(app_buffer *b, compare_result *out);
bool app_compare_retire(app_buffer *b);     /* false while its job runs */
/* The first free name of path's own with .recovered, or -2 and on; a worker's. */
int app_beside_name(const char *path, char out[OS_PATH_MAX], file_expectation *is, os_err *err);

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

/* Tells the parent, or the window, the name a foreign image has now. */
void app_session_aside(app *a, const char *name);
/* The journal's file goes with a session that leaves nothing in it. */
void app_session_unlink(app *a);
/* b's text by value, with target and the ID of target's content. OK, WAIT,
 * or REFUSED. */
app_result app_checkpoint(app_buffer *b, const journal_target *target, uint64_t saved_id,
                          journal_request **out);
/* Asks for b's text to be made independent of its file. */
void app_cover_due(app_buffer *b);

/* ---- app_journal ---- */
void app_journal_service(app *a);
uint64_t app_journal_deadline_ns(const app *a);
/* No record can be made, on the disk or in memory: text is refused, and a
 * save goes to the disk without the journal. */
bool app_journal_down(const app *a);
/* The journal takes no record now and will, or go down: text and saves wait. */
bool app_journal_busy(const app *a);
/* A result's position and its native error, for the size and the reason. */
void app_journal_grown(app *a, journal_position at);
void app_journal_reason(app *a, int native);
/* The session starts in memory. */
void app_journal_in_memory(app *a, int native);
/* One attempt at the way back now, for the end. False: there is none to make. */
bool app_journal_return(app *a);
bool app_journal_returning(const app *a);
/* A copy large enough to be noticed: the row names it before it starts. */
typedef enum app_copy { APP_COPY_NONE, APP_COPY_TO_MEMORY, APP_COPY_TO_DISK } app_copy;
app_copy app_journal_copy(const app *a);
void app_journal_copy_shown(app *a);
/* COMPACT: takes the call. */
app_result app_journal_compact(app *a, app_call *call);
void app_journal_let_go(app *a);

/* ---- app_alone ---- */
/* The journal's lock. REFUSED with APP_ERR_LOCKED while another editor has it. */
app_result app_alone_claim(app *a);
/* Takes files from later starts; then their share of a turn, and the end. */
void app_alone_listen(app *a);
void app_alone_answer(app *a);
void app_alone_deaf(app *a);

/* ---- app_recover ---- */
/* The journal's items, once it has them, as entries. */
void app_recover_service(app *a);

/* ---- app_save ---- */
/* Each controller's share of a turn. A controller that stops says so to
 * nobody, so this comes before all that waits for one. */
void app_save_controllers(app *a);
void app_save_service(app *a);
/* The controller of b's binding, with b's saved ID, and with the open save
 * that b was recovered in. */
app_diagnosis app_save_attach(app_buffer *b);
/* Ends the controller: OK once it has gone, WAIT while an effect is out,
 * REFUSED when only the user's word could end it. discard is that word. */
app_result app_save_close(app_buffer *b, bool discard);
/* Ends a save that nobody waits for: the one b was recovered in. OK, WAIT, or
 * REFUSED when it stays as it is until the next save of b. */
app_result app_save_settle(app_buffer *b);

/* ---- app_window ---- */
/* The input and paint share of a turn. */
void app_window_step(app_window *w);
/* Input waits to be taken. */
bool app_window_input(const app_window *w);
/* b published c; the window rebases what it holds. */
void app_window_change(app_window *w, const app_buffer *b, const edit_change *c);
/* An admitted edit of b ended without effect after its call had returned. */
void app_window_refused(app_window *w, app_diagnosis why);
/* Retires the window and frees it; false until every owner has let go. */
bool app_window_shut(app_window *w);
uint64_t app_window_deadline_ns(const app_window *w);
/* A second start handed something over: the window comes to the front. */
void app_window_raise(app_window *w);
/* A file handed over could not be opened. */
void app_window_unopened(app_window *w, const char *path, app_diagnosis why);

/* ---- app_buffers ---- */
void app_identity_of(const os_stat *st, journal_wire_identity *out);
/* An empty text in place of b's, whose controller cannot let it go. */
app_diagnosis app_buffer_empty(app_buffer *b);
app_buffer *app_buffer_find(app *a, uint64_t owner);
app_buffer *app_buffer_new(app *a);     /* the last one; NULL at capacity */
/* Unsaved text of the last run that cannot be shown. */
bool app_buffer_draft(const app_buffer *b);
/* Text that is in no file. */
bool app_buffer_unsaved(const app_buffer *b);
/* A second start's file. It opens behind the text shown, which stays usable,
 * and comes to the front when it is there. */
app_result app_buffers_hand(app *a, const char *path);
/* Selects the next text or draft in session order, or the one before, and
 * around. False: there is no other. */
bool app_buffers_turn(app *a, bool back);
typedef struct app_places {
    size_t at, count;           /* the active one, from 1, or 0; texts and drafts */
    size_t unsaved, drafts;
} app_places;
app_places app_buffers_places(const app *a);
/* The recovered entries are in place; asked are this start's own. */
void app_buffers_recovered(app *a, app_buffer *asked, app_buffer *active);
/* No entry of the last run is still on its way. */
bool app_buffers_installed(const app *a);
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
