#include "cmd/cmd.h"

#include <string.h>

#include "../../vendor/xkbcommon/xkbcommon-keysyms.h"
#include "os/os.h"
#include "utf8/utf8.h"

/* ---- Keys ------------------------------------------------------------- */

enum { S = CMD_MOD_SHIFT, C = CMD_MOD_CTRL, A = CMD_MOD_ALT };

/* Letters stand here in lower case and keypad keys as their plain twins. */
static const struct binding {
    uint32_t keysym;
    uint8_t mods, id;
    bool extend;
    uint8_t arg;
} bindings[] = {
    {XKB_KEY_Return, 0, CMD_NEWLINE, 0, 0}, {XKB_KEY_Return, S, CMD_NEWLINE, 0, 0},
    {XKB_KEY_KP_Enter, 0, CMD_NEWLINE, 0, 0}, {XKB_KEY_KP_Enter, S, CMD_NEWLINE, 0, 0},
    {XKB_KEY_Tab, 0, CMD_TAB, 0, 0}, {XKB_KEY_Tab, S, CMD_UNINDENT, 0, 0},
    {XKB_KEY_BackSpace, 0, CMD_BACKSPACE, 0, 0}, {XKB_KEY_BackSpace, S, CMD_BACKSPACE, 0, 0},
    {XKB_KEY_BackSpace, C, CMD_WORD_BACKSPACE, 0, 0},
    {XKB_KEY_Delete, 0, CMD_DELETE, 0, 0}, {XKB_KEY_Delete, C, CMD_WORD_DELETE, 0, 0},
    {XKB_KEY_z, C, CMD_UNDO, 0, 0}, {XKB_KEY_Undo, 0, CMD_UNDO, 0, 0},
    {XKB_KEY_z, S | C, CMD_REDO, 0, 0}, {XKB_KEY_y, C, CMD_REDO, 0, 0}, {XKB_KEY_Redo, 0, CMD_REDO, 0, 0},
    {XKB_KEY_x, C, CMD_CUT, 0, 0}, {XKB_KEY_Delete, S, CMD_CUT, 0, 0}, {XKB_KEY_XF86Cut, 0, CMD_CUT, 0, 0},
    {XKB_KEY_c, C, CMD_COPY, 0, 0}, {XKB_KEY_Insert, C, CMD_COPY, 0, 0}, {XKB_KEY_XF86Copy, 0, CMD_COPY, 0, 0},
    {XKB_KEY_v, C, CMD_PASTE, 0, 0}, {XKB_KEY_Insert, S, CMD_PASTE, 0, 0}, {XKB_KEY_XF86Paste, 0, CMD_PASTE, 0, 0},
    {XKB_KEY_a, C, CMD_SELECT_ALL, 0, 0},

    {XKB_KEY_Left, 0, CMD_LEFT, 0, 0}, {XKB_KEY_Left, S, CMD_LEFT, 1, 0},
    {XKB_KEY_Right, 0, CMD_RIGHT, 0, 0}, {XKB_KEY_Right, S, CMD_RIGHT, 1, 0},
    {XKB_KEY_Up, 0, CMD_UP, 0, 0}, {XKB_KEY_Up, S, CMD_UP, 1, 0},
    {XKB_KEY_Down, 0, CMD_DOWN, 0, 0}, {XKB_KEY_Down, S, CMD_DOWN, 1, 0},
    {XKB_KEY_Left, C, CMD_WORD_LEFT, 0, 0}, {XKB_KEY_Left, S | C, CMD_WORD_LEFT, 1, 0},
    {XKB_KEY_Right, C, CMD_WORD_RIGHT, 0, 0}, {XKB_KEY_Right, S | C, CMD_WORD_RIGHT, 1, 0},
    {XKB_KEY_Home, 0, CMD_LINE_START, 0, 0}, {XKB_KEY_Home, S, CMD_LINE_START, 1, 0},
    {XKB_KEY_End, 0, CMD_LINE_END, 0, 0}, {XKB_KEY_End, S, CMD_LINE_END, 1, 0},
    {XKB_KEY_Prior, 0, CMD_PAGE_UP, 0, 0}, {XKB_KEY_Prior, S, CMD_PAGE_UP, 1, 0},
    {XKB_KEY_Next, 0, CMD_PAGE_DOWN, 0, 0}, {XKB_KEY_Next, S, CMD_PAGE_DOWN, 1, 0},
    {XKB_KEY_Home, C, CMD_DOC_START, 0, 0}, {XKB_KEY_Home, S | C, CMD_DOC_START, 1, 0},
    {XKB_KEY_End, C, CMD_DOC_END, 0, 0}, {XKB_KEY_End, S | C, CMD_DOC_END, 1, 0},

    {XKB_KEY_n, C, CMD_NEW, 0, 0}, {XKB_KEY_o, C, CMD_OPEN, 0, 0}, {XKB_KEY_XF86Open, 0, CMD_OPEN, 0, 0},
    {XKB_KEY_s, C, CMD_SAVE, 0, 0}, {XKB_KEY_XF86Save, 0, CMD_SAVE, 0, 0}, {XKB_KEY_s, S | C, CMD_SAVE_AS, 0, 0},
    {XKB_KEY_w, C, CMD_CLOSE_TAB, 0, 0}, {XKB_KEY_F4, C, CMD_CLOSE_TAB, 0, 0},
    {XKB_KEY_XF86Close, 0, CMD_CLOSE_TAB, 0, 0}, {XKB_KEY_q, C, CMD_QUIT, 0, 0},
    {XKB_KEY_Tab, C, CMD_RECENT_NEXT, 0, 0}, {XKB_KEY_Tab, S | C, CMD_RECENT_PREVIOUS, 0, 0},
    {XKB_KEY_Prior, C, CMD_TAB_LEFT, 0, 0}, {XKB_KEY_Next, C, CMD_TAB_RIGHT, 0, 0},
    {XKB_KEY_1, A, CMD_TAB_NUMBER, 0, 0}, {XKB_KEY_2, A, CMD_TAB_NUMBER, 0, 1},
    {XKB_KEY_3, A, CMD_TAB_NUMBER, 0, 2}, {XKB_KEY_4, A, CMD_TAB_NUMBER, 0, 3},
    {XKB_KEY_5, A, CMD_TAB_NUMBER, 0, 4}, {XKB_KEY_6, A, CMD_TAB_NUMBER, 0, 5},
    {XKB_KEY_7, A, CMD_TAB_NUMBER, 0, 6}, {XKB_KEY_8, A, CMD_TAB_NUMBER, 0, 7},
    {XKB_KEY_9, A, CMD_TAB_NUMBER, 0, CMD_TAB_LAST},

    {XKB_KEY_f, C, CMD_FIND, 0, 0}, {XKB_KEY_Find, 0, CMD_FIND, 0, 0},
    {XKB_KEY_F3, 0, CMD_FIND_NEXT, 0, 0}, {XKB_KEY_F3, S, CMD_FIND_PREVIOUS, 0, 0},
    {XKB_KEY_plus, C, CMD_FONT_LARGER, 0, 0}, {XKB_KEY_plus, S | C, CMD_FONT_LARGER, 0, 0},
    {XKB_KEY_equal, C, CMD_FONT_LARGER, 0, 0}, {XKB_KEY_minus, C, CMD_FONT_SMALLER, 0, 0},
    {XKB_KEY_0, C, CMD_FONT_RESET, 0, 0},
    {XKB_KEY_Escape, 0, CMD_ESCAPE, 0, 0},
};

