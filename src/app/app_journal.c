/* The care of the crash journal: its repair, its move into memory while the
 * disk refuses it, the way back, and its rotation (v2-a9c.md, section 4, and
 * v2-0fv.30.md). journal.h has the calls; when they are made is decided here.
 * Text waits while a step runs and is refused in CARE_DOWN alone. */
#include "app/private.h"

/* (G) Between two attempts that each may write a whole image. */
#define INTERVAL_NS UINT64_C(5000000000)
/* (P) From here on another doubling would not fit; 2.9 years are no attempt. */
#define INTERVAL_MAX_NS (INTERVAL_NS << 24)
/* From this size on the row says that a copy begins. (G) A pause of 100 ms is
 * noticed. (M) [AC, load 24] 64.6 MiB take 245 ms onto the disk, the slower
 * way: 3.8 ms a MiB, so 26 MiB take 100 ms. (G) Less than that, for a disk
 * that is slower than the one measured. */
#define NOTICED_BYTES (UINT64_C(16) << 20)
/* (G) The end of the wait for the frame that says it, which a hidden window
 * may never get: 15 frames of a 60 Hz screen. */
#define TELL_NS UINT64_C(250000000)

void app_journal_reason(app *a, int native) { if (native) a->care.native = native; }

/* Positions of an older image say nothing about this one. */
void app_journal_grown(app *a, journal_position at)
{
    app_care *c = &a->care;
    if (at.image_epoch < c->seen.image_epoch) return;
    if (at.image_epoch > c->seen.image_epoch || at.file_end > c->seen.file_end) c->seen = at;
}

bool app_journal_down(const app *a) { return a->care.step == CARE_DOWN; }

bool app_journal_busy(const app *a)
{
    switch (a->care.step) {
    case CARE_REPAIR:
    case CARE_TELL_LEAVING:
    case CARE_LEAVING:
    case CARE_RETURNING: return true;
    case CARE_IDLE:
    case CARE_DOWN:
    case CARE_TELL_RETURNING: break;
    }
    return false;
}

app_copy app_journal_copy(const app *a)
{
    if (a->care.seen.file_end < NOTICED_BYTES) return APP_COPY_NONE;
    switch (a->care.step) {
    case CARE_TELL_LEAVING:
    case CARE_LEAVING: return APP_COPY_TO_MEMORY;
    case CARE_TELL_RETURNING:
    case CARE_RETURNING: return APP_COPY_TO_DISK;
    case CARE_IDLE:
    case CARE_REPAIR:
    case CARE_DOWN: break;
    }
    return APP_COPY_NONE;
}

void app_journal_copy_shown(app *a)
{
    if (a->care.step != CARE_TELL_LEAVING && a->care.step != CARE_TELL_RETURNING) return;
    if (!a->care.told) a->moved = true;
    a->care.told = true;
}

static void enter(app *a, care_step to)
{
    a->care.step = to;
    a->moved = true;
}

static void tell(app *a, care_step to)
{
    enter(a, to);
    a->care.told = !a->window || app_journal_copy(a) == APP_COPY_NONE;
    a->care.until = os_now_ns() + TELL_NS;
}

static bool told(const app *a) { return a->care.told || os_now_ns() >= a->care.until; }

static void again_in(app *a, bool dearer)
{
    app_care *c = &a->care;
    if (!c->interval) c->interval = INTERVAL_NS;
    else if (dearer && c->interval < INTERVAL_MAX_NS) c->interval *= 2u;
    c->at = os_now_ns() + c->interval;
}

/* ---- repair, and into memory --------------------------------------------- */

static bool broken(const app *a)
{
    switch (journal_state(a->log)) {
    case JOURNAL_HEALTHY:
    case JOURNAL_RECOVERING: break;
    case JOURNAL_GAP:
    case JOURNAL_WRITEBACK_LOST:
    case JOURNAL_NAME_UNCERTAIN:
    case JOURNAL_PARENT_PENDING: return true;
    }
    return false;
}

/* A gap says at once whether the disk takes the record now; any other repair
 * writes an image, and its WAIT means that this goes on. */
