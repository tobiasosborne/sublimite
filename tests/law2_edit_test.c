/* Law 2 for edit: each row runs on the real tree, log and mapped file, with
 * file's own validator, inside its own window of the live release guard.
 * Fixtures and maintenance are outside. */
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "support/edit_fixture.h"

#include "base/base.h"
#include "cmd/cmd.h"
#include "file/file.h"

static size_t base_calls;
static bool refuse_base;
os_err __real_os_vm_reserve(void **out, size_t len);
os_err __wrap_os_vm_reserve(void **out, size_t len);
os_err __wrap_os_vm_reserve(void **out, size_t len)
{
    base_calls++;
    return refuse_base ? OS_E_NOMEM : __real_os_vm_reserve(out, len);
}

static uint8_t original[PIECE_CHUNK + 1];
static uint8_t paste[12000];
static edit_buffer *edit; /* a mapped file */
static edit_fixture tab;  /* an untitled buffer not used yet */

static void row_input(void)
{
    edit_change c;
    ECHECK(edit_read(edit).revision == 0);
    ECHECK(edit_select(edit, (edit_selection_state){.active = {1, 1}, .mark = {0, 2},
                                                    .mark_kind = EDIT_MARK_SET}) == EDIT_OK);
    ECHECK(edit_select(edit, (edit_selection_state){.active = {UINT64_MAX, 0}}) == EDIT_RANGE);
    ECHECK(edit_replace(edit, EDIT_DELETE_FORWARD, (edit_splice){0, UINT64_MAX, NULL, 0}, 0, &c) == EDIT_RANGE);
}

static void row_typing(void) /* joined, across a new step, then both deletes */
{
    for (uint64_t i = 0; i < 100; i++)
        ef_key(edit, EDIT_TYPE, (edit_splice){i, 0, paste, 1}, i * UINT64_C(200000001));
    for (uint64_t i = 100; i > 60; i--) ef_key(edit, EDIT_BACKSPACE, (edit_splice){i - 1, 1, NULL, 0}, 0);
    for (uint64_t i = 0; i < 40; i++) ef_key(edit, EDIT_DELETE_FORWARD, (edit_splice){0, 1, NULL, 0}, 0);
}

static void seek_to(void *it, uint64_t off)
{
    piece_iter_init(it, piece_snapshot_view(edit_read(edit).snapshot), off);
}
static size_t next_run(void *it, const uint8_t **p) { return piece_iter_next(it, p); }

static void row_long_line(void) /* the file is one line, longer than every bound of an editing key */
{
    static cmd_scratch scratch;
    for (int key = 0; key < 6; key++) {
        piece_iter it;
        indent_text text = {seek_to, next_run, &it, piece_length(piece_snapshot_view(edit_read(edit).snapshot))};
        cmd_place at = {.text = &text, .caret = 30000, .mark = 30000, .line_start = key & 1 ? 30000 : 0,
                        .style = {INDENT_SPACES, INDENT_LF, 4}};
        cmd_edit e = key < 2 ? cmd_newline(&at, &scratch) : key == 2 ? cmd_insert(&at, paste, 1) :
                     key == 3 ? cmd_tab(&at, &scratch) : key == 4 ? cmd_backspace(&at) : cmd_delete(&at);
        ECHECK(e.kind == CMD_EDIT_SPLICE && (key > 1 || e.bytes[0] == '\n'));
        const edit_splice one = {e.off, e.remove, e.bytes, e.length};
        ef_plan(edit, &one, 1, (edit_selection){e.caret, e.mark});
        ef_undo(edit); /* one line again */
    }
}

static void row_compound(void) /* a paste over a selection, and several splices */
{
    const edit_splice over = {7, 5000, paste, sizeof paste};
    ef_plan(edit, &over, 1, (edit_selection){0});
    const edit_splice plan[] = {{0, 24, NULL, 0}, {100, 40, paste, 9}, {30000, 30000, NULL, 0}};
    ef_plan(edit, plan, 3, (edit_selection){0});
}

static void row_replay(void)
{
    for (size_t i = 0; i < 2; i++) ef_undo(edit);
    for (size_t i = 0; i < 2; i++) ef_redo(edit);
}

static void row_refused(void) /* an exact base claim, then the same paste */
{
    const edit_splice big = {0, 0, original, sizeof original}; /* no local ADD chunk holds it */
    edit_change c;
    refuse_base = true;
    ECHECK(edit_apply_plan(edit, &big, 1, (edit_selection){0}, &c) == EDIT_NOMEM);
    refuse_base = false;
    ef_plan(edit, &big, 1, (edit_selection){0});
}

static void row_tab(void) /* the first key of a cold buffer */
{
    size_t before = base_calls;
    ef_key(tab.edit, EDIT_TYPE, (edit_splice){0, 0, paste, 1}, 0);
    ECHECK(base_calls > before);
}

static void row_save(void)
{
    edit_save_boundary(edit, EDIT_SAVE_CAPTURED);
    ef_key(edit, EDIT_TYPE, (edit_splice){0, 0, paste, 1}, 0);
    edit_save_boundary(edit, EDIT_SAVE_INSTALLED);
    ef_undo(edit);
    edit_save_boundary(edit, EDIT_SAVE_CAPTURED);
    edit_save_boundary(edit, EDIT_SAVE_RELEASED);
}

static void message(const work_msg *m, void *ud)
{
    file_msg ignored;
    (void)ud;
    (void)file_msg_decode(m, &ignored);
}

int main(void)
{
    static work_pool pool;
    static file f;
    char path[128];
    for (size_t i = 0; i < sizeof original; i++) original[i] = (uint8_t)(i * 7 + i / 251) | 0x20; /* no line break */
    memset(paste, 'p', sizeof paste);
    (void)mkdir("build", 0777);
    ECHECK(snprintf(path, sizeof path, "build/law2_edit_test.%ld", (long)getpid()) < (int)sizeof path);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    ECHECK(fd >= 0 && write(fd, original, sizeof original) == (ssize_t)sizeof original && close(fd) == 0);
    ECHECK(work_pool_init(&pool, 1, 0) == 0);
    ef_open(&tab, NULL, 0, undo_default_cap_bytes());
    piece_tree *tree;
    ECHECK(file_open_begin(&f, &pool, path, &(file_open_opts){.copy_threshold = 1}) == FILE_OK);
    while (!file_open_ready(&f)) {
        (void)work_mailbox_drain(&pool, message, NULL);
        os_sleep_ns(20000);
    }
    ECHECK(file_open_mode(&f) == FILE_MODE_MMAP && file_open_tree(&f, tab.reserve, &tree) == FILE_OK);
    ECHECK(edit_create(&edit, tree, undo_default_cap_bytes(), file_backing_validate) == EDIT_OK);

    static const struct { const char *name; void (*run)(void); } rows[] = {
        {"read, select, refused ranges", row_input},
        {"typing and both deletes", row_typing},
        {"keys in a line past every bound", row_long_line},
        {"paste and compound", row_compound},
        {"undo and redo", row_replay},
        {"refused base claim, then success", row_refused},
        {"cold tab", row_tab},
        {"a save's events and a key between", row_save},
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
    edit_destroy(edit);
    file_close_begin(&f);
    while (!file_close_ready(&f)) {
        (void)work_mailbox_drain(&pool, message, NULL);
        os_sleep_ns(20000);
    }
    file_close_finish(&f);
    ECHECK(unlink(path) == 0);
    ef_close(&tab);
    work_pool_shutdown(&pool);
    return live ? EXIT_SUCCESS : EXIT_FAILURE;
}
