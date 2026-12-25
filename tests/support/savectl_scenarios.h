/* The call sequences that both of savectl's suites run, one on the flat
 * journal and one on the landed writer, with the same literal expectations at
 * every quiet point. That is the comparison of what the controller sees. */
#ifndef TESTS_SAVECTL_SCENARIOS_H
#define TESTS_SAVECTL_SCENARIOS_H

#include "savectl_rig.h"

#define TEST(name) rig_test = name; rig_t r; rig_start(&r); buf a; (void)a
#define AGAIN(name) rig_test = name; rig_start(&r)

static inline void expect(const buf *b, savectl_phase phase, savectl_outcome outcome,
                          savectl_err error, bool dirty)
{
    savectl_model m = model(b);
    if (m.phase == phase && m.outcome == outcome && m.failure.error == error && m.dirty == dirty)
        return;
    fprintf(stderr, "%s: phase %d outcome %d error %d (origin %d, %d, %d) dirty %d; "
            "expected %d %d %d %d\n", rig_test, m.phase, m.outcome, m.failure.error,
            m.failure.origin, m.failure.service_error, m.failure.native_error, m.dirty,
            phase, outcome, error, dirty);
    BROKEN("model");
}
static inline void expect_written(const rig_t *r, unsigned prepared, unsigned declared,
                                  unsigned finished, unsigned cancelled)
{
    written w = wrote(r);
    if (w.prepared == prepared && w.declared == declared && w.finished == finished &&
        w.cancelled == cancelled) return;
    fprintf(stderr, "%s: wrote %u %u %u %u, expected %u %u %u %u\n", rig_test, w.prepared,
            w.declared, w.finished, w.cancelled, prepared, declared, finished, cancelled);
    BROKEN("records");
}
/* Admit a save and stop it with PREPARED durable and the rename not done. */
static inline void to_writing(rig_t *r, buf *b)
{
    b->fence_after = 1;
    b->fence_answer = SAVECTL_BUSY;
    CHECK(save(b) == SAVECTL_OK);
    pump(r);
    expect(b, SAVECTL_WRITING, SAVECTL_ADMITTED, SAVECTL_OK, true);
}

/* ---- the 22 states ------------------------------------------------------------------- */
typedef enum action { A_SAVE, A_RESOLVE, A_RELOAD, A_KEEP, A_TAKE, A_REBASE, A_DESTROY, A_COUNT } action;

/* The signed answers (spec, table and "out-of-order actions"), by hand.
 * resolve is accepted in a stuck DIRSYNC_RETRY, FINISHING, RECOVERY_PENDING_*
 * and CONFLICT_CANCEL, also during close. */
#define B SAVECTL_BUSY
#define O SAVECTL_OK
#define C SAVECTL_CLOSED
#define X SAVECTL_CHANGED
static const savectl_err answers[11][2][A_COUNT] = {
    /*                                save resolve reload keep take rebase destroy, then closing */
    [SAVECTL_IDLE_CLEAN] =              {{O, B, O, B, B, O, B}, {C, B, C, C, C, C, B}},
    [SAVECTL_IDLE_CHANGED] =            {{X, B, O, O, B, X, B}, {C, B, C, C, C, C, B}},
    [SAVECTL_RELOADING] =               {{B, B, B, B, O, B, B}, {C, B, C, C, C, C, B}},
    [SAVECTL_PREPARING] =               {{B, B, B, B, B, B, B}, {C, B, C, C, C, C, B}},
    [SAVECTL_WRITING] =                 {{B, B, B, B, B, B, B}, {C, B, C, C, C, C, B}},
    [SAVECTL_VERIFYING_FD] =            {{B, B, B, B, B, B, B}, {C, B, C, C, C, C, B}},
    [SAVECTL_DIRSYNC_RETRY] =           {{B, O, B, B, B, B, B}, {C, O, C, C, C, C, B}},
    [SAVECTL_FINISHING] =               {{B, O, B, B, B, B, B}, {C, O, C, C, C, C, B}},
    [SAVECTL_RECOVERY_PENDING_CLEAN] =  {{B, O, B, B, B, B, B}, {C, O, C, C, C, C, B}},
    [SAVECTL_RECOVERY_PENDING_CHANGED] ={{B, O, B, B, B, B, B}, {C, O, C, C, C, C, B}},
    [SAVECTL_CONFLICT_CANCEL] =         {{B, O, B, B, B, B, B}, {C, O, C, C, C, C, B}},
};
#undef B
#undef O
#undef C
#undef X

static inline savectl_err act(buf *b, action a)
{
    switch (a) {
    case A_SAVE: return save(b);
    case A_RESOLVE: return savectl_resolve(b->s);
    case A_RELOAD: return savectl_reload(b->s);
    case A_KEEP: return savectl_keep(b->s);
    case A_TAKE: {
        savectl_reload_result got;
        savectl_err e = savectl_take_reload(b->s, b->next_id + 1, &got);
        if (e == SAVECTL_OK) { /* install it, as the host does */
            piece_close(b->tree);
            b->tree = got.tree;
            b->spent[0] = got.source;
            b->id = ++b->next_id;
        }
        return e;
    }
    case A_REBASE: {
        file_target t;
        observe(b->path, &t);
        return savectl_rebase_target(b->s, &t);
    }
    case A_DESTROY: return savectl_destroy(b->s);
    case A_COUNT: break;
    }
    BROKEN("action");
    return SAVECTL_OK;
}

/* Bring a buffer to a phase and leave it there; every hold is one that a
 * session, a disk or a foreign program can cause. */
static inline void reach(rig_t *r, buf *b, savectl_phase phase_)
{
    buf_open(r, 0, b, "state.txt", "text on disk", false);
    type(b, "typed ");
    switch (phase_) {
    case SAVECTL_IDLE_CLEAN: break;
    case SAVECTL_IDLE_CHANGED:
        replace_file(b->path, "foreign");
        savectl_file_event(b->s);
        pump(r);
        break;
    case SAVECTL_RELOADING:
        CHECK(savectl_reload(b->s) == SAVECTL_OK);
        pump(r);
        break;
    case SAVECTL_PREPARING:
        b->fence_answer = SAVECTL_BUSY;
        CHECK(save(b) == SAVECTL_OK);
        pump(r);
        break;
    case SAVECTL_WRITING: to_writing(r, b); break;
    case SAVECTL_VERIFYING_FD:
        to_writing(r, b);
        gate_at(GATE_VERIFY);
        b->fence_answer = SAVECTL_OK;
        pump(r);
        break;
    case SAVECTL_DIRSYNC_RETRY:
        to_writing(r, b);
        atomic_store(&fault_dir_sync, 1);
        b->fence_answer = SAVECTL_OK;
        pump(r);
        break;
    case SAVECTL_FINISHING: /* the disk refuses the look before FINISHED */
        to_writing(r, b);
        gate_at(GATE_VERIFY);
        b->fence_answer = SAVECTL_OK;
        pump(r);
        atomic_store(&fault_stat_path, 1);
        gate_release();
        pump(r);
        break;
    case SAVECTL_RECOVERY_PENDING_CLEAN:
        to_writing(r, b);
        b->fence_answer = SAVECTL_LIMIT;
        pump(r);
        break;
    case SAVECTL_RECOVERY_PENDING_CHANGED:
        to_writing(r, b);
        replace_file(b->path, "foreign");
        b->fence_answer = SAVECTL_OK;
        pump(r);
        break;
    case SAVECTL_CONFLICT_CANCEL:
        foreign_at(FILE_STEP_RENAMED, b->path, "foreign");
        CHECK(save(b) == SAVECTL_OK);
        pump(r);
        break;
    }
    if (phase(b) != phase_) {
        fprintf(stderr, "state %d not reached: phase %d\n", phase_, phase(b));
        BROKEN("reach");
    }
}
static inline bool same_model(const savectl_model *x, const savectl_model *y)
{
    return x->phase == y->phase && x->closing == y->closing && x->current_id == y->current_id &&
           x->saved_id == y->saved_id && x->request_id == y->request_id && x->dirty == y->dirty &&
           x->outcome == y->outcome && x->failure.error == y->failure.error &&
           x->failure.origin == y->failure.origin &&
           x->failure.service_error == y->failure.service_error &&
           x->failure.native_error == y->failure.native_error;
}
static inline void let_go(buf *b)
{
    b->fence_answer = SAVECTL_OK;
    gate_release();
    atomic_store(&fault_dir_sync, 0);
}

static inline void s_states(void)
{
    static char what[64];
    for (int p = 0; p < 11; p++)
        for (int closing = 0; closing < 2; closing++) {
            /* All refused actions in one state: each answers, none changes. */
            (void)snprintf(what, sizeof what, "state %d closing %d", p, closing);
            TEST(what);
            reach(&r, &a, (savectl_phase)p);
            if (closing) savectl_close_begin(a.s);
            savectl_model before = model(&a);
            CHECK(before.phase == (savectl_phase)p && before.closing == (savectl_closing)closing);
            file_expectation target = *savectl_target_identity(a.s);
            written w = wrote(&r);
            unsigned renamed = atomic_load(&renames), fences = a.fences, releases = a.releases;
            for (int again = 0; again < 2; again++)
                for (int act_ = 0; act_ < A_COUNT; act_++) {
                    savectl_err want = answers[p][closing][act_];
                    if (want == SAVECTL_OK) continue;
                    savectl_err got = act(&a, (action)act_);
                    if (got != want) {
                        fprintf(stderr, "%s action %d: %d, expected %d\n", what, act_, got, want);
                        BROKEN("answer");
                    }
                    savectl_model after = model(&a);
                    CHECK(same_model(&before, &after));
                }
            CHECK(file_expectation_diff(&target, savectl_target_identity(a.s)) == FILE_CHG_NONE);
            written w2 = wrote(&r);
            CHECK(w.prepared == w2.prepared && w.declared == w2.declared &&
                  w.finished == w2.finished && w.cancelled == w2.cancelled &&
                  w.checkpoints == w2.checkpoints);
            CHECK(atomic_load(&renames) == renamed && a.fences == fences && a.releases == releases);
            if (!closing) { /* quiescent: more turns are not news either */
                pump(&r);
                savectl_model after = model(&a);
                CHECK(same_model(&before, &after) && !savectl_runnable(a.s));
            }
            let_go(&a);
            buf_close(&r, 0);
            rig_stop(&r);
            /* Every accepted action, each from its own copy of the state. */
            for (int act_ = 0; act_ < A_COUNT; act_++) {
                if (answers[p][closing][act_] != SAVECTL_OK) continue;
                rig_t r1;
                rig_start(&r1);
                buf b;
                reach(&r1, &b, (savectl_phase)p);
                if (closing) savectl_close_begin(b.s);
                CHECK(act(&b, (action)act_) == SAVECTL_OK);
                if (act_ == A_RESOLVE) CHECK(savectl_resolve(b.s) == SAVECTL_BUSY); /* pending */
                let_go(&b);
                pump(&r1);
                buf_close(&r1, 0);
                rig_stop(&r1);
            }
        }
}

