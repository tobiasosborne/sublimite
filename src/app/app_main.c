#include <stdio.h>
#include <string.h>

#include "app/app_loop.h"
#include "app/app_stream.h"
#include "os/os.h"

static int report(const char *what, const app_diagnosis *why)
{
    (void)fprintf(stderr, "%s: %s: %s %s %s\n", os_app_id(), what, app_origin_name(why->origin),
                  app_code_name(why->origin, why->code),
                  why->native ? app_code_name(APP_ORIGIN_OS, why->native) : "");
    return 1;
}

int app_headless(int fd, const char *journal_path)
{
    app *a = NULL;
    os_waitset outer = OS_WAITSET_INIT;
    app_result made = app_create(&a, fd, journal_path);
    if (made.status != APP_OK) return report("start", &made.why);
    os_err err = os_waitset_init(&outer);
    if (err == OS_OK) err = os_waitset_add(&outer, app_wait_fd(a), OS_WAIT_IN, 1);
    if (err != OS_OK) {
        app_diagnosis why = { .origin = APP_ORIGIN_OS, .code = (int)err };
        return report("wait", &why);
    }
    for (;;) {
        app_step_result r = app_step(a);
        if (r.step == APP_STEP_FAILED) return report("session", &r.why);
        if (r.step == APP_STEP_DONE) break;
        if (app_work_pending(a)) continue;
        os_wait_event ev;
        size_t n;
        (void)os_waitset_wait(&outer, app_next_deadline_ns(a), &ev, 1, &n);
    }
    app_destroy(a);
    os_waitset_close(&outer);
    return 0;
}

int app_main(int argc, char **argv)
{
    int fd = 0;
    char path[OS_PATH_MAX];
    if (argc != 3 || strcmp(argv[1], "--headless-fd") != 0) {
        (void)fputs("usage: --headless-fd FD\n", stderr);
        return 2;
    }
    for (const char *p = argv[2]; *p; p++) {
        if (*p < '0' || *p > '9' || fd > 100000) {
            (void)fputs("usage: --headless-fd FD\n", stderr);
            return 2;
        }
        fd = fd * 10 + (*p - '0');
    }
    os_err err = os_app_dir(OS_APP_DATA, path, sizeof path);
    size_t n = err == OS_OK ? strlen(path) : 0;
    static const char leaf[] = "/session.journal";
    if (err == OS_OK && n + sizeof leaf > sizeof path) err = OS_E_NAMETOOLONG;
    if (err != OS_OK) {
        app_diagnosis why = { .origin = APP_ORIGIN_OS, .code = (int)err };
        return report("data directory", &why);
    }
    memcpy(path + n, leaf, sizeof leaf);
    return app_headless(fd, path);
}
