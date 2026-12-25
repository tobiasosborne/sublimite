#include "app/private.h"

#include <string.h>

/* (P) The longest way out of a transaction that a failure stopped takes five
 * resolves: tests/support/savectl_rig.h, rig_close. */
#define RESOLVES 5u

/* ---- the controller's host ----------------------------------------------- */

static savectl_err of_journal(journal_err e)
{
    switch (e) {
    case JOURNAL_OK: return SAVECTL_OK;
    case JOURNAL_WAIT: return SAVECTL_BUSY;
    case JOURNAL_SOURCE: return SAVECTL_SOURCE;
    case JOURNAL_LIMIT: return SAVECTL_LIMIT;
    case JOURNAL_NOMEM: return SAVECTL_NOMEM;
    case JOURNAL_SUPERSEDED:
    case JOURNAL_DAMAGED:
    case JOURNAL_IO: break;
    }
    return SAVECTL_JOURNAL_IO;
}

static savectl_err checkpoint(void *ctx, const journal_target *target, journal_request **out)
{
    app_buffer *b = ctx;
    journal_target recorded;
    /* Until a recovered text is one of a file again the journal goes on
     * naming the version it was typed over: the next start decides anew. */
    if (b->beside || b->state == BUF_OPENING) {
        app_target_of(&b->binding, &recorded);
        target = &recorded;
    }
    app_result r = app_checkpoint(b, target, savectl_get_model(b->ctl).saved_id, out);
    switch (r.status) {
    case APP_OK: return SAVECTL_OK;
    case APP_WAIT: return SAVECTL_BUSY;
    case APP_REFUSED: break;
    }
    return of_journal((journal_err)r.why.code);
}

/* The inode that e's text reads, or would have to be rebuilt from. */
static bool reads(const app_buffer *e, os_identity *out)
{
    const piece_backing *mapped = e->tree ? piece_view_backing(piece_tree_view(e->tree)) : NULL;
    if (mapped) *out = file_source_stat(mapped->ctx).id;
    else if (app_buffer_draft(e)) *out = e->rests_on;
    else return false;
    return true;
}

/* The other text, or the draft, that the rename would take its bytes from, or
 * NULL. The contract refuses such a save for a text (wave1-app-spec.md,
 * Destination admission): a mapped one cannot go on over a file that is gone
 * (v2-mxx). A draft cannot be saved out of the way, so the user decides. A
 * text given up needs nothing. */
static const app_buffer *dependent(const app_buffer *saver, const file_expectation *displaced, bool draft)
{
    os_identity id;
    if (displaced->presence != FILE_PRESENT) return NULL;
    for (const app_buffer *e = saver->a->first; e; e = e->next)
        if (e != saver && e->state != BUF_CLOSING && app_buffer_draft(e) == draft && reads(e, &id) &&
            os_identity_equal(&id, &displaced->stat.id)) return e;
    return NULL;
}

/* While the journal is in memory the user cannot decide for a draft either:
 * only the image that the disk refused has it, and that needs the file
 * (v2-a9c.md, section 4). */
static const app_buffer *rests_on(const app_buffer *saver, const file_expectation *displaced)
{
    const app_buffer *e = dependent(saver, displaced, false);
    return e || !saver->a->care.off ? e : dependent(saver, displaced, true);
}

/* An open that adopts the file after the save's admission finds the saver
 * bound to it and selects that; so nothing can have come to depend on it
 * since. The look is repeated, because the rename is behind this answer. */
static savectl_err fence(void *ctx, uint64_t token, os_identity incoming)
{
    const app_buffer *b = ctx;
    (void)token;
    if (b->a->saving.b == b) b->a->saving.incoming = incoming;
    /* A recovered save has either renamed or will not. */
    return b->a->saving.b == b && rests_on(b, &b->a->saving.accept) ? SAVECTL_UNSUPPORTED : SAVECTL_OK;
}

/* b's text is the file of its last destination. */
static void installed(app_buffer *b, const file_expectation *is)
{
    memcpy(b->binding.path, b->open_path, sizeof b->binding.path);
    b->binding.expectation = *is;
    b->leans = true;
    if (b->beside) b->why = app_why(APP_ORIGIN_NONE, 0);
    b->beside = false;
}

static void release_fence(void *ctx, uint64_t token, savectl_settlement how)
{
    app_buffer *b = ctx;
    (void)token;
    if (how.result == SAVECTL_INSTALLED) {
        b->key = how.installed.key;
        installed(b, &(file_expectation){ FILE_PRESENT, how.installed.stat });
        b->apart = false;
    }
    b->settled = true;
}

