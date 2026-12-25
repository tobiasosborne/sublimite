/* cmd keys: the table against v1's, over every keysym X and XF86 use and
 * every modifier set, then the rules for text. */
#include "cmd/cmd.h"

#include <stdio.h>
#include <string.h>

#include <xkbcommon/xkbcommon-keysyms.h> /* the system header, as tests/contract/xdriver.c: fixtures have no vendor/ */

/* The signed values (docs/decisions/wave2-plat-spec.md), and plat's own once
 * the tree has them. */
_Static_assert(CMD_MOD_SHIFT == 1 && CMD_MOD_CTRL == 2 && CMD_MOD_ALT == 4 && CMD_MOD_SUPER == 8 &&
               CMD_MOD_CAPS == 16 && CMD_MOD_NUM == 32 && CMD_MOD_ALTGR == 64 && CMD_TEXT_MAX == 8,
               "cmd's modifiers are the signed plat values");
#if __has_include("plat/plat.h")
#include "plat/plat.h"
_Static_assert((int)CMD_MOD_SHIFT == (int)PLAT_MOD_SHIFT && (int)CMD_MOD_CTRL == (int)PLAT_MOD_CTRL &&
               (int)CMD_MOD_ALT == (int)PLAT_MOD_ALT && (int)CMD_MOD_SUPER == (int)PLAT_MOD_SUPER &&
               (int)CMD_MOD_CAPS == (int)PLAT_MOD_CAPS && (int)CMD_MOD_NUM == (int)PLAT_MOD_NUM &&
               (int)CMD_MOD_ALTGR == (int)PLAT_MOD_ALTGR && (int)CMD_TEXT_MAX == (int)PLAT_UTF8_MAX,
               "cmd's modifiers are plat's");
#endif

enum { S = CMD_MOD_SHIFT, C = CMD_MOD_CTRL, A = CMD_MOD_ALT, U = 1, E = 2 };
typedef struct v1_row {
    uint16_t mods;
    uint32_t keysym;
    const char *action;
    int value, flags, prefix;
} v1_row;
#include "cmd_v1_keys.h"
enum { V1_ROWS = sizeof v1_keys / sizeof *v1_keys };

static int failures;
#define T(c) do { if (!(c)) { fprintf(stderr, "cmd_keys_test:%d: FAIL %s\n", __LINE__, #c); failures++; } } while (0)

/* Kept: the v2 command of a v1 action. */
static const struct { const char *action; cmd_id id; } kept[] = {
    {"BACKSPACE", CMD_BACKSPACE}, {"DELETE", CMD_DELETE},
    {"WORD_BACKSPACE", CMD_WORD_BACKSPACE}, {"WORD_DELETE", CMD_WORD_DELETE},
    {"UNDO", CMD_UNDO}, {"REDO", CMD_REDO},
    {"REDO_OR_REPEAT", CMD_REDO}, /* the repeat half is left out */
    {"CUT", CMD_CUT}, {"COPY", CMD_COPY}, {"PASTE", CMD_PASTE}, {"SELECT_ALL", CMD_SELECT_ALL},
    {"LEFT", CMD_LEFT}, {"RIGHT", CMD_RIGHT}, {"UP", CMD_UP}, {"DOWN", CMD_DOWN},
    {"WORD_LEFT", CMD_WORD_LEFT}, {"WORD_RIGHT", CMD_WORD_RIGHT},
    {"HOME", CMD_LINE_START}, {"END", CMD_LINE_END}, {"PAGE_UP", CMD_PAGE_UP}, {"PAGE_DOWN", CMD_PAGE_DOWN},
    {"DOC_HOME", CMD_DOC_START}, {"DOC_END", CMD_DOC_END},
    {"NEW_FILE", CMD_NEW}, {"OPEN_FILE", CMD_OPEN}, {"SAVE", CMD_SAVE}, {"SAVE_AS", CMD_SAVE_AS},
    {"CLOSE", CMD_CLOSE_TAB}, {"CLOSE_FILE", CMD_CLOSE_TAB}, {"EXIT", CMD_QUIT},
    {"NEXT_VIEW_STACK", CMD_RECENT_NEXT}, {"PREVIOUS_VIEW_STACK", CMD_RECENT_PREVIOUS},
    {"SELECT_TAB", CMD_TAB_NUMBER}, {"SELECT_LAST_TAB", CMD_TAB_NUMBER},
    {"PREVIOUS_VIEW", CMD_TAB_LEFT}, {"NEXT_VIEW", CMD_TAB_RIGHT},
    {"FIND", CMD_FIND}, {"FIND_NEXT", CMD_FIND_NEXT}, {"FIND_PREVIOUS", CMD_FIND_PREVIOUS},
    {"CANCEL", CMD_ESCAPE},
};
/* Left out on purpose. Rows that v1 itself does not execute (U) and rows
 * behind a prefix need no entry: the trial has neither. */
