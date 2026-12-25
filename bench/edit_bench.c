/* One typed key through edit on the real tree, log and journal writer:
 * begin, replace, snapshot, claim, encode, commit, one page-cache append,
 * publication and submit. The image is an unlinked file under build/. */
#include "../tests/journal_fixture.h"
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

int main(void)
{
    static uint64_t ns[SAMPLES];
    stamp();
    work_pool *pool = fixture_pool();
    rig r;
    rig_open(&r, pool, 0);
    REQUIRE(rig_owner(&r) == EDIT_TEST_OWNER);
    edit_fixture f;
    ef_open(&f, NULL, 0, undo_default_cap_bytes(), r.j);
    const uint8_t x = 'x';
    for (size_t i = 0; i < SAMPLES; i++) {
        /* One unit of each kind of maintenance keeps up with one key,
         * outside the sample. */
        bool more;
        ECHECK(edit_maintain(f.edit, 1, 1, 1, &more) == EDIT_OK);
        uint64_t start = os_now_ns();
        ECHECK(edit_replace(f.edit, EDIT_TYPE, (edit_splice){i, 0, &x, 1}, start) == EDIT_OK);
        ef_submit(f.edit);
        ns[i] = os_now_ns() - start;
    }
    uint64_t median = trace_fmt_pct(ns, SAMPLES, 50), tail = trace_fmt_pct(ns, SAMPLES, 99);
    printf("edit_bench: typed key p50=%" PRIu64 " ns p99=%" PRIu64 " ns (n=%d)\n", median, tail, SAMPLES);
    ef_release(&f);
    rig_close(&r);
    work_pool_shutdown(pool);
    free(pool);
    return EXIT_SUCCESS;
}
