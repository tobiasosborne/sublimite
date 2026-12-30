/* Find latency on warm, generated text. A wrong count fails the bench. */
#include "../tests/find_fixture.h"
#include "trace/trace.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* (E) Short log-like records, enough of them to amortize the timer.
 * (G) scan_bench's sample count and percentile convention. */
enum { RECORDS = 1u << 17, SAMPLES = 20 };
static const uint8_t record[] = "Info  worker entered case Echo, work_state=ready code=ok\n";

typedef struct row {
    const char *name;
    const char *needle;
    find_options options;
    bool adversarial;
} row;

static void stamp(const char *when)
{
    char power[32] = "unknown", load[32] = "unknown";
    FILE *f = fopen("/sys/class/power_supply/BAT0/status", "r");
    if (f) {
        if (fgets(power, sizeof power, f)) power[strcspn(power, "\n")] = '\0';
        fclose(f);
    }
    f = fopen("/proc/loadavg", "r");
    if (f) {
        if (fscanf(f, "%31s", load) != 1) strcpy(load, "unknown");
        fclose(f);
    }
    const char *tag = "unknown";
    if (!strcmp(power, "Discharging")) tag = "bat";
    if (!strcmp(power, "Charging") || !strcmp(power, "Full") || !strcmp(power, "Not charging"))
        tag = "AC";
    printf("(M)[%s] BAT0=%s load1=%s at %s\n", tag, power, load, when);
}

static void fill(uint8_t *text, size_t length, bool adversarial)
{
    if (adversarial) {
        /* (P) Periodic false positives pass the rare 'b' and common 'a'
         * ranks, but no run before 'b' reaches the requested length. */
        const uint8_t period[] = "aAaab";
        for (size_t i = 0; i < length; i++) text[i] = period[i % (sizeof period - 1)];
        return;
    }
    size_t width = sizeof record - 1;
    /* (E) Half and quarter polling quanta express sparse mixed-case hits
     * without a dependency on machine-specific corpus files. */
    for (size_t i = 0; i < length / width; i++) {
        uint8_t *start = text + i * width;
        memcpy(start, record, width);
        if (i % (FIND_POLL_UNITS / 2) == 0) memcpy(start, "ERROR", sizeof "ERROR" - 1);
        else if (i % (FIND_POLL_UNITS / 4) == 0) memcpy(start, "ErRoR", sizeof "ErRoR" - 1);
    }
}

static bool show(void *user, uint64_t number, find_match match)
{
    (void)number;
    (void)match;
    ++*(size_t *)user;
    return true;
}

int main(void)
{
    const row rows[] = {
        {"newline", "\n", {0}, false},
        {"fold_dense_byte", "e", {.fold_ascii=true}, false},
        {"sparse_exact", "ERROR", {0}, false},
        {"sparse_fold", "ERROR", {.fold_ascii=true}, false},
        {"sparse_fold_word", "ERROR", {.fold_ascii=true,.whole_word=true}, false},
        {"periodic_exact_miss", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab", {0}, true},
        {"periodic_fold_miss", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaab", {.fold_ascii=true}, true}
    };
    size_t length = RECORDS * (sizeof record - 1);
    uint8_t *text = malloc(length);
    if (!text) return 1;
    find_source source = {text, length, NULL};
    stamp("start");
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        const row *r = &rows[i];
        fill(text, length, r->adversarial);
        size_t n = strlen(r->needle);
        static find_result want;
        find_model_all(text, length, (const uint8_t *)r->needle, n, r->options, &want);
        /* (E) Four KiB of text on the screen, whose matches are handed out. */
        size_t shown = 0;
        find_visit visit = {.window_start = length / 2, .window_end = length / 2 + 4096, .wanted = FIND_NONE,
                            .emit = show, .user = &shown};
        uint64_t ns[SAMPLES];
        for (size_t j = 0; j < SAMPLES; j++) {
            uint64_t start = os_now_ns();
            find_code code = find_all(&source, (const uint8_t *)r->needle, n, r->options, NULL, &visit);
            ns[j] = os_now_ns() - start;
            if (code != FIND_OK || visit.total != want.total) {
                fprintf(stderr, "find_bench: wrong result in %s\n", r->name);
                free(text);
                return 1;
            }
        }
        uint64_t p50 = trace_fmt_pct(ns, SAMPLES, 50), p99 = trace_fmt_pct(ns, SAMPLES, 99);
        printf("%-24s p50=%" PRIu64 " ns p99=%" PRIu64 " ns bytes=%zu samples=%zu hits=%" PRIu64 "\n",
               r->name, p50, p99, length, (size_t)SAMPLES, want.total);
    }
    stamp("end");
    free(text);
    return 0;
}
