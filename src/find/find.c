#include "find/find.h"
#include "base/base.h"
#include "os/os.h"

#include <emmintrin.h>
#include <limits.h>
#include <string.h>

/* Candidate starts come from a vector scan for the needle's two rarest bytes,
 * and each is compared in full. When the comparisons cost more than the scan
 * has earned, Two-Way takes over, so that no text makes a search quadratic. */

/* Every loop charges its byte comparisons and advances here, before it makes
 * them. */
typedef struct meter {
    const work_ctx *work;
    const piece_backing *backing;
    unsigned units;
    bool stopped;
} meter;

static bool poll_fault(meter *m)
{
    uint64_t epoch;
    if (m->backing && !m->stopped &&
        (os_fault_poll(m->backing->fault, &epoch) != OS_OK || epoch != 0))
        m->stopped = true;
    return m->stopped;
}

static bool poll_stop(meter *m)
{
    if (!poll_fault(m) && m->work && work_should_stop(m->work)) m->stopped = true;
    m->units = 0;
    return m->stopped;
}

static inline bool charge(meter *m, size_t units)
{
    if (m->units + units >= FIND_POLL_UNITS) (void)poll_stop(m);
    m->units += (unsigned)units;
    return m->stopped;
}

static uint64_t source_length(const find_source *s)
{
    return s->view ? piece_length(s->view) : (uint64_t)s->length;
}

static bool arguments_valid(const find_source *s, const uint8_t *needle, size_t n)
{
    return s && (s->view ? !s->bytes && !s->length : s->bytes || !s->length) && (needle || !n);
}

static inline bool ascii_letter(uint8_t byte)
{
    return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
}

static inline uint8_t ascii_fold(uint8_t byte)
{
    return byte >= 'A' && byte <= 'Z' ? (uint8_t)(byte + ('a' - 'A')) : byte;
}

static inline bool ascii_word(uint8_t byte)
{
    return ascii_letter(byte) || (byte >= '0' && byte <= '9') || byte == '_';
}

/* The run of a source that holds the last byte read. Offsets only grow. */
typedef struct reader {
    const find_source *source;
    uint64_t base;
    const uint8_t *p;
    size_t n;
    piece_iter it;
} reader;

/* A run walked over is charged too: finely cut text must not delay a poll. */
static inline uint8_t read_byte(reader *r, uint64_t off, meter *m)
{
    if (!r->source->view) return r->source->bytes[(size_t)off];
    if (!r->n) {
        if (charge(m, 1)) return 0;
        piece_iter_init(&r->it, r->source->view, off);
        r->base = off;
        r->n = piece_iter_next(&r->it, &r->p);
    }
    while (off - r->base >= r->n) {
        if (charge(m, 1)) return 0;
        r->base += r->n;
        r->n = piece_iter_next(&r->it, &r->p);
    }
    return r->p[(size_t)(off - r->base)];
}

typedef struct block { size_t at; unsigned mask; } block;
typedef struct filter {
    uint8_t first, second, first_fold_bit, second_fold_bit;
} filter;

typedef struct search {
    const find_source *source;
    uint64_t length;
    const uint8_t *nd;
    size_t n, p1, p2;
    filter filter;
    find_options options;
    bool two_way, prepared, periodic;
    size_t ell, per;
    uint64_t scanned, verified;
    meter m;
    reader before, after;
} search;

/* (P) A needle of at most half a window lets every full window retire at
 * least half its starts. */
#define WINDOW_BYTES 4096u
#define WINDOW_NEEDLE (WINDOW_BYTES / 2u)

/* (E) How common a byte is in text, code and logs: higher is more common. A
 * folded letter has the ranks of both its cases. */
static const uint8_t byte_rank[256] = {
    3,3,3,3,3,3,3,3,3,63,181,3,3,61,3,3,
    3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,3,
    255,87,175,83,77,79,81,165,177,167,91,89,213,205,211,173,
    201,199,197,195,193,191,189,187,185,183,171,169,103,179,101,85,
    75,151,117,133,135,155,127,123,139,147,109,113,137,129,145,149,
    125,107,141,143,153,131,115,121,111,119,105,95,71,93,69,203,
    65,249,215,231,233,253,225,221,237,245,161,207,235,227,243,247,
    223,159,239,241,251,229,209,219,163,217,157,99,73,97,67,60,
    24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,
    24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,
    24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,
    24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,
    24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,
    24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,
    24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,
    24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,24,
};

