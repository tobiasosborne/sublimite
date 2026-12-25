#include <stdio.h>
#include <string.h>

#include "app/app_alone.h"
#include "app/app_loop.h"
#include "app/app_stream.h"
#include "app/app_window.h"
#include "config/config.h"
#include "os/os.h"
#include "trace/trace.h"

typedef struct app_arguments {
    int headless_fd;            /* -1: a window */
    const char *trace;          /* where the measurements go, or NULL */
    app_window_options window;
} app_arguments;

static int usage(void)
{
    (void)fprintf(stderr, "usage: %s [--font-size POINTS] [--trace PATH] [FILE]\n       %s --headless-fd FD\n",
                  os_app_id(), os_app_id());
    return 2;
}

static int report(const char *what, const app_diagnosis *why)
{
    (void)fprintf(stderr, "%s: %s: %s %s %s\n", os_app_id(), what, app_origin_name(why->origin),
                  app_code_name(why->origin, why->code),
                  why->native ? app_code_name(APP_ORIGIN_OS, why->native) : "");
    return 1;
}

static int report_os(const char *what, os_err err)
{
    app_diagnosis why = { .origin = APP_ORIGIN_OS, .code = (int)err };
    return report(what, &why);
}

/* One loop for both programs. */
static int serve(app *a)
{
    os_waitset outer = OS_WAITSET_INIT;
    os_err err = os_waitset_init(&outer);
    if (err == OS_OK) err = os_waitset_add(&outer, app_wait_fd(a), OS_WAIT_IN, 1);
    if (err != OS_OK) return report_os("wait", err);
    for (;;) {
        app_step_result r = app_step(a);
        switch (r.step) {
        case APP_STEP_FAILED: return report("session", &r.why);
        case APP_STEP_ABANDONED: return 0;
        case APP_STEP_DONE:
            app_destroy(a);
            os_waitset_close(&outer);
            return 0;
        case APP_STEP_MORE: break;
        }
        if (app_work_pending(a)) continue;
        os_wait_event ev;
        size_t n;
        (void)os_waitset_wait(&outer, app_next_deadline_ns(a), &ev, 1, &n);
    }
}

int app_headless(int fd, const char *journal_path)
{
    app *a = NULL;
    app_result made = app_create(&a, fd, journal_path);
    if (made.status != APP_OK) return report("start", &made.why);
    return serve(a);
}

/* One journal from run to run. */
static os_err journal_name(char *out, size_t cap)
{
    static const char leaf[] = "/session.journal";
    os_err err = os_app_dir(OS_APP_DATA, out, cap);
    if (err != OS_OK) return err;
    size_t n = strlen(out);
    if (n + sizeof leaf > cap) return OS_E_NAMETOOLONG;
    memcpy(out + n, leaf, sizeof leaf);
    return OS_OK;
}

static bool number(const char *text, bool fraction, double *out)
{
    double value = 0, unit = 1;
    bool point = false, any = false;
    for (const char *p = text; *p; p++) {
        if (*p == '.' && fraction && !point) {
            point = true;
            continue;
        }
        if (*p < '0' || *p > '9' || value > 100000) return false;
        any = true;
        value = value * 10 + (*p - '0');
        if (point) unit *= 10;
    }
    *out = value / unit;
    return any;
}

static bool parse(int argc, char **argv, app_arguments *out)
{
    config_settings settings = config_load();
    *out = (app_arguments){ .headless_fd = -1,
        .window = { .font_points = settings.font_points, .note = settings.note } };
    double value;
    bool names = false;     /* after "--" */
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!names && !strcmp(arg, "--")) {
            names = true;
        } else if (!names && !strcmp(arg, "--headless-fd") && i + 1 < argc) {
            if (!number(argv[++i], false, &value)) return false;
            out->headless_fd = (int)value;
        } else if (!names && !strcmp(arg, "--font-size") && i + 1 < argc) {
            if (!number(argv[++i], true, &value) || value <= 0) return false;
            out->window.font_points = value;
        } else if (!names && !strcmp(arg, "--trace") && i + 1 < argc) {
            out->trace = argv[++i];
        } else if ((!names && arg[0] == '-') || out->window.path || !arg[0]) {
            return false;
        } else {
            out->window.path = arg;
        }
    }
    return out->headless_fd < 0 || !out->window.path;
}

