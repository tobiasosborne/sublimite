/* L2 journal image switches (v2-0fv.30, bead L2-2b-3): the fresh image after a
 * lost writeback or in a full image, and ordinary rotation. Real files, the
 * real writer; an image is judged by a restart through the signed calls, and
 * the expected text of every case is a literal in the case. */
#include "journal_recover_fixture.h"

static work_pool *pool;
static piece_reserve *reserve;

/* ---- injection ---- */
static int fail_step = -1;          /* the n-th disk step of a switch fails */
static char steps[64];              /* W written, S synced, R renamed, D directory synced */
static size_t steps_n;
static uint64_t written;            /* by every write of this process to an image */
static int refuse_jobs;
static int fail_reserve = -1;
static bool tear_next;              /* the next record write stops half way */
static _Atomic bool barrier_waits, barrier_fails;
static uint64_t flip_at = UINT64_MAX; /* a read shows another byte here */
static enum { RENAME_AS_TOLD, RENAME_DONE_BUT_DENIED, RENAME_UNSEEN } rename_mode;

static bool step_fails(char what)
{
    if (steps_n + 1 < sizeof steps) steps[steps_n++] = what;
    return fail_step >= 0 && fail_step-- == 0;
}
static void steps_reset(void)
{
    memset(steps, 0, sizeof steps);
    steps_n = 0;
}
static void count_bytes(size_t n)
{
    REQUIRE(__atomic_add_fetch(&written, n, __ATOMIC_RELAXED) < (uint64_t)512 << 20); /* (G) A36: this suite's cap */
}

