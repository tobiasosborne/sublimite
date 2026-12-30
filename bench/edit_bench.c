/* Edit on the real tree and log: a typed key, and the two undos that could be
 * long: one step of many splices, and one delete of a very large mapped
 * range. A step has at most as many splices as the history keeps by default. */
#include "../tests/support/edit_fixture.h"
#include "trace/trace.h"

#include <inttypes.h>

/* (G) 1000 samples leave ten beyond the p99 rank. */
enum { SAMPLES = 1000 };

static void stamp(void)
{
    char power[32] = "unknown"; /* (P) longer than every kernel status name */
    double load = -1;
    FILE *p = fopen("/sys/class/power_supply/BAT0/status", "r");
    if (p && fgets(power, sizeof power, p)) power[strcspn(power, "\n")] = '\0';
    if (p) fclose(p);
    p = fopen("/proc/loadavg", "r");
    if (!p || fscanf(p, "%lf", &load) != 1) load = -1;
    if (p) fclose(p);
    printf("(M)[%s] load1=%.2f ", strcmp(power, "Discharging") == 0 ? "bat" :
           strcmp(power, "unknown") == 0 ? "unknown" : "AC", load);
}

static bool same_inode(void *ctx, const piece_backing *b)
{
    /* What file's validator costs: one fstat. */
    os_stat now;
    (void)ctx;
    return os_file_stat(&((edit_map *)b->ctx)->file, &now) == OS_OK && now.size == b->len;
}

static void typed_key(void)
{
    static uint64_t ns[SAMPLES];
    edit_fixture f;
    ef_open(&f, NULL, 0, undo_default_cap_bytes());
    const uint8_t x = 'x';
    for (size_t i = 0; i < SAMPLES; i++) {
        /* One unit of each kind of maintenance keeps up with one key,
         * outside the sample. */
        bool more;
        ECHECK(edit_maintain(f.edit, 1, 1, 1, &more) == EDIT_OK);
        uint64_t start = os_now_ns();
        ef_key(f.edit, EDIT_TYPE, (edit_splice){i, 0, &x, 1}, start);
        ns[i] = os_now_ns() - start;
    }
    uint64_t median = trace_fmt_pct(ns, SAMPLES, 50), tail = trace_fmt_pct(ns, SAMPLES, 99);
    stamp();
    printf("edit_bench: typed key p50=%" PRIu64 " ns p99=%" PRIu64 " ns (n=%d)\n", median, tail, SAMPLES);
    ef_close(&f);
}

/* One step and its undo and redo over a sparse mapped file. */
static void one_step(size_t size, const edit_splice *plan, size_t count, const char *what)
{
    edit_fixture f;
    edit_map m;
    em_map_sparse(&m, "text", 4, size);
    em_edit(&f, &m, same_inode);
    uint64_t t0 = os_now_ns();
    ef_plan(f.edit, plan, count, (edit_selection){0});
    uint64_t t1 = os_now_ns();
    ef_undo(f.edit);
    uint64_t t2 = os_now_ns();
    ef_redo(f.edit);
    uint64_t t3 = os_now_ns();
    stamp();
    printf("edit_bench: %s: do %.2f ms, undo %.2f ms, redo %.2f ms\n", what, (double)(t1 - t0) / 1e6,
           (double)(t2 - t1) / 1e6, (double)(t3 - t2) / 1e6);
    ef_close(&f);
    em_unmap(&m);
}

int main(void)
{
    typed_key();
    /* (P) One record a splice and one for the step fill the default history:
     * its cap over 264 B a slot, and 6 B of typed text a splice. */
    size_t most = (undo_default_cap_bytes() - 264) / (264 + 3 + 6);
    edit_splice *plan = malloc(most * sizeof *plan);
    ECHECK(plan);
    for (int part = 6; part >= 0; part -= 3) {
        char what[64];
        const size_t size = (size_t)1 << 30, n = most >> part;
        for (size_t i = 0; i < n; i++) plan[i] = (edit_splice){i * (size / n), 3, (const uint8_t *)"change", 6};
        (void)snprintf(what, sizeof what, "1 GiB mapped, %zu replacements", n);
        one_step(size, plan, n, what);
    }
    free(plan);
    for (int bits = 30; bits <= 36; bits += 3) {
        char what[64];
        const size_t size = (size_t)1 << bits;
        (void)snprintf(what, sizeof what, "2^%d B mapped, all but 2 bytes deleted", bits);
        one_step(size, &(edit_splice){1, size - 2, NULL, 0}, 1, what);
    }
    return EXIT_SUCCESS;
}
