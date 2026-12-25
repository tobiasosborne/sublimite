/* L2 journal recovery and repair (v2-0fv.29, bead L2-2b-2): restart through
 * the signed calls. Images are made by the real writer on real files; the
 * expected text of every case is a literal in the case. A cut is a copy of an
 * image that ends early, which is what a kill leaves (K), and what a power
 * loss leaves past the last barrier (M). */
#include "journal_recover_fixture.h"
#include "journal/recover.h"

static work_pool *pool;
static piece_reserve *reserve;

/* ---- injection ---- */
static int fail_step = -1;      /* the n-th disk step of a recovery fails */
static int fail_reserve = -1;   /* the n-th reservation is refused */
static int refuse_jobs;         /* that many submissions find the pool full */
static void (*before_open)(void);  /* runs once, before a source is acquired */
static void (*before_fetch)(void); /* runs once, before a range is copied */
static void (*_Atomic during_read)(void); /* runs once on the worker, before a read at during_at */
static uint64_t during_at;
static int sources_open;        /* files that a recovery has opened and not closed */
static _Atomic uint64_t bytes_read; /* by the journal and the file module */

static char steps[64];          /* W written, S synced, R renamed, D directory synced, T cut */
static size_t steps_n;

static bool step_fails(char what)
{
    if (steps_n + 1 < sizeof steps) steps[steps_n++] = what;
    return fail_step >= 0 && fail_step-- == 0;
}

os_err __real_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    return step_fails('W') ? OS_E_NOSPC : __real_os_file_pwrite(f, b, n, at, did);
}

os_err __real_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *did)
{
    if (at == during_at) {
        void (*act)(void) = atomic_exchange(&during_read, NULL);
        if (act) act();
    }
    os_err e = __real_os_file_pread(f, b, n, at, did);
    if (e == OS_OK) atomic_fetch_add(&bytes_read, *did);
    return e;
}
os_err __real_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f) { return step_fails('S') ? OS_E_IO : __real_os_file_sync(f); }
os_err __real_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d) { return step_fails('D') ? OS_E_IO : __real_os_dir_sync(d); }
os_err __real_os_file_set_size(os_file *f, uint64_t n);
os_err __wrap_os_file_set_size(os_file *f, uint64_t n);
os_err __wrap_os_file_set_size(os_file *f, uint64_t n)
{
    return step_fails('T') ? OS_E_IO : __real_os_file_set_size(f, n);
}
os_err __real_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m)
{
    return step_fails('R') ? OS_E_IO : __real_os_rename_at(a, from, b, to, m);
}
int __real_base_arena_init(base_arena *a, size_t n);
int __wrap_base_arena_init(base_arena *a, size_t n);
int __wrap_base_arena_init(base_arena *a, size_t n)
{
    return fail_reserve >= 0 && fail_reserve-- == 0 ? -1 : __real_base_arena_init(a, n);
}
work_handle __real_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job)
{
    if (refuse_jobs > 0) {
        refuse_jobs--;
        return (work_handle){0};
    }
    return __real_work_submit(p, job);
}
int __real_file_open_begin(file *f, work_pool *p, const char *path, const file_open_opts *o);
int __wrap_file_open_begin(file *f, work_pool *p, const char *path, const file_open_opts *o);
int __wrap_file_open_begin(file *f, work_pool *p, const char *path, const file_open_opts *o)
{
    void (*act)(void) = before_open;
    before_open = NULL;
    if (act) act();
    int rc = __real_file_open_begin(f, p, path, o);
    sources_open += rc == FILE_OK;
    return rc;
}
void __real_file_close_finish(file *f);
void __wrap_file_close_finish(file *f);
void __wrap_file_close_finish(file *f)
{
    sources_open--;
    __real_file_close_finish(f);
}
void __real_journal_recovery_fetch(journal_recovery *r, proof *p, uint64_t offset, size_t n);
void __wrap_journal_recovery_fetch(journal_recovery *r, proof *p, uint64_t offset, size_t n);
void __wrap_journal_recovery_fetch(journal_recovery *r, proof *p, uint64_t offset, size_t n)
{
    void (*act)(void) = before_fetch;
    before_fetch = NULL;
    if (act) act();
    __real_journal_recovery_fetch(r, p, offset, n);
}

/* ---- helpers ---- */

static void restart(session *s, const place *p) { session_start(s, pool, reserve, p->path, 0); }

static const char *in_place(const place *p, const char *leaf)
{
    static char path[4][256];
    static unsigned at;
    char *out = path[at++ % 4];
    REQUIRE(snprintf(out, 256, "%s/%s", p->dir, leaf) < 256);
    return out;
}

static bool file_is(const char *path, const uint8_t *want, size_t n)
{
    size_t got;
    uint8_t *bytes = get_file(path, &got);
    bool same = got == n && !memcmp(bytes, want, n);
    free(bytes);
    return same;
}

static bool says(session *s, uint64_t owner, const char *want) { return text_is(s, owner, want, strlen(want)); }

/* The text of each buffer after each acknowledged record. */
typedef struct told { uint64_t end, owner; char text[64]; } told;
typedef struct truth { told at[64]; size_t n; } truth;

static uint64_t image_end(const session *s)
{
    struct stat st;
    REQUIRE(fstat(s->r.fd, &st) == 0);
    return (uint64_t)st.st_size;
}

static void tell(truth *t, const session *s, uint64_t owner, const char *text)
{
    REQUIRE(t->n < 64 && strlen(text) < 64);
    t->at[t->n] = (told){.end = image_end(s), .owner = owner};
    memcpy(t->at[t->n++].text, text, strlen(text) + 1);
}

static const char *told_at(const truth *t, uint64_t end, uint64_t owner)
{
    const char *text = NULL;
    for (size_t i = 0; i < t->n; i++)
        if (t->at[i].owner == owner && t->at[i].end <= end) text = t->at[i].text;
    return text;
}

/* Recovers a copy that ends at cut; whole is the last record boundary at or
 * before it. Every text told by then is there, nothing later is, and the
 * image goes on where the sound part ended. */
static void check_cut(const truth *t, const uint8_t *bytes, size_t cut, size_t whole)
{
    place p = place_new();
    session s;
    put_file(p.path, bytes, cut);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && s.damages == 0);
    for (size_t i = 0; i < t->n; i++) {
        const char *want = told_at(t, cut, t->at[i].owner);
        found_buffer *b = session_buffer(&s, t->at[i].owner);
        if (want) REQUIRE(says(&s, t->at[i].owner, want));
        else REQUIRE(!b || says(&s, t->at[i].owner, ""));
    }
    REQUIRE(image_end(&s) == whole && file_is(p.path, bytes, whole));
    uint64_t fresh = rig_owner(&s.r);
    submit_insert(&s.r, fresh, 0, "on");
    session_close(&s);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && says(&s, fresh, "on"));
    session_close(&s);
    place_remove(&p);
}

/* Every record boundary and five torn lengths inside every record. from: the
 * first cut worth making. */
static void check_cuts(const truth *t, const char *path, size_t from)
{
    size_t n;
    uint8_t *bytes = get_file(path, &n);
    for (size_t at = JOURNAL_PREAMBLE_BYTES; at <= n;) {
        if (at >= from) check_cut(t, bytes, at, at);
        if (at == n) break;
        size_t len = (size_t)bytes[at + 4] | (size_t)bytes[at + 5] << 8 | (size_t)bytes[at + 6] << 16;
        const size_t inside[] = {1, 9, 20, 31, len - 1};
        for (size_t i = 0; i < 5; i++)
            if (at >= from && inside[i] < len) check_cut(t, bytes, at + inside[i], at);
        at += len;
    }
    free(bytes);
}

/* ---- sound images ---- */

/* A name that does not exist becomes an empty, healthy image. */
static void t_fresh(void)
{
    place p = place_new();
    session s;
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && s.buffers == 0 && s.controls == 0 && s.damages == 0);
    REQUIRE(journal_state(s.r.j) == JOURNAL_HEALTHY);
    uint64_t a = rig_owner(&s.r);
    submit_insert(&s.r, a, 0, "hello");
    session_close(&s);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && s.buffers == 1 && text_is(&s, a, "hello", 5));
    REQUIRE(s.buffer[0].saved_id == 0 && s.buffer[0].current_id != 0);
    REQUIRE(rig_owner(&s.r) > a); /* never a second life of an id */
    session_close(&s);
    put_file(p.path, "", 0); /* an empty file is no journal yet either */
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && s.buffers == 0 && journal_state(s.r.j) == JOURNAL_HEALTHY);
    session_close(&s);
    place_remove(&p);
}

/* Text on a file: literals, a deletion and a range of the file again. Clean
 * until something is typed, and the metadata comes back as written. */
static void t_file_text(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    put_file(f, "0123456789", 10);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    uint64_t k = submit_open(&s.r, a, f, 70);
    submit_target(&s.r, a, f);
    submit_view(&s.r, a, 1);
    submit_view(&s.r, a, 2);
    submit_open(&s.r, b, f, 80);
    session_close(&s);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && says(&s, a, "0123456789") && says(&s, b, "0123456789"));
    REQUIRE(session_buffer(&s, a)->current_id == 70 && session_buffer(&s, a)->saved_id == 70);
    REQUIRE(session_control(&s, a, JOURNAL_REC_VIEW)->payload[4] == 2);
    REQUIRE(session_control(&s, a, JOURNAL_REC_TARGET) && session_control(&s, a, JOURNAL_REC_BASE));
    /* GENERATION once for both, BASE twice, one TARGET, one VIEW */
    REQUIRE(s.controls == 5);
    REQUIRE(journal_range_allowed(s.r.j, k));
    submit_delete(&s.r, a, 2, 6);
    submit_restore(&s.r, a, 0, k, 4, 3);
    submit_insert(&s.r, a, 7, "!");
    session_close(&s);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && says(&s, a, "4560189!") && says(&s, b, "0123456789"));
    REQUIRE(session_buffer(&s, a)->current_id > 80 - 10 && session_buffer(&s, a)->saved_id == 70);
    REQUIRE(session_buffer(&s, a)->current_id != 70);
    session_close(&s);
    place_remove(&p);
}

