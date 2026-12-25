/* Edit on a named journal over real files (v2-0fv.31): the cases no kill is
 * needed for. A mapped file that changes under a command, a final repaired
 * after its file is gone, undo branches across real saves, a key beside a
 * long command, typing in a line longer than every bound, and a reader that
 * keeps an old snapshot. What a restart finds is asked of journal_recover. */
#include "support/edit_named.h"

#include "cmd/cmd.h"
#include "piece/piece_test.h"

/* (G) Bytes the suite may write, journals and files together. */
#define WRITE_CAP ((uint64_t)48 << 20)
static uint64_t written;
static void wrote(size_t n) { REQUIRE((written += n) <= WRITE_CAP); }

/* ---- faults ---- */
static bool tear_next;
os_err __real_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    if (tear_next) n /= 2;
    tear_next = false;
    wrote(n);
    return __real_os_file_pwrite_once(f, b, n, at, did);
}
static size_t validations;
bool __real_file_backing_validate(void *ctx, const piece_backing *b);
bool __wrap_file_backing_validate(void *ctx, const piece_backing *b);
bool __wrap_file_backing_validate(void *ctx, const piece_backing *b)
{
    validations++;
    return __real_file_backing_validate(ctx, b);
}

/* ---- one session: A over a file or untitled, B untitled ---- */
enum { FILE_BYTES = 3 * PIECE_CHUNK / 2 };
static uint8_t disk[FILE_BYTES];
static const uint8_t ink[2 * JOURNAL_LITERAL_LIMIT] = {'i', 'n', 'k'};
static work_pool *pool;
static piece_reserve *reserve;
static place where;
static char path[256];
static session s;
static named a, b;

static void begin(void)
{
    where = place_new();
    REQUIRE(snprintf(path, sizeof path, "%s/text", where.dir) < (int)sizeof path);
    session_start(&s, pool, reserve, where.path, 0);
}

static void begin_on(const void *bytes, size_t n)
{
    begin();
    put_file(path, bytes, n);
    wrote(n);
    named_file(&s, &a, path);
    named_untitled(&s, &b);
}

/* The process is gone; another one starts. The old owners' ids stay in a, b. */
static void restart(session *next)
{
    session_start(next, pool, reserve, where.path, 0);
}

static void end(void)
{
    named_close(&s, &a);
    if (b.edit) named_close(&s, &b);
    session_close(&s);
    place_remove(&where);
}

static unsigned whole(uint64_t owner)
{
    image im;
    image_read(&im, s.r.fd);
    unsigned n = image_commands(&im, owner);
    image_free(&im);
    return n;
}

static unsigned records(uint64_t owner)
{
    image im;
    image_read(&im, s.r.fd);
    size_t at = 0;
    uint64_t seq = 0;
    unsigned n = 0;
    journal_frame f;
    while (image_next(&im, &at, &seq, &f)) n += f.buffer_id == owner;
    image_free(&im);
    return n;
}

static edit_boundary at_rest(const named *x)
{
    edit_boundary e;
    REQUIRE(edit_read(x->edit, &e) == EDIT_IDLE);
    return e;
}

static void press(named *x, uint64_t off, uint8_t ch, uint64_t when)
{
    named_do(&s, x, edit_replace(x->edit, EDIT_TYPE, (edit_splice){off, 0, &ch, 1}, when));
}

/* ---- a mapped file changes under a command ---- */
typedef enum change { TRUNCATED, REWRITTEN, RENAMED_OVER, CHANGES } change;
typedef enum doing { TYPING, PLAN, UNDO_BY_REFERENCE, UNDO_BY_VALUE, DOINGS } doing;

static void change_file(change how)
{
    struct stat old;
    REQUIRE(stat(path, &old) == 0);
    switch (how) {
    case TRUNCATED: REQUIRE(truncate(path, 5000) == 0); return;
    case REWRITTEN: {
        /* Other bytes, the same size and mtime. */
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        REQUIRE(fd >= 0 && pwrite(fd, ink, sizeof ink, 40000) == (ssize_t)sizeof ink);
        const struct timespec times[2] = {old.st_atim, old.st_mtim};
        REQUIRE(futimens(fd, times) == 0 && close(fd) == 0);
        return;
    }
    case RENAMED_OVER: put_foreign(path, ink, sizeof ink); return; /* only the ctime moves: file.h refuses that too */
    case CHANGES: break;
    }
    abort();
}

