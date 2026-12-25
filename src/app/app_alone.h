/* One editor for each journal: the lock beside it, and the way in which a
 * second start hands its file to the first (docs/decisions/v2-0fv.34.md,
 * One editor). */
#ifndef APP_APP_ALONE_H
#define APP_APP_ALONE_H

#include "app/app.h"

/* A second start: gives path (NULL: none), made absolute, to the editor that
 * holds the journal. OK: it has taken it. WAIT: nobody answered, or not yet;
 * the lock may be free by now. REFUSED: the path cannot be given. Blocks for
 * at most timeout_ms. */
app_result app_hand_over(const char *journal_path, const char *path, int timeout_ms);

#endif