app_diagnosis app_save_attach(app_buffer *b)
{
    app *a = b->a;
    edit_boundary at = { .content_id = b->found_id };
    if (b->edit) edit_read(b->edit, &at);
    savectl_options o = { .session = { b, checkpoint, fence, release_fence }, .pool = a->pool,
                          .reserve = a->reserve, .log = a->log, .source = b->source,
                          .binding = b->binding.path[0] && !b->beside ? &b->binding : NULL, .buffer_id = b->owner,
                          .current_id = at.content_id, .saved_id = b->saved_id };
    journal_target intended;
    file_target now = b->binding;
    savectl_recovery recovered = { &intended, &b->prepared, b->pending };
    if (b->pending) {
        os_err err;
        app_target_of(&b->binding, &intended);
        if (o.binding && file_expectation_observe_path(now.path, &now.expectation, &err) == FILE_OK)
            o.binding = &now;
        o.recovery = &recovered;
    }
    savectl_err e = savectl_create(&b->ctl, &o);
    /* The write validates the bytes it reads by itself, and says so then. */
    if (e == SAVECTL_SOURCE) {
        o.source = NULL;
        e = savectl_create(&b->ctl, &o);
    }
    if (e == SAVECTL_OK) b->pending = NULL;
    b->ctl_saved = b->saved_id;
    b->resolves = 0;
    b->apart = false;
    return e == SAVECTL_OK ? app_why(APP_ORIGIN_NONE, 0) : app_why(APP_ORIGIN_SAVECTL, (int)e);
}

static app_diagnosis failure_of(const savectl_model *m)
{
    app_diagnosis why = { .native = m->failure.native_error, .code = m->failure.service_error };
    switch (m->failure.origin) {
    case SAVECTL_FILE: why.origin = APP_ORIGIN_FILE; return why;
    case SAVECTL_JOURNAL: why.origin = APP_ORIGIN_JOURNAL; return why;
    case SAVECTL_CONTROLLER: break;
    }
    return app_why(APP_ORIGIN_SAVECTL, (int)m->failure.error);
}

static bool resting(savectl_phase p) { return p == SAVECTL_IDLE_CLEAN || p == SAVECTL_IDLE_CHANGED; }

/* One turn of b's controller, and what edit is owed for it. */
static void control(app_buffer *b)
{
    app *a = b->a;
    if (!b->ctl) return;
    savectl_tick(b->ctl);
    if (savectl_runnable(b->ctl)) a->moved = true;
    savectl_model m = savectl_get_model(b->ctl);
    if (b->settled) {
        if (b->marked) edit_save_boundary(b->edit, m.outcome == SAVECTL_SAVED ? EDIT_SAVE_INSTALLED
                                                                              : EDIT_SAVE_RELEASED);
        b->marked = b->settled = false;
        b->resolves = 0;
        a->moved = true;
    }
    if (m.saved_id != b->ctl_saved) {
        b->ctl_saved = m.saved_id;
        a->moved = true;
        if (b->apart) return;
        b->saved_id = m.saved_id;
        if (!m.saved_id && b->edit) edit_save_boundary(b->edit, EDIT_SAVE_FORGOTTEN);
    }
}

/* A transaction that a failure stopped has one way on, which nobody has to
 * choose: withdraw, or finish what the disk already holds. OK when it is
 * over, REFUSED when its last step has failed RESOLVES times. */
static app_result unwind(app_buffer *b)
{
    savectl_model m = savectl_get_model(b->ctl);
    if (resting(m.phase)) return app_ok();
    if (b->resolves < RESOLVES) {
        if (savectl_resolve(b->ctl) == SAVECTL_OK) {
            b->resolves++;
            b->a->moved = true;
        }
        return app_wait();
    }
    /* Refused while it still runs; a stopped one would take it. */
    if (savectl_runnable(b->ctl)) return app_wait();
    return (app_result){ APP_REFUSED, failure_of(&m) };
}

app_result app_save_settle(app_buffer *b) { return b->ctl ? unwind(b) : app_ok(); }

