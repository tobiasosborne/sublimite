/* The flat reference for cmd's editing keys, shared by tests/cmd_edits_test.c
 * and fuzz/cmd_edits_fuzz.c. It works on the whole text in one array, with
 * v1's rules (src/view/view.c, src/view/edits.c and src/indent/indent.c at
 * the oracle pin 6fec2e8) and no bound, and returns the whole text after the
 * key. The splice that cmd answers is applied to the text and compared with
 * it. Nothing is shared with src/cmd/cmd.c but the grapheme rule of utf8.
 *
 * Differences from v1 that the brief or the indent bead decided: the line
 * break is the file's, not the line's; Tab follows the file's style and
 * indents a selection of several lines (v1 always inserted a tab). */
#ifndef TESTS_CMD_MODEL_H
#define TESTS_CMD_MODEL_H

#include "cmd/cmd.h"
#include "utf8/utf8.h"

#include <stdlib.h>
#include <string.h>

/* ---- a metered text ---- */
typedef struct mtext {
    indent_text text;
    const uint8_t *bytes;
    size_t stride;   /* span length */
    uint64_t pos;
    size_t handed;   /* bytes in the spans handed out */
} mtext;

static void mt_seek(void *it, uint64_t off) { ((mtext *)it)->pos = off; }
static size_t mt_next(void *it, const uint8_t **p)
{
    mtext *m = it;
    uint64_t left = m->text.length - m->pos;
    size_t n = left < m->stride ? (size_t)left : m->stride;
    *p = m->bytes + m->pos;
    m->pos += n;
    m->handed += n;
    return n;
}
static void mt_open(mtext *m, const uint8_t *bytes, size_t length, size_t stride)
{
    *m = (mtext){.text = {mt_seek, mt_next, m, length}, .bytes = bytes, .stride = stride};
}

/* ---- the text and selection after a key ---- */
typedef struct mstate {
    uint8_t *bytes;
    size_t length;
    uint64_t caret, mark;
} mstate;

static void ms_put(mstate *s, const uint8_t *p, size_t n)
{
    if (n) memcpy(s->bytes + s->length, p, n);
    s->length += n;
}
/* Room for every answer: each byte could start a line that gains a level. */
static mstate ms_new(size_t length, size_t extra)
{
    mstate s = {.bytes = malloc(length * (INDENT_MAX_WIDTH + 1) + extra + INDENT_MAX_WIDTH + 2)};
    if (!s.bytes) abort();
    return s;
}
static mstate ms_replaced(const uint8_t *b, size_t n, uint64_t lo, uint64_t hi, const uint8_t *p, size_t k)
{
    mstate s = ms_new(n, k);
    ms_put(&s, b, (size_t)lo);
    ms_put(&s, p, k);
    s.caret = s.mark = s.length;
    ms_put(&s, b + hi, n - (size_t)hi);
    return s;
}
static mstate ms_applied(const uint8_t *b, size_t n, cmd_edit e)
{
    mstate s = ms_replaced(b, n, e.off, e.off + e.remove, e.bytes, e.length);
    s.caret = e.caret;
    s.mark = e.mark;
    return s;
}
static bool ms_equal(const mstate *a, const mstate *b)
{
    return a->length == b->length && a->caret == b->caret && a->mark == b->mark &&
           !memcmp(a->bytes, b->bytes, a->length);
}

static uint64_t m_line_start(const uint8_t *b, uint64_t at)
{
    while (at && b[at - 1] != '\n') at--;
    return at;
}
static uint64_t m_next_cluster(const uint8_t *b, size_t n, uint64_t at)
{
    utf8_gseg g;
    size_t used;
    utf8_gseg_init(&g);
    return at == n ? n : ((void)utf8_grapheme_step(&g, b + at, n - at, n - at, 1, &used), at + used);
}
/* The start of the cluster that ends at or holds the byte before at. */
static uint64_t m_previous_cluster(const uint8_t *b, size_t n, uint64_t at)
{
    uint64_t start = 0;
    for (uint64_t next; at && (next = m_next_cluster(b, n, start)) < at;) start = next;
    return start;
}
/* The cluster edge at or before at. */
static uint64_t m_edge(const uint8_t *b, size_t n, uint64_t at)
{
    uint64_t start = 0;
    for (uint64_t next; start < at && (next = m_next_cluster(b, n, start)) <= at;) start = next;
    return start;
}
static size_t m_blanks(const uint8_t *b, uint64_t from, uint64_t to)
{
    size_t n = 0;
    while (from + n < to && (b[from + n] == ' ' || b[from + n] == '\t')) n++;
    return n;
}

static mstate model_newline(const uint8_t *b, size_t n, uint64_t lo, uint64_t hi, indent_style st)
{
    uint64_t ls = m_line_start(b, lo);
    size_t run = m_blanks(b, ls, lo), eol = st.eol == INDENT_CRLF ? 2 : 1;
    if (run > INDENT_BLANK_BYTES) run = 0; /* the bound's answer */
    uint8_t *p = malloc(run + 2);
    if (!p) abort();
    memcpy(p, eol == 2 ? "\r\n" : "\n", eol);
    memcpy(p + eol, b + ls, run);
    mstate s = ms_replaced(b, n, lo, hi, p, run + eol);
    free(p);
    return s;
}

