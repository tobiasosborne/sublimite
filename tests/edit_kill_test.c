/* Process kills under the edit kernel (v2-0fv.31): a real process edits on a
 * named journal over a mapped file and dies by SIGKILL at each record of one
 * command, inside and after its write, and around the reply. Keys of
 * two other buffers are acknowledged between the records (A28). Ports v1's
 * journal_group_test and dataloss_test's torn_undo_group.
 *
 * Two judges read what is left: the landed reader counts each buffer's whole
 * commands, and journal_recover rebuilds the texts. A kill keeps the page
 * cache, so the count is exact: every acknowledged command, and one more only
 * if its last record was written in full. */
#include "support/edit_named.h"

#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>

enum { A, B, C, BUFFERS };
/* (G) Bytes all lives of one run may write, journals and files together. */
#define WRITE_CAP ((uint64_t)64 << 20)
/* (G) Campaigns side by side: with the lane's own job, four processes. */
enum { WORKERS = 3 };
/* (P) v1's paste: one full slice and a short last one. */
enum { PASTE = JOURNAL_LITERAL_LIMIT + 4, FILE_BYTES = 20000 };
/* (P) v1's torn_undo_group: 16 slices of 16,384 B. */
enum { TORN = 262144, TEXT_MAX = TORN + FILE_BYTES };

typedef struct outside {
    uint64_t owner[BUFFERS], source;
    uint32_t told[BUFFERS]; /* acknowledged commands */
    uint32_t before;        /* A's, when the action begins */
    uint32_t steps, finished, armed;
} outside;
static outside *out; /* one for each worker */

/* All workers. */
typedef struct tally { uint64_t written; uint32_t next, ran; } tally;
static tally *all;

static void wrote(size_t n)
{
    REQUIRE(__atomic_add_fetch(&all->written, n, __ATOMIC_SEQ_CST) <= WRITE_CAP);
}

/* ---- the kill ---- */
/* Nothing is written between two steps, so "after" is also "before the next". */
typedef enum moment { BEFORE, INSIDE, AFTER } moment;
static uint32_t kill_at, tear_at; /* 1-based steps of the action; 0: none */
static moment kill_when;

static bool now(moment when)
{
    return out->armed && kill_at == out->steps && kill_when == when;
}
static void step_begins(void)
{
    if (out->armed) out->steps++;
    if (now(BEFORE)) (void)raise(SIGKILL);
}
static void step_ends(void)
{
    if (now(AFTER) || now(INSIDE)) (void)raise(SIGKILL);
}
os_err __real_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    step_begins();
    if (now(INSIDE) || (out->armed && tear_at == out->steps)) n /= 2;
    wrote(n);
    os_err e = __real_os_file_pwrite_once(f, b, n, at, did);
    step_ends();
    return e;
}
/* No barrier is part of a command. */
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f) { (void)f; return OS_OK; }
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d) { (void)d; return OS_OK; }

/* ---- the texts, as a flat model says ---- */
typedef struct flat { size_t n; uint8_t at[TEXT_MAX]; } flat;
static uint8_t disk[FILE_BYTES], paste[TORN];
static flat before, after;

static void flat_splice(flat *t, edit_splice s)
{
    memmove(t->at + s.off + s.length, t->at + s.off + s.remove, t->n - s.off - s.remove);
    if (s.length) memcpy(t->at + s.off, s.bytes, s.length);
    t->n = t->n - s.remove + s.length;
}

/* ---- the commands ---- */
typedef enum action { KEY, UNDO, REDO, REPLACE, OVER } action;
typedef struct scenario {
    const char *name;
    action act;
    bool untitled;          /* else A is the mapped file */
    bool embargoed;         /* before the action */
    bool strikes;           /* the embargo comes after the action's BEGIN */
    size_t splices;
    edit_splice splice[3];  /* the command undone, redone or made */
    bool narrow;            /* a long group: fewer keys between, and after every 16th record only */
} scenario;

