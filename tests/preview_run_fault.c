/* Preloaded into the shipped binary by tests/preview_run.c: while the file
 * named by PREVIEW_RUN_FAIL_SYNC exists, no journal reaches the disk,
 * while that of PREVIEW_RUN_HOLD_SYNC does, each waits on its way there, and
 * while that of PREVIEW_RUN_HOLD_SAVE does, a save waits before its fsync;
 * while that of PREVIEW_RUN_FAIL_SAVE does, that fsync fails;
 * while that of PREVIEW_RUN_FULL_DISK does, no journal takes a byte;
 * while that of PREVIEW_RUN_HOLD_READ does, no read goes on behind the first 2 MiB of a file;
 * while that of PREVIEW_RUN_FAIL_READ does, no read of a file of a MiB or
 * more succeeds;
 * while that of PREVIEW_RUN_HOLD_PRESENT does, no frame counts as presented;
 * while that of PREVIEW_RUN_LATE_KEYS does, the window's thread finds nothing to read;
 * while that of PREVIEW_RUN_HOLD_MARK does, the window's thread waits before it sends a mark,
 * and while that of PREVIEW_RUN_HOLD_TITLE does, before it sets a property;
 * while that of PREVIEW_RUN_HOLD_LOOP does, app_step stops before it reads its events. */
#include <dlfcn.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <xcb/xcb.h>

/* The flag is up and fd is a journal. */
static int journal_and(const char *flag, int fd)
{
    char link[64], path[4096];
    if (!flag || access(flag, F_OK) != 0) return 0;
    (void)snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, path, sizeof path - 1u);
    if (n <= 0) return 0;
    path[n] = 0;
    return strstr(path, ".journal") != NULL;
}

int fdatasync(int fd)
{
    while (journal_and(getenv("PREVIEW_RUN_HOLD_SYNC"), fd)) (void)usleep(50000);  /* no load of its own */
    if (journal_and(getenv("PREVIEW_RUN_FAIL_SYNC"), fd)) {
        errno = EIO;
        return -1;
    }
    return (int)syscall(SYS_fdatasync, fd);
}

ssize_t pwrite(int fd, const void *bytes, size_t n, off_t at)
{
    if (journal_and(getenv("PREVIEW_RUN_FULL_DISK"), fd)) {
        errno = ENOSPC;
        return -1;
    }
    return (ssize_t)syscall(SYS_pwrite64, fd, bytes, n, at);
}

/* Recovery alone reads a whole file, in windows. */
ssize_t pread(int fd, void *bytes, size_t n, off_t at)
{
    const char *flag = getenv("PREVIEW_RUN_HOLD_READ");
    const char *fails = getenv("PREVIEW_RUN_FAIL_READ");
    struct stat st;
    if (fails && access(fails, F_OK) == 0 && fstat(fd, &st) == 0 && st.st_size >= 1 << 20) {
        errno = EIO;
        return -1;
    }
    while (flag && at >= (off_t)2 << 20 && access(flag, F_OK) == 0) (void)usleep(1000);
    return (ssize_t)syscall(SYS_pread64, fd, bytes, n, at);
}

/* 32 MB: file maps what is larger than a 32nd of the memory. */
long sysconf(int name)
{
    static long (*real)(int);
    if (!real) {
        void *f = dlsym(RTLD_NEXT, "sysconf");
        memcpy(&real, &f, sizeof real);
    }
    if (name == _SC_PHYS_PAGES && getenv("PREVIEW_RUN_SMALL_MEMORY")) return (32L << 20) / real(_SC_PAGESIZE);
    return real(name);
}

int fsync(int fd)
{
    const char *flag = getenv("PREVIEW_RUN_HOLD_SAVE");
    while (flag && access(flag, F_OK) == 0) (void)usleep(1000);
    flag = getenv("PREVIEW_RUN_FAIL_SAVE");
    if (flag && access(flag, F_OK) == 0) {
        errno = EIO;
        return -1;
    }
    return (int)syscall(SYS_fsync, fd);
}

int epoll_wait(int fd, struct epoll_event *events, int most, int timeout)
{
    const char *flag = getenv("PREVIEW_RUN_HOLD_LOOP");
    /* Only app_step asks without waiting. */
    while (flag && !timeout && syscall(SYS_gettid) == getpid() && access(flag, F_OK) == 0) (void)usleep(1000);
    return (int)syscall(SYS_epoll_pwait, fd, events, most, timeout, NULL, 8);
}

/* The raster thread alone waits for its frames; it has a connection of its own. */
static xcb_connection_t *presents;

xcb_void_cookie_t xcb_present_pixmap(xcb_connection_t *c, xcb_window_t window, xcb_pixmap_t pixmap, uint32_t serial,
    uint32_t valid, uint32_t update, int16_t x, int16_t y, uint32_t crtc, uint32_t wait, uint32_t idle, uint32_t options,
    uint64_t msc, uint64_t divisor, uint64_t remainder, uint32_t n, const void *notifies)
{
    static xcb_void_cookie_t (*real)(xcb_connection_t *, xcb_window_t, xcb_pixmap_t, uint32_t, uint32_t, uint32_t,
        int16_t, int16_t, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t, uint64_t, uint64_t, uint32_t, const void *);
    if (!real) {
        void *f = dlsym(RTLD_NEXT, "xcb_present_pixmap");
        memcpy(&real, &f, sizeof real);
    }
    __atomic_store_n(&presents, c, __ATOMIC_RELEASE);
    return real(c, window, pixmap, serial, valid, update, x, y, crtc, wait, idle, options, msc, divisor, remainder, n,
                notifies);
}

/* Its first poll of a frame waits, as for a slow server. */
xcb_generic_event_t *xcb_poll_for_event(xcb_connection_t *c)
{
    static xcb_generic_event_t *(*real)(xcb_connection_t *);
    if (!real) {
        void *f = dlsym(RTLD_NEXT, "xcb_poll_for_event");
        memcpy(&real, &f, sizeof real);
    }
    const char *flag = getenv("PREVIEW_RUN_HOLD_PRESENT");
    bool frames = c == __atomic_load_n(&presents, __ATOMIC_ACQUIRE);
    while (flag && frames && access(flag, F_OK) == 0) (void)usleep(1000);
    flag = getenv("PREVIEW_RUN_LATE_KEYS");
    if (flag && !frames && access(flag, F_OK) == 0) {
        (void)usleep(1000);     /* the socket stays readable */
        return NULL;
    }
    return real(c);
}

/* A mark is an append to a property, a title replaces one. */
xcb_void_cookie_t xcb_change_property(xcb_connection_t *c, uint8_t mode, xcb_window_t window, xcb_atom_t property,
    xcb_atom_t type, uint8_t format, uint32_t n, const void *data)
{
    static xcb_void_cookie_t (*real)(xcb_connection_t *, uint8_t, xcb_window_t, xcb_atom_t, xcb_atom_t, uint8_t,
        uint32_t, const void *);
    if (!real) {
        void *f = dlsym(RTLD_NEXT, "xcb_change_property");
        memcpy(&real, &f, sizeof real);
    }
    const char *flag = getenv(mode == XCB_PROP_MODE_APPEND ? "PREVIEW_RUN_HOLD_MARK" : "PREVIEW_RUN_HOLD_TITLE");
    while (flag && access(flag, F_OK) == 0) (void)usleep(1000);
    return real(c, mode, window, property, type, format, n, data);
}
