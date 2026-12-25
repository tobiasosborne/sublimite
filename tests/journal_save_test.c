/* The save order at journal level (L2-3, v2-0fv.25): a driver issues the public
 * calls in the order savectl will, with the file module's own temp, and dies by
 * SIGKILL at each of its disk steps, before, inside and after. What each stop
 * must give is the T1 to T5 tables (wave1-L2-q2-protocol.md; write model 1.6).
 *
 * The judge knows the texts in the order they were made and counts the final
 * records in the image: n finals of a buffer mean its n-th text, whole. That
 * is asked of the image as the kill left it (K), and of the images and names
 * a lost machine may leave (M): every record boundary from the last barrier
 * on, and a rename that its directory barrier had not covered undone. */
#include "journal_kill.h"

#include <stddef.h>

typedef enum who { A, B, C, BUFFERS } who; /* the saver, its peer, a bystander */
/* (P) Two literal records, and longer than the prefix that a GENERATION names. */
#define LONG (JOURNAL_LITERAL_LIMIT + 200u)
#define TEXT (LONG + 256u)
#define TEXTS 160u
#define SAVED_ID 50u

typedef struct line { uint32_t n; char at[TEXT]; } line;
typedef struct outside {
    kill_count at;
    uint32_t finished, late; /* late: renames that no directory barrier covers */
    uint64_t barrier;        /* the image's bytes that a finished barrier covers */
    uint64_t owner[BUFFERS], inode[BUFFERS]; /* of the file it was opened from */
    char opened[BUFFERS][256], target[256];
    uint32_t captured;       /* the saver's texts when the save began */
    bool kept;               /* the peer is a closed tab */
    uint32_t told[BUFFERS], count;
    who whose[TEXTS];
    line text[TEXTS];        /* in the order of their records */
} outside;
static outside *out;
static work_pool *pool;
static piece_reserve *reserve;
static uint64_t written; /* bytes of images and files, against the cap below */

/* ---- the editor's half ---- */
typedef struct editor {
    session s;
    line text[BUFFERS];
    uint64_t key[BUFFERS];
    uint32_t typed;                   /* rounds of keys */
    void (*meanwhile)(struct editor *e, step_kind kind, bool done);
    uint32_t variant;
    journal_command *open;            /* a group under way */
    piece_tree *found;                /* the peer's text, from the last session */
    /* the save */
    char path[256];
    journal_capture_info info;
    journal_cutoff *cutoff;
    file_temp temp;
} editor;
static editor *self;

static void beside(step_kind kind, bool done, os_file *f)
{
    static uint64_t covers;
    struct stat st;
    switch (kind) {
    case STEP_BARRIER: /* on the worker */
        if (!done) {
            REQUIRE(fstat(f->fd, &st) == 0);
            covers = (uint64_t)st.st_size;
        } else {
            __atomic_store_n(&out->barrier, covers, __ATOMIC_SEQ_CST);
        }
        return;
    case STEP_RENAME:
        if (done) out->late++;
        break;
    case STEP_DIR_SYNC:
        if (done) out->late = 0;
        break;
    case STEP_TEXT:
    case STEP_FILE_SYNC: break;
    case STEP_NONE:
    case STEP_WRITE:
    case STEP_CUT: return;
    }
    if (self && self->meanwhile) self->meanwhile(self, kind, done);
}

static void log_text(editor *e, who b)
{
    REQUIRE(out->count < TEXTS);
    out->text[out->count] = e->text[b];
    out->whose[out->count] = b;
    __atomic_add_fetch(&out->count, 1u, __ATOMIC_SEQ_CST);
}

static void told(who b) { __atomic_add_fetch(&out->told[b], 1u, __ATOMIC_SEQ_CST); }

/* Accepted at once and without a turn, whatever else is under way. */
static void accept_final(editor *e, who b, journal_command *c)
{
    log_text(e, b);
    journal_request *q = journal_command_final(c);
    REQUIRE(journal_request_result(q).status == JOURNAL_OK);
    told(b);
    journal_request_release(q);
}

static void line_insert(line *l, size_t at, const char *bytes, size_t n)
{
    REQUIRE(l->n + n <= TEXT && at <= l->n);
    memmove(l->at + at + n, l->at + at, l->n - at);
    memcpy(l->at + at, bytes, n);
    l->n += (uint32_t)n;
}

static void press(editor *e, who b, char ch)
{
    uint32_t at = e->text[b].n;
    journal_command *c = key_begin(&e->s.r, out->owner[b], 1);
    fill_insert(c, at, &ch, 1);
    line_insert(&e->text[b], at, &ch, 1);
    accept_final(e, b, c);
}

/* One key in every open buffer. */
static void type(editor *e)
{
    char ch = (char)('0' + e->typed++ % 10);
    for (who b = A; b < BUFFERS; b++)
        if (b != B || !out->kept) press(e, b, ch);
}