static edit_result doing_starts(doing what)
{
    static const edit_splice plan[] = {{40000, 9000, ink, 5000}, {100, 24, NULL, 0}};
    switch (what) {
    case TYPING: return edit_replace(a.edit, EDIT_TYPE, (edit_splice){7, 0, ink, 1}, 0);
    case PLAN: return edit_apply_plan(a.edit, plan, 2, (edit_selection){0});
    case UNDO_BY_REFERENCE:
    case UNDO_BY_VALUE: return edit_replay(a.edit, UNDO_REPLAY_UNDO, 0);
    case DOINGS: break;
    }
    abort();
}

static void t_file_changes(void)
{
    size_t refused = 0;
    for (change how = 0; how < CHANGES; how++)
    for (doing what = 0; what < DOINGS; what++) {
        bool more = true;
        for (size_t calls = 0; more; calls++) { /* calls before the change */
            begin_on(disk, sizeof disk);
            if (what >= UNDO_BY_REFERENCE) named_do(&s, &a, doing_starts(PLAN));
            if (what == UNDO_BY_VALUE) REQUIRE(named_embargo(&s, b.owner, a.source) == JOURNAL_OK);
            REQUIRE(edit_select(a.edit, (edit_selection_state){.active = {9, 3}, .mark = {50, 60},
                                                               .mark_kind = EDIT_MARK_SET}) == EDIT_OK);
            edit_boundary old = at_rest(&a);
            unsigned commands = whole(a.owner);
            uint64_t add = piece_add_length(a.tree);

            edit_result r = EDIT_MORE;
            for (size_t i = 0; i < calls && r == EDIT_MORE; i++) r = i ? edit_continue(a.edit, 0) : doing_starts(what);
            more = r == EDIT_MORE;
            if (more) {
                change_file(how);
                r = named_finish(&s, &a, calls ? edit_continue(a.edit, 0) : doing_starts(what));
                REQUIRE(r == EDIT_CONFLICT);
                refused++;
            }
            press(&b, 0, 'b', 0);
            if (r == EDIT_CONFLICT) {
                edit_boundary now = at_rest(&a);
                REQUIRE(now.snapshot == old.snapshot && now.revision == old.revision && now.content_id == old.content_id);
                REQUIRE(!memcmp(&now.selection.active, &old.selection.active, sizeof old.selection.active) &&
                        !memcmp(&now.selection.mark, &old.selection.mark, sizeof old.selection.mark) &&
                        now.selection.mark_kind == old.selection.mark_kind);
                REQUIRE(piece_add_length(a.tree) == add && whole(a.owner) == commands);
                /* The same history again: refused again, not half undone. */
                REQUIRE(named_finish(&s, &a, doing_starts(what)) == EDIT_CONFLICT);
            } else {
                ef_submit(a.edit);
                REQUIRE(whole(a.owner) == commands + 1);
            }
            session next;
            restart(&next);
            REQUIRE(next.result.status == (more ? JOURNAL_SOURCE : JOURNAL_OK) && text_is(&next, b.owner, "b", 1));
            /* Without its file the text is reported, never guessed. */
            found_buffer *found = session_buffer(&next, a.owner);
            REQUIRE(found && (found->tree != NULL) == !more);
            session_close(&next);
            end();
        }
    }
    printf("edit_integration_test: a changed file refused %zu commands\n", refused);
}

