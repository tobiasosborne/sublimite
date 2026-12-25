/* Journal append latency bench (bead v2-0fv.28, stage 1). How long can one
 * os_file_pwrite_once of a one-byte INSERT record hold the UI thread, idle
 * and while another process keeps the disk in writeback? Prints
 * observations and exits 0; docs/decisions/v2-0fv.28-append.md reads them.
 *
 *   journal_append_bench [--idle] [--loaded] [--typing RUNS] [--rate MIB]
 *                        [--buffered] [--arm NAME]...
 *
 * No option: every arm, idle and loaded, at the probe and burst paces
 * (28 minutes with quiet waits, M 2026-12-25). --typing RUNS: loaded runs at a typist's pace.
 * --rate MIB: cap the writer at MIB per second (default: uncapped).
 * --buffered: the writer leaves writeback to the kernel's dirty limits.
 *
 * Each cell samples the kernel wait channel of the appending thread from a
 * second thread, so a long append carries the name of the function it slept
 * in. Links L0 only: the record bytes are a fixed 41 B image, because the
 * cost under test is the write, not the encoder. */
#include "os/os.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define DIR_PATH "build/journal-append-bench"
#define MS UINT64_C(1000000)
#define SEC UINT64_C(1000000000)

/* (P) 32 B header + 8 B destination + 1 B literal. */
#define RECORD_BYTES 41u
/* (G) v1's barrier policy at the pin: 64 KiB or 1 s, whichever is first. */
#define SYNC_BYTES (64u * 1024u)
#define SYNC_NS SEC
/* (G) Probe pace: any blocking window longer than 2 ms meets a key. */
#define PROBE_GAP_NS (2u * MS)
/* (P) Typing pace: 120 words/min x 5 characters / 60 s = 10 keys/s, a fast
 * typist. (G) The gap is uniform in [50, 150) ms so that keys do not lock
 * onto the phase of the 1 s barrier. */
#define TYPING_GAP_NS (100u * MS)
/* (G) The brief caps a writer run at 60 s: 5 s to reach steady writeback,
 * then either 20 s + 5 s or 54 s of appends, and 1 s of slack. The probe
 * is 20 s, not 50 s, because an uncapped writer costs the SSD about 5 GB
 * for each second (M, first run of this bench). */
#define WRITER_MAX_S 60u
#define WARM_NS (5u * SEC)
#define PROBE_NS (20u * SEC)
#define BURST_NS (5u * SEC)
#define TYPING_NS (54u * SEC)
/* (G) The brief's bounds: a 2 GiB writer file, load1 below 2, 5 minutes. */
#define WRITER_BYTES (UINT64_C(2) << 30)
#define QUIET_LOAD 2.0
#define QUIET_WAIT_NS (300u * SEC)
/* (P) 5 s of burst at 625 ns an append; a faster cell stops when it is full. */
#define MAX_SAMPLES 8000000u
/* (G) A wait is sampled once an append is 200 us old, then every 50 us: at
 * least 16 samples in any append of 1 ms, (1000 - 200) / 50. */
#define SAMPLE_AFTER_NS 200000u
#define SAMPLE_EVERY_NS 50000u
/* (P) 40 s of uninterrupted blocking at one sample per 50 us. */
#define MAX_TICKS 800000u
#define MAX_EVENTS 65536u
#define MAX_SYNCS 65536u
#define MAX_NAMES 64u

typedef enum layout { LAYOUT_APPEND, LAYOUT_ZEROED, LAYOUT_FALLOCATED, LAYOUT_MAPPED, LAYOUT_MEMFD } layout;
typedef enum barrier { BARRIER_NONE, BARRIER_FDATASYNC, BARRIER_RANGE, BARRIER_SECOND_FD, BARRIER_COPY } barrier;
typedef enum pace { PACE_PROBE, PACE_BURST, PACE_TYPING } pace;
typedef struct arm { const char *name; layout layout; barrier barrier; } arm;