app_result app_save_close(app_buffer *b, bool discard)
{
    if (!b->ctl) return app_ok();
    if (discard) savectl_discard(b->ctl);
    else savectl_close_begin(b->ctl);
    control(b);
    if (!resting(savectl_get_model(b->ctl).phase)) {
        app_result r = unwind(b);
        if (r.status != APP_REFUSED) return r;
        b->resolves = 0;        /* the next turn may try again */
        if (!discard || b->emptied || !b->edit) return r;
        /* The text itself may be in the way, and the user has given it up. */
        app_diagnosis why = app_buffer_empty(b);
        if (why.origin != APP_ORIGIN_NONE) return (app_result){ APP_REFUSED, why };
        b->emptied = true;
        b->a->moved = true;
        return app_wait();
    }
    if (savectl_destroy(b->ctl) != SAVECTL_OK) return app_wait();
    b->ctl = NULL;
    b->a->moved = true;
    return app_ok();
}

/* ---- the workers' halves ------------------------------------------------- */

/* What the file is now. */
static void look_run(work_ctx *w)
{
    app_save_job *j = w->arg;
    /* A text beside its file never replaces one: a name that is free. */
    if (j->b->beside) j->err = app_beside_name(j->b->binding.path, j->to, &j->found, &j->native);
    else j->err = file_expectation_observe_path(j->to, &j->found, &j->native);
    if (j->err == FILE_OK && j->found.presence == FILE_PRESENT && j->found.stat.kind != OS_KIND_FILE)
        j->err = FILE_ERR_NOTREG;   /* no answer makes it one */
}

static void write_run(work_ctx *w)
{
    app_save_job *j = w->arg;
    j->err = file_save_write(j->to, j->text, &j->accept, 0, NULL, &j->out);
    j->native = j->out.oserr;
}

/* The file at the destination is the admitted text, whole, and in the
 * directory for good: its inode, its length and the CRC of all its bytes. */
static void prove_run(work_ctx *w)
{
    app_save_job *j = w->arg;
    const piece_view *text = piece_snapshot_view(j->admitted);
    file_witness is = { j->incoming.volume, j->incoming.index[0], j->incoming.index[1], piece_length(text), 0 };
    piece_iter it;
    piece_iter_init(&it, text, 0);
    const uint8_t *p;
    for (size_t n; (n = piece_iter_next(&it, &p)) != 0;) is.content_crc32c = file_crc32c(is.content_crc32c, p, n);
    file_temp t = { .state = FILE_TEMP_EMPTY };
    j->err = file_temp_recover(&t, j->to, &is, &j->native);
    if (j->err != FILE_OK) return;
    j->err = file_temp_retry_barrier(&t, &j->out);
    j->native = j->out.oserr;
    file_temp_discard(&t);
}

/* True when the job has ended. A refused submit is repeated. */
static bool job_done(app *a, void (*run)(work_ctx *))
{
    app_save_job *j = &a->saving;
    if (!j->handle.epoch) {
        j->handle = work_submit(a->pool, (work_job){ .fn = run, .arg = j, .cls = WORK_BULK });
        return false;
    }
    if (!work_handle_finished(a->pool, j->handle)) return false;
    j->handle = (work_handle){ 0 };
    return true;
}

/* ---- one save ------------------------------------------------------------ */

app_result app_save_request(app_buffer *b, unsigned consent)
{
    app *a = b->a;
    if (b->state != BUF_LIVE) return app_refuse_app(APP_ERR_CLOSING);
    if (!b->binding.path[0]) return app_refuse_app(APP_ERR_NOT_BOUND);
    if (a->saving.b) return app_refuse_app(APP_ERR_BUSY);
    consent &= APP_CONSENT_PROTECTED | (b->save == APP_SAVE_HELD ? b->needs : 0u);
    a->saving = (app_save_job){ .b = b, .step = SAVE_SETTLE, .consent = consent, .moves = a->care.moves };
    memcpy(a->saving.to, b->binding.path, sizeof a->saving.to);
    b->resolves = 0;
    b->save = APP_SAVE_RUNNING;
    b->save_why = app_why(APP_ORIGIN_NONE, 0);
    a->moved = true;
    return app_ok();
}

static void end(app *a, app_save_state state, app_diagnosis why)
{
    app_save_job *j = &a->saving;
    app_buffer *b = j->b;
    app_reply r;
    b->save = state;
    b->save_why = why;
    b->saves_ended++;
    b->split = state == APP_SAVE_SAVED && j->accept.presence == FILE_PRESENT && j->accept.stat.nlink > 1u;
    if (state == APP_SAVE_SAVED) {
        app_reply_begin(&r, b->save_call.id, "SAVED");
        app_reply_u64(&r, b->owner);
        app_reply_u64(&r, j->token);
        app_reply_u64(&r, b->saved_id);
        app_send(a, &b->save_call, &r);
    } else if (j->token) {
        app_reply_begin(&r, b->save_call.id, "SAVE_FAILED");
        app_reply_u64(&r, b->owner);
        app_reply_u64(&r, j->token);
        app_reply_diagnosis(&r, &why);
        app_send(a, &b->save_call, &r);
    } else {
        app_send_refused(a, &b->save_call, why);
    }
    if (j->admitted) piece_snapshot_release(j->admitted);
    *j = (app_save_job){ 0 };
    a->moved = true;
}

