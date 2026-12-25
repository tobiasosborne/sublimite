#include "assert_death.h"
#include "support/edit_fixture.h"
#include "piece/piece_test.h"
#include "edit/edit_test.h"

#include <limits.h>
#include <string.h>

/* (P) Four journal pages hold the fixed small transaction fixtures and
 * every independently injectable prefix. The mapped streaming fixture
 * sizes its own image by bytes and records. */
static journal *small_journal(void)
{
    size_t bytes = 4 * JOURNAL_PAGE_BYTES;
    return ej_create(bytes, bytes / JOURNAL_HEADER_BYTES);
}

static edit_boundary boundary(edit_buffer *b, edit_phase phase)
{
    edit_boundary out;
    ECHECK(edit_read(b, &out) == phase);
    return out;
}

static void unchanged(edit_buffer *b, edit_boundary old, edit_phase phase)
{
    edit_boundary now = boundary(b, phase);
    ECHECK(now.snapshot == old.snapshot && now.content_id == old.content_id &&
           now.revision == old.revision);
    ECHECK(now.selection.active.cursor == old.selection.active.cursor &&
           now.selection.active.anchor == old.selection.active.anchor &&
           now.selection.mark_kind == old.selection.mark_kind &&
           now.selection.mark.cursor == old.selection.mark.cursor &&
           now.selection.mark.anchor == old.selection.mark.anchor);
    edit_change change = {.revision = UINT64_MAX};
    ECHECK(!edit_take_change(b, &change) && change.revision == UINT64_MAX);
}

static void quiescent(journal *j)
{
    edit_journal_info info = ej_info(j);
    ECHECK(info.open == 0 && info.requests == 0 && info.reserved_bytes == 0);
}

static void journal_text(journal *j, const uint8_t *seed, size_t seed_len,
                          const uint8_t *expected, size_t len)
{
    /* Include space for the starting text and intermediate test splices. */
    size_t cap = seed_len + len + JOURNAL_PAGE_BYTES;
    uint8_t *out = malloc(cap);
    ECHECK(out);
    ECHECK(ej_read(j, EDIT_TEST_OWNER, seed, seed_len, out, cap) == len);
    ECHECK(!len || memcmp(out, expected, len) == 0);
    free(out);
}

static const uint8_t seed[] = "ab";
static const uint8_t key[] = "XY";
static const edit_splice compound[] = {{0, 1, key, 1}, {2, 0, key + 1, 1}};

static edit_result apply_compound(edit_buffer *b)
{
    return ef_finish(b, edit_apply_plan(b, compound, sizeof compound / sizeof *compound,
                                        (edit_selection){3, 3}));
}

static void retry_compound(edit_fixture *f)
{
    ECHECK(apply_compound(f->edit) == EDIT_OK);
    edit_change change = ef_submit(f->edit);
    ECHECK(change.off == 0 && change.old_len == 2 && change.new_len == 3);
    ef_text(f->edit, (const uint8_t *)"XbY", 3);
    journal_text(f->j, seed, 2, (const uint8_t *)"XbY", 3);
    quiescent(f->j);
}

static void t_refusals(void)
{
    for (edit_journal_claim claim = EJ_COMMAND; claim < EJ_CLAIMS; claim++) {
        edit_fixture f;
        ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
        edit_boundary old = boundary(f.edit, EDIT_IDLE);
        ej_refuse_begin(f.j, claim, claim == EJ_SEQUENCES ? JOURNAL_LIMIT : JOURNAL_NOMEM);
        ECHECK(apply_compound(f.edit) == (claim == EJ_SEQUENCES ? EDIT_LIMIT : EDIT_NOMEM));
        unchanged(f.edit, old, EDIT_IDLE);
        ECHECK(piece_add_length(f.tree) == 0 && ej_info(f.j).frames == 0);
        quiescent(f.j);
        retry_compound(&f);
        ef_close(&f);
    }
    edit_fixture blocked;
    ef_open(&blocked, seed, 2, undo_default_cap_bytes(), small_journal());
    edit_boundary blocked_boundary = boundary(blocked.edit, EDIT_IDLE);
    ej_health(blocked.j, JOURNAL_RECOVERING);
    ECHECK(apply_compound(blocked.edit) == EDIT_WAIT);
    unchanged(blocked.edit, blocked_boundary, EDIT_IDLE);
    ej_health(blocked.j, JOURNAL_NAME_UNCERTAIN);
    ECHECK(apply_compound(blocked.edit) == EDIT_SUSPENDED);
    unchanged(blocked.edit, blocked_boundary, EDIT_IDLE);
    ej_health(blocked.j, JOURNAL_HEALTHY);
    retry_compound(&blocked);
    ef_close(&blocked);

    /* Each nonempty splice contributes one member per deletion and insert
     * in this fixture. Refuse each member, including after prior progress. */
    for (size_t n = 0; n < sizeof compound / sizeof *compound + 1; n++) {
        edit_fixture f;
        ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
        edit_boundary old = boundary(f.edit, EDIT_IDLE);
        edit_result r = edit_apply_plan(f.edit, compound, sizeof compound / sizeof *compound,
                                        (edit_selection){3, 3});
        for (size_t i = 0; i < n; i++) {
            ECHECK(r == EDIT_MORE);
            r = edit_continue(f.edit, OS_DEADLINE_NEVER);
        }
        ECHECK(r == EDIT_MORE && ej_info(f.j).frames == n + 1);
        ej_refuse_member(f.j, JOURNAL_NOMEM);
        ECHECK(ef_finish(f.edit, r) == EDIT_NOMEM);
        unchanged(f.edit, old, EDIT_IDLE);
        ECHECK(piece_add_length(f.tree) == 0 && ej_info(f.j).committed == 0);
        journal_text(f.j, seed, 2, seed, 2);
        quiescent(f.j);
        retry_compound(&f);
        ef_close(&f);
    }
}

static size_t base_calls, refuse_call, base_live;
void __real_os_vm_release(void *p, size_t len);
void __wrap_os_vm_release(void *p, size_t len)
{
    base_live--;
    __real_os_vm_release(p, len);
}
os_err __real_os_vm_reserve(void **out, size_t len);
os_err __wrap_os_vm_reserve(void **out, size_t len);
os_err __wrap_os_vm_reserve(void **out, size_t len)
{
    if (refuse_call && ++base_calls == refuse_call) return OS_E_NOMEM;
    os_err e = __real_os_vm_reserve(out, len);
    if (e == OS_OK) base_live++;
    return e;
}

static void t_base(void)
{
    /* Walk the exact cold request sequence, including descriptor, history
     * and piece/ADD funding, of the compound command and of its undo. Each
     * cold attempt starts with the same owners. The first index beyond that
     * sequence must complete. */
    for (size_t undo = 0; undo <= 1; undo++) {
        for (size_t fail = 1;; fail++) {
            edit_fixture f;
            ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
            if (undo) retry_compound(&f);
            edit_boundary old = boundary(f.edit, EDIT_IDLE);
            uint64_t add = piece_add_length(f.tree);
            size_t frames = ej_info(f.j).frames;
            base_calls = 0;
            refuse_call = fail;
            edit_result r = undo ? ef_finish(f.edit, edit_replay(f.edit, UNDO_REPLAY_UNDO, 0)) :
                                   apply_compound(f.edit);
            refuse_call = 0;
            bool done = r == EDIT_OK;
            if (!done) {
                ECHECK(r == EDIT_NOMEM && base_calls >= fail);
                unchanged(f.edit, old, EDIT_IDLE);
                ECHECK(piece_add_length(f.tree) == add && ej_info(f.j).frames == frames);
                quiescent(f.j);
                if (undo) ECHECK(ef_finish(f.edit, edit_replay(f.edit, UNDO_REPLAY_UNDO, 0)) == EDIT_OK);
                else ECHECK(apply_compound(f.edit) == EDIT_OK);
            }
            ef_submit(f.edit);
            ef_text(f.edit, undo ? seed : (const uint8_t *)"XbY", undo ? 2 : 3);
            ef_close(&f);
            if (!done) continue;
            ECHECK(fail > 1 && base_calls < fail);
            printf("edit_test: %zu cold base refusals (%s)\n", fail - 1, undo ? "undo" : "forward");
            break;
        }
    }
}

