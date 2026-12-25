/* The parent's side of the headless stream: a forked child runs the program,
 * the parent speaks the wire with a codec of its own and keeps flat bytes. */
#ifndef TESTS_APP_CLIENT_H
#define TESTS_APP_CLIENT_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "app/app_loop.h"
#include "os/os.h"
#include "app_script.h"

#define CHECK(x) do { if (!(x)) { \
    (void)fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

/* (G) Longer than any single answer here can take on a loaded box; a reply
 * that has not come by then is a hang, reported with its line. */
#define CLIENT_PATIENCE_MS 60000

typedef struct client {
    char dir[256];
    char journal[300];
    pid_t child;
    int fd;
    uint64_t id;
    char *buffer;
    size_t have, cap;
    bool print;             /* echo the conversation */
    app *inside;            /* the program in this process, turned by hear */
} client;

typedef struct reply {
    char *raw;
    char *field[20];
    size_t len[20];
    int count;
    uint64_t id;
    const char *kind;
} reply;

static inline void client_paths(client *c, const char *name)
{
    static unsigned serial;
    *c = (client){ .fd = -1 };
    (void)mkdir("build", 0777);
    (void)mkdir("build/app-tests", 0777);
    char cwd[128];
    CHECK(getcwd(cwd, sizeof cwd));
    CHECK(snprintf(c->dir, sizeof c->dir, "%s/build/app-tests/%ld-%u-%s", cwd, (long)getpid(), serial++, name) <
          (int)sizeof c->dir);
    CHECK(mkdir(c->dir, 0700) == 0);
    (void)snprintf(c->journal, sizeof c->journal, "%s/session.journal", c->dir);
}

static inline const char *client_file(const client *c, const char *name)
{
    static char path[8][512];
    static int turn;
    char *p = path[turn++ % 8];
    (void)snprintf(p, sizeof path[0], "%s/%s", c->dir, name);
    return p;
}

static inline void client_start(client *c)
{
    int pair[2];
    app_script_map();
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    (void)fflush(NULL);
    c->child = fork();
    CHECK(c->child >= 0);
    if (c->child == 0) {
        close(pair[0]);
        int code = app_headless(pair[1], c->journal);
        (void)fflush(NULL);
        /* exit, so that the leak checker reports on the child too */
        exit(code);
    }
    close(pair[1]);
    c->fd = pair[0];
    c->have = 0;
}

static inline void client_write(client *c, const void *p, size_t n)
{
    const char *at = p;
    while (n) {
        ssize_t k = send(c->fd, at, n, MSG_NOSIGNAL);
        if (k < 0 && errno == EPIPE) return;    /* it died: hear says so */
        CHECK(k > 0 || errno == EINTR);
        if (k > 0) {
            at += k;
            n -= (size_t)k;
        }
    }
}

static inline char *client_frame(const char *const *f, const size_t *n, int count, size_t *size)
{
    size_t body = 0;
    for (int i = 0; i < count; i++) body += n[i] + 24;
    char *inner = malloc(body + 1), *out = malloc(body + 32);
    CHECK(inner && out);
    size_t at = 0;
    for (int i = 0; i < count; i++) {
        at += (size_t)sprintf(inner + at, "%zu:", n[i]);
        memcpy(inner + at, f[i], n[i]);
        at += n[i];
        inner[at++] = ',';
    }
    size_t head = (size_t)sprintf(out, "%zu:", at);
    memcpy(out + head, inner, at);
    out[head + at] = ',';
    *size = head + at + 1;
    free(inner);
    return out;
}

static inline uint64_t client_send_raw(client *c, int count, const char *const *f, const size_t *n)
{
    size_t size;
    char *w = client_frame(f, n, count, &size);
    if (getenv("APP_TEST_PRINT")) c->print = true;
    if (c->print) (void)printf("> %.*s\n", (int)(size > 120 ? 120 : size), w);
    client_write(c, w, size);
    free(w);
    return c->id;
}

/* ask(c, "TYPE %b", bytes, n): %u a u64, %s a string, %b bytes and size. */
static inline uint64_t ask(client *c, const char *format, ...)
{
    const char *f[8];
    size_t n[8];
    char digits[8][24], verb[32];
    int count = 0;
    va_list ap;
    va_start(ap, format);
    c->id++;
    n[0] = (size_t)sprintf(digits[0], "%llu", (unsigned long long)c->id);
    f[0] = digits[0];
    size_t v = strcspn(format, " ");
    memcpy(verb, format, v);
    f[1] = verb;
    n[1] = v;
    count = 2;
    for (const char *p = format + v; *p; p++) {
        if (*p != '%') continue;
        p++;
        if (*p == 'u') {
            n[count] = (size_t)sprintf(digits[count], "%llu", (unsigned long long)va_arg(ap, uint64_t));
            f[count] = digits[count];
        } else if (*p == 's') {
            f[count] = va_arg(ap, const char *);
            n[count] = strlen(f[count]);
        } else {
            f[count] = va_arg(ap, const char *);
            n[count] = va_arg(ap, size_t);
        }
        count++;
    }
    va_end(ap);
    return client_send_raw(c, count, f, n);
}

