/* savectl on the flat journal double: the scenarios it shares with
 * savectl_writer_test, and the journal's answers that only a double can give
 * on demand. */
#include "support/savectl_scenarios.h"

/* A record that the session proves absent can be written again, and an absent
 * PREPARED leaves no token at all. */
static void t_absent_records(void)
{
    TEST("PREPARED absent");
    buf_open(&r, 0, &a, "abs.txt", "disk", false);
    type(&a, "x ");
    sj_tear(r.log, SJ_PREPARED, false);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN && savectl_resolve(a.s) == SAVECTL_OK);
    bk_reconcile(r.log);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
    CHECK(sj_look(r.log).cancelled == 0 && a.last.result == SAVECTL_PRIOR && holds(a.path, "disk"));

    static const sj_record finish[] = {SJ_DECLARED, SJ_FINISHED};
    for (int i = 0; i < 2; i++) {
        type(&a, "y ");
        sj_info before = sj_look(r.log);
        sj_tear(r.log, finish[i], false);
        CHECK(save(&a) == SAVECTL_OK);
        pump(&r);
        expect(&a, SAVECTL_FINISHING, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
        bk_reconcile(r.log);
        pump(&r);
        expect(&a, SAVECTL_FINISHING, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
        CHECK(savectl_resolve(a.s) == SAVECTL_OK);
        pump(&r);
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        /* Only the absent one was written twice. */
        CHECK(sj_look(r.log).declared == before.declared + 1u + (i == 0) &&
              sj_look(r.log).finished == before.finished + 1u + (i == 1));
    }
    /* FINISHED absent and the name taken: the token is open and is cancelled. */
    type(&a, "z ");
    unsigned cancelled = sj_look(r.log).cancelled;
    sj_tear(r.log, SJ_FINISHED, false);
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    replace_file(a.path, "foreign");
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_CONFLICT_CANCEL);
    bk_reconcile(r.log);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_CONFLICT_CANCEL && savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, true);
    CHECK(sj_look(r.log).cancelled == cancelled + 1);
    buf_close(&r, 0);
    rig_stop(&r);
}

/* Barriers that do not cover the record in its image authorize nothing. The
 * order: PREPARED's barrier, then FINISHED's. */
static void t_barriers(void)
{
    static const sj_end ends[] = {SJ_LOST, SJ_OLD_EPOCH, SJ_SHORT};
    static char what[64];
    for (int i = 0; i < 3; i++)
        for (unsigned skip = 0; skip < 2; skip++) {
            (void)snprintf(what, sizeof what, "barrier end %d after %u", i, skip);
            TEST(what);
            buf_open(&r, 0, &a, "bar.txt", "disk", false);
            type(&a, "x ");
            unsigned renamed = atomic_load(&renames);
            sj_next_barrier(r.log, skip, ends[i]);
            CHECK(save(&a) == SAVECTL_OK);
            pump(&r);
            expect(&a, skip ? SAVECTL_FINISHING : SAVECTL_RECOVERY_PENDING_CLEAN,
                   SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
            CHECK(atomic_load(&renames) == renamed + skip && a.releases == 0);
            CHECK(model(&a).saved_id == 1);
            if (i == 0) { /* nothing goes on before the session's recovery */
                CHECK(savectl_resolve(a.s) == SAVECTL_OK);
                pump(&r);
                CHECK(a.releases == 0 && phase(&a) == (skip ? SAVECTL_FINISHING
                                                            : SAVECTL_RECOVERY_PENDING_CLEAN));
                sj_recover(r.log);
                pump(&r);
            }
            if (model(&a).outcome == SAVECTL_SAVE_FAILED && savectl_resolve(a.s) == SAVECTL_OK) pump(&r);
            if (skip) expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
            else CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && model(&a).outcome == SAVECTL_CANCELLED);
            CHECK(sj_look(r.log).finished == skip && sj_look(r.log).cancelled == !skip);
            buf_close(&r, 0);
            rig_stop(&r);
        }
    /* A failed barrier of CANCELLED is retried without a second terminal. */
    TEST("cancel barrier lost");
    reach(&r, &a, SAVECTL_RECOVERY_PENDING_CLEAN);
    sj_next_barrier(r.log, 0, SJ_LOST);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN && a.releases == 0);
    sj_recover(r.log);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && sj_look(r.log).cancelled == 1);
    /* A protection whose barrier is lost starts over by itself. */
    replace_file(a.path, "foreign");
    sj_next_barrier(r.log, 0, SJ_LOST);
    savectl_file_event(a.s);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CHANGED && model(&a).failure.error == SAVECTL_CHANGED);
    savectl_close_begin(a.s);
    pump(&r);
    CHECK(savectl_destroy(a.s) == SAVECTL_BUSY);
    sj_recover(r.log);
    pump(&r);
    CHECK(sj_look(r.log).checkpoints == 2);
    buf_close(&r, 0);
    rig_stop(&r);
}

/* Every size of a nearly full image (A37). A save is refused, fails with the
 * disk untouched, or finishes; whatever happens, its token always ends. */
