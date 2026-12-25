/* Worker-only fontconfig helper, adapted from the v1 isolated query. */
#include "font/private.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static int above_stdio(int fd)
{
    if (fd > STDERR_FILENO) return fd;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    close(fd);
    return copy;
}

static int spawn_match(const char *pattern, bool charset, int read_fd, int send_fd, pid_t *pid)
{
    posix_spawn_file_actions_t actions;
    int err = posix_spawn_file_actions_init(&actions);
    if (err) return err;
    err = posix_spawn_file_actions_adddup2(&actions, send_fd, STDOUT_FILENO);
    if (!err) err = posix_spawn_file_actions_addclose(&actions, read_fd);
    if (!err) err = posix_spawn_file_actions_addclose(&actions, send_fd);
    if (!err) err = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_t attrs;
    if (!err) {
        err = posix_spawnattr_init(&attrs);
        if (!err) {
            err = posix_spawnattr_setpgroup(&attrs, 0);
            if (!err) err = posix_spawnattr_setflags(&attrs, POSIX_SPAWN_SETPGROUP);
            char *format = charset ? "%{file}\n%{index}\n%{family}\n%{color}\n%{charset}\n" :
                                     "%{file}\n%{index}\n%{family}\n%{color}\n";
            char *argv[] = {"/usr/bin/fc-match", "-f", format, "--", (char *)pattern, NULL};
            if (!err) err = posix_spawn(pid, argv[0], &actions, &attrs, argv, environ);
            posix_spawnattr_destroy(&attrs);
        }
    }
    posix_spawn_file_actions_destroy(&actions);
    return err;
}

static int reap(pid_t pid, int *status, int flags)
{
    pid_t rc;
    do rc = waitpid(pid, status, flags); while (rc < 0 && errno == EINTR);
    return rc == pid ? 1 : rc == 0 ? 0 : -1;
}

typedef struct charset_reply {
    char token[sizeof "10ffff-10ffff" - 1]; /* Maximum Unicode range spelling. */
    size_t len;
    uint32_t after; /* Ranges are emitted in ascending order. */
    bool covered, ended;
} charset_reply;

static bool charset_hex(const char *s, size_t n, uint32_t *out)
{
    if (!n || n > sizeof "10ffff" - 1) return false;
    uint32_t value = 0;
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = (uint8_t)s[i];
        if (c >= '0' && c <= '9') value = 16u * value + c - '0';
        else if (c >= 'a' && c <= 'f') value = 16u * value + 10u + c - 'a';
        else return false;
    }
    *out = value;
    return value <= 0x10ffffu;
}

static bool charset_feed(charset_reply *state, uint32_t scalar, char ch)
{
    if (state->ended) return false;
    if (ch != ' ' && ch != '\n') {
        if (state->len == sizeof state->token) return false;
        state->token[state->len++] = ch;
        return true;
    }
    if (state->len) {
        const char *end = state->token + state->len;
        const char *dash = memchr(state->token, '-', state->len);
        uint32_t first, last;
        size_t digits = (size_t)((dash ? dash : end) - state->token);
        if (!charset_hex(state->token, digits, &first)) return false;
        last = first;
        if (dash && !charset_hex(dash + 1, (size_t)(end - dash - 1), &last)) return false;
        if (first < state->after || last < first) return false;
        state->after = last + 1;
        state->covered |= scalar >= first && scalar <= last;
        state->len = 0;
    } else if (ch != '\n' || state->after) {
        return false;
    }
    state->ended = ch == '\n';
    return true;
}

static font_rc capture(const char *pattern, uint32_t scalar, work_ctx *worker, char *out, size_t cap)
{
    if (worker && work_should_stop(worker)) return FONT_CANCELLED;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) return FONT_CAPACITY;
    int receive = above_stdio(fds[0]), send = above_stdio(fds[1]);
    os_file input_pipe = os_file_from_fd(receive);
    font_rc rc = FONT_CAPACITY;
    pid_t pid;
    if (receive < 0 || send < 0 || fcntl(receive, F_SETFL, O_NONBLOCK) < 0) goto close;
    int err = spawn_match(pattern, scalar != 0, receive, send, &pid);
    close(send);
    send = -1;
    if (err) {
        rc = err == ENOENT || err == ENOTDIR ? FONT_MISSING : FONT_CAPACITY;
        goto close;
    }

    /* The isolated v1 helper's elapsed deadline and poll cadence. The
     * per-wake CPU work is at most the fixed reply capacity. */
    const uint64_t timeout_ns = UINT64_C(30000000000);
    uint64_t start = os_now_ns();
    int status = 0, finished = 0;
    size_t used = 0, lines = 0;
    charset_reply charset = {0};
    bool eof = false;
    for (;;) {
        if (worker && work_should_stop(worker)) {
            rc = FONT_CANCELLED;
            break;
        }
        if (os_now_ns() - start >= timeout_ns) {
            rc = FONT_LIMIT;
            break;
        }
        if (!eof) {
            char input[512]; /* The v1 helper's bounded read chunk. */
            size_t n = 0;
            os_err read_rc = os_file_read(&input_pipe, input, sizeof input, &n);
            if (read_rc != OS_OK && read_rc != OS_E_AGAIN) {
                rc = FONT_INVALID;
                break;
            }
            bool valid = true;
            for (size_t i = 0; i < n && valid; ++i) {
                if (scalar && lines == 4) {
                    valid = charset_feed(&charset, scalar, input[i]);
                } else if (used < cap - 1 && input[i]) {
                    out[used++] = input[i];
                    lines += input[i] == '\n';
                } else {
                    valid = false;
                }
            }
            if (!valid) {
                rc = used == cap - 1 ? FONT_LIMIT : FONT_INVALID;
                break;
            }
            if (read_rc == OS_OK && !n) eof = true;
        }
        /* Keep the child's PID reserved until pipe EOF or cleanup, so a
         * cancelled query cannot signal a recycled process group. */
        if (eof) finished = reap(pid, &status, WNOHANG);
        if (finished) {
            rc = finished == 1 && WIFEXITED(status) && WEXITSTATUS(status) == 0 ?
                FONT_OK : FONT_MISSING;
            break;
        }
        if (eof) {
            os_sleep_ns(UINT64_C(1000000));
        } else {
            struct pollfd fd = {receive, POLLIN, 0};
            (void)poll(&fd, 1, 1);
        }
    }
    if (!finished) {
        (void)kill(-pid, SIGKILL);
        (void)reap(pid, &status, 0);
    }
    if (rc == FONT_OK) {
        out[used] = '\0';
        if (scalar && !charset.ended) rc = FONT_INVALID;
        else if (scalar && !charset.covered) rc = FONT_MISSING;
    }