/* ---- T1 to T5 ----------------------------------------------------------------------------- */
static inline void s_t1_ordinary_save(void)
{
    TEST("T1");
    buf_open(&r, 0, &a, "t1.txt", "world", false);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_NO_SAVE, SAVECTL_OK, false);
    type(&a, "hello ");
    uint64_t cut = a.id;
    /* Saved means a durable finish: held one barrier short of it, not yet. */
    to_writing(&r, &a);
    CHECK(holds(a.path, "world"));
    bk_hold_barriers(r.log, true);
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    expect(&a, SAVECTL_FINISHING, SAVECTL_ADMITTED, SAVECTL_OK, true);
    CHECK(holds(a.path, "hello world") && a.releases == 0);
    expect_written(&r, 1, 1, 1, 0);
    type(&a, "oh "); /* typing goes on */
    bk_hold_barriers(r.log, false);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, true);
    CHECK(model(&a).saved_id == cut && a.releases == 1 && a.last.result == SAVECTL_INSTALLED);
    CHECK(a.last.installed.stat.id.index[0] == a.incoming.index[0] && a.last.installed.key != 0);
    untype(&a, 3, cut); /* undo to the cutoff */
    CHECK(!model(&a).dirty);
    /* The adopted expectation admits the next save without a new look. */
    type(&a, "2 ");
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(holds(a.path, "2 hello world"));
    expect_written(&r, 2, 2, 2, 0);
    CHECK(wrote(&r).checkpoints == 0);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* The session's half of T2: the peer's text by value, durable. */
static inline void protect_peer(rig_t *r, buf *peer)
{
    file_target t;
    observe(peer->path, &t);
    const os_stat *st = &t.expectation.stat;
    journal_target jt = {.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT,
                         .expected = {st->id.volume, st->id.index[0], st->id.index[1], st->size,
                                      st->mtime_ns, st->ctime_ns},
                         .path = (const uint8_t *)t.path, .path_len = strlen(t.path)};
    journal_request *q = NULL, *sync = NULL;
    CHECK(rig_checkpoint(peer, &jt, &q) == SAVECTL_OK);
    pump(r);
    journal_result got = journal_request_result(q);
    CHECK(got.status == JOURNAL_OK);
    CHECK(journal_sync(r->log, NULL, got.position, &sync) == JOURNAL_OK);
    pump(r);
    CHECK(journal_request_result(sync).publication == JOURNAL_DURABLE);
    journal_request_release(sync);
    journal_request_release(q);
}
static inline void s_t2_save_as_over_a_peer(void)
{
    TEST("T2");
    buf p;
    buf_open(&r, 0, &a, "h.txt", "from H", false);
    buf_open(&r, 1, &p, "g.txt", "in G", false);
    type(&a, "saver ");
    type(&p, "draft ");
    a.fence_answer = SAVECTL_BUSY; /* the peer still depends on G */
    unsigned before = atomic_load(&renames);
    CHECK(save_as(&a, p.path) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_PREPARING, SAVECTL_ADMITTED, SAVECTL_OK, true);
    CHECK(holds(p.path, "in G"));
    expect_written(&r, 0, 0, 0, 0); /* no PREPARED before the peer is safe */
    protect_peer(&r, &p);
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(holds(p.path, "saver from H") && holds(a.path, "from H"));
    CHECK(atomic_load(&renames) == before + 1 && a.last.result == SAVECTL_INSTALLED);
    CHECK(savectl_target_identity(a.s)->stat.id.index[0] == a.incoming.index[0]);
    /* The peer keeps its draft and its own state. */
    CHECK(savectl_rebase_target(p.s, NULL) == SAVECTL_OK);
    expect(&p, SAVECTL_IDLE_CLEAN, SAVECTL_NO_SAVE, SAVECTL_OK, true);
    CHECK(savectl_target_identity(p.s) == NULL && model(&p).saved_id == 0);
    memcpy(a.path, p.path, sizeof a.path);
    buf_close(&r, 0);
    buf_close(&r, 1);
    rig_stop(&r);
}
static inline void s_t3_unavailable_owner(void)
{
    TEST("T3");
    buf_open(&r, 0, &a, "t3.txt", "old", false);
    type(&a, "new ");
    to_writing(&r, &a); /* the owner goes away between PREPARED and the rename */
    for (int i = 0; i < 5; i++) pump(&r);
    CHECK(holds(a.path, "old") && !savectl_runnable(a.s));
    savectl_close_begin(a.s);
    pump(&r);
    expect(&a, SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_CLOSED, true);
    CHECK(savectl_destroy(a.s) == SAVECTL_BUSY && a.releases == 0);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_CANCELLED, SAVECTL_CLOSED, true);
    CHECK(a.releases == 1 && a.last.result == SAVECTL_PRIOR && holds(a.path, "old"));
    written w = wrote(&r);
    CHECK(w.cancel.cancelled.outcome == JOURNAL_SAVE_CANCEL_PRIOR_TARGET &&
          w.cancel.cancelled.flags == JOURNAL_SAVE_CANCEL_HAS_SAVED &&
          w.cancel.cancelled.saved_content_id == 1 &&
          w.cancel.cancelled.checkpoint_commit_sequence == 0);
    expect_written(&r, 1, 0, 0, 1);
    buf_close(&r, 0);
    rig_stop(&r);
}
static inline void s_t4_undo_while_the_temp_is_written(void)
{
    TEST("T4");
    buf_open(&r, 0, &a, "t4.txt", "XY", false);
    CHECK(piece_replace(a.tree, 0, 1, NULL, 0) == PIECE_OK); /* delete X */
    a.id = a.next_id = 2;
    savectl_content_identity(a.s, 2);
    gate_at(FILE_STEP_MID_WRITE);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_PREPARING, SAVECTL_ADMITTED, SAVECTL_OK, true);
    CHECK(piece_replace(a.tree, 0, 0, (const uint8_t *)"X", 1) == PIECE_OK); /* undo */
    a.id = 1;
    savectl_content_identity(a.s, 1);
    CHECK(!model(&a).dirty); /* the file still is XY */
    gate_release();
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, true);
    CHECK(model(&a).saved_id == 2 && holds(a.path, "Y"));
    buf_close(&r, 0);
    rig_stop(&r);
}

/* Bug 2 of v1: a foreign rename right after ours was adopted as saved. */
static inline void s_t5_at_renamed(void)
{
    TEST("T5 at RENAMED");
    buf_open(&r, 0, &a, "t5.txt", "!", false);
    type(&a, "old");
    foreign_at(FILE_STEP_RENAMED, a.path, "foreign");
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_CONFLICT_CANCEL, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(model(&a).saved_id == 0 && a.releases == 0 && holds(a.path, "foreign"));
    CHECK(wrote(&r).checkpoints == 1); /* asked for on entry, not on resolve */
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, true);
    CHECK(a.last.result == SAVECTL_FOREIGN && holds(a.path, "foreign"));
    written w = wrote(&r);
    CHECK(w.cancel.cancelled.outcome == JOURNAL_SAVE_CANCEL_CONFLICT &&
          w.cancel.cancelled.flags == 0 && w.cancel.cancelled.saved_content_id == 0 &&
          w.cancel.cancelled.checkpoint_commit_sequence == w.commit);
    expect_written(&r, 1, 0, 0, 1);
    buf_close(&r, 0);
    rig_stop(&r);
}
static inline void s_t5_in_directory_retry(void)
{
    TEST("T5 in directory retry");
    reach(&r, &a, SAVECTL_DIRSYNC_RETRY);
    expect(&a, SAVECTL_DIRSYNC_RETRY, SAVECTL_SAVE_FAILED, SAVECTL_FILE_IO, true);
    replace_file(a.path, "foreign");
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_CONFLICT_CANCEL, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, true);
    CHECK(holds(a.path, "foreign") && a.last.result == SAVECTL_FOREIGN);
    expect_written(&r, 1, 0, 0, 1);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* FINISHED is torn, then the name is taken, then FINISHED proves complete. */