static const arm arms[] = {
    {"1-append+fdatasync", LAYOUT_APPEND, BARRIER_FDATASYNC},
    {"2-append-nosync", LAYOUT_APPEND, BARRIER_NONE},
    {"3-zeroed+fdatasync", LAYOUT_ZEROED, BARRIER_FDATASYNC},
    {"3f-fallocated+fdatasync", LAYOUT_FALLOCATED, BARRIER_FDATASYNC},
    {"4-append+sync_file_range", LAYOUT_APPEND, BARRIER_RANGE},
    {"4d-append+second-fd", LAYOUT_APPEND, BARRIER_SECOND_FD},
    {"5-tmpfs", LAYOUT_MEMFD, BARRIER_NONE},
    /* Not in the brief's five: the comparison A22 names for a failed tail,
     * and the floor made durable by a worker, so that both are measured. */
    {"6-zeroed+map+fdatasync", LAYOUT_MAPPED, BARRIER_FDATASYNC},
    {"7-tmpfs+worker-copy", LAYOUT_MEMFD, BARRIER_COPY},
};
#define ARMS (sizeof arms / sizeof arms[0])

typedef struct tick { uint64_t at; uint16_t ui, sync; char jbd2; } tick;
typedef struct event { uint64_t at, ns; long slept, preempted; } event;
typedef struct span { uint64_t from, to; } span;

static uint32_t samples[MAX_SAMPLES];
static tick ticks[MAX_TICKS];
static event events[MAX_EVENTS];
static span syncs[MAX_SYNCS];
static uint64_t sync_ns[MAX_SYNCS];
static char names[MAX_NAMES][64];
static size_t name_count, tick_count, event_count, sync_count;

static os_file journal_fd = OS_FILE_INIT, sync_fd = OS_FILE_INIT;
static uint8_t *mapping;
static const arm *cur;
static _Atomic uint64_t call_began, written;
static _Atomic long ui_tid, sync_tid;
static _Atomic bool stopping;
static _Atomic unsigned foreign_ticks, monitor_ticks;
static _Atomic uint64_t dirty_max, writeback_max, writeback_sum;
static pid_t writer = -1;
static uint64_t writer_rate; /* Bytes per second; 0: uncapped. */
static bool writer_buffered;
static _Atomic uint64_t *writer_bytes;
static char jbd2_stat[64];

static void cleanup(void)
{
    if (writer > 0) {
        (void)kill(writer, SIGKILL);
        while (waitpid(writer, NULL, 0) < 0 && errno == EINTR) {}
        writer = -1;
    }
    (void)unlink(DIR_PATH "/journal.bin");
    (void)unlink(DIR_PATH "/writer.bin");
    (void)rmdir(DIR_PATH);
}

/* A bench never blocks (law 1): a missing facility is a note and exit 0. */
static _Noreturn void give_up(const char *what)
{
    printf("journal_append_bench n/a (note: %s: %s)\n", what, strerror(errno));
    cleanup();
    exit(EXIT_SUCCESS);
}

static void read_line(const char *path, char *out, size_t cap)
{
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return;
    if (fgets(out, (int)cap, f)) out[strcspn(out, "\n")] = '\0';
    fclose(f);
}

static double load1(void)
{
    char line[128];
    read_line("/proc/loadavg", line, sizeof line);
    return line[0] ? strtod(line, NULL) : 1e9;
}

static bool ends_with(const char *s, const char *tail)
{
    size_t n = strlen(s), m = strlen(tail);
    return n >= m && strcmp(s + n - m, tail) == 0;
}

/* Compilers, linkers, make and this project's suites, of any user (the
 * process list of tools/run_gate.sh plus our own test binaries). */
static unsigned foreign_builds(void)
{
    static const char *const tools[] = {"make", "gcc", "clang", "cc1", "ld", "ld.bfd", "ld.gold", "as",
                                        "collect2", "clang-18", "gcc-13", "Xvfb"};
    unsigned n = 0;
    DIR *d = opendir("/proc");
    if (!d) return 1; /* Unknown is not quiet. */
    const long self = (long)getpid();
    for (struct dirent *e; (e = readdir(d));) {
        const long pid = strtol(e->d_name, NULL, 10);
        if (pid <= 0 || pid == self || pid == (long)writer) continue;
        char path[64], comm[64];
        snprintf(path, sizeof path, "/proc/%ld/comm", pid);
        read_line(path, comm, sizeof comm);
        bool hit = ends_with(comm, "_test") || ends_with(comm, "_fuzz") || ends_with(comm, "_bench");
        for (size_t i = 0; i < sizeof tools / sizeof tools[0]; i++) hit = hit || strcmp(comm, tools[i]) == 0;
        n += hit;
    }
    closedir(d);
    return n;
}