static uint32_t plain_keysym(uint32_t sym)
{
    if (sym >= XKB_KEY_A && sym <= XKB_KEY_Z) return sym + (XKB_KEY_a - XKB_KEY_A);
    switch (sym) {
    case XKB_KEY_KP_Home: return XKB_KEY_Home;
    case XKB_KEY_KP_Left: return XKB_KEY_Left;
    case XKB_KEY_KP_Up: return XKB_KEY_Up;
    case XKB_KEY_KP_Right: return XKB_KEY_Right;
    case XKB_KEY_KP_Down: return XKB_KEY_Down;
    case XKB_KEY_KP_Prior: return XKB_KEY_Prior;
    case XKB_KEY_KP_Next: return XKB_KEY_Next;
    case XKB_KEY_KP_End: return XKB_KEY_End;
    case XKB_KEY_KP_Insert: return XKB_KEY_Insert;
    case XKB_KEY_KP_Delete: return XKB_KEY_Delete;
    default: return sym;
    }
}

/* No C0, DEL or C1 (U+0080..U+009F is C2 80..9F). */
static bool printable(const uint8_t *text, size_t len)
{
    for (size_t i = 0; i < len; i++)
        if (text[i] < 0x20 || text[i] == 0x7f || (text[i] == 0xc2 && i + 1 < len && text[i + 1] < 0xa0)) return false;
    return true;
}