static void fail(app *a, app_diagnosis why) { end(a, APP_SAVE_FAILED, why); }

static void go(app *a, save_step to)
{
    a->saving.step = to;
    a->moved = true;
}

static bool same(const file_expectation *x, const file_expectation *y)
{
    return file_expectation_diff(x, y) == FILE_CHG_NONE;
}

/* One look gives every fact a request has to agree to. An owner that may not
 * write is told so, although the rename would work; the write itself refuses
 * any mode but the one looked at. */
static void looked(app *a)
{
    app_save_job *j = &a->saving;
    app_buffer *b = j->b;
    if (j->err != FILE_OK) {
        app_diagnosis why = app_why(APP_ORIGIN_FILE, j->err);
        why.native = j->err == FILE_ERR_IO ? (int)j->native : 0;
        fail(a, why);
        return;
    }
    j->needs = APP_CONSENT_NONE;
    if (b->beside) {
        j->accept = j->found;
        go(a, SAVE_COVER);
        return;
    }
    if (!same(&b->binding.expectation, &j->found)) j->needs |= APP_CONSENT_REPLACE;
    if (j->found.presence == FILE_PRESENT && !(j->found.stat.perm & 0200u)) j->needs |= APP_CONSENT_PROTECTED;
    const app_buffer *draft = a->care.off ? NULL : dependent(b, &j->found, true);   /* else it is refused */
    if (draft) j->needs |= APP_CONSENT_DRAFT;
    if (j->needs & APP_CONSENT_REPLACE) app_cover_due(b);   /* its file no longer brings the text back */
    if ((j->needs & ~j->consent) || ((j->needs & APP_CONSENT_REPLACE) && !same(&b->found, &j->found))) {
        b->found = j->found;
        b->needs = j->needs;
        app_diagnosis why = j->needs & APP_CONSENT_REPLACE ? app_why(APP_ORIGIN_FILE, FILE_ERR_CHANGED)
                                                           : app_why(APP_ORIGIN_OS, OS_E_ACCESS);
        if (draft) why = app_why(APP_ORIGIN_APP, APP_ERR_OTHER_DEPENDENT);
        if (draft) why.blocker = draft->owner;
        end(a, APP_SAVE_HELD, why);
        return;
    }
    j->accept = j->found;
    go(a, SAVE_COVER);
}

/* The user's answer counts for the version found; the controller knows
 * another one, or none. */
static bool other_version(const app *a)
{
    const app_buffer *b = a->saving.b;
    const file_expectation *known = savectl_target_identity(b->ctl);
    return savectl_get_model(b->ctl).phase == SAVECTL_IDLE_CHANGED || !known ||
           !same(known, &a->saving.accept);
}

/* The save would take the bytes of another text: ended, naming that one. */
static bool refused_for_another(app *a)
{
    const app_buffer *other = rests_on(a->saving.b, &a->saving.accept);
    if (!other) return false;
    app_diagnosis why = app_why(APP_ORIGIN_APP, APP_ERR_OTHER_DEPENDENT);
    why.blocker = other->owner;
    fail(a, why);
    return true;
}

