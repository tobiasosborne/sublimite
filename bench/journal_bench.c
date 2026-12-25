/* Journal writer bench (v2-0fv.28, measurement 1 of A35): how long does a key
 * wait for its append, at a typist's pace, through the real writer? And what
 * does the one-page literal limit cost a checkpoint? And how long after a key is
 * a text of JOURNAL_SELF_CONTAINED_LIMIT durable by value (v2-0fv.30)? Prints observations and
 * exits 0; docs/decisions/v2-0fv.28.md reads them.
 *
 *   journal_bench [--idle S] [--capped S] [--fsync S] [--checkpoint RUNS]
 *                 [--small RUNS] [--move MIB] [--cap-mib MIB]
 *
 * Each option replaces the default set by the arms named. --move, never in the
 * default set: how long typing waits while an image of MIB moves into memory
 * (v2-a9c), read from the page cache, and back to the disk. --capped: a child
 * writes 200 MiB/s. --fsync: a child writes one page and syncs it, in a loop.
 * The bench owns its children: they die with it and it reaps them. Every byte
 * it or a child writes is counted before it is written; at the cap the arm
 * ends (A36). */
#include "../tests/journal_fixture.h"

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>

#define MS UINT64_C(1000000)
#define SEC UINT64_C(1000000000)
#define MIB (UINT64_C(1) << 20)
/* (P) 120 words/min x 5 characters / 60 s = 10 keys/s, a fast typist. (G) The
 * gap is uniform in [50, 150) ms, so keys do not lock onto the 1 s barrier. */
#define GAP_MIN_NS (50u * MS)
#define GAP_SPAN_NS (100u * MS)
/* (G) v1's barrier policy: 64 KiB or 1 s of unsynced text, the first of both.
 * At 41 B a key the second always comes first here. */
#define SYNC_NS SEC
/* (G) Brief, measurement 1. */
#define CAPPED_RATE (200u * MIB)
/* (P) 1.3 s of the capped rate: the child rewrites this span in place, so a
 * run needs 256 MiB of disk space, not its byte total. */
#define CHILD_FILE (256u * MIB)
#define CHILD_WRITE MIB
/* (G) Reach steady writeback before the first key. */
#define WARM_NS (3u * SEC)
/* (G) Under the 20 GiB of the bead with room for one repeat of a lost arm. */
#define CAP_MIB_DEFAULT 9000u
#define MAX_KEYS 20000u
/* (E) A synced page rewrite on ext4: the page, and a journal commit of a
 * descriptor, the inode's block and a commit block. */
#define FSYNC_COST (4u * JOURNAL_PAGE_BYTES)

typedef enum load { LOAD_IDLE, LOAD_CAPPED, LOAD_FSYNC } load;
static const char *const load_names[] = {"idle", "writer 200 MiB/s", "page+fsync loop"};
typedef struct shared { _Atomic uint64_t bytes, loops; } shared;
static shared *counts;
static uint64_t cap;
static uint64_t samples[MAX_KEYS];
static work_pool *pool;

static void read_line(const char *path, char *out, size_t size)
{
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)size, f)) out[strcspn(out, "\n")] = '\0';
    fclose(f);
}

static void stamp(const char *what)
{
    char power[32], loads[64], when[32];
    read_line("/sys/class/power_supply/BAT0/status", power, sizeof power);
    read_line("/proc/loadavg", loads, sizeof loads);
    time_t now = time(NULL);
    struct tm tm;
    strftime(when, sizeof when, "%F %T", localtime_r(&now, &tm));
    printf("(M)[%s] %s %s: BAT0=%s load=%s\n", strcmp(power, "Discharging") == 0 ? "bat" : "AC", when, what,
           power[0] ? power : "unknown", loads);
}

/* Counts n before it is written. False at the cap. */
static bool may_write(uint64_t n)
{
    if (atomic_fetch_add(&counts->bytes, n) + n <= cap) return true;
    atomic_fetch_sub(&counts->bytes, n);
    return false;
}

