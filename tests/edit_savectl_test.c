/* Edit beside the save controller (v2-27l), on a named journal and real files,
 * killed by SIGKILL inside and after every journal record, rename and reply:
 *
 * - rejected: the redo that holds the saved text is discarded while the save
 *   runs, and the save's FINISHED is accepted or rejected;
 * - displaced: a save of tab B over tab A's file strikes A's undo;
 * - stuck: a tab whose save can end only with a text that does not read the
 *   refused source, and the user's word that supplies it.
 *
 * What is left is judged by the reader and by journal_recover. An open save is
 * then ended through savectl, and a second start must find the same text. */
#include "support/edit_desk.h"

#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>

enum { A, B, TABS };
/* (G) Bytes all lives of one run may write, journals and files together. */
#define WRITE_CAP ((uint64_t)256 << 20)
/* (G) Campaigns side by side: with the lane's own job, four processes. */
enum { WORKERS = 3 };
/* (P) v1's paste: one full slice and a short last one. */
enum { PASTE = JOURNAL_LITERAL_LIMIT + 4, FILE_BYTES = 20000, TEXT_MAX = FILE_BYTES + 2 * PASTE };

typedef struct flat { size_t n; uint8_t at[TEXT_MAX]; } flat;
static uint8_t disk[FILE_BYTES], paste[PASTE];

typedef struct outside {
    uint64_t owner[TABS];
    uint32_t told[TABS];           /* acknowledged commands */
    flat last[TABS], coming[TABS]; /* the text the user has, and the one a running command makes */
    char path[TABS][256];          /* the name the tab's text belongs to; empty: none */
    bool mapped[TABS];             /* the text rests on a file */
    bool foreign;                  /* another program has replaced A's file */
    bool given_up;                 /* A's text, by the user's word */
    uint32_t steps, finished, armed;
} outside;
static outside *out; /* one for each worker */

typedef struct tally { uint64_t written; uint32_t next, ran; } tally;
static tally *all;
static void wrote(size_t n) { REQUIRE(__atomic_add_fetch(&all->written, n, __ATOMIC_SEQ_CST) <= WRITE_CAP); }

/* ---- the kill, and the other program ---- */
/* Nothing changes between two steps, so "after" is also "before the next". */
typedef enum moment { INSIDE, AFTER } moment;
static uint32_t kill_at;
static moment kill_when;
typedef enum trigger { NEVER, AT_RENAME, AT_FINISHED } trigger;
static trigger foreign_at;
static bool tear_finished;
static char foreign_path[256];
static int original = -1; /* a descriptor that can still write the displaced file */

static bool now(moment when) { return out->armed && kill_at == out->steps && kill_when == when; }
static void step_begins(void) { if (out->armed) out->steps++; }
static void step_ends(void) { if (now(AFTER) || now(INSIDE)) (void)raise(SIGKILL); }

static const char stranger[] = "another program's text";
static void foreign_acts(trigger here)
{
    if (!out->armed || foreign_at != here) return;
    foreign_at = NEVER;
    out->foreign = true;
    put_foreign(foreign_path, stranger, sizeof stranger - 1);
    if (original >= 0) REQUIRE(pwrite(original, "SPOILED", 7, 0) == 7);
}
os_err __real_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    const uint8_t *rec = b;
    bool finish = n > JOURNAL_HEADER_BYTES && rec[8] == JOURNAL_REC_SAVE &&
                  rec[JOURNAL_HEADER_BYTES] == JOURNAL_SAVE_FINISHED;
    step_begins();
    if (now(INSIDE)) n /= 2;
    if (out->armed && finish && tear_finished) {
        n /= 2;
        finish = tear_finished = false; /* its repair is the whole record's write */
        if (foreign_at == AT_FINISHED) foreign_acts(AT_FINISHED);
    }
    wrote(n);
    os_err e = __real_os_file_pwrite_once(f, b, n, at, did);
    if (finish && !now(INSIDE)) foreign_acts(AT_FINISHED);
    step_ends();
    return e;
}
os_err __real_os_rename_at(const os_dir *a, const char *b, const os_dir *c, const char *d, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *b, const os_dir *c, const char *d, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *b, const os_dir *c, const char *d, os_rename_mode m)
{
    step_begins();
    if (now(INSIDE)) (void)raise(SIGKILL); /* the temp is whole, nothing is renamed */
    os_err e = __real_os_rename_at(a, b, c, d, m);
    foreign_acts(AT_RENAME);
    step_ends();
    return e;
}
/* A kill keeps the page cache: no barrier decides anything here. */
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f) { (void)f; return OS_OK; }
os_err __wrap_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f) { (void)f; return OS_OK; }
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d) { (void)d; return OS_OK; }