static inline void s_t5_possible_finished(void)
{
    TEST("T5 possible FINISHED");
    buf_open(&r, 0, &a, "t5p.txt", "!", false);
    type(&a, "old");
    bk_tear(r.log, TORN_FINISHED);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_FINISHING, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
    CHECK(holds(a.path, "old!") && a.releases == 0);
    replace_file(a.path, "foreign");
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_CONFLICT_CANCEL, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(savectl_resolve(a.s) == SAVECTL_BUSY && a.releases == 0);
    bk_reconcile(r.log);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(model(&a).saved_id == 0 && a.releases == 1 && a.last.result == SAVECTL_FOREIGN);
    CHECK(holds(a.path, "foreign") && wrote(&r).checkpoints == 1);
    expect_written(&r, 1, 1, 1, 0);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* The same torn FINISHED, and nobody took the name: it finishes. */
static inline void s_possible_finished_saves(void)
{
    TEST("possible FINISHED saves");
    buf_open(&r, 0, &a, "torn.txt", "!", false);
    type(&a, "old");
    bk_tear(r.log, TORN_FINISHED);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_FINISHING, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
    bk_reconcile(r.log);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    expect_written(&r, 1, 1, 1, 0);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* What a changed file answers while its protection is on its way to the disk. */
static inline void expect_protecting(buf *b)
{
    static const savectl_err want[A_DESTROY] = {
        [A_SAVE] = SAVECTL_CHANGED, [A_RESOLVE] = SAVECTL_BUSY, [A_RELOAD] = SAVECTL_BUSY,
        [A_KEEP] = SAVECTL_BUSY, [A_TAKE] = SAVECTL_BUSY, [A_REBASE] = SAVECTL_CHANGED};
    for (int x = 0; x < A_DESTROY; x++) CHECK(act(b, (action)x) == want[x]);
}
static inline void s_idle_detection(void)
{
    TEST("idle detection");
    buf_open(&r, 0, &a, "idle.txt", NULL, false); /* a new name, so no source either */
    type(&a, "old");
    a.hold_barriers_at_protect = true;
    replace_file(a.path, "foreign");
    savectl_file_event(a.s);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
    CHECK(model(&a).saved_id == 0 && a.checkpoints == 1);
    expect_protecting(&a);
    savectl_close_begin(a.s);
    pump(&r);
    CHECK(savectl_destroy(a.s) == SAVECTL_BUSY);
    a.hold_barriers_at_protect = false;
    bk_hold_barriers(r.log, false);
    pump(&r);
    buf_close(&r, 0);
    rig_stop(&r);
}
static inline void s_t5_complete_finished(void)
{
    TEST("T5 complete FINISHED");
    buf_open(&r, 0, &a, "t5c.txt", "!", false);
    type(&a, "old");
    to_writing(&r, &a);
    bk_hold_barriers(r.log, true);
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    expect(&a, SAVECTL_FINISHING, SAVECTL_ADMITTED, SAVECTL_OK, true);
    expect_written(&r, 1, 1, 1, 0);
    replace_file(a.path, "foreign");
    a.hold_barriers_at_protect = true;
    bk_hold_barriers(r.log, false);
    pump(&r);
    /* The barrier of the protection is out: all of this is already true. */
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(model(&a).saved_id == 0 && a.checkpoints == 1 && a.releases == 0);
    expect_protecting(&a); /* as an idle detection at the same step */
    savectl_close_begin(a.s);
    pump(&r);
    CHECK(savectl_destroy(a.s) == SAVECTL_BUSY && a.releases == 0);
    a.hold_barriers_at_protect = false;
    bk_hold_barriers(r.log, false);
    pump(&r);
    CHECK(a.releases == 1 && a.last.result == SAVECTL_FOREIGN);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    expect_written(&r, 1, 1, 1, 0); /* one terminal, and FINISHED was it */
    CHECK(holds(a.path, "foreign"));
    buf_close(&r, 0);
    rig_stop(&r);
}

/* ---- failures and their retries --------------------------------------------------------------- */
static inline void s_dirsync_retry(void)
{
    TEST("directory retry");
    reach(&r, &a, SAVECTL_DIRSYNC_RETRY);
    unsigned renamed = atomic_load(&renames);
    atomic_store(&fault_dir_sync, 1); /* fails once more: stays */
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_DIRSYNC_RETRY, SAVECTL_SAVE_FAILED, SAVECTL_FILE_IO, true);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(atomic_load(&renames) == renamed && holds(a.path, "typed text on disk"));
    CHECK(savectl_target_identity(a.s)->stat.id.index[0] == a.incoming.index[0]);
    expect_written(&r, 1, 1, 1, 0);
    buf_close(&r, 0);
    rig_stop(&r);
}
static inline void s_finish_retry(void)
{
    TEST("finish retry");
    reach(&r, &a, SAVECTL_FINISHING);
    expect(&a, SAVECTL_FINISHING, SAVECTL_SAVE_FAILED, SAVECTL_FILE_IO, true);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    expect_written(&r, 1, 1, 1, 0);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* Torn records of every kind, and the session's reconciliation. */
static inline void s_torn_records(void)
{
    static const torn kinds[] = {TORN_PREPARED, TORN_DECLARED, TORN_CANCELLED};
    for (size_t i = 0; i < 3; i++) {
        TEST(i == 0 ? "torn PREPARED" : i == 1 ? "torn declaration" : "torn CANCELLED");
        buf_open(&r, 0, &a, "torn.txt", "disk", false);
        type(&a, "x ");
        bk_tear(r.log, kinds[i]);
        if (kinds[i] == TORN_CANCELLED) {
            to_writing(&r, &a);
            a.fence_answer = SAVECTL_LIMIT;
            pump(&r);
            expect(&a, SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_LIMIT, true);
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
            expect(&a, SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
            CHECK(a.releases == 0);
            bk_reconcile(r.log);
            pump(&r);
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_CANCELLED, SAVECTL_JOURNAL_IO, true);
            expect_written(&r, 1, 0, 0, 1);
        } else if (kinds[i] == TORN_DECLARED) {
            CHECK(save(&a) == SAVECTL_OK);
            pump(&r);
            expect(&a, SAVECTL_FINISHING, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
            bk_reconcile(r.log);
            pump(&r);
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
            expect_written(&r, 1, 1, 1, 0);
        } else {
            CHECK(save(&a) == SAVECTL_OK);
            pump(&r);
            expect(&a, SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r); /* a possible PREPARED is classified before it is cancelled */
            expect(&a, SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
            bk_reconcile(r.log);
            pump(&r);
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_CANCELLED, SAVECTL_JOURNAL_IO, true);
            expect_written(&r, 1, 0, 0, 1);
            CHECK(holds(a.path, "disk"));
        }
        buf_close(&r, 0);
        rig_stop(&r);
    }
}
static inline void s_changed_before_the_rename(void)
{
    TEST("changed before the rename");
    reach(&r, &a, SAVECTL_RECOVERY_PENDING_CHANGED);
    expect(&a, SAVECTL_RECOVERY_PENDING_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(wrote(&r).checkpoints == 1 && holds(a.path, "foreign") && model(&a).saved_id == 0);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, true);
    CHECK(a.last.result == SAVECTL_FOREIGN);
    /* Keep accepts the foreign file as the one to replace, later. */
    CHECK(savectl_keep(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_CANCELLED, SAVECTL_OK, true);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(holds(a.path, "typed text on disk"));
    buf_close(&r, 0);
    rig_stop(&r);
}

/* ---- the source of the custody: F5 and A38 (c), (d) -------------------------------------------- */
/* A second save over the own name, stopped with PREPARED durable. Its text and
 * its temp come from the mapped original, which the first save displaced and
 * *fd can still write: the source can change while the name does not. */
static inline void to_displaced_source(rig_t *r, buf *b, int *fd)
{
    buf_open(r, 0, b, "mapped.txt", "mapped original bytes", true);
    *fd = open(b->path, O_WRONLY);
    CHECK(*fd >= 0);
    type(b, "y ");
    CHECK(save(b) == SAVECTL_OK);
    pump(r);
    expect(b, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    type(b, "z ");
    to_writing(r, b);
}
static inline void spoil(int fd) { CHECK(pwrite(fd, "MAPPED", 6, 0) == 6); }
/* The host replaces its text by one that reads no file. */
static inline void salvage(rig_t *r, buf *b)
{
    piece_close(b->tree);
    CHECK(piece_open_copy(r->reserve, (const uint8_t *)"salvaged", 8, &b->tree) == PIECE_OK);
    b->id = ++b->next_id;
    savectl_content_identity(b->s, b->id);
}
static inline void s_custody_source(void)
{
    /* The host has opened the file anew meanwhile, so that a valid newer source
     * exists. The temp's own source decides, and it refuses the rename. */
    TEST("custody source");
    int fd;
    to_displaced_source(&r, &a, &fd);
    spoil(fd);
    file *newer = calloc(1, sizeof *newer);
    CHECK(newer != NULL && file_open_begin(newer, r.pool, a.path, NULL) == FILE_OK);
    pump(&r);
    CHECK(file_open_ready(newer));
    unsigned renamed = atomic_load(&renames);
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    expect(&a, SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_SOURCE, true);
    CHECK(atomic_load(&renames) == renamed && holds(a.path, "y mapped original bytes"));
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    /* The live text reads the same broken map, so no checkpoint of it is true.
     * The token stays, and so does the diagnosis. */
    expect(&a, SAVECTL_RECOVERY_PENDING_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_SOURCE, true);
    CHECK(wrote(&r).checkpoints == 0 && a.releases == 1);
    /* Once the host has text of its own, the same steps end the save. */
    salvage(&r, &a);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(wrote(&r).checkpoints == 1 && savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_SOURCE, true);
    expect_written(&r, 2, 1, 1, 1);
    buf_close(&r, 0);
    close_source(&r, newer);
    free(newer);
    CHECK(close(fd) == 0);
    rig_stop(&r);
}
/* The same dead end, and the user gives the text up: that ends the token, but
 * only when nothing was renamed, and CANCELLED claims no protection. */
static inline void s_discard(void)
{
    for (int refused = 0; refused < 2; refused++) { /* the rename: never issued, proven undone */
        TEST(refused ? "discard after a refused rename" : "discard before the rename");
        int fd;
        to_displaced_source(&r, &a, &fd);
        if (refused) atomic_store(&fault_rename, RENAME_REFUSED);
        else spoil(fd);
        a.fence_answer = SAVECTL_OK;
        pump(&r);
        CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN);
        if (refused) spoil(fd);
        CHECK(!buf_settle(&r, &a)); /* a close is not that choice */
        expect(&a, SAVECTL_RECOVERY_PENDING_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_SOURCE, true);
        CHECK(a.releases == 1 && wrote(&r).cancelled == 0);
        savectl_discard(a.s);
        savectl_discard(a.s); /* idempotent */
        CHECK(savectl_runnable(a.s));
        pump(&r);
        CHECK(savectl_resolve(a.s) == SAVECTL_OK);
        pump(&r);
        expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_SOURCE, true);
        CHECK(a.releases == 2 && a.last.result == SAVECTL_PRIOR);
        expect_written(&r, 2, 1, 1, 1);
        written w = wrote(&r);
        CHECK(w.checkpoints == 0 && w.cancel.cancelled.outcome == JOURNAL_SAVE_CANCEL_CONFLICT &&
              w.cancel.cancelled.flags == 0 && cancel_protects_nothing(&a));
        CHECK(savectl_destroy(a.s) == SAVECTL_OK && holds(a.path, "y mapped original bytes"));
        a.s = NULL;
        buf_close(&r, 0);
        CHECK(close(fd) == 0);
        rig_stop(&r);
    }
    /* The rename happened, or nobody knows: the choice changes nothing. */
    for (int lost = 0; lost < 2; lost++) {
        TEST(lost ? "discard after a lost rename" : "discard after the rename");
        int fd;
        to_displaced_source(&r, &a, &fd);
        if (lost) atomic_store(&fault_rename, RENAME_LOST);
        else foreign_at(FILE_STEP_RENAMED, a.path, "foreign");
        a.checkpoint_answer = SAVECTL_BUSY;
        a.fence_answer = SAVECTL_OK;
        pump(&r);
        expect(&a, SAVECTL_CONFLICT_CANCEL, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
        spoil(fd);
        a.checkpoint_answer = SAVECTL_OK;
        savectl_discard(a.s);
        CHECK(!buf_settle(&r, &a) && phase(&a) == SAVECTL_CONFLICT_CANCEL);
        CHECK(a.releases == 1 && wrote(&r).cancelled == 0);
        salvage(&r, &a);
        CHECK(buf_settle(&r, &a) && a.releases == 2);
        written w = wrote(&r);
        CHECK(w.checkpoints == 1 && w.cancel.cancelled.checkpoint_commit_sequence == w.commit);
        buf_close(&r, 0);
        CHECK(close(fd) == 0);
        rig_stop(&r);
    }
}
/* FINISHED is complete, the name is taken and the text's source has changed: the
 * descriptor holds the last intact copy of S. A close alone does not drop it. */
static inline void s_discard_after_finished(void)
{
    TEST("discard after FINISHED");
    int fd;
    to_displaced_source(&r, &a, &fd);
    bk_hold_barriers(r.log, true);
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    expect(&a, SAVECTL_FINISHING, SAVECTL_ADMITTED, SAVECTL_OK, true);
    replace_file(a.path, "foreign");
    spoil(fd);
    bk_hold_barriers(r.log, false);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(a.releases == 1 && wrote(&r).checkpoints == 0);
    int held = count_fds();
    CHECK(!buf_settle(&r, &a)); /* the word is missing */
    CHECK(a.releases == 1 && count_fds() == held);
    savectl_discard(a.s);
    CHECK(buf_settle(&r, &a) && a.releases == 2 && a.last.result == SAVECTL_FOREIGN);
    expect_written(&r, 2, 2, 2, 0);
    CHECK(wrote(&r).checkpoints == 0 && holds(a.path, "foreign"));
    buf_close(&r, 0);
    CHECK(close(fd) == 0);
    rig_stop(&r);

    AGAIN("close of an idle conflict"); /* no save under way: no word needed */
    buf_open(&r, 0, &a, "idle.txt", "mapped original bytes", true);
    type(&a, "x ");
    write_file_in_place(a.path, "MAPPED");
    savectl_file_event(a.s);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
    CHECK(wrote(&r).checkpoints == 0 && buf_settle(&r, &a));
    buf_close(&r, 0);
    rig_stop(&r);
}
/* Save As from a mapped original that is written in place. */
static inline void s_save_as_source(void)
{
    char other[OS_PATH_MAX];
    TEST("source changed while the copy is written");
    CHECK(snprintf(other, sizeof other, "%s/other.txt", r.dir) > 0);
    buf_open(&r, 0, &a, "mapped.txt", "mapped original bytes", true);
    type(&a, "y ");
    gate_at(FILE_STEP_TEMP_CREATED);
    CHECK(save_as(&a, other) == SAVECTL_OK);
    pump(&r);
    write_file_in_place(a.path, "MAPPED");
    gate_release();
    pump(&r); /* a temp that failed its validation is never published */
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(count_names(r.dir, "other.txt") == 0 && a.fences == 0);
    buf_close(&r, 0);
    rig_stop(&r);

    AGAIN("source changed after the copy was validated");
    CHECK(snprintf(other, sizeof other, "%s/other.txt", r.dir) > 0);
    buf_open(&r, 0, &a, "mapped.txt", "mapped original bytes", true);
    type(&a, "y ");
    a.fence_after = 1;
    a.fence_answer = SAVECTL_BUSY;
    CHECK(save_as(&a, other) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_WRITING);
    write_file_in_place(a.path, "MAPPED");
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    CHECK(holds(other, "y mapped original bytes") && a.last.result == SAVECTL_INSTALLED);
    /* Saved, and then told that the live text's source has changed. */
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_SAVED, SAVECTL_SOURCE, false);
    CHECK(savectl_target_identity(a.s)->stat.id.index[0] == a.incoming.index[0]);
    expect_written(&r, 1, 1, 1, 0);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* The mapped backing outlives its other owners until the job has ended. */
static inline void s_mapped_lease(void)
{
    TEST("mapped lease");
    buf_open(&r, 0, &a, "lease.txt", "mapped original bytes", true);
    type(&a, "y ");
    gate_at(FILE_STEP_TEMP_CREATED); /* nothing is read yet */
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    piece_close(a.tree);
    CHECK(piece_open_copy(r.reserve, NULL, 0, &a.tree) == PIECE_OK);
    close_source(&r, a.file);
    free(a.file);
    a.file = NULL;
    savectl_close_begin(a.s); /* and the controller drops its own reference */
    CHECK(savectl_destroy(a.s) == SAVECTL_BUSY);
    gate_release();
    pump(&r);
    CHECK(model(&a).outcome == SAVECTL_SAVE_FAILED && a.last.result == SAVECTL_PRIOR);
    buf_close(&r, 0);

    buf_open(&r, 0, &a, "lease.txt", "mapped original bytes", true);
    type(&a, "y ");
    gate_at(FILE_STEP_TEMP_CREATED);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    piece_close(a.tree);
    CHECK(piece_open_copy(r.reserve, NULL, 0, &a.tree) == PIECE_OK);
    close_source(&r, a.file);
    free(a.file);
    a.file = NULL;
    gate_release();
    pump(&r);
    CHECK(model(&a).outcome == SAVECTL_SAVED && holds(a.path, "y mapped original bytes"));
    buf_close(&r, 0);
    rig_stop(&r);
}

/* ---- Save As, Keep, reload, close ------------------------------------------------------------- */
static inline void s_save_as(void)
{
    TEST("save as");
    buf_open(&r, 0, &a, NULL, NULL, false); /* untitled */
    CHECK(savectl_target_identity(a.s) == NULL && model(&a).dirty);
    type(&a, "first");
    char path[OS_PATH_MAX];
    CHECK(snprintf(path, sizeof path, "%s/new.txt", r.dir) > 0);
    a.fence_after = 1;
    a.fence_answer = SAVECTL_BUSY;
    CHECK(save_as(&a, path) == SAVECTL_OK);
    pump(&r);
    CHECK(savectl_target_identity(a.s) == NULL); /* no binding before it is proved */
    /* The name appears meanwhile: NOREPLACE keeps it. */
    write_file(path, "theirs", 6, O_EXCL);
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    expect(&a, SAVECTL_RECOVERY_PENDING_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(holds(path, "theirs"));
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    /* No conflict of ours: the text is as unsaved as before, and the user hears
     * that the name exists (A38 a). */
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(model(&a).failure.native_error == OS_E_EXIST && holds(path, "theirs"));
    CHECK(savectl_target_identity(a.s) == NULL && a.last.result == SAVECTL_FOREIGN);
    CHECK(wrote(&r).cancel.cancelled.outcome == JOURNAL_SAVE_CANCEL_UNTITLED &&
          wrote(&r).cancel.cancelled.flags == 0);
    buf_close(&r, 0);
    CHECK(unlink(path) == 0);

    /* The same with a file of our own: untouched, then changed as well. */
    for (int own = 0; own < 2; own++) {
        buf_open(&r, 0, &a, "own.txt", "own", false);
        type(&a, "x ");
        foreign_at(FILE_STEP_FSYNCED, path, "theirs");
        CHECK(save_as(&a, path) == SAVECTL_OK);
        pump(&r);
        expect(&a, SAVECTL_RECOVERY_PENDING_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
        if (own) replace_file(a.path, "own too");
        CHECK(savectl_resolve(a.s) == SAVECTL_OK);
        pump(&r);
        CHECK(a.last.result == SAVECTL_FOREIGN && holds(path, "theirs"));
        written w = wrote(&r);
        if (own) {
            expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, true);
            CHECK(model(&a).saved_id == 0 && holds(a.path, "own too"));
            CHECK(w.cancel.cancelled.outcome == JOURNAL_SAVE_CANCEL_CONFLICT &&
                  w.cancel.cancelled.flags == 0);
        } else {
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
            CHECK(model(&a).failure.native_error == OS_E_EXIST && model(&a).saved_id == 1);
            CHECK(w.cancel.cancelled.outcome == JOURNAL_SAVE_CANCEL_PRIOR_TARGET &&
                  w.cancel.cancelled.flags == JOURNAL_SAVE_CANCEL_HAS_SAVED &&
                  w.cancel.cancelled.saved_content_id == 1);
            CHECK(save(&a) == SAVECTL_OK); /* the own name was never in question */
            pump(&r);
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        }
        buf_close(&r, 0);
        CHECK(unlink(path) == 0);
    }

    buf_open(&r, 0, &a, "own.txt", "own", false);
    type(&a, "x ");
    CHECK(save_as(&a, path) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(holds(path, "x own") && holds(a.path, "own"));
    CHECK(savectl_target_identity(a.s)->stat.id.index[0] == a.incoming.index[0]);
    buf_close(&r, 0);
    rig_stop(&r);
}
static inline void s_keep(void)
{
    TEST("keep");
    reach(&r, &a, SAVECTL_IDLE_CHANGED);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
    CHECK(wrote(&r).checkpoints == 1);
    a.checkpoint_answer = SAVECTL_NOMEM; /* a failed Keep leaves the prompt */
    CHECK(savectl_keep(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CHANGED && model(&a).failure.error == SAVECTL_NOMEM);
    a.checkpoint_answer = SAVECTL_OK;
    pump(&r); /* and what it protects from is protected again, unasked */
    CHECK(wrote(&r).checkpoints == 2 && phase(&a) == SAVECTL_IDLE_CHANGED);
    CHECK(savectl_keep(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_NO_SAVE, SAVECTL_OK, true);
    CHECK(model(&a).saved_id == 0 && holds(a.path, "foreign"));
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(holds(a.path, "typed text on disk"));
    /* Clean after it: another look finds nothing. */
    savectl_file_event(a.s);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* What Keep accepts is not the buffer's text, and may not move under it. */
static inline void s_keep_looks(void)
{
    TEST("keep of an unmodified buffer");
    buf_open(&r, 0, &a, "keep.txt", "disk", false);
    replace_file(a.path, "foreign");
    savectl_file_event(a.s);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, false);
    CHECK(savectl_keep(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_NO_SAVE, SAVECTL_OK, true);
    CHECK(model(&a).saved_id == 0);
    /* The file changes again while the checkpoint is on its way. */
    replace_file(a.path, "second");
    savectl_file_event(a.s);
    pump(&r);
    a.hold_barriers_at_protect = true;
    CHECK(savectl_keep(a.s) == SAVECTL_OK);
    pump(&r);
    replace_file(a.path, "third");
    a.hold_barriers_at_protect = false;
    bk_hold_barriers(r.log, false);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
    buf_close(&r, 0);
    rig_stop(&r);

    /* So may the bytes that the kept text reads. */
    AGAIN("keep with a source that changes");
    int fd;
    to_displaced_source(&r, &a, &fd);
    a.fence_answer = SAVECTL_LIMIT;
    pump(&r);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    replace_file(a.path, "foreign");
    savectl_file_event(a.s);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CHANGED);
    a.hold_barriers_at_protect = true;
    CHECK(savectl_keep(a.s) == SAVECTL_OK);
    pump(&r);
    spoil(fd);
    a.hold_barriers_at_protect = false;
    bk_hold_barriers(r.log, false);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_SOURCE, true);
    buf_close(&r, 0);
    CHECK(close(fd) == 0);
    rig_stop(&r);
}
/* A38 (b): with the file, the saved text is gone, whoever notices it. */
static inline void s_deleted(void)
{
    static const char *const how[] = {"deleted, hint", "changed, then deleted", "deleted, reload",
                                      "deleted, save", "deleted before the rename"};
    for (int i = 0; i < 5; i++) {
        TEST(how[i]);
        buf_open(&r, 0, &a, "gone.txt", "disk", false);
        char away[OS_PATH_MAX];
        CHECK(snprintf(away, sizeof away, "%s/away.txt", r.dir) > 0);
        if (i == 1) {
            replace_file(a.path, "foreign");
            savectl_file_event(a.s);
            pump(&r);
            expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, false);
        }
        if (i == 4) {
            a.fence_after = 1;
            a.fence_answer = SAVECTL_BUSY;
            CHECK(save(&a) == SAVECTL_OK);
            pump(&r);
            CHECK(phase(&a) == SAVECTL_WRITING);
        }
        CHECK(!model(&a).dirty && rename(a.path, away) == 0);
        if (i < 2) savectl_file_event(a.s);
        if (i == 2) CHECK(savectl_reload(a.s) == SAVECTL_OK); /* finds nothing to read */
        if (i == 3) { /* the metadata read before PREPARED finds the name empty */
            CHECK(save(&a) == SAVECTL_OK);
        }
        if (i == 4) a.fence_answer = SAVECTL_OK;
        pump(&r);
        CHECK(model(&a).saved_id == 0 && model(&a).dirty);
        if (phase(&a) == SAVECTL_RECOVERY_PENDING_CHANGED) {
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
            CHECK(wrote(&r).cancel.cancelled.flags == 0);
        }
        CHECK(phase(&a) == SAVECTL_IDLE_CHANGED && model(&a).failure.error == SAVECTL_CHANGED);
        /* The same file comes back: the check decides, not the memory. */
        CHECK(rename(away, a.path) == 0);
        savectl_file_event(a.s);
        pump(&r);
        CHECK(phase(&a) == SAVECTL_IDLE_CHANGED && model(&a).saved_id == 0);
        CHECK(savectl_keep(a.s) == SAVECTL_OK);
        pump(&r);
        CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && model(&a).saved_id == 0 && model(&a).dirty);
        buf_close(&r, 0);
        rig_stop(&r);
    }
}
/* A file that is appended to, deleted and made anew, as in log rotation, under
 * a buffer that nobody edited. Mapped or copied, the answers are the same: from
 * the deletion on the buffer holds the only copy, so a save has to ask. */
static inline void s_rotated(void)
{
    static char what[64];
    for (int mapped = 0; mapped < 2; mapped++)
        for (int reload = 0; reload < 2; reload++) {
            (void)snprintf(what, sizeof what, "rotated, mapped %d reload %d", mapped, reload);
            TEST(what);
            buf_open(&r, 0, &a, "app.log", "old log", mapped);
            write_file(a.path, " +", 2, O_APPEND);
            savectl_file_event(a.s);
            pump(&r); /* the mapped source denies the protection */
            CHECK(wrote(&r).checkpoints == (mapped ? 0u : 1u));
            expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, false);
            if (reload) CHECK(savectl_reload(a.s) == SAVECTL_OK); /* silent (A28) */
            CHECK(unlink(a.path) == 0);
            savectl_file_event(a.s);
            pump(&r);
            expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
            CHECK(model(&a).saved_id == 0);
            write_file(a.path, "new log", 7, O_EXCL);
            savectl_file_event(a.s);
            pump(&r);
            expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
            CHECK(model(&a).saved_id == 0 && save(&a) == SAVECTL_CHANGED && holds(a.path, "new log"));
            buf_close(&r, 0);
            rig_stop(&r);
        }
}
static inline void s_reload(void)
{
    TEST("reload");
    reach(&r, &a, SAVECTL_IDLE_CHANGED);
    CHECK(savectl_reload(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_RELOADING);
    /* An edit, even one undone to the same id, makes the result old. */
    uint64_t was = a.id;
    type(&a, "z");
    untype(&a, 1, was);
    savectl_reload_result none;
    CHECK(savectl_take_reload(a.s, 99, &none) == SAVECTL_CHANGED);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
    /* So does a newer hint. */
    CHECK(savectl_reload(a.s) == SAVECTL_OK);
    pump(&r);
    savectl_file_event(a.s);
    CHECK(savectl_take_reload(a.s, 99, &none) == SAVECTL_CHANGED);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CHANGED);
    CHECK(savectl_reload(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(adopt_reload(&a));
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_NO_SAVE, SAVECTL_OK, false);
    type(&a, "mine ");
    CHECK(save(&a) == SAVECTL_BUSY); /* the former source is on its way out */
    pump(&r);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(holds(a.path, "mine foreign"));
    /* No memory: an answer of its own, and nothing else happens. */
    savectl_model before = model(&a), after;
    fault_reserve = true;
    CHECK(savectl_reload(a.s) == SAVECTL_NOMEM);
    after = model(&a);
    CHECK(same_model(&before, &after) && !savectl_runnable(a.s));
    /* The change that a reload was to answer outlives the reload. */
    replace_file(a.path, "newer");
    savectl_file_event(a.s);
    CHECK(savectl_reload(a.s) == SAVECTL_OK);
    type(&a, "z");
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_SAVED, SAVECTL_CHANGED, true);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* Close after every single turn of everything that can be under way, with every
 * foreign act before the start or just before the close. The close always ends,
 * by resolve alone or by the user's word where the text has lost its source. */
typedef enum deed { D_SAVE, D_SAVE_AS, D_CHECK, D_RELOAD, D_BUSY_CHECKPOINT, D_COUNT } deed;
typedef enum foreigner { F_NOBODY, F_REPLACE, F_IN_PLACE, F_UNLINK, F_NO_PARENT, F_COUNT } foreigner;
typedef struct sweep { unsigned runs, words; } sweep;

static inline void interfere(const char *dir, const buf *b, foreigner who)
{
    switch (who) {
    case F_NOBODY: return;
    case F_REPLACE: replace_file(b->path, "foreign"); return;
    case F_IN_PLACE: write_file_in_place(b->path, "TEXT"); return;
    case F_UNLINK: CHECK(unlink(b->path) == 0); return;
    case F_NO_PARENT: CHECK(chmod(dir, 0) == 0); return;
    case F_COUNT: break;
    }
    BROKEN("foreigner");
}
static inline bool is_one_of(const char *path, const char *x, const char *y)
{
    return holds(path, x) || holds(path, y);
}
/* True when the deed was over before the close. */
static inline bool close_after(deed what, bool mapped, foreigner who, bool early, unsigned turns,
                               sweep *sum)
{
    static char name[96];
    (void)snprintf(name, sizeof name, "close: deed %d mapped %d foreigner %d early %d turns %u",
                   what, mapped, who, early, turns);
    TEST(name);
    char dir[OS_PATH_MAX], other[OS_PATH_MAX];
    CHECK(snprintf(dir, sizeof dir, "%s/own", r.dir) > 0 && mkdir(dir, 0700) == 0);
    CHECK(snprintf(other, sizeof other, "%s/other.txt", r.dir) > 0);
    buf_open(&r, 0, &a, "own/race.txt", "text on disk", mapped);
    type(&a, "typed ");
    if (early) interfere(dir, &a, who);
    switch (what) {
    case D_SAVE: CHECK(save(&a) == SAVECTL_OK); break;
    case D_SAVE_AS: CHECK(save_as(&a, other) == SAVECTL_OK); break;
    case D_RELOAD: CHECK(savectl_reload(a.s) == SAVECTL_OK); break;
    case D_BUSY_CHECKPOINT: a.checkpoint_answer = SAVECTL_BUSY; /* fall through */
    case D_CHECK: savectl_file_event(a.s); break;
    case D_COUNT: BROKEN("deed");
    }
    for (unsigned i = 0; i < turns; i++) one_turn(&r);
    bool over = !savectl_runnable(a.s) && !work_mailbox_pending(r.pool) && !journal_runnable(r.log);
    if (!early) interfere(dir, &a, who);
    savectl_close_begin(a.s);
    one_turn(&r);
    a.checkpoint_answer = SAVECTL_OK;
    bool gone = buf_settle(&r, &a);
    if (who == F_NO_PARENT) {
        /* Only a token whose names nobody can look at waits for the directory. */
        CHECK(gone || (what == D_SAVE && a.releases < a.admissions));
        CHECK(chmod(dir, 0700) == 0);
        gone = gone || buf_settle(&r, &a);
    }
    if (!gone) {
        expect(&a, phase(&a), SAVECTL_SAVE_FAILED, model(&a).failure.error, true);
        CHECK(mapped && a.releases < a.admissions && who != F_NOBODY);
        savectl_discard(a.s);
        gone = buf_settle(&r, &a);
        CHECK(gone);
        sum->words++;
    }
    sum->runs++;
    written w = wrote(&r);
    CHECK(w.prepared == w.finished + w.cancelled && a.releases == a.admissions);
    switch (who) {
    case F_NOBODY:
    case F_NO_PARENT: CHECK(is_one_of(a.path, "text on disk", "typed text on disk")); break;
    case F_REPLACE: CHECK(holds(a.path, "foreign")); break;
    case F_IN_PLACE: CHECK(is_one_of(a.path, "TEXT on disk", "TEXTd text on disk")); break;
    case F_UNLINK: CHECK(access(a.path, F_OK) != 0); break;
    case F_COUNT: break;
    }
    CHECK(access(other, F_OK) != 0 || holds(other, "typed text on disk"));
    buf_close(&r, 0);
    /* A temp in a directory that lost its permissions cannot be unlinked. */
    CHECK(who == F_NO_PARENT || count_names(dir, ".sublimite-v2-") == 0);
    remove_dir(dir);
    rig_stop(&r);
    return over;
}
static inline void close_after_every_turn(void)
{
    sweep sum = {0};
    atomic_store(&skip_sync, true);
    for (int what = 0; what < D_COUNT; what++)
        for (int mapped = 0; mapped < 2; mapped++)
            for (int who = 0; who < F_COUNT; who++)
                for (int early = 0; early < 2; early++)
                    for (unsigned turns = 0;; turns++)
                        if (close_after((deed)what, mapped, (foreigner)who, early, turns, &sum)) break;
    atomic_store(&skip_sync, false);
    CHECK(sum.words > 0);
    printf("  close after every turn: %u runs, %u ended by discard\n", sum.runs, sum.words);
}

/* Close at every phase, with the effect already exposed still settled. */
static inline void s_close_each_phase(void)
{
    static char what[64];
    for (int p = 0; p < 11; p++) {
        (void)snprintf(what, sizeof what, "close in state %d", p);
        TEST(what);
        reach(&r, &a, (savectl_phase)p);
        savectl_close_begin(a.s);
        savectl_close_begin(a.s); /* idempotent */
        CHECK(savectl_destroy(a.s) == SAVECTL_BUSY);
        let_go(&a);
        pump(&r);
        while (savectl_destroy(a.s) != SAVECTL_OK) {
            CHECK(savectl_resolve(a.s) == SAVECTL_OK); /* the only way on is resolve */
            pump(&r);
        }
        CHECK(a.releases == a.admissions);
        bool ours = p == SAVECTL_VERIFYING_FD || p == SAVECTL_DIRSYNC_RETRY || p == SAVECTL_FINISHING;
        bool theirs = p == SAVECTL_IDLE_CHANGED || p == SAVECTL_RECOVERY_PENDING_CHANGED ||
                      p == SAVECTL_CONFLICT_CANCEL;
        CHECK(holds(a.path, ours ? "typed text on disk" : theirs ? "foreign" : "text on disk"));
        /* A second controller takes over the owner, for the common clean-up. */
        file_target t;
        observe(a.path, &t);
        savectl_options o = buf_options(&a, NULL, &t);
        CHECK(savectl_create(&a.s, &o) == SAVECTL_OK);
        buf_close(&r, 0);
        rig_stop(&r);
    }
    /* A write in progress stops at the poll; a queued one never starts. */
    for (int queued = 0; queued < 2; queued++) {
        TEST(queued ? "close before the write" : "close in the write");
        buf_open(&r, 0, &a, "w.txt", "disk", false);
        type(&a, "x ");
        if (queued) hold_worker(&r);
        else gate_at(FILE_STEP_MID_WRITE);
        CHECK(save(&a) == SAVECTL_OK);
        pump(&r);
        savectl_close_begin(a.s);
        CHECK(savectl_destroy(a.s) == SAVECTL_BUSY);
        if (queued) release_worker(&r);
        else gate_release();
        pump(&r);
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_CLOSED, true);
        CHECK(a.last.result == SAVECTL_PRIOR && a.fences == 0 && holds(a.path, "disk"));
        expect_written(&r, 0, 0, 0, 0);
        buf_close(&r, 0);
        rig_stop(&r);
    }
    TEST("close while PREPARED's barrier is out");
    buf_open(&r, 0, &a, "w.txt", "disk", false);
    type(&a, "x ");
    bk_hold_barriers(r.log, true);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    savectl_close_begin(a.s);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_PREPARING && savectl_resolve(a.s) == SAVECTL_BUSY);
    bk_hold_barriers(r.log, false);
    pump(&r);
    expect(&a, SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_CLOSED, true);
    CHECK(holds(a.path, "disk"));
    buf_close(&r, 0);
    expect_written(&r, 1, 0, 0, 1);
    rig_stop(&r);
    close_after_every_turn();
}

/* ---- custody at every hand-over --------------------------------------------------------------- */
static inline void s_custody_handovers(void)
{
    /* Each job in turn is refused by the pool, then delayed behind another. */
    for (int refused = 0; refused < 2; refused++) {
        TEST(refused ? "refused submits" : "delayed jobs");
        buf_open(&r, 0, &a, "hand.txt", "disk", false);
        type(&a, "x ");
        CHECK(save(&a) == SAVECTL_OK);
        uint64_t until = os_now_ns() + UINT64_C(20000000000);
        bool refuse = refused != 0;
        while (phase(&a) != SAVECTL_IDLE_CLEAN) {
            CHECK(os_now_ns() < until);
            if (refuse) {
                atomic_store(&fault_submit, 1);
            } else if (!r.worker_held && refused == 0) {
                hold_worker(&r);
            }
            for (int i = 0; i < 3; i++) {
                (void)work_mailbox_drain(r.pool, rig_route, &r);
                journal_service(r.log);
                savectl_tick(a.s);
            }
            if (r.worker_held) release_worker(&r);
            atomic_store(&fault_submit, 0);
            pump(&r);
        }
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        CHECK(holds(a.path, "x disk") && a.releases == 1);
        buf_close(&r, 0);
        rig_stop(&r);
    }
    /* Renames that fail: refused, and lost without evidence. */
    rig_t r;
    buf a;
    AGAIN("rename refused");
    buf_open(&r, 0, &a, "ren.txt", "disk", false);
    type(&a, "x ");
    atomic_store(&fault_rename, RENAME_REFUSED);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_FILE_IO, true);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_CANCELLED, SAVECTL_FILE_IO, true);
    CHECK(count_names(r.dir, ".sublimite-v2-") == 0 && holds(a.path, "disk"));
    CHECK(model(&a).saved_id == 1); /* the prior file was seen intact */
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    buf_close(&r, 0);
    rig_stop(&r);
    AGAIN("rename lost");
    buf_open(&r, 0, &a, "ren.txt", "disk", false);
    type(&a, "x ");
    atomic_store(&fault_rename, RENAME_LOST);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    /* Neither name proves anything: protect the text, then cancel. */
    expect(&a, SAVECTL_CONFLICT_CANCEL, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(model(&a).saved_id == 0 && wrote(&r).checkpoints == 1 && a.releases == 0);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, true);
    CHECK(a.last.result == SAVECTL_PRIOR && holds(a.path, "disk"));
    expect_written(&r, 1, 0, 0, 1);
    buf_close(&r, 0);
    rig_stop(&r);
    /* The disk of the user's file is full, at once or within the text. */
    for (int64_t room = 0; room <= 3; room += 3) {
        AGAIN(room ? "disk full after 3 bytes" : "disk full");
        buf_open(&r, 0, &a, "full.txt", "disk", false);
        type(&a, "x ");
        atomic_store(&disk_room, room);
        CHECK(save(&a) == SAVECTL_OK);
        pump(&r);
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_FILE_IO, true);
        CHECK(atomic_load(&disk_room) == 0 && model(&a).failure.native_error == OS_E_NOSPC);
        CHECK(a.last.result == SAVECTL_PRIOR && holds(a.path, "disk") && a.fences == 0);
        CHECK(count_names(r.dir, ".sublimite-v2-") == 0);
        expect_written(&r, 0, 0, 0, 0);
        type(&a, "y "); /* the text was kept, and goes on */
        atomic_store(&disk_room, -1);
        CHECK(save(&a) == SAVECTL_OK);
        pump(&r);
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        CHECK(holds(a.path, "y x disk"));
        buf_close(&r, 0);
        rig_stop(&r);
    }
    AGAIN("temp sync refused");
    buf_open(&r, 0, &a, "ts.txt", "disk", false);
    type(&a, "x ");
    atomic_store(&fault_file_sync, 1);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_FILE_IO, true);
    CHECK(a.last.result == SAVECTL_PRIOR && holds(a.path, "disk") && a.fences == 0);
    expect_written(&r, 0, 0, 0, 0);
    buf_close(&r, 0);
    rig_stop(&r);
}

