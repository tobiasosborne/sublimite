#include "app/private.h"

app_diagnosis app_save_why(const savectl_failure *f)
{
    app_diagnosis why = { .native = f->native_error };
    switch (f->origin) {
    case SAVECTL_CONTROLLER:
        why.origin = APP_ORIGIN_SAVECTL;
        why.code = (int)f->error;
        break;
    case SAVECTL_FILE:
        why.origin = APP_ORIGIN_FILE;
        why.code = f->service_error;
        break;
    case SAVECTL_JOURNAL:
        why.origin = APP_ORIGIN_JOURNAL;
        why.code = f->service_error;
        break;
    }
    return why;
}

app_result app_save_command(app_buffer *b, const char *path, app_call *call)
{
    (void)b; (void)path; (void)call;
    return app_refuse_app(APP_ERR_NOT_BOUND);
}
savectl_err app_save_action(app_buffer *b, app_save_action_kind action)
{
    (void)b; (void)action;
    return SAVECTL_BUSY;
}
bool app_save_runnable(const app *a) { (void)a; return false; }
bool app_claim_blocks(const app_buffer *b, const char *path, const file_expectation *is)
{
    (void)b; (void)path; (void)is;
    return false;
}
bool app_claims_held(const app *a) { (void)a; return false; }
bool app_save_settled(const app_buffer *b) { (void)b; return true; }
bool app_save_needs_retry(const app *a, app_diagnosis *why) { (void)a; (void)why; return false; }
void app_save_service(app *a) { (void)a; }
savectl_err app_buffers_checkpoint(void *ctx, const journal_target *t, journal_request **out)
{
    (void)ctx; (void)t; (void)out;
    return SAVECTL_BUSY;
}
savectl_err app_buffers_fence(void *ctx, uint64_t token, os_identity incoming)
{
    (void)ctx; (void)token; (void)incoming;
    return SAVECTL_BUSY;
}
void app_buffers_release_fence(void *ctx, uint64_t token, savectl_settlement s)
{
    (void)ctx; (void)token; (void)s;
}