/* ---- commands, with the text each one makes ---- */
static session life;
static desk d;

static void flat_splice(flat *t, edit_splice s)
{
    REQUIRE(t->n - s.remove + s.length <= TEXT_MAX);
    memmove(t->at + s.off + s.length, t->at + s.off + s.remove, t->n - s.off - s.remove);
    if (s.length) memcpy(t->at + s.off, s.bytes, s.length);
    t->n = t->n - s.remove + s.length;
}
static size_t slot_of(const tab *t) { return (size_t)(t - d.tab); }

static void reply(tab *t)
{
    size_t i = slot_of(t);
    step_begins();
    tab_submit(t);
    out->last[i] = out->coming[i];
    __atomic_add_fetch(&out->told[i], 1u, __ATOMIC_SEQ_CST);
    step_ends();
    ef_text(t->n.edit, out->last[i].at, out->last[i].n);
}
static void finish(tab *t, edit_result r)
{
    REQUIRE(named_finish(&life, &t->n, r) == EDIT_OK);
    reply(t);
}
/* A record torn before the command: nothing was admitted (edit.h), so the host
 * repairs it and gives the command again. */
static bool refused(const tab *t, edit_result r)
{
    edit_boundary at;
    if (r != EDIT_SUSPENDED || edit_read(t->n.edit, &at) != EDIT_IDLE) return false;
    REQUIRE(journal_reconcile(life.r.j) == JOURNAL_OK);
    return true;
}
static void change(tab *t, const edit_splice *s, size_t n)
{
    size_t i = slot_of(t);
    out->coming[i] = out->last[i];
    for (size_t k = 0; k < n; k++) flat_splice(&out->coming[i], s[k]);
    edit_result r = edit_apply_plan(t->n.edit, s, n, (edit_selection){0});
    finish(t, refused(t, r) ? edit_apply_plan(t->n.edit, s, n, (edit_selection){0}) : r);
}
static void type(tab *t, char ch)
{
    change(t, &(edit_splice){0, 0, (const uint8_t *)&ch, 1}, 1);
}
static void replay(tab *t, undo_replay_direction way, const flat *want)
{
    out->coming[slot_of(t)] = *want;
    edit_result r = edit_replay(t->n.edit, way, 0);
    finish(t, refused(t, r) ? edit_replay(t->n.edit, way, 0) : r);
}

static tab *start(size_t slot, const char *path)
{
    tab *t = tab_open(&d, slot, path);
    out->owner[slot] = t->n.owner;
    if (path) {
        out->mapped[slot] = true;
        memcpy(out->path[slot], path, strlen(path) + 1);
        out->last[slot].n = sizeof disk;
        memcpy(out->last[slot].at, disk, sizeof disk);
    }
    return t;
}
static savectl_err save(tab *t, const char *path, uint64_t displaced)
{
    savectl_err e = tab_save(t, path, displaced);
    if (e == SAVECTL_OK) {
        wrote(tab_at(t).snapshot ? piece_length(piece_snapshot_view(tab_at(t).snapshot)) : 0);
        memcpy(out->path[slot_of(t)], path, strlen(path) + 1);
    }
    return e;
}
static bool idle(const tab *t)
{
    savectl_phase p = tab_model(t).phase;
    return p == SAVECTL_IDLE_CLEAN || p == SAVECTL_IDLE_CHANGED;
}

static unsigned count(journal_record_type type, uint64_t owner)
{
    image im;
    image_read(&im, life.r.fd);
    unsigned n = image_count(&im, type, owner);
    image_free(&im);
    return n;
}