typedef edit_map map_owner;

static bool valid(void *ctx, const piece_backing *b)
{
    map_owner *m = ctx;
    ECHECK(b->ctx == ctx && m->owners == 1);
    return ej_info(m->j).frames < m->refuse_after_frames;
}

static void open_mapped(edit_fixture *f, map_owner *m, const uint8_t *bytes, size_t len,
                        uint64_t generation, journal *j)
{
    em_open(f, m, bytes, len, generation, j, valid);
}

static void close_mapped(edit_fixture *f, map_owner *m)
{
    ef_close(f);
    em_close(m);
}

static bool refuse_snapshot;
piece_err __real_piece_snapshot_take(piece_tree *tree, piece_snapshot **out);
piece_err __wrap_piece_snapshot_take(piece_tree *tree, piece_snapshot **out)
{
    if (refuse_snapshot) {
        refuse_snapshot = false;
        *out = NULL;
        return PIECE_ERR_NOMEM;
    }
    return __real_piece_snapshot_take(tree, out);
}

static void t_conflict(void)
{
    edit_fixture f;
    map_owner m;
    open_mapped(&f, &m, seed, 2, 0, small_journal());
    edit_boundary old = boundary(f.edit, EDIT_IDLE);
    /* BEGIN, DELETE and two INSERTs must all be accepted before refusal.
     * A release-before-abort mistake is an always-on piece assertion. */
    m.refuse_after_frames = 1 + sizeof compound / sizeof *compound + 1;
    ECHECK(apply_compound(f.edit) == EDIT_CONFLICT);
    unchanged(f.edit, old, EDIT_IDLE);
    edit_journal_info info = ej_info(f.j);
    ECHECK(info.frames == m.refuse_after_frames && info.aborts == 1 && info.finals == 0);
    ECHECK(piece_add_length(f.tree) == 0);
    journal_text(f.j, seed, 2, seed, 2);
    quiescent(f.j);
    m.refuse_after_frames = SIZE_MAX;
    retry_compound(&f);
    ECHECK(ef_finish(f.edit, edit_replay(f.edit, UNDO_REPLAY_UNDO, 0)) == EDIT_OK);
    ef_submit(f.edit);
    ef_text(f.edit, seed, 2);
    close_mapped(&f, &m);
}

static void delete_at(edit_buffer *b, uint64_t off, uint64_t len)
{
    ECHECK(ef_finish(b, edit_replace(b, EDIT_DELETE_FORWARD, (edit_splice){off, len, NULL, 0}, 0)) == EDIT_OK);
    ef_submit(b);
}

static void replay(edit_buffer *b, undo_replay_direction dir)
{
    ECHECK(ef_finish(b, edit_replay(b, dir, 0)) == EDIT_OK);
    ef_submit(b);
}

static void t_replay_refusal(void)
{
    /* A single retained span restored by value and the three descriptors
     * of a compound inverse cover both inline and external plans. */
    for (size_t grouped = 0; grouped <= 1; grouped++) {
        edit_fixture f;
        ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
        if (grouped) retry_compound(&f);
        else delete_at(f.edit, 0, 2);
        edit_boundary old = boundary(f.edit, EDIT_IDLE);
        uint64_t old_add = piece_add_length(f.tree);
        edit_journal_info prior = ej_info(f.j);
        edit_result r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
        ECHECK(r == EDIT_MORE);
        unchanged(f.edit, old, EDIT_REPLAYING);
        if (grouped) {
            /* A two-mutation group first yields before its last mutation.
             * Resume one step and stop before it sizes the descriptors. */
            ECHECK(edit_continue(f.edit, 0) == EDIT_MORE);
            ECHECK(piece_length(piece_tree_view(f.tree)) == 2);
        }
        refuse_snapshot = true;
        ECHECK(edit_continue(f.edit, OS_DEADLINE_NEVER) == EDIT_NOMEM);
        ECHECK(!refuse_snapshot);
        unchanged(f.edit, old, EDIT_IDLE);
        ECHECK(piece_add_length(f.tree) == old_add && ej_info(f.j).frames == prior.frames);
        quiescent(f.j);
        replay(f.edit, UNDO_REPLAY_UNDO);
        ef_text(f.edit, seed, 2);
        ef_close(&f);
    }
}

static edit_result maintain(edit_buffer *b, size_t reclaim, size_t resolve, size_t undo);

static void count_original(edit_fixture *f, map_owner *m, size_t chunks)
{
    uint32_t *counts = malloc(chunks * sizeof *counts);
    ECHECK(counts);
    ECHECK(piece_lines_count(&m->backing, 0, counts, chunks));
    ECHECK(piece_lines_adopt(f->tree, m->fault, 0, counts, chunks));
    free(counts);
    /* One visit per open node suffices on the packed fixture, bounded by
     * the sum of its leaf/chunk count and all its ancestors. */
    ECHECK(maintain(f->edit, 0, chunks * (PIECE_MAX_HEIGHT + 1), 0) == EDIT_OK);
}

static void check_lines(edit_fixture *f, size_t len, size_t newlines, size_t first_line)
{
    edit_boundary published = boundary(f->edit, EDIT_IDLE);
    const piece_view *view = piece_snapshot_view(published.snapshot);
    uint64_t count, off, before;
    piece_test_reset_reads(f->tree);
    ECHECK(piece_lines_before(view, len, &count) && count == newlines);
    ECHECK(piece_lines_start(view, 1, &off, &before) && off == first_line && before == 1);
    piece_test_stats stats = piece_test_measure(f->tree);
    /* Two queries, each descending at most one root-to-leaf path. */
    ECHECK(stats.query_visits <= 2 * (stats.height + 1));
}

static void t_counted(void)
{
    /* A19's one-past-512 fixture. Delete 513 chunks from the midpoint
     * of the first of 514 chunks to the midpoint of the last. One LF at
     * each end of every chunk forces the counted cuts to scan. */
    enum { removed_chunks = 513, chunks = removed_chunks + 1 };
    const size_t len = (size_t)chunks * PIECE_CHUNK;
    uint8_t *bytes = calloc(len, 1);
    ECHECK(bytes);
    for (size_t i = 0; i < len; i += PIECE_CHUNK)
        bytes[i] = bytes[i + PIECE_CHUNK - 1] = '\n';
    edit_fixture f;
    map_owner m;
    const uint64_t generation = 7; /* a declared key distinct from owner */
    open_mapped(&f, &m, bytes, len, generation, small_journal());
    ej_original(f.j, generation, bytes, len);
    count_original(&f, &m, chunks);
    check_lines(&f, len, 2 * chunks, 1);
    piece_test_reset_reads(f.tree);
    const size_t removed = (size_t)removed_chunks * PIECE_CHUNK;
    delete_at(f.edit, PIECE_CHUNK / 2, removed);
    size_t delete_reads = piece_test_measure(f.tree).mapped_reads;
    undo_stats inverse = edit_test_undo_stats(f.edit);
    /* The declared one-span inverse fits the inline slot for its sole record. */
    ECHECK(inverse.records == 1 && inverse.span_payload_bytes == 0);
    ECHECK(piece_add_length(f.tree) == 0);
    check_lines(&f, len - removed, 2, 1);
    piece_test_reset_reads(f.tree);
    replay(f.edit, UNDO_REPLAY_UNDO);
    size_t reads = delete_reads + piece_test_measure(f.tree).mapped_reads;
    ECHECK(reads <= 4 * (PIECE_CHUNK / 2));
    ECHECK(piece_add_length(f.tree) == 0 && ej_info(f.j).ranges == 1);
    check_lines(&f, len, 2 * chunks, 1);
    ef_text(f.edit, bytes, len);
    /* Literal is preferable for a one-byte, one-span inverse. */
    delete_at(f.edit, 0, 1);
    ECHECK(piece_add_length(f.tree) == 1);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(piece_add_length(f.tree) == 1 && ej_info(f.j).ranges == 1 && ej_info(f.j).inserts == 1);
    ef_text(f.edit, bytes, len);
    printf("edit_test: A13 one-span mapped reads=%zu, A19 removed_chunks=%d\n", reads, removed_chunks);
    close_mapped(&f, &m);
    free(bytes);
}