/* Interleavings of Astra 1.5, each cut everywhere. */
static journal_request *checkpoint_begin(session *s, uint64_t owner, const char *text, uint64_t id)
{
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    journal_request *q = NULL;
    REQUIRE(piece_open_copy(reserve, (const uint8_t *)text, strlen(text), &t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(t, &snap) == PIECE_OK);
    REQUIRE(journal_checkpoint_request(s->r.j, owner, snap, (journal_checkpoint_goal){.current_id = id}, NULL, NULL,
                                       NULL, &q) == JOURNAL_OK);
    piece_snapshot_release(snap);
    piece_close(t);
    return q;
}

static void t_cut_checkpoint(void) /* 1.5 a, b, c */
{
    place p = place_new();
    session s;
    truth t = {0};
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    submit_insert(&s.r, a, 0, "x");
    tell(&t, &s, a, "x");
    journal_request *q = checkpoint_begin(&s, a, "x", 5);
    submit_insert(&s.r, a, 1, "!");
    tell(&t, &s, a, "x!");
    submit_insert(&s.r, b, 0, "k");
    tell(&t, &s, b, "k");
    journal_position through = journal_request_result(q).position;
    REQUIRE(session_wait(&s, q).status == JOURNAL_OK);
    through = journal_request_result(q).position;
    journal_request_release(q);
    REQUIRE(journal_sync(s.r.j, NULL, through, &q) == JOURNAL_OK);
    journal_result got = session_finish(&s, q);
    REQUIRE(got.publication == JOURNAL_DURABLE && got.position.file_end >= through.file_end);
    REQUIRE(!strcmp(told_at(&t, got.position.file_end, a), "x!")); /* what M keeps at least */
    submit_insert(&s.r, a, 2, "?");
    tell(&t, &s, a, "x!?");
    session_close(&s);
    check_cuts(&t, p.path, 0);
    place_remove(&p);
}

static void t_cut_two_checkpoints(void) /* 1.5 d: the second closes first */
{
    place p = place_new();
    session s;
    truth t = {0};
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    char big[2 * JOURNAL_LITERAL_LIMIT];
    memset(big, 'a', sizeof big);
    submit_insert(&s.r, a, 0, "aa");
    tell(&t, &s, a, "aa");
    submit_insert(&s.r, b, 0, "b");
    tell(&t, &s, b, "b");
    journal_request *slow = checkpoint_begin(&s, a, "aa", 5), *fast = checkpoint_begin(&s, b, "b", 6);
    submit_insert(&s.r, b, 1, "c");
    tell(&t, &s, b, "bc");
    /* A superseding request restarts A's group behind B's. */
    submit_insert(&s.r, a, 2, "z");
    tell(&t, &s, a, "aaz");
    journal_position now = {0};
    journal_command *c = key_begin(&s.r, a, 1);
    fill_insert(c, 0, "y", 1);
    journal_request *key_request = journal_command_final(c);
    now = journal_request_result(key_request).position;
    journal_request_release(key_request);
    tell(&t, &s, a, "yaaz");
    piece_tree *tree = NULL;
    piece_snapshot *snap = NULL;
    journal_request *again = NULL;
    REQUIRE(piece_open_copy(reserve, (const uint8_t *)"yaaz", 4, &tree) == PIECE_OK);
    REQUIRE(piece_snapshot_take(tree, &snap) == PIECE_OK);
    REQUIRE(journal_checkpoint_request(s.r.j, a, snap, (journal_checkpoint_goal){.minimum = now, .current_id = 9},
                                       NULL, NULL, NULL, &again) == JOURNAL_OK);
    piece_snapshot_release(snap);
    piece_close(tree);
    REQUIRE(session_finish(&s, fast).status == JOURNAL_OK);
    REQUIRE(session_finish(&s, slow).status == JOURNAL_SUPERSEDED);
    REQUIRE(session_finish(&s, again).status == JOURNAL_OK);
    session_close(&s);
    check_cuts(&t, p.path, 0);
    place_remove(&p);
}

static void t_cut_commands(void) /* 1.5 e, f */
{
    place p = place_new();
    session s;
    truth t = {0};
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    submit_insert(&s.r, a, 0, "aaaa");
    tell(&t, &s, a, "aaaa");
    submit_insert(&s.r, b, 0, "bbbb");
    tell(&t, &s, b, "bbbb");
    journal_request *q = checkpoint_begin(&s, a, "aaaa", 5);
    journal_command *g = NULL;
    REQUIRE(group_begin(&s.r, b, 2, &g) == JOURNAL_OK);
    REQUIRE(member_insert(g, 0, '1') == JOURNAL_OK);
    session_turn(&s);
    type_key(&s.r, a, 4, 'k');
    tell(&t, &s, a, "aaaak");
    REQUIRE(member_insert(g, 1, '2') == JOURNAL_OK);
    journal_request_release(journal_command_final(g));
    tell(&t, &s, b, "12bbbb");
    REQUIRE(session_finish(&s, q).status == JOURNAL_OK);
    /* An aborted command, another buffer's key, then a new command. */
    REQUIRE(group_begin(&s.r, a, 2, &g) == JOURNAL_OK);
    REQUIRE(member_insert(g, 0, 'X') == JOURNAL_OK);
    journal_command_abort(g);
    type_key(&s.r, b, 0, '0');
    tell(&t, &s, b, "012bbbb");
    REQUIRE(group_begin(&s.r, a, 1, &g) == JOURNAL_OK);
    REQUIRE(member_insert(g, 0, 'n') == JOURNAL_OK);
    journal_request_release(journal_command_final(g));
    tell(&t, &s, a, "naaaak");
    type_key(&s.r, a, 0, 'm');
    tell(&t, &s, a, "mnaaaak");
    session_close(&s);
    check_cuts(&t, p.path, 0);
    place_remove(&p);
}

/* ---- files that changed (A23 T5) ---- */

static void t_foreign_base(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text"), *g = in_place(&p, "gone");
    session s;
    put_file(f, "original", 8);
    put_file(g, "other", 5);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r), c = rig_owner(&s.r);
    submit_open(&s.r, a, f, 1);
    submit_insert(&s.r, a, 8, " typed");
    uint64_t gone = submit_open(&s.r, b, g, 2);
    REQUIRE(journal_range_allowed(s.r.j, gone));
    submit_insert(&s.r, b, 0, "self ");
    submit_checkpoint(&s, b, "self other", 10, 3, 2, NULL);
    submit_insert(&s.r, b, 10, "+");
    submit_insert(&s.r, c, 0, "untitled");
    session_close(&s);
    size_t n;
    uint8_t *before = get_file(p.path, &n);
    put_foreign(f, "0riginal", 8);
    REQUIRE(unlink(g) == 0);
    for (int again = 0; again < 2; again++) {
        restart(&s, &p);
        REQUIRE(s.result.status == JOURNAL_SOURCE && s.damages == 0);
        found_buffer *lost = session_buffer(&s, a);
        REQUIRE(lost && !lost->tree && lost->explained && lost->saved_id == 0);
        /* The literals are on offer: the image holds the typed text. */
        REQUIRE(s.image_size == n && memmem(s.image, n, " typed", 6) != NULL);
        REQUIRE(says(&s, b, "self other+") && session_buffer(&s, b)->saved_id == 0);
        REQUIRE(says(&s, c, "untitled"));
        REQUIRE(!journal_range_allowed(s.r.j, gone)); /* nobody may refer to it again */
        REQUIRE(file_is(p.path, before, n));
        REQUIRE(journal_state(s.r.j) == JOURNAL_HEALTHY);
        session_close(&s);
    }
    free(before);
    place_remove(&p);
}

/* The rule for L5: an unresolved buffer whose current id is the content id of
 * its newest BASE or FINISHED has no unsaved text. */
static void t_untouched(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text"), *g = in_place(&p, "saved");
    session s;
    put_file(f, "text", 4);
    put_file(g, "ne", 2);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    submit_open(&s.r, a, f, 1);
    uint64_t k = submit_open(&s.r, b, g, 2);
    submit_insert(&s.r, b, 2, "w");
    save_all(&s.r, b, k, g, "new", 3, 7);
    session_close(&s);
    put_foreign(f, "TEXT", 4);
    put_foreign(g, "NEW", 3);
    for (int typed = 0; typed < 2; typed++) {
        restart(&s, &p);
        found_buffer *base = session_buffer(&s, a), *finished = session_buffer(&s, b);
        REQUIRE(!base->tree && !finished->tree && !base->saved_id && !finished->saved_id);
        REQUIRE((base->current_id == 1) == !typed && (finished->current_id == 7) == !typed);
        submit_insert(&s.r, a, 0, "+");
        submit_insert(&s.r, b, 0, "+");
        session_close(&s);
    }
    place_remove(&p);
}

/* Same size and mtime, written over in place past the prefix: only ctime tells. */
static void t_overwritten_base(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    char text[2 * JOURNAL_PREFIX_BYTES];
    memset(text, 't', sizeof text);
    put_file(f, text, sizeof text);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r);
    submit_open(&s.r, a, f, 1);
    session_close(&s);
    struct stat st;
    REQUIRE(stat(f, &st) == 0);
    os_sleep_ns(20000000);
    int fd = open(f, O_WRONLY | O_CLOEXEC);
    REQUIRE(pwrite(fd, "OR", 2, JOURNAL_PREFIX_BYTES + 9) == 2 && futimens(fd, (struct timespec[2]){st.st_atim, st.st_mtim}) == 0);
    close(fd);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_SOURCE && !session_buffer(&s, a)->tree);
    session_close(&s);
    place_remove(&p);
}

static const char *racing;
static void replace_racing(void) { put_foreign(racing, "RACE", 4); }