cmd cmd_key(uint32_t keysym, uint16_t mods, const uint8_t *text, size_t len)
{
    cmd out = {.id = CMD_NONE};
    uint32_t sym = plain_keysym(keysym);
    unsigned held = mods & ~(unsigned)(CMD_MOD_CAPS | CMD_MOD_NUM);
    if (sym == XKB_KEY_ISO_Left_Tab) { /* X's keysym for Shift+Tab */
        sym = XKB_KEY_Tab;
        held |= S;
    }
    for (size_t i = 0; i < sizeof bindings / sizeof *bindings; i++)
        if (bindings[i].keysym == sym && bindings[i].mods == held) {
            out.id = (cmd_id)bindings[i].id;
            out.extend = bindings[i].extend;
            out.arg = bindings[i].arg;
            return out;
        }
    bool shortcut = (held & (C | CMD_MOD_SUPER)) || (held & (A | CMD_MOD_ALTGR)) == A;
    if (shortcut || !len || len > CMD_TEXT_MAX || !printable(text, len)) return out;
    out.id = CMD_INSERT;
    out.len = (uint8_t)len;
    memcpy(out.text, text, len);
    return out;
}

cmd cmd_key_up(uint32_t keysym)
{
    bool ctrl = keysym == XKB_KEY_Control_L || keysym == XKB_KEY_Control_R;
    return (cmd){.id = ctrl ? CMD_RECENT_END : CMD_NONE};
}

/* ---- Editing keys ------------------------------------------------------ */

_Static_assert(CMD_CLUSTER_BYTES == UTF8_GRAPHEME_BUDGET, "one UI step of segmentation");
_Static_assert(CMD_EDIT_BYTES >= INDENT_BLANK_BYTES + 2, "Enter's break and run fit the scratch");

typedef struct range { uint64_t lo, hi; } range;

static range selection(const cmd_place *p)
{
    range s = p->caret < p->mark ? (range){p->caret, p->mark} : (range){p->mark, p->caret};
    ASSERT(p->line_start <= s.lo && s.hi <= p->text->length);
    ASSERT(p->style.width >= 1 && p->style.width <= INDENT_MAX_WIDTH);
    return s;
}

static cmd_edit unchanged(const cmd_place *p, cmd_edit_kind kind)
{
    return (cmd_edit){.kind = kind, .off = p->caret, .caret = p->caret, .mark = p->mark};
}

/* Replaces [lo, hi) and puts the caret behind the new bytes. */
static cmd_edit splice(const cmd_place *p, uint64_t lo, uint64_t hi, const uint8_t *bytes, size_t length)
{
    if (lo == hi && !length) return unchanged(p, CMD_EDIT_NONE);
    return (cmd_edit){CMD_EDIT_SPLICE, lo, hi - lo, bytes, length, lo + length, lo + length};
}