static void delete_all_but(editor *e, who b, uint32_t keep)
{
    line *l = &e->text[b];
    journal_command *c = NULL;
    size_t n = 0;
    journal_delete d = {keep, l->n - keep};
    REQUIRE(journal_command_begin(e->s.r.j, out->owner[b], (journal_member_claim){0}, JOURNAL_REC_DELETE, 16, &c) ==
            JOURNAL_OK);
    REQUIRE(journal_delete_encode(journal_command_payload(c), 16, &n, &d) == JOURNAL_CODEC_OK);
    l->n = keep;
    accept_final(e, b, c);
}

/* A long text comes back at `at`, by value, in two records and a final. */
static void put_back_begin(editor *e, who b)
{
    journal_member_claim m = {.count = 2, .framed_bytes = 2 * 40 + LONG, .largest_frame = 40 + JOURNAL_LITERAL_LIMIT};
    REQUIRE(journal_command_begin(e->s.r.j, out->owner[b], m, JOURNAL_REC_COMMAND_COMMIT, 0, &e->open) == JOURNAL_OK);
}
static void put_back_half(editor *e, const char *x, uint32_t at, bool second)
{
    size_t from = second ? JOURNAL_LITERAL_LIMIT : 0, n = second ? LONG - JOURNAL_LITERAL_LIMIT : JOURNAL_LITERAL_LIMIT;
    fill_insert(e->open, at + from, x + from, n);
    REQUIRE(journal_command_member(e->open, JOURNAL_REC_COMMAND_INSERT, 8 + n) == JOURNAL_OK);
}
static void put_back_end(editor *e, who b, const char *x, uint32_t at)
{
    line_insert(&e->text[b], at, x, LONG);
    accept_final(e, b, e->open);
    e->open = NULL;
}

/* The same by reference. */
static void refer_begin(editor *e, who b)
{
    journal_member_claim m = {.count = 2, .framed_bytes = 2 * 64, .largest_frame = 64};
    REQUIRE(journal_command_begin(e->s.r.j, out->owner[b], m, JOURNAL_REC_COMMAND_COMMIT, 0, &e->open) == JOURNAL_OK);
}
static journal_err refer_half(editor *e, uint64_t key, uint32_t at, uint32_t from, bool second)
{
    size_t n = 0;
    const uint32_t half = LONG / 2;
    journal_restore r = {at + (second ? half : 0), key, from + (second ? half : 0), second ? LONG - half : half};
    REQUIRE(journal_restore_encode(journal_command_payload(e->open), 32, &n, &r) == JOURNAL_CODEC_OK);
    return journal_command_member(e->open, JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE, 32);
}

static const char *long_text(void)
{
    static char x[LONG];
    for (size_t i = 0; i < LONG; i++) x[i] = (char)('a' + (i * 7 + i / 26) % 26);
    return x;
}

static void leaf(const place *p, const char *name, char path[256])
{
    REQUIRE(snprintf(path, 256, "%s/%s", p->dir, name) < 256);
}

static uint64_t inode_of(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 ? (uint64_t)st.st_ino : 0;
}

static void open_file(editor *e, who b, const place *p, const char *name)
{
    leaf(p, name, out->opened[b]);
    out->inode[b] = inode_of(out->opened[b]);
    out->owner[b] = rig_owner(&e->s.r);
    e->key[b] = submit_open(&e->s.r, out->owner[b], out->opened[b], 1u + b);
    size_t n;
    uint8_t *bytes = get_file(out->opened[b], &n);
    e->text[b].n = 0;
    line_insert(&e->text[b], 0, (const char *)bytes, n);
    free(bytes);
    log_text(e, b);
    told(b);
}

static void open_empty(editor *e, who b)
{
    out->owner[b] = rig_owner(&e->s.r);
    log_text(e, b);
    told(b);
    press(e, b, 'c');
}

/* Everything written so far, on the disk. Keys go on until the answer comes. */
static void barrier(editor *e, journal_cutoff *payer, journal_position at, bool typing)
{
    journal_request *q = NULL;
    REQUIRE(journal_sync(e->s.r.j, payer, at, &q) == JOURNAL_OK);
    if (typing) type(e);
    REQUIRE(journal_request_result(q).status == JOURNAL_WAIT);
    REQUIRE(session_finish(&e->s, q).publication == JOURNAL_DURABLE);
}

static void settle_all(editor *e)
{
    journal_command *c = key_begin(&e->s.r, out->owner[C], 1);
    fill_insert(c, e->text[C].n, "$", 1);
    line_insert(&e->text[C], e->text[C].n, "$", 1);
    log_text(e, C);
    journal_request *q = journal_command_final(c);
    journal_position at = journal_request_result(q).position;
    told(C);
    journal_request_release(q);
    barrier(e, NULL, at, false);
}

/* ---- the save, one call after the other ---- */

static uint64_t image_size(const editor *e)
{
    struct stat st;
    REQUIRE(fstat(e->s.r.fd, &st) == 0);
    return (uint64_t)st.st_size;
}