/* The file is replaced after it proved itself, before its bytes are used. */
static void t_source_race(void)
{
    for (int with_checkpoint = 0; with_checkpoint < 2; with_checkpoint++) {
        place p = place_new();
        const char *f = in_place(&p, "text");
        session s;
        put_file(f, "file", 4);
        restart(&s, &p);
        uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
        uint64_t k = submit_open(&s.r, a, f, 1);
        submit_insert(&s.r, b, 0, "b");
        submit_restore(&s.r, b, 1, k, 0, 4);
        if (with_checkpoint) submit_checkpoint(&s, b, "bfile", 5, 3, 0, NULL);
        session_close(&s);
        racing = f;
        before_open = replace_racing;
        restart(&s, &p);
        REQUIRE(!before_open && s.result.status == JOURNAL_SOURCE);
        REQUIRE(!session_buffer(&s, a)->tree);
        if (with_checkpoint) REQUIRE(says(&s, b, "bfile"));
        session_close(&s);
        place_remove(&p);
    }
    /* The same during a copied range. */
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    put_file(f, "file", 4);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    uint64_t k = submit_open(&s.r, a, f, 1);
    journal_command *c = NULL;
    journal_member_claim m = {.count = 2, .framed_bytes = 41 + 64, .largest_frame = 64};
    submit_insert(&s.r, b, 0, "b");
    REQUIRE(journal_command_begin(s.r.j, b, m, JOURNAL_REC_COMMAND_COMMIT, 0, &c) == JOURNAL_OK);
    REQUIRE(member_insert(c, 0, '>') == JOURNAL_OK);
    size_t n = 0;
    journal_restore v = {2, k, 0, 4};
    REQUIRE(journal_restore_encode(journal_command_payload(c), 32, &n, &v) == JOURNAL_CODEC_OK);
    REQUIRE(journal_command_member(c, JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE, 32) == JOURNAL_OK);
    journal_request_release(journal_command_final(c));
    session_close(&s);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && says(&s, b, ">bfile"));
    session_close(&s);
    racing = f;
    before_fetch = replace_racing;
    restart(&s, &p);
    REQUIRE(!before_fetch && s.result.status == JOURNAL_SOURCE);
    REQUIRE(says(&s, a, "file") && !session_buffer(&s, b)->tree); /* a was read before the race */
    session_close(&s);
    place_remove(&p);
}

static size_t append_record(uint8_t *whole, size_t n, journal_record_type type, uint64_t sequence, uint64_t owner,
                            const uint8_t *payload, size_t len)
{
    size_t did = 0;
    REQUIRE(journal_record_encode(whole + n, 4096, &did, type, sequence, owner, payload, len,
                                  n - JOURNAL_PREAMBLE_BYTES) == JOURNAL_CODEC_OK);
    return n + did;
}

/* A key becomes by-value between a member that names it and the COMMIT. No
 * writer of ours does that; the reader calls the command unresolved, and
 * recovery must not apply it, however good the file still is. */
static void t_displaced_member(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    put_file(f, "file", 4);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r);
    uint64_t k = submit_open(&s.r, a, f, 1);
    size_t n;
    uint8_t *bytes = get_file(p.path, &n), *whole = malloc(n + 4 * 4096), payload[72 + 256];
    REQUIRE(whole != NULL);
    memcpy(whole, bytes, n);
    free(bytes);
    session_close(&s);
    uint64_t sequence = 2; /* GENERATION, BASE */
    size_t len = 0;
    journal_restore v = {0, k, 0, 4};
    n = append_record(whole, n, JOURNAL_REC_COMMAND_BEGIN, ++sequence, a, NULL, 0);
    REQUIRE(journal_restore_encode(payload, sizeof payload, &len, &v) == JOURNAL_CODEC_OK);
    n = append_record(whole, n, JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE, ++sequence, a, payload, len);
    size_t plain = append_record(whole, n, JOURNAL_REC_COMMAND_COMMIT, sequence + 1, a, NULL, 0);
    put_file(p.path, whole, plain);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && says(&s, a, "filefile"));
    session_close(&s);
    journal_generation g = generation_of(f, k);
    g.flags = JOURNAL_GENERATION_VALUE_ONLY;
    REQUIRE(journal_generation_encode(payload, sizeof payload, &len, &g) == JOURNAL_CODEC_OK);
    n = append_record(whole, n, JOURNAL_REC_GENERATION, ++sequence, 0, payload, len);
    n = append_record(whole, n, JOURNAL_REC_COMMAND_COMMIT, ++sequence, a, NULL, 0);
    put_file(p.path, whole, n);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_SOURCE && !session_buffer(&s, a)->tree);
    REQUIRE(!journal_range_allowed(s.r.j, k));
    session_close(&s);
    free(whole);
    place_remove(&p);
}

/* A range of another file, longer than one read window. */
static void t_copied_range(void)
{
    place p = place_new();
    const char *f = in_place(&p, "big");
    size_t n = 2 * RECOVERY_WINDOW + 12345;
    uint8_t *bytes = malloc(n + 2);
    REQUIRE(bytes != NULL);
    for (size_t i = 0; i < n; i++) bytes[i + 1] = (uint8_t)(i * 7 + (i >> 11));
    put_file(f, bytes + 1, n);
    session s;
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    uint64_t k = submit_open(&s.r, a, f, 1);
    submit_insert(&s.r, b, 0, "<>");
    submit_restore(&s.r, b, 1, k, 0, n);
    session_close(&s);
    restart(&s, &p);
    bytes[0] = '<';
    bytes = realloc(bytes, n + 2);
    REQUIRE(bytes != NULL);
    bytes[n + 1] = '>';
    REQUIRE(s.result.status == JOURNAL_OK && text_is(&s, b, bytes, n + 2) && text_is(&s, a, bytes + 1, n));
    session_close(&s);
    free(bytes);
    place_remove(&p);
}

/* A file over the copy threshold: the tree reads it in place, its backing
 * validates through the file module, and a checkpoint's ranges stay ranges. */
static void t_mapped(void)
{
    place p = place_new();
    const char *f = in_place(&p, "sparse");
    uint64_t size = file_default_copy_threshold() + 4096;
    int fd = open(f, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    REQUIRE(fd >= 0 && ftruncate(fd, (off_t)size) == 0);
    REQUIRE(pwrite(fd, "head", 4, 0) == 4 && pwrite(fd, "tail", 4, (off_t)size - 4) == 4 && close(fd) == 0);
    session s;
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    uint64_t k = submit_open(&s.r, a, f, 1);
    submit_delete(&s.r, a, 4, size - 8);
    REQUIRE(submit_open(&s.r, b, f, 2) == k);
    submit_checkpoint(&s, b, "small", 5, 3, 0, NULL);
    submit_restore(&s.r, b, 5, k, size - 4, 4);
    session_close(&s);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && says(&s, a, "headtail") && says(&s, b, "smalltail"));
    for (int i = 0; i < 2; i++) {
        piece_tree *t = session_buffer(&s, i ? b : a)->tree;
        const piece_backing *back = piece_view_backing(piece_tree_view(t));
        REQUIRE(back && back->len == size && file_backing_validate(NULL, back));
        REQUIRE(piece_add_length(t) == (i ? 5 : 0)); /* no byte of the file was copied */
    }
    session_close(&s);
    place_remove(&p);
}

/* ---- saves ---- */

/* T1: old text until the rename, new text from it, at every cut; a terminal
 * settles it. Then the save is finished by the session that found it open. */
/* Starts on an image whose save of owner a is open after its rename, ends the
 * save as savectl does, always from GENERATION on, and starts again. */
static void end_open_save(const place *q, const uint8_t *bytes, size_t n, uint64_t a, uint64_t displaced,
                          const saving *v)
{
    session s;
    put_file(q->path, bytes, n);
    restart(&s, q);
    found_buffer *b = session_buffer(&s, a);
    REQUIRE(says(&s, a, "old+#~") && b->pending && b->saved_id == 0);
    REQUIRE(!journal_range_allowed(s.r.j, v->info.new_key) && !journal_range_allowed(s.r.j, displaced));
    saving_declared(&s.r, v);
    journal_result done = saving_finished(&s.r, v);
    journal_request *sync = NULL;
    REQUIRE(journal_sync(s.r.j, b->pending, done.position, &sync) == JOURNAL_OK);
    REQUIRE(session_finish(&s, sync).publication == JOURNAL_DURABLE);
    REQUIRE(journal_range_allowed(s.r.j, v->info.new_key));
    session_close(&s);
    restart(&s, q);
    b = session_buffer(&s, a);
    REQUIRE(s.result.status == JOURNAL_OK && says(&s, a, "old+#~") && !b->pending && b->saved_id == 2);
    REQUIRE(b->current_id != 2 && journal_range_allowed(s.r.j, v->info.new_key));
    session_close(&s);
}

static void t_save(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    truth t = {0};
    put_file(f, "old", 3);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r);
    uint64_t k = submit_open(&s.r, a, f, 1);
    tell(&t, &s, a, "old");
    submit_insert(&s.r, a, 3, "+");
    tell(&t, &s, a, "old+");
    saving v;
    saving_begin(&s.r, &v, a, k, f, "old+", 4, 2);
    submit_insert(&s.r, a, 4, "#");
    tell(&t, &s, a, "old+#");
    size_t from = (size_t)image_end(&s);
    saving_prepared(&s.r, &v);
    submit_insert(&s.r, a, 5, "~");
    tell(&t, &s, a, "old+#~");
    check_cuts(&t, p.path, 0); /* before the rename */
    session old;
    place q = place_new();
    size_t n;
    uint8_t *bytes = get_file(p.path, &n);
    put_file(q.path, bytes, n);
    restart(&old, &q);
    REQUIRE(says(&old, a, "old+#~") && session_buffer(&old, a)->pending && session_buffer(&old, a)->saved_id == 1);
    REQUIRE(session_control(&old, a, JOURNAL_REC_SAVE));
    submit_cancelled(&old.r, a, v.info.token, 0, 1); /* nothing was installed */
    session_close(&old);
    restart(&old, &q);
    REQUIRE(says(&old, a, "old+#~") && !session_buffer(&old, a)->pending && session_buffer(&old, a)->saved_id == 1);
    REQUIRE(!journal_range_allowed(old.r.j, v.info.new_key));
    session_close(&old);

    REQUIRE(rename(v.temp, f) == 0);
    size_t open_end = (size_t)image_end(&s);
    saving_declared(&s.r, &v);
    size_t declared_end = (size_t)image_end(&s);
    check_cuts(&t, p.path, from + 1 + 168 + strlen(f)); /* PREPARED whole, the name is ours */
    /* The next session finds it open, with and without the declaration. */
    for (int declared = 0; declared < 2; declared++) {
        free(bytes);
        bytes = get_file(p.path, &n);
        end_open_save(&q, bytes, declared ? declared_end : open_end, a, k, &v);
    }
    free(bytes);
    saving_finished(&s.r, &v);
    journal_cutoff_release(v.cutoff);
    session_close(&s);
    check_cuts(&t, p.path, declared_end);
    /* Its times moved after the declaration, which no longer proves it. */
    REQUIRE(chmod(f, 0640) == 0);
    bytes = get_file(p.path, &n);
    end_open_save(&q, bytes, declared_end, a, k, &v);
    free(bytes);
    /* Somebody replaces the saved file: its text is not ours to guess. */
    put_foreign(f, "old+", 4);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_SOURCE && !session_buffer(&s, a)->tree);
    session_close(&s);
    place_remove(&q);
    place_remove(&p);
}

