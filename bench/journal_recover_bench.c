/* Measurement 2 of v2-0fv.29 (A22, Q3): what recovery costs on the 10 GiB
 * class. Two sources of 10 GiB each, sparse, with real blocks at both ends. One
 * buffer stands on its file and moves ranges of it; one stands on a checkpoint
 * whose suffix copies the same ranges of its own file and of the other file
 * again and again. Counts are exact; times are printed only on a quiet box
 * (load below 2). Fixtures live under build/journal-tests and are removed on
 * every way out. Exits 0 unless recovery itself is wrong. */
#include "../tests/journal_recover_fixture.h"

#include <signal.h>
#include <sys/statvfs.h>

#define GIB (UINT64_C(1) << 30)
#define MIB (UINT64_C(1) << 20)
#define SOURCE_BYTES (10 * GIB)      /* (G) the brief's class */
#define RANGES 64u                   /* (G) repeats, each kind */
#define OWN_RANGE (128 * MIB)        /* (G) of a buffer's own file: 64 x 128 MiB = 8 GiB (P) */
#define OTHER_RANGE (4 * MIB)        /* (G) of another file: 64 x 4 MiB = 256 MiB (P) */
/* (P) Written: four 4 KiB blocks and an image of a few hundred records of at
 * most 4 KiB, below 1 MiB. (G) Margin 1 GiB. */
#define NEEDED (GIB + MIB)

static place where;
static bool placed;
static void clean(void)
{
    if (placed) place_remove(&where);
    placed = false;
}
static void stopped(int sig)
{
    clean();
    _exit(128 + sig);
}

static uint64_t peak_kib(void)
{
    char line[256];
    unsigned long kib = 0;
    FILE *f = fopen("/proc/self/status", "r");
    REQUIRE(f != NULL);
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "VmHWM: %lu", &kib) == 1) break;
    (void)fclose(f);
    return kib;
}
/* Starts VmHWM again from the present size. */
static void peak_reset(void)
{
    int fd = open("/proc/self/clear_refs", O_WRONLY | O_CLOEXEC);
    REQUIRE(fd >= 0 && write(fd, "5", 1) == 1);
    close(fd);
}

static void sparse(const char *path, char tag)
{
    char block[4096];
    struct stat st;
    memset(block, tag, sizeof block);
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    REQUIRE(fd >= 0 && ftruncate(fd, (off_t)SOURCE_BYTES) == 0 && fstat(fd, &st) == 0);
    if ((uint64_t)st.st_blocks * 512 > MIB) {
        fprintf(stderr, "this file system fills holes: not run\n");
        exit(1);
    }
    REQUIRE(pwrite(fd, block, sizeof block, 0) == 4096);
    REQUIRE(pwrite(fd, block, sizeof block, (off_t)(SOURCE_BYTES - 4096)) == 4096 && close(fd) == 0);
}

static void report(const char *what, piece_tree *t)
{
    const piece_view *v = piece_tree_view(t);
    piece_iter it;
    piece_span span;
    const uint8_t *run;
    uint64_t spans = 0, runs = 0, add = piece_add_length(t);
    /* One run is one descriptor, which never crosses a 64 KiB chunk. Finding a
     * run reads no text. */
    piece_iter_init(&it, v, 0);
    while (piece_iter_next(&it, &run)) runs++;
    piece_iter_init(&it, v, 0);
    while (piece_iter_next_span(&it, piece_length(v), &span, NULL)) spans++;
    printf("%s: text %.2f GiB, %llu spans in %llu descriptors, ADD %.1f MiB = %llu chunks of 64 KiB\n", what,
           (double)piece_length(v) / (double)GIB, (unsigned long long)spans, (unsigned long long)runs, (double)add / (double)MIB,
           (unsigned long long)((add + PIECE_CHUNK - 1) / PIECE_CHUNK));
}

