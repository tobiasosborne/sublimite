/* Law 2 for edit: each row of the spec's proof table runs on the real tree,
 * log, journal writer and mapped file, with file's own validator, inside its own window of the live release guard,
 * from ingress to the headless submit. Fixtures and maintenance are outside.
 * The other half of the last row (session leaf, layout, frame) is L5's. */
#include "support/edit_named.h"

#include "cmd/cmd.h"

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
static session s;
static named f, tab; /* a mapped file, and an untitled buffer not used yet */

static void done(edit_buffer *b, edit_result r) { named_do(&s, &(named){.edit = b}, r); }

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

static void seek_to(void *it, uint64_t off)
{
    edit_boundary b;
    (void)edit_read(f.edit, &b);
    piece_iter_init(it, piece_snapshot_view(b.snapshot), off);
}
static size_t next_run(void *it, const uint8_t **p) { return piece_iter_next(it, p); }

static void row_long_line(void) /* the file is one line, longer than every bound of an editing key */
{
    static cmd_scratch scratch;
    for (int key = 0; key < 6; key++) {
        edit_boundary b;
        piece_iter it;
        (void)edit_read(f.edit, &b);
        indent_text text = {seek_to, next_run, &it, piece_length(piece_snapshot_view(b.snapshot))};
        cmd_place at = {.text = &text, .caret = 30000, .mark = 30000, .line_start = key & 1 ? 30000 : 0,
                        .style = {INDENT_SPACES, INDENT_LF, 4}};
        cmd_edit e = key < 2 ? cmd_newline(&at, &scratch) : key == 2 ? cmd_insert(&at, paste, 1) :
                     key == 3 ? cmd_tab(&at, &scratch) : key == 4 ? cmd_backspace(&at) : cmd_delete(&at);
        ECHECK(e.kind == CMD_EDIT_SPLICE && (key > 1 || e.bytes[0] == '\n'));
        const edit_splice one = {e.off, e.remove, e.bytes, e.length};
        done(f.edit, edit_apply_plan(f.edit, &one, 1, (edit_selection){e.caret, e.mark}));
        done(f.edit, edit_replay(f.edit, UNDO_REPLAY_UNDO, 0)); /* one line again */
    }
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
        if (r == EDIT_SUSPENDED) ECHECK(journal_reconcile(s.r.j) == JOURNAL_OK);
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
    ECHECK(named_embargo(&s, tab.owner, f.source) == JOURNAL_OK);
    done(f.edit, r);
    ECHECK(begun == begins + 2 && aborted == aborts + 1);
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
    for (size_t i = 0; i < sizeof original; i++) original[i] = (uint8_t)(i * 7 + i / 251) | 0x20; /* no line break */
    work_pool *pool = fixture_pool();
    piece_reserve *reserve;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    place where = place_new();
    char path[256];
    REQUIRE(snprintf(path, sizeof path, "%s/text", where.dir) < (int)sizeof path);
    put_file(path, original, sizeof original);
    session_start(&s, pool, reserve, where.path, 0);
    named_file(&s, &f, path);
    named_untitled(&s, &tab);

    static const struct { const char *name; void (*run)(void); } rows[] = {
        {"input, read, select, checked plan", row_input},
        {"typing and both deletes", row_typing},
        {"keys in a line past every bound", row_long_line},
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
    named_close(&s, &f);
    named_close(&s, &tab);
    session_close(&s);
    place_remove(&where);
    piece_reserve_destroy(reserve);
    work_pool_shutdown(pool);
    free(pool);
    return live ? EXIT_SUCCESS : EXIT_FAILURE;
}