static void t_stream(void)
{
    /* Cross a source chunk boundary away from a wire slice boundary. */
    size_t len = PIECE_CHUNK + JOURNAL_LITERAL_LIMIT;
    size_t slices = (len + JOURNAL_LITERAL_LIMIT - 1) / JOURNAL_LITERAL_LIMIT;
    uint8_t *bytes = malloc(len);
    ECHECK(bytes);
    for (size_t i = 0; i < len; i++) bytes[i] = (uint8_t)i;
    for (uint64_t key_id = 0; key_id <= 7; key_id += 7) {
        edit_fixture f;
        map_owner m;
        size_t overhead = slices * (JOURNAL_HEADER_BYTES + sizeof(uint64_t)) +
                          2 * JOURNAL_MARKER_BYTES + JOURNAL_DELETE_BYTES;
        open_mapped(&f, &m, bytes, len, key_id, ej_create(len + overhead, slices + 3));
        ej_original(f.j, 7, bytes, len);
        if (key_id) ECHECK(ej_embargo(f.j) == JOURNAL_OK);
        delete_at(f.edit, 0, len);
        edit_boundary prior = boundary(f.edit, EDIT_IDLE);
        edit_result r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
        ECHECK(r == EDIT_MORE);
        unchanged(f.edit, prior, EDIT_REPLAYING);
        ECHECK(maintain(f.edit, 0, 0, 0) == EDIT_WAIT);
        ECHECK(ef_finish(f.edit, r) == EDIT_OK);
        ef_submit(f.edit);
        edit_journal_info info = ej_info(f.j);
        ECHECK(info.ranges == 0 && info.inserts == slices && info.frames == slices + 3);
        ECHECK(info.bytes == len + overhead && info.largest == JOURNAL_PAGE_BYTES);
        ECHECK(edit_test_scratch_high(f.edit) == JOURNAL_PAGE_BYTES);
        ef_text(f.edit, bytes, len);
        journal_text(f.j, bytes, len, bytes, len);
        close_mapped(&f, &m);
    }
    free(bytes);
}

static void t_stream_conflict_and_repair(void)
{
    /* One fixture fits a singleton; the other needs a two-member group.
     * No file or mapping changes. Only the live validator changes its answer. */
    uint8_t bytes[JOURNAL_LITERAL_LIMIT + 1];
    memset(bytes, 'R', sizeof bytes);
    for (size_t group = 0; group <= 1; group++) {
        edit_fixture f;
        map_owner m;
        size_t len = group ? sizeof bytes : sizeof(piece_span);
        open_mapped(&f, &m, bytes, len, 0, small_journal());
        delete_at(f.edit, 0, len);
        edit_boundary old = boundary(f.edit, EDIT_IDLE);
        if (group) {
            /* Count the completed delete, BEGIN and the first literal. */
            m.refuse_after_frames = 3;
            ECHECK(ef_finish(f.edit, edit_replay(f.edit, UNDO_REPLAY_UNDO, 0)) == EDIT_CONFLICT);
            unchanged(f.edit, old, EDIT_IDLE);
            quiescent(f.j);
            ECHECK(ej_info(f.j).frames == 3 && ej_info(f.j).committed == 1);
            journal_text(f.j, bytes, len, NULL, 0);
            m.refuse_after_frames = SIZE_MAX;
        }
        ej_short(f.j, group ? JOURNAL_REC_COMMAND_COMMIT : JOURNAL_REC_INSERT);
        ECHECK(ef_finish(f.edit, edit_replay(f.edit, UNDO_REPLAY_UNDO, 0)) == EDIT_SUSPENDED);
        unchanged(f.edit, old, EDIT_FINAL_PENDING);
        m.refuse_after_frames = 0;
        size_t finals = ej_info(f.j).finals;
        piece_test_reset_reads(f.tree);
        ECHECK(journal_reconcile(f.j) == JOURNAL_OK);
        ECHECK(edit_continue(f.edit, 0) == EDIT_OK);
        ECHECK(piece_test_measure(f.tree).mapped_reads == 0 && ej_info(f.j).finals == finals);
        ef_submit(f.edit);
        journal_text(f.j, bytes, len, bytes, len);
        quiescent(f.j);
        close_mapped(&f, &m);
    }
}

static size_t maintenance_step;
static bool maintenance_window, refuse_topup, last_more;
/* What each call reports is replaced when its slot is set. */
typedef enum forced { AS_IS, FORCE_NO, FORCE_YES } forced;
static forced say_reclaim, say_resolve;
static bool refuse_resolve;
bool __real_piece_reclaim(piece_tree *t, size_t n);
piece_err __real_piece_lines_resolve(piece_tree *t, size_t n, bool *more);
piece_err __real_piece_replenish(piece_tree *t);
size_t __real_undo_maintain(undo_log *u, size_t n);

bool __wrap_piece_reclaim(piece_tree *t, size_t n)
{
    ECHECK(maintenance_window && maintenance_step++ == 0);
    bool more = __real_piece_reclaim(t, n);
    return say_reclaim == AS_IS ? more : say_reclaim == FORCE_YES;
}

piece_err __wrap_piece_lines_resolve(piece_tree *t, size_t n, bool *more)
{
    ECHECK(maintenance_window && maintenance_step++ == 1);
    if (refuse_resolve) return PIECE_ERR_NOMEM; /* leaves *more alone, as piece does */
    piece_err e = __real_piece_lines_resolve(t, n, more);
    if (say_resolve != AS_IS) *more = say_resolve == FORCE_YES;
    return e;
}

piece_err __wrap_piece_replenish(piece_tree *t)
{
    ECHECK(maintenance_window && maintenance_step++ == 2);
    return refuse_topup ? PIECE_ERR_NOMEM : __real_piece_replenish(t);
}

static undo_log *maintained; /* the log of the last maintained buffer */
size_t __wrap_undo_maintain(undo_log *u, size_t n)
{
    maintained = u;
    ECHECK(maintenance_window && maintenance_step++ == 3);
    return __real_undo_maintain(u, n);
}

static edit_result maintain(edit_buffer *b, size_t reclaim, size_t resolve, size_t undo)
{
    maintenance_step = 0;
    maintenance_window = true;
    last_more = true;
    edit_result r = edit_maintain(b, reclaim, resolve, undo, &last_more);
    maintenance_window = false;
    ECHECK(maintenance_step == (r == EDIT_WAIT ? 0u : 4u));
    ECHECK(r != EDIT_WAIT || !last_more);
    return r;
}

static void t_maintenance(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
    edit_result r = edit_apply_plan(f.edit, compound, sizeof compound / sizeof *compound,
                                    (edit_selection){3, 3});
    ECHECK(r == EDIT_MORE && maintain(f.edit, 1, 1, 1) == EDIT_WAIT);
    ECHECK(ef_finish(f.edit, r) == EDIT_OK);
    ef_submit(f.edit);
    /* Reclaim one job, resolve one visit, retire one record. */
    refuse_topup = true;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_NOMEM);
    refuse_topup = false;
    delete_at(f.edit, 0, 1);
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_OK);
    ef_close(&f);
}

