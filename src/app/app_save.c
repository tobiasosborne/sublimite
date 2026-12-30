#include "app/private.h"

/* One look: what the file is, and what a request has to agree to before it is
 * replaced. An owner that may not write is told so, although the rename would
 * work; file_save_write refuses any mode but the one looked at here. */
static bool look(app_save_job *j)
{
    const app_buffer *b = j->b;
    os_err native;
    j->needs = APP_CONSENT_NONE;
    if (file_expectation_observe_path(b->binding.path, &j->found, &native) != FILE_OK) {
        j->err = FILE_ERR_IO;
        j->out.oserr = native;
        return false;
    }
    bool present = j->found.presence == FILE_PRESENT;
    if (present && j->found.stat.kind != OS_KIND_FILE) {
        j->err = FILE_ERR_NOTREG;   /* no answer makes it one */
        return false;
    }
    if (file_expectation_diff(&b->binding.expectation, &j->found) != FILE_CHG_NONE)
        j->needs |= APP_CONSENT_REPLACE;
    if (present && !(j->found.stat.perm & 0200u)) j->needs |= APP_CONSENT_PROTECTED;
    return true;
}

/* The job. The file is looked at first, and once more when the write finds
 * another version than the one expected or agreed to. */
static void save_run(work_ctx *w)
{
    app_save_job *j = w->arg;
    if (!look(j)) return;
    j->held = (j->needs & ~j->consent) != 0;
    if (j->held) return;
    j->err = file_save_write(j->b->binding.path, j->text, &j->expect, 0, NULL, &j->out);
    if (j->err != FILE_ERR_CHANGED || !look(j)) return;
    j->needs |= APP_CONSENT_REPLACE;
    j->held = true;
}

app_result app_save_request(app_buffer *b, unsigned consent)
{
    app *a = b->a;
    app_save_job *j = &a->saving;
    if (!b->binding.path[0]) return app_refuse_app(APP_ERR_NOT_BOUND);
    if (j->b) return app_refuse_app(APP_ERR_BUSY);
    if (b->save != APP_SAVE_HELD) consent &= ~(unsigned)APP_CONSENT_REPLACE;
    edit_boundary at = edit_read(b->edit);
    *j = (app_save_job){ .b = b, .text = piece_snapshot_retain(at.snapshot),
                         .content_id = at.content_id, .consent = consent,
                         .expect = consent & APP_CONSENT_REPLACE ? b->found : b->binding.expectation };
    j->handle = work_submit(a->pool, (work_job){ .fn = save_run, .arg = j, .cls = WORK_BULK });
    if (!j->handle.epoch) {
        piece_snapshot_release(j->text);
        *j = (app_save_job){ 0 };
        return app_refuse_app(APP_ERR_BUSY);
    }
    edit_save_boundary(b->edit, EDIT_SAVE_CAPTURED);
    b->save = APP_SAVE_RUNNING;
    b->save_why = app_why(APP_ORIGIN_NONE, 0);
    a->moved = true;
    return app_ok();
}

/* Whether the file can still be the one from before the save. */
static bool file_kept(file_pub pub)
{
    switch (pub) {
    case FILE_PUB_NONE:
    case FILE_PUB_PRE_RENAME: return true;
    case FILE_PUB_RENAME_UNCERTAIN:
    case FILE_PUB_INSTALLED_UNSYNCED:
    case FILE_PUB_VERIFIED:
    case FILE_PUB_CONFLICT: return false;
    }
    return false;
}

static app_save_state settle(app_buffer *b, const app_save_job *j)
{
    if (j->held) {
        b->found = j->found;
        b->needs = j->needs;
        b->save_why = j->needs & APP_CONSENT_REPLACE ? app_why(APP_ORIGIN_FILE, FILE_ERR_CHANGED)
                                                     : app_why(APP_ORIGIN_OS, OS_E_ACCESS);
        return APP_SAVE_HELD;
    }
    b->save_why = app_why(APP_ORIGIN_FILE, j->err);
    b->save_why.native = (int)j->out.oserr;
    if (!file_kept(j->out.pub)) b->saved_id = 0;    /* undo must not take an old text for the file's */
    switch ((file_err)j->err) {
    case FILE_OK:
        b->binding.expectation = j->out.installed;
        b->saved_id = j->content_id;
        b->save_why = app_why(APP_ORIGIN_NONE, 0);
        return APP_SAVE_SAVED;
    case FILE_ERR_DIRSYNC:
        /* Our bytes are in place, but the disk has not confirmed the name. */
        b->binding.expectation = j->out.installed;
        break;
    case FILE_ERR_CHANGED:          /* held */
    case FILE_ERR_IO:
    case FILE_ERR_NOMEM:
    case FILE_ERR_NOTREG:
    case FILE_ERR_BUSY:
    case FILE_ERR_CANCELLED:
    case FILE_ERR_STATE:
    case FILE_ERR_POOL:
    case FILE_ERR_NOSPC:
    case FILE_ERR_NOTSUP:
    case FILE_ERR_CONFLICT:
    case FILE_ERR_SOURCE: break;
    }
    return APP_SAVE_FAILED;
}

void app_save_service(app *a)
{
    app_save_job *j = &a->saving;
    app_buffer *b = j->b;
    if (!b || !work_handle_finished(a->pool, j->handle)) return;
    b->save = settle(b, j);
    b->saves_ended++;
    edit_save_boundary(b->edit, b->save == APP_SAVE_SAVED ? EDIT_SAVE_INSTALLED : EDIT_SAVE_RELEASED);
    piece_snapshot_release(j->text);
    *j = (app_save_job){ 0 };
    if (b->save == APP_SAVE_SAVED) app_send_owner(a, &b->save_call, "SAVED", b->owner);
    else app_send_refused(a, &b->save_call, b->save_why);
    a->moved = true;
}
