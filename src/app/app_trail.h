#ifndef APP_TRAIL_H
#define APP_TRAIL_H

#include "edit/edit.h"
#include "viewport/viewport.h"

/* Where a place of an older text is in the present one: a click is made on
 * the text that was on the screen, and edits may come between (v2-dvw). */

/* (P) Edits a held click may have to follow: one for each event the window
 * can hold before it (258), and as many behind the picture it was made on. */
#define APP_TRAIL_CAP 516u

/* An edit, or several as the one that covers them; text is the serial of
 * the text they end in. breaks: a line end was put in, or too much to look
 * for one. */
typedef struct app_trail_edit {
    uint64_t off, old_len, new_len, text;
    bool breaks;
} app_trail_edit;

typedef struct app_trail {
    app_trail_edit edits[APP_TRAIL_CAP];
    unsigned first, count;      /* the oldest; past the capacity the two oldest become one */
    uint64_t length;            /* of the text of the last edit */
} app_trail;

/* What a place is held by when text is put in right there. */
typedef enum app_trail_hold {
    APP_TRAIL_NEXT,             /* the character behind it */
    APP_TRAIL_PREVIOUS,         /* the character before it */
    APP_TRAIL_LINE_END,         /* the end of its line stays that */
    APP_TRAIL_LINE_START
} app_trail_hold;

void app_trail_clear(app_trail *t);
/* after is the text change ends in, and text its serial. */
void app_trail_add(app_trail *t, const edit_change *change, const piece_view *after, uint64_t text);
/* byte of the text with that serial, in the text of the last edit. Exact
 * for a character that is still there, while its text is among the last
 * APP_TRAIL_CAP; the place of one that is gone is where it was. Never past
 * the text's end. */
uint64_t app_trail_follow(const app_trail *t, uint64_t text, uint64_t byte, app_trail_hold hold);

#endif
