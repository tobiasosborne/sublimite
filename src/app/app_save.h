/* Saving the active file: one worker job at a time over the published
 * snapshot, and its outcome on the UI thread. The crash-safe transaction
 * (savectl, v2-0fv.31) replaces the job; until then the journal is not told
 * about a save. */
#ifndef APP_APP_SAVE_H
#define APP_APP_SAVE_H

#include "app/app.h"

typedef enum app_save_state {
    APP_SAVE_NONE, APP_SAVE_RUNNING, APP_SAVE_SAVED,
    APP_SAVE_CHANGED,    /* the file is not the one last read or written: the
                          * next request replaces what was found, nothing newer */
    APP_SAVE_FAILED
} app_save_state;

/* OK started the job. REFUSED: no file name, or a save is running. */
app_result app_save_request(app_buffer *b);

#endif