/* ---- the final is torn, then the file goes ---- */
static void t_revoked_final(void)
{
    for (int by_value = 0; by_value <= 1; by_value++)
    for (int grouped = 0; grouped <= 1; grouped++) {
        begin_on(disk, sizeof disk);
        const edit_splice cut[] = {{70000, 300, NULL, 0}, {30000, 300, NULL, 0}};
        named_do(&s, &a, edit_apply_plan(a.edit, cut, grouped ? 2 : 1, (edit_selection){0}));
        if (by_value) REQUIRE(named_embargo(&s, b.owner, a.source) == JOURNAL_OK);
        unsigned commands = whole(a.owner), frames = records(a.owner);
        edit_boundary old = at_rest(&a);
        /* BEGIN and two members, or nothing, come before the final. */
        edit_result r = edit_replay(a.edit, UNDO_REPLAY_UNDO, OS_DEADLINE_NEVER);
        if (!grouped) {
            /* In one call: the write must be armed before it. */
            REQUIRE(r == EDIT_OK);
            ef_submit(a.edit);
            named_do(&s, &a, edit_replay(a.edit, UNDO_REPLAY_REDO, OS_DEADLINE_NEVER));
            old = at_rest(&a);
            commands = whole(a.owner);
            frames = records(a.owner);
            tear_next = true;
            r = edit_replay(a.edit, UNDO_REPLAY_UNDO, OS_DEADLINE_NEVER);
        } else {
            while (records(a.owner) < frames + 3) r = edit_continue(a.edit, 0);
            REQUIRE(r == EDIT_MORE);
            tear_next = true;
            r = edit_continue(a.edit, 0);
        }
        edit_boundary held;
        REQUIRE(r == EDIT_SUSPENDED && edit_read(a.edit, &held) == EDIT_FINAL_PENDING);
        REQUIRE(held.snapshot == old.snapshot && held.revision == old.revision && whole(a.owner) == commands);

        REQUIRE(truncate(path, 0) == 0);
        size_t looks = validations;
        REQUIRE(edit_continue(a.edit, 0) == EDIT_SUSPENDED); /* no repair yet */
        REQUIRE(journal_reconcile(s.r.j) == JOURNAL_OK);
        REQUIRE(edit_continue(a.edit, 0) == EDIT_OK && validations == looks);
        edit_change c = ef_submit(a.edit);
        REQUIRE(c.old_len + (grouped ? 600u : 300u) == c.new_len);
        REQUIRE(whole(a.owner) == commands + 1 && records(a.owner) == frames + (grouped ? 4 : 1));
        if (by_value && !grouped) { /* the bytes of before are in the frame */
            image im;
            image_read(&im, s.r.fd);
            size_t at = 0;
            uint64_t seq = 0;
            journal_frame f, last = {0};
            while (image_next(&im, &at, &seq, &f)) if (f.buffer_id == a.owner) last = f;
            REQUIRE(last.type == JOURNAL_REC_INSERT && last.payload_len == 308 &&
                    !memcmp(last.payload + 8, disk + 70000, 300));
            image_free(&im);
        }
        /* The history moved once. */
        REQUIRE(edit_replay(a.edit, UNDO_REPLAY_UNDO, 0) == EDIT_OK && at_rest(&a).revision == c.revision);
        press(&b, 0, 'b', 0);
        end();
    }
}

/* ---- undo branches across saves (v1 editor_undo_branch_test) ---- */
static size_t text_of(const named *x, uint8_t *out, size_t cap)
{
    piece_iter it;
    const uint8_t *run;
    size_t n = 0;
    piece_iter_init(&it, piece_snapshot_view(at_rest(x).snapshot), 0);
    for (size_t k; (k = piece_iter_next(&it, &run)); n += k) {
        REQUIRE(k <= cap - n);
        memcpy(out + n, run, k);
    }
    return n;
}

static uint64_t saved_key;
/* A real save by hand; during: a key typed while it is in flight. */
static uint64_t save(bool during)
{
    uint8_t text[64];
    size_t n = text_of(&a, text, sizeof text);
    uint64_t id = at_rest(&a).content_id;
    saving v;
    edit_save_boundary(a.edit, EDIT_SAVE_CAPTURED);
    saving_begin(&s.r, &v, a.owner, saved_key, path, text, n, id);
    (void)saving_prepared(&s.r, &v);
    if (during) press(&a, 0, 'k', 0);
    REQUIRE(rename(v.temp, v.path) == 0);
    (void)saving_declared(&s.r, &v);
    (void)saving_finished(&s.r, &v);
    journal_cutoff_release(v.cutoff);
    edit_save_boundary(a.edit, EDIT_SAVE_INSTALLED);
    saved_key = v.info.new_key;
    wrote(n);
    return id;
}