static void repair(app *a)
{
    bool gap = journal_state(a->log) == JOURNAL_GAP;
    switch (journal_reconcile(a->log)) {
    case JOURNAL_OK:
        if (!a->care.off) a->care.native = 0;
        enter(a, CARE_IDLE);
        return;
    case JOURNAL_WAIT:
        if (!gap || journal_state(a->log) != JOURNAL_GAP) return;
        break;
    case JOURNAL_SOURCE:
    case JOURNAL_SUPERSEDED:
    case JOURNAL_DAMAGED:
    case JOURNAL_LIMIT:
    case JOURNAL_NOMEM:
    case JOURNAL_IO: break;
    }
    /* edit keeps the diagnosis of a record of its own to itself. */
    uint64_t space;
    if (gap && os_dir_is_open(&a->journal_dir) && os_dir_space(&a->journal_dir, &space) == OS_OK &&
        space < JOURNAL_PAGE_BYTES) a->care.native = (int)OS_E_NOSPC;
    tell(a, CARE_TELL_LEAVING);
}

static void leave(app *a)
{
    switch (journal_to_memory(a->log)) {
    case JOURNAL_OK:
        if (broken(a)) break;       /* it was there, and even memory refuses the record */
        if (!a->care.off) a->care.interval = 0;
        a->care.off = true;
        a->care.moves++;
        if (a->saving.b) a->saving.b->resolves = 0;     /* its records can be made now */
        again_in(a, false);
        enter(a, CARE_IDLE);
        return;
    case JOURNAL_WAIT: return;
    case JOURNAL_SOURCE:
    case JOURNAL_SUPERSEDED:
    case JOURNAL_DAMAGED:
    case JOURNAL_LIMIT:
    case JOURNAL_NOMEM:
    case JOURNAL_IO: break;
    }
    a->care.at = os_now_ns() + INTERVAL_NS;
    enter(a, CARE_DOWN);
}

/* A torn record is offered again with every turn, which costs one write; an
 * image only by the clock. */
static void down(app *a)
{
    if (journal_state(a->log) == JOURNAL_GAP && journal_reconcile(a->log) == JOURNAL_OK) enter(a, CARE_IDLE);
    else if (!broken(a)) enter(a, CARE_IDLE);
    else if (os_now_ns() >= a->care.at) enter(a, CARE_REPAIR);
}

void app_journal_in_memory(app *a, int native)
{
    app_care *c = &a->care;
    c->off = true;
    app_journal_reason(a, native);
    again_in(a, false);
}

/* ---- the way back -------------------------------------------------------- */

static bool saving(const app *a)
{
    if (a->saving.b) return true;
    for (const app_buffer *b = a->first; b; b = b->next) {
        if (!b->ctl) continue;
        savectl_phase p = savectl_get_model(b->ctl).phase;
        if (p != SAVECTL_IDLE_CLEAN && p != SAVECTL_IDLE_CHANGED) return true;
    }
    return false;
}

static bool editing(const app *a)
{
    for (const app_buffer *b = a->first; b; b = b->next)
        if (app_buffer_editing(b)) return true;
    return a->running != NULL;
}

/* What a copy to the disk must leave free: the largest text still to save. */
static uint64_t spare(const app *a)
{
    uint64_t most = 0;
    for (const app_buffer *b = a->first; b; b = b->next) {
        edit_boundary at;
        if (!app_buffer_unsaved(b)) continue;
        edit_read(b->edit, &at);
        uint64_t n = piece_length(piece_snapshot_view(at.snapshot));
        if (n > most) most = n;
    }
    return most;
}

/* The PREPARED of a save under way would count as on the disk before the
 * directory is synced. Input goes first, unless the user waits for this. */
static bool may_return(const app *a)
{
    if (saving(a) || editing(a) || journal_state(a->log) != JOURNAL_HEALTHY) return false;
    if (a->care.hurry) return true;
    return !a->conn.count && !(a->window && app_window_input(a->window));
}

