/* The caret rule against a naive oracle: segment the whole text from its
 * start and take the first edge at or after the offset. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/app_buffers.h"
#include "utf8/utf8.h"

static uint64_t oracle(const uint8_t *s, size_t n, size_t off)
{
    size_t edge = 0;
    while (edge < off) {
        utf8_gseg g;
        utf8_gseg_init(&g);
        int r;
        do {
            size_t used = 0;
            r = utf8_grapheme_step(&g, s + edge, n - edge, 64, 1, &used);
            edge += used;
        } while (r != UTF8_G_END);
    }
    return edge;
}

static void check(piece_reserve *reserve, const uint8_t *s, size_t n, bool every)
{
    piece_tree *t;
    ASSERT(piece_open_copy(reserve, s, n, &t) == PIECE_OK);
    for (size_t off = 0; off <= n; off += every ? 1 : 997) {
        uint64_t got = app_caret_snap(piece_tree_view(t), off);
        if (got != oracle(s, n, off)) {
            fprintf(stderr, "n=%zu off=%zu got=%llu want=%llu\n", n, off,
                    (unsigned long long)got, (unsigned long long)oracle(s, n, off));
            exit(1);
        }
    }
    piece_close(t);
}

int main(void)
{
    static const char *const cases[] = {
        "", "a", "plain text\r\nwith lines\n", "e\314\201e\314\201\314\201x",
        /* five regional indicators: flags pair from the start */
        "\xF0\x9F\x87\xA6\xF0\x9F\x87\xA6\xF0\x9F\x87\xA6\xF0\x9F\x87\xA6\xF0\x9F\x87\xA6",
        "ab\xF0\x9F\x87\xA6\xF0\x9F\x87\xA6\xF0\x9F\x87\xA6 z",
        /* family: joined by U+200D */
        "x\xF0\x9F\x91\xA8\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7y",
        "\xE1\x84\x80\xE1\x85\xA1\xE1\x86\xA8 \xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7",
        "\xFF\xC3\xF0\x9F\x87 bad \xE2\x82", "\r\r\n\n\r\n",
    };
    piece_reserve *reserve;
    ASSERT(piece_reserve_create(&reserve) == PIECE_OK);
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++)
        check(reserve, (const uint8_t *)cases[i], strlen(cases[i]), true);
    /* Across the look-back window: words of clusters with spaces between. */
    size_t n = 0, cap = 40000;
    uint8_t *s = malloc(cap);
    ASSERT(s);
    unsigned x = 1;
    while (n + 64 < cap) {
        x = x * 1103515245u + 12345u;
        const char *c = cases[1 + (x >> 16) % 8];
        memcpy(s + n, c, strlen(c));
        n += strlen(c);
        s[n++] = ' ';
        s[n++] = '.';
    }
    check(reserve, s, n, false);
    free(s);
    /* A cluster longer than both budgets: bounded, and never a torn scalar. */
    n = 30001;
    s = malloc(n);
    ASSERT(s);
    s[0] = 'a';
    for (size_t i = 1; i < n; i += 2) memcpy(s + i, "\xCC\x81", 2);
    piece_tree *t;
    ASSERT(piece_open_copy(reserve, s, n, &t) == PIECE_OK);
    for (size_t off = 14000; off < 14004; off++) {
        uint64_t got = app_caret_snap(piece_tree_view(t), off);
        ASSERT(got >= off && got <= off + UTF8_GRAPHEME_BUDGET && got % 2 == 1);
    }
    piece_close(t);
    free(s);
    piece_reserve_destroy(reserve);
    return 0;
}
