/* Two processes on one recover/: an editor against a Start, and two Starts on
 * what a dead editor left. Each stops at every step of recover_fixture.h, and
 * for each step i of the one and j of the other three schedules run:
 *   one to i, the other to j, the one to its end, the other to its end;
 *   the other to j, the one to i, the other to its end, the one to its end;
 *   one to i, the other to j, the one is killed, the other to its end.
 * Then both are killed and a last Start is judged. */
#include "recover_fixture.h"

#include <stdatomic.h>

typedef struct pair_case {
    const char *name, *script;
    int dead_at; /* < 0: script runs in process one. Else both are Starts, after a
                  * Start that died at this step of its own, 0 none */
} pair_case;

static const pair_case cases[] = {
    {"birth", "T", -1},
    {"rebuild", "Tr", -1},
    {"rebuild twice", "TrTr", -1},
    {"save, then a new file", "TpT", -1},
    {"save as with an edit in it", "TqX", -1},
    {"discard", "Td", -1},
    {"rebuild, then discard", "Trd", -1},
    {"two Starts", "TT", 0},
    {"two Starts after a save", "TpT", 0},
    {"two Starts, nothing unsaved", "Tp", 0},
    {"two Starts on a dead Start", "TT", 8},
    {"two Starts on a dead Start's rebuild", "TT", 14},
};
enum { CASE_COUNT = (int)(sizeof cases / sizeof *cases) };
typedef enum schedule { ONE_FIRST, OTHER_FIRST, ONE_KILLED, SCHEDULES } schedule;

typedef struct totals { _Atomic int next; _Atomic uint64_t runs, bad; } totals;
static totals *sum;
static char base_dir[P_MAX];
static const pair_case *now_case;
static text_class now_class;

/* ---- one process that can be moved step by step ------------------------------------ */

typedef struct proc { board *b; pid_t pid; int at; bool ended; void (*fn)(void); } proc;

static void editor_main(void)
{
    static editor a;
    tracked = false;
    editor_open(&a, now_class, false);
    tracked = true;
    run_script(&a, now_case->script);
    bd->done = true;
    (void)raise(SIGSTOP);
    /* The timer: by now the other holds nothing. */
    bd->hold = false;
    run_script(&a, "t");
}
static void start_one_main(void) { start(now_class, 0xb); }
static void start_two_main(void) { start(now_class, 0xc); }

static void launch(proc *p, void (*fn)(void), int first_node)
{
    memset(p->b, 0, sizeof *p->b);
    p->b->hold = true;
    p->b->node_count = first_node; /* the slots of all/ are shared out */
    p->at = 0;
    p->ended = false;
    (void)fflush(NULL);
    p->pid = fork();
    MUST(p->pid >= 0);
    if (p->pid != 0) return;
    bd = p->b;
    (void)raise(SIGSTOP); /* step 0: nothing done yet */
    tracked = true;
    fn();
    bd->done = true;
    (void)raise(SIGSTOP); /* it stays open */
    _exit(0);
}
static void wait_stop(proc *p)
{
    int status;
    MUST(waitpid(p->pid, &status, WUNTRACED) == p->pid);
    if (!WIFSTOPPED(status))
        FAIL("%s: a process failed (status %d) after:%s", now_case->name, status, p->b->trace);
}
/* Runs p to its step `to`, or to its end. */
static void move(proc *p, int to)
{
    while (p->at < to && !p->b->done) {
        MUST(kill(p->pid, SIGCONT) == 0);
        wait_stop(p);
        p->at++;
    }
}
static void end(proc *p)
{
    int status;
    if (p->pid == 0) return;
    MUST(kill(p->pid, SIGKILL) == 0);
    MUST(waitpid(p->pid, &status, 0) == p->pid && WIFSIGNALED(status));
    p->pid = 0;
}

/* ---- one run ---------------------------------------------------------------------------- */