static inline uint8_t key(const search *s, uint8_t byte)
{
    return s->options.fold_ascii ? ascii_fold(byte) : byte;
}

static unsigned rank(uint8_t byte, bool fold)
{
    if (fold && ascii_letter(byte)) {
        uint8_t lower = ascii_fold(byte);
        return (unsigned)byte_rank[lower] + byte_rank[lower - ('a' - 'A')];
    }
    return byte_rank[byte];
}

/* 0 where the ranges are equal, 1 where they differ, -1 when cancelled. */
static int compare(search *s, const uint8_t *a, const uint8_t *b, size_t len)
{
    while (len) {
        size_t k = len < FIND_POLL_UNITS ? len : FIND_POLL_UNITS;
        if (charge(&s->m, k)) return -1;
        if (s->options.fold_ascii) {
            for (size_t i = 0; i < k; i++)
                if (ascii_fold(a[i]) != ascii_fold(b[i])) return 1;
        } else if (memcmp(a, b, k) != 0) return 1;
        a += k;
        b += k;
        len -= k;
    }
    return 0;
}

static bool word_ok(search *s, uint64_t at)
{
    if (!s->options.whole_word) return true;
    meter *m = &s->m;
    if (at && (charge(m, 1) || ascii_word(read_byte(&s->before, at - 1, m)))) return false;
    uint64_t end = at + s->n;
    if (end < s->length && (charge(m, 1) || ascii_word(read_byte(&s->after, end, m)))) return false;
    return !m->stopped;
}

/* Picks the filter's two bytes. False when cancelled. */
static bool prepare(search *s)
{
    const uint8_t *nd = s->nd;
    size_t n = s->n;
    bool fold = s->options.fold_ascii;
    unsigned best = UINT_MAX;
    for (size_t i = 0; i < n; i++) {
        if ((i & 63u) == 0 && charge(&s->m, 64)) return false;
        unsigned r = rank(nd[i], fold);
        if (r < best) {
            best = r;
            s->p1 = i;
        }
    }
    uint8_t first = key(s, nd[s->p1]);
    best = UINT_MAX;
    s->p2 = s->p1 == n - 1 ? 0 : n - 1; /* where every byte is the same */
    for (size_t i = 0; i < n; i++) {
        if ((i & 63u) == 0 && charge(&s->m, 128)) return false;
        unsigned r = rank(nd[i], fold);
        if (key(s, nd[i]) != first && r <= best) {
            best = r;
            s->p2 = i;
        }
    }
    uint8_t second = key(s, nd[s->p2]);
    s->filter = (filter){first, second, fold && ascii_letter(first) ? 'a' - 'A' : 0,
                         fold && ascii_letter(second) ? 'a' - 'A' : 0};
    return true;
}

/* Two-Way (Crochemore and Perrin), without tables. */
static bool max_suffix(search *s, bool reversed, size_t *ell, size_t *per)
{
    const uint8_t *x = s->nd;
    size_t start = 0, j = 0, k = 1, p = 1;
    while (j + k < s->n) {
        if (charge(&s->m, 1)) return false;
        uint8_t a = key(s, x[j + k]), b = key(s, x[start + k - 1]);
        if (reversed ? a > b : a < b) {
            j += k;
            k = 1;
            p = j - start + 1;
        } else if (a == b) {
            if (k != p) k++;
            else {
                j += p;
                k = 1;
            }
        } else {
            start = ++j;
            k = 1;
            p = 1;
        }
    }
    *ell = start;
    *per = p;
    return true;
}

static bool two_way_prepare(search *s)
{
    if (s->prepared) return true;
    size_t ell, per, ell2, per2;
    if (!max_suffix(s, false, &ell, &per) || !max_suffix(s, true, &ell2, &per2)) return false;
    if (ell2 > ell) {
        ell = ell2;
        per = per2;
    }
    if (ell + per <= s->n) {
        int differ = compare(s, s->nd, s->nd + per, ell);
        if (differ < 0) return false;
        s->periodic = !differ;
    }
    s->ell = ell;
    s->per = s->periodic ? per : (ell > s->n - ell ? ell : s->n - ell) + 1;
    s->prepared = true;
    return true;
}