/* Slices until none can progress. Returns their number. */
static size_t drain(edit_buffer *b, size_t reclaim, size_t resolve, size_t undo)
{
    size_t slices = 0;
    do {
        ECHECK(maintain(b, reclaim, resolve, undo) == EDIT_OK);
        ECHECK(++slices < 10000); /* (G) a stop for a report that never settles */
    } while (last_more);
    return slices;
}

static void t_more(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
    drain(f.edit, SIZE_MAX, SIZE_MAX, SIZE_MAX);
    ECHECK(maintain(f.edit, 0, 0, 0) == EDIT_OK && !last_more);
    /* Each source of work alone, on an otherwise settled tree. */
    say_reclaim = FORCE_YES;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_OK && last_more);
    refuse_resolve = true; /* its refusal waits, the reclaim does not */
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_NOMEM && last_more);
    say_reclaim = FORCE_NO;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_NOMEM && !last_more);
    refuse_resolve = false;
    say_resolve = FORCE_YES;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_OK && last_more);
    refuse_topup = true;
    ECHECK(maintain(f.edit, 1, 1, 1) == EDIT_NOMEM && last_more);
    refuse_topup = false;
    say_reclaim = say_resolve = FORCE_NO;

    /* Undo retires a discarded branch of many groups: a full budget asks
     * for a probe, a part of one does not. */
    enum { groups = 40 };
    for (size_t i = 0; i < groups; i++) {
        ECHECK(edit_replace(f.edit, EDIT_TYPE, (edit_splice){0, 0, key, 1}, 0) == EDIT_OK);
        ef_submit(f.edit);
    }
    for (size_t i = 0; i < groups; i++) replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(edit_replace(f.edit, EDIT_TYPE, (edit_splice){0, 0, key, 1}, 0) == EDIT_OK);
    ef_submit(f.edit);
    say_reclaim = say_resolve = AS_IS;
    ECHECK(maintain(f.edit, SIZE_MAX, SIZE_MAX, 0) == EDIT_OK); /* the pins of the published text */
    say_reclaim = say_resolve = FORCE_NO;
    ECHECK(maintain(f.edit, SIZE_MAX, SIZE_MAX, 1) == EDIT_OK && last_more);
    ECHECK(maintain(f.edit, SIZE_MAX, SIZE_MAX, SIZE_MAX) == EDIT_OK && !last_more);
    say_reclaim = say_resolve = AS_IS;
    ef_close(&f);

    /* Mapped text, all of it pinned by the published snapshot, resolved one
     * path at a time. The last slice releases a snapshot whose storage only
     * the next one can reclaim: the work has settled when nothing is queued. */
    enum { chunks = 40 };
    uint8_t *bytes = calloc(chunks, PIECE_CHUNK);
    ECHECK(bytes);
    map_owner m;
    open_mapped(&f, &m, bytes, (size_t)chunks * PIECE_CHUNK, 0, small_journal());
    uint32_t counts[chunks] = {0};
    ECHECK(piece_lines_adopt(f.tree, m.fault, 0, counts, chunks));
    ECHECK(drain(f.edit, 1, PIECE_MAX_HEIGHT + 1, 1) > 1);
    ECHECK(!__real_piece_reclaim(f.tree, 0));
    uint64_t count;
    edit_boundary b = boundary(f.edit, EDIT_IDLE);
    ECHECK(piece_lines_before(piece_snapshot_view(b.snapshot), (size_t)chunks * PIECE_CHUNK, &count));
    close_mapped(&f, &m);
    free(bytes);
}

/* Item 8: a call issues at most one record, a peer's key fits between any
 * two of them, and the last call is the only one that commits. */
static void one_by_one(edit_fixture *f, edit_result r, size_t records)
{
    size_t calls = 1, prior = ej_info(f->j).finals;
    while (r == EDIT_MORE) {
        edit_boundary b;
        edit_phase phase = edit_read(f->edit, &b);
        ECHECK(phase == EDIT_OPEN || phase == EDIT_REPLAYING);
        ECHECK(ej_info(f->j).finals == prior);
        journal_command *peer;
        ECHECK(journal_command_begin(f->j, EDIT_TEST_PEER, (journal_member_claim){0},
                                     JOURNAL_REC_INSERT, sizeof(uint64_t) + 1, &peer) == JOURNAL_OK);
        memset(journal_command_payload(peer), 0, sizeof(uint64_t) + 1);
        journal_request_release(journal_command_final(peer));
        prior++;
        size_t frames = ej_info(f->j).frames;
        r = edit_continue(f->edit, OS_DEADLINE_NEVER);
        ECHECK(ej_info(f->j).frames == frames + 1);
        calls++;
    }
    ECHECK(r == EDIT_OK && calls == records);
    ef_submit(f->edit);
}

static void t_one_record(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes(), ej_create(16 * JOURNAL_PAGE_BYTES, 512));
    /* DELETE, INSERT, INSERT and two markers. */
    one_by_one(&f, edit_apply_plan(f.edit, compound, 2, (edit_selection){3, 3}), 5);
    ECHECK(ej_info(f.j).frames == 5 + 4);
    one_by_one(&f, edit_replay(f.edit, UNDO_REPLAY_UNDO, OS_DEADLINE_NEVER), 5);
    /* One splice of two slices. */
    static uint8_t paste[JOURNAL_LITERAL_LIMIT + 1];
    memset(paste, 'p', sizeof paste);
    edit_splice in = {1, 0, paste, sizeof paste};
    one_by_one(&f, edit_apply_plan(f.edit, &in, 1, (edit_selection){0}), 4);
    /* A single record is one call. */
    one_by_one(&f, edit_replay(f.edit, UNDO_REPLAY_UNDO, OS_DEADLINE_NEVER), 1);
    ef_text(f.edit, seed, 2);
    ef_close(&f);
}

/* A37. Undo two deletions of mapped text, the second of `first` bytes, so
 * that undo restores it first; and embargo the generation at one point. */
typedef enum strike {
    STRIKE_NEVER, STRIKE_PREPARED, STRIKE_BEGUN, STRIKE_REFERRED, STRIKES
} strike;