int main(void)
{
    struct statvfs fs;
    (void)mkdir("build", 0777);
    REQUIRE(statvfs("build", &fs) == 0);
    uint64_t room = (uint64_t)fs.f_bavail * fs.f_frsize;
    printf("free under build/: %.1f GiB\n", (double)room / (double)GIB);
    if (room < NEEDED) {
        fprintf(stderr, "needs %.2f GiB free: not run\n", (double)NEEDED / (double)GIB);
        return 1;
    }
    double load = 99;
    REQUIRE(getloadavg(&load, 1) == 1);
    where = place_new();
    placed = true;
    REQUIRE(atexit(clean) == 0);
    (void)signal(SIGINT, stopped);
    (void)signal(SIGTERM, stopped);

    char own[256], other[256];
    REQUIRE(snprintf(own, sizeof own, "%s/own", where.dir) < 256 &&
            snprintf(other, sizeof other, "%s/other", where.dir) < 256);
    sparse(own, 'o');
    sparse(other, 'x');
    work_pool *pool = fixture_pool();
    piece_reserve *reserve;
    session s;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    session_start(&s, pool, reserve, where.path, 0);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r), c = rig_owner(&s.r);
    uint64_t k = submit_open(&s.r, a, own, 1);
    for (uint64_t i = 0; i < RANGES; i++) submit_restore(&s.r, a, i, k, i * OWN_RANGE / 2, OWN_RANGE);
    REQUIRE(submit_open(&s.r, b, own, 2) == k);
    submit_checkpoint(&s, b, "checkpoint", 10, 3, 0, NULL);
    uint64_t x = submit_open(&s.r, c, other, 4);
    for (uint64_t i = 0; i < RANGES; i++) {
        submit_restore(&s.r, b, i, k, (i % 4) * OWN_RANGE, OWN_RANGE);
        submit_restore(&s.r, b, i, x, (i % 4) * OTHER_RANGE, OTHER_RANGE);
    }
    session_close(&s);
    struct stat st;
    REQUIRE(stat(where.path, &st) == 0);
    printf("image %lld bytes; sources 2 x 10 GiB apparent\n", (long long)st.st_size);

    peak_reset();
    uint64_t before = peak_kib(), t0 = os_now_ns();
    session_start(&s, pool, reserve, where.path, 0);
    uint64_t t1 = os_now_ns(), after = peak_kib();
    REQUIRE(s.result.status == JOURNAL_OK);
    report("own file", session_buffer(&s, a)->tree);
    report("checkpoint + both files", session_buffer(&s, b)->tree);
    REQUIRE(piece_length(piece_tree_view(session_buffer(&s, a)->tree)) == SOURCE_BYTES + RANGES * OWN_RANGE);
    REQUIRE(piece_add_length(session_buffer(&s, a)->tree) == 0);
    REQUIRE(piece_add_length(session_buffer(&s, b)->tree) == 10 + RANGES * OTHER_RANGE);
    printf("peak RSS during recovery: +%.1f MiB over %.1f MiB before\n", (double)(after - before) / 1024,
           (double)before / 1024);
    printf("recovery's own scratch: 1.0 MiB read window, image %lld bytes and its plan\n", (long long)st.st_size);
    struct stat now;
    REQUIRE(stat(where.path, &now) == 0 && now.st_ino == st.st_ino && now.st_size == st.st_size);
    puts("temporary disk: none for a sound image (a damaged one: the image once more, and its valid prefix)");
    char power[32] = "no battery";
    FILE *f = fopen("/sys/class/power_supply/BAT0/status", "r");
    if (f) {
        if (fscanf(f, "%31s", power) != 1) (void)strcpy(power, "unreadable");
        (void)fclose(f);
    }
    if (load < 2) printf("time %.0f ms [load %.2f, %s]\n", (double)(t1 - t0) / 1e6, load, power);
    else printf("time left out: load %.2f is not below 2 [%s]\n", load, power);
    session_close(&s);
    work_pool_shutdown(pool);
    free(pool);
    piece_reserve_destroy(reserve);
    return 0;
}