/* Copies [lo, hi) of the text, which has those bytes, and returns their count. */
static size_t copy(const indent_text *t, uint64_t lo, uint64_t hi, uint8_t *out)
{
    size_t want = (size_t)(hi - lo), n = 0;
    if (want) t->seek(t->iter, lo);
    while (n < want) {
        const uint8_t *bytes;
        size_t k = t->next(t->iter, &bytes);
        ASSERT(k);
        if (k > want - n) k = want - n;
        memcpy(out + n, bytes, k);
        n += k;
    }
    return n;
}

static bool line_known(const cmd_place *p)
{
    uint8_t before = '\n';
    if (p->line_start) copy(p->text, p->line_start - 1, p->line_start, &before);
    return before == '\n';
}

cmd_edit cmd_insert(const cmd_place *p, const uint8_t *bytes, size_t length)
{
    range s = selection(p);
    if (length == 1 && *bytes == '}') s.lo = indent_on_close_brace(p->text, p->line_start, s.lo, s.hi, p->style.width);
    return splice(p, s.lo, s.hi, bytes, length);
}

cmd_edit cmd_newline(const cmd_place *p, cmd_scratch *out)
{
    range s = selection(p);
    size_t n = 0;
    if (p->style.eol == INDENT_CRLF) out->bytes[n++] = '\r';
    out->bytes[n++] = '\n';
    indent_range run = indent_on_enter(p->text, p->line_start, s.lo);
    n += copy(p->text, run.lo, run.hi, out->bytes + n);
    return splice(p, s.lo, s.hi, out->bytes, n);
}

/* Adds or takes one level at the start of each line of the selection. text
 * holds n bytes from line_start on: up to the selection's end, and past it
 * one level or to the end of the text. */
static cmd_edit shift_lines(const cmd_place *p, range s, const uint8_t *text, size_t n, bool deeper, cmd_scratch *out)
{
    size_t width = p->style.width, end = (size_t)(s.hi - p->line_start), at = 0, length = 0, taken = 0;
    size_t added = !deeper ? 0 : p->style.kind == INDENT_TABS ? 1 : width;
    cmd_edit e = {.kind = CMD_EDIT_SPLICE, .off = p->line_start, .bytes = out->bytes, .caret = p->caret, .mark = p->mark};
    for (;;) {
        size_t line = at;
        uint64_t start = p->line_start + length;
        if (!deeper) /* a tab ends the level */
            for (size_t column = 0; column < width && at < n && (text[at] == ' ' || text[at] == '\t'); at++)
                column = text[at] == '\t' ? width : column + 1;
        size_t removed = at - line;
        taken += removed;
        const uint64_t from[2] = {p->caret, p->mark};
        uint64_t *const to[2] = {&e.caret, &e.mark};
        for (int i = 0; i < 2; i++)
            if (from[i] >= p->line_start + line) {
                uint64_t column = from[i] - p->line_start - line;
                *to[i] = start + added + (column > removed ? column - removed : 0);
            }
        const uint8_t *lf = at < end ? memchr(text + at, '\n', end - at) : NULL;
        size_t next = lf ? (size_t)(lf - text) + 1 : end;
        bool last = next >= end;
        size_t body = last ? 0 : next - at; /* the last line's text stays where it is */
        if (added + body > sizeof out->bytes - length) return unchanged(p, CMD_EDIT_TOO_LONG);
        memset(out->bytes + length, p->style.kind == INDENT_TABS ? '\t' : ' ', added);
        memcpy(out->bytes + length + added, text + at, body);
        length += added + body;
        at += body;
        if (last) break;
    }
    if (!added && !taken) return unchanged(p, CMD_EDIT_NONE);
    e.remove = at;
    e.length = length;
    return e;
}