static board *last_board, *dead_board;
static int slots; /* used by what the case began with */

static void plain_start(void *ctx) { (void)ctx; start(now_class, 0xd); }

static void begin_run(void)
{
    char from[P_MAX], to[P_MAX];
    set_root(base_dir, "run");
    root_reset();
    MUST(snprintf(from, sizeof from, "%s/first", base_dir) < P_MAX);
    MUST(link(from, in_root(to, "user", "p")) == 0);
    slots = 0;
    if (now_case->dead_at < 0) return;
    proc dead = {.b = dead_board};
    launch(&dead, editor_main, 0);
    wait_stop(&dead);
    move(&dead, INT32_MAX);
    end(&dead);
    MUST(!dead.b->appends_to_unlinked);
    slots = dead.b->node_count;
    if (now_case->dead_at == 0) return;
    dead.b = last_board;
    launch(&dead, start_one_main, slots);
    wait_stop(&dead);
    move(&dead, now_case->dead_at);
    MUST(!dead.b->done);
    end(&dead);
    slots = dead.b->node_count;
}

static void wrong(schedule how, int i, int j, const char *what, const board *one, const board *two)
{
    if (atomic_fetch_add(&sum->bad, 1) >= 8) return;
    (void)fprintf(stderr, "\nFAIL %s, %s, schedule %d, %d and %d: %s\n  one:%s\n  two:%s\n  last:%s\n", now_case->name,
                  class_name[now_class], (int)how, i, j, what, one->trace, two->trace, last_board->trace);
}

/* False when both were at their ends before i and j. */
static void run(schedule how, int i, int j, proc *one, proc *two, bool *one_short, bool *two_short)
{
    begin_run();
    bool starts = now_case->dead_at >= 0;
    launch(one, starts ? start_one_main : editor_main, slots);
    wait_stop(one);
    launch(two, start_two_main, slots + (NODES_MAX - slots) / 2);
    wait_stop(two);
    proc *a = how == OTHER_FIRST ? two : one, *b = how == OTHER_FIRST ? one : two;
    move(a, how == OTHER_FIRST ? j : i);
    move(b, how == OTHER_FIRST ? i : j);
    *one_short = one->b->done;
    *two_short = two->b->done;
    claim q;
    if (how == ONE_KILLED) {
        q = claim_of(one->b);
        end(one);
    } else {
        move(a, INT32_MAX);
    }
    move(b, INT32_MAX);
    if (how != ONE_KILLED && !starts) {
        move(one, INT32_MAX);
        MUST(kill(one->pid, SIGCONT) == 0);
        wait_stop(one);
        q = claim_of(one->b);
    }
    if (starts) q = claim_of(dead_board);
    atomic_fetch_add(&sum->runs, 1);

    if (one->b->appends_to_unlinked) wrong(how, i, j, "CURRENT over a file that is not at its name", one->b, two->b);
    int shown = (starts && how != ONE_KILLED ? one->b->opens : 0) + two->b->opens;
    if (shown > 1) wrong(how, i, j, "open in both", one->b, two->b);
    if (two->b->lost > 0 || (starts && one->b->lost > 0)) wrong(how, i, j, "told of a loss", one->b, two->b);
    if (how != ONE_KILLED && !starts && two->b->opens > 0)
        wrong(how, i, j, "a text that is open in its editor", one->b, two->b);
    if (how != ONE_KILLED && starts && q.lok > 0 && strcmp(now_case->script, "Tp") != 0 && shown != 1)
        wrong(how, i, j, "shown by neither", one->b, two->b);
    /* A mapped text after a save has no other way than to wait for the next one. */
    if (how != ONE_KILLED && !starts && one->b->state == RECOVER_OFF &&
        (one->b->why != RECOVER_WHY_SIZE || now_class != CLASS_MAPPED))
        wrong(how, i, j, "still OFF after a retry", one->b, two->b);

    if (one->pid != 0) end(one);
    end(two);
    char all[P_MAX];
    MUST(snprintf(all, sizeof all, "%s/all", root) < P_MAX);
    clear_dir(all);
    bd = last_board;
    memset(bd, 0, sizeof *bd);
    MUST(!child(plain_start, NULL, NULL));
    outcome o = outcome_take();
    const char *verdict = judge(&q, &o);
    if (verdict != NULL) wrong(how, i, j, verdict, one->b, two->b);
}