/* The leftmost match that starts in [from, len - n]: 1 and *out, 0 for none, -1
 * when cancelled. Offsets are the source's less base. The two halves of the
 * needle are compared through a reader each, because each half only moves
 * forward. A match refused for its neighbours shifts like an accepted one and
 * keeps the periodic overlap. */
static inline __attribute__((always_inline))
int two_way(search *s, bool flat, const uint8_t *text, uint64_t len, uint64_t from, uint64_t base,
            uint64_t *out)
{
    const uint8_t *nd = s->nd;
    size_t n = s->n, ell = s->ell, per = s->per, memory = 0;
    meter *m = &s->m;
    reader right = {.source = s->source}, left = right;
    for (uint64_t j = from; j <= len - n;) {
        size_t i = ell > memory ? ell : memory;
        for (; i < n; i++) {
            if (charge(m, 1)) return -1;
            uint8_t byte = flat ? text[(size_t)j + i] : read_byte(&right, j + i, m);
            if (key(s, nd[i]) != key(s, byte)) break;
        }
        if (charge(m, 1)) return -1;
        if (i < n) {
            j += i - ell + 1;
            memory = 0;
            continue;
        }
        size_t k = memory;
        for (; k < ell; k++) {
            if (charge(m, 1)) return -1;
            uint8_t byte = flat ? text[(size_t)j + k] : read_byte(&left, j + k, m);
            if (key(s, nd[k]) != key(s, byte)) break;
        }
        if (k >= ell && word_ok(s, base + j)) {
            *out = j;
            return m->stopped ? -1 : 1;
        }
        j += per;
        if (s->periodic) memory = n - per;
    }
    return m->stopped ? -1 : 0;
}

/* (G) Four comparisons for each start that the scan has retired, and eight
 * needles to begin with. */
static bool credit_spent(const search *s)
{
    return s->verified > 4 * s->scanned + 8 * (uint64_t)s->n;
}

/* 1 where the needle is at p, a candidate at base in the source. */
static int verify(search *s, const uint8_t *p, uint64_t base)
{
    s->verified += s->n;
    int differ = compare(s, p, s->nd, s->n);
    if (differ < 0 || charge(&s->m, 1)) return -1;
    bool match = !differ && word_ok(s, base);
    return s->m.stopped ? -1 : match;
}

/* The first 32 starts in [i, end) with a candidate among them, as a bit each;
 * end - i is a multiple of 32. */
static block scan(const uint8_t *a, const uint8_t *b, filter f, size_t i, size_t end)
{
    const __m128i v1 = _mm_set1_epi8((char)f.first), v2 = _mm_set1_epi8((char)f.second);
    const __m128i f1 = _mm_set1_epi8((char)f.first_fold_bit);
    const __m128i f2 = _mm_set1_epi8((char)f.second_fold_bit);
    for (; i < end; i += 32) {
        unsigned mask = 0;
        for (unsigned lane = 0; lane < 32; lane += 16) {
            __m128i x = _mm_loadu_si128((const __m128i *)(const void *)(a + i + lane));
            __m128i y = _mm_loadu_si128((const __m128i *)(const void *)(b + i + lane));
            x = _mm_cmpeq_epi8(_mm_or_si128(x, f1), v1);
            y = _mm_cmpeq_epi8(_mm_or_si128(y, f2), v2);
            mask |= (unsigned)_mm_movemask_epi8(_mm_and_si128(x, y)) << lane;
        }
        if (mask) return (block){i, mask};
    }
    return (block){end, 0};
}

/* The leftmost match in the len bytes at h, which begin at base in the source,
 * among the starts from i on: 1 and *out, 0 for none, -1 when cancelled. */