static const uint8_t one_byte[] = "x";
/* A third splice cuts across the first one's end, so its undo restores the
 * file's bytes and typed ones side by side: 16 B a piece and more, or undo
 * would keep one copy (undo.c, prepare_inverse). */
static const scenario scenarios[] = {
    {.name = "key", .act = KEY, .splices = 1, .splice = {{7, 0, one_byte, 1}}},
    {.name = "undo-one", .act = UNDO, .splices = 1, .splice = {{9000, 5000, NULL, 0}}},
    {.name = "undo", .act = UNDO, .splices = 3,
     .splice = {{9000, 5000, paste, PASTE}, {100, 24, NULL, 0}, {8926, 100, paste, 3}}},
    {.name = "undo-by-value", .act = UNDO, .embargoed = true, .splices = 3,
     .splice = {{9000, 5000, paste, 1}, {100, 24, NULL, 0}, {8926, 101, NULL, 0}}},
    {.name = "undo-begun-again", .act = UNDO, .strikes = true, .splices = 3,
     .splice = {{9000, 5000, paste, 1}, {100, 24, NULL, 0}, {8926, 101, NULL, 0}}},
    {.name = "redo", .act = REDO, .splices = 3,
     .splice = {{9000, 5000, paste, PASTE}, {100, 24, NULL, 0}, {8926, 100, paste, 3}}},
    {.name = "replace", .act = REPLACE, .splices = 1, .splice = {{0, FILE_BYTES, one_byte, 1}}},
    {.name = "paste", .act = OVER, .splices = 1, .splice = {{0, FILE_BYTES, paste, PASTE}}},
    {.name = "torn-undo-group", .act = UNDO, .untitled = true, .splices = 1,
     .splice = {{0, TORN, one_byte, 1}}, .narrow = true},
};

/* A's text just before and after the action. */
static void model(const scenario *s)
{
    before.n = s->untitled ? TORN : FILE_BYTES;
    memcpy(before.at, s->untitled ? paste : disk, before.n);
    after = before;
    for (size_t i = 0; i < s->splices; i++) flat_splice(&after, s->splice[i]);
    if (s->act != UNDO) return;
    static flat swap;
    swap = before;
    before = after;
    after = swap;
}

/* The other buffers are typed at the end: the k-th key is a letter of k. */
static uint8_t letter(size_t buffer, uint32_t k) { return (uint8_t)('a' + (k * 7 + buffer) % 26); }

/* ---- the dying process ---- */
static session life;
static named edits[BUFFERS];

static void reply(size_t buffer)
{
    step_begins();
    ef_submit(edits[buffer].edit);
    __atomic_add_fetch(&out->told[buffer], 1u, __ATOMIC_SEQ_CST);
    step_ends();
}

static void press(size_t buffer)
{
    uint32_t k = out->told[buffer];
    uint8_t ch = letter(buffer, k);
    edit_result r = edit_replace(edits[buffer].edit, EDIT_TYPE, (edit_splice){k, 0, &ch, 1}, 0);
    while (r == EDIT_SUSPENDED) {
        REQUIRE(journal_reconcile(life.r.j) == JOURNAL_OK);
        r = edit_continue(edits[buffer].edit, 0);
    }
    REQUIRE(r == EDIT_OK);
    reply(buffer);
}

static edit_result start(const scenario *s, action act)
{
    switch (act) {
    case UNDO: return edit_replay(edits[A].edit, UNDO_REPLAY_UNDO, 0);
    case REDO: return edit_replay(edits[A].edit, UNDO_REPLAY_REDO, 0);
    case KEY:
    case REPLACE: return edit_replace(edits[A].edit, EDIT_TYPE, s->splice[0], 0);
    case OVER: break;
    }
    return edit_apply_plan(edits[A].edit, s->splice, s->splices, (edit_selection){0});
}

static void settle(edit_result r)
{
    REQUIRE(named_finish(&life, &edits[A], r) == EDIT_OK);
    reply(A);
}

