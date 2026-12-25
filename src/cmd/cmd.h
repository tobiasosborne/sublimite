/* L4 cmd: which command a key means, and what an editing key does to the
 * text. Pure: no allocation, no state, no I/O. L5 runs the commands. */
#ifndef CMD_CMD_H
#define CMD_CMD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "indent/indent.h"

/* ---- Keys ------------------------------------------------------------- */

/* The values of plat's PLAT_MOD_* and PLAT_UTF8_MAX. cmd may not include
 * plat, so tests/cmd_keys_test.c asserts that they agree. */
enum {
    CMD_MOD_SHIFT = 1u << 0, CMD_MOD_CTRL = 1u << 1, CMD_MOD_ALT = 1u << 2,
    CMD_MOD_SUPER = 1u << 3, CMD_MOD_CAPS = 1u << 4, CMD_MOD_NUM = 1u << 5,
    CMD_MOD_ALTGR = 1u << 6,
    CMD_TEXT_MAX = 8
};

typedef enum cmd_id {
    CMD_NONE, /* nothing here: the key is not a command and carries no text */
    CMD_INSERT, CMD_NEWLINE, CMD_TAB, CMD_UNINDENT,
    CMD_BACKSPACE, CMD_DELETE, CMD_WORD_BACKSPACE, CMD_WORD_DELETE,
    CMD_UNDO, CMD_REDO, CMD_CUT, CMD_COPY, CMD_PASTE, CMD_SELECT_ALL,
    CMD_LEFT, CMD_RIGHT, CMD_UP, CMD_DOWN, CMD_WORD_LEFT, CMD_WORD_RIGHT,
    CMD_LINE_START, CMD_LINE_END, CMD_PAGE_UP, CMD_PAGE_DOWN,
    CMD_DOC_START, CMD_DOC_END,
    CMD_NEW, CMD_OPEN, CMD_SAVE, CMD_SAVE_AS, CMD_CLOSE_TAB, CMD_QUIT,
    CMD_RECENT_NEXT, CMD_RECENT_PREVIOUS, /* one step of a held Ctrl+Tab */
    CMD_RECENT_END,                       /* the Ctrl release that ends the hold */
    CMD_TAB_NUMBER, CMD_TAB_LEFT, CMD_TAB_RIGHT, /* the neighbours in the strip, wrapping */
    CMD_FIND, CMD_FIND_NEXT, CMD_FIND_PREVIOUS,
    CMD_FONT_LARGER, CMD_FONT_SMALLER, CMD_FONT_RESET,
    CMD_ESCAPE
} cmd_id;

#define CMD_TAB_LAST UINT8_MAX

typedef struct cmd {
    cmd_id id;
    bool extend;   /* motions: keep the mark */
    uint8_t arg;   /* CMD_TAB_NUMBER: zero-based index, or CMD_TAB_LAST */
    uint8_t len, text[CMD_TEXT_MAX]; /* CMD_INSERT: 1..CMD_TEXT_MAX bytes */
} cmd;

/* A key press or repeat: the XKB keysym, the modifiers in effect and the
 * UTF-8 text the key would type (len 0 if none). A binding wins over text.
 * Text needs neither Ctrl nor Super, and Alt only together with AltGr. Text
 * that holds a control character, or is longer than CMD_TEXT_MAX, is
 * CMD_NONE. Any keysym, modifier bits and bytes are accepted. */
cmd cmd_key(uint32_t keysym, uint16_t mods, const uint8_t *text, size_t len);
/* A key release: CMD_RECENT_END for either Ctrl key, else CMD_NONE. */
cmd cmd_key_up(uint32_t keysym);

/* ---- Editing keys ------------------------------------------------------ */

/* (G)/(M) Most bytes of the text a block indent reads and writes. The worst
 * text costs 19.6 ns per byte ((M)[AC], indent.h INDENT_BLANK_BYTES) and the
 * UI slice is 0.5 ms (G, same place), so 25,510 bytes fit. This is the
 * largest power of two below that, four times v1's limit. */