/* v1 view_indent and view_unindent over the lines that [lo, hi) touches. */
static mstate model_block(const uint8_t *b, size_t n, uint64_t lo, uint64_t hi, uint64_t caret, uint64_t mark,
                          indent_style st, bool indent)
{
    mstate s = ms_new(n, 0);
    uint64_t at = m_line_start(b, lo), ends[2] = {caret, mark}, out[2] = {caret, mark};
    ms_put(&s, b, (size_t)at);
    for (bool first = true; first || (at < hi && at && b[at - 1] == '\n'); first = false) {
        uint64_t line = at, start = s.length;
        size_t removed = 0, added = 0;
        if (indent) {
            added = st.kind == INDENT_TABS ? 1 : st.width;
            memset(s.bytes + s.length, st.kind == INDENT_TABS ? '\t' : ' ', added);
            s.length += added;
        } else {
            size_t blanks = m_blanks(b, at, n);
            for (size_t col = 0; removed < blanks && col < st.width; removed++)
                col = b[at + removed] == '\t' ? st.width : col + 1;
        }
        for (int i = 0; i < 2; i++)
            if (ends[i] >= line) {
                uint64_t col = ends[i] - line;
                out[i] = start + (col > removed ? col - removed : 0) + added;
            }
        at += removed;
        uint64_t body = at;
        while (at < n && b[at++] != '\n') {}
        ms_put(&s, b + body, (size_t)(at - body));
        if (at == n) break;
    }
    ms_put(&s, b + at, n - (size_t)at);
    s.caret = out[0];
    s.mark = out[1];
    return s;
}

static mstate model_tab(const uint8_t *b, size_t n, uint64_t lo, uint64_t hi, uint64_t caret, uint64_t mark,
                        indent_style st)
{
    for (uint64_t i = lo; i < hi; i++)
        if (b[i] == '\n') return model_block(b, n, lo, hi, caret, mark, st, true);
    if (st.kind == INDENT_TABS) return ms_replaced(b, n, lo, hi, (const uint8_t *)"\t", 1);
    uint64_t col = 0;
    for (uint64_t at = m_line_start(b, lo); at < lo;) {
        utf8_cseg c = {0};
        size_t used;
        int width;
        (void)utf8_cluster_step(&c, b + at, (size_t)(lo - at), (size_t)(lo - at), 1, &used, &width);
        col = b[at] == '\t' ? 0 : (col + (uint64_t)width) % st.width;
        at += used;
    }
    return ms_replaced(b, n, lo, hi, (const uint8_t *)"                ", (size_t)(st.width - col));
}

/* v1's '}' : on a line of blanks alone, back to the stop before the caret. */
static mstate model_type(const uint8_t *b, size_t n, uint64_t lo, uint64_t hi, const uint8_t *p, size_t k,
                         indent_style st)
{
    uint64_t from = lo, ls = m_line_start(b, lo);
    if (k == 1 && *p == '}' && ls + m_blanks(b, ls, lo) == lo) {
        uint64_t end = hi + m_blanks(b, hi, n);
        if (end == n || b[end] == '\n' || (b[end] == '\r' && end + 1 < n && b[end + 1] == '\n')) {
            unsigned col = 0;
            for (uint64_t i = ls; i < lo; i++) {
                if (!col) from = i;
                col = b[i] == '\t' ? 0 : (col + 1) % st.width;
            }
        }
    }
    return ms_replaced(b, n, from, hi, p, k);
}

/* v1's word walks over whole clusters (view.c scan_run). */
typedef enum mclass { M_WORD, M_SEPARATOR, M_SPACE, M_NEWLINE } mclass;
static mclass m_class(const uint8_t *b, size_t n, uint64_t at)
{
    utf8_step u = utf8_decode(b + at, n - at);
    if (!u.valid) return M_WORD;
    switch (u.cp) {
    case '\r': case '\n': return M_NEWLINE;
    case ' ': case '\t': case '\v': case '\f': case 0x85: case 0xa0: case 0x1680: case 0x2028: case 0x2029:
    case 0x202f: case 0x205f: case 0x3000: return M_SPACE;
    default: break;
    }
    if (u.cp >= 0x2000 && u.cp <= 0x200a) return M_SPACE;
    bool alnum = (u.cp >= '0' && u.cp <= '9') || (u.cp >= 'a' && u.cp <= 'z') || (u.cp >= 'A' && u.cp <= 'Z');
    return u.cp <= 0x20 || u.cp >= 0x7f || alnum || u.cp == '_' ? M_WORD : M_SEPARATOR;
}
static uint64_t model_word_right(const uint8_t *b, size_t n, uint64_t from)
{
    int run = -1;
    uint64_t at = from;
    while (at < n) {
        mclass c = m_class(b, n, at);
        if (c == M_NEWLINE) return at == from ? m_next_cluster(b, n, at) : at;
        if (run >= 0 && (int)c != run) return at;
        if (c != M_SPACE) run = (int)c;
        at = m_next_cluster(b, n, at);
    }
    return at;
}
static uint64_t model_word_left(const uint8_t *b, size_t n, uint64_t from)
{
    uint64_t at = m_line_start(b, from), result = at, run_start = at;
    if (!from) return 0;
    if (at == from) return m_previous_cluster(b, n, from);
    int run = -1;
    while (at < from) {
        mclass c = m_class(b, n, at);
        uint64_t next = m_next_cluster(b, n, at);
        if ((int)c != run) { run = (int)c; run_start = at; }
        if (c != M_SPACE) result = c == M_NEWLINE ? (next < from ? next : at) : run_start;
        at = next;
    }
    return result;
}

#endif
