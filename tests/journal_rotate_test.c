/* L2 journal image switches (v2-0fv.30, bead L2-2b-3): the fresh image after a
 * lost writeback or in a full image, and ordinary rotation. Real files, the
 * real writer; an image is judged by a restart through the signed calls, and
 * the expected text of every case is a literal in the case. */
#include "support/journal_rotate_model.h"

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
static const char *touch_during_read; /* its mode changes while the worker reads it */
static const char *touch_at_write;    /* or when the worker writes the candidate */
static enum { RENAME_AS_TOLD, RENAME_DONE_BUT_DENIED, RENAME_UNSEEN } rename_mode;
static bool parent_denied;           /* no directory barrier succeeds */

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
    const char *touch = __atomic_exchange_n(&touch_at_write, NULL, __ATOMIC_SEQ_CST);
    struct stat named;
    if (touch) REQUIRE(stat(touch, &named) == 0 && chmod(touch, (named.st_mode & 0777) ^ 0100) == 0);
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
    const char *touch = __atomic_load_n(&touch_during_read, __ATOMIC_SEQ_CST);
    struct stat held, named;
    if (touch && stat(touch, &named) == 0 && fstat(f->fd, &held) == 0 && held.st_ino == named.st_ino) {
        REQUIRE(chmod(touch, (named.st_mode & 0777) ^ 0100) == 0);
        __atomic_store_n(&touch_during_read, NULL, __ATOMIC_SEQ_CST);
    }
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
os_err __wrap_os_dir_sync(os_dir *d) { return step_fails('D') || parent_denied ? OS_E_IO : __real_os_dir_sync(d); }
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
    bool none = access(name, F_OK) != 0;
    REQUIRE(snprintf(name, sizeof name, "%s.copy", p->path) < (int)sizeof name);
    return none && access(name, F_OK) != 0;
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

/* ---- ordinary rotation ---- */

/* A barrier through everything there is, so that rotation may begin. */
static void settle(session *s, uint64_t owner)
{
    submit_view(&s->r, owner, 1);
    journal_request *q = NULL, *y = NULL;
    const uint8_t view[5] = {1, 0, 0, 0, 1};
    journal_record rec = {.type = JOURNAL_REC_VIEW, .owner = owner, .payload = view, .payload_len = sizeof view};
    REQUIRE(journal_append(s->r.j, &rec, &q) == JOURNAL_OK);
    REQUIRE(journal_sync(s->r.j, NULL, journal_request_result(q).position, &y) == JOURNAL_OK);
    journal_request_release(q);
    REQUIRE(session_finish(s, y).publication == JOURNAL_DURABLE);
}

/* A new session on the same journal, as after a crash of the last one. */
static void reopen(session *s, const place *p)
{
    session_close(s);
    session_start(s, pool, reserve, p->path, 0);
}

static uint64_t size_at(const char *path)
{
    struct stat st;
    REQUIRE(stat(path, &st) == 0);
    return (uint64_t)st.st_size;
}

/* A whole save of text, which must be owner's. */
static void save_whole(session *s, saving *v, uint64_t owner, uint64_t displaced, const char *path, const char *text,
                       uint64_t id)
{
    journal_request *y = NULL;
    saving_begin(&s->r, v, owner, displaced, path, text, strlen(text), id);
    (void)saving_prepared(&s->r, v);
    REQUIRE(rename(v->temp, v->path) == 0);
    (void)saving_declared(&s->r, v);
    journal_result done = saving_finished(&s->r, v);
    REQUIRE(journal_sync(s->r.j, v->cutoff, done.position, &y) == JOURNAL_OK);
    REQUIRE(session_finish(s, y).publication == JOURNAL_DURABLE);
    journal_cutoff_release(v->cutoff);
}

/* Five buffers, one of each kind of origin: a file and edits, a save and edits,
 * a checkpoint and edits, commands from nothing, and only a view. */
typedef struct five { session s; place p; uint64_t file, saved, value, empty, idle; saving v; } five;
static void five_begin(five *f)
{
    f->p = place_new();
    session_start(&f->s, pool, reserve, f->p.path, 0);
    rig *r = &f->s.r;
    const char *a = in_place(&f->p, "a"), *b = in_place(&f->p, "b");
    put_file(a, "on disk", 7);
    f->file = rig_owner(r);
    f->saved = rig_owner(r);
    f->value = rig_owner(r);
    f->empty = rig_owner(r);
    f->idle = rig_owner(r);
    uint64_t key_a = submit_open(r, f->file, a, 11);
    submit_delete(r, f->file, 0, 3);
    submit_restore(r, f->file, 4, key_a, 0, 2);     /* "disk" + "on" */
    submit_insert(r, f->saved, 0, "saved");
    save_whole(&f->s, &f->v, f->saved, 0, b, "saved", 21);
    submit_insert(r, f->saved, 5, "?");
    submit_insert(r, f->value, 0, "junk");
    (void)submit_checkpoint(&f->s, f->value, "junk", 4, 31, 0, NULL);
    submit_insert(r, f->value, 4, "+");
    submit_insert(r, f->empty, 0, "xyz");
    submit_delete(r, f->empty, 1, 1);
    submit_view(r, f->idle, 5);
    const uint64_t ids[] = {f->idle, f->empty, f->value, f->saved, f->file};
    submit_tabs(r, ids, 5);
    for (int i = 0; i < 40; i++) submit_view(r, f->idle, (uint8_t)i); /* something to leave behind */
    settle(&f->s, f->idle);
}
static void five_is(const five *f, session *s, const char *opened)
{
    REQUIRE(s->buffers == 5 && s->result.status == JOURNAL_OK);
    REQUIRE(says(s, f->file, opened) && says(s, f->saved, "saved?") && says(s, f->value, "junk+") &&
            says(s, f->empty, "xz") && says(s, f->idle, ""));
    const journal_frame *view = session_control(s, f->idle, JOURNAL_REC_VIEW);
    REQUIRE(view && view->payload[4] == 1);
    REQUIRE(session_control(s, 0, JOURNAL_REC_TABS) != NULL);
}
static void five_end(five *f)
{
    session_close(&f->s);
    place_remove(&f->p);
}

static void t_rotate(void)
{
    five f;
    five_begin(&f);
    journal_request *old = key(&f.s.r, f.file, 0, '-');
    settle(&f.s, f.idle);
    journal_position before = journal_request_result(old).position;
    uint64_t inode = inode_at(f.p.path), size = size_at(f.p.path);
    REQUIRE(journal_state(f.s.r.j) == JOURNAL_HEALTHY);
    steps_reset();
    journal_result got = rotated(&f.s);
    REQUIRE(got.status == JOURNAL_OK && got.publication == JOURNAL_DURABLE && got.position.image_epoch == 2);
    REQUIRE(!strcmp(steps, "WWSRD") || !strcmp(steps, "WSRD"));
    REQUIRE(inode_at(f.p.path) != inode && size_at(f.p.path) < size && size_at(f.p.path) % JOURNAL_PAGE_BYTES == 0);
    /* What the caller holds from before is covered by the new image. */
    got = journal_request_result(old);
    REQUIRE(got.publication == JOURNAL_DURABLE && got.position.image_epoch == 2);
    journal_request *y = NULL;
    REQUIRE(journal_sync(f.s.r.j, NULL, before, &y) == JOURNAL_OK);
    REQUIRE(session_finish(&f.s, y).publication == JOURNAL_DURABLE);
    journal_request_release(old);
    submit_delete(&f.s.r, f.file, 0, 1);
    submit_insert(&f.s.r, f.file, 6, ".");
    reopen(&f.s, &f.p);
    five_is(&f, &f.s, "diskon.");
    /* Again and again: the second start and a rotated rotated image. */
    settle(&f.s, f.idle);
    REQUIRE(session_buffer(&f.s, f.idle) != NULL);
    REQUIRE(rotated(&f.s).status == JOURNAL_OK && rotated(&f.s).status == JOURNAL_OK);
    reopen(&f.s, &f.p);
    five_is(&f, &f.s, "diskon.");
    five_end(&f);
}