static void give_back(app *a)
{
    app_care *c = &a->care;
    switch (journal_to_disk(a->log, spare(a))) {
    case JOURNAL_WAIT: return;
    case JOURNAL_OK:
        c->off = c->foreign = false;
        c->native = 0;
        c->interval = 0;
        c->aside = journal_kept_aside(a->log);
        if (c->aside) app_session_aside(a, c->aside);
        break;
    case JOURNAL_DAMAGED: c->stays = c->foreign = true; break;
    case JOURNAL_IO: again_in(a, true); break;
    case JOURNAL_SOURCE:
    case JOURNAL_SUPERSEDED:
    case JOURNAL_LIMIT:
    case JOURNAL_NOMEM: again_in(a, false); break;
    }
    c->hurry = false;
    enter(a, CARE_IDLE);
}

bool app_journal_return(app *a)
{
    if (!a->care.off || a->care.stays) return false;
    a->care.hurry = a->moved = true;
    return true;
}

bool app_journal_returning(const app *a) { return a->care.hurry; }

static void consider_return(app *a)
{
    app_care *c = &a->care;
    if (!c->off || c->stays) return;
    if (!c->hurry && (a->session != SESSION_SERVING || os_now_ns() < c->at)) return;    /* the end asks for it */
    if (may_return(a)) {
        tell(a, CARE_TELL_RETURNING);
    } else if (!c->hurry) {
        again_in(a, false);
    } else if (!a->saving.b && !editing(a)) {
        c->hurry = false;       /* a save that failed is in the way: no attempt */
        a->moved = true;
    }
}

/* ---- rotation ------------------------------------------------------------ */

/* The buffer that kept its text in the old image has been saved, covered or
 * given up. */
static bool blocked(app *a)
{
    app_care *c = &a->care;
    const app_buffer *b = app_buffer_find(a, c->blocked);
    if (b && app_buffer_member(b) && b->saves_ended == c->blocked_saves && (!c->covering || b->cover != COVER_NONE)) return true;
    c->blocked = 0;
    c->covering = false;
    return false;
}

static void rotation_blocked(app *a)
{
    app_care *c = &a->care;
    journal_blocked by;
    if (!journal_rotation_blocked(c->rotation, &by)) return;
    app_buffer *b = app_buffer_find(a, by.owner);
    edit_boundary at;
    c->blocked = by.owner;
    c->blocked_saves = b ? b->saves_ended : 0;
    /* One checkpoint for each text as it is saved: a second one would not help. */
    if (!b || !b->edit || (c->covered == by.owner && c->covered_saves == b->saves_ended)) return;
    edit_read(b->edit, &at);
    if (piece_view_backing(piece_snapshot_view(at.snapshot))) return;
    c->covered = by.owner;
    c->covered_saves = b->saves_ended;
    c->covering = true;
    b->leans = true;
    app_cover_due(b);
}

static void rotation_ended(app *a)
{
    app_care *c = &a->care;
    journal_result got = journal_request_result(c->rotation);
    app_reply r;
    if (got.status == JOURNAL_WAIT) return;
    if (got.status == JOURNAL_SOURCE) rotation_blocked(a);
    journal_request_release(c->rotation);
    c->rotation = NULL;
    a->moved = true;
    switch (got.status) {
    case JOURNAL_OK:
        c->seen = got.position;
        c->rotated = got.position.file_end;
        c->rotate_interval = 0;
        app_reply_begin(&r, c->compact.id, "COMPACTED");
        app_send(a, &c->compact, &r);
        return;
    case JOURNAL_IO:
    case JOURNAL_NOMEM:
        c->rotate_interval = !c->rotate_interval ? INTERVAL_NS
                           : c->rotate_interval < INTERVAL_MAX_NS ? 2u * c->rotate_interval : c->rotate_interval;
        c->rotate_at = os_now_ns() + c->rotate_interval;
        break;
    case JOURNAL_WAIT:
    case JOURNAL_SUPERSEDED:    /* by typing: the next one waits for its barrier */
    case JOURNAL_SOURCE:
    case JOURNAL_LIMIT:
    case JOURNAL_DAMAGED: break;
    }
    app_diagnosis why = app_why(APP_ORIGIN_JOURNAL, (int)got.status);
    why.native = got.native_error;
    app_send_refused(a, &c->compact, why);
}

