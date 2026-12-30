/* Law 2 for recover: the edits of the typing path run inside the live release
 * guard, against real files, and each kind is timed. Making the text and its
 * trees, and the caller's removal of a clean text, are outside.
 *
 * With an argument it prints the time of one append by size instead, which is
 * where RECOVER_APPEND_MAX comes from. */
#include "recover/recover.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { (void)fprintf(stderr, "law2_recover_test.c:%d: FAIL %s\n", \
                                                __LINE__, #x); exit(EXIT_FAILURE); } } while (0)

/* (P) Samples per row: with 1,000 the p99 is the tenth slowest. */
enum { SAMPLES = 1000 };
/* (P) The largest size of the table: 2^21, 32 times the chunk. */
#define TABLE_MAX (UINT64_C(1) << 21)

static char dir_path[] = "build/law2_recover.XXXXXX";
static recover_dir dir;
static uint8_t paste[TABLE_MAX];
static uint64_t took[SAMPLES];

static int by_time(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static void print_times(size_t n)
{
    qsort(took, n, sizeof *took, by_time);
    printf(" p50 %7.1f us  p99 %7.1f us  max %7.1f us\n", (double)took[n / 2] / 1e3,
           (double)took[n * 99 / 100] / 1e3, (double)took[n - 1] / 1e3);
}

static void stamp(void)
{
    char power[32] = "no battery", load[64] = "?";
    FILE *f = fopen("/sys/class/power_supply/BAT0/status", "r");
    if (f != NULL) { CHECK(fscanf(f, "%31s", power) == 1); (void)fclose(f); }
    f = fopen("/proc/loadavg", "r");
    if (f != NULL) { CHECK(fscanf(f, "%63s", load) == 1); (void)fclose(f); }
    printf("law2_recover_test: [%s] load1 %s\n", strcmp(power, "Discharging") == 0 ? "bat" : "AC", load);
}

static piece_reserve *reserve;
static piece_tree *open_text(size_t n)
{
    static uint8_t text[TABLE_MAX];
    memset(text, 'o', sizeof text);
    piece_tree *t;
    CHECK(piece_open_copy(reserve, text, n, &t) == PIECE_OK);
    return t;
}
static void start_text(recover_file *r, size_t n, uint64_t self_contained)
{
    recover_base base = {.path = "/a/file", .use = RECOVER_BASE_RANGES,
                         .id = recover_id_content(n, 0)};
    dir.self_contained = self_contained;
    recover_init(r, &dir, &base);
}
static void end_text(recover_file *r, piece_tree *t)
{
    CHECK(recover_remove(r) == OS_OK);
    piece_close(t);
}

/* One edit through recover_edit, timed. */
static uint64_t one(recover_file *r, const piece_tree *t, uint64_t off, uint64_t old, uint64_t put)
{
    uint64_t from = os_now_ns();
    recover_edit(r, off, old, put, off + put, piece_tree_view(t));
    return os_now_ns() - from;
}

typedef struct row { const char *name; size_t text, put; bool births, ranges; } row;

static bool guarded(const row *w)
{
    recover_file r;
    piece_tree *t = open_text(w->text);
    size_t n = w->put > 100 || w->births ? SAMPLES / 10 : SAMPLES, count = 0, others = 0;
    bool active = true;
    start_text(&r, w->text, w->births ? RECOVER_SELF_CONTAINED_LIMIT : 0);
    CHECK(piece_replace(t, 0, 0, paste, 1) == PIECE_OK);
    if (!w->births) (void)one(&r, t, 0, 0, 1);
    for (size_t i = 0; i < n; i++) {
        uint64_t off = (i * 37) % w->text, put = w->put;
        if (w->ranges) { /* undo of a deletion: runs of BASE come back */
            piece_span back = {0, w->text / 2};
            CHECK(piece_replace_spans(t, off = 0, 0, &back, NULL, 1) == PIECE_OK);
            put = back.len;
        } else if (!w->births) {
            CHECK(piece_replace(t, off, 0, paste, put) == PIECE_OK);
        } else {
            off = 0;
            put = 1;
        }
        size_t other;
        active = active && base_malloc_guard_active();
        base_malloc_guard_begin();
        took[i] = one(&r, t, off, 0, put);
        count += base_malloc_guard_end(&other);
        others += other;
        active = active && base_malloc_guard_active();
        CHECK(r.state == RECOVER_CURRENT);
        if (w->births) CHECK(recover_remove(&r) == OS_OK);
    }
    printf("law2_recover_test: %-34s active=%d count=%zu other=%zu", w->name, (int)active, count, others);
    print_times(n);
    end_text(&r, t);
    return active && count == 0;
}

/* Every size an append could be allowed, with a buffer as large. */
static void table(void)
{
    base_arena_free(&dir.scratch);
    CHECK(base_arena_init(&dir.scratch, (size_t)(2 * TABLE_MAX)) == 0);
    for (uint64_t size = 1; size <= TABLE_MAX; size = size == 1 ? 1024 : size * 2) {
        /* (P) At most 8 MiB a row, and at least eight samples: under 100 MB. */
        size_t n = size >= (UINT64_C(1) << 20) ? 8 : (size_t)((UINT64_C(1) << 23) / size);
        if (n > SAMPLES) n = SAMPLES;
        recover_file r;
        piece_tree *t = open_text(1);
        start_text(&r, 1, 0);
        CHECK(piece_replace(t, 0, 0, paste, 1) == PIECE_OK);
        (void)one(&r, t, 0, 0, 1);
        for (size_t i = 0; i < n; i++) {
            CHECK(piece_replace(t, 0, 0, paste, size) == PIECE_OK);
            took[i] = one(&r, t, 0, 0, size);
            CHECK(r.state == RECOVER_CURRENT);
        }
        printf("append of %8llu B, %4zu times:", (unsigned long long)size, n);
        print_times(n);
        end_text(&r, t);
    }
}

int main(int argc, char **argv)
{
    (void)argv;
    CHECK(mkdir("build", 0700) == 0 || access("build", W_OK) == 0);
    CHECK(mkdtemp(dir_path) != NULL);
    CHECK(piece_reserve_create(&reserve) == PIECE_OK);
    CHECK(recover_dir_open(&dir, dir_path, UINT64_MAX) == OS_OK);
    memset(paste, 'p', sizeof paste);
    stamp();
    bool live = true;
    if (argc > 1) {
        table();
    } else {
        static const row rows[] = {
            {"append, one typed byte", 4096, 1, false, false},
            {"append, a paste of 4 KiB", 4096, 4096, false, false},
            {"append, the largest allowed", 4096, RECOVER_APPEND_MAX - 4096, false, false},
            {"append, BASE comes back", 4096, 0, false, true},
            {"a new file, text of 4 KiB", 4096, 1, true, false},
        };
        for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) live = guarded(&rows[i]) && live;
        /* Refusals, a rebuild's bookkeeping and OFF allocate nothing either. */
        recover_file r;
        piece_tree *t = open_text(16);
        start_text(&r, 16, 0);
        CHECK(piece_replace(t, 0, 0, paste, RECOVER_APPEND_MAX + 1) == PIECE_OK);
        bool active = base_malloc_guard_active();
        base_malloc_guard_begin();
        (void)one(&r, t, 0, 0, RECOVER_APPEND_MAX + 1);
        bool refused = r.state == RECOVER_OFF && r.why == RECOVER_WHY_RECORD;
        (void)one(&r, t, 0, 0, 1);
        size_t count = base_malloc_guard_end(NULL);
        printf("law2_recover_test: %-34s active=%d count=%zu\n", "a record too large, then OFF",
               (int)active, count);
        CHECK(refused);
        live = live && active && count == 0;
        end_text(&r, t);
    }
    recover_dir_close(&dir);
    piece_reserve_destroy(reserve);
    char sub[64];
    (void)snprintf(sub, sizeof sub, "%s/recover", dir_path);
    CHECK(rmdir(sub) == 0 && rmdir(dir_path) == 0);
    return live ? EXIT_SUCCESS : EXIT_FAILURE;
}
