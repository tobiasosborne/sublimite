#include "../tests/support/app_paint_fixture.h"

#include <stdio.h>
#include <stdlib.h>

enum { COLS = 200, ROWS = 60, SAMPLES = 100 }; /* brief geometry; 100 samples resolve p99 */

static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void read_status(const char *path, char *out, size_t size)
{
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)size, f)) out[strcspn(out, "\n")] = '\0';
    fclose(f);
}

int main(void)
{
    char content[COLS * ROWS] = {0};
    for (size_t row = 0; row < ROWS; ++row) {
        /* Fill the text cells with printable ASCII, reserving five for the
         * digit gutter, one for the terminator and one for the typed cell. */
        size_t first = row * (COLS - 6);
        memset(content + first, 'a', COLS - 7);
        content[first + COLS - 7] = '\n';
    }
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 4, content);
    ap_submit(&f);
    char power[32] = "unknown", ac[8] = "?";
    read_status("/sys/class/power_supply/BAT0/status", power, sizeof power);
    read_status("/sys/class/power_supply/AC/online", ac, sizeof ac);
    static const char *names[] = {"typed character", "caret move", "full frame"};
    for (size_t kind = 0; kind < sizeof names / sizeof *names; ++kind) {
        uint64_t elapsed[SAMPLES];
        double start = 0, end = 0;
        assert(getloadavg(&start, 1) == 1);
        for (size_t i = 0; i < SAMPLES; ++i) {
            if (kind == 2) ap_bind(&f);
            if (kind == 0) {
                ap_replace(&f, 0, 0, "X", 1);
            } else {
                ++f.frame.intent.serial;
                f.frame.intent.selection.caret = f.frame.intent.selection.mark = i % 2 ? 0 : COLS;
            }
            f.frame.input_first = f.frame.input_last = 1 + kind * SAMPLES + i;
            uint64_t begin = os_now_ns();
            assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
            app_paint_result r = ap_step(&f);
            elapsed[i] = os_now_ns() - begin;
            assert(r.layout == LAYOUT_READY && r.render == RENDER_OK && r.frame.frame);
            ap_retire(&f);
            if (kind == 0) {
                ap_replace(&f, 0, 1, "", 0);
                f.frame.input_first = f.frame.input_last = 0;
                ap_submit(&f);
            }
        }
        assert(getloadavg(&end, 1) == 1);
        qsort(elapsed, SAMPLES, sizeof *elapsed, compare);
        printf("app_paint %s: p50 %llu ns, p99 %llu ns [AC online %s, BAT0 %s, load1 %.2f–%.2f%s]\n",
               names[kind], (unsigned long long)elapsed[SAMPLES / 2 - 1],
               (unsigned long long)elapsed[SAMPLES * 99 / 100 - 1], ac, power, start, end,
               start > 2.0 || end > 2.0 ? ", non-probative" : "");
    }
    ap_close(&f);
    return 0;
}
