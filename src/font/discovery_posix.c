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

static int spawn_match(const char *pattern, int read_fd, int send_fd, pid_t *pid)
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
            char *argv[] = {"/usr/bin/fc-match", "-f", "%{file}\n%{index}\n%{family}\n%{color}\n",
                           "--", (char *)pattern, NULL};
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

static font_rc capture(const char *pattern, work_ctx *worker, char *out, size_t cap)
{
    if (worker && work_should_stop(worker)) return FONT_CANCELLED;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) return FONT_CAPACITY;
    int receive = above_stdio(fds[0]), send = above_stdio(fds[1]);
    font_rc rc = FONT_CAPACITY;
    pid_t pid;
    if (receive < 0 || send < 0 || fcntl(receive, F_SETFL, O_NONBLOCK) < 0) goto close;
    int err = spawn_match(pattern, receive, send, &pid);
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
    size_t used = 0;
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
            if (used == cap) {
                rc = FONT_LIMIT;
                break;
            }
            ssize_t n = read(receive, out + used, cap - used);
            if (n > 0) used += (size_t)n;
            else if (!n) eof = true;
            else if (errno != EAGAIN && errno != EINTR) {
                rc = FONT_INVALID;
                break;
            }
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
        if (memchr(out, '\0', used)) rc = FONT_INVALID;
        else out[used] = '\0';
    }
close:
    if (receive >= 0) close(receive);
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

font_rc font_match_pattern(const char *pattern, font_bytes exact, work_ctx *worker, font_match *match)
{
    /* File and comma-separated families each get at most one path extent.
     * Decimal TTC index and boolean colour field fit the remaining fields. */
    char reply[2u * OS_PATH_MAX + sizeof "65535\nFalse\n"];
    font_rc rc = capture(pattern, worker, reply, sizeof reply);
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
    if (!name.data || !name.len || memchr(name.data, 0, name.len)) return FONT_INVALID;
    /* Escape FcNameParse delimiters. Family requests are literal names. */
    static const char suffix[] = ":color=false";
    char pattern[OS_PATH_MAX + sizeof suffix];
    size_t n = 0;
    if (name.len >= OS_PATH_MAX) return FONT_LIMIT;
    for (size_t i = 0; i < name.len; ++i) {
        char c = (char)name.data[i];
        if (n >= OS_PATH_MAX - 2u) return FONT_LIMIT;
        if (strchr("\\,:-=", c)) pattern[n++] = '\\';
        pattern[n++] = c;
    }
    memcpy(pattern + n, suffix, sizeof suffix);
    return font_match_pattern(pattern, name, worker, match);
}