static const struct { const char *action, *why; } left_out[] = {
    {"CHORD", "Ctrl+K and Ctrl+J: no chords in the trial"},
    {"SCROLL_LINES", "scrolling without the caret is not in the trial's list"},
    {"INDENT", "Ctrl+]: Tab over lines does it"},
    {"SUBWORD_LEFT", "not in the trial's list"}, {"SUBWORD_RIGHT", "not in the trial's list"},
    {"SELECT_LINE", "not in the trial's list"},
    {"TOGGLE_OVERWRITE", "no overwrite mode in the trial"},
    {"SOFT_UNDO", "undo of the selection alone needs its own history"},
    {"SOFT_REDO", "undo of the selection alone needs its own history"},
    {"REOPEN_FILE", "closed tabs are not kept in the trial"},
    {"ADD_NEXT_OCCURRENCE", "one caret only"},
    {"DELETE_TO_BOL", "line command"}, {"DELETE_TO_EOL", "line command"},
    {"DELETE_LINE", "line command"}, {"DUPLICATE_LINE", "line command"},
    {"INSERT_LINE_AFTER", "line command"}, {"INSERT_LINE_BEFORE", "line command"},
    {"JOIN_LINES", "line command"}, {"MOVE_LINE_UP", "line command"}, {"MOVE_LINE_DOWN", "line command"},
    {"SORT_LINES", "line command"}, {"TOGGLE_COMMENT", "line command"}, {"TRANSPOSE", "line command"},
    {"GOTO_BRACKET", "bracket command"}, {"SELECT_BRACKETS", "bracket command"},
    {"GOTO_LINE", "no prompt but the file prompts"}, {"COMMAND_PALETTE", "no palette"},
    {"FIND_UNDER", "find extra"}, {"FIND_UNDER_PREVIOUS", "find extra"},
    {"SLURP_FIND", "find extra"}, {"SLURP_REPLACE", "find extra"},
    {"REPLACE", "find extra"}, {"REPLACE_NEXT", "find extra"},
    {"TOGGLE_CASE_SENSITIVE", "find extra"}, {"TOGGLE_REGEX", "find extra"}, {"TOGGLE_WHOLE_WORD", "find extra"},
    {"FIND_IN_FILES", "find in files"}, {"NEXT_RESULT", "find in files"}, {"PREVIOUS_RESULT", "find in files"},
};
/* v1 rows left out although their action is kept, by keysym. */
static bool row_left_out(const v1_row *r)
{
    return r->mods == C && r->keysym == XKB_KEY_bracketleft; /* the twin of Ctrl+] */
}

static bool same(cmd a, cmd b)
{
    return a.id == b.id && a.extend == b.extend && a.arg == b.arg && a.len == b.len &&
           !memcmp(a.text, b.text, sizeof a.text);
}

/* What v2 shall do for a v1 row, CMD_NONE if it is left out. */
static cmd wanted(const v1_row *r, bool *explained)
{
    *explained = r->prefix != 0 || (r->flags & U) || row_left_out(r);
    if (*explained)
        return (cmd){.id = CMD_NONE};
    cmd w = {.extend = (r->flags & E) != 0};
    bool in = true;
    if (!strcmp(r->action, "INSERT"))
        w.id = r->value == '\t' ? CMD_TAB : CMD_NEWLINE;
    else if (!strcmp(r->action, "UNINDENT"))
        w.id = CMD_UNINDENT;
    else if (!strcmp(r->action, "FONT_SIZE"))
        w.id = r->value > 0 ? CMD_FONT_LARGER : r->value < 0 ? CMD_FONT_SMALLER : CMD_FONT_RESET;
    else {
        in = false;
        for (size_t i = 0; i < sizeof kept / sizeof *kept; i++)
            if (!strcmp(kept[i].action, r->action)) {
                w.id = kept[i].id;
                in = true;
            }
    }
    if (w.id == CMD_TAB_NUMBER)
        w.arg = strcmp(r->action, "SELECT_TAB") ? CMD_TAB_LAST : (uint8_t)r->value;
    size_t reasons = 0;
    for (size_t i = 0; i < sizeof left_out / sizeof *left_out; i++)
        reasons += !strcmp(left_out[i].action, r->action);
    *explained = in ? reasons == 0 : reasons == 1;
    return in ? w : (cmd){.id = CMD_NONE};
}