static bool wait_quiet(void)
{
    const uint64_t deadline = os_now_ns() + QUIET_WAIT_NS;
    while (load1() >= QUIET_LOAD || foreign_builds() > 0) {
        if (os_now_ns() >= deadline) return false;
        os_sleep_ns(SEC);
    }
    return true;
}

static void stamp_box(void)
{
    struct utsname u;
    struct stat st;
    if (uname(&u) != 0 || stat(DIR_PATH, &st) != 0) give_up("stamp");
    char dev[32], line[1024];
    snprintf(dev, sizeof dev, " %u:%u ", major(st.st_dev), minor(st.st_dev));
    printf("kernel %s\n", u.release);
    FILE *f = fopen("/proc/self/mountinfo", "r");
    while (f && fgets(line, sizeof line, f))
        if (strstr(line, dev)) { printf("mount %s", line); break; }
    if (f) fclose(f);
    static const char *const keys[] = {"dirty_ratio", "dirty_background_ratio", "dirty_expire_centisecs",
                                       "dirty_writeback_centisecs"};
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        char path[96];
        snprintf(path, sizeof path, "/proc/sys/vm/%s", keys[i]);
        read_line(path, line, sizeof line);
        printf("%s=%s%s", keys[i], line, i + 1 < sizeof keys / sizeof keys[0] ? " " : "\n");
    }
    /* The filesystem's commit thread, by its name: jbd2/<device>-<inode>. */
    char link[128], target[256], want[64];
    snprintf(link, sizeof link, "/sys/dev/block/%u:%u", major(st.st_dev), minor(st.st_dev));
    const ssize_t n = readlink(link, target, sizeof target - 1);
    if (n <= 0) return;
    target[n] = '\0';
    const char *base = strrchr(target, '/');
    snprintf(want, sizeof want, "jbd2/%.40s-", base ? base + 1 : target);
    DIR *d = opendir("/proc");
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        const long pid = strtol(e->d_name, NULL, 10);
        if (pid <= 0) continue;
        char path[64], comm[64];
        snprintf(path, sizeof path, "/proc/%ld/comm", pid);
        read_line(path, comm, sizeof comm);
        if (strncmp(comm, want, strlen(want)) != 0) continue;
        snprintf(jbd2_stat, sizeof jbd2_stat, "/proc/%ld/stat", pid);
        printf("commit thread %s pid %ld\n", comm, pid);
        break;
    }
    closedir(d);
}

static void stamp_run(const char *row, bool quiet)
{
    char power[32], when[32];
    read_line("/sys/class/power_supply/BAT0/status", power, sizeof power);
    const time_t now = time(NULL);
    struct tm tm;
    strftime(when, sizeof when, "%F %T", localtime_r(&now, &tm));
    printf("(M)[%s] %s run=%s BAT0=%s load1=%.2f %s\n", strcmp(power, "Discharging") == 0 ? "bat" : "AC", when,
           row, power[0] ? power : "unknown", load1(), quiet ? "quiet" : "NON-PROBATIVE (no quiet window)");
    fflush(stdout);
}

/* ---- threads beside the appender ---- */
static uint16_t name_id(const char *s)
{
    for (size_t i = 0; i < name_count; i++)
        if (strcmp(names[i], s) == 0) return (uint16_t)i;
    if (name_count == MAX_NAMES) return MAX_NAMES - 1;
    snprintf(names[name_count], sizeof names[0], "%s", s);
    return (uint16_t)name_count++;
}

static int open_wchan(long tid)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%ld/wchan", tid);
    return open(path, O_RDONLY | O_CLOEXEC);
}

