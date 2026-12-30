/* A search can be stopped at every poll and then says nothing, and its work
 * stays in proportion to the text. */
#include "find_fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "find_cancel_test:%d: %s\n", __LINE__, #c); exit(1); \
} } while (0)

static const find_options plain;

/* Stands between the search and its worker. */
typedef struct probe {
    size_t polls, cancel_at;
    struct job *job;
} probe;

typedef struct job {
    probe probe;
    os_mutex mutex;
    os_cond changed;
    bool searching, resume;
    find_source source;
    find_code code;
    find_result result;
} job;

static size_t seeks, runs;

void __real_piece_iter_init(piece_iter *it, const piece_view *view, uint64_t off);
void __wrap_piece_iter_init(piece_iter *it, const piece_view *view, uint64_t off)
{
    seeks++;
    __real_piece_iter_init(it, view, off);
}

size_t __real_piece_iter_next(piece_iter *it, const uint8_t **bytes);
size_t __wrap_piece_iter_next(piece_iter *it, const uint8_t **bytes)
{
    runs++;
    return __real_piece_iter_next(it, bytes);
}

bool __real_work_should_stop(const work_ctx *ctx);
bool __wrap_work_should_stop(const work_ctx *ctx)
{
    probe *p = ctx->arg;
    p->polls++;
    if (!p->job) return p->cancel_at && p->polls >= p->cancel_at;
    /* (P) The first poll is before the search. Hold the second, inside it, until
     * the owner has cancelled the worker's job. */
    if (p->polls == 2) {
        job *j = p->job;
        os_mutex_lock(&j->mutex);
        j->searching = true;
        os_cond_signal(&j->changed);
        while (!j->resume) os_cond_wait(&j->changed, &j->mutex);
        os_mutex_unlock(&j->mutex);
    }
    return __real_work_should_stop(ctx);
}

static void run_find(work_ctx *ctx)
{
    job *j = ((probe *)ctx->arg)->job;
    j->code = find_result_run(find_all, &j->source, (const uint8_t *)"aba", 3, plain, ctx, &j->result);
}

static void real_worker(void)
{
    static uint8_t text[FIND_POLL_UNITS];
    memset(text, 'a', sizeof text);
    static job j;
    j.probe.job = &j;
    j.source = (find_source){.bytes = text, .length = sizeof text};
    CHECK(os_mutex_init(&j.mutex) == OS_OK && os_cond_init(&j.changed) == OS_OK);
    work_pool pool;
    CHECK(work_pool_init(&pool, 1, 0) == 0);
    work_handle h = work_submit(&pool, (work_job){run_find, &j.probe, 0, WORK_BULK});
    CHECK(h.epoch != 0);
    os_mutex_lock(&j.mutex);
    while (!j.searching) os_cond_wait(&j.changed, &j.mutex);
    work_cancel(&pool, h);
    CHECK(!work_handle_finished(&pool, h));
    j.resume = true;
    os_cond_signal(&j.changed);
    os_mutex_unlock(&j.mutex);
    work_pool_shutdown(&pool);
    CHECK(j.probe.polls >= 2 && j.code == FIND_CANCELLED && !j.result.total);
    os_cond_destroy(&j.changed);
    os_mutex_destroy(&j.mutex);
}

static void stop_at_each_poll(const find_source *s, const uint8_t *n, size_t nn, find_options options)
{
    static find_result r;
    probe p = {0};
    work_ctx ctx = {.arg = &p};
    CHECK(find_result_run(find_all, s, n, nn, options, &ctx, &r) == FIND_OK);
    size_t polls = p.polls;
    CHECK(polls > 2);
    for (size_t stop = 1; stop <= polls; stop++) {
        p = (probe){.cancel_at = stop};
        CHECK(find_result_run(find_all, s, n, nn, options, &ctx, &r) == FIND_CANCELLED && !r.total);
        CHECK(p.polls <= stop + 1); /* It asks once more at the end. */
    }
    find_match m;
    p = (probe){0};
    CHECK(find_next(s, n, nn, options, 0, &ctx, &m) == FIND_OK);
    polls = p.polls;
    for (size_t stop = 1; stop <= polls; stop++) {
        p = (probe){.cancel_at = stop};
        CHECK(find_next(s, n, nn, options, 0, &ctx, &m) == FIND_CANCELLED);
        CHECK(m.start == FIND_NONE && m.end == FIND_NONE);
    }
}