/* The session that takes over an open save declares something that is not the
 * saved file. The reader ignores it, and the first declaration still gives the
 * text (A39). */
static void t_staged_foreign(void)
{
    for (int wrong = 0; wrong < 5; wrong++) {
        place p = place_new();
        const char *f = in_place(&p, "text"), *g = in_place(&p, "else");
        session s;
        put_file(f, "save", 4);
        put_file(g, "saved", 5);
        restart(&s, &p);
        uint64_t a = rig_owner(&s.r), k = submit_open(&s.r, a, f, 1);
        submit_insert(&s.r, a, 4, "d");
        saving v;
        saving_begin(&s.r, &v, a, k, f, "saved", 5, 2);
        saving_prepared(&s.r, &v);
        REQUIRE(rename(v.temp, f) == 0);
        journal_generation d = generation_of(f, v.info.new_key);
        if (wrong == 4) d.flags = JOURNAL_GENERATION_VALUE_ONLY;
        submit_generation(&s.r, &d);
        submit_insert(&s.r, a, 5, "+");
        session_drop(&s);
        journal_cutoff_release(v.cutoff);
        session_close(&s);
        restart(&s, &p);
        REQUIRE(says(&s, a, "saved+") && session_buffer(&s, a)->pending);
        d = generation_of(f, v.info.new_key);
        journal_generation other = generation_of(g, v.info.new_key);
        if (wrong < 4) d.identity.ctime_ns++;
        if (wrong == 1) d.identity.index_low = other.identity.index_low;
        if (wrong == 2) d.identity.size = d.prefix_len = 4;
        if (wrong == 3) d.location = other.location;
        submit_generation(&s.r, &d);
        saving_finished(&s.r, &v);
        session_close(&s);
        restart(&s, &p);
        /* wrong 0: an honest one with other times is the one that counts, and
         * the content of the whole file still vouches for the text. */
        REQUIRE(s.result.status == JOURNAL_OK && says(&s, a, "saved+") && !session_buffer(&s, a)->pending);
        REQUIRE(session_buffer(&s, a)->saved_id == 2);
        REQUIRE(journal_range_allowed(s.r.j, v.info.new_key)); /* wrong 4: the newer one has no flag */
        const journal_frame *decl = session_control(&s, 0, JOURNAL_REC_GENERATION);
        journal_generation active;
        REQUIRE(decl && journal_generation_decode(decl, &active) == JOURNAL_CODEC_OK);
        REQUIRE((active.identity.ctime_ns == d.identity.ctime_ns) == (wrong == 0 || wrong == 4));
        session_close(&s);
        place_remove(&p);
    }
}

/* ---- ctime alone moved (v2-5ps) ---- */

/* Bytes over the prefix limit, so that only a save attests the whole. */
static char *long_text(size_t n)
{
    char *t = malloc(n + 1);
    REQUIRE(t != NULL);
    for (size_t i = 0; i < n; i++) t[i] = (char)('a' + (i * 7 + (i >> 11)) % 26);
    t[n] = 0;
    return t;
}

/* What a buffer must hold: the file, then what was typed at its end. */
static void require_text(session *s, uint64_t owner, const char *saved, const char *typed)
{
    size_t n = strlen(saved), k = strlen(typed);
    char *want = malloc(n + k + 1);
    REQUIRE(want != NULL);
    memcpy(want, saved, n);
    memcpy(want + n, typed, k + 1);
    REQUIRE(text_is(s, owner, want, n + k));
    free(want);
}

/* A place whose owner a saved text at f and typed ~ afterwards. */
static uint64_t saved_and_typed(const place *p, const char *f, const char *text, uint64_t *key)
{
    session s;
    restart(&s, p);
    uint64_t a = rig_owner(&s.r);
    size_t n = strlen(text);
    /* Opened with all but the last byte, whose file the save then replaces: so
     * the saved file is the only origin of the text. */
    put_file(f, n ? text : "x", n ? n - 1 : 1);
    uint64_t k = submit_open(&s.r, a, f, 1);
    if (n) submit_insert(&s.r, a, n - 1, text + n - 1);
    else submit_delete(&s.r, a, 0, 1);
    *key = save_all(&s.r, a, k, f, text, n, 3);
    submit_insert(&s.r, a, n, "~");
    session_close(&s);
    return a;
}

/* The mode changes after a finished save: the text comes back with what was
 * typed since, over two restarts, and the file still counts as saved. */
static void t_mode_saved(void)
{
    static const size_t sizes[] = {0, 5, JOURNAL_PREFIX_BYTES, JOURNAL_PREFIX_BYTES + 1, 2 * RECOVERY_WINDOW + 77};
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        place p = place_new();
        const char *f = in_place(&p, "text");
        char *text = long_text(sizes[i]);
        uint64_t k, a = saved_and_typed(&p, f, text, &k);
        session s;
        uint64_t before = atomic_load(&bytes_read);
        restart(&s, &p);
        uint64_t plain = atomic_load(&bytes_read) - before;
        REQUIRE(s.result.status == JOURNAL_OK);
        session_close(&s);
        change_mode(f);
        before = atomic_load(&bytes_read);
        restart(&s, &p);
        uint64_t checked = atomic_load(&bytes_read) - before;
        REQUIRE(checked - plain == sizes[i] - (sizes[i] < JOURNAL_PREFIX_BYTES ? sizes[i] : JOURNAL_PREFIX_BYTES));
        REQUIRE(s.result.status == JOURNAL_OK && session_buffer(&s, a)->saved_id == 3);
        require_text(&s, a, text, "~");
        REQUIRE(journal_range_allowed(s.r.j, k)); /* and its ranges may be used */
        submit_insert(&s.r, a, sizes[i] + 1, "!");
        if (sizes[i]) submit_restore(&s.r, a, sizes[i] + 2, k, sizes[i] - 1, 1);
        char typed[4] = {'~', '!', sizes[i] ? text[sizes[i] - 1] : 0, 0};
        session_close(&s);
        for (int again = 0; again < 2; again++) {
            restart(&s, &p);
            REQUIRE(s.result.status == JOURNAL_OK && session_buffer(&s, a)->saved_id == 3);
            require_text(&s, a, text, typed);
            session_close(&s);
            change_mode(f); /* and once more */
        }
        free(text);
        place_remove(&p);
    }
}

/* The start itself declares nothing: the image stays as it was. */
static void t_mode_no_record(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    char *text = long_text(10000);
    uint64_t k, a = saved_and_typed(&p, f, text, &k);
    change_mode(f);
    size_t n;
    uint8_t *bytes = get_file(p.path, &n);
    session s;
    restart(&s, &p);
    require_text(&s, a, text, "~");
    session_close(&s);
    REQUIRE(file_is(p.path, bytes, n));
    free(bytes);
    free(text);
    place_remove(&p);
}

/* Other bytes under the same inode, size and mtime, or the same bytes with
 * another mtime: never the text. */
static void t_mode_foreign(void)
{
    for (int kind = 0; kind < 4; kind++) {
        place p = place_new();
        const char *f = in_place(&p, "text");
        char *text = long_text(3 * JOURNAL_PREFIX_BYTES);
        uint64_t k, a = saved_and_typed(&p, f, text, &k);
        size_t n = strlen(text), whole = 0;
        switch (kind) {
        case 0: put_inside(f, JOURNAL_PREFIX_BYTES + 9, "OR", 2); whole = n; break;
        case 1: put_inside(f, n - 1, "#", 1); whole = n; break;
        case 2: REQUIRE(utimensat(AT_FDCWD, f, NULL, 0) == 0); break;
        default: put_foreign(f, text, n); break;
        }
        session s;
        uint64_t before = atomic_load(&bytes_read);
        struct stat named;
        REQUIRE(stat(p.path, &named) == 0);
        for (int again = 0; again < 2; again++) {
            restart(&s, &p);
            REQUIRE(s.result.status == JOURNAL_SOURCE);
            /* A file that differs in more than ctime is not even read. */
            REQUIRE(again || atomic_load(&bytes_read) - before == (uint64_t)named.st_size + whole);
            REQUIRE(!session_buffer(&s, a)->tree && !session_buffer(&s, a)->saved_id);
            REQUIRE(!journal_range_allowed(s.r.j, k));
            REQUIRE(memmem(s.image, s.image_size, "~", 1) != NULL);
            session_close(&s);
        }
        free(text);
        place_remove(&p);
    }
}

static void racing_mode(void) { change_mode(racing); }
static void racing_bytes(void) { put_inside(racing, 3, "XY", 2); }
static void racing_again(void) /* the same bytes under a new inode */
{
    size_t n;
    uint8_t *bytes = get_file(racing, &n);
    put_foreign(racing, bytes, n);
    free(bytes);
}
static void racing_gone(void) { REQUIRE(unlink(racing) == 0); }

static void (*const racing_acts[])(void) = {racing_mode, racing_bytes, racing_again, racing_gone};

/* The same when a checkpoint holds the text, so nobody opens the file later:
 * the text is there, but no file is known to hold what was saved. */
static void t_mode_race_saved(void)
{
    for (size_t i = 0; i < 4; i++) {
        place p = place_new();
        const char *f = in_place(&p, "text");
        char *text = long_text(RECOVERY_WINDOW + 77);
        uint64_t k, a = saved_and_typed(&p, f, text, &k);
        session s;
        restart(&s, &p);
        submit_checkpoint(&s, a, "short", 5, 4, 3, NULL);
        session_close(&s);
        change_mode(f);
        restart(&s, &p);
        REQUIRE(says(&s, a, "short") && session_buffer(&s, a)->saved_id == 3);
        session_close(&s);
        racing = f;
        during_at = RECOVERY_WINDOW;
        atomic_store(&during_read, racing_acts[i]);
        restart(&s, &p);
        REQUIRE(!atomic_load(&during_read) && s.result.status == JOURNAL_OK && says(&s, a, "short"));
        REQUIRE(session_buffer(&s, a)->saved_id == 0 && !journal_range_allowed(s.r.j, k));
        session_close(&s);
        free(text);
        place_remove(&p);
    }
}

