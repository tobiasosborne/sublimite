/* Law 2 through the whole application: from the bytes of a TYPE in the
 * socket to the published change and its reply, the UI thread allocates
 * nothing. Release build, guard live. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app/app_loop.h"
#include "support/app_script.h"
#include "base/base.h"
#include "os/os.h"

/* The suites count turns through this seam; nothing to count here. */
app_step_result __real_app_step(app *a);
app_step_result __wrap_app_step(app *a);
app_step_result __wrap_app_step(app *a) { return __real_app_step(a); }

#define CHECK(x) do { if (!(x)) { \
    (void)fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

static char got[4096];

/* Turns until the reply that ends in mark is out, with no other caller. */
static bool drive(app *a, int fd, const char *mark)
{
    size_t have = 0;
    uint64_t deadline = os_now_ns() + UINT64_C(60000000000);   /* (G) a hang */
    while (os_now_ns() < deadline) {
        if (app_step(a).step == APP_STEP_FAILED) return false;
        ssize_t n = recv(fd, got + have, sizeof got - 1 - have, MSG_DONTWAIT);
        if (n > 0) have += (size_t)n;
        got[have] = 0;
        if (strstr(got, mark)) return true;
    }
    return false;
}

static bool say(int fd, const char *wire)
{
    size_t n = strlen(wire);
    return send(fd, wire, n, MSG_NOSIGNAL) == (ssize_t)n;
}

int main(void)
{
    int pair[2];
    char path[128];
    app *a;
    app_script_map();
    (void)mkdir("build", 0777);
    (void)mkdir("build/app-tests", 0777);
    (void)snprintf(path, sizeof path, "build/app-tests/law2-%ld.journal", (long)getpid());
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    CHECK(app_create(&a, pair[0], path).status == APP_OK);
    CHECK(say(pair[1], "10:1:1,3:NEW,,") && drive(a, pair[1], "OPENED"));
    CHECK(base_malloc_guard_active());

    /* The guard is live and sees this thread. */
    base_malloc_guard_begin();
    void *volatile probe = malloc(1);
    free(probe);
    CHECK(base_malloc_guard_end(NULL) != 0);

    size_t other;
    base_malloc_guard_begin();
    bool ok = say(pair[1], "15:1:2,4:TYPE,1:a,,") && drive(a, pair[1], "1:2,5:APPLY");
    for (int i = 0; ok && i < 2000; i++) {
        char wire[64];
        char id[16];
        (void)snprintf(id, sizeof id, "%d", i + 3);
        char body[48];
        int n = snprintf(body, sizeof body, "%zu:%s,4:TYPE,1:%c,", strlen(id), id, 'a' + i % 26);
        (void)snprintf(wire, sizeof wire, "%d:%s,", n, body);
        char mark[48];
        (void)snprintf(mark, sizeof mark, "%zu:%s,5:APPLY", strlen(id), id);
        ok = say(pair[1], wire) && drive(a, pair[1], mark);
    }
    ok = ok && say(pair[1], "16:4:9000,6:SELECT,,") ;
    size_t count = base_malloc_guard_end(&other);
    (void)printf("law2_app_test: 2001 keys through the stream active=%d count=%zu\n",
                 (int)base_malloc_guard_active(), count);
    CHECK(ok && count == 0 && base_malloc_guard_active());
    CHECK(drive(a, pair[1], "REFUSED"));
    CHECK(say(pair[1], "14:4:9001,4:QUIT,,") && drive(a, pair[1], "CLOSED_SESSION"));
    while (app_step(a).step == APP_STEP_MORE) { }
    app_destroy(a);
    close(pair[1]);
    return 0;
}