/* The text by value. Between any two of its records everybody types. */
static journal_position protect(editor *e, who b, piece_tree *text, uint64_t saved, bool typing)
{
    piece_tree *t = text;
    piece_snapshot *snap = NULL;
    journal_request *q = NULL;
    if (!t) REQUIRE(piece_open_copy(reserve, (const uint8_t *)e->text[b].at, e->text[b].n, &t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(t, &snap) == PIECE_OK);
    REQUIRE(journal_checkpoint_request(e->s.r.j, out->owner[b], snap,
                                       (journal_checkpoint_goal){.current_id = 70u + b, .saved_id = saved}, NULL,
                                       NULL, NULL, &q) == JOURNAL_OK);
    piece_snapshot_release(snap);
    if (!text) piece_close(t);
    for (bool wrote = true; journal_request_result(q).status == JOURNAL_WAIT;) {
        if (wrote && typing) type(e);
        if (!wrote) os_sleep_ns(20000); /* the worker still reads the text */
        const uint64_t n = image_size(e);
        session_turn(&e->s);
        wrote = image_size(e) != n;
    }
    journal_result got = journal_request_result(q);
    REQUIRE(got.status == JOURNAL_OK);
    journal_request_release(q);
    return got.position;
}

/* Capture, and the synced temp. */
static void begin(editor *e, const char *path, uint64_t displaced)
{
    REQUIRE(snprintf(e->path, sizeof e->path, "%s", path) < (int)sizeof e->path);
    memcpy(out->target, e->path, sizeof e->path);
    REQUIRE(journal_capture(e->s.r.j, out->owner[A], displaced, strlen(path), &e->info, &e->cutoff) == JOURNAL_OK);
    out->captured = out->told[A];
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    file_expectation expect = {0};
    REQUIRE(piece_open_copy(reserve, (const uint8_t *)e->text[A].at, e->text[A].n, &t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(t, &snap) == PIECE_OK);
    REQUIRE(file_expectation_observe_path(path, &expect, NULL) == FILE_OK);
    REQUIRE(file_temp_prepare(&e->temp, path, snap, &expect, 0, NULL) == FILE_OK);
    piece_snapshot_release(snap);
    piece_close(t);
}

static journal_save_witness wire_witness(const file_witness *w)
{
    return (journal_save_witness){w->volume, w->index_low, w->index_high, w->size, w->content_crc32c};
}

static void prepared(editor *e, bool typing)
{
    journal_save s = {.phase = JOURNAL_SAVE_PREPARED, .token = e->info.token};
    s.prepared = (struct journal_save_prepared){
        .previous_key = e->info.prior_key, .new_key = e->info.new_key, .snapshot_sequence = e->info.position.sequence,
        .saved_content_id = SAVED_ID, .expected_presence = JOURNAL_ABSENT, .witness = wire_witness(&e->temp.witness),
        .path = (const uint8_t *)e->path, .path_len = strlen(e->path)};
    if (access(e->path, F_OK) == 0) {
        s.prepared.expected_presence = JOURNAL_PRESENT;
        s.prepared.expected = identity_of(e->path);
    }
    barrier(e, e->cutoff, submit_save(&e->s.r, out->owner[A], &s).position, typing);
}

static file_pub publish(editor *e)
{
    file_save_outcome got;
    (void)file_temp_publish(&e->temp, &got);
    return got.pub;
}

static void finished(editor *e, bool typing)
{
    file_expectation now;
    uint32_t crc;
    REQUIRE(file_temp_verify(&e->temp, &now, &crc, NULL) == FILE_OK);
    journal_generation g = generation_of(e->path, e->info.new_key);
    REQUIRE(g.prefix_crc32c == crc);
    (void)submit_generation(&e->s.r, &g);
    if (typing) type(e);
    journal_save s = {.phase = JOURNAL_SAVE_FINISHED, .token = e->info.token};
    s.finished = (struct journal_save_finished){
        .installed_key = e->info.new_key, .snapshot_sequence = e->info.position.sequence, .saved_content_id = SAVED_ID,
        .path = (const uint8_t *)e->path, .path_len = strlen(e->path)};
    barrier(e, e->cutoff, submit_save(&e->s.r, out->owner[A], &s).position, typing);
    journal_cutoff_release(e->cutoff);
    file_temp_discard(&e->temp);
}

static void cancelled(editor *e, uint64_t checkpoint, uint64_t saved)
{
    journal_position at = submit_cancelled(&e->s.r, out->owner[A], e->info.token, checkpoint, saved).position;
    barrier(e, e->cutoff, at, false);
    journal_cutoff_release(e->cutoff);
    file_temp_discard(&e->temp);
}

/* ---- the traces: what is on the disk before, then what is killed ---- */
static void put(const place *p, const char *name, const char *head, bool with_long)
{
    char path[256], bytes[TEXT];
    size_t n = strlen(head);
    leaf(p, name, path);
    memcpy(bytes, head, n);
    if (with_long) memcpy(bytes + n, long_text(), LONG);
    put_file(path, bytes, n + (with_long ? LONG : 0));
}

static void type_beside(editor *e, step_kind kind, bool done)
{
    (void)kind;
    if (!done) type(e);
}

/* T1. */
static void own_setup(editor *e, const place *p)
{
    put(p, "text", "", true);
    open_file(e, A, p, "text");
    open_empty(e, B);
    open_empty(e, C);
    press(e, A, '!');
}
static void own_run(editor *e, const place *p)
{
    (void)p;
    e->meanwhile = type_beside;
    begin(e, out->opened[A], e->key[A]);
    prepared(e, true);
    REQUIRE(publish(e) == FILE_PUB_VERIFIED);
    finished(e, true);
    type(e);
}
/* The last look before the rename says no. */
static void cancel_run(editor *e, const place *p)
{
    (void)p;
    e->meanwhile = type_beside;
    begin(e, out->opened[A], e->key[A]);
    prepared(e, true);
    cancelled(e, 0, 1);
    type(e);
}

/* T2: A, opened from another file, is saved over the file of the dirty B. */
static void peer_setup(editor *e, const place *p)
{
    put(p, "mine", "my own ", false);
    put(p, "text", "", true);
    open_file(e, A, p, "mine");
    open_file(e, B, p, "text");
    open_empty(e, C);
    press(e, A, '!');
    press(e, B, '!');
}

/* What the image says of typing during B's checkpoint: between any two of its
 * records, one key of each buffer. */
static void require_keys_between(editor *e)
{
    image im;
    image_read(&im, e->s.r.fd);
    size_t at = 0;
    uint64_t seq = 0;
    journal_frame f;
    unsigned keys[BUFFERS] = {0}, records = 0;
    bool inside = false;
    while (image_next(&im, &at, &seq, &f)) {
        for (who b = A; b < BUFFERS; b++) keys[b] += f.type == JOURNAL_REC_INSERT && f.buffer_id == out->owner[b];
        bool begins = f.type == JOURNAL_REC_CHECKPOINT_BEGIN;
        if (f.buffer_id != out->owner[B] ||
            !(begins || f.type == JOURNAL_REC_CHECKPOINT_BY_VALUE || f.type == JOURNAL_REC_CHECKPOINT_INSERT ||
              f.type == JOURNAL_REC_CHECKPOINT_COMMIT)) continue;
        for (who b = A; b < BUFFERS; b++) {
            if (inside) REQUIRE(keys[b] == 1);
            keys[b] = 0;
        }
        records++;
        inside = f.type != JOURNAL_REC_CHECKPOINT_COMMIT;
    }
    REQUIRE(records == 5); /* (P) BEGIN, descriptor, two literals, COMMIT */
    image_free(&im);
}

static void peer_run(editor *e, const place *p)
{
    (void)p;
    uint32_t before = e->typed;
#define TYPED(n) do { REQUIRE(e->typed - before == (n)); before = e->typed; } while (0)
    e->meanwhile = type_beside;
    begin(e, out->opened[B], e->key[B]);
    TYPED(2); /* the temp's write and its sync */
    journal_position at = protect(e, B, NULL, 2, true);
    TYPED(4); /* (P) BEGIN goes out with the request, then a turn for each of four records */
    barrier(e, NULL, at, true);
    prepared(e, true);
    TYPED(2);
    REQUIRE(publish(e) == FILE_PUB_VERIFIED);
    TYPED(2); /* the rename, the directory */
    finished(e, true);
    TYPED(2);
    type(e);
    require_keys_between(e);
}

/* T3: B was closed with its text kept, and that session has ended. */
static void kept_setup(editor *e, const place *p)
{
    uint8_t tabs[8 + 2 * JOURNAL_TABS_ENTRY_BYTES];
    size_t n = 0;
    put(p, "mine", "my own ", false);
    put(p, "text", "", true);
    open_file(e, B, p, "text");
    open_empty(e, C);
    press(e, B, '!');
    journal_tabs_entry t[] = {{out->owner[B], JOURNAL_TABS_CLOSED_KEPT}, {out->owner[C], JOURNAL_TABS_OPEN}};
    REQUIRE(journal_tabs_encode(tabs, sizeof tabs, &n, t, 2, 1) == JOURNAL_CODEC_OK);
    (void)submit(&e->s.r, JOURNAL_REC_TABS, 0, tabs, n);
    settle_all(e);
    session_close(&e->s);
    session_start(&e->s, pool, reserve, p->path, 0);
    found_buffer *b = session_buffer(&e->s, out->owner[B]);
    REQUIRE(b && tree_is(b->tree, e->text[B].at, e->text[B].n));
    e->found = b->tree;
    b->tree = NULL;
    out->kept = true;
    open_file(e, A, p, "mine");
    press(e, A, '!');
}
static void kept_run(editor *e, const place *p)
{
    (void)p;
    begin(e, out->opened[B], e->key[B]);
    barrier(e, NULL, protect(e, B, e->found, 2, false), false);
    prepared(e, false);
    REQUIRE(publish(e) == FILE_PUB_VERIFIED);
    finished(e, false);
    type(e);
}

/* T4: Y remains of Y and a long X. While Y is written X comes back, by value;
 * the command ends during the temp's sync, after PREPARED, or after the rename. */
static void undo_setup(editor *e, const place *p)
{
    put(p, "text", "Y", true);
    open_file(e, A, p, "text");
    open_empty(e, B);
    open_empty(e, C);
    delete_all_but(e, A, 1);
}
static void undo_end(editor *e)
{
    put_back_half(e, long_text(), 1, true);
    put_back_end(e, A, long_text(), 1);
}
static void undo_beside(editor *e, step_kind kind, bool done)
{
    if (done) return;
    if (kind == STEP_TEXT) {
        REQUIRE(!journal_range_allowed(e->s.r.j, e->key[A]));
        refer_begin(e, A);
        REQUIRE(refer_half(e, e->key[A], 1, 1, false) == JOURNAL_SOURCE);
        journal_command_abort(e->open);
        put_back_begin(e, A);
        put_back_half(e, long_text(), 1, false);
        press(e, C, 'u');
    }
    if ((kind == STEP_FILE_SYNC && e->variant == 0) || (kind == STEP_DIR_SYNC && e->variant == 2)) undo_end(e);
}
static void undo_run(editor *e, const place *p)
{
    (void)p;
    e->meanwhile = undo_beside;
    begin(e, out->opened[A], e->key[A]);
    prepared(e, false);
    if (e->variant == 1) undo_end(e);
    REQUIRE(publish(e) == FILE_PUB_VERIFIED);
    finished(e, false);
    type(e);
}

/* Somebody else's file takes the name, and its own barrier follows. */
static void alien(editor *e)
{
    char leaf_to[] = "text", leaf_from[] = "text.other", from[300];
    os_dir dir;
    void (*hook)(editor *, step_kind, bool) = e->meanwhile;
    e->meanwhile = NULL;
    REQUIRE(snprintf(from, sizeof from, "%s.other", out->target) < (int)sizeof from);
    put_file(from, "alien", 5);
    char parent[256];
    memcpy(parent, out->target, sizeof parent);
    *strrchr(parent, '/') = 0;
    REQUIRE(os_dir_open(&dir, parent) == OS_OK);
    REQUIRE(os_rename_at(&dir, leaf_from, &dir, leaf_to, OS_RENAME_REPLACE) == OS_OK);
    REQUIRE(os_dir_sync(&dir) == OS_OK);
    os_dir_close(&dir);
    e->meanwhile = hook;
}

/* T5: that happens right after our rename, or after its barrier. */
static void alien_beside(editor *e, step_kind kind, bool done)
{
    if (done && kind == (e->variant ? STEP_RENAME : STEP_DIR_SYNC) && inode_of(out->target)) alien(e);
}
static void conflict_run(editor *e, const place *p)
{
    (void)p;
    e->meanwhile = alien_beside;
    begin(e, out->opened[A], e->key[A]);
    prepared(e, false);
    REQUIRE(publish(e) == FILE_PUB_CONFLICT);
    e->meanwhile = NULL;
    type(e);
    journal_position at = protect(e, A, NULL, 0, false);
    barrier(e, NULL, at, false);
    cancelled(e, at.sequence, 0);
    type(e);
}

/* The same with a checkpoint of A from before the save, as a small text has,
 * and none after it. Then the same after a whole save. */
static void small_setup(editor *e, const place *p)
{
    own_setup(e, p);
    (void)protect(e, A, NULL, 1, false);
    press(e, A, '?');
}
static void small_run(editor *e, const place *p)
{
    (void)p;
    if (e->variant == 0) e->meanwhile = alien_beside;
    begin(e, out->opened[A], e->key[A]);
    prepared(e, false);
    if (e->variant == 0) {
        REQUIRE(publish(e) == FILE_PUB_CONFLICT);
    } else {
        REQUIRE(publish(e) == FILE_PUB_VERIFIED);
        finished(e, false);
        type(e);
        alien(e);
    }
    type(e);
}

/* Select All, Delete, Save, Undo: onto its own file, then to a new name. */
static void empty_setup(editor *e, const place *p)
{
    put(p, "text", "", true);
    open_file(e, A, p, "text");
    open_empty(e, B);
    open_empty(e, C);
}
static void empty_run(editor *e, const place *p)
{
    (void)p;
    delete_all_but(e, A, 0);
    begin(e, out->opened[A], e->key[A]);
    prepared(e, false);
    REQUIRE(publish(e) == FILE_PUB_VERIFIED);
    finished(e, false);
    REQUIRE(!journal_range_allowed(e->s.r.j, e->key[A]) && journal_range_allowed(e->s.r.j, e->info.new_key));
    put_back_begin(e, A);
    put_back_half(e, long_text(), 0, false);
    put_back_half(e, long_text(), 0, true);
    put_back_end(e, A, long_text(), 0);
    type(e);
}
static void empty_as_run(editor *e, const place *p)
{
    char path[256];
    leaf(p, "new", path);
    delete_all_but(e, A, 0);
    begin(e, path, 0);
    prepared(e, false);
    REQUIRE(publish(e) == FILE_PUB_VERIFIED);
    finished(e, false);
    /* The first file still has its name: the undo refers to it, and the text
     * now stands on two generations. */
    refer_begin(e, A);
    REQUIRE(refer_half(e, e->key[A], 0, 0, false) == JOURNAL_OK);
    REQUIRE(refer_half(e, e->key[A], 0, 0, true) == JOURNAL_OK);
    put_back_end(e, A, long_text(), 0);
    type(e);
}

/* B's undo by reference is half written when A wants to save over its file. */
static void reference_setup(editor *e, const place *p)
{
    put(p, "mine", "my own ", false);
    put(p, "text", "Y", true);
    open_file(e, A, p, "mine");
    open_file(e, B, p, "text");
    open_empty(e, C);
    press(e, A, '!');
    delete_all_but(e, B, 1);
}
static void reference_run(editor *e, const place *p)
{
    (void)p;
    refer_begin(e, B);
    REQUIRE(refer_half(e, e->key[B], 1, 1, false) == JOURNAL_OK);
    journal_capture_info info;
    journal_cutoff *none = NULL;
    REQUIRE(journal_capture(e->s.r.j, out->owner[A], e->key[B], strlen(out->opened[B]), &info, &none) == JOURNAL_WAIT);
    if (e->variant == 0) { /* it ends by reference, and then the save begins */
        REQUIRE(refer_half(e, e->key[B], 1, 1, true) == JOURNAL_OK);
        put_back_end(e, B, long_text(), 1);
    } else {               /* it gives up, and begins again by value */
        journal_command_abort(e->open);
    }
    begin(e, out->opened[B], e->key[B]);
    if (e->variant == 1) {
        put_back_begin(e, B);
        put_back_half(e, long_text(), 1, false);
        put_back_half(e, long_text(), 1, true);
        put_back_end(e, B, long_text(), 1);
    }
    barrier(e, NULL, protect(e, B, NULL, 2, false), false);
    prepared(e, false);
    REQUIRE(publish(e) == FILE_PUB_VERIFIED);
    finished(e, false);
    type(e);
}

typedef struct trace {
    const char *name;
    void (*setup)(editor *e, const place *p);
    void (*run)(editor *e, const place *p);
    uint32_t variants;
} trace;

/* ---- the judge ---- */

/* What the records of an image say, counted from its bytes. */
typedef struct tally {
    uint32_t finals[BUFFERS], checkpoints[BUFFERS];
    bool prepared, finished, cancelled;
    journal_save save; /* the PREPARED; its path borrows the image */
} tally;

static tally tally_of(const image *im)
{
    tally t = {0};
    size_t at = 0;
    uint64_t seq = 0;
    journal_frame f;
    journal_save s;
    while (image_next(im, &at, &seq, &f)) {
        who b = A;
        while (b < BUFFERS && out->owner[b] != f.buffer_id) b++;
        if (b == BUFFERS) continue;
        t.finals[b] += f.type == JOURNAL_REC_INSERT || f.type == JOURNAL_REC_DELETE ||
                       f.type == JOURNAL_REC_RESTORE_BASE_RANGE || f.type == JOURNAL_REC_COMMAND_COMMIT;
        t.checkpoints[b] += f.type == JOURNAL_REC_CHECKPOINT_COMMIT;
        if (f.type != JOURNAL_REC_SAVE) continue;
        REQUIRE(b == A && journal_save_decode(&f, &s) == JOURNAL_CODEC_OK);
        if (s.phase == JOURNAL_SAVE_PREPARED) t.save = s;
        t.prepared |= s.phase == JOURNAL_SAVE_PREPARED;
        t.finished |= s.phase == JOURNAL_SAVE_FINISHED;
        t.cancelled |= s.phase == JOURNAL_SAVE_CANCELLED;
    }
    return t;
}

/* The n-th text of b, the one it was opened with first. */
static const line *text_of(who b, uint32_t n)
{
    for (uint32_t i = 0; i < out->count; i++)
        if (out->whose[i] == b && n-- == 0) return &out->text[i];
    return NULL;
}

static bool is_alien(const char *path)
{
    if (!inode_of(path)) return false;
    size_t n;
    uint8_t *bytes = get_file(path, &n);
    bool yes = n == 5 && !memcmp(bytes, "alien", 5);
    free(bytes);
    return yes;
}

/* Still that file: a freed inode number may come back as the alien's. */
static bool holds(const char *path, uint64_t inode)
{
    return inode && inode_of(path) == inode && !is_alien(path);
}

/* One start on this image and these names. */
static void look(session *s, const tally *t)
{
    const bool taken = out->target[0] && is_alien(out->target);
    const bool installed = t->prepared && holds(out->target, t->save.prepared.witness.index_low);
    REQUIRE(s->damages == 0);
    for (who b = A; b < BUFFERS; b++) {
        found_buffer *f = session_buffer(s, out->owner[b]);
        const line *want = text_of(b, t->finals[b]);
        REQUIRE(f && want);
        /* Only another program's file can cost a text, and only without a
         * checkpoint. Then nothing is shown as the text, and the image is
         * there with every literal. */
        const bool lost = b == A && taken && !t->checkpoints[A];
        if (lost) REQUIRE(!f->tree && f->explained && s->result.status == JOURNAL_SOURCE && s->image_size > 0);
        else REQUIRE(f->tree && tree_is(f->tree, want->at, want->n));
        REQUIRE((f->pending != NULL) == (b == A && t->prepared && !t->finished && !t->cancelled));
        /* FINISHED brings the saved id and ends the save, in one record. */
        uint64_t saved = holds(out->opened[b], out->inode[b]) ? 1u + b : 0;
        if (b == A && t->finished) saved = installed ? SAVED_ID : 0;
        REQUIRE(f->saved_id == saved);
        const uint32_t clean = b == A && t->finished ? out->captured : 1; /* the text that has the id */
        REQUIRE((saved && f->current_id == saved) == (saved && t->finals[b] + 1 == clean));
    }
    if (out->kept) {
        const journal_frame *tabs = session_control(s, 0, JOURNAL_REC_TABS);
        REQUIRE(tabs && tabs->payload[8] == (uint8_t)out->owner[B] && tabs->payload[16] == JOURNAL_TABS_CLOSED_KEPT);
    }
}

/* What the next session does with an open save (v2-0fv.29.md section 1). */
static bool end_save(session *s, const tally *t)
{
    found_buffer *a = session_buffer(s, out->owner[A]);
    const struct journal_save_prepared *w = &t->save.prepared;
    if (!a->pending || !a->tree) return false;
    char path[256];
    REQUIRE(w->path_len < sizeof path);
    memcpy(path, w->path, w->path_len);
    path[w->path_len] = 0;
    file_witness witness = {w->witness.volume, w->witness.index_low, w->witness.index_high, w->witness.size,
                            w->witness.content_crc32c};
    file_temp temp = {0};
    journal_position at;
    int rc = file_temp_recover(&temp, path, &witness, NULL);
    if (rc == FILE_OK) {
        file_save_outcome got;
        REQUIRE(file_temp_retry_barrier(&temp, &got) == FILE_OK);
        saving v = {.owner = out->owner[A], .id = SAVED_ID,
                    .info = {.token = t->save.token, .new_key = w->new_key, .position = {.sequence = w->snapshot_sequence}}};
        memcpy(v.path, path, sizeof path);
        (void)saving_declared(&s->r, &v);
        at = saving_finished(&s->r, &v).position;
        file_temp_discard(&temp);
    } else if (is_alien(path)) {
        const line *text = text_of(A, t->finals[A]);
        uint64_t c = submit_checkpoint(s, out->owner[A], text->at, text->n, 90, 0, NULL).position.sequence;
        at = submit_cancelled(&s->r, out->owner[A], t->save.token, c, 0).position;
    } else {
        REQUIRE(rc == FILE_ERR_CHANGED);
        at = submit_cancelled(&s->r, out->owner[A], t->save.token, 0, a->saved_id).position;
    }
    journal_request *q = NULL;
    REQUIRE(journal_sync(s->r.j, a->pending, at, &q) == JOURNAL_OK);
    REQUIRE(session_finish(s, q).publication == JOURNAL_DURABLE);
    return true;
}

/* Starts on a copy of the image up to cut, ends the open save, starts again. */
static tally judge(const uint8_t *bytes, size_t cut)
{
    place q = place_new();
    put_file(q.path, bytes, cut);
    written += cut;
    tally first = {0};
    bool ended = false;
    for (int again = 0; again < (ended ? 2 : 1); again++) {
        int fd = open(q.path, O_RDONLY | O_CLOEXEC);
        image im;
        image_read(&im, fd);
        REQUIRE(close(fd) == 0 && (im.err == JOURNAL_CODEC_OK || (!again && im.err == JOURNAL_CODEC_TRUNCATED)));
        tally t = tally_of(&im);
        if (!again) first = t;
        session s;
        session_start(&s, pool, reserve, q.path, 0);
        look(&s, &t);
        if (!again) ended = end_save(&s, &t);
        session_close(&s);
        image_free(&im);
    }
    place_remove(&q);
    return first;
}

static size_t record_len(const uint8_t *r) { return (size_t)r[4] | (size_t)r[5] << 8 | (size_t)r[6] << 16; }

/* Every image that this death may have left, on the names as they are. */
static uint32_t judge_all(const place *p, moment when)
{
    size_t n;
    uint8_t *bytes = get_file(p->path, &n);
    written += 2 * n; /* what the process wrote, about */
    tally t = judge(bytes, n);
    for (who b = A; b < BUFFERS; b++) REQUIRE(t.finals[b] + 1 >= out->told[b]);
    uint32_t images = 1;
    /* A lost machine: nothing new becomes possible at a mere write. */
    if (when == BEFORE && kill_log->died_in != STEP_WRITE && kill_log->died_in != STEP_TEXT) {
        for (size_t at = JOURNAL_PREAMBLE_BYTES; at < n && record_len(bytes + at) && at + record_len(bytes + at) <= n;
             at += record_len(bytes + at)) {
            if (at < out->barrier) continue;
            (void)judge(bytes, at);
            images++;
        }
    }
    free(bytes);
    return images;
}

/* ---- one life ---- */
static void child(const place *p, const trace *t, uint32_t variant)
{
    editor *e = self = calloc(1, sizeof *e);
    REQUIRE(e != NULL && piece_reserve_create(&reserve) == PIECE_OK);
    e->variant = variant;
    pool = fixture_pool();
    kill_hook = beside;
    session_start(&e->s, pool, reserve, p->path, 0);
    t->setup(e, p);
    settle_all(e);
    dying = true;
    t->run(e, p);
    __atomic_store_n(&out->finished, 1u, __ATOMIC_SEQ_CST);
    _exit(0);
}

typedef struct count {
    uint32_t steps, images;
    bool wrote, names; /* the last death: in a write; while a rename awaited its barrier */
} count;

/* False once the kill step lies past the end. */
static bool one_kill(const trace *t, uint32_t variant, uint32_t at, moment when, bool late, count *c)
{
    place p = place_new();
    memset(out, 0, offsetof(outside, text));
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (!pid) {
        names_late = late;
        kill_at = at;
        kill_when = when;
        child(&p, t, variant);
    }
    int status;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    bool dead = WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
    REQUIRE(dead || (WIFEXITED(status) && WEXITSTATUS(status) == 0 && out->finished));
    c->wrote = kill_log->died_in == STEP_WRITE || kill_log->died_in == STEP_TEXT;
    c->names = dead && (out->late || (when != BEFORE && kill_log->died_in == STEP_RENAME));
    c->images += judge_all(&p, when);
    if (!dead) c->steps = kill_log->steps;
    if (!dead && !late && when == BEFORE && strstr(t->name, "empty")) {
        /* Now a file that the text stands on is another one. Nothing of it is
         * shown as the text, and the undone text is there for the taking. */
        const bool by_reference = !strcmp(t->name, "empty_as");
        put_foreign(by_reference ? out->opened[A] : out->target, "alien", 5);
        session s;
        session_start(&s, pool, reserve, p.path, 0);
        found_buffer *a = session_buffer(&s, out->owner[A]);
        REQUIRE(s.result.status == JOURNAL_SOURCE && a && !a->tree && a->explained && !a->pending);
        REQUIRE(by_reference || memmem(s.image, s.image_size, long_text(), JOURNAL_LITERAL_LIMIT) != NULL);
        session_close(&s);
        REQUIRE(is_alien(by_reference ? out->opened[A] : out->target));
    }
    place_remove(&p);
    return dead;
}

static const trace traces[] = {
    {"own", own_setup, own_run, 1},
    {"cancel", own_setup, cancel_run, 1},
    {"peer", peer_setup, peer_run, 1},
    {"kept", kept_setup, kept_run, 1},
    {"undo", undo_setup, undo_run, 3},
    {"conflict", own_setup, conflict_run, 2},
    {"small", small_setup, small_run, 2},
    {"empty", empty_setup, empty_run, 1},
    {"empty_as", empty_setup, empty_as_run, 1},
    {"reference", reference_setup, reference_run, 2},
};

int main(void)
{
    out = mmap(NULL, sizeof *out, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    REQUIRE(out != MAP_FAILED);
    kill_log = &out->at;
    const char *only = getenv("ONLY");
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    pool = fixture_pool();
    unsigned ran = 0;
    for (size_t i = 0; i < sizeof traces / sizeof *traces; i++) {
        const trace *t = &traces[i];
        if (only && strcmp(only, t->name)) continue;
        for (uint32_t v = 0; v < t->variants; v++) {
            count c = {0};
            for (uint32_t at = 1; one_kill(t, v, at, BEFORE, false, &c); at++) {
                /* Only a write has an inside, and a machine's names can be the
                 * old ones only while a rename awaits its barrier. */
                const bool wrote = c.wrote, before = c.names;
                if (before) (void)one_kill(t, v, at, BEFORE, true, &c);
                if (wrote) (void)one_kill(t, v, at, INSIDE, false, &c);
                (void)one_kill(t, v, at, AFTER, false, &c);
                if (c.names) (void)one_kill(t, v, at, AFTER, true, &c);
                REQUIRE(written < (UINT64_C(1) << 30)); /* the suite's cap on bytes written */
            }
            printf("%s %u: %u steps, %u images\n", t->name, v, c.steps, c.images);
            (void)fflush(stdout);
            ran++;
        }
    }
    REQUIRE(ran > 0);
    work_pool_shutdown(pool);
    free(pool);
    piece_reserve_destroy(reserve);
    printf("journal_save_test: ok, %llu MiB written\n", (unsigned long long)(written >> 20));
    return 0;
}