static void every_v1_row(void)
{
    for (size_t i = 0; i < V1_ROWS; i++) {
        const v1_row *r = &v1_keys[i];
        bool explained;
        cmd w = wanted(r, &explained);
        if (!explained)
            fprintf(stderr, "no decision for v1's %s\n", r->action);
        T(explained);
        if (!r->prefix && !same(cmd_key(r->keysym, r->mods, NULL, 0), w)) {
            fprintf(stderr, "%s: mods %u keysym %#x\n", r->action, r->mods, r->keysym);
            failures++;
        }
    }
    /* No entry for an action that v1 does not have. */
    for (size_t i = 0; i < sizeof kept / sizeof *kept + sizeof left_out / sizeof *left_out; i++) {
        size_t k = sizeof kept / sizeof *kept, rows = 0;
        const char *name = i < k ? kept[i].action : left_out[i - k].action;
        for (size_t j = 0; j < V1_ROWS; j++)
            rows += !strcmp(v1_keys[j].action, name);
        T(rows > 0);
    }
}

/* v1's canonical() at the pin: keypad, ISO_Left_Tab, capitals, and US
 * punctuation with Shift undone on shortcuts. */
static uint32_t v1_canonical(uint32_t sym, uint16_t *mods)
{
    static const struct { uint32_t from, to; } nav[] = {
        {XKB_KEY_KP_Home, XKB_KEY_Home}, {XKB_KEY_KP_Left, XKB_KEY_Left}, {XKB_KEY_KP_Up, XKB_KEY_Up},
        {XKB_KEY_KP_Right, XKB_KEY_Right}, {XKB_KEY_KP_Down, XKB_KEY_Down}, {XKB_KEY_KP_Prior, XKB_KEY_Prior},
        {XKB_KEY_KP_Next, XKB_KEY_Next}, {XKB_KEY_KP_End, XKB_KEY_End}, {XKB_KEY_KP_Insert, XKB_KEY_Insert},
        {XKB_KEY_KP_Delete, XKB_KEY_Delete},
    };
    static const char shifted[] = "!@#$%^&*()_+{}|:\"<>?~", plain[] = "1234567890-=[]\\;',./`";
    if (sym >= 'A' && sym <= 'Z')
        sym += 'a' - 'A';
    if (sym == XKB_KEY_ISO_Left_Tab) {
        sym = XKB_KEY_Tab;
        *mods |= S;
    }
    for (size_t i = 0; i < sizeof nav / sizeof *nav; i++)
        if (sym == nav[i].from)
            sym = nav[i].to;
    if (*mods == (S | C) && sym == '+') {
        *mods = C;
        return sym;
    }
    const char *at = sym && sym < 128 ? strchr(shifted, (int)sym) : NULL;
    if ((*mods & S) && (*mods & ~S) && at)
        sym = (uint8_t)plain[at - shifted];
    return sym;
}

/* Every keysym X and XF86 use, with every set of the four shortcut
 * modifiers: a command exactly where v1 has a kept row, else nothing. */
static void every_key(void)
{
    static const uint32_t range[][2] = {{0, 0xffff}, {0x1008fe00, 0x1008ffff}};
    for (size_t k = 0; k < 2; k++)
        for (uint32_t sym = range[k][0]; sym <= range[k][1]; sym++)
            for (uint16_t mods = 0; mods < 16; mods++) {
                uint16_t m = mods;
                uint32_t s = v1_canonical(sym, &m);
                cmd w = {.id = CMD_NONE};
                bool explained;
                for (size_t i = 0; i < V1_ROWS; i++)
                    if (!v1_keys[i].prefix && v1_keys[i].keysym == s && v1_keys[i].mods == m)
                        w = wanted(&v1_keys[i], &explained);
                if (!same(cmd_key(sym, mods, NULL, 0), w)) {
                    fprintf(stderr, "keysym %#x mods %u\n", sym, mods);
                    failures++;
                    return;
                }
            }
}

static cmd key(uint32_t sym, uint16_t mods, const char *text)
{
    return cmd_key(sym, mods, (const uint8_t *)text, strlen(text));
}
static bool types(cmd c, const char *text)
{
    cmd w = {.id = CMD_INSERT, .len = (uint8_t)strlen(text)};
    memcpy(w.text, text, w.len);
    return same(c, w);
}
static bool is(cmd c, cmd_id id) { return same(c, (cmd){.id = id}); }

static void shift_and_caps(void)
{
    T(types(key('a', 0, "a"), "a"));
    T(types(key('A', S, "A"), "A"));
    T(types(key('A', CMD_MOD_CAPS, "A"), "A"));
    T(types(key('a', S | CMD_MOD_CAPS, "a"), "a"));
    T(is(key('S', C | CMD_MOD_CAPS, ""), CMD_SAVE));
    T(is(key('S', C | S, ""), CMD_SAVE_AS));
    T(is(key('s', C | S | CMD_MOD_CAPS, ""), CMD_SAVE_AS));
    T(is(key('Z', C | CMD_MOD_CAPS | CMD_MOD_NUM, ""), CMD_UNDO));
    T(is(key('Z', C | S, ""), CMD_REDO));
}