close:
    os_file_close(&input_pipe);
    if (send >= 0) close(send);
    return rc;
}

static bool exact_family(const char *list, font_bytes exact)
{
    while (*list) {
        const char *comma = strchr(list, ',');
        size_t len = comma ? (size_t)(comma - list) : strlen(list);
        if (len == exact.len && !strncasecmp(list, (const char *)exact.data, len)) return true;
        if (!comma) break;
        list = comma + 1;
    }
    return false;
}

static font_rc font_match_pattern(const char *pattern, font_bytes exact, uint32_t scalar,
                                  work_ctx *worker, font_match *match)
{
    /* File and comma-separated families each get at most one path extent.
     * Decimal TTC index and boolean colour field fit the remaining fields. */
    char reply[2u * OS_PATH_MAX + sizeof "65535\nFalse\n"];
    font_rc rc = capture(pattern, scalar, worker, reply, sizeof reply);
    if (rc != FONT_OK) return rc;
    char *fields[4], *field = reply;
    for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i) {
        char *end = strchr(field, '\n');
        if (!end) return FONT_INVALID;
        *end = 0;
        fields[i] = field;
        field = end + 1;
    }
    size_t path_len = strlen(fields[0]);
    if (*field || !path_len || path_len >= sizeof match->path || fields[0][0] != '/' ||
        !font_index((font_bytes){(const uint8_t *)fields[1], strlen(fields[1])}, &match->index))
        return FONT_INVALID;
    if (strcmp(fields[3], "False") || (exact.len && !exact_family(fields[2], exact))) return FONT_MISSING;
    memcpy(match->path, fields[0], path_len + 1);
    return FONT_OK;
}

font_rc font_match_family(font_bytes name, work_ctx *worker, font_match *match)
{
    if (name.len >= OS_PATH_MAX) return FONT_LIMIT;
    if (!name.data || !name.len || memchr(name.data, 0, name.len)) return FONT_INVALID;
    /* Escape FcNameParse delimiters. Family requests are literal names. */
    static const char suffix[] = ":color=false";
    char pattern[OS_PATH_MAX + sizeof suffix];
    size_t n = 0;
    for (size_t i = 0; i < name.len; ++i) {
        char c = (char)name.data[i];
        if (n >= OS_PATH_MAX - 2u) return FONT_LIMIT;
        if (strchr("\\,:-=", c)) pattern[n++] = '\\';
        pattern[n++] = c;
    }
    memcpy(pattern + n, suffix, sizeof suffix);
    return font_match_pattern(pattern, name, 0, worker, match);
}

font_rc font_match_scalar(uint32_t cp, font_presentation presentation,
                                 work_ctx *worker, font_match *match)
{
    static const char prefix[] = ":charset=";
    static const char suffix[] = ":color=false:lang=und-zsye";
    static const char hex[] = "0123456789abcdef";
    /* Unicode scalars use at most six hexadecimal digits. */
    char pattern[sizeof prefix - 1 + 6 + sizeof suffix];
    size_t n = sizeof prefix - 1;
    memcpy(pattern, prefix, n);
    for (unsigned shift = 20; ; shift -= 4) {
        pattern[n++] = hex[(cp >> shift) & 15u];
        if (!shift) break;
    }
    size_t suffix_size = presentation == FONT_EMOJI ? sizeof suffix : sizeof ":color=false";
    memcpy(pattern + n, suffix, suffix_size - 1);
    pattern[n + suffix_size - 1] = 0;
    return font_match_pattern(pattern, (font_bytes){0}, cp, worker, match);
}