/* ---- admission, looks and messages ------------------------------------------------------------- */
static inline void s_bad_paths(void)
{
    TEST("bad paths");
    buf_open(&r, 0, &a, "good.txt", "disk", false);
    type(&a, "x ");
    file_target t;
    observe(a.path, &t);
    file_target bad = t;
    CHECK(snprintf(bad.path, sizeof bad.path, "relative.txt") > 0);
    CHECK(save_to(&a, &bad) == SAVECTL_FILE_IO && model(&a).failure.native_error == OS_E_INVAL);
    CHECK(snprintf(bad.path, sizeof bad.path, "%s/", r.dir) > 0);
    CHECK(save_to(&a, &bad) == SAVECTL_FILE_IO && model(&a).failure.native_error == OS_E_ISDIR);
    memset(bad.path, 'a', sizeof bad.path); /* no end at all */
    bad.path[0] = '/';
    CHECK(save_to(&a, &bad) == SAVECTL_FILE_IO);
    bad.path[OS_NAME_MAX + 2] = '\0'; /* a leaf longer than any name */
    CHECK(save_to(&a, &bad) == SAVECTL_FILE_IO &&
          model(&a).failure.native_error == OS_E_NAMETOOLONG);
    observe(r.dir, &bad);
    CHECK(save_to(&a, &bad) == SAVECTL_UNSUPPORTED);
    /* A new observation of the bound name grants nothing. */
    replace_file(a.path, "foreign");
    observe(a.path, &bad);
    CHECK(save_to(&a, &bad) == SAVECTL_CHANGED && holds(a.path, "foreign"));
    /* A stale boundary. */
    t.expectation = *savectl_target_identity(a.s);
    a.id++;
    CHECK(save_to(&a, &t) == SAVECTL_BUSY);
    a.id--;
    CHECK(model(&a).outcome == SAVECTL_NO_SAVE && a.admissions == 0);
    expect_written(&r, 0, 0, 0, 0);
    buf_close(&r, 0);
    rig_stop(&r);
}
static inline void s_checks(void)
{
    TEST("checks");
    buf_open(&r, 0, &a, "look.txt", "disk", false);
    /* An unmodified buffer stays clean, so that it can be reloaded silently. */
    replace_file(a.path, "foreign");
    savectl_file_event(a.s);
    savectl_file_event(a.s);
    CHECK(save(&a) == SAVECTL_BUSY); /* a check is due before any save */
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, false);
    CHECK(savectl_reload(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(adopt_reload(&a));
    pump(&r);
    /* A look that fails names its cause, keeps the binding and bars saves. */
    type(&a, "x ");
    atomic_store(&fault_stat_path, 1);
    savectl_file_event(a.s);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_NO_SAVE, SAVECTL_FILE_IO, true);
    CHECK(!savectl_runnable(a.s) && save(&a) == SAVECTL_FILE_IO);
    pump(&r);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    /* Hints about our own rename are not news. */
    savectl_file_event(a.s);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(wrote(&r).checkpoints == 1);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* Looks that must not be skipped, believed or merged. */
static inline void s_looks(void)
{
    TEST("a hint during a check");
    buf_open(&r, 0, &a, "look.txt", "disk", false);
    hold_worker(&r); /* the check cannot land in the tick that submits it */
    savectl_file_event(a.s);
    savectl_tick(a.s);
    release_worker(&r);
    while (rig_jobs(&r)) os_sleep_ns(20000); /* it has looked, and nobody knows yet */
    replace_file(a.path, "foreign");
    savectl_file_event(a.s);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, false);
    buf_close(&r, 0);
    rig_stop(&r);

    AGAIN("close after a failed look");
    buf_open(&r, 0, &a, "look.txt", "disk", false);
    atomic_store(&fault_stat_path, 1);
    savectl_file_event(a.s);
    pump(&r);
    CHECK(!savectl_runnable(a.s));
    savectl_close_begin(a.s);
    CHECK(savectl_runnable(a.s)); /* the host's next turn, not a new event, ends it */
    pump(&r);
    CHECK(savectl_destroy(a.s) == SAVECTL_OK);
    a.s = NULL;
    buf_close(&r, 0);
    rig_stop(&r);

    /* The name is taken after the verification: FINISHED is not written. */
    AGAIN("the look before FINISHED");
    buf_open(&r, 0, &a, "look.txt", "disk", false);
    type(&a, "x ");
    gate_at(GATE_VERIFY);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_VERIFYING_FD);
    hold_worker(&r);
    gate_release();
    uint64_t until = os_now_ns() + UINT64_C(20000000000);
    while (phase(&a) == SAVECTL_VERIFYING_FD) { /* pump does not wait for a held worker */
        CHECK(os_now_ns() < until);
        pump(&r);
    }
    CHECK(phase(&a) == SAVECTL_FINISHING);
    replace_file(a.path, "foreign");
    release_worker(&r);
    pump(&r);
    expect(&a, SAVECTL_CONFLICT_CANCEL, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    expect_written(&r, 1, 1, 0, 0);
    buf_close(&r, 0);
    rig_stop(&r);

    AGAIN("adoption sees nothing");
    buf_open(&r, 0, &a, "look.txt", "disk", false);
    type(&a, "x ");
    to_writing(&r, &a);
    bk_hold_barriers(r.log, true);
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    atomic_store(&fault_stat_path, 1);
    bk_hold_barriers(r.log, false);
    pump(&r);
    expect(&a, SAVECTL_FINISHING, SAVECTL_SAVE_FAILED, SAVECTL_FILE_IO, true);
    CHECK(a.releases == 0 && savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    buf_close(&r, 0);
    rig_stop(&r);

    /* An unmodified buffer still knows its saved text; its file does not. */
    AGAIN("CANCELLED for a changed file");
    buf_open(&r, 0, &a, "look.txt", "disk", false);
    foreign_at(FILE_STEP_FSYNCED, a.path, "foreign");
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_RECOVERY_PENDING_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, false);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, false);
    CHECK(wrote(&r).cancel.cancelled.flags == 0 && wrote(&r).cancel.cancelled.saved_content_id == 0);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* A mapped source denies the protection of a changed buffer. Each hint is worth
 * one more try and one look whether the file is gone. */