/* Columns past the last indent stop. text ends at the caret. */
static size_t column(const uint8_t *text, size_t n, size_t width)
{
    size_t at = n, cells = 0;
    while (at && text[at - 1] != '\t') at--; /* a tab ends on a stop */
    while (at < n) {
        utf8_cseg c;
        size_t used;
        int w;
        utf8_cseg_init(&c);
        (void)utf8_cluster_step(&c, text + at, n - at, n - at, 1, &used, &w);
        cells += (size_t)w;
        at += used;
    }
    return cells % width;
}

cmd_edit cmd_tab(const cmd_place *p, cmd_scratch *out)
{
    range s = selection(p);
    if (s.hi - s.lo > CMD_EDIT_BYTES) return unchanged(p, CMD_EDIT_TOO_LONG);
    uint8_t text[CMD_EDIT_BYTES];
    bool whole = line_known(p) && s.hi - p->line_start <= CMD_EDIT_BYTES;
    uint64_t from = whole ? p->line_start : s.lo;
    size_t n = copy(p->text, from, s.hi, text), before = (size_t)(s.lo - from);
    if (n > before && memchr(text + before, '\n', n - before))
        return whole ? shift_lines(p, s, text, n, true, out) : unchanged(p, CMD_EDIT_TOO_LONG);
    size_t add = 1;
    if (p->style.kind == INDENT_SPACES)
        add = p->style.width - (whole && before <= CMD_CLUSTER_BYTES ? column(text, before, p->style.width) : 0);
    memset(out->bytes, p->style.kind == INDENT_TABS ? '\t' : ' ', add);
    return splice(p, s.lo, s.hi, out->bytes, add);
}

cmd_edit cmd_unindent(const cmd_place *p, cmd_scratch *out)
{
    range s = selection(p);
    if (s.hi - p->line_start > CMD_EDIT_BYTES || !line_known(p)) return unchanged(p, CMD_EDIT_TOO_LONG);
    uint8_t text[CMD_EDIT_BYTES + INDENT_MAX_WIDTH];
    uint64_t rest = p->text->length - s.hi, more = rest < p->style.width ? rest : p->style.width;
    size_t n = copy(p->text, p->line_start, s.hi + more, text);
    return shift_lines(p, s, text, n, false, out);
}

cmd_edit cmd_backspace(const cmd_place *p)
{
    range s = selection(p);
    if (s.lo != s.hi) return splice(p, s.lo, s.hi, NULL, 0);
    uint8_t text[CMD_CLUSTER_BYTES];
    uint64_t from = s.lo > sizeof text ? s.lo - sizeof text : 0;
    size_t n = copy(p->text, from, s.lo, text), skip = 0;
    while (from && skip < 3 && (text[skip] & 0xc0) == 0x80) skip++; /* the rest of a cut scalar */
    return splice(p, from + skip + utf8_grapheme_prev(text + skip, n - skip), s.hi, NULL, 0);
}

cmd_edit cmd_delete(const cmd_place *p)
{
    range s = selection(p);
    if (s.lo != s.hi) return splice(p, s.lo, s.hi, NULL, 0);
    uint8_t text[CMD_CLUSTER_BYTES];
    uint64_t rest = p->text->length - s.lo;
    size_t n = copy(p->text, s.lo, s.lo + (rest < sizeof text ? rest : sizeof text), text), used;
    utf8_gseg g;
    utf8_gseg_init(&g);
    (void)utf8_grapheme_step(&g, text, n, sizeof text, n == rest, &used);
    return splice(p, s.lo, s.lo + used, NULL, 0);
}

cmd_edit cmd_word_delete(const cmd_place *p, uint64_t walked)
{
    range s = selection(p);
    ASSERT(walked <= p->text->length);
    if (s.lo == s.hi) s = walked < s.lo ? (range){walked, s.hi} : (range){s.lo, walked};
    return splice(p, s.lo, s.hi, NULL, 0);
}