static bool file_is(const char *path, const void *want, size_t n)
{
    size_t got;
    uint8_t *bytes = get_file(path, &got);
    bool same = got == n && !memcmp(bytes, want, n);
    free(bytes);
    return same;
}

/* ---- the lives ---- */
/* (M) More turns than a whole save takes here; run_rejected checks it. */
enum { LATEST = 24 };
typedef enum ending { ACCEPTED, TAKEN_AT_RENAME, TAKEN_AT_FINISHED, TORN_FINISHED } ending;
typedef enum strike { BEFORE_UNDO, AFTER_BEGIN, AFTER_DELETE, AFTER_REFERENCE } strike;
typedef struct scenario {
    const char *name;
    void (*run)(const struct scenario *s, const char *path, uint32_t turns);
    bool untitled;
    ending how;     /* rejected */
    strike when;    /* displaced */
    bool word;      /* stuck: the user discards */
    bool linked, edits; /* peer: A has another hard link; A types on, else it is kept and saved */
} scenario;

/* The text of the save is in a redo that the user gives up while it runs. */
static void run_rejected(const scenario *s, const char *path, uint32_t turns)
{
    tab *t = start(A, s->untitled ? NULL : path);
    type(t, 'b');
    static flat behind, saved;
    behind = out->last[A];
    if (s->untitled) type(t, 'x');
    else change(t, &(edit_splice){9000, 5000, (const uint8_t *)"x", 1}, 1);
    saved = out->last[A];
    uint64_t id = tab_at(t).content_id;

    static const trigger foreign[] = {NEVER, AT_RENAME, AT_FINISHED, AT_FINISHED};
    foreign_at = foreign[s->how];
    tear_finished = s->how == TORN_FINISHED;
    out->armed = 1;
    REQUIRE(save(t, path, t->key) == SAVECTL_OK);
    for (uint32_t i = 0; i < turns; i++) desk_turn(&d);
    REQUIRE(turns < LATEST || tab_model(t).outcome != SAVECTL_ADMITTED);
    replay(t, UNDO_REPLAY_UNDO, &behind);
    for (uint32_t i = 0; i < turns; i++) desk_turn(&d);
    type(t, 'y');
    static flat branch;
    branch = out->last[A];
    desk_settle(&d);
    for (int i = 0; i < 5 && !idle(t); i++) {
        REQUIRE(savectl_resolve(t->s) == SAVECTL_OK);
        desk_settle(&d);
    }
    savectl_model m = tab_model(t);
    bool good = s->how == ACCEPTED;
    REQUIRE(m.phase == (good ? SAVECTL_IDLE_CLEAN : SAVECTL_IDLE_CHANGED) && m.saved_id == (good ? id : 0));
    REQUIRE((m.outcome == SAVECTL_SAVED) == good && !t->marked && out->foreign == !good);
    REQUIRE(good ? file_is(path, saved.at, saved.n) : file_is(path, stranger, sizeof stranger - 1));

    /* No way back to the saved text, and nothing that passes for it. */
    REQUIRE(edit_replay(t->n.edit, UNDO_REPLAY_REDO, 0) == EDIT_OK && tab_at(t).content_id != id);
    for (int i = 0; i < 2; i++) {
        REQUIRE(tab_at(t).content_id != id && tab_model(t).dirty);
        ef_text(t->n.edit, branch.at, branch.n);
        replay(t, UNDO_REPLAY_UNDO, &behind);
        REQUIRE(tab_at(t).content_id != id && tab_model(t).dirty);
        replay(t, UNDO_REPLAY_REDO, &branch);
    }
    type(t, 'z');
}

