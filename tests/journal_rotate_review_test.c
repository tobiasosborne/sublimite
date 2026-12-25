/* Findings of the landing review of v2-0fv.30, each by the calls a session
 * makes (docs/reviews/step3-journal-rotation-landing-opus.md). Every case runs
 * in a process of its own, because some of them end in an ASSERT. */
#include "journal_recover_fixture.h"

#include <signal.h>
#include <sys/wait.h>

static journal_result rotated(session *s)
{
    journal_request *q = NULL;
    REQUIRE(journal_rotate(s->r.j, &q) == JOURNAL_OK);
    REQUIRE(journal_request_result(q).status == JOURNAL_WAIT);
    return session_finish(s, q);
}

static const char *in_place(const place *p, const char *name)
{
    static char path[4][256];
    static unsigned n;
    char *out_path = path[n++ % 4];
    REQUIRE(snprintf(out_path, 256, "%s/%s", p->dir, name) < 256);
    return out_path;
}

static work_pool *pool;
static piece_reserve *reserve;

os_err __real_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d);
static bool parent_denied;
os_err __wrap_os_dir_sync(os_dir *d) { return parent_denied ? OS_E_IO : __real_os_dir_sync(d); }

static void settle(session *s, uint64_t owner)
{
    const uint8_t view[5] = {1, 0, 0, 0, 1};
    journal_record rec = {.type = JOURNAL_REC_VIEW, .owner = owner, .payload = view, .payload_len = sizeof view};
    journal_request *q = NULL, *y = NULL;
    REQUIRE(journal_append(s->r.j, &rec, &q) == JOURNAL_OK);
    REQUIRE(journal_sync(s->r.j, NULL, journal_request_result(q).position, &y) == JOURNAL_OK);
    journal_request_release(q);
    REQUIRE(session_finish(s, y).publication == JOURNAL_DURABLE);
}

/* journal.h, JOURNAL_SELF_CONTAINED_LIMIT: before the first checkpoint of a
 * small text the session publishes the VALUE_ONLY redeclaration of its key. It
 * has the declaration it made at open. Another program's chmod and a rotation
 * lie between the two. */
static void t_redeclare(void)
{
    place p = place_new();
    session s;
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r);
    const char *path = in_place(&p, "text");
    put_file(path, "on disk", 7);
    uint64_t key = submit_open(&s.r, owner, path, 7);
    journal_generation mine = generation_of(path, key);
    settle(&s, owner);
    change_mode(path);
    REQUIRE(rotated(&s).status == JOURNAL_OK);
    submit_insert(&s.r, owner, 0, "x");
    mine.flags = JOURNAL_GENERATION_VALUE_ONLY;
    uint8_t payload[72 + 4096];
    size_t n = 0;
    REQUIRE(journal_generation_encode(payload, sizeof payload, &n, &mine) == JOURNAL_CODEC_OK);
    journal_record rec = {.type = JOURNAL_REC_GENERATION, .payload = payload, .payload_len = n};
    journal_request *q = NULL;
    journal_err e = journal_append(s.r.j, &rec, &q);
    REQUIRE(e == JOURNAL_OK || e == JOURNAL_SOURCE);
    if (q) journal_request_release(q);
    session_close(&s);
    place_remove(&p);
}

/* A checkpoint must cover the edit whose request the session holds. It reads
 * the position after a rotation: this image, this owner. */
static void t_minimum(void)
{
    place p = place_new();
    session s;
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r), other = rig_owner(&s.r);
    journal_request *edit = key(&s.r, owner, 0, 'a'), *q = NULL;
    submit_insert(&s.r, other, 0, "b");
    settle(&s, other);
    REQUIRE(rotated(&s).status == JOURNAL_OK);
    journal_position at = journal_request_result(edit).position;
    journal_request_release(edit);
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    REQUIRE(piece_open_copy(reserve, (const uint8_t *)"a", 1, &t) == PIECE_OK && piece_snapshot_take(t, &snap) == PIECE_OK);
    REQUIRE(journal_checkpoint_request(s.r.j, owner, snap, (journal_checkpoint_goal){.minimum = at, .current_id = 3},
                                       NULL, NULL, NULL, &q) == JOURNAL_OK);
    REQUIRE(session_finish(&s, q).status == JOURNAL_OK);
    piece_snapshot_release(snap);
    piece_close(t);
    session_close(&s);
    place_remove(&p);
}

/* The directory never syncs. A session that asked for a barrier meanwhile and
 * let go of it can still quit: both images hold every record. */