/* The begun group of the action is on the image. */
static bool begun(void)
{
    image im;
    image_read(&im, life.r.fd);
    unsigned begins = image_count(&im, JOURNAL_REC_COMMAND_BEGIN, out->owner[A]);
    unsigned ends = image_count(&im, JOURNAL_REC_COMMAND_COMMIT, out->owner[A]);
    image_free(&im);
    return begins > ends;
}

static void child(const place *p, const char *source, const scenario *s)
{
    piece_reserve *reserve;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    session_start(&life, fixture_pool(), reserve, p->path, 0);
    if (s->untitled) named_untitled(&life, &edits[A]);
    else named_file(&life, &edits[A], source);
    named_untitled(&life, &edits[B]);
    named_untitled(&life, &edits[C]);
    for (size_t b = 0; b < BUFFERS; b++) out->owner[b] = edits[b].owner;
    press(B);
    press(C);
    if (s->untitled) settle(edit_apply_plan(edits[A].edit, &(edit_splice){0, 0, paste, TORN}, 1, (edit_selection){0}));
    if (s->act == UNDO || s->act == REDO) settle(start(s, OVER));
    if (s->act == REDO) settle(start(s, UNDO));
    if (s->embargoed) REQUIRE(named_embargo(&life, edits[B].owner, edits[A].source) == JOURNAL_OK);
    out->before = out->told[A];

    out->armed = 1;
    edit_result r = start(s, s->act);
    bool strike = s->strikes;
    for (uint32_t turn = 0; r != EDIT_OK; turn++) {
        if (r == EDIT_SUSPENDED) {
            REQUIRE(journal_reconcile(life.r.j) == JOURNAL_OK);
        } else {
            REQUIRE(r == EDIT_MORE);
            if (!s->narrow || turn % 8 == 0) press(B);
            if (!s->narrow && turn % 2) press(C);
        }
        r = edit_continue(edits[A].edit, 0);
        if (strike && r == EDIT_MORE && begun()) {
            REQUIRE(named_embargo(&life, edits[B].owner, edits[A].source) == JOURNAL_OK);
            strike = false;
        }
    }
    reply(A);
    press(B);
    REQUIRE(!strike);
    __atomic_store_n(&out->finished, 1u, __ATOMIC_SEQ_CST);
    _exit(0);
}

/* ---- the judges ---- */
static uint32_t old_side, new_side, cut; /* cut: the image ended inside a record */
static uint32_t unanswered;              /* new, and killed before the reply */