/* B saves over the file that A's undo is copying from. */
static void run_displaced(const scenario *s, const char *path, uint32_t turns)
{
    (void)turns;
    tab *a = start(A, path), *b = start(B, NULL);
    const flat whole = out->last[A];
    const edit_splice cut[] = {{9000, 5000, paste, PASTE}, {100, 24, NULL, 0}, {8926, 100, paste, 3}};
    change(a, cut, 3);
    change(b, &(edit_splice){0, 0, paste, 300}, 1);
    static flat saved;
    saved = out->last[B];
    const journal_record_type first = s->when == AFTER_BEGIN ? JOURNAL_REC_COMMAND_BEGIN :
        s->when == AFTER_DELETE ? JOURNAL_REC_COMMAND_DELETE : JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE;
    unsigned begins = count(JOURNAL_REC_COMMAND_BEGIN, a->n.owner), sent = count(first, a->n.owner);

    out->armed = 1;
    out->coming[A] = whole;
    edit_result r = EDIT_MORE;
    if (s->when != BEFORE_UNDO) {
        r = edit_replay(a->n.edit, UNDO_REPLAY_UNDO, 0);
        while (count(first, a->n.owner) == sent) r = edit_continue(a->n.edit, 0);
        REQUIRE(r == EDIT_MORE);
    }
    /* A reference in an open command holds the strike back until it ends. */
    bool held = s->when == AFTER_REFERENCE;
    if (!held) REQUIRE(save(b, path, a->key) == SAVECTL_OK);
    if (s->when == BEFORE_UNDO) r = edit_replay(a->n.edit, UNDO_REPLAY_UNDO, 0);
    for (int turn = 0; r == EDIT_MORE; turn++) {
        REQUIRE(turn < 1000); /* (G) a stop for an undo that begins again for ever */
        desk_turn(&d);
        if (held) REQUIRE(save(b, path, a->key) == SAVECTL_BUSY &&
                          tab_model(b).failure.service_error == JOURNAL_WAIT);
        type(b, 'k');
        REQUIRE(tab_model(b).phase == (held ? SAVECTL_IDLE_CLEAN : SAVECTL_PREPARING)); /* it waits for A */
        r = edit_continue(a->n.edit, 0);
    }
    finish(a, r);
    if (held) {
        saved = out->last[B];
        REQUIRE(save(b, path, a->key) == SAVECTL_OK);
        type(b, 'k');
    }
    /* By value from the strike on, begun again where it had begun. */
    REQUIRE(count(JOURNAL_REC_COMMAND_BEGIN, a->n.owner) ==
            begins + 1 + (s->when == AFTER_BEGIN || s->when == AFTER_DELETE));
    REQUIRE((count(JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE, a->n.owner) > 0) == held);

    desk_settle(&d);
    REQUIRE(a->covered && tab_model(b).outcome == SAVECTL_SAVED && idle(b) && tab_model(b).dirty);
    REQUIRE(file_is(path, saved.at, saved.n));

    /* A's file is gone from the name. Its text stays, and so does B's. */
    savectl_file_event(a->s);
    desk_settle(&d);
    REQUIRE(tab_model(a).phase == SAVECTL_IDLE_CHANGED);
    ef_text(a->n.edit, whole.at, whole.n);
    /* A mapped text whose file was displaced takes no further command: file.h
     * counts any move of the ctime that is not its own save's. */
    REQUIRE(edit_replay(a->n.edit, UNDO_REPLAY_REDO, 0) == EDIT_CONFLICT);
    ef_text(a->n.edit, whole.at, whole.n);
    type(b, 'e');
}

/* B saves over the inode that A has mapped, under A's own name or another hard
 * link of it. A's bytes are untouched, so A goes on. */
static void run_peer(const scenario *s, const char *path, uint32_t turns)
{
    (void)turns;
    char own[256], third[256];
    REQUIRE(snprintf(own, sizeof own, "%s%s", path, s->linked ? ".link" : "") < (int)sizeof own);
    REQUIRE(snprintf(third, sizeof third, "%s.third", path) < (int)sizeof third);
    if (s->linked) REQUIRE(link(path, own) == 0);
    tab *a = start(A, own), *b = start(B, NULL);
    const flat whole = out->last[A];
    change(a, &(edit_splice){9000, 5000, paste, 7}, 1);
    static flat cut;
    cut = out->last[A];
    type(b, 'b');
    out->armed = 1;
    REQUIRE(save(b, path, a->key) == SAVECTL_OK);
    desk_settle(&d);
    REQUIRE(tab_model(b).outcome == SAVECTL_SAVED && file_is(path, "b", 1));

    if (s->edits) {
        replay(a, UNDO_REPLAY_UNDO, &whole); /* copies from the displaced file */
        replay(a, UNDO_REPLAY_REDO, &cut);
        type(a, 'k');
        return;
    }
    savectl_file_event(a->s);
    desk_settle(&d);
    if (s->linked) { /* its own file is what it was, but for the link count */
        REQUIRE(tab_model(a).phase == SAVECTL_IDLE_CLEAN && file_is(own, disk, sizeof disk));
    } else {
        REQUIRE(tab_model(a).phase == SAVECTL_IDLE_CHANGED);
        REQUIRE(savectl_keep(a->s) == SAVECTL_OK);
        desk_settle(&d);
        REQUIRE(tab_model(a).phase == SAVECTL_IDLE_CLEAN && file_is(path, "b", 1));
    }
    const char *to = s->linked ? own : third;
    REQUIRE(save(a, to, s->linked ? a->key : 0) == SAVECTL_OK);
    desk_settle(&d);
    REQUIRE(tab_model(a).outcome == SAVECTL_SAVED && file_is(to, cut.at, cut.n) && file_is(path, "b", 1));
}

