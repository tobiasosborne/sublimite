/* cmd's editing keys on any bytes: no bad read, answers that hold together,
 * and the flat model's text and selection wherever no bound is involved.
 *
 * Input: [key][caret 2][mark 2][style][stride][repeat][text...]
 *   text is repeated repeat % 64 + 1 times, so that the bounds are reached. */
#include "../tests/cmd_model.h"

#include <stdio.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "cmd_edits_fuzz: %s:%d: %s\n", __FILE__, __LINE__, #c); \
    __builtin_trap(); } } while (0)
enum { HEADER = 8, KEYS = 8, MAX_TEXT = 3 * CMD_EDIT_BYTES };

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < HEADER) return 0;
    static uint8_t b[MAX_TEXT];
    static cmd_scratch scratch;
    size_t n = 0, part = size - HEADER;
    for (int i = 0; i <= data[7] % 64 && part <= MAX_TEXT - n; i++, n += part) memcpy(b + n, data + HEADER, part);
    uint8_t *text = malloc(n ? n : 1); /* its own block: a read past the end is seen */
    if (!text) return 0;
    memcpy(text, b, n);
    uint64_t caret = ((uint64_t)data[1] << 8 | data[2]) % (n + 1), mark = ((uint64_t)data[3] << 8 | data[4]) % (n + 1);
    if (data[0] & 0x80) mark = caret;
    bool edges = n <= 4096; /* finding an edge is quadratic in the model */
    if (edges) { caret = m_edge(text, n, caret); mark = m_edge(text, n, mark); }
    uint64_t lo = caret < mark ? caret : mark, hi = caret < mark ? mark : caret;
    indent_style st = {data[5] & 1 ? INDENT_TABS : INDENT_SPACES, data[5] & 2 ? INDENT_CRLF : INDENT_LF,
                       (uint8_t)(1 + (data[5] >> 2) % INDENT_MAX_WIDTH)};
    mtext m;
    mt_open(&m, text, n, (size_t)data[6] + 1);
    bool known = !(data[5] & 0x40);
    cmd_place p = {&m.text, caret, mark, known ? m_line_start(text, lo) : lo, st};

    cmd_edit e;
    mstate want;
    uint8_t typed = data[0] & 0x40 ? '}' : 'x';
    int key = (data[0] & 0x3f) % KEYS;
    switch (key) {
    case 0: e = cmd_newline(&p, &scratch); want = model_newline(text, n, lo, hi, st); break;
    case 1: e = cmd_tab(&p, &scratch); want = model_tab(text, n, lo, hi, caret, mark, st); break;
    case 2: e = cmd_unindent(&p, &scratch); want = model_block(text, n, lo, hi, caret, mark, st, false); break;
    case 3: e = cmd_insert(&p, &typed, 1); want = model_type(text, n, lo, hi, &typed, 1, st); break;
    case 4:
        e = cmd_backspace(&p);
        want = ms_replaced(text, n, lo == hi && edges ? m_previous_cluster(text, n, lo) : lo, hi, NULL, 0);
        break;
    case 5:
        e = cmd_delete(&p);
        want = ms_replaced(text, n, lo, lo == hi ? m_next_cluster(text, n, hi) : hi, NULL, 0);
        break;
    case 6:
        e = cmd_word_delete(&p, model_word_left(text, n, caret));
        want = ms_replaced(text, n, lo == hi ? model_word_left(text, n, lo) : lo, hi, NULL, 0);
        break;
    default:
        e = cmd_word_delete(&p, model_word_right(text, n, caret));
        want = ms_replaced(text, n, lo, lo == hi ? model_word_right(text, n, hi) : hi, NULL, 0);
        break;
    }

    CHECK(e.off <= n && e.remove <= n - e.off);
    CHECK(e.length <= CMD_EDIT_BYTES);
    CHECK(e.caret <= n - e.remove + e.length && e.mark <= n - e.remove + e.length);
    if (e.kind != CMD_EDIT_SPLICE) CHECK(!e.remove && !e.length && e.caret == caret && e.mark == mark);
    if (e.kind == CMD_EDIT_TOO_LONG) CHECK((key == 1 || key == 2) && (!known || n > CMD_EDIT_BYTES / (INDENT_MAX_WIDTH + 1)));
    if (lo == hi && caret && key == 4) CHECK(e.remove && e.off + e.remove == caret);
    if (edges && known && e.kind != CMD_EDIT_TOO_LONG) {
        mstate got = ms_applied(text, n, e);
        CHECK(ms_equal(&got, &want));
        free(got.bytes);
    }
    free(want.bytes);
    free(text);
    return 0;
}