static void t_embargo(void)
{
    enum { exact = JOURNAL_RESTORE_BASE_RANGE_BYTES - JOURNAL_HEADER_BYTES - 8 };
    uint8_t bytes[128];
    for (size_t i = 0; i < sizeof bytes; i++) bytes[i] = (uint8_t)i;
    for (size_t single = 0; single <= 1; single++)
    for (size_t first = exact - 1; first <= exact + 1; first++)
    for (strike when = STRIKE_NEVER; when < STRIKES; when++)
    for (size_t refuse = 0; refuse <= 1; refuse++) {
        edit_fixture f;
        map_owner m;
        open_mapped(&f, &m, bytes, sizeof bytes, 7, small_journal());
        ej_original(f.j, 7, bytes, sizeof bytes);
        edit_splice cut[] = {{60, first, NULL, 0}, {10, exact, NULL, 0}};
        if (single) cut[1] = (edit_splice){0};
        else cut[0] = (edit_splice){60, exact, NULL, 0}, cut[1] = (edit_splice){10, first, NULL, 0};
        /* The mark lies at the edge of one cut and inside the other. */
        edit_selection_state sel = {.active = {3, 4}, .mark = {12, 70}, .mark_kind = EDIT_MARK_SET};
        ECHECK(edit_select(f.edit, sel) == EDIT_OK);
        ECHECK(ef_finish(f.edit, edit_apply_plan(f.edit, cut, 2, (edit_selection){0})) == EDIT_OK);
        ef_submit(f.edit);
        edit_boundary old = boundary(f.edit, EDIT_IDLE);
        size_t aborts = ej_info(f.j).aborts;

        edit_result r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
        size_t refs = single ? 1 : 2;
        while (r == EDIT_MORE && when >= STRIKE_BEGUN && !single && !ej_info(f.j).open)
            r = edit_continue(f.edit, 0);
        if (when == STRIKE_REFERRED && !single) {
            r = edit_continue(f.edit, 0);
            ECHECK(ej_info(f.j).ranges == 1);
        }
        ECHECK(r == EDIT_MORE);
        bool waits = when == STRIKE_REFERRED && !single;
        bool struck = when != STRIKE_NEVER && !waits;
        if (when != STRIKE_NEVER) ECHECK(ej_embargo(f.j) == (waits ? JOURNAL_WAIT : JOURNAL_OK));
        /* A38: a group begun by reference is sent again, also when each
         * literal would have filled its claim exactly. */
        bool again = struck && !single && when != STRIKE_PREPARED;
        if (refuse && again) {
            /* The second begin may be refused; then nothing has changed. */
            r = edit_continue(f.edit, 0);
            ECHECK(r == EDIT_MORE && ej_info(f.j).open == 0);
            ej_refuse_begin(f.j, EJ_BYTES, JOURNAL_LIMIT);
            ECHECK(ef_finish(f.edit, r) == EDIT_LIMIT);
            unchanged(f.edit, old, EDIT_IDLE);
            quiescent(f.j);
            r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
        }
        ECHECK(ef_finish(f.edit, r) == EDIT_OK);
        edit_change change = ef_submit(f.edit);
        uint64_t from = single ? 60 : 10;
        uint64_t whole = single ? first : 60 + exact - 10;
        ECHECK(change.off == from && change.new_len == whole);
        ECHECK(change.old_len == whole - (single ? first : first + exact));
        edit_boundary b = boundary(f.edit, EDIT_IDLE);
        /* The forward cuts moved the mark, their inverse moves it back out
         * past each restored run whose start it touches. */
        ECHECK(b.selection.active.cursor == 3 && b.selection.active.anchor == 4);
        static edit_selection marks[2][3]; /* the run without an embargo decides */
        edit_selection *mark = &marks[single][first - (exact - 1)];
        if (when == STRIKE_NEVER) *mark = b.selection.mark;
        ECHECK(b.selection.mark.cursor == mark->cursor && b.selection.mark.anchor == mark->anchor);
        ef_text(f.edit, bytes, sizeof bytes);
        journal_text(f.j, bytes, sizeof bytes, bytes, sizeof bytes);
        edit_journal_info info = ej_info(f.j);
        ECHECK(info.ranges == (struck ? 0 : refs) && info.inserts == (struck ? refs : 0));
        ECHECK(info.aborts == aborts + again);
        ECHECK(ej_embargo(f.j) == JOURNAL_OK);
        quiescent(f.j);
        /* Redo and undo again under the embargo. */
        replay(f.edit, UNDO_REPLAY_REDO);
        replay(f.edit, UNDO_REPLAY_UNDO);
        ef_text(f.edit, bytes, sizeof bytes);
        close_mapped(&f, &m);
    }
}

/* A38: the group that begins again by value may not fit, or one of its
 * members may be refused. The buffer is then as it was before the undo. */
static void t_embargo_limit(void)
{
    enum { exact = JOURNAL_RESTORE_BASE_RANGE_BYTES - JOURNAL_HEADER_BYTES - 8,
           pages = 4, /* as small_journal */
           full = 0, fits = 1, members = 2 };
    uint8_t bytes[128];
    for (size_t i = 0; i < sizeof bytes; i++) bytes[i] = (uint8_t)i;
    for (size_t len = exact - 1; len <= exact + 1; len++)
    for (size_t at = full; at <= fits + members; at++) { /* past fits: the member refused */
        edit_fixture f;
        map_owner m;
        open_mapped(&f, &m, bytes, sizeof bytes, 7, small_journal());
        ej_original(f.j, 7, bytes, sizeof bytes);
        const edit_splice cut[] = {{60, exact, NULL, 0}, {10, len, NULL, 0}};
        edit_selection_state sel = {.active = {3, 4}, .mark = {12, 70}, .mark_kind = EDIT_MARK_SET};
        ECHECK(edit_select(f.edit, sel) == EDIT_OK);
        ECHECK(ef_finish(f.edit, edit_apply_plan(f.edit, cut, 2, (edit_selection){5, 2})) == EDIT_OK);
        ef_submit(f.edit);
        /* Something to redo as well. */
        ECHECK(edit_replace(f.edit, EDIT_TYPE, (edit_splice){0, 0, key, 1}, 0) == EDIT_OK);
        ef_submit(f.edit);
        replay(f.edit, UNDO_REPLAY_UNDO);
        ECHECK(maintain(f.edit, SIZE_MAX, SIZE_MAX, SIZE_MAX) == EDIT_OK);
        edit_boundary old = boundary(f.edit, EDIT_IDLE);
        ECHECK(old.selection.active.cursor == 5 && old.selection.active.anchor == 2);
        undo_history history = undo_get_history(maintained);
        undo_stats stats = edit_test_undo_stats(f.edit);
        ECHECK(history.undo_groups == 1 && history.redo_groups == 1);
        uint64_t add = piece_add_length(f.tree);
        uint8_t cut_text[sizeof bytes];
        size_t cut_len = sizeof bytes - exact - len;
        memcpy(cut_text, bytes, 10);
        memcpy(cut_text + 10, bytes + 10 + len, 50 - len);
        memcpy(cut_text + 60 - len, bytes + 60 + exact, sizeof bytes - 60 - exact);
        ef_text(f.edit, cut_text, cut_len);

        edit_result r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
        while (r == EDIT_MORE && !ej_info(f.j).open) r = edit_continue(f.edit, 0);
        ECHECK(r == EDIT_MORE && ej_embargo(f.j) == JOURNAL_OK);
        /* A peer's paste is promised the rest, but for what the group by
         * value needs beyond the claim that its abort gives back. */
        size_t refund = JOURNAL_HEADER_BYTES + 2 * JOURNAL_RESTORE_BASE_RANGE_BYTES;
        size_t value = 4 * JOURNAL_HEADER_BYTES + 2 * 8 + exact + len;
        edit_journal_info info = ej_info(f.j);
        size_t room = pages * JOURNAL_PAGE_BYTES - info.bytes - info.reserved_bytes;
        size_t rest = room - 2 * JOURNAL_HEADER_BYTES - (value - refund - (at == full));
        journal_command *peer;
        ECHECK(journal_command_begin(f.j, EDIT_TEST_PEER,
                   (journal_member_claim){(rest + JOURNAL_PAGE_BYTES - 1) / JOURNAL_PAGE_BYTES, rest, JOURNAL_PAGE_BYTES},
                   JOURNAL_REC_COMMAND_COMMIT, 0, &peer) == JOURNAL_OK);
        if (at > fits) {
            while (ej_info(f.j).aborts == info.aborts || ej_info(f.j).open < 2 ||
                   ej_info(f.j).inserts < info.inserts + at - fits - 1)
                r = edit_continue(f.edit, 0);
            ECHECK(r == EDIT_MORE);
            ej_refuse_member(f.j, JOURNAL_LIMIT);
        }
        r = ef_finish(f.edit, r);
        ECHECK(r == (at == fits ? EDIT_OK : EDIT_LIMIT));
        journal_command_abort(peer);
        if (at != fits) {
            unchanged(f.edit, old, EDIT_IDLE);
            ef_text(f.edit, cut_text, cut_len);
            journal_text(f.j, bytes, sizeof bytes, cut_text, cut_len);
            quiescent(f.j);
            undo_history h = undo_get_history(maintained);
            undo_stats now = edit_test_undo_stats(f.edit);
            ECHECK(h.undo_groups == history.undo_groups && h.redo_groups == history.redo_groups &&
                   h.evicted_groups == history.evicted_groups && h.group_serial == history.group_serial);
            ECHECK(now.records == stats.records && now.history_bytes == stats.history_bytes);
            ECHECK(piece_add_length(f.tree) == add);
            /* With room again, the redo and the undo it kept both work. */
            replay(f.edit, UNDO_REPLAY_REDO);
            replay(f.edit, UNDO_REPLAY_UNDO);
            ef_text(f.edit, cut_text, cut_len);
            r = ef_finish(f.edit, edit_replay(f.edit, UNDO_REPLAY_UNDO, 0));
        }
        ECHECK(r == EDIT_OK);
        ef_submit(f.edit);
        ef_text(f.edit, bytes, sizeof bytes);
        journal_text(f.j, bytes, sizeof bytes, bytes, sizeof bytes);
        close_mapped(&f, &m);
    }
}

