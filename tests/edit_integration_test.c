/* Edit over real files opened by the file module: a mapped file that changes
 * under a command, typing in a line longer than every bound, and a reader that
 * keeps an old snapshot. */
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "support/edit_fixture.h"

#include "cmd/cmd.h"
#include "file/file.h"
#include "piece/piece_test.h"

enum { FILE_BYTES = 3 * PIECE_CHUNK / 2 };
static uint8_t disk[FILE_BYTES];
static const uint8_t ink[8192] = {'i', 'n', 'k'};
static work_pool pool;
static piece_reserve *reserve;
static char path[128], other[136];

static file f;
static piece_tree *tree;
static edit_buffer *edit;

static void message(const work_msg *m, void *ud)
{
    file_msg ignored;
    (void)ud;
    (void)file_msg_decode(m, &ignored);
}

static void settle(void)
{
    (void)work_mailbox_drain(&pool, message, NULL);
    os_sleep_ns(20000);
}

static void put(const char *at, const void *bytes, size_t n)
{
    int fd = open(at, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    ECHECK(fd >= 0 && write(fd, bytes, n) == (ssize_t)n && close(fd) == 0);
}

/* Mapped whatever its size. */
static void begin_on(const void *bytes, size_t n)
{
    put(path, bytes, n);
    memset(&f, 0, sizeof f);
    ECHECK(file_open_begin(&f, &pool, path, &(file_open_opts){.copy_threshold = 1}) == FILE_OK);
    while (!file_open_ready(&f)) settle();
    ECHECK(file_open_mode(&f) == FILE_MODE_MMAP && file_open_tree(&f, reserve, &tree) == FILE_OK);
    ECHECK(edit_create(&edit, tree, undo_default_cap_bytes(), file_backing_validate) == EDIT_OK);
}

static void end(void)
{
    edit_destroy(edit);
    file_close_begin(&f);
    while (!file_close_ready(&f)) settle();
    file_close_finish(&f);
    ECHECK(unlink(path) == 0);
}

/* ---- a mapped file changes under a command ---- */
typedef enum change { TRUNCATED, REWRITTEN, RENAMED_OVER, CHANGES } change;
typedef enum doing { TYPING, PLAN, UNDO, DOINGS } doing;

static void change_file(change how)
{
    struct stat old;
    ECHECK(stat(path, &old) == 0);
    switch (how) {
    case TRUNCATED: ECHECK(truncate(path, 5000) == 0); return;
    case REWRITTEN: {
        /* Other bytes, the same size and mtime. */
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        ECHECK(fd >= 0 && pwrite(fd, ink, sizeof ink, 40000) == (ssize_t)sizeof ink);
        const struct timespec times[2] = {old.st_atim, old.st_mtim};
        ECHECK(futimens(fd, times) == 0 && close(fd) == 0);
        return;
    }
    case RENAMED_OVER: /* only the ctime moves: file.h refuses that too */
        put(other, ink, sizeof ink);
        ECHECK(rename(other, path) == 0);
        return;
    case CHANGES: break;
    }
    abort();
}

static edit_result start(doing what, edit_change *c)
{
    static const edit_splice plan[] = {{40000, 9000, ink, 5000}, {100, 24, NULL, 0}};
    switch (what) {
    case TYPING: return edit_replace(edit, EDIT_TYPE, (edit_splice){7, 0, ink, 1}, 0, c);
    case PLAN: return edit_apply_plan(edit, plan, 2, (edit_selection){0}, c);
    case UNDO: return edit_replay(edit, UNDO_REPLAY_UNDO, c);
    case DOINGS: break;
    }
    abort();
}

static void t_file_changes(void)
{
    for (change how = 0; how < CHANGES; how++)
    for (doing what = 0; what < DOINGS; what++) {
        edit_change c;
        begin_on(disk, sizeof disk);
        if (what == UNDO) ECHECK(start(PLAN, &c) == EDIT_OK);
        ECHECK(edit_select(edit, (edit_selection_state){.active = {9, 3}, .mark = {50, 60},
                                                        .mark_kind = EDIT_MARK_SET}) == EDIT_OK);
        edit_boundary old = edit_read(edit);
        uint64_t add = piece_add_length(tree);
        change_file(how);
        /* Twice: refused again, not half undone. */
        for (int i = 0; i < 2; i++) {
            ECHECK(start(what, &c) == EDIT_CONFLICT && !c.revision);
            edit_boundary now = edit_read(edit);
            ECHECK(now.snapshot == old.snapshot && now.revision == old.revision && now.content_id == old.content_id);
            ECHECK(!memcmp(&now.selection.active, &old.selection.active, sizeof old.selection.active) &&
                   !memcmp(&now.selection.mark, &old.selection.mark, sizeof old.selection.mark) &&
                   now.selection.mark_kind == old.selection.mark_kind);
            ECHECK(piece_add_length(tree) == add);
        }
        end();
    }
}

/* ---- typing in a line longer than every bound ---- */

/* (P) More than the largest bound any reader of text has: 1 MiB, of a file's
 * prefix and of an L5 frame. The others: 64 KiB chunk and indent prefix,
 * 16 KiB of an editing key and of L5's line scan, 8 KiB of blanks, 4 KiB of a
 * cluster. */
enum { SIDE = (1 << 20) + PIECE_CHUNK + 1, LINE = 2 * SIDE };
_Static_assert(SIDE > FILE_PREFIX_MAX && SIDE > CMD_EDIT_BYTES &&
               SIDE > INDENT_PREFIX_BYTES && SIDE > INDENT_BLANK_BYTES && SIDE > CMD_CLUSTER_BYTES, "a long side");

static void seek_to(void *it, uint64_t off)
{
    piece_iter_init(it, piece_snapshot_view(edit_read(edit).snapshot), off);
}
static size_t next_run(void *it, const uint8_t **p) { return piece_iter_next(it, p); }

typedef enum typed { ENTER, LETTER, BRACE, TAB, BACKSPACE, DELETE, WORD_BACKSPACE, WORD_DELETE, TYPED } typed;

static cmd_edit answer(typed key, const cmd_place *at, cmd_scratch *scratch)
{
    switch (key) {
    case ENTER: return cmd_newline(at, scratch);
    case LETTER: return cmd_insert(at, (const uint8_t *)"q", 1);
    case BRACE: return cmd_insert(at, (const uint8_t *)"}", 1);
    case TAB: return cmd_tab(at, scratch);
    case BACKSPACE: return cmd_backspace(at);
    case DELETE: return cmd_delete(at);
    case WORD_BACKSPACE: return cmd_word_delete(at, at->caret - 5);
    case WORD_DELETE: return cmd_word_delete(at, at->caret + 5);
    case TYPED: break;
    }
    abort();
}

static void t_long_line(void)
{
    static uint8_t line[LINE], want[LINE + 64 * TYPED];
    static cmd_scratch scratch;
    /* What the line is made of: letters, letters after an indentation, blanks. */
    for (int made = 0; made < 3; made++) {
        memset(line, made == 2 ? ' ' : 'w', sizeof line);
        if (made == 1) memset(line, ' ', 4);
        begin_on(line, sizeof line);
        memcpy(want, line, sizeof line);
        size_t n = sizeof line;
        for (int known = 0; known <= 1; known++)
        for (typed key = 0; key < TYPED; key++) {
            piece_iter it;
            indent_text text = {seek_to, next_run, &it, n};
            cmd_place at = {.text = &text, .caret = SIDE, .mark = SIDE, .line_start = known ? 0 : SIDE,
                            .style = {INDENT_SPACES, INDENT_LF, 4}};
            cmd_edit e = answer(key, &at, &scratch);
            ECHECK(e.kind == CMD_EDIT_SPLICE && (e.length || e.remove));
            if (key == ENTER) {
                /* Always a line break. The indentation comes with it where
                 * the line's start is known and its blanks are in bound. */
                bool indented = known && made == 1;
                ECHECK(e.off == SIDE && !e.remove && e.length == (indented ? 5 : 1) && e.bytes[0] == '\n');
                ECHECK(!indented || !memcmp(e.bytes, "\n    ", 5));
            }
            edit_splice splice = {e.off, e.remove, e.bytes, e.length};
            memmove(want + e.off + e.length, want + e.off + e.remove, n - e.off - e.remove);
            if (e.length) memcpy(want + e.off, e.bytes, e.length);
            n = n - (size_t)e.remove + e.length;
            ef_plan(edit, &splice, 1, (edit_selection){e.caret, e.mark});
            ef_text(edit, want, n);
            /* One undo takes it back, so every key meets the long line. */
            ef_undo(edit);
            ef_text(edit, line, sizeof line);
            memcpy(want, line, sizeof line);
            n = sizeof line;
        }
        end();
    }
}

/* ---- the host's maintenance beside a slow reader ---- */
static size_t settle_maintenance(void)
{
    /* app_buffers.c: one reclaim step, one root-to-leaf walk, one record. */
    size_t slices = 0;
    for (bool more = true; more; slices++) {
        ECHECK(edit_maintain(edit, 1, PIECE_MAX_HEIGHT + 1, 1, &more) == EDIT_OK);
        ECHECK(slices < 10000); /* (G) a stop for a report that never settles */
    }
    /* Quiet is true: unbounded budgets find nothing left. */
    size_t live = piece_test_measure(tree).live_slots;
    bool more;
    ECHECK(edit_maintain(edit, SIZE_MAX, SIZE_MAX, 0, &more) == EDIT_OK && !more);
    ECHECK(piece_test_measure(tree).live_slots == live);
    return slices;
}

static void t_slow_reader(void)
{
    enum { chunks = (FILE_BYTES + PIECE_CHUNK - 1) / PIECE_CHUNK, keys = 200 };
    begin_on(disk, sizeof disk);
    const piece_backing *backing = piece_view_backing(piece_tree_view(tree));
    uint32_t counts[chunks];
    ECHECK(piece_lines_count(backing, 0, counts, chunks));
    ECHECK(piece_lines_adopt(tree, backing->fault, 0, counts, chunks));
    size_t cold = settle_maintenance();

    piece_snapshot *slow = piece_snapshot_retain(edit_read(edit).snapshot);
    size_t most = 0;
    for (uint64_t i = 0; i < keys; i++) {
        /* Keys far apart, so each is a piece and a group of its own. */
        ef_key(edit, EDIT_TYPE, (edit_splice){i * 400, 0, (const uint8_t *)"k", 1}, i * UINT64_C(1000000000));
        size_t slices = settle_maintenance();
        if (slices > most) most = slices;
    }
    for (int i = 0; i < 20; i++) ef_undo(edit);
    size_t idle = settle_maintenance();
    /* It works no longer than a tree without a reader, and then is quiet. */
    ECHECK(settle_maintenance() <= 2);
    piece_iter it;
    piece_iter_init(&it, piece_snapshot_view(slow), 0);
    const uint8_t *run;
    size_t at = 0;
    for (size_t k; (k = piece_iter_next(&it, &run)); at += k) ECHECK(!memcmp(run, disk + at, k));
    ECHECK(at == sizeof disk);
    size_t kept = piece_test_measure(tree).live_slots;
    piece_snapshot_release(slow);
    size_t after = settle_maintenance();
    ECHECK(piece_test_measure(tree).live_slots < kept); /* its nodes went with it */
    printf("edit_integration_test: maintenance slices: %zu cold, at most %zu a key, %zu after undos, %zu after the reader\n",
           cold, most, idle, after);
    end();
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } cases[] = {
        {"file-changes", t_file_changes}, {"long-line", t_long_line}, {"slow-reader", t_slow_reader},
    };
    ECHECK(argc <= 2);
    (void)mkdir("build", 0777);
    ECHECK(snprintf(path, sizeof path, "build/edit_integration_test.%ld", (long)getpid()) < (int)sizeof path);
    ECHECK(snprintf(other, sizeof other, "%s.new", path) < (int)sizeof other);
    for (size_t i = 0; i < sizeof disk; i++) disk[i] = (uint8_t)(i * 7 + i / 251);
    ECHECK(work_pool_init(&pool, 1, 0) == 0);
    ECHECK(piece_reserve_create(&reserve) == PIECE_OK);
    size_t ran = 0;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        if (argc > 1 && strcmp(argv[1], cases[i].name) != 0) continue;
        cases[i].run();
        printf("edit_integration_test: %s passed\n", cases[i].name);
        ran++;
    }
    ECHECK(ran > 0);
    piece_reserve_destroy(reserve);
    work_pool_shutdown(&pool);
    return 0;
}
