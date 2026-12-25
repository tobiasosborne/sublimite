/* cmd editing keys: fixed cases, the bounds, and generated texts against the
 * flat model of v1's behaviour. */
#include "cmd_model.h"
#include "support/viewport_flat.h"

#include <stdio.h>

static int failures;
#define T(c) do { if (!(c)) { fprintf(stderr, "cmd_edits_test:%d: FAIL %s\n", __LINE__, #c); failures++; } } while (0)

static cmd_scratch scratch;
static const indent_style SP4 = {INDENT_SPACES, INDENT_LF, 4}, TABS = {INDENT_TABS, INDENT_LF, 4},
                          DOS = {INDENT_SPACES, INDENT_CRLF, 4};

typedef enum op { NEWLINE, TAB, UNINDENT, BACKSPACE, DELETE, WORD_BACKSPACE, WORD_DELETE, BRACE, OPS } op;

static uint64_t walk(const uint8_t *b, size_t n, uint64_t caret, viewport_action action)
{
    static viewport_motion *m;
    if (!m) m = malloc(viewport_motion_size());
    viewport_flat f = flat_open(b, n, 0);
    viewport_intent in = {.key = {1, 1, 1}, .serial = 1, .action = action, .selection = {caret, caret, UINT64_MAX}};
    viewport_frame frame;
    T(viewport_plan((viewport_anchor){0}, 80, 30, 10, &frame));
    uint64_t at = flat_motion(m, &f, in, frame, 512).selection.caret;
    flat_close(&f);
    return at;
}

static cmd_edit run(op o, const cmd_place *p, const uint8_t *b, size_t n)
{
    switch (o) {
    case NEWLINE: return cmd_newline(p, &scratch);
    case TAB: return cmd_tab(p, &scratch);
    case UNINDENT: return cmd_unindent(p, &scratch);
    case BACKSPACE: return cmd_backspace(p);
    case DELETE: return cmd_delete(p);
    case WORD_BACKSPACE: return cmd_word_delete(p, walk(b, n, p->caret, VIEWPORT_WORD_LEFT));
    case WORD_DELETE: return cmd_word_delete(p, walk(b, n, p->caret, VIEWPORT_WORD_RIGHT));
    case BRACE: return cmd_insert(p, (const uint8_t *)"}", 1);
    case OPS: break;
    }
    abort();
}

static cmd_place place(const indent_text *t, const uint8_t *b, uint64_t caret, uint64_t mark, indent_style st)
{
    return (cmd_place){t, caret, mark, m_line_start(b, caret < mark ? caret : mark), st};
}

/* Texts with the selection drawn in: '|' the caret, '^' the mark. */
static bool shows(op o, indent_style st, const char *before, const char *after)
{
    uint8_t b[256];
    size_t n = 0;
    uint64_t caret = 0, mark = UINT64_MAX;
    for (const char *p = before; *p; p++)
        if (*p == '|') caret = n;
        else if (*p == '^') mark = n;
        else b[n++] = (uint8_t)*p;
    if (mark == UINT64_MAX) mark = caret;
    mtext m;
    mt_open(&m, b, n, 1);
    cmd_place p = place(&m.text, b, caret, mark, st);
    cmd_edit e = run(o, &p, b, n);
    if (e.kind == CMD_EDIT_NONE && (e.remove || e.length)) return false;
    mstate s = ms_applied(b, n, e);
    char got[2048];
    size_t k = 0;
    for (size_t i = 0; i <= s.length; i++) {
        if (i == s.mark && s.mark != s.caret) got[k++] = '^';
        if (i == s.caret) got[k++] = '|';
        if (i < s.length) got[k++] = (char)s.bytes[i];
    }
    got[k] = 0;
    free(s.bytes);
    if (!strcmp(got, after)) return true;
    fprintf(stderr, "op %d on \"%s\": got \"%s\", want \"%s\"\n", (int)o, before, got, after);
    return false;
}