/* "0": the thread is running or runnable, not asleep in the kernel. */
static uint16_t read_wchan(int fd)
{
    char buf[64];
    const ssize_t n = fd < 0 ? 0 : pread(fd, buf, sizeof buf - 1, 0);
    if (n <= 0) return name_id("unread");
    buf[n] = '\0';
    return name_id(buf);
}

static char read_state(int fd)
{
    char buf[256];
    const ssize_t n = fd < 0 ? 0 : pread(fd, buf, sizeof buf - 1, 0);
    if (n <= 0) return '?';
    buf[n] = '\0';
    const char *p = strrchr(buf, ')');
    return p && p[1] ? p[2] : '?';
}

static void sampler_main(void *arg)
{
    (void)arg;
    while (atomic_load(&ui_tid) == 0 || atomic_load(&sync_tid) == 0) os_sleep_ns(SAMPLE_EVERY_NS);
    const int ui = open_wchan(atomic_load(&ui_tid)), sy = open_wchan(atomic_load(&sync_tid));
    const int jb = jbd2_stat[0] ? open(jbd2_stat, O_RDONLY | O_CLOEXEC) : -1;
    while (!atomic_load(&stopping)) {
        const uint64_t began = atomic_load(&call_began), now = os_now_ns();
        if (began && now >= began + SAMPLE_AFTER_NS && tick_count < MAX_TICKS) {
            tick t = {.at = now, .ui = read_wchan(ui), .sync = read_wchan(sy), .jbd2 = read_state(jb)};
            /* Keep it only if the same append was still blocked afterwards. */
            if (atomic_load(&call_began) == began) ticks[tick_count++] = t;
        }
        os_sleep_ns(SAMPLE_EVERY_NS);
    }
    if (ui >= 0) close(ui);
    if (sy >= 0) close(sy);
    if (jb >= 0) close(jb);
}

static void sync_main(void *arg)
{
    (void)arg;
    atomic_store(&sync_tid, syscall(SYS_gettid));
    uint64_t done = 0, last = os_now_ns();
    while (!atomic_load(&stopping)) {
        const uint64_t upto = atomic_load(&written), now = os_now_ns();
        if (cur->barrier == BARRIER_NONE || upto == done || (upto - done < SYNC_BYTES && now - last < SYNC_NS)) {
            os_sleep_ns(MS); /* (G) resolution of the 1 s interval: 0.1 % */
            continue;
        }
        int rc = 0;
        switch (cur->barrier) {
        case BARRIER_NONE: break;
        case BARRIER_FDATASYNC: rc = os_file_sync_data(&journal_fd) != OS_OK; break;
        case BARRIER_SECOND_FD: rc = os_file_sync_data(&sync_fd) != OS_OK; break;
        case BARRIER_COPY: {
            static uint8_t chunk[SYNC_BYTES];
            for (uint64_t at = done; at < upto && rc == 0;) {
                size_t got = 0, put = 0;
                const size_t want = upto - at < sizeof chunk ? (size_t)(upto - at) : sizeof chunk;
                rc = os_file_pread(&journal_fd, chunk, want, at, &got) != OS_OK || got != want ||
                     os_file_pwrite(&sync_fd, chunk, want, at, &put) != OS_OK;
                at += want;
            }
            rc = rc || os_file_sync_data(&sync_fd) != OS_OK;
            break;
        }
        case BARRIER_RANGE:
            rc = sync_file_range(journal_fd.fd, (off_t)done, (off_t)(upto - done),
                                 SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER);
            break;
        }
        last = os_now_ns();
        if (rc != 0) puts("  (note: a barrier failed)");
        if (sync_count < MAX_SYNCS) syncs[sync_count++] = (span){now, last};
        done = upto;
    }
}

static uint64_t vmstat(const char *key)
{
    char line[128];
    uint64_t v = 0;
    FILE *f = fopen("/proc/vmstat", "r");
    const size_t n = strlen(key);
    while (f && fgets(line, sizeof line, f))
        if (strncmp(line, key, n) == 0 && line[n] == ' ') { v = strtoull(line + n, NULL, 10); break; }
    if (f) fclose(f);
    return v * (uint64_t)sysconf(_SC_PAGESIZE);
}

