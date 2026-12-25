/* Saving the active file: one worker job at a time over the published
 * snapshot, and its outcome on the UI thread. The crash-safe transaction
 * (savectl, v2-0fv.31) replaces the job; until then the journal is not told
 * about a save. */
#ifndef APP_APP_SAVE_H
#define APP_APP_SAVE_H

#include "app/app.h"

typedef enum app_save_state {
    APP_SAVE_NONE, APP_SAVE_RUNNING, APP_SAVE_SAVED,
    APP_SAVE_HELD,       /* nothing written: the buffer's needs says what a
                          * request has to agree to first */
    APP_SAVE_FAILED
} app_save_state;

/* What stands in the way of a save, and what a request agrees to; one does
 * not stand for the other. */
typedef enum app_consent {
    APP_CONSENT_NONE = 0,
    APP_CONSENT_REPLACE = 1,    /* the file is not the one last read or written: replace
                                 * the version the last save found, and no newer one */
    APP_CONSENT_PROTECTED = 2   /* a file without write permission; it keeps its mode */
} app_consent;

/* OK started the job. REFUSED: no file name, or a save is running. consent
 * is a set of app_consent; REPLACE counts only after a save that ended HELD.
 * One look at the file gives every fact, so a request that agrees to all of
 * needs is held again only by a file that has changed since. */
app_result app_save_request(app_buffer *b, unsigned consent);

#endif