/* Whatever is open defers it, and nothing is claimed. */
static void t_rotate_deferred(void)
{
    five f;
    five_begin(&f);
    rig *r = &f.s.r;
    journal_request *q = NULL, *y = NULL;
    journal_command *c = NULL;
    REQUIRE(group_begin(r, f.file, 1, &c) == JOURNAL_OK);
    REQUIRE(journal_rotate(r->j, &q) == JOURNAL_WAIT);
    journal_command_abort(c);
    saving v;
    saving_begin(r, &v, f.empty, 0, in_place(&f.p, "c"), "xz", 2, 41);
    REQUIRE(journal_rotate(r->j, &q) == JOURNAL_WAIT);
    (void)saving_prepared(r, &v);
    (void)submit_cancelled(r, f.empty, v.info.token, 0, 0);
    REQUIRE(journal_rotate(r->j, &q) == JOURNAL_WAIT);
    journal_cutoff_release(v.cutoff);
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    REQUIRE(piece_open_copy(reserve, (const uint8_t *)"xz", 2, &t) == PIECE_OK && piece_snapshot_take(t, &snap) == PIECE_OK);
    REQUIRE(journal_checkpoint_request(r->j, f.empty, snap, (journal_checkpoint_goal){.current_id = 41}, NULL, NULL,
                                       NULL, &q) == JOURNAL_OK);
    REQUIRE(journal_rotate(r->j, &y) == JOURNAL_WAIT);
    journal_result got = session_finish(&f.s, q);
    piece_snapshot_release(snap);
    piece_close(t);
    REQUIRE(journal_sync(r->j, NULL, got.position, &y) == JOURNAL_OK);
    REQUIRE(journal_rotate(r->j, &q) == JOURNAL_WAIT);
    session_turn(&f.s);
    REQUIRE(journal_rotate(r->j, &q) == JOURNAL_WAIT);
    REQUIRE(session_finish(&f.s, y).publication == JOURNAL_DURABLE);
    refuse_jobs = 1;
    REQUIRE(journal_rotate(r->j, &q) == JOURNAL_WAIT);
    fail_reserve = 0;
    REQUIRE(journal_rotate(r->j, &q) == JOURNAL_NOMEM);
    REQUIRE(rotated(&f.s).status == JOURNAL_OK);
    reopen(&f.s, &f.p);
    five_is(&f, &f.s, "diskon");
    five_end(&f);
}

/* Typing is never held up by the build, and what it wrote stays. */
static void t_rotate_miss(void)
{
    five f;
    five_begin(&f);
    uint64_t inode = inode_at(f.p.path);
    for (int how = 0; how < 4; how++) {
        journal_request *q = NULL;
        journal_command *open = NULL; /* and no record of it yet */
        uint64_t fresh = 0;
        REQUIRE(journal_rotate(f.s.r.j, &q) == JOURNAL_OK);
        REQUIRE(journal_state(f.s.r.j) == JOURNAL_HEALTHY && journal_reconcile(f.s.r.j) == JOURNAL_OK);
        if (how == 0) submit_insert(&f.s.r, f.file, 6, ".");
        if (how == 1) REQUIRE(journal_new_owner(f.s.r.j, &fresh) == JOURNAL_OK);
        if (how == 2) {
            tear_next = true;
            journal_request *held = key(&f.s.r, f.empty, 2, '!');
            REQUIRE(journal_state(f.s.r.j) == JOURNAL_GAP);
            REQUIRE(journal_reconcile(f.s.r.j) == JOURNAL_OK);
            REQUIRE(journal_request_result(held).status == JOURNAL_OK);
            journal_request_release(held);
            submit_delete(&f.s.r, f.empty, 2, 1);
        }
        if (how == 3) open = key_begin(&f.s.r, f.empty, 1);
        journal_result got = session_finish(&f.s, q);
        REQUIRE(got.status == JOURNAL_SUPERSEDED && got.publication == JOURNAL_ABSENT_EFFECT);
        REQUIRE(inode_at(f.p.path) == inode);
        if (how == 3) {
            fill_insert(open, 2, "!", 1);
            journal_request_release(journal_command_final(open));
            submit_delete(&f.s.r, f.empty, 2, 1);
        }
    }
    settle(&f.s, f.idle);
    REQUIRE(rotated(&f.s).status == JOURNAL_OK);
    reopen(&f.s, &f.p);
    five_is(&f, &f.s, "diskon.");
    five_end(&f);
}

/* Any step may fail: before the rename the old image never stopped, after it
 * only the directory is owed. */
static void t_rotate_steps(void)
{
    unsigned failed = 0;
    for (int n = 0;; n++) {
        five f;
        five_begin(&f);
        uint64_t inode = inode_at(f.p.path);
        journal_request *q = NULL;
        steps_reset();
        fail_step = n;
        REQUIRE(journal_rotate(f.s.r.j, &q) == JOURNAL_OK);
        bool parent = false;
        while (journal_request_result(q).status == JOURNAL_WAIT) {
            REQUIRE(journal_request_result(q).publication != JOURNAL_DURABLE);
            session_turn(&f.s);
            os_sleep_ns(20000);
            if (journal_state(f.s.r.j) == JOURNAL_PARENT_PENDING) /* WAIT while the worker syncs it */
                parent = journal_reconcile(f.s.r.j) == JOURNAL_IO || parent;
        }
        bool reached = fail_step < 0;
        fail_step = -1;
        journal_result got = journal_request_result(q);
        journal_request_release(q);
        if (reached && !parent) {
            REQUIRE(got.status == JOURNAL_IO && got.native_error != 0 && inode_at(f.p.path) == inode);
            submit_view(&f.s.r, f.idle, 1); /* it goes on at once */
            settle(&f.s, f.idle);
            REQUIRE(rotated(&f.s).status == JOURNAL_OK);
        } else {
            REQUIRE(got.status == JOURNAL_OK && got.publication == JOURNAL_DURABLE);
        }
        failed += reached;
        reopen(&f.s, &f.p);
        five_is(&f, &f.s, "diskon");
        five_end(&f);
        if (!reached) break;
    }
    REQUIRE(failed >= 4);

    five f;
    five_begin(&f);
    rename_mode = RENAME_DONE_BUT_DENIED;
    REQUIRE(rotated(&f.s).status == JOURNAL_OK);
    rename_mode = RENAME_AS_TOLD;
    settle(&f.s, f.idle);
    rename_mode = RENAME_UNSEEN;
    journal_request *q = NULL;
    REQUIRE(journal_rotate(f.s.r.j, &q) == JOURNAL_OK);
    while (journal_state(f.s.r.j) != JOURNAL_NAME_UNCERTAIN) session_turn(&f.s);
    REQUIRE(try_key(&f.s, f.file) == JOURNAL_WAIT && journal_reconcile(f.s.r.j) == JOURNAL_IO);
    rename_mode = RENAME_AS_TOLD;
    REQUIRE(journal_reconcile(f.s.r.j) == JOURNAL_WAIT);
    REQUIRE(session_finish(&f.s, q).status == JOURNAL_OK);
    reopen(&f.s, &f.p);
    five_is(&f, &f.s, "diskon");
    five_end(&f);
}