enum { TEXT = 16384, RUN = 16, NEEDLE = 8192 };
static uint8_t text[TEXT], needle[NEEDLE];

static find_fixture finely_cut(void)
{
    size_t cuts[TEXT / RUN - 1];
    for (size_t i = 0; i < sizeof cuts / sizeof cuts[0]; i++) cuts[i] = (i + 1) * RUN;
    find_fixture f = find_fixture_snapshot(text, TEXT, cuts, sizeof cuts / sizeof cuts[0]);
    CHECK(find_fixture_runs(&f) == TEXT / RUN);
    return f;
}

static void every_poll(void)
{
    static const size_t lengths[] = {1, 40, 502, 2048, NEEDLE};
    for (size_t k = 0; k < sizeof lengths / sizeof lengths[0]; k++) for (unsigned periodic = 0; periodic < 2; periodic++) {
        size_t nn = lengths[k];
        for (size_t i = 0; i < TEXT; i++) text[i] = periodic && i % (nn / 2 + 1) == nn / 2 ? 'b' : 'a';
        memcpy(needle, text, nn);
        if (!periodic && nn > 1) {
            needle[nn / 2 - 1] = 'b';
            memcpy(text + 4096, needle, nn);
        }
        find_fixture f = finely_cut();
        find_source flat = {.bytes = text, .length = TEXT};
        for (unsigned word = 0; word < 2; word++) {
            stop_at_each_poll(&flat, needle, nn, (find_options){.whole_word = word != 0});
            stop_at_each_poll(&f.source, needle, nn, (find_options){.whole_word = word != 0});
        }
        find_fixture_release(&f);
    }
}

/* A long needle walks finely cut text with a reader for each of its halves,
 * and neither goes back. */
static void one_walk(void)
{
    static const find_all_fn engines[] = {find_all, find_test_all_two_way};
    static find_result r;
    for (unsigned periodic = 0; periodic < 2; periodic++) {
        for (size_t i = 0; i < TEXT; i++) text[i] = periodic && i % (NEEDLE / 2) == NEEDLE / 2 - 1 ? 'b' : 'a';
        memcpy(needle, text, NEEDLE);
        if (periodic) text[0] = 'c';
        else {
            needle[NEEDLE / 2 - 1] = 'b';
            memcpy(text + 4096, needle, NEEDLE);
        }
        find_fixture f = finely_cut();
        for (size_t e = 0; e < 2; e++) {
            seeks = runs = 0;
            CHECK(find_result_run(engines[e], &f.source, needle, NEEDLE, plain, NULL, &r) == FIND_OK);
            CHECK(r.total == 1 && r.offsets[0] == (periodic ? NEEDLE / 2 : 4096));
            CHECK(seeks <= 3 && runs <= 3 * (TEXT / RUN + 1));
        }
        find_fixture_release(&f);
    }
}

/* Twice the text, twice the polls: for a needle that nearly matches at every
 * start, and for one that matches at every start but never as a word. */
static void linear(void)
{
    static uint8_t h[1u << 20], n[sizeof h / 4];
    static const find_all_fn engines[] = {find_all, find_test_all_two_way};
    static find_result r;
    for (unsigned word = 0; word < 2; word++) for (size_t e = 0; e < 2; e++) {
        size_t previous = 0;
        for (size_t len = sizeof h / 8; len <= sizeof h; len *= 2) {
            size_t nn = len / 4;
            for (size_t i = 0; i < len; i++) h[i] = i % 2 ? 'A' : 'a';
            memset(n, 'a', nn);
            if (!word) n[nn / 2] = 'b';
            probe p = {0};
            CHECK(find_result_run(engines[e], &(find_source){.bytes = h, .length = len}, n, nn,
                                  (find_options){.fold_ascii = true, .whole_word = word != 0},
                                  &(work_ctx){.arg = &p}, &r) == FIND_OK && !r.total);
            CHECK(p.polls >= len / FIND_POLL_UNITS / 2);
            CHECK(!previous || p.polls <= 2 * previous + 4);
            previous = p.polls;
        }
    }
}

int main(void)
{
    alarm(120); /* (G) A lost start of the worker ends the suite. */
    real_worker();
    every_poll();
    one_walk();
    linear();
    puts("find_cancel_test: ok");
    return 0;
}
