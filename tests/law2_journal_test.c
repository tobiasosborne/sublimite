/* Law 2 for the journal writer (v2-0fv.28): with the release guard live, a
 * keystroke, a command group, a checkpoint's UI half, a capture and a barrier
 * allocate nothing, whatever the size of the text. */
#include "journal_fixture.h"

int main(void)
{
    static uint8_t text[3 * 65536 + 5]; /* (P) four batches of a checkpoint */
    memset(text, 't', sizeof text);
    rig r;
    rig_open(&r, fixture_pool(), 0);
    uint64_t a = rig_owner(&r);
    piece_reserve *reserve;
    piece_tree *t;
    piece_snapshot *s;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    REQUIRE(piece_open_copy(reserve, text, sizeof text, &t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(t, &s) == PIECE_OK);

    REQUIRE(base_malloc_guard_active());
    base_malloc_guard_begin();
    uint64_t b = rig_owner(&r); /* the first touch of an owner's storage counts */
    for (uint64_t i = 0; i < 100; i++) type_key(&r, i % 2 ? a : b, i / 2, 'k');
    journal_command *c = NULL;
    REQUIRE(group_begin(&r, a, 50, &c) == JOURNAL_OK);
    for (uint64_t i = 0; i < 50; i++) REQUIRE(member_insert(c, i, 'g') == JOURNAL_OK);
    journal_request_release(journal_command_final(c));
    REQUIRE(group_begin(&r, a, 2, &c) == JOURNAL_OK);
    journal_command_abort(c);
    journal_request *q = NULL;
    REQUIRE(journal_checkpoint_request(r.j, a, s, (journal_checkpoint_goal){.current_id = 1}, NULL,
                                       NULL, NULL, &q) == JOURNAL_OK);
    REQUIRE(rig_finish(&r, q).status == JOURNAL_OK);
    journal_capture_info info;
    journal_cutoff *cut;
    REQUIRE(journal_capture(r.j, a, 0, 2, &info, &cut) == JOURNAL_OK);
    REQUIRE(journal_sync(r.j, NULL, info.position, &q) == JOURNAL_OK);
    REQUIRE(rig_finish(&r, q).publication == JOURNAL_DURABLE);
    journal_cutoff_release(cut);
    size_t other;
    size_t count = base_malloc_guard_end(&other);
    REQUIRE(base_malloc_guard_active() && count == 0);

    piece_snapshot_release(s);
    piece_close(t);
    rig_close(&r);
    printf("law2_journal: guard active, 0 allocations here, %zu on other threads\n", other);
    return 0;
}