static void admit(app *a)
{
    app_save_job *j = &a->saving;
    app_buffer *b = j->b;
    if (!b->ctl) {
        app_diagnosis why = app_save_attach(b);
        if (why.origin != APP_ORIGIN_NONE) {
            fail(a, why);
            return;
        }
    }
    if (!b->beside && other_version(a)) {
        go(a, SAVE_REPLACE);
        return;
    }
    if (refused_for_another(a)) return;
    edit_boundary at;
    if (edit_read(b->edit, &at) != EDIT_IDLE) return;   /* it ends by itself */
    file_target to = b->binding;
    memcpy(to.path, j->to, sizeof to.path);
    to.expectation = j->accept;
    savectl_err e = savectl_save_request(b->ctl, &(savectl_request){
        .snapshot = at.snapshot, .destination = &to, .content_id = at.content_id,
        .displaced_key = b->key });
    savectl_model m = savectl_get_model(b->ctl);
    switch (e) {
    case SAVECTL_OK: break;
    case SAVECTL_BUSY: return;      /* an undo refers to the file: asked again */
    case SAVECTL_JOURNAL_IO:
        if (journal_state(a->log) != JOURNAL_HEALTHY && !app_journal_down(a)) return;   /* it is repaired, or moves */
        go(a, SAVE_DIRECT);
        return;
    case SAVECTL_LIMIT: go(a, SAVE_DIRECT); return;
    case SAVECTL_CHANGED: go(a, SAVE_LOOK); return;
    case SAVECTL_CLOSED:
    case SAVECTL_SOURCE:
    case SAVECTL_NOMEM:
    case SAVECTL_UNSUPPORTED:
    case SAVECTL_FILE_IO: fail(a, failure_of(&m)); return;
    }
    edit_save_boundary(b->edit, EDIT_SAVE_CAPTURED);
    b->marked = true;
    memcpy(b->open_path, j->to, sizeof b->open_path);
    if (j->admitted) piece_snapshot_release(j->admitted);
    j->admitted = piece_snapshot_retain(at.snapshot);
    j->content_id = at.content_id;
    j->token = m.request_id;
    app_reply r;
    app_reply_begin(&r, b->save_call.id, "ADMITTED");
    app_reply_u64(&r, b->owner);
    app_reply_u64(&r, j->token);
    if (b->save_call.id) app_conn_reply(&a->conn, &b->save_call, &r);
    go(a, SAVE_RUN);
}

/* The controller of a version that is gone makes way for one that knows the
 * version agreed to. Keep would adopt whatever it finds at that moment. */
static void replace(app *a)
{
    app_save_job *j = &a->saving;
    app_buffer *b = j->b;
    if (app_save_close(b, false).status != APP_OK) return;
    if (!same(&b->binding.expectation, &j->accept)) {
        b->saved_id = 0;
        edit_save_boundary(b->edit, EDIT_SAVE_FORGOTTEN);
    }
    file_expectation known = b->binding.expectation;
    b->binding.expectation = j->accept;
    app_diagnosis why = app_save_attach(b);
    b->binding.expectation = known;
    if (why.origin != APP_ORIGIN_NONE) fail(a, why);
    else go(a, SAVE_ADMIT);
}

/* These end without a record. */
static bool by_itself(savectl_phase p)
{
    return p == SAVECTL_WRITING || p == SAVECTL_VERIFYING_FD || p == SAVECTL_DIRSYNC_RETRY;
}

static void ran(app *a)
{
    app_save_job *j = &a->saving;
    app_buffer *b = j->b;
    savectl_model m = savectl_get_model(b->ctl);
    if (m.outcome == SAVECTL_SAVED) {
        end(a, APP_SAVE_SAVED, app_why(APP_ORIGIN_NONE, 0));
        return;
    }
    if (app_journal_down(a) && m.phase == SAVECTL_FINISHING) {
        go(a, SAVE_PROVE);      /* only its records are missing, and there are none now */
        return;
    }
    app_result r = unwind(b);
    if (r.status == APP_WAIT) {
        if (app_journal_down(a) && !by_itself(m.phase)) fail(a, app_journal_why(a));
        return;
    }
    if (j->moves != a->care.moves && r.status == APP_OK) {
        j->moves = a->care.moves;       /* the move cancelled it: once more, from the look at the file */
        go(a, SAVE_LOOK);
        return;
    }
    if (m.failure.error == SAVECTL_CHANGED && r.status == APP_OK) {
        j->consent &= ~(unsigned)APP_CONSENT_REPLACE;   /* it was for another version */
        go(a, SAVE_LOOK);
        return;
    }
    fail(a, failure_of(&m));
}

static void written(app *a)
{
    app_save_job *j = &a->saving;
    app_buffer *b = j->b;
    app_diagnosis why = app_why(APP_ORIGIN_FILE, j->err);
    why.native = (int)j->native;
    if (j->bookmarked)
        edit_save_boundary(b->edit, j->err == FILE_OK ? EDIT_SAVE_INSTALLED : EDIT_SAVE_RELEASED);
    piece_snapshot_release(j->text);
    j->text = NULL;
    j->bookmarked = false;
    if (j->err == FILE_ERR_CHANGED) {
        j->consent &= ~(unsigned)APP_CONSENT_REPLACE;
        go(a, SAVE_LOOK);
        return;
    }
    if (j->err == FILE_OK || j->err == FILE_ERR_DIRSYNC) {
        /* Our bytes are in place, and the journal does not know. */
        memcpy(b->open_path, j->to, sizeof b->open_path);
        installed(b, &j->out.installed);
        b->apart = true;
        app_cover_due(b);
    }
    if (j->err != FILE_OK) {
        if (j->err == FILE_ERR_DIRSYNC) {   /* the old version is gone */
            b->saved_id = 0;
            edit_save_boundary(b->edit, EDIT_SAVE_FORGOTTEN);
        }
        fail(a, why);
        return;
    }
    b->saved_id = j->content_id;
    end(a, APP_SAVE_SAVED, app_why(APP_ORIGIN_NONE, 0));
}