/* A writeback that is lost while a rotation is built ends the rotation; the
 * copy of it all comes first. */
static void t_rotate_lost(void)
{
    five f;
    five_begin(&f);
    journal_request *q = NULL, *k = NULL;
    REQUIRE(journal_rotate(f.s.r.j, &q) == JOURNAL_OK);
    k = key(&f.s.r, f.file, 6, '.');
    lose_writeback(&f.s, journal_request_result(k).position, NULL, NULL);
    REQUIRE(mend(&f.s) == 0);
    REQUIRE(session_finish(&f.s, q).status == JOURNAL_SUPERSEDED);
    REQUIRE(journal_request_result(k).publication == JOURNAL_DURABLE);
    journal_request_release(k);
    REQUIRE(rotated(&f.s).status == JOURNAL_OK);
    reopen(&f.s, &f.p);
    five_is(&f, &f.s, "diskon.");
    five_end(&f);
}

/* A text whose only origin is a save of a file that is gone cannot be carried.
 * The answer names both; the image stays and grows past its limit. */
static void t_rotate_blocked(void)
{
    five f;
    five_begin(&f);
    session_close(&f.s);
    session_start(&f.s, pool, reserve, f.p.path, 65536);
    const char *b = in_place(&f.p, "b");
    static char large[6000];
    memset(large, 'l', sizeof large - 1);
    uint64_t owner = rig_owner(&f.s.r);
    put_file(b, "x", 1);
    (void)submit_open(&f.s.r, owner, b, 51);
    submit_delete(&f.s.r, owner, 0, 1);
    REQUIRE(sizeof large - 1 > JOURNAL_PREFIX_BYTES);
    /* the text on disk only: an open, a save of it, then a stranger */
    char *path = strdup(in_place(&f.p, "large"));
    REQUIRE(path != NULL);
    put_file(path, large, sizeof large - 1);
    (void)submit_open(&f.s.r, owner, path, 52);
    save_whole(&f.s, &f.v, owner, 0, path, large, 52);
    put_foreign(path, "stranger", 8);
    settle(&f.s, f.idle);
    uint64_t inode = inode_at(f.p.path);
    while (try_key(&f.s, f.value) == JOURNAL_OK) continue;
    REQUIRE(journal_reconcile(f.s.r.j) == JOURNAL_OK && try_key(&f.s, f.value) == JOURNAL_LIMIT);
    journal_request *q = NULL;
    REQUIRE(journal_rotate(f.s.r.j, &q) == JOURNAL_OK);
    journal_result got = session_wait(&f.s, q);
    journal_blocked why = {0};
    REQUIRE(got.status == JOURNAL_SOURCE && got.publication == JOURNAL_ABSENT_EFFECT);
    REQUIRE(journal_rotation_blocked(q, &why) && why.owner == owner);
    REQUIRE(why.path_len == strlen(path) && !memcmp(why.path, path, why.path_len));
    journal_request_release(q);
    REQUIRE(inode_at(f.p.path) == inode && size_at(f.p.path) <= 65536);
    /* Typing goes on, a claim at a time. */
    for (int i = 0; i < 100; i++) {
        REQUIRE(try_key(&f.s, f.value) == JOURNAL_LIMIT && journal_reconcile(f.s.r.j) == JOURNAL_OK);
        REQUIRE(try_key(&f.s, f.value) == JOURNAL_OK);
    }
    /* A checkpoint of the live text by value, then the rotation succeeds. */
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    REQUIRE(piece_open_copy(reserve, (const uint8_t *)large, sizeof large - 1, &t) == PIECE_OK && piece_snapshot_take(t, &snap) == PIECE_OK);
    journal_checkpoint_goal goal = {.current_id = 52};
    journal_err e = journal_checkpoint_request(f.s.r.j, owner, snap, goal, NULL, NULL, NULL, &q);
    if (e == JOURNAL_LIMIT) {
        REQUIRE(journal_reconcile(f.s.r.j) == JOURNAL_OK);
        e = journal_checkpoint_request(f.s.r.j, owner, snap, goal, NULL, NULL, NULL, &q);
    }
    REQUIRE(e == JOURNAL_OK && session_finish(&f.s, q).status == JOURNAL_OK);
    piece_snapshot_release(snap);
    piece_close(t);
    uint64_t before = size_at(f.p.path);
    REQUIRE(rotated(&f.s).status == JOURNAL_OK);
    REQUIRE(size_at(f.p.path) < before && try_key(&f.s, f.value) == JOURNAL_OK);
    reopen(&f.s, &f.p);
    REQUIRE(f.s.result.status == JOURNAL_OK && says(&f.s, owner, large));
    const journal_frame *target = session_control(&f.s, owner, JOURNAL_REC_TARGET);
    journal_target at;
    REQUIRE(target && journal_target_decode(target, &at) == JOURNAL_CODEC_OK && at.binding == JOURNAL_TARGET_BOUND);
    REQUIRE(at.path_len == strlen(path) && !memcmp(at.path, path, at.path_len));
    free(path);
    five_end(&f);
}

/* A rotation that must end with SOURCE and name owner and path. */
static void refused_for(session *s, const place *p, uint64_t owner, const char *path)
{
    journal_request *q = NULL;
    journal_blocked why = {.owner = 99};
    size_t before, after;
    uint8_t *old = get_file(p->path, &before);
    REQUIRE(journal_rotate(s->r.j, &q) == JOURNAL_OK);
    REQUIRE(!journal_rotation_blocked(q, &why) && why.owner == 99 && !why.path);
    REQUIRE(session_wait(s, q).status == JOURNAL_SOURCE);
    REQUIRE(journal_rotation_blocked(q, &why) && why.owner == owner);
    REQUIRE(why.path_len == strlen(path) && !memcmp(why.path, path, why.path_len));
    journal_request_release(q);
    uint8_t *now = get_file(p->path, &after);
    REQUIRE(before == after && !memcmp(old, now, after));
    free(old);
    free(now);
}

/* A draft whose file is away blocks, whether or not the file was saved to, and
 * no longer once the file is back. */
static void t_rotate_unresolved(void)
{
    five f;
    five_begin(&f);
    const char *a = in_place(&f.p, "a"), *away = in_place(&f.p, "away");
    REQUIRE(rename(a, away) == 0);
    refused_for(&f.s, &f.p, f.file, a);
    reopen(&f.s, &f.p);
    REQUIRE(f.s.result.status == JOURNAL_SOURCE);
    settle(&f.s, f.idle);
    refused_for(&f.s, &f.p, f.file, a);
    REQUIRE(rename(away, a) == 0); /* the ctime moves; the prefix is the whole file */
    journal_request *q = NULL;
    REQUIRE(journal_rotate(f.s.r.j, &q) == JOURNAL_OK);
    journal_blocked why;
    REQUIRE(session_wait(&f.s, q).status == JOURNAL_OK && !journal_rotation_blocked(q, &why));
    journal_request_release(q);
    reopen(&f.s, &f.p);
    five_is(&f, &f.s, "diskon");
    five_end(&f);
}