static void monitor_main(void *arg)
{
    (void)arg;
    while (!atomic_load(&stopping)) {
        const uint64_t d = vmstat("nr_dirty"), w = vmstat("nr_writeback");
        if (d > atomic_load(&dirty_max)) atomic_store(&dirty_max, d);
        if (w > atomic_load(&writeback_max)) atomic_store(&writeback_max, w);
        atomic_fetch_add(&writeback_sum, w);
        atomic_fetch_add(&monitor_ticks, 1);
        if (foreign_builds() > 0) atomic_fetch_add(&foreign_ticks, 1);
        for (int i = 0; i < 10 && !atomic_load(&stopping); i++) os_sleep_ns(100 * MS);
    }
}

/* ---- the load: one child, one file, one deadline ---- */
static void start_writer(void)
{
    const int fd = open(DIR_PATH "/writer.bin", O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) give_up("writer file");
    atomic_store(writer_bytes, 0);
    fflush(stdout);
    const pid_t parent = getpid();
    writer = fork();
    if (writer < 0) give_up("fork");
    if (writer > 0) { close(fd); return; }
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != parent) _exit(1);
    (void)alarm(WRITER_MAX_S);
    static uint8_t chunk[1u << 20];
    for (size_t i = 0; i < sizeof chunk; i++) chunk[i] = (uint8_t)(i * 131u);
    /* Starting the writeback of each chunk at once keeps the device queue
     * full from a file that stays under the kernel's background limit; the
     * full queue is also what bounds this process. */
    const uint64_t began = os_now_ns();
    uint64_t total = 0;
    for (uint64_t off = 0;; off = (off + sizeof chunk) % WRITER_BYTES) {
        chunk[off / sizeof chunk % sizeof chunk]++;
        if (pwrite(fd, chunk, sizeof chunk, (off_t)off) != (ssize_t)sizeof chunk) _exit(1);
        if (!writer_buffered) (void)sync_file_range(fd, (off_t)off, sizeof chunk, SYNC_FILE_RANGE_WRITE);
        atomic_fetch_add(writer_bytes, sizeof chunk);
        total += sizeof chunk;
        if (writer_rate == 0) continue;
        const uint64_t due = began + (uint64_t)((double)total / (double)writer_rate * 1e9), now = os_now_ns();
        if (now < due) os_sleep_ns(due - now);
    }
}

static void stop_writer(void)
{
    int st = 0;
    /* Read before the kill: an exit of its own means the load ended early. */
    const pid_t early = waitpid(writer, &st, WNOHANG);
    if (early == 0) {
        (void)kill(writer, SIGKILL);
        while (waitpid(writer, &st, 0) < 0 && errno == EINTR) {}
    } else {
        puts("  NON-PROBATIVE: the writer ended before the run did");
    }
    writer = -1;
    (void)unlink(DIR_PATH "/writer.bin");
}

/* ---- one cell ---- */
static int cmp_u32(const void *a, const void *b)
{
    const uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}
static int cmp_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* Nearest rank, per mille: the ceil(q n / 1000)-th smallest. */
static size_t rank_at(size_t n, size_t q) { return (n * q + 999u) / 1000u - 1u; }

