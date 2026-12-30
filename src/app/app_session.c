#include "app/private.h"

void app_session_shutdown(app *a)
{
    if (a->session != SESSION_SERVING) return;
    a->session = SESSION_DRAINING;
    app_buffers_abandon_opens(a, app_why(APP_ORIGIN_APP, APP_ERR_CLOSING));
    a->moved = true;
}

static void drain(app *a)
{
    if (a->window) {
        if (!app_window_shut(a->window)) return;
        a->window = NULL;
        a->moved = true;
    }
    if (a->saving.b) return;
    for (app_buffer *b = a->first, *next; b; b = next) {
        next = b->next;
        (void)app_buffer_release(b);
    }
    if (a->first || a->retiring) return;
    app_reply r;
    app_reply_begin(&r, a->quit.id, "CLOSED_SESSION");
    app_send(a, &a->quit, &r);
    a->session = SESSION_ENDED;
    a->moved = true;
}

void app_session_service(app *a)
{
    switch (a->session) {
    case SESSION_SERVING: return;
    case SESSION_DRAINING: drain(a); return;
    case SESSION_ENDED:
        (void)app_conn_flush(&a->conn);
        if (app_conn_drained(&a->conn)) a->end.step = APP_STEP_DONE;
        return;
    }
}
