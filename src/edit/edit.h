#ifndef EDIT_EDIT_H
#define EDIT_EDIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "undo/undo.h"

/* One text that can be edited: a piece tree, its undo history, the selection
 * with its mark, and two bookmarks, the text last saved and the text of a save
 * under way.
 *
 * A command is done when its call returns. EDIT_OK: the new text, selection
 * and history are there to read. Any other result: text, history and
 * selection are as they were, and the same command may be tried again.
 *
 * All offsets and lengths are bytes. One thread, the one that created the
 * buffer, makes every call. The caller keeps the arguments valid: pointers
 * that are not NULL, enum values that exist, input that is not the buffer's
 * own storage. Arrays and bytes are read during the call only. */
typedef struct edit_buffer edit_buffer;

typedef enum edit_result {
    EDIT_OK,
    EDIT_NOMEM,    /* the system refused memory */
    EDIT_RANGE,    /* an offset, a selection or the new length is out of range */
    EDIT_CONFLICT  /* the mapped file changed under the text */
} edit_result;

typedef struct edit_selection {
    uint64_t cursor, anchor;
} edit_selection;

typedef enum edit_mark_kind { EDIT_MARK_ABSENT, EDIT_MARK_SET } edit_mark_kind;

typedef struct edit_selection_state {
    edit_selection active, mark;
    edit_mark_kind mark_kind;
} edit_selection_state;

/* The state between two commands. revision counts the commands that changed
 * the text, undo and redo included, from 0. content_id names the text: 1 at the start,
 * a fresh number after each change, but undo and redo that arrive at a
 * bookmarked text bring back its number. So the text is as last saved if its
 * number is the one it had then. Equal bytes alone do not make equal numbers. */
typedef struct edit_boundary {
    piece_snapshot *snapshot;      /* borrowed: retain it to keep it past the next call */
    edit_selection_state selection;
    uint64_t content_id, revision;
} edit_boundary;

/* One range that covers all a command changed: [off, off + old_len) of the
 * text before is [off, off + new_len) after. Some of it may be unchanged. */
typedef struct edit_change {
    uint64_t off, old_len, new_len;
    uint64_t revision;             /* after the command; 0: the text did not change */
} edit_change;

typedef struct edit_splice {
    uint64_t off, remove;
    const uint8_t *bytes;          /* may be NULL if length is 0 */
    size_t length;
} edit_splice;

typedef enum edit_kind { EDIT_TYPE, EDIT_DELETE_FORWARD, EDIT_BACKSPACE } edit_kind;

/* Takes over tree, which nobody has logged, with an empty history and the
 * caret at 0. The text counts as saved. A mapped tree needs validate, which
 * tells whether the file still is the one mapped; it gets a NULL ctx. On
 * NOMEM *out is NULL and tree stays the caller's. */
edit_result edit_create(edit_buffer **out, piece_tree *tree, size_t history_cap_bytes,
                        piece_validate_fn validate);
/* Closes the tree too. No save may be under way. */
void edit_destroy(edit_buffer *b);

edit_boundary edit_read(const edit_buffer *b);

/* Moves the selection and sets or drops the mark. */
edit_result edit_select(edit_buffer *b, edit_selection_state selection);

/* One splice, the caret behind what it inserts. Ordinary keys that follow
 * each other become one undo step: same kind, nothing selected, each at the
 * place where the last one ended, received (receipt_ns, monotonic) at most
 * 300 ms (G, v1 UNDO_BURST_NS) after it. Anything else between them, a save
 * or a moved selection included, ends the step.
 * On EDIT_OK *change describes the change, else it is all zero. */
edit_result edit_replace(edit_buffer *b, edit_kind kind, edit_splice splice,
                         uint64_t receipt_ns, edit_change *change);

/* The splices in order as one undo step, then the selection `after`. Each
 * offset is one in the text that the splices before it have made. The mark
 * moves along with the text. No splice at all sets just the selection. */
edit_result edit_apply_plan(edit_buffer *b, const edit_splice *splices, size_t count,
                            edit_selection after, edit_change *change);

/* Undoes or redoes one step and restores its selection. With nothing to undo
 * or redo it does nothing: EDIT_OK, *change all zero. */
edit_result edit_replay(edit_buffer *b, undo_replay_direction direction, edit_change *change);

/* CAPTURED: a save of the present text begins; one at a time. INSTALLED: that
 * text is now the saved one. RELEASED: that save came to nothing. */
typedef enum edit_save_event {
    EDIT_SAVE_CAPTURED, EDIT_SAVE_INSTALLED, EDIT_SAVE_RELEASED
} edit_save_event;
void edit_save_boundary(edit_buffer *b, edit_save_event event);

/* One slice of the work left behind by commands, for idle time: at most that
 * many reclaim steps, visits to resolve line counts, and retired undo
 * records, then the reserves are filled up. Resolved counts show in a new
 * snapshot of the same revision. *more: another slice has work to do; pass
 * budgets above 0 if you loop on it. NOMEM: some part was refused memory, the
 * rest is done; it does not set *more by itself. */
edit_result edit_maintain(edit_buffer *b, size_t reclaim_steps, size_t resolve_visits,
                          size_t undo_records, bool *more);
#endif