/* Text and dirt, here and after a restart. Recovery cannot know that an undo
 * returned to the saved text, so it may call a clean buffer dirty, never the
 * reverse. */
static void stands(uint64_t saved, bool clean, bool just_saved, const char *want)
{
    ef_text(a.edit, (const uint8_t *)want, strlen(want));
    REQUIRE((at_rest(&a).content_id == saved) == clean);
    session next;
    restart(&next);
    found_buffer *f = session_buffer(&next, a.owner);
    REQUIRE(text_is(&next, a.owner, want, strlen(want)) && f->saved_id == saved);
    REQUIRE((f->current_id == saved) == just_saved);
    session_close(&next);
}

static void redo(void) { named_do(&s, &a, edit_replay(a.edit, UNDO_REPLAY_REDO, 0)); }
static void undo(void) { named_do(&s, &a, edit_replay(a.edit, UNDO_REPLAY_UNDO, 0)); }

static void t_branch(void)
{
    enum { separate = 1000000000 }; /* (P) past the 0.3 s burst window */
    for (int discard = 0; discard <= 1; discard++)
    for (int during = 0; during <= 1; during++) {
        begin();
        saved_key = 0;
        named_untitled(&s, &a);
        press(&a, 0, 'b', 0);
        press(&a, 0, 'x', separate);
        uint64_t id = save(during);
        if (during) {
            stands(id, false, false, "kxb");
            undo();
        }
        stands(id, true, !during, "xb");
        if (!discard) press(&a, 0, 'y', 2 * (uint64_t)separate);
        undo();
        press(&a, 0, 'y', 3 * (uint64_t)separate);
        if (discard) {
            /* The saved state was in the discarded redo. As deep as it, on
             * another branch, nothing is clean again. */
            stands(id, false, false, "yb");
            undo();
            stands(id, false, false, "b");
            redo();
            stands(id, false, false, "yb");
            stands(save(false), true, true, "yb");
        } else {
            stands(id, false, false, "yxb");
            undo();
            stands(id, true, false, "xb");
            redo();
            stands(id, false, false, "yxb");
        }
        end();
    }
}