static void clusters(void)
{
    T(shows(BACKSPACE, SP4, "ab|c", "a|c"));
    T(shows(DELETE, SP4, "a|bc", "a|c"));
    T(shows(BACKSPACE, SP4, "a\r\n|b", "a|b"));
    T(shows(DELETE, SP4, "a|\r\nb", "a|b"));
    T(shows(BACKSPACE, SP4, "a\n|b", "a|b"));
    T(shows(BACKSPACE, SP4, "ae\xcc\x81|b", "a|b"));
    T(shows(DELETE, SP4, "a|e\xcc\x81""b", "a|b"));
#define FLAG "\xf0\x9f\x87\xa6\xf0\x9f\x87\xa6"
#define FAMILY "\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7"
    T(shows(BACKSPACE, SP4, FLAG FLAG "|" FLAG, FLAG "|" FLAG));
    T(shows(DELETE, SP4, FLAG "|" FLAG "x", FLAG "|x"));
    T(shows(BACKSPACE, SP4, "a" FAMILY "|", "a|"));
    T(shows(DELETE, SP4, "|" FAMILY "a", "|a"));
    T(shows(BACKSPACE, SP4, "a\xff|b", "a|b"));
    T(shows(BACKSPACE, SP4, "|ab", "|ab"));
    T(shows(DELETE, SP4, "ab|", "ab|"));
    T(shows(BACKSPACE, SP4, "a|bc^d", "a|d"));
    T(shows(DELETE, SP4, "a^bc|d", "a|d"));
}

static void words(void)
{
    T(shows(WORD_BACKSPACE, SP4, "foo.bar  |x", "foo.|x"));
    T(shows(WORD_BACKSPACE, SP4, "foo.|x", "foo|x"));
    T(shows(WORD_DELETE, SP4, "a|  foo.bar", "a|.bar"));
    T(shows(WORD_BACKSPACE, SP4, "a\r\n|b", "a|b"));
    T(shows(WORD_DELETE, SP4, "a|\r\nb", "a|b"));
    T(shows(WORD_BACKSPACE, SP4, "a^b c|d", "a|d"));
    T(shows(WORD_BACKSPACE, SP4, "|a", "|a"));
}

static void typed(void)
{
    T(shows(NEWLINE, SP4, "  a|b", "  a\n  |b"));
    T(shows(NEWLINE, DOS, "\t a|b\n", "\t a\r\n\t |b\n"));
    T(shows(NEWLINE, SP4, "  |  b", "  \n  |  b"));
    T(shows(NEWLINE, SP4, "  a|b\nc^d", "  a\n  |d"));
    T(shows(BRACE, SP4, "{\n        |", "{\n    }|"));
    T(shows(BRACE, SP4, "{\n     |\n", "{\n    }|\n"));
    T(shows(BRACE, SP4, "    x|", "    x}|"));
    T(shows(BRACE, SP4, "    ^ab|", "}|"));
    static const uint8_t word[] = "word";
    mtext m;
    mt_open(&m, (const uint8_t *)"abcd", 4, 4);
    cmd_place p = {&m.text, 3, 1, 0, SP4};
    cmd_edit e = cmd_insert(&p, word, 4);
    T(e.kind == CMD_EDIT_SPLICE && e.off == 1 && e.remove == 2 && e.bytes == word && e.length == 4);
    T(e.caret == 5 && e.mark == 5);
}

