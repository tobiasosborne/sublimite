/* Followed places against a naive model: every character has a name of its
 * own, and the text after each edit is kept. */
#include <stdio.h>
#include <string.h>

#include "app/app_trail.h"

enum { MOST = 400, EDITS = 2 * APP_TRAIL_CAP + 50, BODY = 100 /* edited; the characters around it stay */ };
typedef struct text { unsigned n; uint32_t name[MOST]; } text;
static text texts[EDITS + 1];
static app_trail trail;
static uint32_t seed = 7;
static unsigned any(unsigned below) { return below ? (seed = seed * 1664525u + 1013904223u, (seed >> 8) % below) : 0; }

static unsigned where(const text *t, uint32_t name)
{
    unsigned i = 0;
    while (i < t->n && t->name[i] != name) i++;
    return i;
}

static void characters(piece_tree *tree)
{
    uint32_t names = 0;
    size_t kept = 0, followed = 0;
    texts[0].n = 2 * BODY + 50;
    for (unsigned i = 0; i < texts[0].n; i++) texts[0].name[i] = ++names;
    for (unsigned k = 1; k <= EDITS; k++) {
        const text *was = &texts[k - 1];
        text *is = &texts[k];
        unsigned off = BODY + any(was->n - 2 * BODY + 1u), rest = was->n - BODY - off;
        unsigned del = any(rest < 6 ? rest + 1u : 6u), ins = any(MOST - was->n < 6 ? MOST - was->n + 1u : 6u);
        static const uint8_t letters[6] = "xxxxx";
        memcpy(is->name, was->name, off * sizeof *is->name);
        for (unsigned i = 0; i < ins; i++) is->name[off + i] = ++names;
        memcpy(is->name + off + ins, was->name + off + del, (was->n - off - del) * sizeof *is->name);
        is->n = was->n - del + ins;
        ASSERT(piece_replace(tree, off, del, letters, ins) == PIECE_OK);
        piece_snapshot *s;
        ASSERT(piece_snapshot_take(tree, &s) == PIECE_OK);
        app_trail_add(&trail, &(edit_change){ off, del, ins, k }, piece_snapshot_view(s), k + 1u);
        piece_snapshot_release(s);
        /* places in texts of every age: serials are one more than k */
        for (unsigned back = 0; back <= k; back += 1u + any(40)) {
            const text *old = &texts[k - back];
            for (int turn = 0; turn < 4; turn++) {
                unsigned at = any(old->n), now = where(is, old->name[at]);
                uint64_t left = app_trail_follow(&trail, k - back + 1u, at, APP_TRAIL_NEXT);
                uint64_t right = app_trail_follow(&trail, k - back + 1u, at + 1u, APP_TRAIL_PREVIOUS);
                ASSERT(left <= is->n && right <= is->n);
                followed++;
                /* past the capacity: what no edit touched, from the first text on */
                bool outside = back == k && (at < BODY || at >= old->n - BODY);
                if (now == is->n || (back >= APP_TRAIL_CAP && !outside)) continue;
                kept++;
                if (left != now || right != now + 1u)
                    (void)fprintf(stderr, "edit %u, %u back: %u is at %u, followed to %llu and %llu\n", k, back, at,
                                  now, (unsigned long long)left, (unsigned long long)right);
                ASSERT(left == now && right == now + 1u);
            }
        }
    }
    ASSERT(kept > followed / 4);
    (void)printf("app_trail: %zu of %zu characters still there, each found\n", kept, followed);
}

/* bytes typed at a line's end and at the next one's start */
static void lines(piece_tree *tree)
{
    static const struct { const char *put; uint64_t end, start; } cases[] = {
        { "ab", 5, 3 }, { "\n", 3, 4 }, { "a\nb", 3, 6 } };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        size_t n = strlen(cases[i].put);
        ASSERT(piece_replace(tree, 3, 0, (const uint8_t *)cases[i].put, n) == PIECE_OK);
        piece_snapshot *s;
        ASSERT(piece_snapshot_take(tree, &s) == PIECE_OK);
        app_trail_clear(&trail);
        app_trail_add(&trail, &(edit_change){ 3, 0, n, 1 }, piece_snapshot_view(s), 2);
        piece_snapshot_release(s);
        ASSERT(app_trail_follow(&trail, 1, 3, APP_TRAIL_LINE_END) == cases[i].end);
        ASSERT(app_trail_follow(&trail, 1, 3, APP_TRAIL_LINE_START) == cases[i].start);
        ASSERT(app_trail_follow(&trail, 2, 3, APP_TRAIL_LINE_END) == 3);
        ASSERT(piece_replace(tree, 3, n, NULL, 0) == PIECE_OK);
    }
}

int main(void)
{
    piece_reserve *reserve;
    piece_tree *tree;
    static uint8_t first[2 * BODY + 50];
    memset(first, 'x', sizeof first);
    ASSERT(piece_reserve_create(&reserve) == PIECE_OK);
    ASSERT(piece_open_copy(reserve, first, sizeof first, &tree) == PIECE_OK);
    lines(tree);
    app_trail_clear(&trail);
    characters(tree);
    piece_close(tree);
    piece_reserve_destroy(reserve);
    return 0;
}
