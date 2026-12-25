#include "cmd/cmd.h"

#include <string.h>

#include "os/os.h"
#include "utf8/utf8.h"

/* ---- Keys ------------------------------------------------------------- */

enum { S = CMD_MOD_SHIFT, C = CMD_MOD_CTRL, A = CMD_MOD_ALT };

/* The XKB keysyms in use, by their XKB names; ASCII keys are their characters.
 * src/ may not reach into vendor/, so tests/cmd_keys_test.c (every_key) checks
 * each one against xkbcommon's header. */
enum {
    K_ISO_Left_Tab = 0xfe20, K_BackSpace = 0xff08, K_Tab = 0xff09, K_Return = 0xff0d, K_Escape = 0xff1b,
    K_Home = 0xff50, K_Left = 0xff51, K_Up = 0xff52, K_Right = 0xff53, K_Down = 0xff54, K_Prior = 0xff55,
    K_Next = 0xff56, K_End = 0xff57, K_Insert = 0xff63, K_Undo = 0xff65, K_Redo = 0xff66, K_Find = 0xff68,
    K_KP_Enter = 0xff8d, K_KP_Home = 0xff95, K_KP_Left = 0xff96, K_KP_Up = 0xff97, K_KP_Right = 0xff98,
    K_KP_Down = 0xff99, K_KP_Prior = 0xff9a, K_KP_Next = 0xff9b, K_KP_End = 0xff9c, K_KP_Insert = 0xff9e,
    K_KP_Delete = 0xff9f, K_F3 = 0xffc0, K_F4 = 0xffc1, K_Control_L = 0xffe3, K_Control_R = 0xffe4,
    K_Delete = 0xffff, K_XF86Close = 0x1008ff56, K_XF86Copy = 0x1008ff57, K_XF86Cut = 0x1008ff58,
    K_XF86Open = 0x1008ff6b, K_XF86Paste = 0x1008ff6d, K_XF86Save = 0x1008ff77,
};