/* The same with more members than the inline descriptors hold. */
static void t_embargo_external(void)
{
    uint8_t bytes[256];
    for (size_t i = 0; i < sizeof bytes; i++) bytes[i] = (uint8_t)i;
    edit_fixture f;
    map_owner m;
    open_mapped(&f, &m, bytes, sizeof bytes, 7, small_journal());
    ej_original(f.j, 7, bytes, sizeof bytes);
    const edit_splice cut[] = {{200, 30, NULL, 0}, {100, 30, NULL, 0}, {10, 30, NULL, 0}};
    ECHECK(ef_finish(f.edit, edit_apply_plan(f.edit, cut, 3, (edit_selection){0})) == EDIT_OK);
    ef_submit(f.edit);
    edit_result r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
    while (!ej_info(f.j).open) r = edit_continue(f.edit, 0);
    ECHECK(ej_embargo(f.j) == JOURNAL_OK);
    ECHECK(ef_finish(f.edit, r) == EDIT_OK);
    ef_submit(f.edit);
    ef_text(f.edit, bytes, sizeof bytes);
    ECHECK(ej_info(f.j).aborts == 1 && ej_info(f.j).inserts == 3 && ej_info(f.j).ranges == 0);
    close_mapped(&f, &m);
}

/* A lost writeback cannot be repaired in this image, so a command that has
 * not committed gives the buffer back; a repairable gap keeps it. */
static void t_lost(void)
{
    for (size_t undo = 0; undo <= 1; undo++)
    for (size_t calls = undo ? 1 : 0; calls <= 4; calls++) {
        edit_fixture f;
        ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
        if (undo) retry_compound(&f);
        edit_boundary old = boundary(f.edit, EDIT_IDLE);
        uint64_t add = piece_add_length(f.tree);
        edit_result r = undo ? edit_replay(f.edit, UNDO_REPLAY_UNDO, 0) :
                               edit_apply_plan(f.edit, compound, 2, (edit_selection){3, 3});
        for (size_t i = undo; i < calls && r == EDIT_MORE; i++) r = edit_continue(f.edit, OS_DEADLINE_NEVER);
        if (r == EDIT_OK) { /* every record is out */
            ef_submit(f.edit);
            ef_close(&f);
            continue;
        }
        ECHECK(r == EDIT_MORE);
        ej_health(f.j, JOURNAL_NAME_UNCERTAIN);
        ECHECK(edit_continue(f.edit, OS_DEADLINE_NEVER) == EDIT_SUSPENDED);
        unchanged(f.edit, old, undo ? EDIT_REPLAYING : EDIT_OPEN);
        ej_health(f.j, JOURNAL_WRITEBACK_LOST);
        ECHECK(ef_finish(f.edit, edit_continue(f.edit, OS_DEADLINE_NEVER)) == EDIT_SUSPENDED);
        unchanged(f.edit, old, EDIT_IDLE);
        ECHECK(piece_add_length(f.tree) == add);
        quiescent(f.j);
        ECHECK(edit_select(f.edit, (edit_selection_state){.active = {1, 1}}) == EDIT_OK);
        ECHECK(edit_replace(f.edit, EDIT_TYPE, (edit_splice){0, 0, key, 1}, 0) == EDIT_SUSPENDED);
        ECHECK(ej_fresh_image(f.j));
        if (undo) replay(f.edit, UNDO_REPLAY_UNDO);
        else retry_compound(&f);
        ef_close(&f);
    }
}

/* D1': journal abort, then the candidate, then undo, in one dispatch. */
static char abort_trace[8];
static size_t aborted;
static bool abort_window, keep_candidate;
static void note(char c)
{
    if (abort_window && aborted < sizeof abort_trace - 1) abort_trace[aborted++] = c;
}
void __real_journal_command_abort(journal_command *c);
void __wrap_journal_command_abort(journal_command *c)
{
    note('J');
    ej_aborting(c);
    __real_journal_command_abort(c);
}
void __real_piece_snapshot_release(piece_snapshot *s);
void __wrap_piece_snapshot_release(piece_snapshot *s)
{
    note('S');
    if (!(abort_window && keep_candidate)) __real_piece_snapshot_release(s);
}
void __real_undo_abort(undo_log *u);
void __wrap_undo_abort(undo_log *u)
{
    note('U');
    abort_window = false; /* what undo releases itself is its own affair */
    __real_undo_abort(u);
}

/* The assertion of piece_checkpoint_abort. */
#define ABORT_LIVE "piece_cell_live(t->checkpoint) == 0"

static edit_result refuse_at_closing(void)
{
    edit_fixture f;
    map_owner m;
    open_mapped(&f, &m, seed, 2, 0, small_journal());
    m.refuse_after_frames = 4; /* BEGIN, DELETE and two INSERTs */
    edit_result r = edit_apply_plan(f.edit, compound, 2, (edit_selection){3, 3});
    while (ej_info(f.j).frames < 4) r = edit_continue(f.edit, OS_DEADLINE_NEVER);
    ECHECK(r == EDIT_MORE);
    abort_window = true;
    aborted = 0;
    r = edit_continue(f.edit, OS_DEADLINE_NEVER);
    ECHECK(!abort_window && boundary(f.edit, EDIT_IDLE).revision == 0);
    m.refuse_after_frames = SIZE_MAX;
    close_mapped(&f, &m);
    return r;
}

static void abort_with_live_candidate(void)
{
    keep_candidate = true;
    (void)refuse_at_closing();
}

static void t_abort_order(void)
{
    ECHECK(refuse_at_closing() == EDIT_CONFLICT);
    ECHECK(strcmp(abort_trace, "JSU") == 0);
    ECHECK(assert_death(abort_with_live_candidate, "src/piece/piece.c", ABORT_LIVE));
}

/* A splice inserts text that the next one deletes: the journal still gets
 * the inserted bytes, forward and on redo, from their ADD coordinates. */
static void t_source_coordinates(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
    static const uint8_t gone[] = "gone";
    const edit_splice plan[] = {{1, 0, gone, 4}, {0, 6, key, 1}};
    for (size_t redo = 0; redo <= 1; redo++) {
        size_t at = ej_info(f.j).frames + 1; /* past BEGIN */
        if (redo) replay(f.edit, UNDO_REPLAY_REDO);
        else {
            ECHECK(ef_finish(f.edit, edit_apply_plan(f.edit, plan, 2, (edit_selection){0})) == EDIT_OK);
            ef_submit(f.edit);
        }
        ef_text(f.edit, key, 1);
        edit_journal_record in = ej_record(f.j, at), out = ej_record(f.j, at + 1);
        ECHECK(in.type == JOURNAL_REC_COMMAND_INSERT && in.len == 8 + 4 && in.payload[0] == 1 &&
               memcmp(in.payload + 8, gone, 4) == 0);
        ECHECK(out.type == JOURNAL_REC_COMMAND_DELETE && out.payload[8] == 6);
        replay(f.edit, UNDO_REPLAY_UNDO);
        ef_text(f.edit, seed, 2);
    }
    ef_close(&f);
}

