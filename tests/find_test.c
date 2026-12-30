/* The search against a model that tries every start: flat ranges and piece
 * views, all options, the filter and Two-Way each on their own. */
#include "find_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "find_test:%d: %s\n", __LINE__, #c); exit(1); \
} } while (0)

static const find_options plain, fold = {.fold_ascii = true};

static uint64_t rng = UINT64_C(0x9e3779b97f4a7c15);
static uint32_t rnd(uint32_t below)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16) % below;
}

static void check_next(const find_source *s, const uint8_t *h, size_t hn, const uint8_t *n, size_t nn,
                       find_options options, size_t off)
{
    uint64_t want = find_model_next(h, hn, n, nn, options, off);
    find_match m;
    CHECK(find_next(s, n, nn, options, off, NULL, &m) == FIND_OK);
    CHECK(m.start == want && m.end == (want == FIND_NONE ? FIND_NONE : want + nn));
}

static void check(const find_source *s, const uint8_t *h, size_t hn, const uint8_t *n, size_t nn,
                  find_options options)
{
    static find_result want, got;
    find_model_all(h, hn, n, nn, options, &want);
    static const find_all_fn engines[] = {find_all, find_test_all_two_way};
    for (size_t e = 0; e < 2; e++) {
        CHECK(find_result_run(engines[e], s, n, nn, options, NULL, &got) == FIND_OK);
        if (find_result_same(&got, &want)) continue;
        fprintf(stderr, "engine %zu fold=%d word=%d text=%zu needle=%zu: %llu matches, not %llu\n", e,
                options.fold_ascii, options.whole_word, hn, nn, (unsigned long long)got.total,
                (unsigned long long)want.total);
        exit(1);
    }
    check_next(s, h, hn, n, nn, options, 0);
    if (want.stored) {
        check_next(s, h, hn, n, nn, options, (size_t)want.offsets[0] + 1);
        check_next(s, h, hn, n, nn, options, (size_t)want.offsets[want.stored - 1] + nn);
    }
    check_next(s, h, hn, n, nn, options, rnd((uint32_t)hn + 1));
}

static void check_flat(const uint8_t *h, size_t hn, const uint8_t *n, size_t nn, find_options options)
{
    check(&(find_source){.bytes = h, .length = hn}, h, hn, n, nn, options);
}

static void check_cut(const uint8_t *h, size_t hn, const size_t *cuts, size_t count, const uint8_t *n,
                      size_t nn, find_options options)
{
    find_fixture f = find_fixture_snapshot(h, hn, cuts, count);
    check(&f.source, h, hn, n, nn, options);
    find_fixture_release(&f);
}

static void arguments(void)
{
    const uint8_t text[] = "aaaaa";
    find_source s = {.bytes = text, .length = 5};
    static find_result r;
    find_match m;
    CHECK(find_result_run(find_all, &s, NULL, 0, plain, NULL, &r) == FIND_OK && !r.total);
    CHECK(find_next(&s, NULL, 0, plain, 0, NULL, &m) == FIND_OK && m.start == FIND_NONE);
    CHECK(find_next(&s, text, 1, plain, 5, NULL, &m) == FIND_OK && m.start == FIND_NONE);
    CHECK(find_next(&s, text, 1, plain, 6, NULL, &m) == FIND_ERR_ARGUMENT && m.start == FIND_NONE);
    CHECK(find_next(&s, text, 1, plain, 0, NULL, NULL) == FIND_ERR_ARGUMENT);
    CHECK(find_result_run(find_all, &s, NULL, 1, plain, NULL, &r) == FIND_ERR_ARGUMENT && !r.total);
    CHECK(find_result_run(find_all, NULL, text, 1, plain, NULL, &r) == FIND_ERR_ARGUMENT && !r.total);
    CHECK(find_all(&s, text, 1, plain, NULL, NULL) == FIND_ERR_ARGUMENT);
    CHECK(find_all(&s, text, 1, plain, NULL, &(find_visit){.wanted = FIND_NONE}) == FIND_ERR_ARGUMENT);
    s = (find_source){.length = 1};
    CHECK(find_result_run(find_all, &s, text, 1, plain, NULL, &r) == FIND_ERR_ARGUMENT);
    s = (find_source){0};
    CHECK(find_result_run(find_all, &s, text, 1, plain, NULL, &r) == FIND_OK && !r.total);
    CHECK(find_next(&s, text, 1, plain, 0, NULL, &m) == FIND_OK && m.start == FIND_NONE);
    size_t cut = 1;
    check_cut(text, 0, NULL, 0, text, 1, plain);
    check_cut(text, 5, &cut, 1, NULL, 0, plain);
}