static void tabs_and_blocks(void)
{
    T(shows(TAB, SP4, "|a", "    |a"));
    T(shows(TAB, SP4, "ab|c", "ab  |c"));
    T(shows(TAB, SP4, "abcd|e", "abcd    |e"));
    T(shows(TAB, SP4, "\tab|c", "\tab  |c"));
    T(shows(TAB, SP4, "\xe4\xb8\xad|x", "\xe4\xb8\xad  |x")); /* two cells wide */
    T(shows(TAB, TABS, "ab|c", "ab\t|c"));
    T(shows(TAB, SP4, "a^bc|d", "a   |d"));
    T(shows(TAB, SP4, "a^b\ncd|\ne", "    a^b\n    cd|\ne"));
    T(shows(TAB, TABS, "|a\n^b", "\t|a\n^b"));       /* b's line is only touched */
    T(shows(TAB, TABS, "^a\n\nb|", "\t^a\n\t\n\tb|")); /* v1 indents the empty line too */
    T(shows(TAB, DOS, "^a\r\nb|", "    ^a\r\n    b|"));
    T(shows(UNINDENT, SP4, "      a|", "  a|"));
    T(shows(UNINDENT, SP4, "\t\ta|", "\ta|"));
    T(shows(UNINDENT, SP4, "  \ta|", "a|")); /* the tab ends the level */
    T(shows(UNINDENT, SP4, "  a|", "a|"));
    T(shows(UNINDENT, SP4, "a|", "a|"));
    T(shows(UNINDENT, SP4, "^    a\n  b\nc\n  |   d", "^a\nb\nc\n| d"));
    T(shows(UNINDENT, SP4, "  |    a", "|  a"));
    T(shows(UNINDENT, SP4, "", "|"));
}

/* What each key may read, over one-byte spans. */
static uint64_t bound(op o)
{
    switch (o) {
    case NEWLINE: return 2 * INDENT_BLANK_BYTES + 2; /* the run twice: measured, then copied */
    case BRACE: return 2 * INDENT_BLANK_BYTES + 3;
    case TAB: return CMD_EDIT_BYTES + 1; /* and the byte before line_start */
    case UNINDENT: return CMD_EDIT_BYTES + INDENT_MAX_WIDTH + 1;
    case BACKSPACE: case DELETE: return CMD_CLUSTER_BYTES;
    case WORD_BACKSPACE: case WORD_DELETE: return 0;
    case OPS: break;
    }
    return 0;
}

static cmd_edit at(op o, const uint8_t *b, size_t n, uint64_t caret, uint64_t mark, uint64_t line, indent_style st)
{
    mtext m;
    mt_open(&m, b, n, 1);
    cmd_place p = {&m.text, caret, mark, line, st};
    cmd_edit e = run(o, &p, b, n);
    if (m.handed > bound(o)) fprintf(stderr, "op %d read %zu bytes\n", (int)o, m.handed);
    T(m.handed <= bound(o));
    return e;
}

