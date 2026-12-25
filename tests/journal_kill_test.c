/* L2 journal kills (v2-0fv.29): a real process types, saves and restarts, and
 * dies by SIGKILL at each of its disk steps in turn, before, inside and after
 * the write. PLAN 4.2 at journal level: what was acknowledged is there, whole;
 * what was in flight is there whole or not at all. Ports v1's journal_kill_test
 * (group and script) and journal_hot_exit_test (the session, and a kill of the
 * restart itself). */
#include "journal_kill.h"

#define BUFFERS 4u
#define TEXT 512u

/* What the dying process told the outside, in shared memory: a buffer's text
 * at its last acknowledgement, and the text under way. */
typedef struct line { uint32_t n; char at[TEXT]; } line;
typedef struct outside {
    line told[BUFFERS], next[BUFFERS];
    uint32_t under_way[BUFFERS]; /* next is submitted and not yet told */
    uint64_t owner[BUFFERS];
    kill_count at;
    uint32_t finished;
    uint32_t taken, let_go; /* the damage report: L5 has it, and has released it */
} outside;
static outside *out;
static unsigned copies_kept;

/* ---- the editor's half: text in memory, told after the record ---- */
typedef struct editor {
    session s;
    line text[BUFFERS]; /* what the user sees */
} editor;

static void line_insert(line *l, uint32_t at, char ch)
{
    REQUIRE(l->n < TEXT && at <= l->n);
    memmove(l->at + at + 1, l->at + at, l->n - at);
    l->at[at] = ch;
    l->n++;
}

static void line_delete(line *l, uint32_t at, uint32_t n)
{
    REQUIRE(at + n <= l->n);
    memmove(l->at + at, l->at + at + n, l->n - at - n);
    l->n -= n;
}

static void telling(editor *e, unsigned b)
{
    out->next[b] = e->text[b];
    __atomic_store_n(&out->under_way[b], 1u, __ATOMIC_SEQ_CST);
}

static void told(editor *e, unsigned b)
{
    (void)e;
    out->told[b] = out->next[b];
    __atomic_store_n(&out->under_way[b], 0u, __ATOMIC_SEQ_CST);
}

static void accept_final(editor *e, unsigned b, journal_command *c)
{
    telling(e, b);
    journal_request *q = journal_command_final(c);
    REQUIRE(journal_request_result(q).status == JOURNAL_OK);
    told(e, b);
    journal_request_release(q);
}

static void press(editor *e, unsigned b, uint32_t at, char ch)
{
    journal_command *c = key_begin(&e->s.r, out->owner[b], 1);
    fill_insert(c, at, &ch, 1);
    line_insert(&e->text[b], at, ch);
    accept_final(e, b, c);
}

/* A replacement: DELETE and one INSERT per byte, with others typing between. */
static void replace(editor *e, unsigned b, uint32_t at, uint32_t del, const char *with, bool others)
{
    uint32_t n = (uint32_t)strlen(with);
    journal_member_claim m = {.count = 1u + n, .framed_bytes = 48 + 41 * (uint64_t)n, .largest_frame = 48};
    journal_command *c = NULL;
    size_t len = 0;
    REQUIRE(journal_command_begin(e->s.r.j, out->owner[b], m, JOURNAL_REC_COMMAND_COMMIT, 0, &c) == JOURNAL_OK);
    journal_delete d = {at, del};
    REQUIRE(journal_delete_encode(journal_command_payload(c), 16, &len, &d) == JOURNAL_CODEC_OK);
    REQUIRE(journal_command_member(c, JOURNAL_REC_COMMAND_DELETE, 16) == JOURNAL_OK);
    line_delete(&e->text[b], at, del);
    for (uint32_t i = 0; i < n; i++) {
        if (others) press(e, (b + 1) % BUFFERS, 0, (char)('0' + i));
        REQUIRE(member_insert(c, at + i, with[i]) == JOURNAL_OK);
        line_insert(&e->text[b], at + i, with[i]);
    }
    accept_final(e, b, c);
}