static void judge(const place *p, bool killed)
{
    uint32_t whole[BUFFERS];
    int fd = open(p->path, O_RDONLY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    image im;
    image_read(&im, fd);
    /* Only a record cut short leaves a tail. */
    REQUIRE(im.err == (im.plan.prefix.valid_bytes == im.size ? JOURNAL_CODEC_OK : JOURNAL_CODEC_TRUNCATED));
    cut += im.err == JOURNAL_CODEC_TRUNCATED;
    for (size_t b = 0; b < BUFFERS; b++) {
        whole[b] = image_commands(&im, out->owner[b]);
        REQUIRE(whole[b] >= out->told[b] && whole[b] <= out->told[b] + killed);
    }
    image_free(&im);
    close(fd);
    REQUIRE(whole[A] == out->before || whole[A] == out->before + 1);

    piece_reserve *reserve;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    work_pool *pool = fixture_pool();
    session s;
    session_start(&s, pool, reserve, p->path, 0);
    REQUIRE(s.result.status == JOURNAL_OK && s.damages == 0);
    const flat *text = whole[A] == out->before ? &before : &after;
    REQUIRE(text_is(&s, out->owner[A], text->at, text->n));
    for (size_t b = B; b <= C; b++) {
        uint8_t want[4096];
        REQUIRE(whole[b] <= sizeof want);
        for (uint32_t k = 0; k < whole[b]; k++) want[k] = letter(b, k);
        REQUIRE(text_is(&s, out->owner[b], want, whole[b]));
    }
    session_close(&s);
    work_pool_shutdown(pool);
    free(pool);
    piece_reserve_destroy(reserve);
    old_side += text == &before;
    new_side += text == &after;
    unanswered += whole[A] > out->told[A];
}

/* One life and what it left. False once the kill lies past its end. */
static bool one_life(const scenario *s, const char *source, uint32_t tear, uint32_t at, moment when)
{
    place p = place_new();
    memset(out, 0, sizeof *out);
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (!pid) {
        tear_at = tear;
        kill_at = at;
        kill_when = when;
        child(&p, source, s);
    }
    int status;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    bool killed = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    REQUIRE(killed || (WIFEXITED(status) && WEXITSTATUS(status) == 0 && out->finished));
    out->armed = 0;
    judge(&p, killed);
    place_remove(&p);
    return killed;
}

static void campaign(const scenario *s)
{
    place p = place_new();
    char source[256];
    REQUIRE(snprintf(source, sizeof source, "%s/text", p.dir) < (int)sizeof source);
    put_file(source, disk, sizeof disk);
    wrote(sizeof disk);
    model(s);
    uint32_t lives = 1, at = 0, torn = 0;
    REQUIRE(one_life(s, source, 0, 1, BEFORE));
    for (bool killed = true; killed;) {
        at++;
        killed = one_life(s, source, 0, at, INSIDE);
        lives++;
        if (s->narrow && at % 16 && killed) continue;
        (void)one_life(s, source, 0, at, AFTER);
        lives++;
    }
    uint32_t steps = at - 1;
    /* The narrow one's end: its marker, two replies and a last key. */
    for (at = steps - 4; s->narrow && at < steps; at++, lives++) (void)one_life(s, source, 0, at, AFTER);
    /* A short write, then the kill at its repair. */
    for (uint32_t tear = 1; tear < steps && !s->narrow; tear++, torn += 2) {
        (void)one_life(s, source, tear, tear + 1, BEFORE);
        (void)one_life(s, source, tear, tear + 1, AFTER);
    }
    REQUIRE(old_side && new_side && cut && unanswered);
    place_remove(&p);
    printf("edit_kill_test: %-16s %3u steps, %3u kills, %3u at a repair: %u old, %u new (%u unanswered), %u cut\n",
           s->name, steps, lives, torn, old_side, new_side, unanswered, cut);
    (void)fflush(stdout);
}

static void work(const char *only)
{
    out = mmap(NULL, sizeof *out, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    REQUIRE(out != MAP_FAILED);
    const uint32_t count = sizeof scenarios / sizeof *scenarios;
    for (uint32_t i; (i = __atomic_fetch_add(&all->next, 1u, __ATOMIC_SEQ_CST)) < count;) {
        if (only && strcmp(only, scenarios[i].name) != 0) continue;
        old_side = new_side = cut = unanswered = 0;
        campaign(&scenarios[i]);
        __atomic_add_fetch(&all->ran, 1u, __ATOMIC_SEQ_CST);
    }
}

int main(int argc, char **argv)
{
    all = mmap(NULL, sizeof *all, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    REQUIRE(all != MAP_FAILED && argc <= 2);
    for (size_t i = 0; i < sizeof disk; i++) disk[i] = (uint8_t)(i * 7 + i / 251);
    for (size_t i = 0; i < sizeof paste; i++) paste[i] = (uint8_t)(i * 5 + i / 127);
    pid_t workers[WORKERS];
    for (size_t i = 0; i < WORKERS; i++) {
        workers[i] = fork();
        REQUIRE(workers[i] >= 0);
        if (workers[i]) continue;
        work(argc > 1 ? argv[1] : NULL);
        exit(0);
    }
    bool good = true;
    for (size_t i = 0; i < WORKERS; i++) {
        int status;
        REQUIRE(waitpid(workers[i], &status, 0) == workers[i]);
        good &= WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    REQUIRE(good && all->ran == (argc > 1 ? 1 : sizeof scenarios / sizeof *scenarios));
    printf("edit_kill_test: ok, %.1f MB written\n", (double)all->written / 1e6);
    return 0;
}