/* The rename has happened, another program has taken the name and somebody has
 * written the mapped original in place: no text of the tab can be secured. */
static void run_stuck(const scenario *s, const char *path, uint32_t turns)
{
    (void)turns;
    tab *a = start(A, path), *b = start(B, NULL);
    original = open(path, O_WRONLY | O_CLOEXEC);
    REQUIRE(original >= 0);
    type(a, 'y');
    REQUIRE(save(a, path, a->key) == SAVECTL_OK);
    desk_settle(&d);
    REQUIRE(tab_model(a).outcome == SAVECTL_SAVED);
    type(b, 'b');
    type(a, 'z');

    foreign_at = AT_RENAME;
    out->armed = 1;
    REQUIRE(save(a, path, a->key) == SAVECTL_OK);
    desk_settle(&d);
    REQUIRE(tab_model(a).phase == SAVECTL_CONFLICT_CANCEL && out->foreign);
    edit_boundary had = tab_at(a);
    /* Quit-all closes both tabs. B goes, A does not, however often it is
     * asked, and nothing has emptied it. */
    type(b, 'q');
    REQUIRE(tab_shut(&d.tab[B]));
    for (int i = 0; i < 3; i++) REQUIRE(!tab_shut(a));
    REQUIRE(tab_model(a).phase == SAVECTL_CONFLICT_CANCEL && journal_close(life.r.j) == JOURNAL_WAIT);
    edit_boundary has = tab_at(a);
    REQUIRE(has.snapshot == had.snapshot && has.content_id == had.content_id && has.revision == had.revision);
    REQUIRE(piece_length(piece_snapshot_view(has.snapshot)) == sizeof disk + 2);
    REQUIRE(count(JOURNAL_REC_CHECKPOINT_COMMIT, a->n.owner) == 0);
    if (!s->word) return; /* its restarts: judge */

    /* The word alone does not free it after a rename, nor does the old tree. */
    savectl_discard(a->s);
    REQUIRE(!tab_shut(a) && tab_at(a).snapshot == had.snapshot);
    REQUIRE(edit_replace(a->n.edit, EDIT_DELETE_FORWARD, (edit_splice){0, sizeof disk + 2, NULL, 0}, 0) ==
            EDIT_CONFLICT);
    REQUIRE(!tab_shut(a));
    out->given_up = true;
    tab_give_up(a);
    REQUIRE(tab_shut(a) && count(JOURNAL_REC_CHECKPOINT_COMMIT, out->owner[A]) == 1);
    tab_close(a);
    submit_tabs(&life.r, &out->owner[B], 1);
}

