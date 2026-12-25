/* savectl on the landed journal writer: the scenarios of savectl_test with the
 * same expectations, and what only a real image can show. */
#define SAVECTL_REAL_WRITER
#include "support/savectl_scenarios.h"

#include <sys/wait.h>

/* What the writer cannot do yet. savectl_test has the double do it, except the
 * restart through journal_recover and the cuts, which are the named beads'. */
static const char *const skipped[] = {
    "v2-0fv.29 (2b-2): a restart through journal_recover; the restarts here make the open token by hand",
    "v2-0fv.29 (2b-2): savectl_create while the journal is RECOVERING",
    "v2-0fv.30 (2b-3): exceptional recovery after a lost writeback, or of a full image with an open token",
    "v2-0fv.30 (2b-3): a barrier that ends in an older image epoch",
    "v2-0fv.30 (2b-3): a torn record that reconciles as absent; this writer completes it",
    "v2-0fv.31 (EDIT-INTEGRATION): kill and power cuts of the image beside a save",
};

/* An image that has room for all, some or none of a save: one that is saved, and
 * one cancelled after PREPARED. Refused, failed or finished, its token ends. */
static void t_full_image(void)
{
    static char what[64];
    unsigned refused = 0, failed = 0, saved = 0, cancelled = 0;
    /* (P) A capture claims three seals of at most a page and a header each, and
     * the save writes at most three pages of records and seals beside them.
     * (E) Sixteen steps a page find every refusal's place; the counts below
     * check that the range reaches from refusal to success. */
    for (uint64_t room = 2 * JOURNAL_PAGE_BYTES; room <= 8 * JOURNAL_PAGE_BYTES;
         room += JOURNAL_PAGE_BYTES / 16)
        for (int cancel = 0; cancel < 2; cancel++) {
            (void)snprintf(what, sizeof what, "room %llu cancel %d", (unsigned long long)room, cancel);
            rig_test = what;
            rig_t r;
            rig_start_room(&r, room);
            buf a;
            buf_open(&r, 0, &a, "full.txt", "disk", false);
            type(&a, "x ");
            if (cancel) {
                a.fence_after = 1;
                a.fence_answer = SAVECTL_LIMIT;
            }
            savectl_err e = save(&a);
            CHECK(e == SAVECTL_OK || e == SAVECTL_LIMIT);
            pump(&r);
            if (phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN) {
                CHECK(savectl_resolve(a.s) == SAVECTL_OK);
                pump(&r);
            }
            if (e == SAVECTL_LIMIT) refused++;
            else if (model(&a).outcome == SAVECTL_SAVED) saved++;
            else if (model(&a).outcome == SAVECTL_CANCELLED) cancelled++;
            else {
                expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_LIMIT, true);
                failed++;
            }
            CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && a.releases == a.admissions);
            CHECK(holds(a.path, model(&a).outcome == SAVECTL_SAVED ? "x disk" : "disk"));
            buf_close(&r, 0);
            rig_stop(&r);
        }
    printf("  room: %u refused, %u failed, %u saved, %u cancelled\n", refused, failed, saved, cancelled);
    CHECK(refused > 0 && failed > 0 && saved > 0 && cancelled > 0);
}

/* A lost writeback ends this writer until 2b-3, so each case has a process. */
static void t_lost_writeback(void)
{
    for (unsigned skip = 0; skip < 2; skip++) {
        fflush(NULL);
        pid_t child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            TEST(skip ? "FINISHED's barrier lost" : "PREPARED's barrier lost");
            buf_open(&r, 0, &a, "lost.txt", "disk", false);
            type(&a, "x ");
            bk_lose_barrier(r.log, skip);
            CHECK(save(&a) == SAVECTL_OK);
            pump(&r);
            savectl_phase stays = skip ? SAVECTL_FINISHING : SAVECTL_RECOVERY_PENDING_CLEAN;
            expect(&a, stays, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
            CHECK(journal_state(r.log) == JOURNAL_WRITEBACK_LOST);
            CHECK(holds(a.path, skip ? "x disk" : "disk") && model(&a).saved_id == 1);
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            savectl_close_begin(a.s);
            pump(&r);
            CHECK(phase(&a) == stays && a.releases == 0 && savectl_destroy(a.s) == SAVECTL_BUSY);
            fflush(NULL);
            _exit(0);
        }
        int status = -1;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

int main(void)
{
    t_lost_writeback();
    run_scenarios();
    t_full_image();
    for (size_t i = 0; i < sizeof skipped / sizeof *skipped; i++) printf("  SKIPPED %s\n", skipped[i]);
    printf("savectl_writer_test: ok, %zu skipped\n", sizeof skipped / sizeof *skipped);
    return 0;
}