static void t_quit_with_barrier(void)
{
    place p = place_new();
    session s;
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r);
    journal_request *edit = key(&s.r, owner, 0, 'a'), *q = NULL, *y = NULL;
    settle(&s, owner);
    parent_denied = true;
    REQUIRE(journal_rotate(s.r.j, &q) == JOURNAL_OK);
    while (journal_state(s.r.j) != JOURNAL_PARENT_PENDING) session_turn(&s);
    REQUIRE(journal_sync(s.r.j, NULL, journal_request_result(edit).position, &y) == JOURNAL_OK);
    journal_request_release(q);
    journal_request_release(y);
    journal_request_release(edit);
    session_drop(&s);
    journal_err e = JOURNAL_WAIT;
    for (int turn = 0; turn < 2000 && e != JOURNAL_OK; turn++) {
        session_turn(&s);
        os_sleep_ns(100000);
        e = journal_close(s.r.j);
    }
    REQUIRE(e == JOURNAL_OK);
}

/* A file above the self-contained size is saved elsewhere; while the save runs
 * the user undoes a deletion, which copies from the first file. Then another
 * buffer is to be saved over that first file, so the session writes a
 * checkpoint of this one (A23 rule 4: it stands alone before the rename). Its
 * save ends, the journal rotates, and the other save replaces the file. */
static void by_value(bool rotate)
{
    place p = place_new();
    session s;
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r), other = rig_owner(&s.r);
    char first[256];
    (void)snprintf(first, sizeof first, "%s", in_place(&p, "first"));
    put_file(first, "one two", 7);
    uint64_t key = submit_open(&s.r, owner, first, 7);
    submit_delete(&s.r, owner, 0, 4);
    saving v;
    saving_begin(&s.r, &v, owner, 0, in_place(&p, "second"), "two", 3, 8);
    (void)saving_prepared(&s.r, &v);
    submit_restore(&s.r, owner, 0, key, 0, 4);
    REQUIRE(submit_checkpoint(&s, owner, "one two", 7, 9, 0, NULL).status == JOURNAL_OK);
    REQUIRE(rename(v.temp, v.path) == 0);
    (void)saving_declared(&s.r, &v);
    (void)saving_finished(&s.r, &v);
    journal_cutoff_release(v.cutoff);
    settle(&s, owner);
    if (rotate) REQUIRE(rotated(&s).status == JOURNAL_OK);
    submit_insert(&s.r, other, 0, "other");
    (void)save_all(&s.r, other, 0, first, "other", 5, 10);
    settle(&s, other);
    session_close(&s);
    session_start(&s, pool, reserve, p.path, 0);
    REQUIRE(text_is(&s, other, "other", 5));
    REQUIRE(text_is(&s, owner, "one two", 7));
    session_close(&s);
    place_remove(&p);
}
static void t_by_value_unrotated(void) { by_value(false); }
static void t_by_value(void) { by_value(true); }

/* The same, but the session still holds its barrier: closing waits for it, it
 * never says durable while the directory is not synced, and once let go of
 * nothing keeps the journal open. again: the directory works at last. */
static void quit_held(bool again)
{
    place p = place_new();
    session s;
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r);
    settle(&s, owner);
    journal_request *late = key(&s.r, owner, 0, 'a'), *q = NULL, *y = NULL;
    parent_denied = true;
    REQUIRE(journal_rotate(s.r.j, &q) == JOURNAL_OK);
    while (journal_state(s.r.j) != JOURNAL_PARENT_PENDING) session_turn(&s);
    REQUIRE(journal_sync(s.r.j, NULL, journal_request_result(late).position, &y) == JOURNAL_OK);
    journal_request_release(q);
    for (int turn = 0; turn < 40; turn++) {
        REQUIRE(journal_close(s.r.j) == JOURNAL_WAIT);
        REQUIRE(journal_request_result(y).status == JOURNAL_WAIT && journal_request_result(y).publication != JOURNAL_DURABLE);
        REQUIRE(journal_request_result(late).publication == JOURNAL_VISIBLE);
        (void)journal_reconcile(s.r.j);
        session_turn(&s);
        os_sleep_ns(100000);
    }
    if (again) {
        while (journal_reconcile(s.r.j) != JOURNAL_IO) session_turn(&s);
        parent_denied = false; /* no job runs now */
        while (journal_state(s.r.j) != JOURNAL_HEALTHY) {
            (void)journal_reconcile(s.r.j);
            session_turn(&s);
        }
        REQUIRE(journal_request_result(y).publication == JOURNAL_DURABLE);
    }
    journal_request_release(late);
    session_drop(&s);
    for (int turn = 0; turn < 40; turn++) { /* the barrier alone holds it, too */
        REQUIRE(journal_close(s.r.j) == JOURNAL_WAIT);
        session_turn(&s);
        os_sleep_ns(100000);
    }
    journal_request_release(y);
    journal_err e = JOURNAL_WAIT;
    for (int turn = 0; turn < 2000 && e != JOURNAL_OK; turn++) {
        session_turn(&s);
        os_sleep_ns(100000);
        e = journal_close(s.r.j);
    }
    REQUIRE(e == JOURNAL_OK);
    parent_denied = false;
    session_start(&s, pool, reserve, p.path, 0);
    REQUIRE(text_is(&s, owner, "a", 1));
    session_close(&s);
    place_remove(&p);
}
static void t_quit_held(void) { quit_held(false); }
static void t_quit_held_again(void) { quit_held(true); }