static inline bool client_parse(client *c, reply *r)
{
    size_t len = 0, at = 0;
    while (at < c->have && c->buffer[at] >= '0' && c->buffer[at] <= '9')
        len = len * 10 + (size_t)(c->buffer[at++] - '0');
    if (at == c->have) return false;
    CHECK(c->buffer[at] == ':');
    at++;
    if (c->have < at + len + 1) return false;
    CHECK(c->buffer[at + len] == ',');
    if (c->print) (void)printf("< %.*s\n", (int)(at + len + 1 > 160 ? 160 : at + len + 1), c->buffer);
    *r = (reply){ .raw = malloc(len + 1) };
    CHECK(r->raw);
    memcpy(r->raw, c->buffer + at, len);
    r->raw[len] = 0;
    memmove(c->buffer, c->buffer + at + len + 1, c->have - at - len - 1);
    c->have -= at + len + 1;
    for (size_t i = 0; i < len;) {
        size_t n = 0;
        while (r->raw[i] != ':') {
            CHECK(i < len && r->raw[i] >= '0' && r->raw[i] <= '9');
            n = n * 10 + (size_t)(r->raw[i++] - '0');
        }
        CHECK(i + 1 + n < len + 1 && r->raw[i + 1 + n] == ',' && r->count < 20);
        r->field[r->count] = r->raw + i + 1;
        r->len[r->count++] = n;
        r->raw[i + 1 + n] = 0;
        i += n + 2;
    }
    CHECK(r->count >= 2);
    r->id = strtoull(r->field[0], NULL, 10);
    r->kind = r->field[1];
    return true;
}

/* The next reply, or false when none came within ms, or at the end. */
static inline bool hear_within(client *c, reply *r, int ms)
{
    for (;;) {
        if (c->have && client_parse(c, r)) return true;
        struct pollfd p = { .fd = c->fd, .events = POLLIN };
        if (c->inside) {
            app_step_result turn = app_step(c->inside);
            struct pollfd w = { .fd = app_wait_fd(c->inside), .events = POLLIN };
            if (turn.step == APP_STEP_FAILED) return false;
            if (turn.step == APP_STEP_MORE && poll(&p, 1, 0) == 0) {
                uint64_t due = app_next_deadline_ns(c->inside), now = os_now_ns();
                uint64_t rest = due <= now ? 0 : (due - now) / 1000000u + 1u;
                bool alarm = rest < (uint64_t)ms;
                if (!app_work_pending(c->inside) && poll(&w, 1, alarm ? (int)rest : ms) == 0 && !alarm) return false;
                continue;
            }
        }
        int k = poll(&p, 1, ms);
        if (k == 0) return false;
        CHECK(k > 0 || errno == EINTR);
        if (c->cap - c->have < 65536) {
            c->cap = c->cap * 2 + 131072;
            c->buffer = realloc(c->buffer, c->cap);
            CHECK(c->buffer);
        }
        ssize_t n = recv(c->fd, c->buffer + c->have, c->cap - c->have, 0);
        if (n == 0 || (n < 0 && errno == ECONNRESET)) return false;
        CHECK(n > 0 || errno == EINTR);
        if (n > 0) c->have += (size_t)n;
    }
}

static inline void reply_free(reply *r)
{
    free(r->raw);
    *r = (reply){ 0 };
}

/* The next reply must be for id and of this kind; frees the last one. */
static inline reply *hear_at(client *c, uint64_t id, const char *kind, const char *file, int line)
{
    static reply r;
    reply_free(&r);
    bool got = hear_within(c, &r, CLIENT_PATIENCE_MS);
    if (got && r.id == id && !strcmp(r.kind, kind)) return &r;
    (void)fprintf(stderr, "%s:%d: want %llu %s, got", file, line, (unsigned long long)id, kind);
    if (!got) (void)fprintf(stderr, " nothing");
    else for (int i = 0; i < r.count; i++) (void)fprintf(stderr, " [%.60s]", r.field[i]);
    (void)fprintf(stderr, "\n");
    exit(1);
}
#define hear(c, id, kind) hear_at(c, id, kind, __FILE__, __LINE__)

static inline uint64_t num(const reply *r, int i)
{
    CHECK(i < r->count && r->len[i]);
    return strtoull(r->field[i], NULL, 10);
}

static inline void refused_at(client *c, uint64_t id, const char *origin, const char *code, const char *file,
                              int line)
{
    const reply *r = hear_at(c, id, "REFUSED", file, line);
    if (r->count == 6 && !strcmp(r->field[2], origin) && !strcmp(r->field[3], code)) return;
    (void)fprintf(stderr, "%s:%d: want %s/%s, got %s/%s\n", file, line, origin, code, r->field[2], r->field[3]);
    exit(1);
}
#define refused(c, id, origin, code) refused_at(c, id, origin, code, __FILE__, __LINE__)