static journal_request *checkpoint(editor *e, unsigned b, uint64_t id)
{
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    journal_request *q = NULL;
    REQUIRE(piece_open_copy(e->s.reserve, (const uint8_t *)e->text[b].at, e->text[b].n, &t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(t, &snap) == PIECE_OK);
    REQUIRE(journal_checkpoint_request(e->s.r.j, out->owner[b], snap, (journal_checkpoint_goal){.current_id = id},
                                       NULL, NULL, NULL, &q) == JOURNAL_OK);
    piece_snapshot_release(snap);
    piece_close(t);
    return q;
}

static void sync_all(editor *e)
{
    journal_command *c = key_begin(&e->s.r, out->owner[0], 1);
    fill_insert(c, 0, "$", 1);
    line_insert(&e->text[0], 0, '$');
    telling(e, 0);
    journal_request *q = journal_command_final(c), *sync = NULL;
    journal_position at = journal_request_result(q).position;
    told(e, 0);
    journal_request_release(q);
    REQUIRE(journal_sync(e->s.r.j, NULL, at, &sync) == JOURNAL_OK);
    REQUIRE(session_finish(&e->s, sync).publication == JOURNAL_DURABLE);
}

/* ---- the traces ---- */

/* Groups and checkpoints of two buffers, keys of both among their members. */
static void run_groups(editor *e, const place *p, uint64_t seed)
{
    (void)p;
    (void)seed;
    press(e, 0, 0, 'a');
    press(e, 0, 1, 'b');
    press(e, 0, 2, 'c');
    replace(e, 0, 0, 2, "XY", true);
    journal_request *q = checkpoint(e, 0, 5), *r = checkpoint(e, 1, 6);
    press(e, 0, 1, 'k');
    session_turn(&e->s);
    press(e, 1, 0, 'l');
    session_turn(&e->s);
    replace(e, 0, 1, 1, "zz", true);
    REQUIRE(session_finish(&e->s, r).status == JOURNAL_OK);
    REQUIRE(session_finish(&e->s, q).status == JOURNAL_OK);
    press(e, 0, 0, '!');
    sync_all(e);
    press(e, 1, 0, '?');
}

/* v1's random script, and a mix of everything above. */
static void run_script(editor *e, const place *p, uint64_t seed)
{
    (void)p;
    journal_request *open = NULL;
    for (unsigned i = 0; i < 40; i++) {
        seed = seed * UINT64_C(6364136223846793005) + 1442695040888963407u;
        uint32_t x = (uint32_t)(seed >> 33);
        unsigned b = x % BUFFERS;
        line *l = &e->text[b];
        uint32_t at = (x >> 4) % (l->n + 1);
        switch ((x >> 12) % 8) {
        case 0:
            if (at < l->n) replace(e, b, at, 1, "rep", x >> 31);
            break;
        case 1:
            if (open) REQUIRE(session_finish(&e->s, open).status != JOURNAL_WAIT);
            open = checkpoint(e, b, 100 + i);
            break;
        case 2: sync_all(e); break;
        case 3: session_turn(&e->s); break;
        default: press(e, b, at, (char)('A' + x % 26)); break;
        }
    }
    if (open) REQUIRE(session_finish(&e->s, open).status != JOURNAL_WAIT);
}

/* A save of buffer 0 onto its file. The rename is the test's own step. */
static void run_save(editor *e, const place *p, uint64_t seed)
{
    (void)seed;
    char f[256];
    REQUIRE(snprintf(f, sizeof f, "%s/text", p->dir) < (int)sizeof f);
    press(e, 0, 0, 'a');
    press(e, 1, 0, 'b');
    uint64_t displaced = 0;
    for (int again = 0; again < 2; again++) {
        saving v;
        saving_begin(&e->s.r, &v, out->owner[0], displaced, f, e->text[0].at, e->text[0].n, 50 + (uint64_t)again);
        press(e, 0, 1, 'x');
        saving_prepared(&e->s.r, &v);
        press(e, 0, 0, 'y');
        os_dir dir;
        REQUIRE(os_dir_open(&dir, p->dir) == OS_OK);
        REQUIRE(os_rename_at(&dir, "text.tmp", &dir, "text", OS_RENAME_REPLACE) == OS_OK);
        os_dir_close(&dir);
        press(e, 0, 0, 'z');
        saving_declared(&e->s.r, &v);
        saving_finished(&e->s.r, &v);
        journal_cutoff_release(v.cutoff);
        displaced = v.info.new_key;
        press(e, 0, 0, 'w');
    }
}

static void install(const place *p)
{
    os_dir dir;
    REQUIRE(os_dir_open(&dir, p->dir) == OS_OK);
    REQUIRE(os_rename_at(&dir, "text.tmp", &dir, "text", OS_RENAME_REPLACE) == OS_OK);
    REQUIRE(os_dir_sync(&dir) == OS_OK);
    os_dir_close(&dir);
}

static void mend(editor *e)
{
    for (journal_err got; (got = journal_reconcile(e->s.r.j)) != JOURNAL_OK;) {
        REQUIRE(got == JOURNAL_WAIT);
        session_turn(&e->s);
        /* The user types on. What is accepted must be there after any kill. */
        journal_command *c = NULL;
        if (journal_command_begin(e->s.r.j, out->owner[3], (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c) ==
            JOURNAL_OK) {
            fill_insert(c, 0, "e", 1);
            line_insert(&e->text[3], 0, 'e');
            accept_final(e, 3, c);
        }
        if (!journal_runnable(e->s.r.j)) os_sleep_ns(20000);
    }
}

/* A writeback is lost while a save, a group and a torn key are open. All three
 * go on in the fresh image. */
static void run_lost(editor *e, const place *p, uint64_t seed)
{
    (void)seed;
    char f[256];
    REQUIRE(snprintf(f, sizeof f, "%s/text", p->dir) < (int)sizeof f);
    rig *r = &e->s.r;
    press(e, 0, 0, 'a');
    press(e, 1, 0, 'b');
    saving v;
    saving_begin(r, &v, out->owner[0], 0, f, e->text[0].at, e->text[0].n, 50);
    saving_prepared(r, &v);
    journal_command *c = NULL;
    REQUIRE(group_begin(r, out->owner[1], 2, &c) == JOURNAL_OK && member_insert(c, 0, 'M') == JOURNAL_OK);
    line_insert(&e->text[2], 0, 'k');
    telling(e, 2);
    journal_request *k = key(r, out->owner[2], 0, 'k'), *y = NULL;
    told(e, 2);
    REQUIRE(journal_sync(r->j, NULL, journal_request_result(k).position, &y) == JOURNAL_OK);
    journal_request_release(k);
    barrier_lost = true;
    session_turn(&e->s); /* seals and submits */
    line_insert(&e->text[2], 0, 't');
    telling(e, 2);
    tear_record = true;
    k = key(r, out->owner[2], 0, 't');
    REQUIRE(journal_request_result(k).status == JOURNAL_WAIT);
    REQUIRE(session_finish(&e->s, y).status == JOURNAL_IO);
    REQUIRE(journal_state(r->j) == JOURNAL_WRITEBACK_LOST);
    mend(e);
    REQUIRE(journal_request_result(k).publication == JOURNAL_DURABLE);
    told(e, 2);
    journal_request_release(k);
    press(e, 3, 0, 'n');
    REQUIRE(member_insert(c, 1, 'N') == JOURNAL_OK);
    line_insert(&e->text[1], 0, 'M');
    line_insert(&e->text[1], 1, 'N');
    accept_final(e, 1, c);
    install(p);
    saving_declared(r, &v);
    saving_finished(r, &v);
    journal_cutoff_release(v.cutoff);
    press(e, 0, 0, 'w');
    sync_all(e);
}

/* One rotation; the user types while the worker writes, or not. */
static void rotate(editor *e, bool typing, journal_err expected)
{
    journal_request *q = NULL;
    REQUIRE(journal_rotate(e->s.r.j, &q) == JOURNAL_OK);
    if (typing) press(e, 1, 0, 't');
    REQUIRE(session_finish(&e->s, q).status == expected);
}

/* A saved file with edits, a checkpoint and plain commands go through two
 * rotations and one that a key overtakes, with a save between them. */
static void run_rotate(editor *e, const place *p, uint64_t seed)
{
    (void)seed;
    char f[256];
    REQUIRE(snprintf(f, sizeof f, "%s/text", p->dir) < (int)sizeof f);
    press(e, 0, 0, 'a');
    press(e, 1, 0, 'b');
    press(e, 2, 0, 'c');
    REQUIRE(session_finish(&e->s, checkpoint(e, 1, 6)).status == JOURNAL_OK);
    uint64_t displaced = 0;
    for (int again = 0; again < 2; again++) {
        saving v;
        saving_begin(&e->s.r, &v, out->owner[0], displaced, f, e->text[0].at, e->text[0].n, 50 + (uint64_t)again);
        saving_prepared(&e->s.r, &v);
        install(p);
        saving_declared(&e->s.r, &v);
        saving_finished(&e->s.r, &v);
        journal_cutoff_release(v.cutoff);
        displaced = v.info.new_key;
        press(e, 0, 0, 'w');
        if (!again) rotate(e, true, JOURNAL_SUPERSEDED);
        rotate(e, false, JOURNAL_OK);
        press(e, 0, 1, 'x');
        press(e, 2, 0, 'y');
    }
    sync_all(e);
}

/* Dies restarting: the image is torn or damaged when it begins. */
static void run_restart(editor *e, const place *p, uint64_t seed)
{
    (void)seed;
    press(e, 2, 0, 'r');
    __atomic_store_n(&out->taken, 1u, __ATOMIC_SEQ_CST);
    session_close(&e->s);
    __atomic_store_n(&out->let_go, 1u, __ATOMIC_SEQ_CST);
    session_start(&e->s, e->s.r.pool, e->s.reserve, p->path, 0);
    REQUIRE(text_is(&e->s, out->owner[2], e->text[2].at, e->text[2].n));
}

typedef void trace(editor *e, const place *p, uint64_t seed);
typedef enum harm { SOUND, TORN, FLIPPED } harm;

/* Every buffer has a first key, then the trace runs. */
static void child(const place *p, trace *run, uint64_t seed)
{
    editor *e = calloc(1, sizeof *e);
    piece_reserve *reserve;
    REQUIRE(e != NULL && piece_reserve_create(&reserve) == PIECE_OK);
    work_pool *pool = fixture_pool();
    session_start(&e->s, pool, reserve, p->path, 0);
    for (unsigned b = 0; b < BUFFERS; b++) {
        found_buffer *had = session_buffer(&e->s, out->owner[b]);
        if (had) {
            e->text[b] = out->told[b];
            REQUIRE(tree_is(had->tree, e->text[b].at, e->text[b].n));
        } else {
            out->owner[b] = rig_owner(&e->s.r);
        }
    }
    run(e, p, seed);
    __atomic_store_n(&out->finished, 1u, __ATOMIC_SEQ_CST);
    _exit(0);
}

static bool line_is(session *s, unsigned b, const line *l)
{
    found_buffer *found = session_buffer(s, out->owner[b]);
    return found ? found->tree && tree_is(found->tree, l->at, l->n) : l->n == 0;
}

static void lines_are_told(session *s)
{
    for (unsigned b = 0; b < BUFFERS; b++)
        REQUIRE(line_is(s, b, &out->told[b]) || (out->under_way[b] && line_is(s, b, &out->next[b])));
}

/* One life and what it left. False once the kill step lies past the end. */
static bool one_kill(trace *run, uint64_t seed, harm how, uint32_t at, moment when)
{
    place p = place_new();
    memset(out, 0, sizeof *out);
    uint8_t *original = NULL; /* the harmed image */
    size_t size = 0;
    if (how != SOUND) {
        /* A first life that ends well, then the harm to its image. */
        editor *e = calloc(1, sizeof *e);
        piece_reserve *reserve;
        REQUIRE(e != NULL && piece_reserve_create(&reserve) == PIECE_OK);
        work_pool *pool = fixture_pool();
        session_start(&e->s, pool, reserve, p.path, 0);
        for (unsigned b = 0; b < BUFFERS; b++) out->owner[b] = rig_owner(&e->s.r);
        press(e, 0, 0, 'f');
        press(e, 2, 0, 'g');
        size_t n = (size_t)lseek(e->s.r.fd, 0, SEEK_END);
        type_key(&e->s.r, out->owner[3], 0, 'h');
        type_key(&e->s.r, out->owner[3], 0, 'i');
        session_close(&e->s);
        work_pool_shutdown(pool);
        free(pool);
        piece_reserve_destroy(reserve);
        free(e);
        original = get_file(p.path, &size);
        if (how == FLIPPED) original[n + 40] ^= 1;
        if (how == TORN) size = n + 20;
        put_file(p.path, original, size);
        out->at.steps = 0;
    }
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (!pid) {
        dying = true;
        kill_at = at;
        kill_when = when;
        child(&p, run, seed);
    }
    int status;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    bool killed = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    REQUIRE(killed || (WIFEXITED(status) && WEXITSTATUS(status) == 0 && out->finished));

    piece_reserve *reserve;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    work_pool *pool = fixture_pool();
    session s;
    session_start(&s, pool, reserve, p.path, 0);
    /* Damage is reported, once, by every start until a session has had it. So
     * is a finished copy of an image whose writeback was lost, if the kill came
     * before its rename: it may hold more than that image (v2-a9c). It must be
     * whole then, with all that was told. */
    const bool damaged = s.result.status == JOURNAL_DAMAGED;
    REQUIRE((damaged || s.result.status == JOURNAL_OK) && s.damages == damaged);
    const bool copy = damaged && how == SOUND;
    if (copy) REQUIRE(run == run_lost);
    else if (damaged) REQUIRE(how == FLIPPED && !out->let_go && s.image_size == size && !memcmp(s.image, original, size));
    else REQUIRE(how != FLIPPED || out->taken);
    lines_are_told(&s);
    session_close(&s);
    if (damaged) REQUIRE(access(s.name, F_OK) == 0);
    if (copy) {
        char kept[256];
        REQUIRE(snprintf(kept, sizeof kept, "%s", s.name) < (int)sizeof kept);
        session_start(&s, pool, reserve, kept, 0);
        REQUIRE(s.result.status == JOURNAL_OK);
        lines_are_told(&s);
        session_close(&s);
        copies_kept++;
    }
    free(original);
    work_pool_shutdown(pool);
    free(pool);
    piece_reserve_destroy(reserve);
    place_remove(&p);
    return killed;
}

static void every_step(const char *name, trace *run, uint64_t seed, harm how)
{
    uint32_t at = 0;
    for (bool killed = true; killed;) {
        at++;
        for (moment when = BEFORE; when <= AFTER; when++) killed = one_kill(run, seed, how, at, when);
        REQUIRE(at < 4000);
    }
    printf("%s: %u steps, each before, inside and after\n", name, at - 1);
    (void)fflush(stdout);
}

int main(void)
{
    out = mmap(NULL, sizeof *out, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    REQUIRE(out != MAP_FAILED);
    kill_log = &out->at;
    const char *only = getenv("ONLY");
#define RUN(name) (!only || !strcmp(only, name))
    if (RUN("groups")) every_step("groups", run_groups, 0, SOUND);
    if (RUN("save")) every_step("save", run_save, 0, SOUND);
    if (RUN("restart")) every_step("restart", run_restart, 0, SOUND);
    if (RUN("lost")) every_step("lost", run_lost, 0, SOUND);
    if (RUN("lost_machine")) {
        names_late = true;
        every_step("lost_machine", run_lost, 0, SOUND);
        names_late = false;
        REQUIRE(copies_kept > 0); /* the kill did come there */
    }
    if (RUN("rotate")) every_step("rotate", run_rotate, 0, SOUND);
    if (RUN("rotate_machine")) {
        names_late = true;
        every_step("rotate_machine", run_rotate, 0, SOUND);
        names_late = false;
    }
    if (RUN("restart_torn")) every_step("restart_torn", run_restart, 0, TORN);
    if (RUN("restart_flipped")) every_step("restart_flipped", run_restart, 0, FLIPPED);
    if (RUN("script")) {
        for (uint64_t seed = 1; seed <= 60; seed++)
            for (uint32_t k = 0; k < 3; k++)
                (void)one_kill(run_script, seed, SOUND, (uint32_t)(seed * 37 + k * 101) % 300 + 1, (moment)k);
        puts("script: 60 seeds, 3 kills each");
    }
    puts("journal_kill_test: ok");
    return 0;
}