static char folder[256], elsewhere[256];
static void racing_folder(void) { REQUIRE(rename(folder, elsewhere) == 0); }

/* The folder above the file goes away during the read: the file held open has
 * not moved in any way, and only its name tells. */
static void t_mode_race_folder(void)
{
    place p = place_new();
    REQUIRE(snprintf(folder, sizeof folder, "%s/sub", p.dir) < (int)sizeof folder);
    REQUIRE(snprintf(elsewhere, sizeof elsewhere, "%s/away", p.dir) < (int)sizeof elsewhere);
    REQUIRE(mkdir(folder, 0700) == 0);
    const char *f = in_place(&p, "sub/text");
    char *text = long_text(RECOVERY_WINDOW + 77);
    uint64_t k, a = saved_and_typed(&p, f, text, &k);
    session s;
    restart(&s, &p);
    submit_checkpoint(&s, a, "short", 5, 4, 3, NULL);
    session_close(&s);
    change_mode(f);
    during_at = RECOVERY_WINDOW;
    atomic_store(&during_read, racing_folder);
    restart(&s, &p);
    REQUIRE(!atomic_load(&during_read) && says(&s, a, "short") && session_buffer(&s, a)->saved_id == 0);
    session_close(&s);
    REQUIRE(rename(elsewhere, folder) == 0);
    restart(&s, &p);
    REQUIRE(says(&s, a, "short") && session_buffer(&s, a)->saved_id == 3);
    session_close(&s);
    REQUIRE(unlink(f) == 0 && rmdir(folder) == 0);
    free(text);
    place_remove(&p);
}

/* The file, or its name, changes while it is read. */
static void t_mode_race(void)
{
    for (size_t i = 0; i < 4; i++) {
        place p = place_new();
        const char *f = in_place(&p, "text");
        char *text = long_text(2 * RECOVERY_WINDOW + 77);
        uint64_t k, a = saved_and_typed(&p, f, text, &k);
        change_mode(f);
        racing = f;
        during_at = RECOVERY_WINDOW;
        atomic_store(&during_read, racing_acts[i]);
        session s;
        restart(&s, &p);
        REQUIRE(!atomic_load(&during_read) && s.result.status == JOURNAL_SOURCE && !session_buffer(&s, a)->tree);
        REQUIRE(!journal_range_allowed(s.r.j, k));
        session_close(&s);
        if (i == 0) { /* quiet again, so the next start can */
            restart(&s, &p);
            require_text(&s, a, text, "~");
            session_close(&s);
            /* It moves once more, after the proof and before the file is opened. */
            before_open = racing_mode;
            restart(&s, &p);
            REQUIRE(!before_open && !session_buffer(&s, a)->tree);
            session_close(&s);
        }
        free(text);
        place_remove(&p);
    }
}

/* A worker held in the middle of a read, for as long as the UI looks around. */
static _Atomic bool held, let_go;
static void hold(void)
{
    atomic_store(&held, true);
    while (!atomic_load(&let_go)) os_sleep_ns(20000);
}

static void hold_at(uint64_t at)
{
    atomic_store(&held, false);
    atomic_store(&let_go, false);
    during_at = at;
    atomic_store(&during_read, hold);
}

static void begin_held(session *s, const place *p)
{
    *s = (session){.r = {.pool = pool, .fd = -1}, .reserve = reserve};
    REQUIRE(journal_recover(&s->r.j, p->path, pool, reserve, &s->recovery) == JOURNAL_OK);
    journal_checking now = {.size = 99};
    REQUIRE(!journal_recovery_checking(s->recovery, &now) && now.size == 99 && !now.path);
    while (!atomic_load(&held)) os_sleep_ns(20000);
}

/* The window can say which file is being read, and how far that is. */
static void t_checking(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    size_t n = RECOVERY_NOTE_BYTES + 5;
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r);
    int fd = open(f, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    REQUIRE(fd >= 0 && ftruncate(fd, 1) == 0 && close(fd) == 0);
    uint64_t k = submit_open(&s.r, a, f, 1);
    /* The save's text is a sparse file: no bytes are written for it. */
    uint8_t *zeros = calloc(1, n);
    REQUIRE(zeros != NULL);
    submit_restore(&s.r, a, 1, k, 0, 1);
    saving v;
    saving_begin(&s.r, &v, a, k, f, "", 0, 2);
    fd = open(v.temp, O_RDWR | O_CLOEXEC);
    REQUIRE(fd >= 0 && ftruncate(fd, (off_t)n) == 0 && close(fd) == 0);
    v.size = n;
    v.witness.size = n;
    v.witness.content_crc32c = journal_crc32c(zeros, n);
    saving_prepared(&s.r, &v);
    REQUIRE(rename(v.temp, f) == 0);
    saving_declared(&s.r, &v);
    saving_finished(&s.r, &v);
    journal_cutoff_release(v.cutoff);
    session_close(&s);
    change_mode(f);
    hold_at(RECOVERY_NOTE_BYTES);
    begin_held(&s, &p);
    journal_checking now = {0};
    for (int turn = 0; turn < 100 && now.done != RECOVERY_NOTE_BYTES; turn++) {
        session_turn(&s);
        REQUIRE(journal_request_result(s.recovery).status == JOURNAL_WAIT);
        (void)journal_recovery_checking(s.recovery, &now);
    }
    REQUIRE(now.path_len == strlen(f) && !memcmp(now.path, f, now.path_len));
    REQUIRE(now.done == RECOVERY_NOTE_BYTES && now.size == n);
    atomic_store(&let_go, true);
    REQUIRE(session_wait(&s, s.recovery).status == JOURNAL_OK);
    REQUIRE(!journal_recovery_checking(s.recovery, &now)); /* over */
    journal_recovery_item item;
    REQUIRE(journal_recovery_next(s.recovery, &item) && item.kind == JOURNAL_BUFFER && item.value.buffer.tree);
    REQUIRE(tree_is(item.value.buffer.tree, zeros, n));
    piece_close(item.value.buffer.tree);
    session_close(&s);
    free(zeros);
    place_remove(&p);
}

/* The window closes during the read. The image stays byte for byte what it
 * was, torn tail included, and the next start has the text. */
static void t_checking_closed(void)
{
    for (int torn = 0; torn < 2; torn++) {
        place p = place_new();
        const char *f = in_place(&p, "text");
        char *text = long_text(3 * RECOVERY_WINDOW + 77);
        uint64_t k, a = saved_and_typed(&p, f, text, &k);
        session s;
        size_t n;
        uint8_t *bytes = get_file(p.path, &n);
        if (torn) {
            size_t whole = n;
            restart(&s, &p);
            submit_insert(&s.r, a, 0, "lost");
            session_close(&s);
            free(bytes);
            bytes = get_file(p.path, &n);
            n -= 5;
            REQUIRE(n > whole);
            put_file(p.path, bytes, n);
        }
        change_mode(f);
        hold_at(RECOVERY_WINDOW);
        begin_held(&s, &p);
        uint64_t before = atomic_load(&bytes_read);
        steps_n = 0;
        journal_request_release(s.recovery);
        s.recovery = NULL;
        for (int turn = 0; turn < 20; turn++) { /* the worker is still in its read */
            REQUIRE(journal_close(s.r.j) == JOURNAL_WAIT && !journal_runnable(s.r.j));
            session_turn(&s);
        }
        atomic_store(&let_go, true);
        /* As L5 does it: asleep until the pool wakes it. */
        while (journal_close(s.r.j) != JOURNAL_OK) {
            session_turn(&s);
            os_sleep_ns(20000);
        }
        REQUIRE(atomic_load(&bytes_read) - before <= RECOVERY_WINDOW); /* the read under way, no more */
        REQUIRE(steps_n == 0 && file_is(p.path, bytes, n));
        restart(&s, &p);
        REQUIRE(s.result.status == JOURNAL_OK);
        require_text(&s, a, text, "~");
        session_close(&s);
        free(bytes);
        free(text);
        place_remove(&p);
    }
}

/* The request goes at every state a start passes through, on an image with a
 * torn tail, an open save, a copied range and a command group. The image is
 * repaired exactly if the repair had begun, and every source file is closed. */
static void t_abandoned(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text"), *g = in_place(&p, "save");
    session s;
    put_file(f, "file", 4);
    put_file(g, "old", 3);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r), c = rig_owner(&s.r);
    uint64_t k = submit_open(&s.r, a, f, 1);
    submit_insert(&s.r, b, 0, "b");
    journal_command *group = NULL;
    REQUIRE(group_begin(&s.r, b, 2, &group) == JOURNAL_OK);
    REQUIRE(member_insert(group, 0, '1') == JOURNAL_OK && member_insert(group, 1, '2') == JOURNAL_OK);
    journal_request_release(journal_command_final(group));
    submit_restore(&s.r, b, 3, k, 0, 4);
    uint64_t old = submit_open(&s.r, c, g, 2);
    saving v;
    saving_begin(&s.r, &v, c, old, g, "old", 3, 2);
    saving_prepared(&s.r, &v);
    size_t whole = (size_t)image_end(&s), n;
    submit_insert(&s.r, a, 0, "lost");
    session_drop(&s);
    journal_cutoff_release(v.cutoff);
    session_close(&s);
    uint8_t *bytes = get_file(p.path, &n);
    n -= 3;
    unsigned seen = 0; /* the steps with the worker, then those with the UI */
    bool over = false;
    for (unsigned state = 0; !over; state++) {
        put_file(p.path, bytes, n);
        sources_open = 0;
        s = (session){.r = {.pool = pool, .fd = -1}, .reserve = reserve};
        REQUIRE(journal_recover(&s.r.j, p.path, pool, reserve, &s.recovery) == JOURNAL_OK);
        const journal_recovery *r = journal_request_recovery(s.recovery);
        recovery_step step = r->step;
        recovery_lease lease = r->lease;
        for (unsigned i = 0, half = 0; i < state && !over; half++) {
            /* A turn in its two halves: mail, then service. */
            if (half % 2) journal_service(s.r.j);
            else (void)work_mailbox_drain(pool, session_route, s.r.j);
            over = journal_request_result(s.recovery).status != JOURNAL_WAIT;
            if (!over && r->step == step && r->lease == lease) {
                if (half % 2) os_sleep_ns(20000);
                continue;
            }
            step = r->step;
            lease = r->lease;
            i++;
        }
        const bool lent = lease == LEASE_LENT;
        if (!over) seen |= 1u << (step + (lent ? 0 : 16));
        const bool repaired = over || step == STEP_FINISH || (step == STEP_SETTLE && lent);
        session_close(&s);
        REQUIRE(sources_open == 0);
        REQUIRE(file_is(p.path, bytes, repaired ? whole : n));
    }
    const unsigned worker = 1u << STEP_LOAD | 1u << STEP_ACQUIRE | 1u << STEP_FETCH | 1u << STEP_SETTLE,
                   ui = 1u << STEP_BUFFER | 1u << STEP_CLOSE | 1u << STEP_REPLAY | 1u << STEP_FETCH |
                        1u << STEP_SETTLE | 1u << STEP_FINISH;
    REQUIRE((seen & worker) == worker && (seen >> 16 & ui) == ui);
    restart(&s, &p);
    REQUIRE(says(&s, a, "file") && says(&s, b, "12bfile") && says(&s, c, "old") && session_buffer(&s, c)->pending);
    session_close(&s);
    free(bytes);
    place_remove(&p);
}