/* New times enter an image only with a proof (A40 and the ruling on it): the
 * strict identity, or the whole content against a witness, read while nothing
 * moved. A large file with an edit, after a mode change: */
typedef enum chmod_case { WITNESSED, NO_WITNESS, READ_WHILE_IT_CHANGES, CHANGED_AFTER_THE_READ } chmod_case;
static void t_rotate_proof(void)
{
    static char large[6000];
    memset(large, 'l', sizeof large - 1);
    for (int c = WITNESSED; c <= CHANGED_AFTER_THE_READ; c++) {
        place p = place_new();
        session s;
        saving v;
        session_start(&s, pool, reserve, p.path, 0);
        uint64_t owner = rig_owner(&s.r), idle = rig_owner(&s.r);
        const char *path = in_place(&p, "text");
        put_file(path, large, sizeof large - 1);
        (void)submit_open(&s.r, owner, path, 7);
        if (c != NO_WITNESS) save_whole(&s, &v, owner, 0, path, large, 7);
        submit_insert(&s.r, owner, 0, "x");
        settle(&s, idle);
        if (c == CHANGED_AFTER_THE_READ) touch_at_write = path;
        else change_mode(path);
        if (c == READ_WHILE_IT_CHANGES) touch_during_read = path;
        if (c == WITNESSED) {
            REQUIRE(rotated(&s).status == JOURNAL_OK);
        } else if (c == CHANGED_AFTER_THE_READ) {
            REQUIRE(rotated(&s).status == JOURNAL_SUPERSEDED && touch_at_write == NULL);
        } else {
            refused_for(&s, &p, owner, path);
            REQUIRE(touch_during_read == NULL);
        }
        reopen(&s, &p);
        found_buffer *b = session_buffer(&s, owner);
        REQUIRE(b && (b->tree != NULL) == (c != NO_WITNESS));
        session_close(&s);
        place_remove(&p);
    }
}

/* The save order goes on in a rotated image: a save right after the rotation,
 * with nothing typed, of a buffer that is a file and of one that is a text. A
 * start between PREPARED and FINISHED finds the text in either. */
static void t_rotate_then_save(void)
{
    for (int which = 0; which < 3; which++) {
        five f;
        five_begin(&f);
        uint64_t owner = which == 0 ? f.saved : which == 1 ? f.value : f.empty;
        const char *text = which == 0 ? "saved" : which == 1 ? "junk" : "xz";
        if (which == 0) submit_delete(&f.s.r, owner, 5, 1);
        if (which == 0) save_whole(&f.s, &f.v, owner, f.v.info.new_key, in_place(&f.p, "b"), "saved", 21);
        if (which == 1) submit_delete(&f.s.r, owner, 4, 1);
        if (which == 1) (void)submit_checkpoint(&f.s, owner, "junk", 4, 32, 0, NULL);
        settle(&f.s, f.idle);
        REQUIRE(rotated(&f.s).status == JOURNAL_OK);
        saving v;
        saving_begin(&f.s.r, &v, owner, which == 0 ? f.v.info.new_key : 0, in_place(&f.p, "b"), text, strlen(text),
                     which == 0 ? 21 : which == 1 ? 32 : 77);
        (void)saving_prepared(&f.s.r, &v);
        REQUIRE(rename(v.temp, v.path) == 0);
        journal_cutoff_release(v.cutoff);
        reopen(&f.s, &f.p); /* the text is proven by the witness alone if the buffer was a file */
        found_buffer *b = session_buffer(&f.s, owner);
        REQUIRE(f.s.result.status == (which == 0 ? JOURNAL_OK : f.s.result.status));
        REQUIRE(b && b->pending && says(&f.s, owner, text));
        v.cutoff = b->pending;
        b->pending = NULL;
        (void)saving_declared(&f.s.r, &v);
        journal_request *y = NULL;
        REQUIRE(journal_sync(f.s.r.j, v.cutoff, saving_finished(&f.s.r, &v).position, &y) == JOURNAL_OK);
        REQUIRE(session_finish(&f.s, y).publication == JOURNAL_DURABLE);
        journal_cutoff_release(v.cutoff);
        settle(&f.s, f.idle);
        if (which != 0) { /* the other buffer's file was replaced: its save is all that held the text */
            journal_request *q = NULL;
            REQUIRE(journal_rotate(f.s.r.j, &q) == JOURNAL_OK);
            journal_result got = session_finish(&f.s, q);
            REQUIRE(got.status == JOURNAL_OK || got.status == JOURNAL_SOURCE);
        } else {
            REQUIRE(rotated(&f.s).status == JOURNAL_OK);
        }
        reopen(&f.s, &f.p);
        b = session_buffer(&f.s, owner);
        REQUIRE(b && says(&f.s, owner, text) && b->current_id == b->saved_id);
        five_end(&f);
    }
}

/* A mode that changes before a rotation is taken over; one that changes after
 * it is told from a rewrite only where the image still has the whole CRC. */
static void t_rotate_chmod(void)
{
    static char large[6000];
    memset(large, 'l', sizeof large - 1);
    for (int small = 0; small < 2; small++) {
        place p = place_new();
        session s;
        saving v;
        session_start(&s, pool, reserve, p.path, 0);
        uint64_t owner = rig_owner(&s.r), idle = rig_owner(&s.r);
        const char *text = small ? "small" : large, *path = in_place(&p, "text");
        put_file(path, text, strlen(text));
        (void)submit_open(&s.r, owner, path, 7); /* so its text is nowhere by value */
        save_whole(&s, &v, owner, 0, path, text, 7);
        submit_insert(&s.r, owner, 0, "x");
        change_mode(v.path);
        settle(&s, idle);
        REQUIRE(rotated(&s).status == JOURNAL_OK);
        reopen(&s, &p);
        found_buffer *b = session_buffer(&s, owner);
        REQUIRE(b && b->tree && piece_length(piece_tree_view(b->tree)) == strlen(text) + 1 && b->saved_id == 7);
        session_close(&s);
        change_mode(v.path);
        session_start(&s, pool, reserve, p.path, 0);
        b = session_buffer(&s, owner);
        REQUIRE(b && (b->tree != NULL) == (small != 0));
        session_close(&s);
        place_remove(&p);
    }
}

/* The session relies on a text that the image holds by value. A save makes a
 * file its origin, and rotation must not make it depend on that file alone. */
static void t_rotate_stays_by_value(void)
{
    place p = place_new();
    session s;
    saving v;
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r);
    submit_insert(&s.r, owner, 0, "mine");
    save_whole(&s, &v, owner, 0, in_place(&p, "text"), "mine", 7);
    settle(&s, owner);
    REQUIRE(rotated(&s).status == JOURNAL_OK);
    reopen(&s, &p);
    REQUIRE(says(&s, owner, "mine") && session_buffer(&s, owner)->current_id == 7 && session_buffer(&s, owner)->saved_id == 7);
    session_close(&s);
    put_foreign(v.path, "theirs", 6);
    session_start(&s, pool, reserve, p.path, 0);
    REQUIRE(says(&s, owner, "mine") && session_buffer(&s, owner)->saved_id == 0);
    session_close(&s);
    place_remove(&p);
}