/* The ring as a dump, and the allocator's line on stderr. The threads that
 * trace have ended with the session. */
static int measured(const char *path, const app_measure *m)
{
    char at[OS_PATH_MAX];
    size_t n = strlen(path), leaf = n;
    if (n >= sizeof at) return report_os("trace", OS_E_NAMETOOLONG);
    while (leaf && path[leaf - 1u] != '/') leaf--;
    memcpy(at, path, leaf);
    if (!leaf) at[leaf++] = '.';
    at[leaf] = 0;
    os_dir dir;
    os_file out;
    os_err err = os_dir_open(&dir, at);
    if (err != OS_OK) return report_os("trace", err);
    err = os_file_open_at(&out, &dir, strrchr(path, '/') ? strrchr(path, '/') + 1 : path,
                          OS_OPEN_WRITE | OS_OPEN_CREATE | OS_OPEN_TRUNC);
    os_dir_close(&dir);
    if (err != OS_OK) return report_os("trace", err);
    int failed = trace_dump(&out);
    os_file_close(&out);
    (void)fprintf(stderr, "%s: guard active=%d keys=%llu ui=%zu other=%zu\n", os_app_id(),
                  base_malloc_guard_active(), (unsigned long long)m->keys, m->own, m->other);
    return failed ? 1 : 0;
}

/* (G) How long a second start waits for the first one to answer or to end:
 * longer than a turn of either, shorter than somebody starts to wonder. */
#define HAND_OVER_NS UINT64_C(2000000000)
#define HAND_OVER_PAUSE_NS UINT64_C(20000000)

/* A session of this start, or the file handed to the editor that has it:
 * then OK, and *out stays NULL. */
static app_result session(app **out, const char *journal, const char *path)
{
    uint64_t until = os_now_ns() + HAND_OVER_NS;
    for (;;) {
        app_result made = app_create(out, -1, journal);
        if (made.status != APP_REFUSED || made.why.origin != APP_ORIGIN_APP || made.why.code != APP_ERR_LOCKED)
            return made;
        uint64_t now = os_now_ns();
        if (now >= until) return made;
        app_result given = app_hand_over(journal, path, (int)((until - now) / 1000000u) + 1);
        if (given.status != APP_WAIT) return given;
        os_sleep_ns(HAND_OVER_PAUSE_NS);
    }
}

static int not_started(const app_diagnosis *why, const char *journal)
{
    if (why->origin != APP_ORIGIN_APP || why->code != APP_ERR_LOCKED) return report("start", why);
    (void)fprintf(stderr, "%s: another editor has %s open and does not answer\n", os_app_id(), journal);
    return 1;
}

int app_main(int argc, char **argv)
{
    app_arguments args;
    char journal[OS_PATH_MAX];
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        (void)usage();
        return 0;
    }
    if (!parse(argc, argv, &args)) return usage();
    if (args.window.path && strlen(args.window.path) >= OS_PATH_MAX)
        return report_os("file name", OS_E_NAMETOOLONG);
    os_err err = journal_name(journal, sizeof journal);
    if (err != OS_OK) return report_os("data directory", err);
    if (args.headless_fd >= 0) return app_headless(args.headless_fd, journal);
    app *a = NULL;
    app_measure measure = { 0 };
    if (args.trace) {
        if (trace_thread_register() < 0) return report_os("trace", OS_E_BUSY);
        args.window.measure = &measure;
    }
    app_result made = session(&a, journal, args.window.path);
    if (made.status == APP_OK && !a) return 0;
    if (made.status == APP_OK) made = app_window_open(a, &args.window);
    if (made.status != APP_OK) return not_started(&made.why, journal);
    int status = serve(a);
    return status || !args.trace ? status : measured(args.trace, &measure);
}