static inline void to_denied(rig_t *r, buf *b)
{
    buf_open(r, 0, b, "app.log", "old log", true);
    write_file(b->path, " +", 2, O_APPEND);
    savectl_file_event(b->s);
    pump(r);
    expect(b, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, false);
}
/* The next look has begun and has not asked for the name yet. */
static inline void to_look(rig_t *r)
{
    gate_at(GATE_LOOK);
    uint64_t until = os_now_ns() + UINT64_C(20000000000);
    while (!atomic_load(&gate_entered)) {
        CHECK(os_now_ns() < until);
        pump(r);
    }
}
/* The file goes, and the hint for it comes, after the look has seen the file
 * and before anybody has read what it saw. The hint is not lost (A38 b).
 * Both journals reach this moment. Waiting for "the job that the hint started"
 * does not: on the writer that is the refused checkpoint, and the look is next. */
static inline void s_deleted_behind_a_look(void)
{
    TEST("deleted behind a look");
    to_denied(&r, &a);
    savectl_file_event(a.s);
    to_look(&r);
    gate_release();
    while (rig_jobs(&r)) os_sleep_ns(20000); /* it has seen the file */
    CHECK(unlink(a.path) == 0);
    savectl_file_event(a.s);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
    CHECK(model(&a).saved_id == 0);
    write_file(a.path, "new log", 7, O_EXCL);
    savectl_file_event(a.s);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
    CHECK(model(&a).saved_id == 0);
    buf_close(&r, 0);
    rig_stop(&r);
}
/* While the source stays denied, a hint during a look is worth exactly one
 * more look, any number of them no more than that, and no hint is worth none. */