/* A text of the largest small size, as the session is told to treat it: after
 * its first key it stands by value, no key waits for that, and from then on
 * neither a restart nor a rotation needs the file. */
static void t_self_contained(void)
{
    enum { WHOLE = JOURNAL_SELF_CONTAINED_LIMIT };
    char *text = malloc(WHOLE + 3);
    REQUIRE(text != NULL);
    for (size_t i = 0; i < WHOLE + 3; i++) text[i] = (char)('a' + i % 23);
    place p = place_new();
    session s;
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r), idle = rig_owner(&s.r);
    const char *path = in_place(&p, "small");
    put_file(path, text + 1, WHOLE - 1);
    submit_view(&s.r, idle, 1);
    uint64_t key = submit_open(&s.r, owner, path, 7);
    submit_insert(&s.r, owner, 0, "a"); /* text[0]: now at the limit, inclusive */
    journal_generation value = generation_of(path, key);
    value.flags = JOURNAL_GENERATION_VALUE_ONLY;
    (void)submit_generation(&s.r, &value);
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    journal_request *q = NULL, *y = NULL;
    REQUIRE(piece_open_copy(s.reserve, (const uint8_t *)text, WHOLE, &t) == PIECE_OK && piece_snapshot_take(t, &snap) == PIECE_OK);
    REQUIRE(journal_checkpoint_request(s.r.j, owner, snap, (journal_checkpoint_goal){.current_id = 8}, NULL, NULL,
                                       NULL, &q) == JOURNAL_OK);
    size_t typed = 0; /* between the literals, and each is acknowledged at once */
    while (journal_request_result(q).status == JOURNAL_WAIT) {
        session_turn(&s);
        if (typed < 2) submit_insert(&s.r, owner, WHOLE + typed, (char[]){text[WHOLE + typed], 0}), typed++;
        if (!journal_runnable(s.r.j)) os_sleep_ns(20000);
    }
    REQUIRE(typed == 2 && journal_request_result(q).status == JOURNAL_OK);
    REQUIRE(journal_sync(s.r.j, NULL, journal_request_result(q).position, &y) == JOURNAL_OK);
    journal_request_release(q);
    REQUIRE(session_finish(&s, y).publication == JOURNAL_DURABLE);
    piece_snapshot_release(snap);
    piece_close(t);
    REQUIRE(unlink(path) == 0);
    for (int again = 0; again < 2; again++) {
        reopen(&s, &p);
        found_buffer *b = session_buffer(&s, owner);
        REQUIRE(s.result.status == JOURNAL_OK && b && tree_is(b->tree, text, WHOLE + 2));
        settle(&s, idle);
        if (!again) REQUIRE(rotated(&s).status == JOURNAL_OK);
    }
    session_close(&s);
    /* (P) The framed size beside the constant, and that the budget holds 63. */
    uint64_t literals = (WHOLE + JOURNAL_LITERAL_LIMIT - 1) / JOURNAL_LITERAL_LIMIT;
    uint64_t framed = WHOLE + literals * (JOURNAL_HEADER_BYTES + 8) + 3 * JOURNAL_HEADER_BYTES + 36;
    REQUIRE(framed == 1059068 && JOURNAL_ROTATION_BUDGET / framed == 63);
    place_remove(&p);
    free(text);
}

/* ---- what a rotated text rests on ---- */

/* One text, made by steps: o opens the first file, s takes a save to the
 * second, f ends it, c writes a checkpoint, i types at the end, r copies from
 * the first file to the front, R rotates, x takes the first file away until the
 * image is made, y the second. Each file has a folder of its own, so
 * that it can go away and come back without a new ctime. */
typedef struct rests { place p; char unrotated[256], one[256], two[256], first[256], second[256]; uint64_t owner; char *text; size_t n; } rests;
static void rests_make(rests *t, const char *how, size_t size)
{
    t->p = place_new();
    REQUIRE(snprintf(t->one, sizeof t->one, "%s/one", t->p.dir) < 256 && snprintf(t->two, sizeof t->two, "%s/two", t->p.dir) < 256);
    REQUIRE(mkdir(t->one, 0700) == 0 && mkdir(t->two, 0700) == 0);
    (void)snprintf(t->unrotated, sizeof t->unrotated, "%.200s/unrotated", t->p.dir);
    (void)snprintf(t->first, sizeof t->first, "%.200s/first", t->one);
    (void)snprintf(t->second, sizeof t->second, "%.200s/second", t->two);
    t->text = malloc(size + 64);
    REQUIRE(t->text != NULL);
    memset(t->text, 'a', size);
    memcpy(t->text, "here", 4);
    put_file(t->first, t->text, size);
    session s;
    session_start(&s, pool, reserve, t->p.path, 0);
    uint64_t idle = rig_owner(&s.r), key = 0, id = 10;
    t->owner = rig_owner(&s.r);
    t->n = 0;
    saving v;
    char away[2][256];
    (void)snprintf(away[0], sizeof away[0], "%.200s/gone1", t->p.dir);
    (void)snprintf(away[1], sizeof away[1], "%.200s/gone2", t->p.dir);
    for (const char *at = how; *at; at++) {
        if (strchr("oir", *at)) id++; /* another text */
        if (*at == 'o') {
            key = submit_open(&s.r, t->owner, t->first, id);
            t->n = size;
        } else if (*at == 'i' || *at == 'r') {
            if (*at == 'r') memmove(t->text + 4, t->text, t->n);
            memcpy(*at == 'i' ? t->text + t->n : t->text, *at == 'i' ? "type" : "here", 4);
            if (*at == 'i') submit_insert(&s.r, t->owner, t->n, "type");
            else submit_restore(&s.r, t->owner, 0, key, 0, 4);
            t->n += 4;
        } else if (*at == 'x') {
            REQUIRE(rename(t->one, away[0]) == 0);
        } else if (*at == 'y') {
            REQUIRE(rename(t->two, away[1]) == 0);
        } else if (*at == 'R') {
            settle(&s, idle);
            REQUIRE(rotated(&s).status == JOURNAL_OK);
        } else if (*at == 'c') {
            (void)submit_checkpoint(&s, t->owner, t->text, t->n, id, 0, NULL);
        } else if (*at == 's') {
            saving_begin(&s.r, &v, t->owner, 0, t->second, t->text, t->n, id);
            (void)saving_prepared(&s.r, &v);
            REQUIRE(rename(v.temp, v.path) == 0);
        } else if (*at == 'f') {
            (void)saving_declared(&s.r, &v);
            (void)saving_finished(&s.r, &v);
            journal_cutoff_release(v.cutoff);
        }
    }
    settle(&s, idle);
    size_t n;
    uint8_t *whole = get_file(t->p.path, &n);
    put_file(t->unrotated, whole, n);
    free(whole);
    REQUIRE(rotated(&s).status == JOURNAL_OK);
    session_close(&s);
    if (strchr(how, 'x')) REQUIRE(rename(away[0], t->one) == 0);
    if (strchr(how, 'y')) REQUIRE(rename(away[1], t->two) == 0);
}
static bool rests_found(const rests *t, const char *path)
{
    session s;
    session_start(&s, pool, reserve, path, 0);
    found_buffer *b = session_buffer(&s, t->owner);
    bool found = b && b->tree;
    if (found) REQUIRE(tree_is(b->tree, t->text, t->n));
    session_close(&s);
    return found;
}
/* Bits: which files may be away without the text being lost, by image. */
static void rests_judge(const rests *t, unsigned *old, unsigned *now)
{
    char away[256];
    *old = *now = 0;
    for (unsigned gone = 0; gone < 4; gone++) {
        (void)snprintf(away, sizeof away, "%.200s/gone1", t->p.dir);
        if (gone & 1) REQUIRE(rename(t->one, away) == 0);
        (void)snprintf(away, sizeof away, "%.200s/gone2", t->p.dir);
        if (gone & 2) REQUIRE(rename(t->two, away) == 0);
        *old |= (unsigned)rests_found(t, t->unrotated) << gone;
        *now |= (unsigned)rests_found(t, t->p.path) << gone;
        if (gone & 2) REQUIRE(rename(away, t->two) == 0);
        (void)snprintf(away, sizeof away, "%.200s/gone1", t->p.dir);
        if (gone & 1) REQUIRE(rename(away, t->one) == 0);
    }
}
static void rests_end(rests *t)
{
    (void)unlink(t->first);
    (void)unlink(t->second);
    REQUIRE(rmdir(t->one) == 0 && rmdir(t->two) == 0);
    free(t->text);
    place_remove(&t->p);
}