static void bounds(void)
{
    enum { N = 4 * CMD_EDIT_BYTES };
    static uint8_t b[N];
    /* A line of x far longer than any bound. */
    memset(b, 'x', N);
    T(at(BACKSPACE, b, N, N / 2, N / 2, 0, SP4).remove == 1);
    T(at(DELETE, b, N, N / 2, N / 2, 0, SP4).remove == 1);
    T(at(NEWLINE, b, N, N / 2, N / 2, 0, SP4).length == 1);
    T(at(NEWLINE, b, N, N / 2, N / 2, N / 2, SP4).length == 1);
    T(at(BRACE, b, N, N / 2, N / 2, N / 2, SP4).length == 1);
    T(at(TAB, b, N, N / 2, N / 2, 0, SP4).length == 4);      /* too far to count columns */
    T(at(TAB, b, N, N / 2, N / 2, N / 2, SP4).length == 4);  /* unknown line */
    T(at(TAB, b, N, CMD_CLUSTER_BYTES - 1, CMD_CLUSTER_BYTES - 1, 0, SP4).length == 1);
    T(at(TAB, b, N, CMD_CLUSTER_BYTES + 1, CMD_CLUSTER_BYTES + 1, 0, SP4).length == 4);
    T(at(TAB, b, N, N / 2, N / 2 + 9, 0, SP4).kind == CMD_EDIT_SPLICE);
    T(at(TAB, b, N, 0, CMD_EDIT_BYTES, 0, TABS).remove == CMD_EDIT_BYTES);
    cmd_edit e = at(TAB, b, N, 0, CMD_EDIT_BYTES + 1, 0, SP4);
    T(e.kind == CMD_EDIT_TOO_LONG && !e.remove && !e.length && e.caret == 0 && e.mark == CMD_EDIT_BYTES + 1);
    T(at(UNINDENT, b, N, N / 2, N / 2, 0, SP4).kind == CMD_EDIT_TOO_LONG);
    T(at(UNINDENT, b, N, N / 2, N / 2, N / 2, SP4).kind == CMD_EDIT_TOO_LONG);
    b[N / 2 + 3] = '\n';
    T(at(TAB, b, N, N / 2, N / 2 + 9, 0, SP4).kind == CMD_EDIT_TOO_LONG);
    T(at(TAB, b, N, N / 2, N / 2 + 9, N / 2, SP4).kind == CMD_EDIT_TOO_LONG);

    /* The replacement of a block has the same bound as the block. */
    memset(b, 'x', N);
    b[7] = '\n';
    T(at(TAB, b, N, 0, CMD_EDIT_BYTES - 2, 0, TABS).kind == CMD_EDIT_SPLICE);
    for (size_t i = 0; i < CMD_EDIT_BYTES; i++) b[i] = i % 8 == 7 ? '\n' : 'x';
    T(at(TAB, b, N, 0, CMD_EDIT_BYTES / 9 * 8, 0, TABS).kind == CMD_EDIT_SPLICE);
    T(at(TAB, b, N, 0, CMD_EDIT_BYTES, 0, TABS).kind == CMD_EDIT_TOO_LONG);

    /* Blank runs at and past indent's bound. */
    memset(b, ' ', N);
    T(at(NEWLINE, b, N, INDENT_BLANK_BYTES, INDENT_BLANK_BYTES, 0, DOS).length == INDENT_BLANK_BYTES + 2);
    T(at(NEWLINE, b, N, INDENT_BLANK_BYTES + 1, INDENT_BLANK_BYTES + 1, 0, SP4).length == 1);
    T(at(BRACE, b, N, INDENT_BLANK_BYTES, INDENT_BLANK_BYTES, 0, SP4).remove == 0);

    /* One cluster longer than the bound: a part, whole scalars, never none. */
    b[0] = 'e';
    for (size_t i = 1; i + 1 < N; i += 2) memcpy(b + i, "\xcc\x81", 2);
    T(at(BACKSPACE, b, N - 1, N - 1, N - 1, 0, SP4).remove == CMD_CLUSTER_BYTES);
    T(at(DELETE, b, N - 1, 0, 0, 0, SP4).remove == CMD_CLUSTER_BYTES - 1);
    T(at(BACKSPACE, b, N - 1, 5, 5, 0, SP4).remove == 5);
    b[0] = 'e';
    for (size_t i = 1; i + 3 <= N; i += 3) memcpy(b + i, "\xe2\x83\x90", 3); /* the bound cuts one */
    T(at(BACKSPACE, b, 1 + 3 * 5000, 1 + 3 * 5000, 1 + 3 * 5000, 0, SP4).remove == CMD_CLUSTER_BYTES - 1);
    T(at(DELETE, b, 1 + 3 * 5000, 0, 0, 0, SP4).remove == CMD_CLUSTER_BYTES);

    /* Flags without a break for longer than the bound: still by pairs. */
    for (size_t i = 0; i < N; i += 4) memcpy(b + i, "\xf0\x9f\x87\xa6", 4);
    T(at(BACKSPACE, b, N, N / 2, N / 2, 0, SP4).remove == 8);
    T(at(BACKSPACE, b, N, N / 2 + 8, N / 2 + 8, 0, SP4).remove == 8);
}

static uint64_t seed = 1;
static uint32_t rnd(uint32_t n)
{
    seed = seed * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
    return (uint32_t)(seed >> 33) % n;
}

