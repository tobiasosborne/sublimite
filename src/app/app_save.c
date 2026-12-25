#include "app/private.h"

/* An owner that may not write is told so, although the rename would work. A
 * changed file is that first. file_save_write refuses any mode but the one
 * looked at here. */
static bool protects(const app_save_job *j)
{
    file_expectation now;
    os_err native;
    return !(j->consent & APP_CONSENT_PROTECTED) && j->expect.presence == FILE_PRESENT &&
           !(j->expect.stat.perm & 0200u) &&
           file_expectation_observe_path(j->b->binding.path, &now, &native) == FILE_OK &&
           file_expectation_diff(&j->expect, &now) == FILE_CHG_NONE;
}

/* The job. A changed file is looked at once more here, so that the UI knows
 * what a second request would replace. */
static void save_run(work_ctx *w)
{
    app_save_job *j = w->arg;
    j->protect = protects(j);
    if (j->protect) return;
    j->err = file_save_write(j->b->binding.path, j->text, &j->expect, 0, NULL, &j->out);
    os_err native;
    if (j->err == FILE_ERR_CHANGED &&
        file_expectation_observe_path(j->b->binding.path, &j->found, &native) != FILE_OK) {
        j->err = FILE_ERR_IO;
        j->out.oserr = native;
    }
}

app_result app_save_request(app_buffer *b, unsigned consent)
{
    app *a = b->a;
    app_save_job *j = &a->saving;
    if (b->state != BUF_LIVE) return app_refuse_app(APP_ERR_CLOSING);
    if (!b->binding.path[0]) return app_refuse_app(APP_ERR_NOT_BOUND);
    if (j->b) return app_refuse_app(APP_ERR_BUSY);
    edit_boundary at;
    edit_phase phase = edit_read(b->edit, &at);
    *j = (app_save_job){ .b = b, .text = piece_snapshot_retain(at.snapshot),
                         .content_id = at.content_id, .consent = consent,
                         .expect = (consent & APP_CONSENT_REPLACE) && b->found_any
                                       ? b->found : b->binding.expectation };
    j->handle = work_submit(a->pool, (work_job){ .fn = save_run, .arg = j, .cls = WORK_BULK });
    if (!j->handle.epoch) {
        piece_snapshot_release(j->text);
        *j = (app_save_job){ 0 };
        return app_refuse_app(APP_ERR_BUSY);
    }
    /* An edit held by a broken journal keeps its boundary; the text saved is
     * the published one before it, and undo then finds no saved mark. */
    j->bookmarked = phase == EDIT_IDLE;
    if (j->bookmarked) edit_save_boundary(b->edit, EDIT_SAVE_CAPTURED);
    b->save = APP_SAVE_RUNNING;
    b->save_why = app_why(APP_ORIGIN_NONE, 0);
    a->moved = true;
    return app_ok();
}

static app_save_state settle(app_buffer *b, const app_save_job *j)
{
    if (j->protect) {
        b->save_why = app_why(APP_ORIGIN_OS, OS_E_ACCESS);
        return APP_SAVE_PROTECTED;
    }
    b->save_why = app_why(APP_ORIGIN_FILE, j->err);
    b->save_why.native = (int)j->out.oserr;
    switch ((file_err)j->err) {
    case FILE_OK:
        b->binding.expectation = j->out.installed;
        b->saved_id = j->content_id;
        b->found_any = false;
        b->save_why = app_why(APP_ORIGIN_NONE, 0);
        return APP_SAVE_SAVED;
    case FILE_ERR_CHANGED:
        b->found = j->found;
        b->found_any = true;
        return APP_SAVE_CHANGED;
    case FILE_ERR_DIRSYNC:
        /* Our bytes are in place, but the disk has not confirmed the name. */
        b->binding.expectation = j->out.installed;
        break;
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
    if (j->bookmarked)
        edit_save_boundary(b->edit, b->save == APP_SAVE_SAVED ? EDIT_SAVE_INSTALLED : EDIT_SAVE_RELEASED);
    piece_snapshot_release(j->text);
    *j = (app_save_job){ 0 };
    if (b->save == APP_SAVE_SAVED) app_send_owner(a, &b->save_call, "SAVED", b->owner);
    else app_send_refused(a, &b->save_call, b->save_why);
    a->moved = true;
}