/* No save attests a long file that was only opened. The draft stays: opening
 * the file again is another buffer, and later starts still have the first. */
static void t_mode_opened(void)
{
    place p = place_new();
    const char *f = in_place(&p, "long"), *g = in_place(&p, "short");
    char *text = long_text(JOURNAL_PREFIX_BYTES + 1);
    put_file(f, text, strlen(text));
    put_file(g, "short", 5);
    session s;
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    submit_open(&s.r, a, f, 1);
    submit_insert(&s.r, a, 0, "my draft");
    submit_open(&s.r, b, g, 2);
    submit_insert(&s.r, b, 5, "~");
    session_close(&s);
    change_mode(f);
    change_mode(g);
    struct stat named;
    REQUIRE(stat(p.path, &named) == 0);
    uint64_t before = atomic_load(&bytes_read);
    restart(&s, &p);
    /* Nothing attests the long one, so it is not read at all. */
    REQUIRE(atomic_load(&bytes_read) - before < (uint64_t)named.st_size + strlen(text));
    REQUIRE(s.result.status == JOURNAL_SOURCE && says(&s, b, "short~") && session_buffer(&s, b)->saved_id == 2);
    found_buffer *lost = session_buffer(&s, a);
    REQUIRE(lost && !lost->tree && lost->explained && lost->current_id != 1);
    /* Why: the declaration on offer differs from the file in ctime alone. */
    journal_base base;
    journal_generation was = {0}, now = generation_of(f, 0);
    REQUIRE(journal_base_decode(session_control(&s, a, JOURNAL_REC_BASE), &base) == JOURNAL_CODEC_OK);
    for (size_t i = 0; i < s.controls && was.key != base.generation_key; i++)
        if (s.control[i].type == JOURNAL_REC_GENERATION)
            REQUIRE(journal_generation_decode(&s.control[i], &was) == JOURNAL_CODEC_OK);
    REQUIRE(was.key == base.generation_key && was.identity.index_low == now.identity.index_low &&
            was.identity.size == now.identity.size && was.identity.mtime_ns == now.identity.mtime_ns &&
            was.identity.ctime_ns != now.identity.ctime_ns);
    uint64_t c = rig_owner(&s.r);
    REQUIRE(submit_open(&s.r, c, f, 3) != base.generation_key);
    submit_insert(&s.r, c, 0, "second ");
    submit_tabs(&s.r, (const uint64_t[]){c, b, a}, 3); /* the draft is kept in the list */
    save_all(&s.r, c, 0, f, "second", 6, 4);
    session_close(&s);
    for (int again = 0; again < 2; again++) {
        restart(&s, &p);
        lost = session_buffer(&s, a);
        REQUIRE(s.result.status == JOURNAL_SOURCE && lost && !lost->tree && lost->explained);
        REQUIRE(memmem(s.image, s.image_size, "my draft", 8) != NULL);
        REQUIRE(says(&s, c, "second"));
        session_close(&s);
    }
    free(text);
    place_remove(&p);
}

/* A clean buffer after a save comes back clean. */
static void t_saved_clean(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text"), *g = in_place(&p, "moved");
    session s;
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r);
    submit_insert(&s.r, a, 0, "new file");
    uint64_t k = save_all(&s.r, a, 0, f, "new file", 8, 4);
    session_close(&s);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && says(&s, a, "new file"));
    REQUIRE(session_buffer(&s, a)->current_id == 4 && session_buffer(&s, a)->saved_id == 4);
    REQUIRE(session_control(&s, a, JOURNAL_REC_SAVE));
    /* Bound elsewhere, the old file's id says nothing about that place. */
    put_file(g, "x", 1);
    submit_target(&s.r, a, g);
    REQUIRE(journal_range_allowed(s.r.j, k));
    session_close(&s);
    restart(&s, &p);
    REQUIRE(says(&s, a, "new file") && session_buffer(&s, a)->saved_id == 0);
    session_close(&s);
    place_remove(&p);
}

/* T5: a foreign file at the destination of an open save. A checkpoint made
 * before the cancel carries the text; without one it is unresolved. */
static void t_save_conflict(void)
{
    for (int kind = 0; kind < 3; kind++) { /* 2: our own temp, written over in place at the same length */
        const bool secured = kind == 1;
        place p = place_new();
        const char *f = in_place(&p, "text");
        session s;
        put_file(f, "disk", 4);
        restart(&s, &p);
        uint64_t a = rig_owner(&s.r);
        uint64_t k = submit_open(&s.r, a, f, 1);
        submit_insert(&s.r, a, 4, "!");
        saving v;
        saving_begin(&s.r, &v, a, k, f, "disk!", 5, 2);
        saving_prepared(&s.r, &v);
        REQUIRE(rename(v.temp, f) == 0);
        if (kind == 2) put_file(f, "DISK!", 5);
        else put_foreign(f, "alien", 5);
        journal_result c = {0};
        if (secured) c = submit_checkpoint(&s, a, "disk!", 5, 2, 0, NULL);
        s.buffer[s.buffers++] = (found_buffer){.owner = a, .pending = v.cutoff}; /* close releases it */
        session_close(&s);
        restart(&s, &p);
        found_buffer *b = session_buffer(&s, a);
        REQUIRE(b->pending && b->saved_id == 0);
        REQUIRE(s.result.status == (secured ? JOURNAL_OK : JOURNAL_SOURCE));
        if (secured) {
            REQUIRE(says(&s, a, "disk!"));
            submit_cancelled(&s.r, a, v.info.token, c.position.sequence, 0);
        } else {
            REQUIRE(!b->tree);
        }
        session_close(&s);
        restart(&s, &p);
        REQUIRE((session_buffer(&s, a)->tree != NULL) == secured);
        REQUIRE((session_buffer(&s, a)->pending != NULL) == !secured);
        session_close(&s);
        place_remove(&p);
    }
}

/* A37: whatever the image holds, an open save found in it can still end. */
/* Two open saves of one buffer, the older left by a session that never ended
 * it. Ending the older one leaves the newer one open. */
static void t_two_saves(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r);
    submit_insert(&s.r, a, 0, "one");
    saving v, w;
    saving_begin(&s.r, &v, a, 0, f, "one", 3, 2);
    saving_prepared(&s.r, &v);
    submit_insert(&s.r, a, 3, "two");
    size_t n;
    uint8_t *bytes = get_file(p.path, &n), payload[256];
    journal_cutoff_release(v.cutoff);
    session_close(&s);
    uint8_t *whole = malloc(n + 8 * 4096);
    REQUIRE(whole != NULL);
    memcpy(whole, bytes, n);
    free(bytes);
    /* PREPARED 1 INSERT, INSERT, PREPARED: the next record is the fourth. */
    w = v;
    w.info.token = v.info.token + 100;
    w.info.new_key = v.info.new_key + 100;
    size_t len = 0;
    journal_save prepared = {.phase = JOURNAL_SAVE_PREPARED, .token = w.info.token};
    prepared.prepared = (struct journal_save_prepared){
        .new_key = w.info.new_key, .snapshot_sequence = 3, .saved_content_id = 3,
        .expected_presence = JOURNAL_ABSENT, .witness = v.witness,
        .path = (const uint8_t *)v.path, .path_len = strlen(v.path)};
    REQUIRE(journal_save_encode(payload, sizeof payload, &len, &prepared) == JOURNAL_CODEC_OK);
    n = append_record(whole, n, JOURNAL_REC_SAVE, 4, a, payload, len);
    journal_save ended = {.phase = JOURNAL_SAVE_CANCELLED, .token = v.info.token};
    ended.cancelled.outcome = JOURNAL_SAVE_CANCEL_PRIOR_TARGET;
    for (int newer = 0; newer < 2; newer++) { /* and the other way round */
        if (newer) ended.token = w.info.token;
        REQUIRE(journal_save_encode(payload, sizeof payload, &len, &ended) == JOURNAL_CODEC_OK);
        put_file(p.path, whole, append_record(whole, n, JOURNAL_REC_SAVE, 5, a, payload, len));
        restart(&s, &p);
        REQUIRE(says(&s, a, "onetwo") && session_buffer(&s, a)->pending);
        uint64_t open = 0;
        for (size_t i = 0; i < s.controls; i++) {
            journal_save got;
            if (journal_save_decode(&s.control[i], &got) == JOURNAL_CODEC_OK && got.phase == JOURNAL_SAVE_PREPARED)
                open = got.token;
        }
        REQUIRE(open == (newer ? v.info.token : w.info.token));
        submit_cancelled(&s.r, a, open, 0, 0); /* the cutoff is that save's */
        session_close(&s);
        restart(&s, &p);
        REQUIRE(says(&s, a, "onetwo") && !session_buffer(&s, a)->pending);
        session_close(&s);
    }
    free(whole);
    place_remove(&p);
}

/* A decision that names no saved id, or another one, makes it unknown, however
 * good the file still is. */