/* The user's text is in the file, and what savectl still owes is a record:
 * it writes that at the next save or at the end. */
static void proved(app *a)
{
    app_save_job *j = &a->saving;
    app_buffer *b = j->b;
    if (j->err != FILE_OK) {
        j->consent &= ~(unsigned)APP_CONSENT_REPLACE;   /* it was for another version */
        go(a, SAVE_LOOK);
        return;
    }
    installed(b, &j->out.installed);
    b->apart = true;
    app_cover_due(b);
    if (b->marked) edit_save_boundary(b->edit, EDIT_SAVE_INSTALLED);
    b->marked = false;
    b->saved_id = j->content_id;
    end(a, APP_SAVE_SAVED, app_why(APP_ORIGIN_NONE, 0));
}

static void write_direct(app *a)
{
    app_save_job *j = &a->saving;
    if (!j->text) {
        if (refused_for_another(a)) return;
        edit_boundary at;
        edit_phase phase = edit_read(j->b->edit, &at);
        j->text = piece_snapshot_retain(at.snapshot);
        j->content_id = at.content_id;
        /* An edit held by the journal keeps its boundary: the text saved is
         * the published one before it, and undo then finds no saved mark. */
        j->bookmarked = phase == EDIT_IDLE && !j->b->marked;
        if (j->bookmarked) edit_save_boundary(j->b->edit, EDIT_SAVE_CAPTURED);
    }
    if (job_done(a, write_run)) written(a);
}

/* The journal gave out before the rename: the controller will find our file
 * in its way, and withdraw. */
static bool stranded(const app *a)
{
    if (!app_journal_down(a)) return false;
    switch (savectl_get_model(a->saving.b->ctl).phase) {
    case SAVECTL_PREPARING:
    case SAVECTL_RECOVERY_PENDING_CLEAN:
    case SAVECTL_RECOVERY_PENDING_CHANGED: return true;
    case SAVECTL_IDLE_CLEAN:
    case SAVECTL_IDLE_CHANGED:
    case SAVECTL_RELOADING:
    case SAVECTL_WRITING:
    case SAVECTL_VERIFYING_FD:
    case SAVECTL_DIRSYNC_RETRY:
    case SAVECTL_FINISHING:
    case SAVECTL_CONFLICT_CANCEL: break;
    }
    return false;
}

static void step(app *a)
{
    app_save_job *j = &a->saving;
    app_buffer *b = j->b;
    app_result r;
    switch (j->step) {
    case SAVE_SETTLE:
        r = b->ctl && !app_journal_down(a) ? unwind(b) : app_ok();
        if (r.status == APP_OK) go(a, SAVE_LOOK);
        if (r.status == APP_REFUSED) fail(a, r.why);
        return;
    case SAVE_LOOK:
        if (job_done(a, look_run)) looked(a);
        return;
    case SAVE_COVER:
        if (app_journal_down(a)) go(a, SAVE_DIRECT);
        else if (!(j->needs & APP_CONSENT_REPLACE) || b->cover == COVER_NONE) go(a, SAVE_ADMIT);
        return;
    case SAVE_ADMIT:
        if (app_journal_down(a)) go(a, SAVE_DIRECT);
        else admit(a);
        return;
    case SAVE_REPLACE: replace(a); return;
    case SAVE_RUN:
        if (stranded(a)) go(a, SAVE_DIRECT);
        else ran(a);
        return;
    case SAVE_PROVE:
        if (job_done(a, prove_run)) proved(a);
        return;
    case SAVE_DIRECT: write_direct(a); return;
    }
}

void app_save_controllers(app *a)
{
    for (app_buffer *b = a->first; b; b = b->next) control(b);
}

void app_save_service(app *a)
{
    if (a->saving.b && !app_journal_busy(a)) step(a);
}