/* A file longer than its prefix, opened, has no CRC of its whole content.
 * Saved elsewhere, and that place is away: the rotation writes the first file
 * out, and must come to an end with it. */
static void t_middle(void)
{
    place p = place_new();
    session s;
    static char big[10001];
    memset(big, 'm', sizeof big - 1);
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r);
    char first[256], second[256], away[256];
    (void)snprintf(first, sizeof first, "%s", in_place(&p, "first"));
    (void)snprintf(second, sizeof second, "%s", in_place(&p, "second"));
    (void)snprintf(away, sizeof away, "%s", in_place(&p, "away"));
    put_file(first, big, sizeof big - 1);
    (void)submit_open(&s.r, owner, first, 7);
    (void)save_all(&s.r, owner, 0, second, big, sizeof big - 1, 7);
    settle(&s, owner);
    REQUIRE(rename(second, away) == 0);
    REQUIRE(rotated(&s).status == JOURNAL_OK);
    session_close(&s);
    REQUIRE(unlink(first) == 0);
    session_start(&s, pool, reserve, p.path, 0);
    REQUIRE(text_is(&s, owner, big, sizeof big - 1));
    session_close(&s);
    place_remove(&p);
}

/* The same redeclaration by the next process. It has the declaration that the
 * journal handed to it, and the chmod came while no editor ran. */
static void redeclare_start(bool rotate)
{
    place p = place_new();
    session s;
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r);
    const char *path = in_place(&p, "text");
    put_file(path, "on disk", 7);
    uint64_t key = submit_open(&s.r, owner, path, 7);
    settle(&s, owner);
    if (rotate) REQUIRE(rotated(&s).status == JOURNAL_OK);
    session_close(&s);
    change_mode(path);
    session_start(&s, pool, reserve, p.path, 0);
    REQUIRE(text_is(&s, owner, "on disk", 7));
    journal_generation g;
    const journal_frame *f = session_control(&s, 0, JOURNAL_REC_GENERATION);
    REQUIRE(f && journal_generation_decode(f, &g) == JOURNAL_CODEC_OK && g.key == key);
    submit_insert(&s.r, owner, 0, "x");
    g.flags = JOURNAL_GENERATION_VALUE_ONLY;
    (void)submit_generation(&s.r, &g);
    REQUIRE(!journal_range_allowed(s.r.j, key));
    settle(&s, owner);
    session_close(&s);
    session_start(&s, pool, reserve, p.path, 0);
    REQUIRE(text_is(&s, owner, "xon disk", 8));
    REQUIRE(!journal_range_allowed(s.r.j, key)); /* the flag reached the image */
    session_close(&s);
    place_remove(&p);
}
static void t_redeclare_start(void) { redeclare_start(false); }
static void t_redeclare_start_rotated(void) { redeclare_start(true); }

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } tests[] = {
        {"redeclare", t_redeclare}, {"minimum", t_minimum},
        {"by_value_unrotated", t_by_value_unrotated}, {"by_value", t_by_value}, {"quit_with_barrier", t_quit_with_barrier},
        {"quit_held", t_quit_held}, {"quit_held_again", t_quit_held_again}, {"middle", t_middle},
        {"redeclare_start", t_redeclare_start},  {"redeclare_start_rotated", t_redeclare_start_rotated}};
    unsigned failed = 0;
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name)) continue;
        (void)fflush(NULL);
        pid_t child = fork();
        REQUIRE(child >= 0);
        if (!child) {
            pool = fixture_pool();
            REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
            tests[i].run();
            _exit(0);
        }
        int status = 0;
        REQUIRE(waitpid(child, &status, 0) == child);
        bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        (void)printf("%s: %s", tests[i].name, ok ? "ok\n" : "FAIL");
        if (!ok) (void)printf(" (%s %d)\n", WIFSIGNALED(status) ? "signal" : "exit", WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status));
        failed += !ok;
    }
    return failed ? 1 : 0;
}