/* Everything the image is to say is in it, and nothing is on its way: a
 * record behind the start would only make the work vain. An open between its
 * declaration and TABS would be forgotten. */
static bool at_rest(const app *a)
{
    if (a->session != SESSION_SERVING || saving(a) || editing(a) || a->barrier != BARRIER_NONE) return false;
    if (a->tabs_request || a->tabs_writing.version != a->tabs_wanted) return false;
    for (const app_buffer *b = a->first; b; b = b->next)
        if ((b->state != BUF_LIVE && !app_buffer_draft(b)) || b->cover != COVER_NONE) return false;
    return true;
}

static void consider_rotation(app *a)
{
    app_care *c = &a->care;
    if (c->off) {
        if (c->compact.id) app_send_refused(a, &c->compact, app_why(APP_ORIGIN_JOURNAL, JOURNAL_SUPERSEDED));
        return;
    }
    bool grown = c->seen.file_end >= c->rotated && c->seen.file_end - c->rotated >= JOURNAL_ROTATION_BUDGET;
    if (!c->compact.id && (!grown || (c->rotate_at && os_now_ns() < c->rotate_at) || (c->blocked && blocked(a)))) return;
    if (!at_rest(a)) return;
    journal_err e = journal_rotate(a->log, &c->rotation);
    if (e == JOURNAL_OK) a->moved = true;
    else if (e != JOURNAL_WAIT) app_send_refused(a, &c->compact, app_why(APP_ORIGIN_JOURNAL, (int)e));
}

app_result app_journal_compact(app *a, app_call *call)
{
    if (a->care.compact.id) return app_refuse_app(APP_ERR_BUSY);
    a->care.compact = *call;
    *call = (app_call){ 0 };
    a->moved = true;
    return app_ok();
}

void app_journal_let_go(app *a)
{
    if (a->care.rotation) journal_request_release(a->care.rotation);
    a->care.rotation = NULL;
    app_send_refused(a, &a->care.compact, app_why(APP_ORIGIN_APP, APP_ERR_CLOSING));
}

/* ---- the turn ------------------------------------------------------------ */

void app_journal_service(app *a)
{
    app_care *c = &a->care;
    if (!a->log || a->session == SESSION_RECOVERING) return;
    if (c->rotation) rotation_ended(a);
    if (c->step == CARE_IDLE && broken(a)) enter(a, CARE_REPAIR);
    switch (c->step) {
    case CARE_IDLE:
        consider_return(a);
        if (c->step == CARE_IDLE && !c->rotation) consider_rotation(a);
        return;
    case CARE_REPAIR: repair(a); return;
    case CARE_TELL_LEAVING:
        if (!told(a)) return;
        enter(a, CARE_LEAVING);
        /* fallthrough */
    case CARE_LEAVING: leave(a); return;
    case CARE_DOWN: down(a); return;
    case CARE_TELL_RETURNING:
        if (!may_return(a)) {   /* somebody types: at the next interval */
            again_in(a, false);
            enter(a, CARE_IDLE);
            return;
        }
        if (!told(a)) return;
        enter(a, CARE_RETURNING);
        /* fallthrough */
    case CARE_RETURNING: give_back(a); return;
    }
}

uint64_t app_journal_deadline_ns(const app *a)
{
    const app_care *c = &a->care;
    if (!a->log || a->session == SESSION_RECOVERING) return OS_DEADLINE_NEVER;
    switch (c->step) {
    case CARE_IDLE:
        if (c->off && !c->stays && (a->session == SESSION_SERVING || (a->return_tried && c->at > os_now_ns()))) return c->at;
        return !c->off && c->rotate_at > os_now_ns() ? c->rotate_at : OS_DEADLINE_NEVER;
    case CARE_DOWN: return c->at;
    case CARE_TELL_LEAVING:
    case CARE_TELL_RETURNING: return c->until;
    case CARE_REPAIR:
    case CARE_LEAVING:
    case CARE_RETURNING: break;
    }
    return OS_DEADLINE_NEVER;
}
