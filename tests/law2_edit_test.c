/* Law 2 for edit: each row of the spec's proof table runs on the real tree,
 * log and journal writer inside its own window of the live release guard,
 * from ingress to the headless submit. Fixtures and maintenance are outside.
 * The other half of the last row (session leaf, layout, frame) is L5's. */
#include "journal_fixture.h"
#include "support/edit_fixture.h"

#include <sys/mman.h>

static size_t base_calls;
static bool refuse_base, tear_next;
os_err __real_os_vm_reserve(void **out, size_t len);
os_err __wrap_os_vm_reserve(void **out, size_t len)
{
    base_calls++;
    return refuse_base ? OS_E_NOMEM : __real_os_vm_reserve(out, len);
}
os_err __real_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done)
{
    if (tear_next) n /= 2;
    tear_next = false;
    return __real_os_file_pwrite_once(f, buf, n, off, done);
}

static size_t begun, aborted;
journal_err __real_journal_command_begin(journal *j, uint64_t owner, journal_member_claim c,
                                         journal_record_type type, size_t n, journal_command **out);
journal_err __wrap_journal_command_begin(journal *j, uint64_t owner, journal_member_claim c,
                                         journal_record_type type, size_t n, journal_command **out)
{
    begun++;
    return __real_journal_command_begin(j, owner, c, type, n, out);
}
void __real_journal_command_abort(journal_command *c);
void __wrap_journal_command_abort(journal_command *c)
{
    aborted++;
    __real_journal_command_abort(c);
}

static uint8_t original[PIECE_CHUNK + 1];
static uint8_t paste[3 * JOURNAL_LITERAL_LIMIT];
static rig writer;
static edit_fixture f, tab; /* a mapped file, and an untitled buffer not used yet */
static edit_map m;
static uint64_t source_key;

static bool trusted(void *ctx, const piece_backing *b) { return b->ctx == ctx; }

static void done(edit_buffer *b, edit_result r)
{
    /* The host's loop: one service opportunity at a time. */
    while (r == EDIT_MORE || r == EDIT_SUSPENDED) {
        if (r == EDIT_SUSPENDED) ECHECK(journal_reconcile(writer.j) == JOURNAL_OK);
        r = edit_continue(b, 0);
    }
    ECHECK(r == EDIT_OK);
    ef_submit(b);
}

static void row_input(void)
{
    edit_boundary b;
    ECHECK(edit_read(f.edit, &b) == EDIT_IDLE);
    ECHECK(edit_select(f.edit, (edit_selection_state){.active = {1, 1}, .mark = {0, 2},
                                                      .mark_kind = EDIT_MARK_SET}) == EDIT_OK);
    ECHECK(edit_select(f.edit, (edit_selection_state){.active = {UINT64_MAX, 0}}) == EDIT_RANGE);
    ECHECK(edit_replace(f.edit, EDIT_DELETE_FORWARD, (edit_splice){0, UINT64_MAX, NULL, 0}, 0) == EDIT_RANGE);
}

static void row_typing(void) /* joined, across a new group, then both deletes */
{
    for (uint64_t i = 0; i < 100; i++)
        done(f.edit, edit_replace(f.edit, EDIT_TYPE, (edit_splice){i, 0, paste, 1}, i * UINT64_C(200000001)));
    for (uint64_t i = 100; i > 60; i--)
        done(f.edit, edit_replace(f.edit, EDIT_BACKSPACE, (edit_splice){i - 1, 1, NULL, 0}, 0));
    for (uint64_t i = 0; i < 40; i++)
        done(f.edit, edit_replace(f.edit, EDIT_DELETE_FORWARD, (edit_splice){0, 1, NULL, 0}, 0));
}

static void row_compound(void) /* a paste over a selection, and a plan too large for the inline slots */
{
    const edit_splice over = {7, 5000, paste, sizeof paste};
    done(f.edit, edit_apply_plan(f.edit, &over, 1, (edit_selection){0}));
    const edit_splice plan[] = {{0, 24, NULL, 0}, {100, 40, paste, 9}, {30000, 30000, NULL, 0}};
    done(f.edit, edit_apply_plan(f.edit, plan, 3, (edit_selection){0}));
}

static void row_replay(void)
{
    for (size_t i = 0; i < 2; i++) done(f.edit, edit_replay(f.edit, UNDO_REPLAY_UNDO, 0));
    for (size_t i = 0; i < 2; i++) done(f.edit, edit_replay(f.edit, UNDO_REPLAY_REDO, 0));
}