static void t_trace(void)
{
    /* MUST-FIX 2: equal to a span pair, then below it to force inverse
     * literal captures. The reused ADD offset must name the retry bytes. */
    uint8_t lower[sizeof(piece_span)], upper[sizeof(piece_span)];
    memset(lower, 'a', sizeof lower);
    memset(upper, 'B', sizeof upper);
    for (size_t len = sizeof upper - 1; len <= sizeof upper; len++) {
        edit_fixture f;
        ef_open(&f, lower, sizeof lower, undo_default_cap_bytes(), small_journal());
        edit_splice plan[] = {{sizeof lower, 0, upper, len}, {sizeof lower, len, NULL, 0}};
        ej_refuse_member(f.j, JOURNAL_NOMEM);
        ECHECK(ef_finish(f.edit, edit_apply_plan(f.edit, plan, 2, (edit_selection){0})) == EDIT_NOMEM);
        ECHECK(piece_add_length(f.tree) == 0);
        ECHECK(edit_replay(f.edit, UNDO_REPLAY_UNDO, 0) == EDIT_OK);
        edit_change none;
        ECHECK(!edit_take_change(f.edit, &none));

        plan[0].bytes = lower; /* same ADD offset, different contents */
        ECHECK(ef_finish(f.edit, edit_apply_plan(f.edit, plan, 1,
                                                (edit_selection){0})) == EDIT_OK);
        ef_submit(f.edit);
        delete_at(f.edit, sizeof lower, len);
        uint8_t expected[2 * sizeof lower];
        memset(expected, 'a', sizeof expected);
        replay(f.edit, UNDO_REPLAY_UNDO);
        ef_text(f.edit, expected, sizeof lower + len);
        journal_text(f.j, lower, sizeof lower, expected, sizeof lower + len);
        replay(f.edit, UNDO_REPLAY_REDO);
        ef_text(f.edit, lower, sizeof lower);
        ef_close(&f);
    }
}

static void t_fence(void)
{
    for (size_t grouped = 0; grouped <= 1; grouped++)
    for (size_t lost = 0; lost <= 1; lost++) { /* the writeback, while the final record is torn */
        edit_fixture f;
        ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
        edit_boundary old = boundary(f.edit, EDIT_IDLE);
        if (lost) ej_doomed(f.j);
        ej_short(f.j, grouped ? JOURNAL_REC_COMMAND_COMMIT : JOURNAL_REC_INSERT);
        edit_result r = grouped ? apply_compound(f.edit) :
            edit_replace(f.edit, EDIT_TYPE, (edit_splice){0, 0, key, 1}, 0);
        ECHECK(ef_finish(f.edit, r) == EDIT_SUSPENDED);
        unchanged(f.edit, old, EDIT_FINAL_PENDING);
        ECHECK(maintain(f.edit, 0, 0, 0) == EDIT_WAIT);
        ECHECK(edit_continue(f.edit, 0) == EDIT_SUSPENDED);
        journal_text(f.j, seed, 2, seed, 2);
        ECHECK(ej_info(f.j).finals == 1 && ej_info(f.j).requests == 1);
        if (lost) {
            ej_health(f.j, JOURNAL_WRITEBACK_LOST);
            ECHECK(edit_continue(f.edit, 0) == EDIT_SUSPENDED);
            unchanged(f.edit, old, EDIT_FINAL_PENDING);
            ECHECK(ej_fresh_image(f.j));
        }
        ECHECK(journal_reconcile(f.j) == JOURNAL_OK);
        ECHECK(edit_continue(f.edit, 0) == EDIT_OK);
        edit_change change = ef_submit(f.edit);
        ECHECK(change.revision == 1 && ej_info(f.j).finals == 1);
        quiescent(f.j);
        replay(f.edit, UNDO_REPLAY_UNDO);
        ef_text(f.edit, seed, 2);
        ef_close(&f);
    }

    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
    edit_boundary old = boundary(f.edit, EDIT_IDLE);
    ej_short(f.j, JOURNAL_REC_COMMAND_DELETE);
    edit_result r = edit_apply_plan(f.edit, compound, 2, (edit_selection){3, 3});
    ECHECK(r == EDIT_MORE || r == EDIT_SUSPENDED);
    ECHECK(ef_finish(f.edit, r) == EDIT_SUSPENDED);
    ECHECK(ej_info(f.j).frames == 1 && ej_info(f.j).finals == 0);
    unchanged(f.edit, old, EDIT_OPEN);
    ECHECK(journal_reconcile(f.j) == JOURNAL_OK);
    /* A peer finishes while the first owner still holds its group. */
    journal_command *peer;
    ECHECK(journal_command_begin(f.j, EDIT_TEST_PEER, (journal_member_claim){0},
                                 JOURNAL_REC_INSERT, sizeof(uint64_t) + 1, &peer) == JOURNAL_OK);
    uint8_t *p = journal_command_payload(peer);
    memset(p, 0, sizeof(uint64_t));
    p[sizeof(uint64_t)] = 'p';
    journal_request *req = journal_command_final(peer);
    ECHECK(journal_request_result(req).publication == JOURNAL_VISIBLE);
    journal_request_release(req);
    ej_refuse_member(f.j, JOURNAL_WAIT);
    ECHECK(ef_finish(f.edit, edit_continue(f.edit, OS_DEADLINE_NEVER)) == EDIT_OK);
    ef_submit(f.edit);
    ECHECK(ej_info(f.j).deletes == 1 && ej_info(f.j).inserts == 3);
    journal_text(f.j, seed, 2, (const uint8_t *)"XbY", 3);
    uint8_t peer_text;
    ECHECK(ej_read(f.j, EDIT_TEST_PEER, NULL, 0, &peer_text, 1) == 1 && peer_text == 'p');
    ef_close(&f);
}

static uint64_t type(edit_buffer *b, uint64_t off, uint64_t time)
{
    ECHECK(edit_replace(b, EDIT_TYPE, (edit_splice){off, 0, key, 1}, time) == EDIT_OK);
    ef_submit(b);
    return boundary(b, EDIT_IDLE).content_id;
}

static void t_bookmarks(void)
{
    edit_fixture f;
    ef_open(&f, NULL, 0, undo_default_cap_bytes(), small_journal());
    edit_save_boundary(f.edit, EDIT_SAVE_FORGOTTEN);
    edit_save_boundary(f.edit, EDIT_SAVE_FORGOTTEN);
    uint64_t cutoff = type(f.edit, 0, 0);
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    /* Simulate an ambiguous settlement: a key commits and FORGOTTEN
     * invalidates saved in this dispatch while the independent cutoff lives. */
    uint64_t later = type(f.edit, 1, 0);
    ECHECK(later != cutoff);
    edit_save_boundary(f.edit, EDIT_SAVE_FORGOTTEN);
    edit_save_boundary(f.edit, EDIT_SAVE_INSTALLED); /* verified durable install */
    replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id == cutoff);
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    edit_save_boundary(f.edit, EDIT_SAVE_RELEASED); /* definitive non-install */
    replay(f.edit, UNDO_REPLAY_REDO);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id == cutoff);
    /* While the save is in flight, replay to its boundary restores its ID,
     * not saved's. Once released, the boundary has no ID to restore. */
    replay(f.edit, UNDO_REPLAY_REDO);
    uint64_t flying = boundary(f.edit, EDIT_IDLE).content_id;
    ECHECK(flying != cutoff);
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id == cutoff);
    replay(f.edit, UNDO_REPLAY_REDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id == flying);
    type(f.edit, 2, 0);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id == flying);
    edit_save_boundary(f.edit, EDIT_SAVE_RELEASED);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id == cutoff);
    replay(f.edit, UNDO_REPLAY_REDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id != flying);
    replay(f.edit, UNDO_REPLAY_UNDO);
    /* A released cutoff leaves the saved bookmark where it was. */
    replay(f.edit, UNDO_REPLAY_REDO);
    uint64_t other = boundary(f.edit, EDIT_IDLE).content_id;
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    edit_save_boundary(f.edit, EDIT_SAVE_RELEASED);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id == cutoff);
    replay(f.edit, UNDO_REPLAY_REDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id != other);
    replay(f.edit, UNDO_REPLAY_UNDO);
    edit_save_boundary(f.edit, EDIT_SAVE_FORGOTTEN);
    replay(f.edit, UNDO_REPLAY_REDO);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id != cutoff);
    ef_close(&f);

    ef_open(&f, NULL, 0, undo_default_cap_bytes(), small_journal());
    const uint64_t burst_ns = UINT64_C(300000000); /* v1 undo.h:67 */
    type(f.edit, 0, 0);
    type(f.edit, 1, burst_ns);
    type(f.edit, 2, burst_ns - 1); /* backwards stamp splits */
    replay(f.edit, UNDO_REPLAY_UNDO);
    ef_text(f.edit, (const uint8_t *)"XX", 2);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id == 1);
    ef_text(f.edit, NULL, 0);
    ef_close(&f);
}