/* No text needs a file after a rotation that it did not need before: every
 * mix of typing, copying and checkpoints around a save, in a fresh image and
 * in one that a rotation made, and every set of files gone. */
static void t_rotate_rests(void)
{
    static const char what[] = "-irc";
    enum { MIXES = 4 * 4 * 4 * 4, BOTH = 15 };
    unsigned first = 0, last = 4 * MIXES;
    const char *part = getenv("SEEDS");
    if (part) REQUIRE(sscanf(part, "%u-%u", &first, &last) == 2);
    for (unsigned i = first; i < last; i++) {
        /* Every other lot starts from nothing: it has no file to copy from. */
        bool opened = i / MIXES % 2 == 0;
        char how[] = {opened ? 'o' : '-', what[i % 4], i < 2 * MIXES ? '-' : 'R', 's', what[i / 4 % 4], what[i / 16 % 4], 'f', what[i / 64 % 4], 0};
        if (!opened && strchr(how, 'r')) continue;
        rests t;
        unsigned old, now;
        rests_make(&t, how, 8);
        rests_judge(&t, &old, &now);
        if (part || !(old & 1) || (old & ~now)) fprintf(stderr, "steps %s: %x, rotated %x\n", how, old, now);
        REQUIRE((old & 1) && !(old & ~now));
        rests_end(&t);
    }
    if (part) return;
    /* Above the self-contained size no file is written out for this. */
    enum { SMALL = 8, LARGE = JOURNAL_SELF_CONTAINED_LIMIT + 1 };
    static const struct { const char *how; size_t size; unsigned old, now; } one[] = {
        {"osif", LARGE, 7, 3},      /* the one exception: either file did, now the second must */
        {"osify", LARGE, 7, 5},     /* or the first, if it alone is there to vouch for the text */
        {"osrf", LARGE, 5, 5},      /* the first was needed in any case, so the second is not */
        {"ocsf", LARGE, BOTH, BOTH},
        {"ocrsf", LARGE, 7, BOTH},  /* a checkpoint and a range of the first file, or the second file */
        {"osify", SMALL, 7, BOTH},  /* a file that is away may come back, so it still counts */
        {"osifx", SMALL, 7, BOTH},
        {"ocsrfy", SMALL, 5, 5},
        {"osrfy", SMALL, 5, 5},
    };
    for (size_t i = 0; i < sizeof one / sizeof *one; i++) {
        rests t;
        unsigned old, now;
        rests_make(&t, one[i].how, one[i].size);
        rests_judge(&t, &old, &now);
        if (old != one[i].old || now != one[i].now) fprintf(stderr, "steps %s, %zu: %x, rotated %x\n", one[i].how, one[i].size, old, now);
        REQUIRE(old == one[i].old && now == one[i].now);
        rests_end(&t);
    }
}

/* An empty buffer whose save the last session left open: once that is cancelled
 * nothing but its name is left, and it must take text after a rotation. */
static void t_rotate_empty(void)
{
    place p = place_new();
    session s;
    session_start(&s, pool, reserve, p.path, 0);
    uint64_t owner = rig_owner(&s.r), bound = rig_owner(&s.r), idle = rig_owner(&s.r);
    saving v, u;
    saving_begin(&s.r, &v, owner, 0, in_place(&p, "one"), "", 0, 4);
    (void)saving_prepared(&s.r, &v);
    put_file(in_place(&p, "two"), "", 0);
    submit_target(&s.r, bound, in_place(&p, "two"));
    saving_begin(&s.r, &u, bound, 0, in_place(&p, "two"), "", 0, 5);
    (void)saving_prepared(&s.r, &u);
    settle(&s, idle);
    journal_cutoff_release(v.cutoff);
    journal_cutoff_release(u.cutoff);
    session_drop(&s);
    session_start(&s, pool, reserve, p.path, 0);
    (void)submit_cancelled(&s.r, owner, v.info.token, 0, 0);
    (void)submit_cancelled(&s.r, bound, u.info.token, 0, 0);
    for (size_t i = 0; i < s.buffers; i++) {
        if (s.buffer[i].pending) journal_cutoff_release(s.buffer[i].pending);
        s.buffer[i].pending = NULL;
    }
    settle(&s, idle);
    for (int i = 0; i < 2; i++) {
        REQUIRE(rotated(&s).status == JOURNAL_OK);
        journal_capture_info info;
        journal_cutoff *cut = NULL;
        REQUIRE(journal_capture(s.r.j, i ? owner : bound, 0, 8, &info, &cut) == JOURNAL_OK);
        journal_cutoff_release(cut);
    }
    submit_insert(&s.r, owner, 0, "typed");
    submit_insert(&s.r, bound, 0, "typed too");
    settle(&s, idle);
    session_close(&s);
    session_start(&s, pool, reserve, p.path, 0);
    REQUIRE(says(&s, owner, "typed") && says(&s, bound, "typed too"));
    session_close(&s);
    place_remove(&p);
}

/* The image goes into memory (v2-a9c), or comes back. */
static void move_image(session *s, bool back)
{
    for (unsigned turns = 0; journal_in_memory(s->r.j) == back; turns++) {
        REQUIRE(turns < 100000);
        journal_err e = back ? journal_to_disk(s->r.j, 0) : journal_to_memory(s->r.j);
        REQUIRE(e == JOURNAL_OK || e == JOURNAL_WAIT);
        session_turn(s);
        if (!journal_runnable(s->r.j)) os_sleep_ns(20000);
    }
}

/* Everything a caller may still hold from before a rotation, given to every
 * call that takes it: positions, keys and declarations. A second rotation may
 * follow, a lost writeback, a move into memory, and that with the way back;
 * the last two also without any rotation, which forgets nothing. */
