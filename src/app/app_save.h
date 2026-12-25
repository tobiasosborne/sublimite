/* Saving: admission, the controller's callbacks and correlated outcomes
 * (docs/decisions/wave1-app-spec.md, app_save.h). */
#ifndef APP_APP_SAVE_H
#define APP_APP_SAVE_H

#include "app/app.h"
#include "savectl/savectl.h"

typedef enum app_save_action_kind {
    APP_ACTION_KEEP, APP_ACTION_RELOAD, APP_ACTION_RESOLVE
} app_save_action_kind;

/* SAVE passes NULL, SAVE_AS a path. */
app_result app_save_request(app_buffer *b, const char *path);
savectl_err app_save_action(app_buffer *b, app_save_action_kind action);
void app_save_service(app *a);

/* The index's half, called by app_save_request and by the controller
 * through savectl_session with the entry as ctx. */
app_result app_buffers_destination(app_buffer *saver, const char *path, file_target *target,
                                   uint64_t *displaced_key);
savectl_err app_buffers_checkpoint(void *ctx, const journal_target *target,
                                   journal_request **out);
savectl_err app_buffers_fence(void *ctx, uint64_t token, os_identity incoming);
void app_buffers_release_fence(void *ctx, uint64_t token, savectl_settlement settlement);

#endif