static _Noreturn void child_main(load kind, int fd)
{
    static uint8_t block[CHILD_WRITE];
    memset(block, 0x5a, sizeof block);
    uint64_t start = os_now_ns(), sent = 0;
    for (;;) {
        size_t n = kind == LOAD_CAPPED ? sizeof block : JOURNAL_PAGE_BYTES;
        if (!may_write(kind == LOAD_CAPPED ? n : FSYNC_COST)) _exit(0);
        off_t at = kind == LOAD_CAPPED ? (off_t)(sent % CHILD_FILE) : 0;
        if (pwrite(fd, block, n, at) != (ssize_t)n) _exit(1);
        sent += n;
        atomic_fetch_add(&counts->loops, 1);
        if (kind == LOAD_FSYNC) {
            if (fsync(fd) != 0) _exit(1);
            continue;
        }
        /* Start writeback at once, so the rate reaches the disk and rewritten
         * pages are not merely dirtied again in memory. */
        (void)sync_file_range(fd, at, (off_t)n, SYNC_FILE_RANGE_WRITE);
        uint64_t due = start + sent * SEC / CAPPED_RATE, now = os_now_ns();
        if (due > now) os_sleep_ns(due - now);
    }
}

static pid_t child_start(load kind)
{
    if (kind == LOAD_IDLE) return -1;
    int fd = fixture_file();
    fflush(stdout);
    pid_t parent = getpid(), pid = fork();
    if (pid == 0) {
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(1);
        child_main(kind, fd);
    }
    close(fd);
    return pid;
}