static inline void s_looks_counted(void)
{
    static char what[64];
    for (unsigned hints = 0; hints < 3; hints++) {
        (void)snprintf(what, sizeof what, "looks, hints during one %u", hints);
        TEST(what);
        to_denied(&r, &a);
        unsigned before = atomic_load(&name_looks);
        savectl_file_event(a.s);
        to_look(&r);
        CHECK(atomic_load(&name_looks) == before + 1);
        for (unsigned i = 0; i < hints; i++) savectl_file_event(a.s);
        gate_release();
        pump(&r);
        CHECK(atomic_load(&name_looks) == before + 1 + (hints > 0));
        CHECK(!savectl_runnable(a.s));
        for (int i = 0; i < 5; i++) one_turn(&r);
        CHECK(atomic_load(&name_looks) == before + 1 + (hints > 0)); /* it does not ask itself */
        expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, false);
        buf_close(&r, 0);
        rig_stop(&r);
    }
}
/* Hints arrive at any moment of a look that fails, and the text can still go
 * elsewhere without another one. */
static inline void s_hints_while_unseen(void)
{
    static char what[64];
    enum { BEFORE = 1, QUEUED = 2, LOOKING = 4, LOOKED = 8, LANDED = 16, EVERY = 31 };
    for (int at = 1; at <= EVERY; at = at == LANDED ? EVERY : at * 2) {
        (void)snprintf(what, sizeof what, "hints while unseen, moments %d", at);
        TEST(what);
        char dir[OS_PATH_MAX], other[OS_PATH_MAX];
        CHECK(snprintf(dir, sizeof dir, "%s/own", r.dir) > 0 && mkdir(dir, 0700) == 0);
        CHECK(snprintf(other, sizeof other, "%s/other.txt", r.dir) > 0);
        buf_open(&r, 0, &a, "own/file.txt", "disk", false);
        type(&a, "x ");
        CHECK(chmod(dir, 0) == 0);
        savectl_file_event(a.s);
        if (at & BEFORE) savectl_file_event(a.s);
        hold_worker(&r);
        savectl_tick(a.s);
        if (at & QUEUED) savectl_file_event(a.s);
        gate_at(GATE_LOOK);
        release_worker(&r);
        while (!atomic_load(&gate_entered)) os_sleep_ns(20000);
        if (at & LOOKING) savectl_file_event(a.s);
        gate_release();
        while (rig_jobs(&r)) os_sleep_ns(20000);
        if (at & LOOKED) savectl_file_event(a.s);
        savectl_tick(a.s);
        if (at & LANDED) savectl_file_event(a.s);
        pump(&r);
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_NO_SAVE, SAVECTL_FILE_IO, true);
        CHECK(save_as(&a, other) == SAVECTL_OK);
        pump(&r);
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        CHECK(holds(other, "x disk") && chmod(dir, 0700) == 0);
        buf_close(&r, 0);
        remove_dir(dir);
        rig_stop(&r);
        if (at == EVERY) break;
    }
}
/* A38 (e): the own name cannot be looked at, and the text can go elsewhere. */
static inline void s_save_as_unseen(void)
{
    for (int i = 0; i < 6; i++) {
        static const char *const how[] = {
            "own name unseen", "own name unseen, stale source", "own name unseen, cancelled",
            "own name unseen, taken", "own name unseen, no temp", "own name unseen later, taken"};
        TEST(how[i]);
        char dir[OS_PATH_MAX], other[OS_PATH_MAX];
        CHECK(snprintf(dir, sizeof dir, "%s/own", r.dir) > 0 && mkdir(dir, 0700) == 0);
        CHECK(snprintf(other, sizeof other, "%s/other.txt", r.dir) > 0);
        buf_open(&r, 0, &a, "own/file.txt", "mapped original bytes", true);
        type(&a, "x ");
        if (i == 1) write_file_in_place(a.path, "MAPPED");
        if (i != 5) {
            CHECK(chmod(dir, 0) == 0);
            savectl_file_event(a.s);
            pump(&r);
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_NO_SAVE, SAVECTL_FILE_IO, true);
            CHECK(save(&a) == SAVECTL_FILE_IO); /* over the own name: not before it is seen */
            pump(&r);
        }
        if (i == 2) { a.fence_after = 1; a.fence_answer = SAVECTL_LIMIT; }
        if (i == 3 || i == 5) foreign_at(FILE_STEP_FSYNCED, other, "theirs");
        if (i == 4) atomic_store(&fault_file_sync, 1);
        gate_at(FILE_STEP_TEMP_CREATED);
        CHECK(save_as(&a, other) == SAVECTL_OK);
        pump(&r);
        CHECK((atomic_load(&gate_entered) == 0) == (i == 1)); /* stale: not one byte is copied */
        if (i == 5) CHECK(chmod(dir, 0) == 0);
        gate_release();
        pump(&r);
        if (i == 0) {
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
            CHECK(holds(other, "x mapped original bytes"));
        } else if (i == 1) {
            CHECK(model(&a).outcome == SAVECTL_SAVE_FAILED && count_names(r.dir, "other.txt") == 0);
            CHECK(a.last.result == SAVECTL_PRIOR);
        } else if (i == 4) {
            CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && model(&a).outcome == SAVECTL_SAVE_FAILED);
        } else {
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
            CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && model(&a).saved_id == 1 && a.releases == 1);
            CHECK(model(&a).outcome == (i == 2 ? SAVECTL_CANCELLED : SAVECTL_SAVE_FAILED));
            CHECK(wrote(&r).cancel.cancelled.flags == 0); /* nobody saw the saved text */
        }
        if (i != 0) CHECK(save(&a) == SAVECTL_FILE_IO); /* the look is still owed */
        CHECK(chmod(dir, 0700) == 0);
        savectl_file_event(a.s);
        pump(&r);
        CHECK(phase(&a) == (i == 1 ? SAVECTL_IDLE_CHANGED : SAVECTL_IDLE_CLEAN));
        buf_close(&r, 0);
        remove_dir(dir);
        rig_stop(&r);
    }
}
typedef struct mail { work_msg m[32]; int n; } mail;
static inline void keep_mail(const work_msg *m, void *ud)
{
    mail *box = ud;
    CHECK(box->n < 32);
    box->m[box->n++] = *m;
}
static inline bool slot_in_use(const rig_t *r, uint32_t slot)
{
    return atomic_load(&r->pool->slots[slot].busy) != 0;
}
static inline void s_messages(void)
{
    TEST("messages");
    buf_open(&r, 0, &a, "mail.txt", "disk", false);
    static mail first, second;
    first.n = second.n = 0;
    hold_worker(&r); /* it takes a slot, so that both reloads get the next one */
    CHECK(savectl_reload(a.s) == SAVECTL_OK);
    release_worker(&r);
    while (first.n == 0 || rig_jobs(&r)) (void)work_mailbox_drain(r.pool, keep_mail, &first);
    savectl_tick(a.s);
    int ours = 0;
    for (int i = 0; i < first.n; i++) ours += savectl_receive(a.s, &first.m[i]);
    CHECK(ours > 0);
    pump(&r);
    savectl_model ready = model(&a), after;
    for (int i = 0; i < first.n; i++) (void)savectl_receive(a.s, &first.m[i]); /* again */
    pump(&r);
    after = model(&a);
    CHECK(same_model(&ready, &after) && adopt_reload(&a));
    CHECK(savectl_reload(a.s) == SAVECTL_BUSY); /* the former source is on its way out */
    pump(&r);
    /* The slot of the first acquisition is used again, held, by the second. */
    hold_worker(&r);
    CHECK(savectl_reload(a.s) == SAVECTL_OK);
    CHECK(slot_in_use(&r, first.m[0].slot_)); /* the same slot, a later epoch */
    for (int i = 0; i < first.n; i++) CHECK(!savectl_receive(a.s, &first.m[i]));
    work_msg alien = {.kind = 1, .slot_ = 63, .epoch_ = 12345};
    CHECK(!savectl_receive(a.s, &alien));
    pump(&r);
    CHECK(phase(&a) == SAVECTL_RELOADING);
    savectl_reload_result none;
    CHECK(savectl_take_reload(a.s, 77, &none) == SAVECTL_BUSY);
    release_worker(&r);
    while (rig_jobs(&r)) (void)work_mailbox_drain(r.pool, keep_mail, &second);
    (void)work_mailbox_drain(r.pool, keep_mail, &second);
    savectl_close_begin(a.s); /* the message is late: the controller went on */
    pump(&r);
    CHECK(savectl_destroy(a.s) == SAVECTL_OK);
    file_target t;
    observe(a.path, &t);
    savectl_options o = buf_options(&a, NULL, &t);
    CHECK(savectl_create(&a.s, &o) == SAVECTL_OK);
    for (int i = 0; i < second.n; i++) CHECK(!savectl_receive(a.s, &second.m[i]));
    buf_close(&r, 0);
    rig_stop(&r);
}