#define CMD_EDIT_BYTES 16384u
/* (P) UTF8_GRAPHEME_BUDGET, the bytes one UI step may segment. */
#define CMD_CLUSTER_BYTES 4096u

/* Where an editing key lands. The selection is the range between caret and
 * mark, empty when they are equal. Both are cluster edges at most
 * text->length (A34: the issuer snaps them).
 * line_start is the start of the line that holds the lower of the two: 0, or
 * one past a LF. A caller that does not know it passes that lower end, and
 * gets the answers named "unknown line" below. ASSERTed as in indent.h. */
typedef struct cmd_place {
    const indent_text *text;
    uint64_t caret, mark, line_start;
    indent_style style;
} cmd_place;

typedef struct cmd_scratch {
    uint8_t bytes[CMD_EDIT_BYTES];
} cmd_scratch;

typedef enum cmd_edit_kind {
    CMD_EDIT_NONE,    /* the key changes nothing */
    CMD_EDIT_SPLICE,
    CMD_EDIT_TOO_LONG /* refused, for the status row: more than a bound */
} cmd_edit_kind;

/* Replace [off, off + remove) by bytes[0, length), one undo step, and then
 * set the selection to caret and mark. bytes points into the scratch, the
 * caller's own bytes or constants, so it lives as long as the first two.
 * Unless kind is SPLICE, the splice is empty and the selection is the
 * place's own. */
typedef struct cmd_edit {
    cmd_edit_kind kind;
    uint64_t off, remove;
    const uint8_t *bytes;
    size_t length;
    uint64_t caret, mark;
} cmd_edit;

/* Typed bytes replace the selection. A lone '}' on a blank line also takes
 * back one indent stop (indent_on_close_brace, its bounds and degraded
 * answer). */
cmd_edit cmd_insert(const cmd_place *, const uint8_t *bytes, size_t length);
/* The style's line break and the line's own indentation replace the
 * selection (indent_on_enter, its bounds). Unknown line, or more than
 * INDENT_BLANK_BYTES of indentation: a bare line break. */
cmd_edit cmd_newline(const cmd_place *, cmd_scratch *);
/* Tab. A selection with a LF in it: one level is put before each of its
 * lines. Otherwise the selection is replaced by a tab, or by the spaces up
 * to the next indent stop. A line whose last bytes the selection only
 * touches at its start is not one of its lines.
 * Reads at most CMD_EDIT_BYTES + 1 bytes, and segments at most
 * CMD_CLUSTER_BYTES. A caret farther than that into its line, or an unknown
 * line: a whole level of spaces. TOO_LONG: a selection over CMD_EDIT_BYTES,
 * or several lines whose bytes from line_start, before or after, are over
 * it or whose first line is unknown. */
cmd_edit cmd_tab(const cmd_place *, cmd_scratch *);
/* Shift+Tab: takes up to one level of blanks from the start of each line of
 * the selection, or of the caret's line; a tab ends the level. Reads at most
 * CMD_EDIT_BYTES + INDENT_MAX_WIDTH + 1 bytes. TOO_LONG: an unknown line, or
 * more than CMD_EDIT_BYTES from line_start to the selection's end. */
cmd_edit cmd_unindent(const cmd_place *, cmd_scratch *);
/* The selection, else the cluster before or after the caret. Reads at most
 * CMD_CLUSTER_BYTES. Of a longer cluster they take a part inside the bound
 * that ends or starts at the caret and splits no scalar. In an unbroken row
 * of flags longer than the bound, backspace pairs them from the caret. */
cmd_edit cmd_backspace(const cmd_place *);
cmd_edit cmd_delete(const cmd_place *);
/* Word backspace and word delete: the selection, else the bytes between the
 * caret and walked, the caret that viewport answers to VIEWPORT_WORD_LEFT or
 * VIEWPORT_WORD_RIGHT from here. The word rule is viewport's alone. */
cmd_edit cmd_word_delete(const cmd_place *, uint64_t walked);

#endif