static void child_stop(pid_t pid)
{
    if (pid <= 0) return;
    (void)kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

static int by_value(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static double us(uint64_t ns) { return (double)ns / 1e3; }

/* Keys for seconds, one buffer, as a UI loop would run them: the time of a key
 * is payload, encode, append and publication, from begin to final. */
static void typing(load kind, unsigned seconds)
{
    rig r;
    size_t n = 0;
    uint64_t before = atomic_load(&counts->bytes), seed = 0x9e3779b97f4a7c15u;
    atomic_store(&counts->loops, 0);
    rig_open(&r, pool, 0);
    uint64_t owner = rig_owner(&r);
    stamp(load_names[kind]);
    pid_t child = child_start(kind);
    os_sleep_ns(kind == LOAD_IDLE ? 0 : WARM_NS);
    uint64_t start = os_now_ns(), next_sync = start + SYNC_NS, barriers = 0;
    journal_position last = {0};
    journal_request *pending = NULL;
    int gone = 0;
    while (n < MAX_KEYS && os_now_ns() - start < seconds * SEC) {
        /* Only keys typed beside a living child count. */
        if (child > 0 && waitpid(child, &gone, WNOHANG) == child) {
            printf("  the child ended (%s)\n", gone ? "ERROR" : "byte cap");
            child = -1;
            break;
        }
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        os_sleep_ns(GAP_MIN_NS + seed % GAP_SPAN_NS);
        if (!may_write(41)) break;
        uint64_t t = os_now_ns();
        journal_request *q = key(&r, owner, n, 'k');
        samples[n++] = os_now_ns() - t;
        last = journal_request_result(q).position;
        journal_request_release(q);
        rig_turn(&r);
        if (pending && journal_request_result(pending).status != JOURNAL_WAIT) {
            journal_request_release(pending);
            pending = NULL;
            barriers++;
        }
        if (!pending && os_now_ns() >= next_sync && may_write(JOURNAL_PAGE_BYTES)) {
            REQUIRE(journal_sync(r.j, NULL, last, &pending) == JOURNAL_OK);
            next_sync = os_now_ns() + SYNC_NS;
            rig_turn(&r);
        }
    }
    double elapsed = (double)(os_now_ns() - start) / 1e9;
    uint64_t loops = atomic_load(&counts->loops);
    child_stop(child);
    if (pending) (void)rig_finish(&r, pending);
    journal_append_cost cost = journal_writer_append_cost(r.j);
    rig_close(&r);
    if (!n) return;
    qsort(samples, n, sizeof samples[0], by_value);
    size_t slow = 0, ms1 = 0;
    for (size_t i = 0; i < n; i++) {
        slow += samples[i] > JOURNAL_SLOW_APPEND_NS;
        ms1 += samples[i] > MS;
    }
    printf("  keys=%zu in %.0f s, barriers=%llu, child writes=%llu\n", n, elapsed,
           (unsigned long long)barriers, (unsigned long long)loops);
    printf("  key: p50=%.1f us p90=%.1f us p99=%.1f us p99.9=%.1f us max=%.1f us; >1 ms: %zu, >8 ms: %zu\n",
           us(samples[n / 2]), us(samples[n * 9 / 10]), us(samples[n * 99 / 100]), us(samples[n * 999 / 1000]),
           us(samples[n - 1]), ms1, slow);
    printf("  the writer's own count over all its records: >8 ms: %llu, longest %.1f us\n",
           (unsigned long long)cost.slow, us(cost.longest_ns));
    printf("  bytes written: %.1f MiB\n", (double)(atomic_load(&counts->bytes) - before) / (double)MIB);
    stamp("end");
}

/* What JOURNAL_LITERAL_LIMIT costs: records and UI writes per MiB, and the
 * rate at which an idle UI appends one checkpoint, one record a turn. */
static void checkpoints(unsigned runs)
{
    static uint8_t text[64u * MIB];
    for (size_t i = 0; i < sizeof text; i++) text[i] = (uint8_t)(i * 31 >> 3);
    piece_reserve *reserve;
    piece_tree *t;
    piece_snapshot *s;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    REQUIRE(piece_open_copy(reserve, text, sizeof text, &t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(t, &s) == PIECE_OK);
    stamp("checkpoint of 64 MiB, idle");
    for (unsigned i = 0; i < runs && may_write(sizeof text + sizeof text / 100); i++) {
        rig r;
        rig_open(&r, pool, 0);
        uint64_t owner = rig_owner(&r), turns = 0, ui = 0;
        journal_request *q = NULL;
        uint64_t start = os_now_ns();
        REQUIRE(journal_checkpoint_request(r.j, owner, s, (journal_checkpoint_goal){.current_id = 1}, NULL,
                                           NULL, NULL, &q) == JOURNAL_OK);
        while (journal_request_result(q).status == JOURNAL_WAIT) {
            uint64_t from = os_now_ns();
            rig_turn(&r);
            ui += os_now_ns() - from;
            turns++;
            if (!journal_runnable(r.j)) os_sleep_ns(1000);
        }
        uint64_t took = os_now_ns() - start;
        journal_result got = journal_request_result(q);
        journal_request_release(q);
        double mib = (double)sizeof text / (double)MIB;
        /* (P) one sequence number and one write call per record. */
        printf("  run %u: %.1f records and UI writes per MiB, overhead %.2f %%, %.0f MiB/s, "
               "%.2f us a turn, UI busy %.0f %%\n", i, (double)got.position.sequence / mib,
               100.0 * ((double)(got.position.file_end - 32) / (double)sizeof text - 1),
               mib / ((double)took / 1e9), us(ui) / (double)turns, 100.0 * (double)ui / (double)took);
        rig_close(&r);
    }
    piece_snapshot_release(s);
    piece_close(t);
    piece_reserve_destroy(reserve);
}

/* Calls again until the image is where it should be. Keys wait as long, and
 * one call of the UI thread must not take that long itself. */
static void moving(rig *r, bool back, double size)
{
    stamp(back ? "the image moves back to the disk" : "the image moves into memory");
    uint64_t start = os_now_ns(), longest = 0;
    for (;;) {
        uint64_t from = os_now_ns();
        journal_err e = back ? journal_to_disk(r->j, 0) : journal_to_memory(r->j);
        if (e == JOURNAL_WAIT) rig_turn(r);
        uint64_t took = os_now_ns() - from;
        if (took > longest) longest = took;
        if (e == JOURNAL_OK) break;
        REQUIRE(e == JOURNAL_WAIT);
        if (!journal_runnable(r->j)) os_sleep_ns(20000);
    }
    double took = (double)(os_now_ns() - start) / 1e9;
    printf("  image of %.1f MiB: typing waits %.1f ms (%.0f MiB/s), longest UI turn %.1f us\n",
           size, took * 1e3, size / took, us(longest));
}

static void move(unsigned mib)
{
    static uint8_t text[JOURNAL_LITERAL_LIMIT];
    memset(text, 'm', sizeof text);
    rig r;
    rig_open(&r, pool, 0);
    uint64_t owner = rig_owner(&r), at = 0;
    for (; at < mib * MIB; at += sizeof text) {
        if (!may_write(8 + JOURNAL_HEADER_BYTES + sizeof text)) return;
        journal_command *c = key_begin(&r, owner, sizeof text);
        fill_insert(c, at, text, sizeof text);
        journal_request_release(journal_command_final(c));
    }
    struct stat st;
    REQUIRE(fstat(r.fd, &st) == 0);
    double size = (double)st.st_size / (double)MIB;
    os_dir dir;
    REQUIRE(os_dir_open(&dir, "build") == OS_OK);
    journal_writer_name(r.j, &dir, "journal-bench-move", (os_identity){0});
    moving(&r, false, size);
    if (may_write((uint64_t)st.st_size + JOURNAL_PAGE_BYTES)) {
        moving(&r, true, size);
        REQUIRE(unlink("build/journal-bench-move") == 0);
    }
    stamp("after");
    rig_close(&r);
}

/* From the edit's record to the durable COMMIT of the checkpoint it calls for,
 * with a key every millisecond between the literals: (P) 100 times the typist
 * above, whose gaps are longer than all of this takes. A tracked number; the limit does not come from it. */
static void small_texts(unsigned runs)
{
    static uint8_t text[JOURNAL_SELF_CONTAINED_LIMIT];
    for (size_t i = 0; i < sizeof text; i++) text[i] = (uint8_t)(i * 31 >> 3);
    piece_reserve *reserve;
    piece_tree *t;
    piece_snapshot *s;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    REQUIRE(piece_open_copy(reserve, text, sizeof text, &t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(t, &s) == PIECE_OK);
    stamp("text at the self-contained limit, under typing");
    size_t n = 0, keys = 0;
    uint64_t visible = 0, longest = 0;
    for (; n < runs && n < MAX_KEYS && may_write(sizeof text + sizeof text / 50); n++) {
        rig r;
        rig_open(&r, pool, 0);
        uint64_t owner = rig_owner(&r);
        uint64_t start = os_now_ns(), next = start + MS;
        journal_request *q = NULL, *y = NULL;
        journal_request_release(key(&r, owner, 0, 'k'));
        REQUIRE(journal_checkpoint_request(r.j, owner, s, (journal_checkpoint_goal){.current_id = 1}, NULL,
                                           NULL, NULL, &q) == JOURNAL_OK);
        for (;;) {
            rig_turn(&r);
            if (!y && journal_request_result(q).status != JOURNAL_WAIT) {
                visible += os_now_ns() - start;
                REQUIRE(journal_sync(r.j, NULL, journal_request_result(q).position, &y) == JOURNAL_OK);
            }
            if (y && journal_request_result(y).status != JOURNAL_WAIT) break;
            uint64_t now = os_now_ns();
            if (now >= next) {
                journal_request_release(key(&r, owner, 0, 'k'));
                uint64_t took = os_now_ns() - now;
                if (took > longest) longest = took;
                next = now + MS;
                keys++;
            }
            if (!journal_runnable(r.j)) os_sleep_ns(MS / 10);
        }
        samples[n] = os_now_ns() - start;
        journal_request_release(q);
        journal_request_release(y);
        rig_close(&r);
    }
    if (n) {
        qsort(samples, n, sizeof samples[0], by_value);
        printf("  %zu runs, %zu keys meanwhile, longest %.1f us; visible after %.2f ms (mean); durable p50=%.2f ms "
               "p99=%.2f ms max=%.2f ms\n", n, keys, us(longest), us(visible) / (double)n / 1e3,
               us(samples[n / 2]) / 1e3, us(samples[n * 99 / 100]) / 1e3, us(samples[n - 1]) / 1e3);
    }
    piece_snapshot_release(s);
    piece_close(t);
    piece_reserve_destroy(reserve);
}

int main(int argc, char **argv)
{
    /* (P) At 10 keys/s 40 s is 400 keys, and (40 + 3) s x 200 MiB/s is 8.4 GiB;
     * 400 s is 4,000 keys, so that 1 in 1,000 is four events. */
    unsigned idle = 60, capped = 40, looped = 400, runs = 3, small = 40, moved = 0, cap_mib = CAP_MIB_DEFAULT;
    bool chosen = false;
    for (int i = 1; i + 1 < argc; i += 2) {
        unsigned v = (unsigned)strtoul(argv[i + 1], NULL, 10);
        if (strcmp(argv[i], "--cap-mib") == 0) {
            cap_mib = v;
            continue;
        }
        if (!chosen) idle = capped = looped = runs = small = 0;
        chosen = true;
        if (strcmp(argv[i], "--idle") == 0) idle = v;
        else if (strcmp(argv[i], "--capped") == 0) capped = v;
        else if (strcmp(argv[i], "--fsync") == 0) looped = v;
        else if (strcmp(argv[i], "--checkpoint") == 0) runs = v;
        else if (strcmp(argv[i], "--move") == 0) moved = v;
        else if (strcmp(argv[i], "--small") == 0) small = v;
    }
    cap = cap_mib * MIB;
    counts = mmap(NULL, sizeof *counts, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    REQUIRE(counts != MAP_FAILED);
    pool = fixture_pool();
    if (idle) typing(LOAD_IDLE, idle);
    if (capped) typing(LOAD_CAPPED, capped);
    if (looped) typing(LOAD_FSYNC, looped);
    if (runs) checkpoints(runs);
    if (moved) move(moved);
    if (small) small_texts(small);
    printf("total bytes written: %.1f MiB of a %u MiB cap\n",
           (double)atomic_load(&counts->bytes) / (double)MIB, cap_mib);
    return 0;
}