static int seek_flat(search *s, const uint8_t *h, size_t len, size_t i, uint64_t base, size_t *out)
{
    size_t n = s->n;
    if (n > len || i > len - n) return 0;
    size_t last = len - n;
    const uint8_t *a = h + s->p1, *b = h + s->p2;
    meter *m = &s->m;
    while (!s->two_way && last - i + 1 >= 32) {
        /* Two comparisons and an advance for every start. */
        size_t room = m->units < FIND_POLL_UNITS ? (FIND_POLL_UNITS - 1 - m->units) / 3 : 0;
        if (room < 32) {
            if (poll_stop(m)) return -1;
            room = (FIND_POLL_UNITS - 1) / 3;
        }
        size_t left = last - i + 1, end = i + (left < room ? left : room) / 32 * 32;
        block k = scan(a, b, s->filter, i, end);
        size_t scanned = (k.mask ? k.at + 32 : end) - i;
        if (charge(m, 3 * scanned)) return -1;
        s->scanned += scanned;
        i += scanned;
        for (unsigned mask = k.mask; mask; mask &= mask - 1) {
            size_t at = k.at + (size_t)__builtin_ctz(mask);
            int found = verify(s, h + at, base + at);
            if (found) {
                *out = at;
                return found;
            }
            if (credit_spent(s)) {
                s->two_way = true;
                i = at + 1;
                break;
            }
        }
    }
    for (; !s->two_way && i <= last; i++) {
        if (charge(m, 3)) return -1;
        s->scanned++;
        if ((a[i] | s->filter.first_fold_bit) != s->filter.first ||
            (b[i] | s->filter.second_fold_bit) != s->filter.second) continue;
        int found = verify(s, h + i, base + i);
        if (found) {
            *out = i;
            return found;
        }
        if (credit_spent(s)) s->two_way = true;
    }
    if (i > last) return 0;
    if (!two_way_prepare(s)) return -1;
    uint64_t at = 0;
    int found = two_way(s, true, h, len, i, base, &at);
    *out = (size_t)at;
    return found;
}

static bool gather(search *s, uint8_t *to, uint64_t from, size_t count)
{
    piece_iter it;
    piece_iter_init(&it, s->source->view, from);
    const uint8_t *p;
    size_t n;
    while (count && (n = piece_iter_next(&it, &p))) {
        if (n > count) n = count;
        count -= n;
        while (n) {
            size_t k = n < FIND_POLL_UNITS ? n : FIND_POLL_UNITS;
            if (charge(&s->m, k)) return false;
            memcpy(to, p, k);
            to += k;
            p += k;
            n -= k;
        }
    }
    return true;
}

/* Long runs are searched in place, and the starts whose needle crosses a run's
 * end in a copy; short runs are copied into windows. */
static int seek_view(search *s, uint64_t from, uint64_t *out)
{
    size_t n = s->n;
    uint64_t len = s->length;
    if (s->two_way || n > WINDOW_NEEDLE) {
        if (!two_way_prepare(s)) return -1;
        return two_way(s, false, NULL, len, from, 0, out);
    }
    uint8_t window[WINDOW_BYTES];
    piece_iter it;
    piece_iter_init(&it, s->source->view, from);
    const uint8_t *p;
    size_t run = piece_iter_next(&it, &p), at = 0;
    while (from <= len - n) {
        if (charge(&s->m, 1)) return -1;
        int found = 0;
        if (n == 1 || run >= 2 * n) {
            found = seek_flat(s, p, run, 0, from, &at);
            if (!found && n > 1) {
                uint64_t end = from + run + n - 1;
                from += run - n + 1;
                size_t count = (size_t)((end < len ? end : len) - from);
                if (!gather(s, window, from, count)) return -1;
                found = seek_flat(s, window, count, 0, from, &at);
                run = n - 1;
            }
            if (!found) {
                from += run;
                run = piece_iter_next(&it, &p);
            }
        } else {
            size_t count = len - from < WINDOW_BYTES ? (size_t)(len - from) : WINDOW_BYTES;
            if (!gather(s, window, from, count)) return -1;
            found = seek_flat(s, window, count, 0, from, &at);
            if (!found) {
                from += count - n + 1;
                piece_iter_init(&it, s->source->view, from);
                run = piece_iter_next(&it, &p);
            }
        }
        if (found) {
            *out = from + at;
            return found;
        }
    }
    return 0;
}

/* The leftmost match that starts at or after from. False when there is none,
 * and when the search was cancelled, which the meter then says. */
static bool seek(search *s, uint64_t from, uint64_t *out)
{
    if (s->n > s->length || from > s->length - s->n) return false;
    if (s->source->view) return seek_view(s, from, out) > 0;
    size_t at = 0;
    int found = seek_flat(s, s->source->bytes, s->source->length, (size_t)from, 0, &at);
    *out = at;
    return found > 0;
}

/* False when cancelled before the search began. A needle that can match nowhere
 * needs no preparation. */