static void keypad(void)
{
    T(types(key(XKB_KEY_KP_5, CMD_MOD_NUM, "5"), "5"));
    T(types(key(XKB_KEY_KP_Add, 0, "+"), "+"));
    T(types(key(XKB_KEY_KP_Decimal, CMD_MOD_NUM, ","), ","));
    T(is(key(XKB_KEY_KP_Enter, CMD_MOD_NUM, "\r"), CMD_NEWLINE));
    T(is(key(XKB_KEY_KP_Home, 0, ""), CMD_LINE_START));
    T(is(key(XKB_KEY_KP_Delete, 0, ""), CMD_DELETE));
    T(is(key(XKB_KEY_KP_Begin, 0, ""), CMD_NONE));
    cmd extended = key(XKB_KEY_KP_Left, S | C, "");
    T(extended.id == CMD_WORD_LEFT && extended.extend);
}

static void altgr_is_text(void)
{
    enum { G = CMD_MOD_ALTGR };
    T(types(key('@', G, "@"), "@"));
    T(types(key('{', G | A, "{"), "{")); /* a layout that also reports Alt */
    T(types(key(XKB_KEY_EuroSign, G | S, "\xe2\x82\xac"), "\xe2\x82\xac"));
    T(is(key('q', C | A, "q"), CMD_NONE)); /* Ctrl+Alt is not AltGr */
    T(is(key('s', C | G, ""), CMD_NONE));  /* and AltGr is no shortcut */
    T(is(key('1', A | G, ""), CMD_NONE));
}

static void shift_tab(void)
{
    T(is(key(XKB_KEY_ISO_Left_Tab, S, ""), CMD_UNINDENT));
    T(is(key(XKB_KEY_Tab, S, "\t"), CMD_UNINDENT));
    T(is(key(XKB_KEY_Tab, 0, "\t"), CMD_TAB));
    T(is(key(XKB_KEY_ISO_Left_Tab, S | C, ""), CMD_RECENT_PREVIOUS));
    T(is(key(XKB_KEY_Tab, C, ""), CMD_RECENT_NEXT));
}

static void unbound_keys(void)
{
    static const uint16_t locks[] = {0, CMD_MOD_CAPS, CMD_MOD_NUM, S, CMD_MOD_ALTGR};
    for (size_t i = 0; i < sizeof locks / sizeof *locks; i++)
        for (int c = 0; c < 0xa0; c++) {
            if (c == 0x20)
                c = 0x7f;
            char t[3] = {(char)c};
            if (c >= 0x80) {
                t[0] = (char)0xc2;
                t[1] = (char)c;
            }
            T(is(cmd_key(XKB_KEY_F5, locks[i], (const uint8_t *)t, c < 0x80 ? 1 : 2), CMD_NONE));
        }
    T(is(key('g', C, "\a"), CMD_NONE));
    T(is(key('g', C, "g"), CMD_NONE));
    T(is(key('g', CMD_MOD_SUPER, "g"), CMD_NONE));
    T(is(key('g', A, "g"), CMD_NONE));
    T(is(key('x', 0, "a\tb"), CMD_NONE)); /* one control character spoils it */
    T(types(key(XKB_KEY_nobreakspace, 0, "\xc2\xa0"), "\xc2\xa0"));
    T(types(key('x', 0, "12345678"), "12345678"));
    T(is(key('x', 0, "123456789"), CMD_NONE));
    T(is(key(XKB_KEY_Control_L, C, ""), CMD_NONE));
    T(is(key(XKB_KEY_Shift_L, S, ""), CMD_NONE));
    T(is(cmd_key(UINT32_MAX, UINT16_MAX, NULL, 0), CMD_NONE));
}

static void releases(void)
{
    T(is(cmd_key_up(XKB_KEY_Control_L), CMD_RECENT_END));
    T(is(cmd_key_up(XKB_KEY_Control_R), CMD_RECENT_END));
    T(is(cmd_key_up(XKB_KEY_Tab), CMD_NONE));
    T(is(cmd_key_up(XKB_KEY_Shift_L), CMD_NONE));
    T(is(cmd_key_up('s'), CMD_NONE));
}

int main(void)
{
    void (*const tests[])(void) = {every_v1_row, every_key, shift_and_caps, keypad, altgr_is_text, shift_tab,
                                   unbound_keys, releases};
    const char *names[] = {"every_v1_row", "every_key", "shift_and_caps", "keypad", "altgr_is_text", "shift_tab",
                           "unbound_keys", "releases"};
    int bad = 0;
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        failures = 0;
        tests[i]();
        if (failures)
            fprintf(stderr, "cmd_keys_test: %s: %d failed\n", names[i], failures);
        bad += failures != 0;
    }
    if (!bad)
        printf("cmd_keys_test: %zu tests, %d v1 rows passed\n", sizeof tests / sizeof *tests, V1_ROWS);
    return bad != 0;
}