static const scenario scenarios[] = {
    {.name = "accepted", .run = run_rejected, .how = ACCEPTED},
    {.name = "accepted-untitled", .run = run_rejected, .how = ACCEPTED, .untitled = true},
    {.name = "taken-at-rename", .run = run_rejected, .how = TAKEN_AT_RENAME},
    {.name = "taken-at-rename-untitled", .run = run_rejected, .how = TAKEN_AT_RENAME, .untitled = true},
    {.name = "rejected", .run = run_rejected, .how = TAKEN_AT_FINISHED},
    {.name = "rejected-untitled", .run = run_rejected, .how = TAKEN_AT_FINISHED, .untitled = true},
    {.name = "rejected-torn", .run = run_rejected, .how = TORN_FINISHED},
    {.name = "struck-before", .run = run_displaced, .when = BEFORE_UNDO},
    {.name = "struck-after-begin", .run = run_displaced, .when = AFTER_BEGIN},
    {.name = "struck-after-delete", .run = run_displaced, .when = AFTER_DELETE},
    {.name = "held-by-a-reference", .run = run_displaced, .when = AFTER_REFERENCE},
    {.name = "peer-edits", .run = run_peer, .edits = true},
    {.name = "peer-saves", .run = run_peer},
    {.name = "link-edits", .run = run_peer, .edits = true, .linked = true},
    {.name = "link-saves", .run = run_peer, .linked = true},
    {.name = "stuck", .run = run_stuck},
    {.name = "stuck-discarded", .run = run_stuck, .word = true},
};

/* ---- the judges ---- */
typedef struct verdicts { uint32_t old, coming, cut, unresolved, ended, clean, empty; } verdicts;
static verdicts seen;

static bool secured(const image *im, size_t i)
{
    return image_count(im, JOURNAL_REC_CHECKPOINT_COMMIT, out->owner[i]) > 0;
}

/* One start. want: the text of each tab, or NULL where the kill decides. */
static void look(session *s, const image *im, const flat *const want[TABS], bool first)
{
    REQUIRE(s->damages == 0);
    for (size_t i = 0; i < TABS; i++) {
        if (!out->owner[i]) continue;
        found_buffer *f = session_buffer(s, out->owner[i]);
        bool given_up = i == A && out->given_up;
        if (!f) { /* closed, or killed before its first record */
            REQUIRE(given_up || want[i]->n == 0);
            continue;
        }
        if (!f->tree) {
            /* The name is another program's and no copy was secured yet: said
             * so, never guessed. */
            REQUIRE(i == A && out->foreign && out->mapped[A] && !secured(im, A));
            seen.unresolved += first;
            continue;
        }
        if (given_up && !piece_length(piece_tree_view(f->tree))) {
            REQUIRE(secured(im, A));
            seen.empty++;
            continue;
        }
        REQUIRE(tree_is(f->tree, want[i]->at, want[i]->n));
        if (f->saved_id && f->saved_id == f->current_id) { /* clean: then it is what the file holds */
            REQUIRE(file_is(out->path[i], want[i]->at, want[i]->n));
            seen.clean += first;
        }
    }
}

