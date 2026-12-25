/* The application owner and its turn (docs/decisions/wave1-app-spec.md,
 * app_loop.h). One UI thread makes every call. */
#ifndef APP_APP_LOOP_H
#define APP_APP_LOOP_H

#include <stdbool.h>

#include "app/app.h"

typedef enum app_step_disposition {
    APP_STEP_MORE, APP_STEP_DONE,
    APP_STEP_ABANDONED,   /* a clean end that leaves the journal's writer: exit, no destroy */
    APP_STEP_FAILED
} app_step_disposition;
typedef struct app_step_result {
    app_step_disposition step;
    app_diagnosis why;        /* FAILED only */
} app_step_result;

/* Takes command_fd on every result. */
app_result app_create(app **out, int command_fd, const char *journal_path);
app_step_result app_step(app *a);
bool app_work_pending(const app *a);
uint64_t app_next_deadline_ns(const app *a);
/* After DONE. A FAILED owner is a crash disposition: the process exits and
 * leaves the image to recovery. */
void app_destroy(app *a);

/* The app's own wait set, to nest in main's outer one: readable while the
 * stream, the pool or a watch has something for the next turn. */
int app_wait_fd(const app *a);

/* The headless program: serves fd until QUIT, disconnect or failure and
 * returns the process's exit code. */
int app_headless(int fd, const char *journal_path);
/* sublimite-v2 --headless-fd FD */
int app_main(int argc, char **argv);

#endif