static void t_rotate_held(void)
{
    enum { ONCE, TWICE, LOST, INTO_MEMORY, AND_BACK, ONLY_INTO_MEMORY, ONLY_BACK, HOWS };
    for (int how = 0; how < HOWS; how++) {
        const bool rotates = how < ONLY_INTO_MEMORY;
        place p = place_new();
        session s;
        session_start(&s, pool, reserve, p.path, 0);
        uint64_t owner = rig_owner(&s.r), idle = rig_owner(&s.r), closed = rig_owner(&s.r);
        char kept_path[256], left_path[256];
        (void)snprintf(kept_path, sizeof kept_path, "%s", in_place(&p, "kept"));
        (void)snprintf(left_path, sizeof left_path, "%s", in_place(&p, "left"));
        put_file(kept_path, "kept text", 9);
        put_file(left_path, "left text", 9);
        uint64_t kept = submit_open(&s.r, owner, kept_path, 5), left = submit_open(&s.r, closed, left_path, 6);
        journal_generation kept_decl = generation_of(kept_path, kept), left_decl = generation_of(left_path, left);
        journal_request *edit = key(&s.r, owner, 0, 'e');
        journal_position at_first = journal_request_result(edit).position;
        submit_tabs(&s.r, (const uint64_t[]){owner, idle}, 2);
        settle(&s, idle);
        change_mode(kept_path); /* and so the image takes a ctime that kept_decl lacks */
        if (rotates) REQUIRE(rotated(&s).status == JOURNAL_OK);
        journal_position after = journal_request_result(edit).position;
        if (how >= INTO_MEMORY) move_image(&s, false);
        if (how == AND_BACK || how == ONLY_BACK) {
            submit_insert(&s.r, idle, 0, "z");
            after = journal_request_result(edit).position; /* of the image in memory */
            move_image(&s, true);
        }
        if (how == TWICE) {
            settle(&s, idle);
            REQUIRE(rotated(&s).status == JOURNAL_OK);
        }
        if (how == LOST) {
            journal_request *k = key(&s.r, idle, 0, 'k');
            lose_writeback(&s, journal_request_result(k).position, NULL, NULL);
            journal_request_release(k);
            REQUIRE(mend(&s) == 0);
        }
        /* positions */
        const journal_position held[] = {at_first, after, journal_request_result(edit).position};
        for (size_t i = 0; i < 3; i++) {
            journal_request *y = NULL;
            REQUIRE(journal_sync(s.r.j, NULL, held[i], &y) == JOURNAL_OK);
            REQUIRE(session_finish(&s, y).publication == JOURNAL_DURABLE);
            piece_tree *t = NULL;
            piece_snapshot *snap = NULL;
            journal_request *q = NULL;
            REQUIRE(piece_open_copy(reserve, (const uint8_t *)"ekept text", 10, &t) == PIECE_OK && piece_snapshot_take(t, &snap) == PIECE_OK);
            REQUIRE(journal_checkpoint_request(s.r.j, owner, snap, (journal_checkpoint_goal){.minimum = held[i], .current_id = 9},
                                               NULL, NULL, NULL, &q) == JOURNAL_OK);
            if (i) REQUIRE(session_finish(&s, q).status == JOURNAL_OK);
            else journal_request_release(q); /* the next one joins it or takes its place */
            piece_snapshot_release(snap);
            piece_close(t);
        }
        journal_request_release(edit);
        /* keys */
        REQUIRE(journal_range_allowed(s.r.j, kept) && journal_range_allowed(s.r.j, left) == !rotates);
        journal_command *c = NULL;
        size_t n = 0;
        journal_restore copy = {0, left, 0, 4};
        REQUIRE(journal_command_begin(s.r.j, owner, (journal_member_claim){.count = 1, .framed_bytes = 64, .largest_frame = 64},
                                      JOURNAL_REC_COMMAND_COMMIT, 0, &c) == JOURNAL_OK);
        REQUIRE(journal_restore_encode(journal_command_payload(c), 32, &n, &copy) == JOURNAL_CODEC_OK);
        REQUIRE(journal_command_member(c, JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE, n) == (rotates ? JOURNAL_SOURCE : JOURNAL_OK));
        journal_command_abort(c);
        uint8_t payload[72 + 4096];
        journal_request *q = NULL;
        journal_record rec = {.type = JOURNAL_REC_BASE, .owner = owner, .payload = payload};
        REQUIRE(journal_base_encode(payload, sizeof payload, &n, &(journal_base){left, 6}) == JOURNAL_CODEC_OK);
        rec.payload_len = n;
        if (rotates) REQUIRE(journal_append(s.r.j, &rec, &q) == JOURNAL_SOURCE);
        /* declarations */
        rec = (journal_record){.type = JOURNAL_REC_GENERATION, .payload = payload};
        left_decl.flags = kept_decl.flags = JOURNAL_GENERATION_VALUE_ONLY;
        REQUIRE(journal_generation_encode(payload, sizeof payload, &n, &left_decl) == JOURNAL_CODEC_OK);
        rec.payload_len = n;
        REQUIRE(journal_append(s.r.j, &rec, &q) == (rotates ? JOURNAL_SOURCE : JOURNAL_OK));
        if (!rotates) journal_request_release(q);
        submit_restore(&s.r, owner, 0, kept, 0, 4);
        (void)submit_generation(&s.r, &kept_decl);
        REQUIRE(!journal_range_allowed(s.r.j, kept));
        uint64_t again = 0;
        kept_decl.flags = 0;
        REQUIRE(journal_source_key(s.r.j, &kept_decl, &again, &q) == JOURNAL_OK && again);
        if (q) journal_request_release(q);
        /* a save over either file */
        for (int i = 0; i < 2; i++) {
            journal_capture_info info;
            journal_cutoff *cut = NULL;
            REQUIRE(journal_capture(s.r.j, owner, i ? kept : left, 5, &info, &cut) == JOURNAL_OK);
            journal_cutoff_release(cut);
        }
        if (journal_in_memory(s.r.j)) move_image(&s, true);
        reopen(&s, &p);
        REQUIRE(s.result.status == JOURNAL_OK && says(&s, owner, "keptekept text"));
        REQUIRE(!journal_range_allowed(s.r.j, kept)); /* the flag reached the image */
        session_close(&s);
        place_remove(&p);
    }
}

/* Between the rename and the directory barrier nothing new is durable, and
 * nothing that was durable stops being so. */