static inline int client_wait(client *c)
{
    int status;
    CHECK(waitpid(c->child, &status, 0) == c->child);
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->child = 0;
    free(c->buffer);
    c->buffer = NULL;
    c->have = c->cap = 0;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1000 + WTERMSIG(status);
}

static inline void client_kill(client *c)
{
    CHECK(kill(c->child, SIGKILL) == 0);
    CHECK(client_wait(c) == 1000 + SIGKILL);
}

static inline void client_quit(client *c)
{
    (void)hear(c, ask(c, "QUIT"), "CLOSED_SESSION");
    CHECK(client_wait(c) == 0);
}

static inline void client_restart(client *c)
{
    client_kill(c);
    client_start(c);
}

/* ---- questions ---- */
static inline uint64_t open_new(client *c) { return num(hear(c, ask(c, "NEW"), "OPENED"), 2); }
static inline uint64_t open_path(client *c, const char *path)
{
    return num(hear(c, ask(c, "OPEN %s", path), "OPENED"), 2);
}

/* The whole text of owner against p[0, n), in ranges of at most step. */
static inline void read_is_at(client *c, uint64_t owner, const void *p, size_t n, const char *file, int line)
{
    size_t off = 0, step = 700000;
    do {
        size_t k = n - off < step ? n - off : step;
        const reply *r = hear_at(c, ask(c, "READ %u %u %u", owner, (uint64_t)off, (uint64_t)k), "BYTES", file, line);
        if (r->len[3] != k || memcmp(r->field[3], (const char *)p + off, k) != 0) {
            (void)fprintf(stderr, "%s:%d: owner %llu differs in [%zu, %zu): got \"%.80s\"\n", file, line,
                          (unsigned long long)owner, off, off + k, r->field[3]);
            exit(1);
        }
        off += k;
    } while (off < n);
    /* One byte more is out of range: the length is exact. */
    refused_at(c, ask(c, "READ %u %u %u", owner, (uint64_t)n, (uint64_t)1), "APP", "RANGE", file, line);
}
#define read_is(c, owner, p, n) read_is_at(c, owner, p, n, __FILE__, __LINE__)
#define text_is(c, owner, s) read_is_at(c, owner, s, strlen(s), __FILE__, __LINE__)

/* STATUS fields after the kind, by position. */
enum { ST_ENTRY = 2, ST_EDIT, ST_SAVE, ST_CLOSING, ST_CURRENT, ST_SAVED, ST_DIRTY, ST_REQUEST, ST_OUTCOME,
       ST_JOURNAL, ST_ORIGIN, ST_ERROR, ST_NATIVE, ST_COUNT };
static inline const reply *status(client *c, uint64_t owner)
{
    const reply *r = hear(c, ask(c, "STATUS %u", owner), "STATE");
    CHECK(r->count == ST_COUNT);
    return r;
}

/* LIST as "owner:kind owner:kind ... active". */
static inline const char *list(client *c)
{
    static char out[4096];
    uint64_t id = ask(c, "LIST");
    size_t at = 0;
    for (;;) {
        reply r;
        CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == id);
        bool end = !strcmp(r.kind, "END");
        at += (size_t)snprintf(out + at, sizeof out - at, end ? "%s" : "%s:%s ", r.field[2], end ? "" : r.field[3]);
        reply_free(&r);
        if (end) return out;
    }
}

static inline void file_put(const char *path, const void *p, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    for (size_t at = 0; at < n;) {
        ssize_t k = write(fd, (const char *)p + at, n - at);
        CHECK(k > 0);
        at += (size_t)k;
    }
    CHECK(close(fd) == 0);
}

static inline bool file_is(const char *path, const void *p, size_t n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    CHECK(fd >= 0 && fstat(fd, &st) == 0);
    char *got = malloc((size_t)st.st_size + 1);
    CHECK(got && read(fd, got, (size_t)st.st_size) == st.st_size);
    close(fd);
    bool same = (size_t)st.st_size == n && memcmp(got, p, n) == 0;
    free(got);
    return same;
}

/* ---- gates ---- */
static inline void gate(_Atomic int *g, int v) { atomic_store(g, v); }
/* No journal at all: the disk takes no record and memory no image. */
static inline void journal_gone(int v)
{
    gate(&app_script_shared->no_memory, v);
    gate(&app_script_shared->torn_appends, v ? 1000000 : 0);
}
static inline void until(_Atomic uint64_t *seen, uint64_t at_least)
{
    for (int i = 0; atomic_load(seen) < at_least; i++) {
        CHECK(i < CLIENT_PATIENCE_MS);
        (void)usleep(1000);
    }
}

#endif