/* ---- a key of B while A works ---- */
static void t_fair(void)
{
    enum { slices = 64 };
    static uint8_t big[slices * JOURNAL_LITERAL_LIMIT];
    memset(big, 'p', sizeof big);
    begin_on(disk, sizeof disk);
    uint32_t keys = 0;
    /* DELETE and 64 slices; back: DELETE and the file by reference; then by
     * value: DELETE and the file in slices. */
    const size_t file_slices = (sizeof disk + JOURNAL_LITERAL_LIMIT - 1) / JOURNAL_LITERAL_LIMIT;
    const size_t members[] = {1 + slices, 2, 1 + slices, 1 + file_slices};
    for (size_t part = 0; part < 4; part++) {
        if (part == 3) REQUIRE(named_embargo(&s, b.owner, a.source) == JOURNAL_OK);
        uint64_t from = (uint64_t)lseek(s.r.fd, 0, SEEK_END);
        size_t turns = 0, prepared = 0;
        edit_result r = EDIT_MORE;
        while (r == EDIT_MORE) {
            /* The turn: input first, then one opportunity for A. */
            unsigned mine = records(b.owner), its = records(a.owner);
            uint8_t ch = (uint8_t)('a' + keys % 26);
            REQUIRE(edit_replace(b.edit, EDIT_TYPE, (edit_splice){keys++, 0, &ch, 1}, 0) == EDIT_OK);
            ef_submit(b.edit);
            REQUIRE(records(b.owner) == mine + 1 && records(a.owner) == its);
            edit_splice all = {0, sizeof disk, big, sizeof big};
            r = turns++ ? edit_continue(a.edit, 0) :
                part == 0 ? edit_apply_plan(a.edit, &all, 1, (edit_selection){0}) :
                edit_replay(a.edit, part == 2 ? UNDO_REPLAY_REDO : UNDO_REPLAY_UNDO, 0);
            REQUIRE(records(b.owner) == mine + 1 && records(a.owner) <= its + 1);
            prepared += records(a.owner) == its;
        }
        REQUIRE(r == EDIT_OK);
        ef_submit(a.edit);
        /* Neither starves the other: a record a turn once A is prepared. */
        REQUIRE(turns - prepared == members[part] + 2 && prepared <= 2 * members[part] + 2);
        /* On the disk, never two records of A without a key between. */
        image im;
        image_read(&im, s.r.fd);
        size_t at = 0;
        uint64_t seq = 0, before = 0;
        journal_frame f;
        for (size_t was = 0; image_next(&im, &at, &seq, &f); was = at) {
            if (was < from) continue;
            REQUIRE(f.buffer_id == a.owner || f.buffer_id == b.owner);
            REQUIRE(f.buffer_id == b.owner || before != a.owner);
            before = f.buffer_id;
        }
        image_free(&im);
        printf("edit_integration_test: %zu members in %zu turns, a key in each\n", members[part], turns);
    }
    ef_text(a.edit, disk, sizeof disk);

    /* A torn record of A holds B only until the repair. */
    tear_next = true;
    REQUIRE(edit_replace(a.edit, EDIT_TYPE, (edit_splice){0, 9, ink, 1}, 0) == EDIT_SUSPENDED);
    REQUIRE(edit_replace(b.edit, EDIT_TYPE, (edit_splice){0, 0, ink, 1}, 0) == EDIT_SUSPENDED && at_rest(&b).revision == keys);
    REQUIRE(journal_reconcile(s.r.j) == JOURNAL_OK);
    press(&b, 0, '!', 0);
    named_do(&s, &a, edit_continue(a.edit, 0));
    session next;
    restart(&next);
    static uint8_t want[sizeof disk];
    size_t n = text_of(&b, want, sizeof want);
    REQUIRE(n == keys + 1 && text_is(&next, b.owner, want, n));
    n = text_of(&a, want, sizeof want);
    REQUIRE(n == sizeof disk - 8 && text_is(&next, a.owner, want, n));
    session_close(&next);
    end();
}

/* ---- typing in a line longer than every bound ---- */

/* (P) More than the largest bound any reader of text has: 1 MiB, of a file's
 * prefix, a wire record and an L5 frame. The others: 64 KiB chunk and indent
 * prefix, 16 KiB of an editing key and of L5's line scan, 8 KiB of blanks,
 * 4 KiB of a cluster and of a wire page. */
enum { SIDE = (1 << 20) + PIECE_CHUNK + 1, LINE = 2 * SIDE };
_Static_assert(SIDE > FILE_PREFIX_MAX && SIDE > JOURNAL_MAX_RECORD_BYTES && SIDE > CMD_EDIT_BYTES &&
               SIDE > INDENT_PREFIX_BYTES && SIDE > INDENT_BLANK_BYTES && SIDE > CMD_CLUSTER_BYTES, "a long side");