static bool begin(search *s, const find_source *source, const uint8_t *needle, size_t n,
                  find_options options, const work_ctx *work)
{
    *s = (search){.source = source, .length = source_length(source), .nd = needle, .n = n,
                  .options = options, .before = {.source = source}, .after = {.source = source},
                  .m = {.work = work, .backing = source->view ? piece_view_backing(source->view) : NULL}};
    return !poll_stop(&s->m) && (!n || n > s->length || prepare(s));
}

find_code find_next(const find_source *source, const uint8_t *needle, size_t n, find_options options,
                    uint64_t off, const work_ctx *work, find_match *match)
{
    if (!match) return FIND_ERR_ARGUMENT;
    *match = (find_match){FIND_NONE, FIND_NONE};
    if (!arguments_valid(source, needle, n) || off > source_length(source)) return FIND_ERR_ARGUMENT;
    search s;
    uint64_t at;
    bool found = begin(&s, source, needle, n, options, work) && n && seek(&s, off, &at);
    if (poll_stop(&s.m)) return FIND_CANCELLED;
    if (found) *match = (find_match){at, at + n};
    return FIND_OK;
}

/* False when cancelled, also by emit. */
static bool deliver(search *s, find_visit *v, uint64_t start)
{
    uint64_t end = start + s->n;
    bool shown = v->window_start < v->window_end && start < v->window_end && end > v->window_start;
    if ((shown || v->total == v->wanted) &&
        (poll_fault(&s->m) || !v->emit(v->user, v->total, (find_match){start, end})))
        return false;
    v->total++;
    return true;
}

/* A common letter has a match every few bytes: a seek for each would cost
 * several times as much as the scan. */
static bool count_byte(search *s, const uint8_t *p, size_t n, uint64_t base, find_visit *v)
{
    const __m128i byte = _mm_set1_epi8((char)s->filter.first);
    const __m128i fold = _mm_set1_epi8((char)s->filter.first_fold_bit);
    size_t i = 0;
    for (; n - i >= 16; i += 16) {
        if (charge(&s->m, 32)) return false;
        __m128i x = _mm_loadu_si128((const __m128i *)(const void *)(p + i));
        unsigned mask = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_or_si128(x, fold), byte));
        for (; mask; mask &= mask - 1)
            if (!deliver(s, v, base + i + (unsigned)__builtin_ctz(mask))) return false;
    }
    for (; i < n; i++) {
        if (charge(&s->m, 2)) return false;
        if ((p[i] | s->filter.first_fold_bit) == s->filter.first && !deliver(s, v, base + i)) return false;
    }
    return true;
}

static bool count_bytes(search *s, find_visit *v)
{
    if (!s->source->view) return count_byte(s, s->source->bytes, s->source->length, 0, v);
    piece_iter it;
    piece_iter_init(&it, s->source->view, 0);
    const uint8_t *p;
    size_t n;
    for (uint64_t base = 0; (n = piece_iter_next(&it, &p)); base += n)
        if (!count_byte(s, p, n, base, v)) return false;
    return true;
}

static find_code visit_all(const find_source *source, const uint8_t *needle, size_t n,
                           find_options options, const work_ctx *work, find_visit *v, bool two_way_only)
{
    if (!v) return FIND_ERR_ARGUMENT;
    v->total = 0;
    if (!v->emit || !arguments_valid(source, needle, n)) return FIND_ERR_ARGUMENT;
    search s;
    bool going = begin(&s, source, needle, n, options, work);
    s.two_way = two_way_only;
    if (going && n == 1 && !options.whole_word && !two_way_only) going = count_bytes(&s, v);
    else if (n) {
        uint64_t at;
        for (uint64_t from = 0; going && seek(&s, from, &at); from = at + n) going = deliver(&s, v, at);
    }
    if (going && !poll_stop(&s.m)) return FIND_OK;
    v->total = 0;
    return FIND_CANCELLED;
}

find_code find_all(const find_source *source, const uint8_t *needle, size_t n, find_options options,
                   const work_ctx *work, find_visit *visit)
{
    return visit_all(source, needle, n, options, work, visit, false);
}

#ifdef FIND_TEST_HOOKS
find_code find_test_all_two_way(const find_source *source, const uint8_t *needle, size_t n,
                                find_options options, const work_ctx *work, find_visit *visit)
{
    return visit_all(source, needle, n, options, work, visit, true);
}
#endif