int main(int argc, char **argv)
{
    /* (G) Six parts side by side leave half of this 12-core machine to others. */
    enum { WORKERS = 6 };
    /* (P) Above the steps of every script here; checked below. */
    enum { STEPS = 128 };
    MUST(mkdir("build", 0700) == 0 || errno == EEXIST);
    MUST(mkdir("build/recover-pair", 0700) == 0 || errno == EEXIST);
    sum = mmap(NULL, sizeof *sum, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    MUST(sum != MAP_FAILED);
    pid_t pid[WORKERS];
    for (int w = 0; w < WORKERS; w++) {
        (void)fflush(NULL);
        pid[w] = fork();
        MUST(pid[w] >= 0);
        if (pid[w] != 0) continue;
        char cwd[256], p[P_MAX];
        MUST(getcwd(cwd, sizeof cwd) != NULL);
        MUST(snprintf(base_dir, sizeof base_dir, "%s/build/recover-pair/%d.%d", cwd, (int)getppid(), w) < P_MAX);
        MUST(mkdir(base_dir, 0700) == 0);
        MUST(snprintf(p, sizeof p, "%s/first", base_dir) < P_MAX);
        spill(p, FIRST.b, FIRST.n);
        proc one = {.b = board_make()}, two = {.b = board_make()};
        last_board = board_make();
        dead_board = board_make();
        /* One unit: a case, a class, a schedule and a step i; j runs through. */
        for (int u; (u = atomic_fetch_add(&sum->next, 1)) < CASE_COUNT * 2 * SCHEDULES * STEPS;) {
            int i = u % STEPS;
            schedule how = (schedule)(u / STEPS % SCHEDULES);
            now_class = u / STEPS / SCHEDULES % 2 == 0 ? CLASS_SMALL : CLASS_MAPPED;
            now_case = &cases[u / STEPS / SCHEDULES / 2];
            if (argc > 1 && strcmp(argv[1], now_case->name) != 0) continue;
            for (int j = 0;; j++) {
                bool one_short, two_short;
                run(how, i, j, &one, &two, &one_short, &two_short);
                if (i > 0 && one_short && one.at < i) break; /* no such step */
                MUST(i < STEPS - 1);
                if (two_short) break;
            }
        }
        _exit(0);
    }
    bool ok = true;
    for (int w = 0; w < WORKERS; w++) {
        int status;
        char p[P_MAX];
        static const char *const in[] = {"run/recover", "run/user", "run/all", "run"};
        MUST(waitpid(pid[w], &status, 0) == pid[w]);
        ok = ok && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        for (size_t i = 0; i < 4; i++) {
            (void)snprintf(p, sizeof p, "build/recover-pair/%d.%d/%s", (int)getpid(), w, in[i]);
            if (i < 3) clear_dir(p);
            (void)rmdir(p);
        }
        static const char *const file_in[] = {"first", "user"};
        for (size_t i = 0; i < 2; i++) {
            (void)snprintf(p, sizeof p, "build/recover-pair/%d.%d/%s", (int)getpid(), w, file_in[i]);
            (void)unlink(p);
        }
        (void)snprintf(p, sizeof p, "build/recover-pair/%d.%d", (int)getpid(), w);
        (void)rmdir(p);
    }
    printf("recover_pair_test: %llu runs of two processes, %llu wrong\n", (unsigned long long)sum->runs,
           (unsigned long long)sum->bad);
    return ok && sum->bad == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
