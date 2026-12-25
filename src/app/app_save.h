/* Saving the active file: one worker job at a time over the published
 * snapshot, and its outcome on the UI thread. The crash-safe transaction
 * (savectl, v2-0fv.31) replaces the job; until then the journal is not told
 * about a save. */
#ifndef APP_APP_SAVE_H
#define APP_APP_SAVE_H

#include "app/app.h"

typedef enum app_save_state {
    APP_SAVE_NONE, APP_SAVE_RUNNING, APP_SAVE_SAVED,
    APP_SAVE_CHANGED,    /* the file is not the one last read or written: a
                          * request may replace what was found, nothing newer */
    APP_SAVE_PROTECTED,  /* the file it would replace has no write permission */
    APP_SAVE_FAILED
} app_save_state;

/* What the caller was asked and has agreed to; one does not stand for the
 * other. */
typedef enum app_consent {
    APP_CONSENT_NONE = 0,
    APP_CONSENT_REPLACE = 1,    /* what the last save found, and nothing newer */
    APP_CONSENT_PROTECTED = 2   /* a file without write permission; it keeps its mode */
} app_consent;

/* OK started the job. REFUSED: no file name, or a save is running. consent
 * is a set of app_consent; without REPLACE the file must still be the one
 * last read or written. */
app_result app_save_request(app_buffer *b, unsigned consent);

#endif