static void t_full_image(void)
{
    static char what[64];
    unsigned refused = 0, failed = 0, saved = 0;
    for (uint64_t units = 1; units < 16; units++) {
        (void)snprintf(what, sizeof what, "%llu units", (unsigned long long)units);
        rig_test = what;
        rig_t r;
        rig_start_room(&r, units);
        buf a;
        buf_open(&r, 0, &a, "full.txt", "disk", false);
        type(&a, "x ");
        savectl_err e = save(&a);
        if (e == SAVECTL_LIMIT) {
            refused++;
            CHECK(model(&a).outcome == SAVECTL_NO_SAVE && holds(a.path, "disk"));
        } else {
            CHECK(e == SAVECTL_OK);
            pump(&r);
            if (model(&a).outcome == SAVECTL_SAVED) {
                saved++;
                CHECK(holds(a.path, "x disk"));
            } else {
                failed++;
                expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_LIMIT, true);
                CHECK(holds(a.path, "disk") && a.releases == 1);
            }
        }
        buf_close(&r, 0);
        rig_stop(&r);
    }
    CHECK(refused > 0 && failed > 0 && saved > 0);
    /* The image fills up after PREPARED: the terminal is still funded. */
    for (int foreign = 0; foreign < 2; foreign++) {
        TEST(foreign ? "full after PREPARED, cancelled" : "full after PREPARED, saved");
        buf_open(&r, 0, &a, "full.txt", "disk", false);
        type(&a, "x ");
        to_writing(&r, &a);
        sj_set_units(r.log, foreign ? SJ_CHECKPOINT_UNITS : 0);
        if (foreign) replace_file(a.path, "foreign");
        a.fence_answer = SAVECTL_OK;
        pump(&r);
        if (foreign) {
            CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CHANGED);
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
            expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, true);
        } else {
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        }
        buf_close(&r, 0);
        rig_stop(&r);
    }
    /* No room for the checkpoint and a token open: only the session's
     * exceptional recovery frees it. The state waits and says why. */
    TEST("full image, open token");
    buf_open(&r, 0, &a, "full.txt", "disk", false);
    type(&a, "x ");
    to_writing(&r, &a);
    sj_set_units(r.log, 0);
    replace_file(a.path, "foreign");
    a.fence_answer = SAVECTL_OK;
    pump(&r);
    CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CHANGED && savectl_resolve(a.s) == SAVECTL_BUSY);
    CHECK(model(&a).failure.error == SAVECTL_CHANGED && !savectl_runnable(a.s) && a.releases == 0);
    sj_recover(r.log);
    sj_set_units(r.log, 100);
    pump(&r);
    CHECK(savectl_resolve(a.s) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_CANCELLED, SAVECTL_CHANGED, true);
    buf_close(&r, 0);
    rig_stop(&r);
}

/* The other refusals, at each call. WAIT is patience, the rest a failure. */
static void t_refusals(void)
{
    static const journal_err errs[] = {JOURNAL_WAIT, JOURNAL_LIMIT, JOURNAL_NOMEM, JOURNAL_SOURCE,
                                       JOURNAL_IO};
    static const savectl_err says[] = {SAVECTL_BUSY, SAVECTL_LIMIT, SAVECTL_NOMEM, SAVECTL_SOURCE,
                                       SAVECTL_JOURNAL_IO};
    static char what[64];
    for (int i = 0; i < 5; i++) {
        (void)snprintf(what, sizeof what, "refusal %d", i);
        TEST(what);
        buf_open(&r, 0, &a, "ref.txt", "disk", false);
        type(&a, "x ");
        /* capture: nothing is claimed, and the same call works later */
        sj_refuse(r.log, SJ_CAPTURE, errs[i], 1);
        CHECK(save(&a) == says[i] && model(&a).outcome == SAVECTL_NO_SAVE);
        CHECK(sj_look(r.log).cutoffs == 0 && model(&a).failure.origin == SAVECTL_JOURNAL);
        /* PREPARED */
        sj_refuse(r.log, SJ_APPEND, errs[i], 1);
        CHECK(save(&a) == SAVECTL_OK);
        pump(&r);
        if (i == 0) expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        else expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, says[i], true);
        if (i != 0) CHECK(holds(a.path, "disk") && sj_look(r.log).prepared == 0);
        /* the declaration */
        type(&a, "y ");
        to_writing(&r, &a);
        sj_refuse(r.log, SJ_APPEND, errs[i], 1);
        a.fence_answer = SAVECTL_OK;
        pump(&r);
        if (i != 0) {
            expect(&a, SAVECTL_FINISHING, SAVECTL_SAVE_FAILED, says[i], true);
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
        }
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        /* PREPARED's barrier */
        type(&a, "z ");
        sj_refuse(r.log, SJ_SYNC, errs[i], 1);
        CHECK(save(&a) == SAVECTL_OK);
        pump(&r);
        if (i != 0) {
            expect(&a, SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_SAVE_FAILED, says[i], true);
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_CANCELLED, says[i], true);
        }
        buf_close(&r, 0);
        rig_stop(&r);
    }
    /* The session refuses an owner's displacement for good. */
    TEST("fence refused");
    buf_open(&r, 0, &a, "fence.txt", "disk", false);
    type(&a, "x ");
    a.fence_answer = SAVECTL_LIMIT;
    CHECK(save(&a) == SAVECTL_OK);
    pump(&r);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_LIMIT, true);
    CHECK(a.last.result == SAVECTL_PRIOR && sj_look(r.log).prepared == 0);
    buf_close(&r, 0);
    rig_stop(&r);
}