static void t_saved_forgotten(void)
{
    for (int kind = 0; kind < 4; kind++) {
        place p = place_new();
        const char *f = in_place(&p, "text");
        session s;
        put_file(f, "old", 3);
        restart(&s, &p);
        uint64_t a = rig_owner(&s.r), k = submit_open(&s.r, a, f, 1);
        const uint64_t saved = kind % 2 ? 1 : 0; /* 0: unknown; 1: still the BASE's */
        if (kind < 2) {
            saving v;
            saving_begin(&s.r, &v, a, k, f, "old", 3, 1);
            saving_prepared(&s.r, &v);
            submit_cancelled(&s.r, a, v.info.token, 0, saved);
            journal_cutoff_release(v.cutoff);
        } else {
            submit_checkpoint(&s, a, "old", 3, 1, saved, NULL);
        }
        session_close(&s);
        restart(&s, &p);
        REQUIRE(says(&s, a, "old") && session_buffer(&s, a)->saved_id == saved);
        session_close(&s);
        place_remove(&p);
    }
}

static void t_nearly_full(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    put_file(f, "old", 3);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r);
    uint64_t k = submit_open(&s.r, a, f, 1);
    saving v;
    saving_begin(&s.r, &v, a, k, f, "old", 3, 1);
    saving_prepared(&s.r, &v);
    REQUIRE(rename(v.temp, f) == 0);
    size_t n;
    uint8_t *bytes = get_file(p.path, &n);
    /* (P) GENERATION, FINISHED and one PAD of at most 4096 + 31 bytes. */
    uint64_t need = n + (32 + 72 + strlen(f)) + (32 + 40 + strlen(f)) + 4096 + 31;
    place q = place_new();
    put_file(q.path, bytes, n);
    session t;
    session_start(&t, pool, reserve, q.path, need - 1);
    REQUIRE(t.result.status == JOURNAL_LIMIT && t.buffers == 0 && t.controls == 0 && t.damages == 0);
    REQUIRE(journal_state(t.r.j) == JOURNAL_RECOVERING && file_is(q.path, bytes, n));
    session_close(&t);
    session_start(&t, pool, reserve, q.path, need);
    REQUIRE(t.result.status == JOURNAL_OK && t.buffer[0].pending);
    /* Nothing else fits, and yet the save ends durably. */
    journal_command *c = NULL;
    journal_request *sync = NULL;
    REQUIRE(journal_command_begin(t.r.j, a, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c) == JOURNAL_LIMIT);
    saving_declared(&t.r, &v);
    journal_result done = saving_finished(&t.r, &v);
    REQUIRE(journal_sync(t.r.j, NULL, done.position, &sync) == JOURNAL_LIMIT);
    REQUIRE(journal_sync(t.r.j, t.buffer[0].pending, done.position, &sync) == JOURNAL_OK);
    REQUIRE(session_finish(&t, sync).publication == JOURNAL_DURABLE);
    session_close(&t);
    session_start(&t, pool, reserve, q.path, need);
    REQUIRE(t.result.status == JOURNAL_OK && t.buffer[0].saved_id == 1 && !t.buffer[0].pending);
    session_close(&t);
    /* With room, all three barriers are there, as after a capture here. */
    put_file(q.path, bytes, n);
    session_start(&t, pool, reserve, q.path, need + 2 * (4096 + 31));
    REQUIRE(t.result.status == JOURNAL_OK);
    REQUIRE(journal_command_begin(t.r.j, a, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c) == JOURNAL_LIMIT);
    session_close(&t);
    /* An image longer than the budget is refused the same way. */
    session_start(&t, pool, reserve, q.path, n - 1);
    REQUIRE(t.result.status == JOURNAL_LIMIT);
    session_close(&t);
    free(bytes);
    journal_cutoff_release(v.cutoff);
    session_close(&s);
    place_remove(&q);
    place_remove(&p);
}

/* ---- the session ---- */

/* A buffer the last TABS leaves out is closed; one that spoke later is not;
 * one only TABS names is an empty tab. Discarded ids stay used. */
static void t_tabs(void)
{
    place p = place_new();
    session s;
    restart(&s, &p);
    uint64_t kept = rig_owner(&s.r), closed = rig_owner(&s.r), late = rig_owner(&s.r), bare = rig_owner(&s.r);
    submit_insert(&s.r, kept, 0, "kept");
    submit_insert(&s.r, closed, 0, "closed");
    submit_tabs(&s.r, (uint64_t[]){kept, bare}, 2);
    submit_tabs(&s.r, (uint64_t[]){closed, closed}, 2); /* names one twice: no order at all */
    submit_insert(&s.r, late, 0, "late");
    session_close(&s);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && s.buffers == 3 && !session_buffer(&s, closed));
    REQUIRE(says(&s, kept, "kept") && says(&s, late, "late") && says(&s, bare, ""));
    REQUIRE(s.controls == 1 && s.control[0].type == JOURNAL_REC_TABS);
    REQUIRE(s.control[0].payload_len == 8 + 24 && s.control[0].payload[8] == (uint8_t)kept);
    REQUIRE(rig_owner(&s.r) > bare);
    submit_insert(&s.r, bare, 0, "now"); /* the writer knows it too */
    session_close(&s);
    place_remove(&p);
}

/* Letting go of the request early changes nothing for the journal. */
static void t_release_early(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    put_file(f, "file", 4);
    restart(&s, &p);
    submit_open(&s.r, rig_owner(&s.r), f, 1);
    session_close(&s);
    s = (session){.r = {.pool = pool, .fd = -1}, .reserve = reserve};
    REQUIRE(journal_recover(&s.r.j, p.path, pool, reserve, &s.recovery) == JOURNAL_OK);
    uint64_t id = 7;
    REQUIRE(journal_new_owner(s.r.j, &id) == JOURNAL_WAIT && id == 7);
    REQUIRE(journal_close(s.r.j) == JOURNAL_WAIT);
    journal_recovery_item item;
    REQUIRE(!journal_recovery_next(s.recovery, &item));
    session_close(&s);
    place_remove(&p);
}

/* ---- repair ---- */

/* Three keys of two buffers, and the offset of each record. */
static void three_keys(const place *p, uint64_t *a, uint64_t *b, size_t at[4])
{
    session s;
    restart(&s, p);
    *a = rig_owner(&s.r);
    *b = rig_owner(&s.r);
    for (int i = 0; i < 3; i++) {
        at[i] = (size_t)image_end(&s);
        submit_insert(&s.r, i == 1 ? *b : *a, 0, i == 1 ? "two" : i ? "three" : "one");
    }
    at[3] = (size_t)image_end(&s);
    session_close(&s);
}

/* A damaged image: its bytes are kept under a new name, the session has the
 * certified prefix and goes on. */
static void check_set_aside(const uint8_t *bytes, size_t n, size_t valid, uint64_t a, const char *text)
{
    place p = place_new();
    session s;
    put_file(p.path, bytes, n);
    put_file(in_place(&p, "journal.damaged-1"), "earlier", 7); /* never overwritten */
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_DAMAGED && s.damages == 1);
    REQUIRE(!strcmp(s.name, in_place(&p, "journal.damaged-2")));
    REQUIRE(s.image_size == n && !memcmp(s.image, bytes, n));
    REQUIRE(file_is(in_place(&p, "journal.damaged-1"), (const uint8_t *)"earlier", 7));
    REQUIRE(image_end(&s) == (valid ? valid : JOURNAL_PREAMBLE_BYTES));
    if (text) REQUIRE(says(&s, a, text));
    else REQUIRE(s.buffers == 0);
    uint64_t fresh = rig_owner(&s.r);
    submit_insert(&s.r, fresh, 0, "on");
    session_close(&s); /* the report was taken and let go: it is not made again */
    REQUIRE(file_is(in_place(&p, "journal.damaged-2"), bytes, n));
    REQUIRE(access(in_place(&p, "journal.unreported-1"), F_OK) != 0);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && s.damages == 0 && says(&s, fresh, "on"));
    if (text) REQUIRE(says(&s, a, text));
    session_close(&s);
    place_remove(&p);
}

static void t_damage(void)
{
    place p = place_new();
    uint64_t a, b;
    size_t at[4], n;
    three_keys(&p, &a, &b, at);
    uint8_t *good = get_file(p.path, &n), *bad = malloc(n + 100);
    REQUIRE(bad != NULL && n == at[3]);
    /* One flipped bit in every byte of the middle record. */
    for (size_t i = at[1]; i < at[2]; i++) {
        memcpy(bad, good, n);
        bad[i] ^= (uint8_t)(1u << (i % 8));
        check_set_aside(bad, n, at[1], a, "one");
    }
    /* The last record: complete but wrong is damage, never a torn append. */
    for (size_t i = at[2]; i < at[3]; i++) {
        memcpy(bad, good, n);
        bad[i] ^= (uint8_t)(1u << (i % 8));
        check_set_aside(bad, n, at[2], a, "one");
    }
    /* A torn record with a sound one after it, and bytes that are no record. */
    memcpy(bad, good, n);
    memmove(bad + at[1] + 12, bad + at[2], n - at[2]);
    check_set_aside(bad, n - (at[2] - at[1]) + 12, at[1], a, "one");
    memcpy(bad, good, n);
    memset(bad + n, 0, 100);
    check_set_aside(bad, n + 100, n, a, "threeone");
    /* The preamble: another version, a required feature, v1, half of it. */
    for (int i = 0; i < 4; i++) {
        memcpy(bad, good, n);
        if (i < 2) bad[i ? 8 : 4] = i ? 1 : 2;
        uint32_t crc = journal_crc32c(bad, 28);
        for (int k = 0; k < 4; k++) bad[28 + k] = (uint8_t)(crc >> (8 * k));
        if (i == 2) memcpy(bad, "JNL1", 4);
        check_set_aside(bad, i == 3 ? 20 : n, 0, a, NULL);
    }
    free(good);
    free(bad);
    place_remove(&p);
}

/* A torn last record goes; open groups before it stay, byte for byte, and
 * what other buffers committed among their members survives. */
static void t_torn(void)
{
    place p = place_new();
    session s;
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r), b = rig_owner(&s.r);
    submit_insert(&s.r, a, 0, "a");
    journal_command *g = NULL;
    REQUIRE(group_begin(&s.r, a, 3, &g) == JOURNAL_OK);
    REQUIRE(member_insert(g, 0, '1') == JOURNAL_OK);
    submit_insert(&s.r, b, 0, "b");
    REQUIRE(member_insert(g, 0, '2') == JOURNAL_OK);
    submit_insert(&s.r, b, 1, "bb");
    size_t whole = (size_t)image_end(&s);
    submit_insert(&s.r, b, 0, "torn SJR1 in text");
    size_t n;
    uint8_t *bytes = get_file(p.path, &n);
    journal_command_abort(g);
    session_close(&s);
    for (size_t cut = whole; cut < n; cut++) {
        put_file(p.path, bytes, cut);
        restart(&s, &p);
        REQUIRE(s.result.status == JOURNAL_OK && s.damages == 0);
        REQUIRE(says(&s, a, "a") && says(&s, b, "bbb") && file_is(p.path, bytes, whole));
        session_close(&s);
    }
    free(bytes);
    place_remove(&p);
}