static void seek_to(void *it, uint64_t off)
{
    piece_iter_init(it, piece_snapshot_view(at_rest(&a).snapshot), off);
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
            REQUIRE(e.kind == CMD_EDIT_SPLICE && (e.length || e.remove));
            if (key == ENTER) {
                /* Always a line break. The indentation comes with it where
                 * the line's start is known and its blanks are in bound. */
                bool indented = known && made == 1;
                REQUIRE(e.off == SIDE && !e.remove && e.length == (indented ? 5 : 1) && e.bytes[0] == '\n');
                REQUIRE(!indented || !memcmp(e.bytes, "\n    ", 5));
            }
            edit_splice splice = {e.off, e.remove, e.bytes, e.length};
            memmove(want + e.off + e.length, want + e.off + e.remove, n - e.off - e.remove);
            if (e.length) memcpy(want + e.off, e.bytes, e.length);
            n = n - (size_t)e.remove + e.length;
            named_do(&s, &a, edit_apply_plan(a.edit, &splice, 1, (edit_selection){e.caret, e.mark}));
            ef_text(a.edit, want, n);
            /* One undo takes it back, so every key meets the long line. */
            undo();
            ef_text(a.edit, line, sizeof line);
            if (key == ENTER) {
                redo();
                session next;
                restart(&next);
                REQUIRE(text_is(&next, a.owner, want, n));
                session_close(&next);
                undo();
            }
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
        REQUIRE(edit_maintain(a.edit, 1, PIECE_MAX_HEIGHT + 1, 1, &more) == EDIT_OK);
        REQUIRE(slices < 10000); /* (G) a stop for a report that never settles */
    }
    /* Quiet is true: unbounded budgets find nothing left. */
    size_t live = piece_test_measure(a.tree).live_slots;
    bool more;
    REQUIRE(edit_maintain(a.edit, SIZE_MAX, SIZE_MAX, 0, &more) == EDIT_OK && !more);
    REQUIRE(piece_test_measure(a.tree).live_slots == live);
    return slices;
}

static void t_slow_reader(void)
{
    enum { chunks = (FILE_BYTES + PIECE_CHUNK - 1) / PIECE_CHUNK, keys = 200 };
    begin_on(disk, sizeof disk);
    const piece_backing *backing = piece_view_backing(piece_tree_view(a.tree));
    uint32_t counts[chunks];
    REQUIRE(piece_lines_count(backing, 0, counts, chunks));
    REQUIRE(piece_lines_adopt(a.tree, backing->fault, 0, counts, chunks));
    size_t cold = settle_maintenance();

    piece_snapshot *slow = piece_snapshot_retain(at_rest(&a).snapshot);
    size_t most = 0;
    for (uint64_t i = 0; i < keys; i++) {
        /* Keys far apart, so each is a piece and a group of its own. */
        press(&a, i * 400, 'k', i * UINT64_C(1000000000));
        size_t slices = settle_maintenance();
        if (slices > most) most = slices;
    }
    for (int i = 0; i < 20; i++) undo();
    size_t idle = settle_maintenance();
    /* It works no longer than a tree without a reader, and then is quiet. */
    REQUIRE(settle_maintenance() <= 2);
    piece_iter it;
    piece_iter_init(&it, piece_snapshot_view(slow), 0);
    const uint8_t *run;
    size_t at = 0;
    for (size_t k; (k = piece_iter_next(&it, &run)); at += k) REQUIRE(!memcmp(run, disk + at, k));
    REQUIRE(at == sizeof disk);
    size_t kept = piece_test_measure(a.tree).live_slots;
    piece_snapshot_release(slow);
    size_t after = settle_maintenance();
    REQUIRE(piece_test_measure(a.tree).live_slots < kept); /* its nodes went with it */
    printf("edit_integration_test: maintenance slices: %zu cold, at most %zu a key, %zu after undos, %zu after the reader\n",
           cold, most, idle, after);
    end();
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } cases[] = {
        {"file-changes", t_file_changes}, {"revoked-final", t_revoked_final}, {"branch", t_branch},
        {"fair", t_fair}, {"long-line", t_long_line}, {"slow-reader", t_slow_reader},
    };
    REQUIRE(argc <= 2);
    for (size_t i = 0; i < sizeof disk; i++) disk[i] = (uint8_t)(i * 7 + i / 251);
    pool = fixture_pool();
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    size_t ran = 0;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        if (argc > 1 && strcmp(argv[1], cases[i].name) != 0) continue;
        cases[i].run();
        printf("edit_integration_test: %s passed\n", cases[i].name);
        (void)fflush(stdout);
        ran++;
    }
    REQUIRE(ran > 0);
    piece_reserve_destroy(reserve);
    work_pool_shutdown(pool);
    free(pool);
    printf("edit_integration_test: ok, %.1f MB written\n", (double)written / 1e6);
    return 0;
}
