#ifndef X11_XVFB_H
#define X11_XVFB_H

/* Private display fixture adapted from v1 tests/x11_xvfb.h. Xvfb owns its
 * socket/lock files. An active display is never used to run a test. */
#include "os/os.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static pid_t xvfb_pid;
static char xvfb_display[8];

static void xvfb_stop(void)
{
    if (!xvfb_pid) return;
    (void)kill(xvfb_pid, SIGTERM);
    (void)kill(xvfb_pid, SIGCONT);
    while (waitpid(xvfb_pid, NULL, 0) < 0 && errno == EINTR) {}
    xvfb_pid = 0;
}

static bool xvfb_available(unsigned number)
{
    char path[64];
    (void)snprintf(path, sizeof path, "/tmp/.X%u-lock", number);
    if (access(path, F_OK) == 0) return false;
    (void)snprintf(path, sizeof path, "/tmp/.X11-unix/X%u", number);
    if (access(path, F_OK) == 0) return false;
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int len = snprintf(addr.sun_path + 1, sizeof addr.sun_path - 1, "%s", path);
    if (len <= 0 || (size_t)len >= sizeof addr.sun_path - 1) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    bool ok = bind(fd, (struct sockaddr *)&addr,
                  (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1u + (size_t)len)) == 0;
    (void)close(fd);
    return ok;
}

static bool xvfb_start(void)
{
    ASSERT(!xvfb_pid);
    /* G: maximum startup wait equals the platform contract's 5 s transport
     * watchdog. The enclosing suite also fails if all 16 displays are busy. */
    for (unsigned number = 200; number <= 215; number++) {
        if (!xvfb_available(number)) continue;
        (void)snprintf(xvfb_display, sizeof xvfb_display, ":%u", number);
        int ready[2];
        if (pipe(ready)) return false;
        char arg[16];
        (void)snprintf(arg, sizeof arg, "%d", ready[1]);
        pid_t pid = fork();
        if (pid == 0) {
            (void)close(ready[0]);
            (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
            execlp("Xvfb", "Xvfb", xvfb_display, "-displayfd", arg, "-screen", "0",
                   "640x480x24", "-dpi", "120", "-nolisten", "tcp", "-noreset", (char *)NULL);
            _exit(127);
        }
        (void)close(ready[1]);
        if (pid < 0) { (void)close(ready[0]); return false; }
        xvfb_pid = pid;
        struct pollfd pfd = {.fd = ready[0], .events = POLLIN};
        char digit;
        bool started = false;
        uint64_t deadline = os_now_ns() + UINT64_C(5000000000);
        while (os_now_ns() < deadline && poll(&pfd, 1, 5000) > 0 && read(ready[0], &digit, 1) == 1) {
            if (digit == '\n') { started = true; break; }
        }
        (void)close(ready[0]);
        if (started && setenv("DISPLAY", xvfb_display, 1) == 0) return true;
        xvfb_stop();
        if (!(pfd.revents & POLLIN) && access("/usr/bin/Xvfb", X_OK) != 0) return false;
    }
    return false;
}
#endif