os_err __real_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    count_bytes(n);
    return step_fails('W') ? OS_E_NOSPC : __real_os_file_pwrite(f, b, n, at, did);
}
os_err __real_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    count_bytes(n);
    bool torn = tear_next;
    tear_next = false;
    return __real_os_file_pwrite_once(f, b, torn ? n / 2 : n, at, did);
}
os_err __real_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *did)
{
    os_err e = __real_os_file_pread(f, b, n, at, did);
    if (e == OS_OK && flip_at >= at && flip_at < at + *did) ((uint8_t *)b)[flip_at - at] ^= 1;
    return e;
}
os_err __real_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f) { return step_fails('S') ? OS_E_IO : __real_os_file_sync(f); }
os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    while (atomic_load(&barrier_waits)) os_sleep_ns(20000);
    return atomic_exchange(&barrier_fails, false) ? OS_E_IO : __real_os_file_sync_data(f);
}
os_err __real_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d) { return step_fails('D') ? OS_E_IO : __real_os_dir_sync(d); }
os_err __real_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m)
{
    if (step_fails('R')) return OS_E_IO;
    os_err e = __real_os_rename_at(a, from, b, to, m);
    return rename_mode == RENAME_AS_TOLD ? e : OS_E_IO;
}
os_err __real_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st);
os_err __wrap_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st);
os_err __wrap_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st)
{
    return rename_mode == RENAME_UNSEEN ? OS_E_IO : __real_os_stat_at(d, name, flags, st);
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

/* ---- helpers ---- */

static bool says(session *s, uint64_t owner, const char *want) { return text_is(s, owner, want, strlen(want)); }

static uint64_t inode_at(const char *path)
{
    struct stat st;
    REQUIRE(stat(path, &st) == 0);
    return st.st_ino;
}

/* What a kill now would leave, found by a start on a copy of it. */
static void judge(const place *p, void (*look)(session *s))
{
    char copy[256];
    size_t n;
    uint8_t *bytes = get_file(p->path, &n);
    REQUIRE(snprintf(copy, sizeof copy, "%s/judged", p->dir) < (int)sizeof copy);
    put_file(copy, bytes, n);
    free(bytes);
    session t;
    session_start(&t, pool, reserve, copy, 0);
    REQUIRE(t.result.status == JOURNAL_OK);
    look(&t);
    session_close(&t);
}

/* Drives the repair as a session does. Returns how often it reported a failure. */
static unsigned mend(session *s)
{
    unsigned failures = 0;
    for (unsigned turns = 0;; turns++) {
        REQUIRE(turns < 100000);
        journal_err e = journal_reconcile(s->r.j);
        if (e == JOURNAL_OK) return failures;
        REQUIRE(e == JOURNAL_WAIT || e == JOURNAL_IO);
        if (e == JOURNAL_IO) return failures + 1;
        session_turn(s);
        if (!journal_runnable(s->r.j)) os_sleep_ns(20000);
    }
}

/* A barrier that fails; between runs while the worker is in it. */
static void lose_writeback(session *s, journal_position through, void (*between)(void *ctx), void *ctx)
{
    journal_request *y = NULL;
    atomic_store(&barrier_fails, true);
    atomic_store(&barrier_waits, between != NULL);
    REQUIRE(journal_sync(s->r.j, NULL, through, &y) == JOURNAL_OK);
    session_turn(s); /* seals and submits */
    if (between) between(ctx);
    atomic_store(&barrier_waits, false);
    journal_result got = session_finish(s, y);
    REQUIRE(got.status == JOURNAL_IO && got.publication == JOURNAL_POSSIBLE);
    REQUIRE(journal_state(s->r.j) == JOURNAL_WRITEBACK_LOST);
}

/* ---- a lost writeback with everything alive ---- */

typedef struct alive {
    session s;
    place p;
    uint64_t a, b;
    char file[256];
    saving v;
    journal_command *group;
    journal_request *told, *final; /* an old record; b's last key, torn */
    journal_position old;          /* a position the caller copied */
} alive;

static void tear_a_key(void *ctx)
{
    alive *l = ctx;
    tear_next = true;
    l->final = key(&l->s.r, l->b, 4, '!');
    REQUIRE(journal_request_result(l->final).status == JOURNAL_WAIT);
    REQUIRE(journal_state(l->s.r.j) == JOURNAL_GAP);
}

/* Buffer a: text "abc", an open PREPARED, a group with one of two members in.
 * Buffer b: "peer" and a torn '!'. Then the barrier fails. */
static void alive_lost(alive *l)
{
    memset(l, 0, sizeof *l);
    l->p = place_new();
    session_start(&l->s, pool, reserve, l->p.path, 0);
    rig *r = &l->s.r;
    l->a = rig_owner(r);
    l->b = rig_owner(r);
    submit_insert(r, l->a, 0, "abc");
    l->told = key(r, l->b, 0, 'r');
    submit_insert(r, l->b, 0, "pee");
    l->old = journal_request_result(l->told).position;
    REQUIRE(l->old.image_epoch == 1);
    REQUIRE(snprintf(l->file, sizeof l->file, "%s/text", l->p.dir) < (int)sizeof l->file);
    saving_begin(r, &l->v, l->a, 0, l->file, "abc", 3, 7);
    (void)saving_prepared(r, &l->v);
    REQUIRE(group_begin(r, l->a, 2, &l->group) == JOURNAL_OK && member_insert(l->group, 0, 'X') == JOURNAL_OK);
    lose_writeback(&l->s, l->old, tear_a_key, l);
}

/* A candidate that never got the name leaves no file: on a full disk it would
 * keep the last free bytes. */
static bool no_leftover(const place *p)
{
    char name[256];
    REQUIRE(snprintf(name, sizeof name, "%s.new", p->path) < (int)sizeof name);
    return access(name, F_OK) != 0;
}

static uint64_t judged_a, judged_b;
static void after_mend(session *t)
{
    REQUIRE(says(t, judged_a, "abc") && says(t, judged_b, "peer!"));
    REQUIRE(session_buffer(t, judged_a)->pending != NULL);
}
static void after_all(session *t)
{
    REQUIRE(says(t, judged_a, "XYabc") && says(t, judged_b, "peer!"));
    REQUIRE(session_buffer(t, judged_a)->pending == NULL);
    REQUIRE(session_control(t, judged_a, JOURNAL_REC_SAVE) != NULL);
}

/* Every obligation goes on in the fresh image and ends there. */
static void alive_ends(alive *l)
{
    rig *r = &l->s.r;
    judged_a = l->a;
    judged_b = l->b;
    REQUIRE(journal_state(r->j) == JOURNAL_HEALTHY);
    /* The torn key was written once, and it is durable with the image. */
    journal_result got = journal_request_result(l->final);
    REQUIRE(got.status == JOURNAL_OK && got.publication == JOURNAL_DURABLE && got.position.image_epoch == 2);
    got = journal_request_result(l->told);
    REQUIRE(got.publication == JOURNAL_DURABLE && got.position.image_epoch == 2);
    judge(&l->p, after_mend);
    /* A position from the image before is covered by this one. */
    journal_request *y = NULL;
    REQUIRE(journal_sync(r->j, NULL, l->old, &y) == JOURNAL_OK);
    got = session_finish(&l->s, y);
    REQUIRE(got.publication == JOURNAL_DURABLE && got.position.image_epoch == 2);
    REQUIRE(member_insert(l->group, 1, 'Y') == JOURNAL_OK);
    journal_request_release(journal_command_final(l->group));
    REQUIRE(rename(l->v.temp, l->v.path) == 0);
    (void)saving_declared(r, &l->v);
    journal_result finished = saving_finished(r, &l->v);
    REQUIRE(journal_sync(r->j, l->v.cutoff, finished.position, &y) == JOURNAL_OK);
    REQUIRE(session_finish(&l->s, y).publication == JOURNAL_DURABLE);
    journal_cutoff_release(l->v.cutoff);
    judge(&l->p, after_all);
    journal_request_release(l->told);
    journal_request_release(l->final);
    session_close(&l->s);
    place_remove(&l->p);
}

static void t_lost(void)
{
    alive l;
    alive_lost(&l);
    uint64_t before = inode_at(l.p.path);
    journal_command *c = NULL;
    REQUIRE(journal_command_begin(l.s.r.j, l.b, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c) == JOURNAL_IO);
    REQUIRE(journal_request_result(l.final).status == JOURNAL_WAIT);
    steps_reset();
    REQUIRE(journal_reconcile(l.s.r.j) == JOURNAL_WAIT);
    REQUIRE(journal_state(l.s.r.j) == JOURNAL_WRITEBACK_LOST); /* until the image is another one */
    REQUIRE(mend(&l.s) == 0);
    REQUIRE(!strcmp(steps, "WWWSRD") || !strcmp(steps, "WWSRD"));
    REQUIRE(inode_at(l.p.path) != before);
    /* Sealed: the next record cannot tear a block that holds a durable one. */
    struct stat st;
    REQUIRE(stat(l.p.path, &st) == 0 && st.st_size > 0 && st.st_size % JOURNAL_PAGE_BYTES == 0);
    alive_ends(&l);
}

/* Any step may fail. The caller hears of it once, the name keeps an image with
 * every acknowledged record, and the next attempt succeeds. */
static void before_mend(session *t)
{
    REQUIRE(says(t, judged_a, "abc") && (says(t, judged_b, "peer") || says(t, judged_b, "peer!")));
}
static void t_lost_steps(void)
{
    unsigned failed = 0;
    for (int n = 0;; n++) {
        alive l;
        alive_lost(&l);
        judged_a = l.a;
        judged_b = l.b;
        fail_step = n;
        steps_reset();
        unsigned failures = mend(&l.s);
        bool reached = fail_step < 0;
        fail_step = -1;
        REQUIRE(failures == (reached ? 1u : 0u));
        if (reached) {
            failed++;
            char at = steps[steps_n - 1];
            REQUIRE(journal_state(l.s.r.j) == (at == 'D' ? JOURNAL_PARENT_PENDING : JOURNAL_WRITEBACK_LOST));
            /* Whoever asks for a barrier now is not told that it holds. */
            REQUIRE(journal_request_result(l.told).publication == JOURNAL_VISIBLE);
            journal_command *c = NULL;
            REQUIRE(journal_command_begin(l.s.r.j, l.b, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c) ==
                    (at == 'D' ? JOURNAL_WAIT : JOURNAL_IO));
            judge(&l.p, before_mend);
            REQUIRE(no_leftover(&l.p));
            REQUIRE(mend(&l.s) == 0);
        }
        alive_ends(&l);
        if (!reached) break;
    }
    REQUIRE(failed >= 5);
}

/* The kernel may have dropped the pages it could not write. An image that does
 * not read back as it was written is not copied. */
static void t_lost_unreadable(void)
{
    alive l;
    alive_lost(&l);
    uint64_t before = inode_at(l.p.path);
    for (uint64_t at = 0; at < 400; at += 37) {
        flip_at = at;
        steps_reset();
        REQUIRE(mend(&l.s) == 1 && !strchr(steps, 'R'));
        REQUIRE(journal_state(l.s.r.j) == JOURNAL_WRITEBACK_LOST && inode_at(l.p.path) == before);
    }
    flip_at = UINT64_MAX;
    REQUIRE(mend(&l.s) == 0);
    alive_ends(&l);
}

/* No memory and no worker cost a retry and nothing else. */
static void t_lost_refused(void)
{
    alive l;
    alive_lost(&l);
    fail_reserve = 0;
    REQUIRE(journal_reconcile(l.s.r.j) == JOURNAL_NOMEM);
    REQUIRE(journal_state(l.s.r.j) == JOURNAL_WRITEBACK_LOST);
    refuse_jobs = 1;
    REQUIRE(journal_reconcile(l.s.r.j) == JOURNAL_WAIT);
    REQUIRE(refuse_jobs == 0);
    REQUIRE(mend(&l.s) == 0);
    alive_ends(&l);
}

/* A rename that reports an error may have happened. */
static void t_lost_name(void)
{
    alive l;
    alive_lost(&l);
    rename_mode = RENAME_DONE_BUT_DENIED;
    REQUIRE(mend(&l.s) == 0);
    rename_mode = RENAME_AS_TOLD;
    alive_ends(&l);

    alive_lost(&l);
    rename_mode = RENAME_UNSEEN;
    REQUIRE(mend(&l.s) == 1 && mend(&l.s) == 1);
    REQUIRE(journal_state(l.s.r.j) == JOURNAL_WRITEBACK_LOST);
    journal_command *c = NULL;
    REQUIRE(journal_command_begin(l.s.r.j, l.b, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c) == JOURNAL_IO);
    rename_mode = RENAME_AS_TOLD;
    REQUIRE(mend(&l.s) == 0);
    alive_ends(&l);
}

/* The caller may give up what is open while the copy is under way. */
static void t_lost_given_up(void)
{
    alive l;
    alive_lost(&l);
    REQUIRE(journal_reconcile(l.s.r.j) == JOURNAL_WAIT);
    REQUIRE(journal_close(l.s.r.j) == JOURNAL_WAIT);
    journal_command_abort(l.group);
    journal_cutoff_release(l.v.cutoff);
    journal_request_release(l.told);
    journal_request_release(l.final);
    session_close(&l.s);
    judged_a = l.a;
    judged_b = l.b;
    judge(&l.p, before_mend);
    place_remove(&l.p);
}

/* It can happen again, also to the image that came of it. */
static void t_lost_again(void)
{
    alive l;
    alive_lost(&l);
    REQUIRE(mend(&l.s) == 0);
    for (int i = 0; i < 3; i++) {
        journal_request *k = key(&l.s.r, l.b, 0, 'k');
        journal_position at = journal_request_result(k).position;
        REQUIRE(at.image_epoch == 2 + (uint64_t)i);
        lose_writeback(&l.s, at, NULL, NULL);
        REQUIRE(mend(&l.s) == 0);
        REQUIRE(journal_request_result(k).publication == JOURNAL_DURABLE);
        journal_request_release(k);
        submit_delete(&l.s.r, l.b, 0, 1);
    }
    journal_command_abort(l.group);
    journal_cutoff_release(l.v.cutoff);
    judged_a = l.a;
    judged_b = l.b;
    judge(&l.p, after_mend);
    journal_request_release(l.told);
    journal_request_release(l.final);
    session_close(&l.s);
    place_remove(&l.p);
}

/* ---- a full image while something is open ---- */

enum { FULL = 16384 };  /* (G) bytes the writer may promise: a few pages */

static uint64_t judged_c;
static bool judged_open;
static char judged_text[8];
static void full_look(session *t)
{
    REQUIRE(says(t, judged_a, judged_text));
    REQUIRE((session_buffer(t, judged_a)->pending != NULL) == judged_open);
    REQUIRE(session_buffer(t, judged_c)->tree != NULL);
}

static journal_err try_key(session *s, uint64_t owner)
{
    journal_command *c = NULL;
    journal_err e = journal_command_begin(s->r.j, owner, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c);
    if (e != JOURNAL_OK) return e;
    fill_insert(c, 0, "x", 1);
    journal_request_release(journal_command_final(c));
    return JOURNAL_OK;
}

typedef struct full { session s; place p; uint64_t a, c; char file[256]; saving v; } full;

/* Buffer a with "abc" and a captured save, buffer c typed on until it is told LIMIT. */
static void full_begin(full *l, bool prepared)
{
    l->p = place_new();
    session_start(&l->s, pool, reserve, l->p.path, FULL);
    rig *r = &l->s.r;
    l->a = rig_owner(r);
    l->c = rig_owner(r);
    submit_insert(r, l->a, 0, "abc");
    REQUIRE(snprintf(l->file, sizeof l->file, "%s/text", l->p.dir) < (int)sizeof l->file);
    saving_begin(r, &l->v, l->a, 0, l->file, "abc", 3, 7);
    if (prepared) (void)saving_prepared(r, &l->v);
    while (try_key(&l->s, l->c) == JOURNAL_OK) continue;
    REQUIRE(try_key(&l->s, l->c) == JOURNAL_LIMIT);
    judged_a = l->a;
    judged_c = l->c;
    judged_open = prepared;
    memcpy(judged_text, "abc", 4);
    judge(&l->p, full_look);
}

/* Any barrier the save pays for, through what is there now. */
static void full_sync(full *l, journal_position at)
{
    journal_request *y = NULL;
    REQUIRE(journal_sync(l->s.r.j, l->v.cutoff, at, &y) == JOURNAL_OK);
    REQUIRE(session_finish(&l->s, y).publication == JOURNAL_DURABLE);
}

/* The save ends in what it reserved, then a start finds the larger image whole. */
static void full_finish(full *l)
{
    rig *r = &l->s.r;
    REQUIRE(rename(l->v.temp, l->v.path) == 0);
    (void)saving_declared(r, &l->v);
    full_sync(l, saving_finished(r, &l->v).position);
    judged_open = false;
    judge(&l->p, full_look);
    journal_cutoff_release(l->v.cutoff);
}

static void full_end(full *l)
{
    session_close(&l->s);
    session_start(&l->s, pool, reserve, l->p.path, 0); /* and it goes on */
    REQUIRE(l->s.result.status == JOURNAL_OK && try_key(&l->s, l->a) == JOURNAL_OK);
    session_close(&l->s);
    place_remove(&l->p);
}

/* reconcile makes room for the refused claim and not a byte more. */
static void full_raise(full *l)
{
    REQUIRE(journal_state(l->s.r.j) == JOURNAL_HEALTHY);
    REQUIRE(journal_reconcile(l->s.r.j) == JOURNAL_OK);
}

static void t_full_prepared(void)
{
    full l;
    full_begin(&l, false);
    uint8_t p[136 + 256];
    size_t n = 0;
    journal_save save = {.phase = JOURNAL_SAVE_PREPARED, .token = l.v.info.token};
    save.prepared = (struct journal_save_prepared){
        .new_key = l.v.info.new_key, .snapshot_sequence = l.v.info.position.sequence, .saved_content_id = 7,
        .witness = l.v.witness, .path = (const uint8_t *)l.v.path, .path_len = strlen(l.v.path)};
    REQUIRE(journal_save_encode(p, sizeof p, &n, &save) == JOURNAL_CODEC_OK);
    journal_record rec = {.type = JOURNAL_REC_SAVE, .owner = l.a, .payload = p, .payload_len = n};
    journal_request *q = NULL;
    REQUIRE(journal_append(l.s.r.j, &rec, &q) == JOURNAL_LIMIT);
    full_raise(&l);
    REQUIRE(journal_append(l.s.r.j, &rec, &q) == JOURNAL_OK);
    REQUIRE(try_key(&l.s, l.c) == JOURNAL_LIMIT);
    full_sync(&l, journal_request_result(q).position);
    journal_request_release(q);
    judged_open = true;
    judge(&l.p, full_look);
    full_finish(&l);
    full_end(&l);
}

static void t_full_conflict(void)
{
    full l;
    full_begin(&l, true);
    rig *r = &l.s.r;
    put_file(l.v.path, "foreign", 7);
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    journal_request *q = NULL;
    static uint8_t large[3 * FULL];
    memset(large, 'L', sizeof large);
    REQUIRE(piece_open_copy(reserve, large, sizeof large, &t) == PIECE_OK && piece_snapshot_take(t, &snap) == PIECE_OK);
    journal_checkpoint_goal goal = {.current_id = 9};
    REQUIRE(journal_checkpoint_request(r->j, l.a, snap, goal, NULL, NULL, NULL, &q) == JOURNAL_LIMIT);
    full_raise(&l);
    REQUIRE(journal_checkpoint_request(r->j, l.a, snap, goal, NULL, NULL, NULL, &q) == JOURNAL_OK);
    REQUIRE(try_key(&l.s, l.c) == JOURNAL_LIMIT);
    journal_result got = session_finish(&l.s, q);
    REQUIRE(got.status == JOURNAL_OK);
    full_sync(&l, got.position);
    full_sync(&l, submit_cancelled(r, l.a, l.v.info.token, got.position.sequence, 0).position);
    journal_cutoff_release(l.v.cutoff);
    piece_snapshot_release(snap);
    piece_close(t);
    session_close(&l.s);
    session_start(&l.s, pool, reserve, l.p.path, 0);
    REQUIRE(l.s.result.status == JOURNAL_OK && text_is(&l.s, l.a, large, sizeof large));
    REQUIRE(session_buffer(&l.s, l.a)->pending == NULL);
    full_end(&l);
}

/* From PREPARED on nothing else can take what the terminal needs. */
static void t_full_terminal(void)
{
    full l;
    full_begin(&l, true);
    full_finish(&l);
    REQUIRE(try_key(&l.s, l.c) == JOURNAL_OK || try_key(&l.s, l.c) == JOURNAL_LIMIT);
    full_end(&l);
}

/* With nothing open an ordinary rotation is the answer, and an image that the
 * disk refuses to grow is another matter altogether. */
static void t_full_not_raised(void)
{
    full l;
    full_begin(&l, false);
    journal_cutoff_release(l.v.cutoff);
    while (try_key(&l.s, l.c) == JOURNAL_OK) continue;
    for (int i = 0; i < 3; i++) {
        REQUIRE(journal_reconcile(l.s.r.j) == JOURNAL_OK);
        REQUIRE(try_key(&l.s, l.c) == JOURNAL_LIMIT);
    }
    judged_open = false;
    judge(&l.p, full_look);
    full_end(&l);

    l.p = place_new();
    session_start(&l.s, pool, reserve, l.p.path, FULL);
    l.a = rig_owner(&l.s.r);
    l.c = rig_owner(&l.s.r);
    journal_command *group = NULL;
    REQUIRE(group_begin(&l.s.r, l.a, 1, &group) == JOURNAL_OK);
    tear_next = true;
    journal_request *q = key(&l.s.r, l.c, 0, 'n');
    REQUIRE(journal_state(l.s.r.j) == JOURNAL_GAP && try_key(&l.s, l.c) == JOURNAL_WAIT);
    REQUIRE(journal_reconcile(l.s.r.j) == JOURNAL_OK);
    REQUIRE(journal_request_result(q).status == JOURNAL_OK);
    journal_request_release(q);
    size_t keys = 0;
    while (try_key(&l.s, l.c) == JOURNAL_OK) keys++;
    REQUIRE(keys < FULL / 41); /* (P) 41 bytes a key */
    journal_command_abort(group);
    full_end(&l);
}

int main(void)
{
    static const struct { const char *name; void (*run)(void); } all[] = {
        {"lost", t_lost}, {"lost_steps", t_lost_steps}, {"lost_unreadable", t_lost_unreadable},
        {"lost_refused", t_lost_refused}, {"lost_name", t_lost_name}, {"lost_given_up", t_lost_given_up},
        {"lost_again", t_lost_again}, {"full_prepared", t_full_prepared}, {"full_conflict", t_full_conflict},
        {"full_terminal", t_full_terminal}, {"full_not_raised", t_full_not_raised},
    };
    const char *only = getenv("ONLY");
    pool = fixture_pool();
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) {
        if (only && strcmp(only, all[i].name)) continue;
        all[i].run();
        REQUIRE(fail_step < 0 && refuse_jobs == 0 && fail_reserve < 0);
    }
    work_pool_shutdown(pool);
    free(pool);
    piece_reserve_destroy(reserve);
    printf("journal_rotate_test: ok, %llu bytes written\n", (unsigned long long)written);
    return 0;
}
