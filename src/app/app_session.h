/* The session: its journal, membership and view records, the idle
 * barrier and shutdown
 * (docs/decisions/wave1-app-spec.md, app_session.h). */
#ifndef APP_APP_SESSION_H
#define APP_APP_SESSION_H

#include <stdbool.h>
#include <stddef.h>

#include "app/app.h"
#include "journal/journal.h"

typedef enum app_session_state {
    SESSION_RECOVERING,         /* the journal is read; opens and commands wait */
    SESSION_SERVING, SESSION_DRAINING
} app_session_state;

/* Recovers the journal of that name, which stays there from run to run. */
app_result app_session_start(app *a, const char *journal_path);
/* The file that recovery reads right now; false: none to name. */
bool app_session_checking(const app *a, journal_checking *out);
/* How many images recovery has set aside, and the path of the first; NULL.
 * Every start tells it again until app_session_told. */
const char *app_session_damaged(const app *a, size_t *count);
void app_session_told(app *a);
/* Ends the session. Unsaved texts and drafts stay in the journal for the
 * next start; without any the journal is removed. */
void app_session_shutdown(app *a);
/* The user's word that every open text can go. Drafts stay, and so does what
 * is still on its way from the journal: nobody has seen it. */
void app_session_discard(app *a);
void app_session_service(app *a);

#endif