static mstate wanted(op o, const uint8_t *b, size_t n, uint64_t caret, uint64_t mark, indent_style st)
{
    uint64_t lo = caret < mark ? caret : mark, hi = caret < mark ? mark : caret;
    switch (o) {
    case NEWLINE: return model_newline(b, n, lo, hi, st);
    case TAB: return model_tab(b, n, lo, hi, caret, mark, st);
    case UNINDENT: return model_block(b, n, lo, hi, caret, mark, st, false);
    case BRACE: return model_type(b, n, lo, hi, (const uint8_t *)"}", 1, st);
    case BACKSPACE: if (lo == hi) lo = m_previous_cluster(b, n, lo); break;
    case DELETE: if (lo == hi) hi = m_next_cluster(b, n, hi); break;
    case WORD_BACKSPACE: if (lo == hi) lo = model_word_left(b, n, lo); break;
    case WORD_DELETE: if (lo == hi) hi = model_word_right(b, n, hi); break;
    case OPS: break;
    }
    return ms_replaced(b, n, lo, hi, NULL, 0);
}

static void against_v1(void)
{
    static const char *const part[] = {"a", "b", ".", " ", "  ", "\t", "\n", "\n", "\r\n", "\r", "{", "_",
                                       "\xcc\x81", "\xe4\xb8\xad", "\xf0\x9f\x87\xa6", "\xe2\x80\x8d", "\xff",
                                       "\xf0\x9f\x91\xa9", "\xc2\xa0"};
    size_t kinds[3] = {0};
    for (int round = 0; round < 20000 && !failures; round++) {
        uint8_t b[256];
        size_t n = 0;
        for (uint32_t i = rnd(40); i; i--) {
            const char *p = part[rnd(sizeof part / sizeof *part)];
            memcpy(b + n, p, strlen(p));
            n += strlen(p);
        }
        uint64_t caret = m_edge(b, n, rnd((uint32_t)n + 1)), mark = m_edge(b, n, rnd((uint32_t)n + 1));
        if (rnd(3) == 0) mark = caret;
        indent_style st = {rnd(2) ? INDENT_TABS : INDENT_SPACES, rnd(2) ? INDENT_CRLF : INDENT_LF,
                           (uint8_t)(1 + rnd(INDENT_MAX_WIDTH))};
        mtext m;
        mt_open(&m, b, n, 1 + rnd(5));
        cmd_place p = place(&m.text, b, caret, mark, st);
        op o = (op)rnd(OPS);
        cmd_edit e = run(o, &p, b, n);
        kinds[e.kind]++;
        mstate got = ms_applied(b, n, e), want = wanted(o, b, n, caret, mark, st);
        T(e.kind != CMD_EDIT_TOO_LONG);
        T((e.kind == CMD_EDIT_NONE) == (want.length == n && !memcmp(want.bytes, b, n) && !e.remove && !e.length));
        if (!ms_equal(&got, &want)) {
            fprintf(stderr, "round %d: op %d, caret %d, mark %d, width %d\n", round, (int)o, (int)caret, (int)mark, st.width);
            failures++;
        }
        free(got.bytes);
        free(want.bytes);
    }
    T(kinds[CMD_EDIT_NONE] > 100 && kinds[CMD_EDIT_SPLICE] > 10000);
}

int main(void)
{
    static const struct { const char *name; void (*run)(void); } tests[] = {
        {"clusters", clusters}, {"words", words}, {"typed", typed}, {"tabs_and_blocks", tabs_and_blocks},
        {"bounds", bounds}, {"against_v1", against_v1}};
    int bad = 0;
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        failures = 0;
        tests[i].run();
        if (failures) fprintf(stderr, "cmd_edits_test: %s: %d failed\n", tests[i].name, failures);
        bad += failures != 0;
    }
    if (!bad) printf("cmd_edits_test: %zu tests passed\n", sizeof tests / sizeof *tests);
    return bad != 0;
}
