/* The buffer index: open, order, selection, editing entry points, counts,
 * idle maintenance and removal (docs/decisions/wave1-app-spec.md,
 * app_buffers.h). The stream and, later, a window call the same functions.
 * UI thread only. */
#ifndef APP_APP_BUFFERS_H
#define APP_APP_BUFFERS_H

#include <stdbool.h>

#include "app/app.h"
#include "app/app_conn.h"
#include "edit/edit.h"

/* OPENING owns an acquisition; LIVE owns an editor; CLOSING settles a
 * discard. */
typedef enum app_entry_state {
    BUF_OPENING, BUF_LIVE, BUF_CLOSING
} app_entry_state;

/* (P) journal.h section 3: 1,000 live tabs plus 16 closed-but-kept. */
#define APP_BUFFERS_MAX 1016u

/* OPEN; NEW passes a NULL path. The new entry is selected at once and its
 * registration goes on over the next turns. */
app_result app_buffers_open(app *a, const char *path);
/* An empty text for a file that does not exist yet, after an open that found
 * none: the first save creates it, once its directory exists. REFUSED: the
 * name is taken after all (a link to nowhere), or is none. */
app_result app_buffers_open_absent(app *a, const char *path);
app_result app_buffers_select(app *a, uint64_t owner);
/* CLOSE_DISCARD: the removal is reported once its omission is durable. */
app_result app_buffers_close(app_buffer *b);
void app_buffers_service(app *a);

/* One command on b. OK completed or admitted it: an admitted one goes on over
 * the next turns, and its boundary is published at its end. WAIT asks for a
 * retry; REFUSED left the text as it was. */
app_result app_buffers_type(app_buffer *b, const unsigned char *bytes, size_t n,
                            uint64_t receipt_ns);
app_result app_buffers_delete(app_buffer *b, uint64_t off, uint64_t len, uint64_t receipt_ns);
app_result app_buffers_replace(app_buffer *b, uint64_t off, uint64_t len,
                               const unsigned char *bytes, size_t n);
/* The same with the selection to end on: the answer of a cmd editing key. */
app_result app_buffers_splice(app_buffer *b, const edit_splice *s, edit_selection after);
app_result app_buffers_backspace(app_buffer *b, uint64_t off, uint64_t len, uint64_t receipt_ns);
app_result app_buffers_replay(app_buffer *b, undo_replay_direction direction);
app_result app_buffers_caret(app_buffer *b, uint64_t cursor, uint64_t anchor);

/* The one caret rule (A34): the first cluster edge at or after off, so that
 * what is typed next follows what was typed last. Every caret goes through
 * it before it is stored. Reads at most two budgets of
 * UTF8_GRAPHEME_BUDGET bytes around off; inside a longer cluster it returns
 * a scalar edge. off <= piece_length(v). */
uint64_t app_caret_snap(const piece_view *v, uint64_t off);

#endif