/* Nothing is read before the first byte or after the last. */
static void bounds(void)
{
    size_t page = os_page_size();
    uint8_t *map = mmap(NULL, 3 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(map != MAP_FAILED && !mprotect(map + page, page, PROT_READ | PROT_WRITE));
    for (size_t len = 1; len < 100; len++) {
        uint8_t *ends[] = {map + page, map + 2 * page - len};
        for (size_t e = 0; e < 2; e++) {
            memset(ends[e], 'a', len);
            ends[e][len - 1] = 'b';
            for (unsigned word = 0; word < 2; word++) {
                check_flat(ends[e], len, (const uint8_t *)"ab", 2, (find_options){false, word != 0});
                check_flat(ends[e], len, (const uint8_t *)"b", 1, (find_options){false, word != 0});
            }
        }
    }
    CHECK(!munmap(map, 3 * page));
}

static void every_short_text(void)
{
    uint8_t h[11], n[7];
    for (size_t hn = 0; hn <= sizeof h; hn++) for (unsigned x = 0; x < 1u << hn; x++) {
        for (size_t i = 0; i < hn; i++) h[i] = x >> i & 1u ? 'b' : 'a';
        for (size_t nn = 1; nn <= sizeof n; nn++) for (unsigned y = 0; y < 1u << nn; y++) {
            for (size_t i = 0; i < nn; i++) n[i] = y >> i & 1u ? 'b' : 'a';
            check_flat(h, hn, n, nn, plain);
        }
    }
}

static void every_byte(void)
{
    static uint8_t h[9000];
    static const size_t sizes[] = {1, 15, 16, 17, 255, 256, 1023, 1024, 4095, 4096, 4097, sizeof h};
    for (unsigned value = 0; value < 256; value++) {
        uint8_t n = (uint8_t)value;
        for (unsigned kind = 0; kind < 3; kind++) {
            for (size_t i = 0; i < sizeof h; i++) h[i] = (uint8_t)(n ^ (kind ? i % (kind == 1 ? 2 : 8) : 0));
            for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
                check_flat(h, sizes[i], &n, 1, (find_options){.fold_ascii = i % 2 != 0});
        }
    }
}

/* A match at each place in and across the vectors, with punctuation that folds
 * by the same bit as letters do, and neighbours that refuse it as a word. */
static void vectors(void)
{
    static const uint8_t needle[] = {'@', 'a', '[', 0xff}, near[] = {' ', '_', '9', '`', '{', 'Z', 0x80};
    uint8_t h[160];
    for (size_t at = 0; at + sizeof needle <= sizeof h; at++) {
        memset(h, ' ', sizeof h);
        memcpy(h + at, needle, sizeof needle);
        h[at + 1] = 'A';
        if (at) h[at - 1] = near[at % sizeof near];
        if (at + sizeof needle < sizeof h) h[at + sizeof needle] = near[at / 7 % sizeof near];
        const size_t cuts[] = {at / 2, at + 1, at + 3};
        for (unsigned o = 0; o < 4; o++) {
            find_options options = {.fold_ascii = o & 1u, .whole_word = o & 2u};
            check_flat(h, sizeof h, needle, sizeof needle, options);
            check_flat(h, at + sizeof needle, needle, sizeof needle, options);
            check_cut(h, sizeof h, cuts, 3, needle, sizeof needle, options);
        }
    }
}

static void random_texts(void)
{
    static uint8_t h[6000], n[200];
    static const uint8_t alphabet[] = {'a', 'A', 'b', ' ', 'B', '_', 0, 0xff};
    for (unsigned it = 0; it < 6000; it++) {
        size_t hn = rnd(it % 4 ? 300 : sizeof h), nn = 1 + rnd(it % 3 ? 12 : sizeof n);
        uint32_t letters = 1 + rnd(sizeof alphabet);
        for (size_t i = 0; i < hn; i++) h[i] = alphabet[rnd(letters)];
        size_t period = it % 2 ? 1 + rnd(6) : nn;
        for (size_t i = 0; i < nn; i++) n[i] = i < period ? alphabet[rnd(letters)] : n[i - period];
        if (it % 5 == 0) n[rnd((uint32_t)nn)] = 'b';
        for (unsigned copies = rnd(6); copies && nn <= hn; copies--)
            memcpy(h + rnd((uint32_t)(hn - nn) + 1), n, nn);
        find_options options = {.fold_ascii = it & 1u, .whole_word = it & 2u};
        check_flat(h, hn, n, nn, options);
        size_t cuts[64], count = 0;
        for (size_t at = 0; count < 64 && (at += 1 + rnd(it % 7 ? 40 : 3)) < hn;) cuts[count++] = at;
        check_cut(h, hn, cuts, count, n, nn, options);
    }
}

static void every_cut(void)
{
    uint8_t h[36], n[9];
    for (unsigned it = 0; it < 24; it++) {
        size_t nn = 1 + it % sizeof n;
        for (size_t i = 0; i < sizeof h; i++) h[i] = it % 3 ? i % (it % 3 + 1) ? 'a' : 'b' : rnd(5) ? 'a' : 'b';
        memcpy(n, h + rnd(sizeof h - sizeof n), nn);
        find_options options = {.whole_word = it % 4 == 3};
        for (size_t c = 1; c < sizeof h; c++) for (size_t d = c + 1; d < sizeof h; d++)
            check_cut(h, sizeof h, (const size_t[]){c, d}, 2, n, nn, options);
        size_t cuts[sizeof h - 1];
        for (size_t i = 0; i < sizeof h - 1; i++) cuts[i] = i + 1;
        find_fixture f = find_fixture_snapshot(h, sizeof h, cuts, sizeof h - 1);
        CHECK(find_fixture_runs(&f) == sizeof h);
        check(&f.source, h, sizeof h, n, nn, options);
        find_fixture_release(&f);
    }
}

/* Texts in which the filter keeps finding starts that do not match, so that
 * Two-Way takes over in the middle. */
static void weak_filters(void)
{
    static uint8_t h[60000], n[80];
    for (size_t nn = 2; nn <= sizeof n; nn += nn < 20 ? 1 : 9) for (size_t period = 0; period < 8; period += 5) {
        for (size_t i = 0; i < sizeof h; i++) h[i] = period && i % period == period - 1 ? 'b' : 'a';
        for (size_t odd = 0; odd < nn; odd += 1 + nn / 5) {
            memset(n, 'a', nn);
            n[odd] = 'b';
            check_flat(h, sizeof h, n, nn, plain);
            size_t cuts[] = {700, 31000, 31001};
            uint8_t keep[sizeof n];
            memcpy(keep, h + 30990, nn);
            memcpy(h + 30990, n, nn);
            check_cut(h, sizeof h, cuts, 3, n, nn, fold);
            memcpy(h + 30990, keep, nn);
        }
        for (size_t i = 0; i < nn; i++) n[i] = period && i % period == period - 1 ? 'b' : 'a';
        check_flat(h, sizeof h, n, nn, plain);
    }
}

/* A match at the very start after the one that made Two-Way take over. The
 * needle begins and ends with the filter's bytes, the last one doubled, so that
 * a false start can stand right before a true one. */
static void hand_over(void)
{
    uint8_t h[256], n[64];
    for (unsigned it = 0; it < 60000; it++) {
        size_t nn = 20 + rnd(sizeof n - 20 + 1), hn = nn + rnd(it % 2 ? 31 : 150);
        for (size_t i = 0; i < hn; i++) h[i] = rnd(2) ? 'z' : 'Q';
        for (size_t i = 0; i < nn; i++) n[i] = rnd(2) ? 'z' : 'Q';
        n[0] = 'Q'; /* the rarer of the two */
        n[nn - 2] = n[nn - 1] = 'z';
        memcpy(h + rnd((uint32_t)(hn - nn) + 1), n, nn);
        check_flat(h, hn, n, nn, plain);
    }
}

/* Short runs are gathered into windows: a match at every start around the end
 * of the first. */
static void window_ends(void)
{
    static uint8_t h[9000], n[2048];
    size_t cuts[sizeof h / 16];
    for (size_t i = 0; i < sizeof cuts / sizeof cuts[0]; i++) cuts[i] = 16 * i + 8;
    for (size_t i = 0; i < sizeof n; i++) n[i] = (uint8_t)('a' + i % 23);
    static const size_t lengths[] = {12, 100, sizeof n};
    for (size_t k = 0; k < 3; k++) for (size_t at = 4096 - lengths[k] - 4; at < 4096 - lengths[k] + 6; at++) {
        memset(h, '.', sizeof h);
        memcpy(h + at, n, lengths[k]);
        check_cut(h, sizeof h, cuts, sizeof cuts / sizeof cuts[0], n, lengths[k], plain);
    }
}

/* Needles about as long as the windows in which short runs are gathered. */
static void long_needles(void)
{
    static uint8_t h[30000], n[9000];
    static const size_t lengths[] = {2047, 2048, 2049, 4096, 5000, sizeof n};
    for (unsigned it = 0; it < 24; it++) {
        size_t nn = lengths[it % 6], cuts[64], count = 0;
        for (size_t i = 0; i < sizeof h; i++) h[i] = it % 2 ? i % 3 ? 'a' : 'b' : rnd(11) ? 'a' : 'b';
        memcpy(n, h + 1234, nn);
        if (it % 4 > 1) n[nn / 2] = 'z';
        memcpy(h + 20000, n, nn);
        for (size_t at = 0; count < 64 && (at += 1 + rnd(it % 3 ? 1500 : 9000)) < sizeof h;) cuts[count++] = at;
        check_flat(h, sizeof h, n, nn, plain);
        check_cut(h, sizeof h, cuts, count, n, nn, (find_options){.whole_word = it > 11});
        check_flat(n, nn, n, nn, plain);
        check_flat(n, nn - 1, n, nn, plain);
    }
}

typedef struct picks {
    uint64_t numbers[64];
    find_match matches[64];
    size_t count;
} picks;

static bool pick(void *user, uint64_t number, find_match match)
{
    picks *p = user;
    CHECK(p->count < 64);
    p->numbers[p->count] = number;
    p->matches[p->count++] = match;
    return true;
}

static bool refuse(void *user, uint64_t number, find_match match)
{
    (void)user;
    (void)match;
    return number != 3;
}

/* Every match is counted; only those in the window and the wanted one are
 * handed out, each once. */
static void selection(void)
{
    static uint8_t h[1000];
    static const uint8_t needles[][2] = {"a", "ab"};
    for (size_t i = 0; i < sizeof h; i++) h[i] = i % 25 == 7 ? 'a' : i % 25 == 8 ? 'b' : '.';
    const size_t cuts[] = {8, 100, 508};
    find_fixture f = find_fixture_snapshot(h, sizeof h, cuts, 3);
    const find_source sources[] = {{.bytes = h, .length = sizeof h}, f.source};
    static const uint64_t windows[][2] = {{0, 0}, {5, 5}, {7, 8}, {8, 9}, {8, 33}, {500, 700}, {900, UINT64_MAX}, {20, 10}};
    static const uint64_t wanted[] = {FIND_NONE, 0, 20, 39, 40};
    for (size_t s = 0; s < 2; s++) for (size_t nn = 1; nn <= 2; nn++)
        for (size_t w = 0; w < sizeof windows / sizeof windows[0]; w++) for (size_t k = 0; k < 5; k++) {
            picks p = {0};
            uint64_t from = windows[w][0], to = windows[w][1];
            find_visit v = {.window_start = from, .window_end = to, .wanted = wanted[k], .emit = pick, .user = &p};
            CHECK(find_all(&sources[s], needles[nn - 1], nn, plain, NULL, &v) == FIND_OK && v.total == 40);
            size_t seen = 0;
            for (uint64_t i = 0; i < 40; i++) {
                uint64_t at = 25 * i + 7;
                if (i != wanted[k] && !(from < to && at < to && at + nn > from)) continue;
                CHECK(seen < p.count && p.numbers[seen] == i);
                CHECK(p.matches[seen].start == at && p.matches[seen].end == at + nn);
                seen++;
            }
            CHECK(seen == p.count);
        }
    for (size_t nn = 1; nn <= 2; nn++) {
        find_visit v = {.window_end = UINT64_MAX, .wanted = FIND_NONE, .emit = refuse};
        CHECK(find_all(&f.source, needles[nn - 1], nn, plain, NULL, &v) == FIND_CANCELLED && !v.total);
    }
    find_fixture_release(&f);
}

/* The text the user is typing in, not a snapshot of it. */
static void live_view(void)
{
    piece_reserve *reserve;
    piece_tree *tree;
    CHECK(piece_reserve_create(&reserve) == PIECE_OK);
    CHECK(piece_open_copy(reserve, (const uint8_t *)"acac", 4, &tree) == PIECE_OK);
    CHECK(piece_replace(tree, 1, 0, (const uint8_t *)"B", 1) == PIECE_OK);
    CHECK(piece_replace(tree, 4, 0, (const uint8_t *)"b", 1) == PIECE_OK);
    find_source s = {.view = piece_tree_view(tree)};
    check(&s, (const uint8_t *)"aBcabc", 6, (const uint8_t *)"abc", 3, plain);
    check(&s, (const uint8_t *)"aBcabc", 6, (const uint8_t *)"abc", 3, fold);
    piece_close(tree);
    piece_reserve_destroy(reserve);
}

int main(void)
{
    arguments();
    bounds();
    every_short_text();
    every_byte();
    vectors();
    random_texts();
    every_cut();
    weak_filters();
    hand_over();
    window_ends();
    long_needles();
    selection();
    live_view();
    puts("find_test: ok");
    return 0;
}