/* Letters stand here in lower case and keypad keys as their plain twins. */
static const struct binding {
    uint32_t keysym;
    uint8_t mods, id;
    bool extend;
    uint8_t arg;
} bindings[] = {
    {K_Return, 0, CMD_NEWLINE, 0, 0}, {K_Return, S, CMD_NEWLINE, 0, 0},
    {K_KP_Enter, 0, CMD_NEWLINE, 0, 0}, {K_KP_Enter, S, CMD_NEWLINE, 0, 0},
    {K_Tab, 0, CMD_TAB, 0, 0}, {K_Tab, S, CMD_UNINDENT, 0, 0},
    {K_BackSpace, 0, CMD_BACKSPACE, 0, 0}, {K_BackSpace, S, CMD_BACKSPACE, 0, 0},
    {K_BackSpace, C, CMD_WORD_BACKSPACE, 0, 0},
    {K_Delete, 0, CMD_DELETE, 0, 0}, {K_Delete, C, CMD_WORD_DELETE, 0, 0},
    {'z', C, CMD_UNDO, 0, 0}, {K_Undo, 0, CMD_UNDO, 0, 0},
    {'z', S | C, CMD_REDO, 0, 0}, {'y', C, CMD_REDO, 0, 0}, {K_Redo, 0, CMD_REDO, 0, 0},
    {'x', C, CMD_CUT, 0, 0}, {K_Delete, S, CMD_CUT, 0, 0}, {K_XF86Cut, 0, CMD_CUT, 0, 0},
    {'c', C, CMD_COPY, 0, 0}, {K_Insert, C, CMD_COPY, 0, 0}, {K_XF86Copy, 0, CMD_COPY, 0, 0},
    {'v', C, CMD_PASTE, 0, 0}, {K_Insert, S, CMD_PASTE, 0, 0}, {K_XF86Paste, 0, CMD_PASTE, 0, 0},
    {'a', C, CMD_SELECT_ALL, 0, 0},

    {K_Left, 0, CMD_LEFT, 0, 0}, {K_Left, S, CMD_LEFT, 1, 0},
    {K_Right, 0, CMD_RIGHT, 0, 0}, {K_Right, S, CMD_RIGHT, 1, 0},
    {K_Up, 0, CMD_UP, 0, 0}, {K_Up, S, CMD_UP, 1, 0},
    {K_Down, 0, CMD_DOWN, 0, 0}, {K_Down, S, CMD_DOWN, 1, 0},
    {K_Left, C, CMD_WORD_LEFT, 0, 0}, {K_Left, S | C, CMD_WORD_LEFT, 1, 0},
    {K_Right, C, CMD_WORD_RIGHT, 0, 0}, {K_Right, S | C, CMD_WORD_RIGHT, 1, 0},
    {K_Home, 0, CMD_LINE_START, 0, 0}, {K_Home, S, CMD_LINE_START, 1, 0},
    {K_End, 0, CMD_LINE_END, 0, 0}, {K_End, S, CMD_LINE_END, 1, 0},
    {K_Prior, 0, CMD_PAGE_UP, 0, 0}, {K_Prior, S, CMD_PAGE_UP, 1, 0},
    {K_Next, 0, CMD_PAGE_DOWN, 0, 0}, {K_Next, S, CMD_PAGE_DOWN, 1, 0},
    {K_Home, C, CMD_DOC_START, 0, 0}, {K_Home, S | C, CMD_DOC_START, 1, 0},
    {K_End, C, CMD_DOC_END, 0, 0}, {K_End, S | C, CMD_DOC_END, 1, 0},

    {'n', C, CMD_NEW, 0, 0}, {'o', C, CMD_OPEN, 0, 0}, {K_XF86Open, 0, CMD_OPEN, 0, 0},
    {'s', C, CMD_SAVE, 0, 0}, {K_XF86Save, 0, CMD_SAVE, 0, 0}, {'s', S | C, CMD_SAVE_AS, 0, 0},
    {'w', C, CMD_CLOSE_TAB, 0, 0}, {K_F4, C, CMD_CLOSE_TAB, 0, 0},
    {K_XF86Close, 0, CMD_CLOSE_TAB, 0, 0}, {'q', C, CMD_QUIT, 0, 0},
    {K_Tab, C, CMD_RECENT_NEXT, 0, 0}, {K_Tab, S | C, CMD_RECENT_PREVIOUS, 0, 0},
    {K_Prior, C, CMD_TAB_LEFT, 0, 0}, {K_Next, C, CMD_TAB_RIGHT, 0, 0},
    {'1', A, CMD_TAB_NUMBER, 0, 0}, {'2', A, CMD_TAB_NUMBER, 0, 1},
    {'3', A, CMD_TAB_NUMBER, 0, 2}, {'4', A, CMD_TAB_NUMBER, 0, 3},
    {'5', A, CMD_TAB_NUMBER, 0, 4}, {'6', A, CMD_TAB_NUMBER, 0, 5},
    {'7', A, CMD_TAB_NUMBER, 0, 6}, {'8', A, CMD_TAB_NUMBER, 0, 7},
    {'9', A, CMD_TAB_NUMBER, 0, CMD_TAB_LAST},

    {'f', C, CMD_FIND, 0, 0}, {K_Find, 0, CMD_FIND, 0, 0},
    {K_F3, 0, CMD_FIND_NEXT, 0, 0}, {K_F3, S, CMD_FIND_PREVIOUS, 0, 0},
    {'+', C, CMD_FONT_LARGER, 0, 0}, {'+', S | C, CMD_FONT_LARGER, 0, 0},
    {'=', C, CMD_FONT_LARGER, 0, 0}, {'-', C, CMD_FONT_SMALLER, 0, 0},
    {'0', C, CMD_FONT_RESET, 0, 0},
    {K_Escape, 0, CMD_ESCAPE, 0, 0},
};

static uint32_t plain_keysym(uint32_t sym)
{
    if (sym >= 'A' && sym <= 'Z') return sym + ('a' - 'A');
    switch (sym) {
    case K_KP_Home: return K_Home;
    case K_KP_Left: return K_Left;
    case K_KP_Up: return K_Up;
    case K_KP_Right: return K_Right;
    case K_KP_Down: return K_Down;
    case K_KP_Prior: return K_Prior;
    case K_KP_Next: return K_Next;
    case K_KP_End: return K_End;
    case K_KP_Insert: return K_Insert;
    case K_KP_Delete: return K_Delete;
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
    if (sym == K_ISO_Left_Tab) { /* X's keysym for Shift+Tab */
        sym = K_Tab;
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
    bool ctrl = keysym == K_Control_L || keysym == K_Control_R;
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
    size_t n = copy(p->text, from, s.lo, text); /* the rest of a cut scalar is invalid bytes, each a break */
    return splice(p, from + utf8_grapheme_prev(text, n), s.hi, NULL, 0);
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
    (void)utf8_grapheme_step(&g, text, n, sizeof text, 1, &used); /* a scalar cut by the bound is not used */
    return splice(p, s.lo, s.lo + used, NULL, 0);
}

cmd_edit cmd_word_delete(const cmd_place *p, uint64_t walked)
{
    range s = selection(p);
    ASSERT(walked <= p->text->length);
    if (s.lo == s.hi) s = walked < s.lo ? (range){walked, s.hi} : (range){s.lo, walked};
    return splice(p, s.lo, s.hi, NULL, 0);
}