/* Two commands of one kind, then one undo: 1 group when they join. */
static void burst(edit_kind kind, edit_splice first, edit_splice second, uint64_t apart, bool joins)
{
    static const uint8_t text[] = "abcdefgh";
    edit_fixture f;
    ef_open(&f, text, 8, undo_default_cap_bytes(), small_journal());
    ECHECK(ef_finish(f.edit, edit_replace(f.edit, kind, first, 5)) == EDIT_OK);
    ef_submit(f.edit);
    ECHECK(edit_replace(f.edit, kind, second, 5 + apart) == EDIT_OK);
    ef_submit(f.edit);
    replay(f.edit, UNDO_REPLAY_UNDO);
    edit_boundary b = boundary(f.edit, EDIT_IDLE);
    ECHECK((b.content_id == 1) == joins);
    if (joins) ef_text(f.edit, text, 8);
    ef_close(&f);
}

static void t_bursts(void)
{
    const uint64_t window = UINT64_C(300000000); /* v1 undo.h:67 */
    for (uint64_t late = 0; late <= 1; late++) {
        burst(EDIT_TYPE, (edit_splice){3, 0, key, 2}, (edit_splice){5, 0, key, 1}, window + late, !late);
        burst(EDIT_DELETE_FORWARD, (edit_splice){3, 2, NULL, 0}, (edit_splice){3, 1, NULL, 0}, window + late, !late);
        burst(EDIT_BACKSPACE, (edit_splice){3, 2, NULL, 0}, (edit_splice){2, 1, NULL, 0}, window + late, !late);
    }
    burst(EDIT_TYPE, (edit_splice){3, 0, key, 2}, (edit_splice){3, 0, key, 1}, 0, false);
    burst(EDIT_DELETE_FORWARD, (edit_splice){3, 2, NULL, 0}, (edit_splice){2, 1, NULL, 0}, 0, false);
    burst(EDIT_BACKSPACE, (edit_splice){3, 2, NULL, 0}, (edit_splice){3, 1, NULL, 0}, 0, false);
    /* Typing over a selection is a compound replacement. */
    burst(EDIT_TYPE, (edit_splice){3, 2, key, 1}, (edit_splice){4, 0, key, 1}, 0, false);
}

static void t_selection_and_branch(void)
{
    edit_fixture f;
    ef_open(&f, seed, 2, undo_default_cap_bytes(), small_journal());
    edit_selection_state selection = {.active = {2, 0}, .mark = {0, 2}, .mark_kind = EDIT_MARK_SET};
    ECHECK(edit_select(f.edit, selection) == EDIT_OK);
    retry_compound(&f);
    edit_boundary published = boundary(f.edit, EDIT_IDLE);
    ECHECK(published.selection.mark.cursor == 1 && published.selection.mark.anchor == 3);
    uint64_t saved_branch = published.content_id;
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    edit_save_boundary(f.edit, EDIT_SAVE_INSTALLED);
    replay(f.edit, UNDO_REPLAY_UNDO);
    published = boundary(f.edit, EDIT_IDLE);
    ECHECK(published.selection.active.cursor == 2 && published.selection.active.anchor == 0);
    ECHECK(published.selection.mark.cursor == 1 && published.selection.mark.anchor == 2);
    uint64_t branch = type(f.edit, 0, 0);
    replay(f.edit, UNDO_REPLAY_UNDO);
    replay(f.edit, UNDO_REPLAY_REDO);
    uint64_t redo_id = boundary(f.edit, EDIT_IDLE).content_id;
    ECHECK(redo_id != branch && redo_id != saved_branch);
    ef_text(f.edit, (const uint8_t *)"Xab", 3);
    ef_close(&f);

    ef_open(&f, NULL, 0, undo_default_cap_bytes(), small_journal());
    type(f.edit, 0, 0);
    /* Even an empty explicit plan seals a preceding ordinary burst. */
    ECHECK(edit_apply_plan(f.edit, NULL, 0, (edit_selection){1, 1}) == EDIT_OK);
    type(f.edit, 1, 0);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ef_text(f.edit, key, 1);
    ef_close(&f);
}

static void t_eviction(void)
{
    edit_fixture f;
    /* One one-byte typing group, from the signed 32,768-group default. */
    size_t one = undo_default_cap_bytes() / 32768u;
    ef_open(&f, NULL, 0, one, small_journal());
    uint64_t cutoff = type(f.edit, 0, 0);
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    type(f.edit, 1, 0);
    const uint64_t separate = UINT64_C(300000001); /* one ns past v1's window */
    type(f.edit, 2, separate);
    edit_save_boundary(f.edit, EDIT_SAVE_INSTALLED);
    replay(f.edit, UNDO_REPLAY_UNDO);
    ef_text(f.edit, (const uint8_t *)"XX", 2);
    ECHECK(boundary(f.edit, EDIT_IDLE).content_id != cutoff);
    edit_boundary old = boundary(f.edit, EDIT_IDLE);
    ECHECK(edit_replay(f.edit, UNDO_REPLAY_UNDO, 0) == EDIT_OK);
    unchanged(f.edit, old, EDIT_IDLE);
    ef_close(&f);
}

int main(int argc, char **argv)
{
    const struct { const char *name; void (*run)(void); } cases[] = {
        {"refusals", t_refusals}, {"base", t_base}, {"conflict", t_conflict},
        {"A13-A19", t_counted}, {"E3", t_stream}, {"maintenance", t_maintenance},
        {"replay-refusal", t_replay_refusal}, {"stream-conflict", t_stream_conflict_and_repair},
        {"selection-branch", t_selection_and_branch}, {"eviction", t_eviction},
        {"MUST-FIX-2", t_trace}, {"fence", t_fence}, {"bookmarks-burst", t_bookmarks},
        {"bursts", t_bursts}, {"more", t_more}, {"one-record", t_one_record}, {"embargo", t_embargo}, {"embargo-limit", t_embargo_limit},
        {"embargo-external", t_embargo_external}, {"lost", t_lost},
        {"abort-order", t_abort_order}, {"source-coordinates", t_source_coordinates}
    };
    ECHECK(argc <= 2);
    size_t ran = 0;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        if (argc > 1 && strcmp(argv[1], cases[i].name) != 0) continue;
        cases[i].run();
        ECHECK(base_live == 0); /* every claim went back to base */
        printf("edit_test: %s passed\n", cases[i].name);
        ran++;
    }
    ECHECK(ran > 0);
    return EXIT_SUCCESS;
}
