/* The session: this run's journal, membership and view records, the idle
 * barrier and shutdown
 * (docs/decisions/wave1-app-spec.md, app_session.h). */
#ifndef APP_APP_SESSION_H
#define APP_APP_SESSION_H

#include "app/app.h"

typedef enum app_session_state {
    SESSION_SERVING, SESSION_DRAINING
} app_session_state;

app_result app_session_start(app *a, const char *journal_path);
void app_session_shutdown(app *a);
void app_session_service(app *a);

#endif