/* Protection checkpoints that end without a COMMIT. */
static void t_checkpoints(void)
{
    static const journal_err ends[] = {JOURNAL_SUPERSEDED, JOURNAL_NOMEM, JOURNAL_IO, JOURNAL_SOURCE};
    static char what[64];
    for (int i = 0; i < 4; i++) {
        (void)snprintf(what, sizeof what, "checkpoint end %d", i);
        TEST(what);
        buf_open(&r, 0, &a, "cp.txt", "disk", false);
        type(&a, "x ");
        replace_file(a.path, "foreign");
        sj_next_checkpoint(r.log, ends[i]);
        savectl_file_event(a.s);
        pump(&r);
        expect(&a, SAVECTL_IDLE_CHANGED, SAVECTL_NO_SAVE, SAVECTL_CHANGED, true);
        if (ends[i] == JOURNAL_SOURCE) { /* asks again only when told to */
            CHECK(sj_look(r.log).checkpoints == 0 && !savectl_runnable(a.s));
            savectl_file_event(a.s);
            pump(&r);
        }
        CHECK(sj_look(r.log).checkpoints == 1);
        /* It names the binding that was lost, and no saved id. */
        sj_info look = sj_look(r.log);
        CHECK(look.target_binding == JOURNAL_TARGET_BOUND && look.checkpoint_saved == 0 &&
              look.target_expected.index_low ==
                  savectl_target_identity(a.s)->stat.id.index[0] &&
              strcmp(look.target_path, a.path) == 0);
        /* Keep names what is there now. */
        CHECK(savectl_keep(a.s) == SAVECTL_OK);
        pump(&r);
        file_target now;
        observe(a.path, &now);
        look = sj_look(r.log);
        CHECK(look.target_expected.index_low == now.expectation.stat.id.index[0]);
        CHECK(phase(&a) == SAVECTL_IDLE_CLEAN);
        buf_close(&r, 0);
        rig_stop(&r);
    }
}

/* No message carries a save's custody: with the mailbox full and never read, a
 * save still ends. A reload's delivery waits in file until there is room. */
static void fill_mailbox(work_ctx *w)
{
    work_msg m = {.kind = 4242};
    while (work_publish(w, &m)) {}
}
static void turns_without_mail(rig_t *r, buf *b, savectl_phase until)
{
    uint64_t deadline = os_now_ns() + UINT64_C(20000000000);
    while (phase(b) != until || rig_jobs(r)) {
        CHECK(os_now_ns() < deadline);
        journal_service(r->log);
        savectl_tick(b->s);
        os_sleep_ns(20000);
    }
}
static void t_full_mailbox(void)
{
    TEST("full mailbox");
    buf_open(&r, 0, &a, "mail.txt", "disk", false);
    type(&a, "x ");
    CHECK(__real_work_submit(r.pool, (work_job){.fn = fill_mailbox, .cls = WORK_BULK}).epoch != 0);
    CHECK(save(&a) == SAVECTL_OK);
    turns_without_mail(&r, &a, SAVECTL_IDLE_CLEAN);
    expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
    CHECK(holds(a.path, "x disk") && a.releases == 1);
    CHECK(savectl_reload(a.s) == SAVECTL_OK);
    for (int i = 0; i < 50; i++) {
        savectl_tick(a.s);
        os_sleep_ns(20000);
    }
    CHECK(phase(&a) == SAVECTL_RELOADING); /* and closing now loses nothing */
    savectl_close_begin(a.s);
    pump(&r);
    CHECK(phase(&a) == SAVECTL_IDLE_CLEAN);
    buf_close(&r, 0);
    rig_stop(&r);
}

/* No controller while the journal is still being read back. */
static void t_create_waits(void)
{
    TEST("create while recovering");
    buf_open(&r, 0, &a, "wait.txt", "disk", false);
    buf_close(&r, 0);
    file_target t;
    observe(a.path, &t);
    savectl_options o = buf_options(&a, NULL, &t);
    savectl *none = NULL;
    sj_recovering(r.log, true);
    CHECK(savectl_create(&none, &o) == SAVECTL_BUSY && none == NULL);
    sj_recovering(r.log, false);
    CHECK(savectl_create(&none, &o) == SAVECTL_OK);
    savectl_close_begin(none);
    CHECK(savectl_destroy(none) == SAVECTL_OK);
    rig_stop(&r);
}

int main(void)
{
    run_scenarios();
    t_absent_records();
    t_barriers();
    t_full_image();
    t_refusals();
    t_checkpoints();
    t_full_mailbox();
    t_create_waits();
    printf("savectl_test: ok\n");
    return 0;
}