static void t_rotate_durable(void)
{
    five f;
    five_begin(&f);
    journal_request *old = key(&f.s.r, f.empty, 2, '!'), *q = NULL, *y = NULL;
    settle(&f.s, f.idle);
    journal_request *late = key(&f.s.r, f.empty, 3, '?');
    REQUIRE(journal_request_result(old).publication == JOURNAL_DURABLE);
    parent_denied = true;
    REQUIRE(journal_rotate(f.s.r.j, &q) == JOURNAL_OK);
    while (journal_state(f.s.r.j) != JOURNAL_PARENT_PENDING) session_turn(&f.s);
    for (int i = 0; i < 3; i++) {
        REQUIRE(journal_request_result(old).publication == JOURNAL_DURABLE);
        REQUIRE(journal_request_result(late).publication == JOURNAL_VISIBLE);
        REQUIRE(journal_request_result(q).publication != JOURNAL_DURABLE);
        if (!y) REQUIRE(journal_sync(f.s.r.j, NULL, journal_request_result(late).position, &y) == JOURNAL_OK);
        REQUIRE(journal_request_result(y).status == JOURNAL_WAIT);
        while (journal_reconcile(f.s.r.j) != JOURNAL_IO) session_turn(&f.s); /* one more refused attempt */
        session_turn(&f.s);
    }
    while (journal_reconcile(f.s.r.j) != JOURNAL_IO) session_turn(&f.s);
    parent_denied = false; /* no job runs now */
    REQUIRE(session_finish(&f.s, y).publication == JOURNAL_DURABLE);
    REQUIRE(journal_request_result(late).publication == JOURNAL_DURABLE);
    REQUIRE(session_finish(&f.s, q).publication == JOURNAL_DURABLE);
    journal_request_release(old);
    journal_request_release(late);
    submit_delete(&f.s.r, f.empty, 2, 2);
    reopen(&f.s, &f.p);
    five_is(&f, &f.s, "diskon");
    five_end(&f);
}

/* Quitting while a rotation is under way: it ends first. If the name or the
 * directory never answers, nothing is owed that waiting could still get: both
 * images hold every record. */
static void t_rotate_quit(void)
{
    for (int how = 0; how < 3; how++) {
        five f;
        five_begin(&f);
        journal_request *q = NULL;
        if (how == 1) rename_mode = RENAME_UNSEEN;
        if (how == 2) parent_denied = true;
        REQUIRE(journal_rotate(f.s.r.j, &q) == JOURNAL_OK);
        if (how) while (journal_state(f.s.r.j) != (how == 1 ? JOURNAL_NAME_UNCERTAIN : JOURNAL_PARENT_PENDING) ||
                        journal_runnable(f.s.r.j)) session_turn(&f.s);
        REQUIRE(journal_close(f.s.r.j) == JOURNAL_WAIT); /* the caller still holds the request */
        journal_request_release(q);
        session_drop(&f.s);
        unsigned turns = 0;
        while (journal_close(f.s.r.j) != JOURNAL_OK) {
            REQUIRE(turns++ < 2000); /* (E) 40 ms and more, for a worker's one small file */
            session_turn(&f.s);
            os_sleep_ns(20000);
        }
        close(f.s.r.fd);
        rename_mode = RENAME_AS_TOLD;
        parent_denied = false;
        session_start(&f.s, pool, reserve, f.p.path, 0);
        five_is(&f, &f.s, "diskon");
        five_end(&f);
    }
}

/* What TABS left out is gone, and nobody can type into the hole. */
static void t_rotate_closed(void)
{
    five f;
    five_begin(&f);
    const uint64_t ids[] = {f.idle, f.empty, f.value, f.saved};
    submit_tabs(&f.s.r, ids, 4);
    settle(&f.s, f.idle);
    REQUIRE(rotated(&f.s).status == JOURNAL_OK);
    REQUIRE(try_key(&f.s, f.file) == JOURNAL_SOURCE);
    journal_capture_info info;
    journal_cutoff *cut = NULL;
    REQUIRE(journal_capture(f.s.r.j, f.file, 0, 5, &info, &cut) == JOURNAL_SOURCE);
    /* Its key is forgotten with it. A new open asks again. */
    uint8_t payload[16];
    size_t n = 0;
    REQUIRE(journal_base_encode(payload, sizeof payload, &n, &(journal_base){1, 11}) == JOURNAL_CODEC_OK);
    journal_record rec = {.type = JOURNAL_REC_BASE, .owner = f.file, .payload = payload, .payload_len = n};
    journal_request *q = NULL;
    REQUIRE(journal_append(f.s.r.j, &rec, &q) == JOURNAL_SOURCE);
    REQUIRE(!journal_range_allowed(f.s.r.j, 1));
    REQUIRE(submit_open(&f.s.r, f.file, in_place(&f.p, "a"), 12) > 2);
    submit_insert(&f.s.r, f.file, 7, "!");
    reopen(&f.s, &f.p);
    REQUIRE(f.s.buffers == 5 && says(&f.s, f.file, "on disk!"));
    five_end(&f);
}

/* ---- rotation against the flat model ---- */

static void t_rotate_model(void)
{
    enum { CASES = 400 };
    unsigned first = 0, last = CASES, carried = 0, blocked = 0;
    const char *part = getenv("SEEDS");
    if (part) REQUIRE(sscanf(part, "%u-%u", &first, &last) == 2);
    model *m = malloc(sizeof *m);
    REQUIRE(m != NULL);
    for (unsigned i = first; i < last; i++) {
        memset(m, 0, sizeof *m);
        m->seed = i * UINT64_C(0x9e3779b97f4a7c15) + 1;
        if (part) fprintf(stderr, "seed %u\n", i);
        model_begin(m);
        for (uint32_t more = 5 + pick(m, 120); more; more--) model_step(m);
        if (model_rotate(m, pool, reserve)) carried++;
        else blocked++;
        model_end(m);
    }
    free(m);
    printf("rotate_model: %u images rotated, %u blocked by an unresolved text\n", carried, blocked);
    if (!part) REQUIRE(carried > CASES / 4 && blocked > 0);
}

int main(void)
{
    static const struct { const char *name; void (*run)(void); } all[] = {
        {"lost", t_lost}, {"lost_steps", t_lost_steps}, {"lost_unreadable", t_lost_unreadable},
        {"lost_refused", t_lost_refused}, {"lost_name", t_lost_name}, {"lost_given_up", t_lost_given_up},
        {"lost_again", t_lost_again}, {"full_prepared", t_full_prepared}, {"full_conflict", t_full_conflict},
        {"full_terminal", t_full_terminal}, {"full_not_raised", t_full_not_raised},
        {"rotate", t_rotate}, {"rotate_deferred", t_rotate_deferred}, {"rotate_miss", t_rotate_miss},
        {"rotate_steps", t_rotate_steps}, {"rotate_lost", t_rotate_lost}, {"rotate_blocked", t_rotate_blocked},
        {"rotate_unresolved", t_rotate_unresolved}, {"rotate_then_save", t_rotate_then_save},
        {"rotate_chmod", t_rotate_chmod}, {"rotate_proof", t_rotate_proof}, {"rotate_stays_by_value", t_rotate_stays_by_value},
        {"rotate_closed", t_rotate_closed}, {"rotate_quit", t_rotate_quit},
        {"rotate_rests", t_rotate_rests}, {"rotate_held", t_rotate_held}, {"rotate_empty", t_rotate_empty}, {"rotate_durable", t_rotate_durable}, {"self_contained", t_self_contained}, {"rotate_model", t_rotate_model},
    };
    const char *only = getenv("ONLY");
    pool = fixture_pool();
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    unsigned ran = 0;
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) {
        if (only && strcmp(only, all[i].name)) continue;
        ran++;
        all[i].run();
        REQUIRE(fail_step < 0 && refuse_jobs == 0 && fail_reserve < 0);
    }
    work_pool_shutdown(pool);
    free(pool);
    piece_reserve_destroy(reserve);
    REQUIRE(ran > 0); /* ONLY names a case */
    printf("journal_rotate_test: ok, %llu bytes written\n", (unsigned long long)written);
    return 0;
}