/* ---- refusals ---- */

/* Every disk step and every reservation refused in turn: a definite error, an
 * empty cursor, nothing lost; the next start has it all. */
/* Closes s. Its start reported this image, once, and the name it gave holds
 * it; or, if nothing was damaged, reported nothing. */
static void check_reported(session *s, bool damaged, const uint8_t *bytes, size_t n)
{
    REQUIRE(s->result.status == (damaged ? JOURNAL_DAMAGED : JOURNAL_OK) && s->damages == damaged);
    if (damaged) REQUIRE(s->image_size == n && !memcmp(s->image, bytes, n));
    session_close(s);
    if (damaged) REQUIRE(file_is(s->name, bytes, n));
}

/* Copies that reports of this place left. */
static void place_clear_damage(const place *p)
{
    char leaf[32];
    for (int i = 1; i < 4; i++) {
        REQUIRE(snprintf(leaf, sizeof leaf, "journal.damaged-%d", i) < (int)sizeof leaf);
        (void)unlink(in_place(p, leaf));
    }
}

/* The report of a damaged image outlives every start that does not finish, and
 * every session that never took it. */
static void t_reported_later(void)
{
    place p = place_new();
    uint64_t a, b;
    size_t at[4], n, m;
    three_keys(&p, &a, &b, at);
    uint8_t *bad = get_file(p.path, &n);
    bad[at[1] + 40] ^= 1;
    put_file(p.path, bad, n);
    /* The item is there and nobody takes it. */
    journal_request *q;
    session s = {.r = {.pool = pool, .fd = -1}, .reserve = reserve};
    REQUIRE(journal_recover(&s.r.j, p.path, pool, reserve, &q) == JOURNAL_OK);
    s.recovery = q;
    REQUIRE(session_wait(&s, q).status == JOURNAL_DAMAGED);
    session_close(&s);
    /* It is damaged again before anybody was told: two reports, oldest first. */
    uint8_t *next = get_file(p.path, &m);
    next[at[0] + 40] ^= 1;
    put_file(p.path, next, m);
    REQUIRE(journal_recover(&s.r.j, p.path, pool, reserve, &q) == JOURNAL_OK);
    s.recovery = q;
    REQUIRE(session_wait(&s, q).status == JOURNAL_DAMAGED);
    journal_recovery_item item;
    REQUIRE(journal_recovery_next(q, &item) && item.value.evidence.size == n);
    REQUIRE(!memcmp(item.value.evidence.image, bad, n));
    session_close(&s); /* only the first was taken: both come again */
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_DAMAGED && s.damages == 2);
    REQUIRE(s.image_size == m && !memcmp(s.image, next, m));
    fail_step = 1; /* the second rename: the first report comes once more */
    session_close(&s);
    REQUIRE(fail_step == -1);
    restart(&s, &p);
    REQUIRE(s.result.status == JOURNAL_DAMAGED && s.damages == 1);
    REQUIRE(s.image_size == n && !memcmp(s.image, bad, n) && !strcmp(s.name, in_place(&p, "journal.damaged-1")));
    session_close(&s);
    REQUIRE(file_is(in_place(&p, "journal.damaged-1"), bad, n));
    REQUIRE(file_is(in_place(&p, "journal.damaged-2"), next, m));
    restart(&s, &p);
    check_reported(&s, false, NULL, 0);
    free(bad);
    free(next);
    place_remove(&p);
}

/* What a power loss could undo is on the disk before anything relies on it:
 * bytes before their name, a name before the next image. */
static void t_order(void)
{
    place p = place_new();
    uint64_t a, b;
    size_t at[4], n;
    session s;
    steps_n = 0;
    restart(&s, &p);
    REQUIRE(steps_n == 4 && !memcmp(steps, "WSRD", 4));
    session_close(&s);
    place q = place_new();
    three_keys(&q, &a, &b, at);
    uint8_t *bytes = get_file(q.path, &n);
    steps_n = 0;
    restart(&s, &q);
    REQUIRE(steps_n == 1 && steps[0] == 'D');
    session_close(&s);
    bytes[at[1] + 40] ^= 1;
    put_file(q.path, bytes, n);
    steps_n = 0;
    restart(&s, &q);
    REQUIRE(steps_n == 8 && !memcmp(steps, "WSRDWSRD", 8));
    session_close(&s);
    free(bytes);
    place_remove(&q);
    place_remove(&p);
}

static void t_faults(void)
{
    place p = place_new();
    const char *f = in_place(&p, "text");
    session s;
    put_file(f, "file", 4);
    restart(&s, &p);
    uint64_t a = rig_owner(&s.r);
    submit_open(&s.r, a, f, 1);
    submit_insert(&s.r, a, 4, "!");
    session_close(&s);
    size_t n;
    uint8_t *bytes = get_file(p.path, &n);
    bytes[n - 1] ^= 1;
    for (int kind = 0; kind < 3; kind++) { /* torn, damaged, out of memory */
        for (int i = 0;; i++) {
            put_file(p.path, bytes, kind == 1 ? n : n - 1);
            *(kind == 2 ? &fail_reserve : &fail_step) = i;
            journal *j;
            journal_request *q;
            journal_err e = journal_recover(&j, p.path, pool, reserve, &q);
            if (e != JOURNAL_OK) {
                REQUIRE(e == JOURNAL_NOMEM && kind == 2);
                continue;
            }
            s = (session){.r = {.pool = pool, .fd = -1, .j = j}, .reserve = reserve, .recovery = q};
            journal_result got = session_wait(&s, q);
            bool unused = kind == 2 ? fail_reserve >= 0 : fail_step >= 0;
            fail_reserve = fail_step = -1;
            if (unused) {
                REQUIRE(got.status == (kind == 1 ? JOURNAL_DAMAGED : JOURNAL_OK) && i > 1);
                session_close(&s);
                restart(&s, &p); /* nobody took the report */
                check_reported(&s, kind == 1, bytes, n);
                place_clear_damage(&p);
                break;
            }
            journal_recovery_item item;
            REQUIRE(got.status == (kind == 2 ? JOURNAL_NOMEM : JOURNAL_IO));
            REQUIRE(!journal_recovery_next(q, &item));
            session_close(&s);
            restart(&s, &p);
            REQUIRE(says(&s, a, "file"));
            check_reported(&s, kind == 1, bytes, n);
            place_clear_damage(&p);
        }
    }
    free(bytes);
    /* A full pool only delays. */
    refuse_jobs = 1;
    s = (session){.r = {.pool = pool, .fd = -1}, .reserve = reserve};
    REQUIRE(journal_recover(&s.r.j, p.path, pool, reserve, &s.recovery) == JOURNAL_OK);
    REQUIRE(refuse_jobs == 0 && !journal_runnable(s.r.j));
    while (journal_request_result(s.recovery).status == JOURNAL_WAIT) {
        static unsigned turn;
        if (++turn % 3 == 0) refuse_jobs = 1;
        session_turn(&s);
        os_sleep_ns(20000);
    }
    refuse_jobs = 0;
    REQUIRE(journal_request_result(s.recovery).status == JOURNAL_OK);
    session_close(&s);
    /* A name that cannot be a journal, and a directory in its place. */
    char longest[OS_PATH_MAX + 1];
    memset(longest, 'x', sizeof longest - 1);
    longest[sizeof longest - 1] = 0;
    journal *j;
    journal_request *q;
    REQUIRE(journal_recover(&j, longest, pool, reserve, &q) == JOURNAL_LIMIT);
    longest[250] = 0;
    REQUIRE(journal_recover(&j, longest, pool, reserve, &q) == JOURNAL_LIMIT);
    restart(&s, &(place){.path = "build"});
    REQUIRE(s.result.status == JOURNAL_IO && s.result.native_error != 0);
    session_close(&s);
    place_remove(&p);
}

int main(void)
{
    pool = fixture_pool();
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    static const struct { const char *name; void (*run)(void); } tests[] = {
        {"fresh", t_fresh}, {"file_text", t_file_text}, {"cut_checkpoint", t_cut_checkpoint},
        {"cut_two_checkpoints", t_cut_two_checkpoints}, {"cut_commands", t_cut_commands},
        {"foreign_base", t_foreign_base}, {"overwritten_base", t_overwritten_base},
        {"untouched", t_untouched}, {"source_race", t_source_race}, {"displaced_member", t_displaced_member}, {"copied_range", t_copied_range}, {"mapped", t_mapped},
        {"save", t_save}, {"saved_clean", t_saved_clean}, {"save_conflict", t_save_conflict},
        {"nearly_full", t_nearly_full}, {"two_saves", t_two_saves}, {"saved_forgotten", t_saved_forgotten}, {"tabs", t_tabs}, {"release_early", t_release_early},
        {"staged_foreign", t_staged_foreign}, {"mode_saved", t_mode_saved}, {"mode_no_record", t_mode_no_record}, {"mode_foreign", t_mode_foreign}, {"mode_race", t_mode_race}, {"mode_race_saved", t_mode_race_saved}, {"mode_race_folder", t_mode_race_folder}, {"mode_opened", t_mode_opened},
        {"checking", t_checking}, {"checking_closed", t_checking_closed}, {"abandoned", t_abandoned},
        {"damage", t_damage}, {"torn", t_torn}, {"reported_later", t_reported_later}, {"order", t_order}, {"faults", t_faults},
    };
    const char *only = getenv("ONLY");
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (only && strcmp(only, tests[i].name)) continue;
        uint64_t t0 = os_now_ns();
        tests[i].run();
        printf("%s %.2fs\n", tests[i].name, (double)(os_now_ns() - t0) / 1e9);
        (void)fflush(stdout);
    }
    work_pool_shutdown(pool);
    piece_reserve_destroy(reserve);
    puts("journal_recover_test: ok");
    return 0;
}