/* The worker is done before the tick that submitted to it goes on. */
static inline void s_fast_worker(void)
{
    TEST("fast worker");
    buf_open(&r, 0, &a, "fast.txt", "disk", false);
    type(&a, "x ");
    submit_waits = true;
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    type(&a, "y ");
    foreign_at(FILE_STEP_RENAMED, a.path, "foreign");
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_CONFLICT_CANCEL && savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CHANGED && savectl_keep(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CLEAN);
    submit_waits = false;
    buf_close(&r, 0);
    rig_stop(&r);
}

/* ---- two at once -------------------------------------------------------------------------------- */
static inline void s_two_controllers(void)
{
    TEST("two controllers");
    buf p;
    buf_open(&r, 0, &a, "one.txt", "1", false);
    buf_open(&r, 1, &p, "two.txt", "2", true);
    for (int round = 0; round < 3; round++) {
        type(&a, "a");
        type(&p, "p");
        hold_worker(&r);
        CHECK(save(&a) == SAVECTL_OK && save(&p) == SAVECTL_OK);
        CHECK(model(&a).request_id != model(&p).request_id);
        if (round == 1) foreign_at(FILE_STEP_RENAMED, a.path, "foreign");
        release_worker(&r);
        pump(&r);
        expect(&p, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        if (round == 1) {
            expect(&a, SAVECTL_CONFLICT_CANCEL, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
            CHECK(savectl_keep(a.s) == SAVECTL_OK);
            pump(&r);
        } else {
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        }
    }
    CHECK(holds(a.path, "aaa1") && holds(p.path, "ppp2"));
    expect_written(&r, 6, 5, 5, 1);
    buf_close(&r, 0);
    buf_close(&r, 1);
    rig_stop(&r);
}

/* ---- a restart ------------------------------------------------------------------------------------- */
/* What journal_recover will hand back: an open PREPARED with its cutoff. The
 * test makes both through the same signed calls, and leaves the disk as a kill
 * before, or just after, the rename would. */
typedef struct restart {
    journal_cutoff *cutoff;
    journal_save save;
    file_target dest;
    journal_target intended;
} restart;
static inline journal_wire_identity wire(const file_expectation *e)
{
    const os_stat *t = &e->stat;
    if (e->presence == FILE_ABSENT) return (journal_wire_identity){0};
    return (journal_wire_identity){t->id.volume, t->id.index[0], t->id.index[1], t->size,
                                   t->mtime_ns, t->ctime_ns};
}
static inline void crash(rig_t *r, buf *b, restart *k, const char *prior, bool renamed)
{
    memset(b, 0, sizeof *b);
    memset(k, 0, sizeof *k);
    b->r = r;
    b->id = b->next_id = 7;
    CHECK(journal_new_owner(r->log, &b->owner) == JOURNAL_OK);
    CHECK(piece_open_copy(r->reserve, (const uint8_t *)"new text", 8, &b->tree) == PIECE_OK);
    CHECK(snprintf(b->path, sizeof b->path, "%s/crash.txt", r->dir) > 0);
    if (prior != NULL) replace_file(b->path, prior);
    observe(b->path, &k->dest);

    journal_capture_info info;
    CHECK(journal_capture(r->log, b->owner, 0, strlen(b->path), &info, &k->cutoff) == JOURNAL_OK);
    piece_snapshot *text;
    CHECK(piece_snapshot_take(b->tree, &text) == PIECE_OK);
    file_temp t = {.fd = OS_FILE_INIT, .dir = OS_DIR_INIT};
    os_err oe = OS_OK;
    CHECK(file_temp_prepare(&t, b->path, text, &k->dest.expectation, 0, &oe) == FILE_OK);
    piece_snapshot_release(text);
    k->save = (journal_save){.phase = JOURNAL_SAVE_PREPARED, .token = info.token};
    k->save.prepared = (struct journal_save_prepared){
        .new_key = info.new_key, .snapshot_sequence = info.position.sequence,
        .saved_content_id = 7, .expected_presence = prior != NULL ? JOURNAL_PRESENT : JOURNAL_ABSENT,
        .expected = wire(&k->dest.expectation),
        .witness = {t.witness.volume, t.witness.index_low, t.witness.index_high, t.witness.size,
                    t.witness.content_crc32c},
        .path = (const uint8_t *)k->dest.path, .path_len = strlen(k->dest.path)};
    static uint8_t bytes[136 + JOURNAL_PATH_MAX_BYTES];
    size_t len = 0;
    CHECK(journal_save_encode(bytes, sizeof bytes, &len, &k->save) == JOURNAL_CODEC_OK);
    journal_request *q, *sync;
    CHECK(journal_append(r->log, &(journal_record){JOURNAL_REC_SAVE, b->owner, bytes, len}, &q) ==
          JOURNAL_OK);
    CHECK(journal_sync(r->log, k->cutoff, journal_request_result(q).position, &sync) == JOURNAL_OK);
    pump(r);
    CHECK(journal_request_result(sync).publication == JOURNAL_DURABLE);
    journal_request_release(sync);
    journal_request_release(q);
    file_save_outcome out;
    if (renamed) CHECK(file_temp_publish(&t, &out) == FILE_OK);
    file_temp_discard(&t);
    k->intended = (journal_target){.binding = JOURNAL_TARGET_BOUND,
                                   .presence = k->save.prepared.expected_presence,
                                   .expected = k->save.prepared.expected,
                                   .path = k->save.prepared.path,
                                   .path_len = k->save.prepared.path_len};
}
static inline void restart_with(rig_t *r, buf *b, restart *k)
{
    file_target now;
    observe(b->path, &now);
    savectl_options o = buf_options(b, NULL, &now);
    o.saved_id = 5;
    savectl_recovery rec = {&k->intended, k->cutoff != NULL ? &k->save : NULL, k->cutoff};
    o.recovery = &rec;
    CHECK(savectl_create(&b->s, &o) == SAVECTL_OK);
    b->admissions = k->cutoff != NULL;
    r->bufs[0] = b;
}
static inline void s_restarts(void)
{
    restart k;
    TEST("restart, prior file");
    crash(&r, &a, &k, "old text", false);
    unsigned renamed = atomic_load(&renames);
    a.fence_answer = SAVECTL_BUSY; /* the reservation comes first */
    restart_with(&r, &a, &k);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN && savectl_resolve(a.s) == SAVECTL_BUSY);
    CHECK(save(&a) == SAVECTL_BUSY && a.token == k.save.token);
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN && savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && model(&a).outcome == SAVECTL_CANCELLED &&
          model(&a).saved_id == 5 && a.last.result == SAVECTL_PRIOR);
    CHECK(holds(a.path, "old text") && atomic_load(&renames) == renamed);
    expect_written(&r, 1, 0, 0, 1);
    CHECK(save(&a) == SAVECTL_OK); /* and saving works again */
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    buf_close(&r, 0);
    rig_stop(&r);

    AGAIN("restart, installed file");
    crash(&r, &a, &k, "old text", true);
    renamed = atomic_load(&renames);
    atomic_store(&fault_dir_sync, 1); /* the barrier is owed, and can fail again */
    restart_with(&r, &a, &k);
    pump(&r);
    expect(&a, SAVECTL_DIRSYNC_RETRY, SAVECTL_SAVE_FAILED, SAVECTL_FILE_IO, true);
    CHECK(model(&a).request_id == k.save.token && savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(a.last.result == SAVECTL_INSTALLED && a.last.installed.key == k.save.prepared.new_key);
    CHECK(holds(a.path, "new text") && atomic_load(&renames) == renamed); /* no second rename */
    expect_written(&r, 1, 1, 1, 0);
    buf_close(&r, 0);
    rig_stop(&r);

    AGAIN("restart, foreign file");
    crash(&r, &a, &k, "old text", true);
    replace_file(a.path, "foreign");
    restart_with(&r, &a, &k);
    pump(&r);
    expect(&a, SAVECTL_RECOVERY_PENDING_CHANGED, SAVECTL_SAVE_FAILED, SAVECTL_CHANGED, true);
    CHECK(wrote(&r).checkpoints == 1 && savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, true);
    CHECK(a.last.result == SAVECTL_FOREIGN && holds(a.path, "foreign"));
    buf_close(&r, 0);
    rig_stop(&r);

    AGAIN("restart, no answer from the disk");
    crash(&r, &a, &k, "old text", false);
    restart_with(&r, &a, &k);
    atomic_store(&fault_stat_path, 1);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN &&
          model(&a).failure.error == SAVECTL_FILE_IO && a.releases == 0);
    for (int i = 0; i < 2; i++) { /* look again, then cancel */
        CHECK(savectl_resolve(a.s) == SAVECTL_OK);
        pump(&r);
    }
    CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && a.last.result == SAVECTL_PRIOR);
    buf_close(&r, 0);
    rig_stop(&r);

    /* A38 (c) after a restart: only the displaced file, still in its place,
     * proves that nothing was renamed. */
    for (int i = 0; i < 3; i++) {
        AGAIN(i == 0 ? "restart, discard, prior file seen"
              : i == 1 ? "restart, discard, foreign file" : "restart, discard, nothing was there");
        crash(&r, &a, &k, i == 2 ? NULL : "old text", i == 1);
        if (i == 1) replace_file(a.path, "foreign");
        a.checkpoint_answer = SAVECTL_SOURCE;
        restart_with(&r, &a, &k);
        pump(&r);
        if (i != 1) {
            CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN);
            replace_file(a.path, "foreign");
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
        }
        CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CHANGED && a.releases == 0);
        savectl_discard(a.s);
        CHECK(buf_settle(&r, &a) == (i == 0) && a.releases == (i == 0));
        CHECK(wrote(&r).cancelled == (i == 0) && holds(a.path, "foreign"));
        a.checkpoint_answer = SAVECTL_OK;
        buf_close(&r, 0);
        rig_stop(&r);
    }

    /* No open token, but the file is not the one the journal names. */
    AGAIN("restart, changed while away");
    buf_open(&r, 0, &a, "away.txt", NULL, false);
    buf_close(&r, 0);
    buf_open(&r, 0, &a, "away.txt", "old text", false);
    file_target was;
    observe(a.path, &was);
    buf_close(&r, 0);
    replace_file(a.path, "foreign");
    memset(&k, 0, sizeof k);
    k.intended = (journal_target){.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT,
                                  .expected = wire(&was.expectation),
                                  .path = (const uint8_t *)was.path, .path_len = strlen(was.path)};
    a.id = 7;
    CHECK(piece_open_copy(r.reserve, (const uint8_t *)"draft", 5, &a.tree) == PIECE_OK);
    a.file = NULL;
    a.releases = a.admissions = 0;
    restart_with(&r, &a, &k);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
    CHECK(model(&a).saved_id == 0 && wrote(&r).checkpoints == 1);
    /* The intended target survives: that is what the prompt is about. */
    CHECK(savectl_target_identity(a.s)->stat.id.index[0] == was.expectation.stat.id.index[0]);
    buf_close(&r, 0);
    rig_stop(&r);
}

static inline void run_scenarios(void)
{
    s_t1_ordinary_save();
    s_t2_save_as_over_a_peer();
    s_t3_unavailable_owner();
    s_t4_undo_while_the_temp_is_written();
    s_t5_at_renamed();
    s_t5_in_directory_retry();
    s_t5_possible_finished();
    s_idle_detection();
    s_t5_complete_finished();
    s_possible_finished_saves();
    s_dirsync_retry();
    s_finish_retry();
    s_torn_records();
    s_changed_before_the_rename();
    s_custody_source();
    s_discard();
    s_discard_after_finished();
    s_save_as_source();
    s_mapped_lease();
    s_bad_paths();
    s_checks();
    s_looks();
    s_hints_while_unseen();
    s_deleted_behind_a_look();
    s_looks_counted();
    s_save_as_unseen();
    s_messages();
    s_save_as();
    s_keep();
    s_keep_looks();
    s_deleted();
    s_rotated();
    s_reload();
    s_close_each_phase();
    s_custody_handovers();
    s_fast_worker();
    s_two_controllers();
    s_restarts();
    s_states();
}
#endif