static void row_append(void) /* torn members and finals, repaired */
{
    tear_next = true;
    done(f.edit, edit_replace(f.edit, EDIT_TYPE, (edit_splice){0, 0, paste, 1}, 0));
    edit_result r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
    done(f.edit, r);
    for (r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0); r != EDIT_OK; r = edit_continue(f.edit, 0)) {
        if (r == EDIT_SUSPENDED) ECHECK(journal_reconcile(writer.j) == JOURNAL_OK);
        tear_next = true;
    }
    tear_next = false;
    ef_submit(f.edit);
}

static void row_embargo(void) /* A38: a group begun by reference is sent again by value */
{
    const edit_splice cut[] = {{40000, 100, NULL, 0}, {20000, 100, NULL, 0}};
    done(f.edit, edit_apply_plan(f.edit, cut, 2, (edit_selection){0}));
    size_t begins = begun, aborts = aborted;
    edit_result r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
    while (begun == begins) r = edit_continue(f.edit, 0);
    journal_capture_info info;
    journal_cutoff *cut_off;
    ECHECK(journal_capture(writer.j, EDIT_TEST_PEER, source_key, 2, &info, &cut_off) == JOURNAL_OK);
    done(f.edit, r);
    ECHECK(begun == begins + 2 && aborted == aborts + 1);
    journal_cutoff_release(cut_off);
}

static void row_refused(void) /* an exact base claim, then the same paste */
{
    const edit_splice big = {0, 0, original, sizeof original}; /* no local ADD chunk holds it */
    refuse_base = true;
    ECHECK(edit_apply_plan(f.edit, &big, 1, (edit_selection){0}) == EDIT_NOMEM);
    refuse_base = false;
    done(f.edit, edit_apply_plan(f.edit, &big, 1, (edit_selection){0}));
}

static void row_tab(void) /* the first key of a cold buffer */
{
    size_t before = base_calls;
    done(tab.edit, edit_replace(tab.edit, EDIT_TYPE, (edit_splice){0, 0, paste, 1}, 0));
    ECHECK(base_calls > before);
}

static void row_publication(void)
{
    edit_change change;
    edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
    done(f.edit, edit_replace(f.edit, EDIT_TYPE, (edit_splice){0, 0, paste, 1}, 0));
    edit_save_boundary(f.edit, EDIT_SAVE_INSTALLED);
    done(f.edit, edit_replay(f.edit, UNDO_REPLAY_UNDO, 0));
    edit_save_boundary(f.edit, EDIT_SAVE_FORGOTTEN);
    ECHECK(!edit_take_change(f.edit, &change));
}

int main(void)
{
    for (size_t i = 0; i < sizeof original; i++) original[i] = (uint8_t)(i * 7 + i / 251);
    work_pool *pool = fixture_pool();
    int fd = memfd_create("law2-edit", MFD_CLOEXEC);
    REQUIRE(fd >= 0);
    rig_open_fd(&writer, pool, fd, 0);
    REQUIRE(rig_owner(&writer) == EDIT_TEST_OWNER && rig_owner(&writer) == EDIT_TEST_PEER);
    journal_generation g = {.key = 1, .identity = {.volume = 1, .size = sizeof original},
                            .prefix_len = JOURNAL_PREFIX_BYTES,
                            .location = (const uint8_t *)"/f", .location_len = 2};
    journal_request *q;
    REQUIRE(journal_source_key(writer.j, &g, &source_key, &q) == JOURNAL_OK);
    journal_request_release(q);
    em_open(&f, &m, original, sizeof original, source_key, writer.j, trusted);
    ef_open_as(&tab, EDIT_TEST_PEER, NULL, 0, undo_default_cap_bytes(), writer.j);

    static const struct { const char *name; void (*run)(void); } rows[] = {
        {"input, read, select, checked plan", row_input},
        {"typing and both deletes", row_typing},
        {"paste and compound", row_compound},
        {"undo and redo, one slice a call", row_replay},
        {"torn appends and repair", row_append},
        {"restore after an embargo", row_embargo},
        {"refused base claim, then success", row_refused},
        {"cold tab", row_tab},
        {"publication and save events", row_publication},
    };
    bool live = true;
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        size_t before = base_calls, other;
        bool active = base_malloc_guard_active();
        base_malloc_guard_begin();
        rows[i].run();
        size_t count = base_malloc_guard_end(&other);
        active &= base_malloc_guard_active();
        printf("law2_edit_test: %-36s active=%d count=%zu other=%zu base claims=%zu\n",
               rows[i].name, (int)active, count, other, base_calls - before);
        live &= active && count == 0;
    }
    ef_release(&f);
    em_close(&m);
    ef_release(&tab);
    rig_close(&writer);
    work_pool_shutdown(pool);
    free(pool);
    return live ? EXIT_SUCCESS : EXIT_FAILURE;
}
