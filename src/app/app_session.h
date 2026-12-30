/* The end of the session: a running save ends, every text is released, and
 * the last reply goes out. */
#ifndef APP_APP_SESSION_H
#define APP_APP_SESSION_H

#include "app/app.h"

typedef enum app_session_state {
    SESSION_SERVING,
    SESSION_DRAINING,    /* the window, the save, the texts */
    SESSION_ENDED        /* the last reply is on its way out */
} app_session_state;

void app_session_shutdown(app *a);
void app_session_service(app *a);

#endif