static void judge(const place *p, bool killed)
{
    int fd = open(p->path, O_RDONLY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    image im;
    image_read(&im, fd);
    close(fd);
    REQUIRE(im.err == (im.plan.prefix.valid_bytes == im.size ? JOURNAL_CODEC_OK : JOURNAL_CODEC_TRUNCATED));
    seen.cut += im.err == JOURNAL_CODEC_TRUNCATED;
    const flat *want[TABS];
    for (size_t i = 0; i < TABS; i++) {
        uint32_t whole = out->owner[i] ? image_commands(&im, out->owner[i]) : 0;
        REQUIRE(whole >= out->told[i] && whole <= out->told[i] + killed);
        want[i] = whole == out->told[i] ? &out->last[i] : &out->coming[i];
        if (whole == out->told[i]) seen.old++; else seen.coming++;
    }
    piece_reserve *reserve;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    work_pool *pool = fixture_pool();
    /* The second start finds what the first one left. A tab without a text
     * whose save is still open gets the user's word at the third. */
    bool textless = false;
    for (int again = 0; again < (textless ? 4 : 2); again++) {
        if (textless && again == 2) out->given_up = true;
        session s;
        session_start(&s, pool, reserve, p->path, 0);
        look(&s, &im, want, !again);
        for (size_t i = 0; i < s.buffers; i++) {
            found_buffer *f = &s.buffer[i];
            bool open = f->pending && f->tree;
            REQUIRE(!open || !again); /* the first start ended it */
            seen.ended += open;
            textless |= f->pending && !f->tree;
            REQUIRE(!f->pending || again < 3);
            desk_finish_save(&s, f, again == 2);
        }
        session_close(&s);
        image_free(&im);
        fd = open(p->path, O_RDONLY | O_CLOEXEC);
        REQUIRE(fd >= 0);
        image_read(&im, fd);
        close(fd);
    }
    image_free(&im);
    work_pool_shutdown(pool);
    free(pool);
    piece_reserve_destroy(reserve);
}

/* One life and what it left. False once the kill lies past its end. */
static bool one_life(const scenario *s, uint32_t turns, uint32_t at, moment when)
{
    place p = place_new();
    char path[256];
    REQUIRE(snprintf(path, sizeof path, "%s/text", p.dir) < (int)sizeof path);
    if (!s->untitled) {
        put_file(path, disk, sizeof disk);
        wrote(sizeof disk);
    }
    memset(out, 0, sizeof *out);
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (!pid) {
        kill_at = at;
        kill_when = when;
        memcpy(foreign_path, path, sizeof path);
        piece_reserve *reserve;
        REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
        session_start(&life, fixture_pool(), reserve, p.path, 0);
        d = (desk){.j = &life};
        s->run(s, path, turns);
        __atomic_store_n(&out->finished, 1u, __ATOMIC_SEQ_CST);
        _exit(0);
    }
    int status;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    bool killed = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    REQUIRE(killed || (WIFEXITED(status) && WEXITSTATUS(status) == 0 && out->finished));
    out->armed = 0;
    judge(&p, killed);
    place_remove(&p);
    return killed;
}

static void campaign(const scenario *s)
{
    seen = (verdicts){0};
    uint32_t at = 0, lives = 1;
    REQUIRE(!one_life(s, 0, 0, AFTER)); /* unkilled, before the kills */
    for (bool killed = true; killed; lives += 2) {
        at++;
        killed = one_life(s, 0, at, INSIDE);
        (void)one_life(s, 0, at, AFTER);
    }
    REQUIRE(seen.cut && seen.old && (seen.coming || s->run == run_stuck));
    /* The undo and the new key at every other turn of the save, unkilled. */
    uint32_t moments = 1;
    for (; s->run == run_rejected && moments <= LATEST; moments++) REQUIRE(!one_life(s, moments, 0, AFTER));
    printf("edit_savectl_test: %-25s %3u steps, %3u lives, %2u moments: %u old, %u coming, %u cut, "
           "%u unresolved, %u open saves ended, %u clean, %u given up\n",
           s->name, at - 1, lives, moments, seen.old, seen.coming, seen.cut, seen.unresolved, seen.ended,
           seen.clean, seen.empty);
    (void)fflush(stdout);
}

static void work(const char *only)
{
    out = mmap(NULL, sizeof *out, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    REQUIRE(out != MAP_FAILED);
    const uint32_t n = sizeof scenarios / sizeof *scenarios;
    for (uint32_t i; (i = __atomic_fetch_add(&all->next, 1u, __ATOMIC_SEQ_CST)) < n;) {
        if (only && strcmp(only, scenarios[i].name) != 0) continue;
        campaign(&scenarios[i]);
        __atomic_add_fetch(&all->ran, 1u, __ATOMIC_SEQ_CST);
    }
}

int main(int argc, char **argv)
{
    all = mmap(NULL, sizeof *all, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    REQUIRE(all != MAP_FAILED && argc <= 2);
    for (size_t i = 0; i < sizeof disk; i++) disk[i] = (uint8_t)(i * 7 + i / 251);
    for (size_t i = 0; i < sizeof paste; i++) paste[i] = (uint8_t)(i * 5 + i / 127);
    pid_t workers[WORKERS];
    for (size_t i = 0; i < WORKERS; i++) {
        workers[i] = fork();
        REQUIRE(workers[i] >= 0);
        if (workers[i]) continue;
        work(argc > 1 ? argv[1] : NULL);
        exit(0);
    }
    bool good = true;
    for (size_t i = 0; i < WORKERS; i++) {
        int status;
        REQUIRE(waitpid(workers[i], &status, 0) == workers[i]);
        good &= WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    REQUIRE(good && all->ran == (argc > 1 ? 1 : sizeof scenarios / sizeof *scenarios));
    printf("edit_savectl_test: ok, %.1f MB written\n", (double)all->written / 1e6);
    return 0;
}