static void open_journal(uint64_t bytes)
{
    const char *path = DIR_PATH "/journal.bin";
    if (cur->layout == LAYOUT_MEMFD) {
        journal_fd = os_file_from_fd(memfd_create("journal-append-bench", MFD_CLOEXEC));
        if (!os_file_is_open(&journal_fd)) give_up("memfd");
        if (cur->barrier != BARRIER_COPY) return;
        sync_fd = os_file_from_fd(open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
        if (!os_file_is_open(&sync_fd) || os_file_sync(&sync_fd) != OS_OK) give_up("copy file");
        return;
    }
    journal_fd = os_file_from_fd(open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (!os_file_is_open(&journal_fd)) give_up("journal file");
    sync_fd = os_file_from_fd(open(path, O_RDWR | O_CLOEXEC));
    if (!os_file_is_open(&sync_fd)) give_up("second descriptor");
    static uint8_t zero[1u << 20];
    switch (cur->layout) {
    case LAYOUT_APPEND:
    case LAYOUT_MEMFD: break;
    case LAYOUT_ZEROED:
    case LAYOUT_MAPPED:
        for (uint64_t off = 0; off < bytes; off += sizeof zero) {
            size_t done;
            if (os_file_pwrite(&journal_fd, zero, sizeof zero, off, &done) != OS_OK) give_up("zero fill");
        }
        break;
    case LAYOUT_FALLOCATED:
        if (fallocate(journal_fd.fd, 0, 0, (off_t)bytes) != 0) give_up("fallocate");
        break;
    }
    /* The empty or prepared file is durable before the first append, as a
     * created session journal is. */
    if (os_file_sync(&journal_fd) != OS_OK) give_up("first sync");
    if (cur->layout != LAYOUT_MAPPED) return;
    mapping = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, journal_fd.fd, 0);
    if (mapping == MAP_FAILED) { mapping = NULL; give_up("mapping"); }
}

static void explain(void)
{
    typedef struct cause { size_t events, own_sync, commit, slept; uint64_t total, max; } cause;
    static cause causes[MAX_NAMES];
    memset(causes, 0, sizeof causes);
    size_t t = 0, unsampled = 0;
    for (size_t e = 0; e < event_count; e++) {
        const event *ev = &events[e];
        unsigned seen[MAX_NAMES] = {0}, total = 0, commit = 0;
        while (t < tick_count && ticks[t].at < ev->at) t++;
        for (; t < tick_count && ticks[t].at < ev->at + ev->ns; t++) {
            seen[ticks[t].ui]++;
            commit += ticks[t].jbd2 == 'D';
            total++;
        }
        if (total == 0) { unsampled++; continue; }
        size_t top = 0;
        for (size_t i = 1; i < name_count; i++)
            if (seen[i] > seen[top]) top = i;
        cause *c = &causes[top];
        c->events++;
        c->total += ev->ns;
        if (ev->ns > c->max) c->max = ev->ns;
        c->commit += commit * 2 >= total;
        c->slept += ev->slept > 0;
        for (size_t s = 0; s < sync_count; s++)
            if (syncs[s].from < ev->at + ev->ns && syncs[s].to > ev->at) { c->own_sync++; break; }
    }
    for (size_t i = 0; i < name_count; i++)
        if (causes[i].events)
            printf("  wait >1ms in %-28s events=%zu total=%.1fms max=%.1fms slept=%zu during-own-barrier=%zu "
                   "commit-thread-in-D=%zu\n",
                   strcmp(names[i], "0") == 0 ? "(on or awaiting a CPU)" : names[i], causes[i].events,
                   (double)causes[i].total / 1e6, (double)causes[i].max / 1e6, causes[i].slept, causes[i].own_sync,
                   causes[i].commit);
    if (unsampled) printf("  wait >1ms unsampled events=%zu\n", unsampled);
}

static void run_cell(const char *load, pace pc, uint64_t duration)
{
    static const char *const pace_names[] = {"probe-2ms", "burst", "typing-100ms"};
    static uint64_t seed = UINT64_C(0x9e3779b97f4a7c15);
    static uint8_t record[RECORD_BYTES] = "SJR1";
    open_journal((uint64_t)MAX_SAMPLES * RECORD_BYTES);
    name_count = tick_count = event_count = sync_count = 0;
    (void)name_id("0");
    atomic_store(&stopping, false);
    atomic_store(&call_began, 0);
    atomic_store(&written, 0);
    atomic_store(&sync_tid, 0);
    atomic_store(&ui_tid, syscall(SYS_gettid));
    atomic_store(&foreign_ticks, 0);
    atomic_store(&monitor_ticks, 0);
    atomic_store(&dirty_max, 0);
    atomic_store(&writeback_max, 0);
    atomic_store(&writeback_sum, 0);
    os_thread sampler, syncer, monitor;
    if (os_thread_start(&syncer, sync_main, NULL) != OS_OK || os_thread_start(&sampler, sampler_main, NULL) != OS_OK ||
        os_thread_start(&monitor, monitor_main, NULL) != OS_OK) give_up("threads");

    struct rusage before, after;
    (void)getrusage(RUSAGE_THREAD, &before);
    const uint64_t start = os_now_ns(), wrote0 = atomic_load(writer_bytes);
    uint64_t next = start, offset = 0;
    size_t n = 0;
    while (n < MAX_SAMPLES) {
        if (pc != PACE_BURST) {
            uint64_t gap = PROBE_GAP_NS;
            if (pc == PACE_TYPING) {
                seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
                gap = TYPING_GAP_NS / 2 + seed % TYPING_GAP_NS;
            }
            next += gap;
            const uint64_t now = os_now_ns();
            if (now < next) os_sleep_ns(next - now);
            else next = now; /* A key that a stall delayed is not replayed as a burst. */
        }
        size_t done = sizeof record;
        os_err e = OS_OK;
        const uint64_t t0 = os_now_ns();
        if (t0 - start >= duration) break;
        atomic_store(&call_began, t0);
        if (mapping) memcpy(mapping + offset, record, sizeof record);
        else e = os_file_pwrite_once(&journal_fd, record, sizeof record, offset, &done);
        const uint64_t ns = os_now_ns() - t0;
        atomic_store(&call_began, 0);
        if (e != OS_OK || done != sizeof record) give_up("append");
        offset += sizeof record;
        atomic_store(&written, offset);
        samples[n++] = ns > UINT32_MAX ? UINT32_MAX : (uint32_t)ns;
        (void)getrusage(RUSAGE_THREAD, &after);
        if (ns > MS && event_count < MAX_EVENTS)
            events[event_count++] = (event){t0, ns, after.ru_nvcsw - before.ru_nvcsw, after.ru_nivcsw - before.ru_nivcsw};
        before = after;
    }
    const double secs = (double)(os_now_ns() - start) / 1e9;
    const uint64_t wrote = atomic_load(writer_bytes) - wrote0;
    atomic_store(&stopping, true);
    (void)os_thread_join(&sampler);
    (void)os_thread_join(&syncer);
    (void)os_thread_join(&monitor);
    if (mapping) (void)munmap(mapping, (size_t)MAX_SAMPLES * RECORD_BYTES);
    mapping = NULL;
    os_file_close(&journal_fd);
    os_file_close(&sync_fd);
    (void)unlink(DIR_PATH "/journal.bin");
    if (n == 0) return;

    qsort(samples, n, sizeof samples[0], cmp_u32);
    static const uint32_t limits[] = {1000000, 8000000, 50000000};
    size_t above[3] = {0};
    for (size_t k = 0; k < 3; k++)
        for (size_t i = n; i > 0 && samples[i - 1] > limits[k]; i--) above[k]++;
    const unsigned builds = atomic_load(&foreign_ticks), seen = atomic_load(&monitor_ticks);
    printf("| %s | %s | %s | %zu | %.1f | %.1f | %.1f | %.3f | %zu | %zu | %zu |%s\n", cur->name, load,
           pace_names[pc], n, samples[rank_at(n, 500)] / 1e3, samples[rank_at(n, 990)] / 1e3,
           samples[rank_at(n, 999)] / 1e3, samples[n - 1] / 1e6, above[0], above[1], above[2],
           builds ? " NON-PROBATIVE" : "");
    printf("  %.1f s; build processes in %u of %u checks; dirty max %.0f MiB, writeback mean %.0f max %.0f MiB, "
           "limits background %.0f hard %.0f MiB; writer %.0f MiB/s\n",
           secs, builds, seen, (double)dirty_max / 0x1p20, (double)writeback_sum / (seen ? seen : 1) / 0x1p20,
           (double)writeback_max / 0x1p20, (double)vmstat("nr_dirty_background_threshold") / 0x1p20,
           (double)vmstat("nr_dirty_threshold") / 0x1p20, (double)wrote / 0x1p20 / secs);
    if (sync_count) {
        for (size_t i = 0; i < sync_count; i++) sync_ns[i] = syncs[i].to - syncs[i].from;
        qsort(sync_ns, sync_count, sizeof sync_ns[0], cmp_u64);
        printf("  barriers n=%zu p50=%.1fms max=%.1fms\n", sync_count,
               (double)sync_ns[rank_at(sync_count, 500)] / 1e6, (double)sync_ns[sync_count - 1] / 1e6);
    }
    explain();
    /* A key that arrives at a random moment inside a blocked window of
     * length L waits the rest of it, so it waits above T with probability
     * sum(max(0, L - T)) / duration (P). That is the rate at any pace slow
     * enough not to queue keys behind one another. */
    if (pc == PACE_PROBE && event_count) {
        printf("  blocked share gives, per 1,000 keys at a slower pace:");
        for (size_t k = 0; k < 3; k++) {
            double over = 0;
            for (size_t i = 0; i < event_count; i++)
                if (events[i].ns > limits[k]) over += (double)(events[i].ns - limits[k]);
            printf(" >%ums %.2f", limits[k] / 1000000u, over / (secs * 1e9) * 1000.0);
        }
        printf(" (from %zu windows)\n", event_count);
    }
    fflush(stdout);
}

static bool run_start(const char *label)
{
    const bool quiet = wait_quiet();
    char row[96];
    snprintf(row, sizeof row, "%s/%s", cur->name, label);
    stamp_run(row, quiet);
    return quiet;
}

int main(int argc, char **argv)
{
    bool idle = false, loaded = false, any_arm = false, chosen[ARMS] = {false};
    unsigned long typing = 0;
    for (int i = 1; i < argc; i++) {
        bool known = true;
        if (strcmp(argv[i], "--idle") == 0) idle = true;
        else if (strcmp(argv[i], "--loaded") == 0) loaded = true;
        else if (strcmp(argv[i], "--typing") == 0 && i + 1 < argc) typing = strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--buffered") == 0) writer_buffered = true;
        else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) writer_rate = strtoull(argv[++i], NULL, 10) << 20;
        else if (strcmp(argv[i], "--arm") == 0 && i + 1 < argc) {
            known = false;
            i++;
            for (size_t a = 0; a < ARMS; a++)
                if (strcmp(arms[a].name, argv[i]) == 0) chosen[a] = any_arm = known = true;
        } else known = false;
        if (!known) {
            fprintf(stderr, "journal_append_bench: unknown argument %s; arms:", argv[i]);
            for (size_t a = 0; a < ARMS; a++) fprintf(stderr, " %s", arms[a].name);
            fputc('\n', stderr);
            return 2;
        }
    }
    if (!idle && !loaded && typing == 0) idle = loaded = true;
    (void)mkdir("build", 0700);
    if (mkdir(DIR_PATH, 0700) != 0 && errno != EEXIST) give_up("directory");
    writer_bytes = mmap(NULL, sizeof *writer_bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (writer_bytes == MAP_FAILED) give_up("shared counter");
    stamp_box();
    printf("writer %s, %llu MiB/s cap (0: none)\n", writer_buffered ? "buffered" : "with immediate writeback",
           (unsigned long long)(writer_rate >> 20));
    puts("| arm | load | pace | n | p50 us | p99 us | p99.9 us | max ms | >1ms | >8ms | >50ms |");
    for (size_t a = 0; a < ARMS; a++) {
        if (any_arm && !chosen[a]) continue;
        cur = &arms[a];
        if (idle) {
            (void)run_start("idle");
            run_cell("idle", PACE_PROBE, PROBE_NS);
            run_cell("idle", PACE_BURST, BURST_NS);
        }
        if (loaded) {
            (void)run_start("loaded");
            start_writer();
            os_sleep_ns(WARM_NS);
            run_cell("loaded", PACE_PROBE, PROBE_NS);
            run_cell("loaded", PACE_BURST, BURST_NS);
            stop_writer();
        }
        for (unsigned long r = 0; r < typing; r++) {
            (void)run_start("typing");
            start_writer();
            os_sleep_ns(WARM_NS);
            run_cell("loaded", PACE_TYPING, TYPING_NS);
            stop_writer();
        }
    }
    cleanup();
    return EXIT_SUCCESS;
}
