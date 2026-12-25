/* savectl's UI-thread time (v2-0fv.32, tracked, never blocking): each call of
 * savectl_tick that had something to do, each that had not, savectl_receive and
 * the admission, over saves and reloads on the landed writer.
 *   savectl_bench [saves of 64 KiB] [saves of 16 MiB]
 * (P) The defaults write 200 x 64 KiB + 6 x 16 MiB = 109 MiB, once each. */
#define SAVECTL_REAL_WRITER
#include "../tests/support/savectl_rig.h"

enum { SAMPLES = 1 << 16 };
typedef struct series { const char *what; size_t n; uint64_t ns[SAMPLES]; } series;
static series busy = {.what = "tick, work due"}, quiet = {.what = "tick, none due"},
              receive = {.what = "receive"}, admit = {.what = "save_request"};
static rig_t R;
static buf A;

static void add(series *s, uint64_t t0)
{
    uint64_t t = os_now_ns() - t0;
    if (s->n < SAMPLES) s->ns[s->n++] = t;
}
static int by_value(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static void report(series *s)
{
    if (s->n == 0) return;
    qsort(s->ns, s->n, sizeof s->ns[0], by_value);
    printf("  (M) %-15s n=%-6zu p50 %8.2f us  p99 %8.2f us  max %8.2f us\n", s->what, s->n,
           (double)s->ns[s->n / 2] / 1e3, (double)s->ns[s->n * 99 / 100] / 1e3,
           (double)s->ns[s->n - 1] / 1e3);
    s->n = 0;
}
static void line_of(const char *path, char *out, size_t size)
{
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (f == NULL) return;
    if (fgets(out, (int)size, f) != NULL) out[strcspn(out, "\n")] = '\0';
    fclose(f);
}
static void route(const work_msg *m, void *ud)
{
    (void)ud;
    if (journal_receive(R.log, m)) return;
    uint64_t t = os_now_ns();
    (void)savectl_receive(A.s, m);
    add(&receive, t);
}
/* Turns until the controller is where the caller wants it. */
static void until(savectl_phase want, savectl_outcome outcome)
{
    uint64_t deadline = os_now_ns() + UINT64_C(20000000000);
    while (phase(&A) != want || model(&A).outcome != outcome || savectl_runnable(A.s)) {
        CHECK(os_now_ns() < deadline);
        (void)work_mailbox_drain(R.pool, route, NULL);
        journal_service(R.log);
        bool due = savectl_runnable(A.s);
        uint64_t t = os_now_ns();
        savectl_tick(A.s);
        add(due ? &busy : &quiet, t);
        if (!savectl_runnable(A.s)) os_sleep_ns(20000);
    }
}
static void run(size_t bytes, unsigned saves)
{
    char *text = malloc(bytes + 1);
    CHECK(text != NULL);
    for (size_t i = 0; i < bytes; i++) text[i] = i % 64 == 63 ? '\n' : (char)('a' + i % 26);
    text[bytes] = '\0';
    rig_start(&R);
    buf_open(&R, 0, &A, "bench.txt", text, false);
    free(text);
    for (unsigned i = 0; i < saves; i++) {
        type(&A, "k");
        piece_snapshot *s;
        CHECK(piece_snapshot_take(A.tree, &s) == PIECE_OK);
        file_target t = {.expectation = *savectl_target_identity(A.s)};
        memcpy(t.path, A.path, strlen(A.path));
        savectl_request q = {.snapshot = s, .destination = &t, .displaced_key = A.key, .content_id = A.id};
        uint64_t t0 = os_now_ns();
        savectl_err e = savectl_save_request(A.s, &q);
        add(&admit, t0);
        piece_snapshot_release(s);
        CHECK(e == SAVECTL_OK);
        A.admissions++;
        until(SAVECTL_IDLE_CLEAN, SAVECTL_SAVED);
    }
    printf("%zu KiB, %u saves\n", bytes >> 10, saves);
    report(&busy);
    report(&quiet);
    report(&admit);
    for (int i = 0; i < 3; i++) { /* the tick that lands a reload builds the tree */
        CHECK(savectl_reload(A.s) == SAVECTL_OK);
        savectl_reload_result got;
        uint64_t deadline = os_now_ns() + UINT64_C(20000000000);
        while (savectl_take_reload(A.s, A.next_id + 1, &got) != SAVECTL_OK) {
            CHECK(os_now_ns() < deadline);
            (void)work_mailbox_drain(R.pool, route, NULL);
            uint64_t t = os_now_ns();
            bool due = savectl_runnable(A.s);
            savectl_tick(A.s);
            add(due ? &busy : &quiet, t);
            os_sleep_ns(20000);
        }
        piece_close(A.tree);
        A.tree = got.tree;
        A.id = ++A.next_id;
        A.spent[i] = got.source;
        pump(&R);
    }
    printf("%zu KiB, 3 reloads\n", bytes >> 10);
    report(&busy);
    report(&quiet);
    report(&receive);
    buf_close(&R, 0);
    rig_stop(&R);
}

int main(int argc, char **argv)
{
    char power[32], load[64];
    line_of("/sys/class/power_supply/BAT0/status", power, sizeof power);
    line_of("/proc/loadavg", load, sizeof load);
    printf("savectl_bench (M)[%s] BAT0=%s load=%s\n",
           strcmp(power, "Discharging") == 0 ? "bat" : "AC", power[0] ? power : "none", load);
    run((size_t)64 << 10, argc > 1 ? (unsigned)atoi(argv[1]) : 200);
    run((size_t)16 << 20, argc > 2 ? (unsigned)atoi(argv[2]) : 6);
    return 0;
}
