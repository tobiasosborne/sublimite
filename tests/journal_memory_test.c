/* L2 journal, the image in memory (v2-a9c, A40): the disk refuses the image at
 * any point of a session and the session goes on. Real files, the real writer;
 * what the named image and the one in memory hold is judged by a restart, and
 * the expected text of every case is a literal in the case. */
#include "journal_recover_fixture.h"

#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>

static work_pool *pool;
static piece_reserve *reserve;

/* ---- injection: files with a name are on the disk, the one without is not ---- */
static bool disk_full;
static size_t disk_room;            /* bytes a full disk still takes */
static int fail_memory = -1;        /* the n-th write to memory fails */
static bool refuse_memory;          /* no memory file */
static int fail_reserve = -1, refuse_jobs;
static uint64_t flip_at = UINT64_MAX; /* a read shows another byte here */
static uint64_t broken_from = UINT64_MAX; /* the disk does not read from here on */
static bool rename_unseen, dir_fails;
static _Atomic bool barrier_waits, barrier_fails;
static int memory_fd = -1;          /* the newest memory file, for reading */
static unsigned disk_steps;         /* writes, syncs and renames that a switch makes on the disk */
static uint64_t written;

static bool on_disk(const os_file *f)
{
    struct stat st;
    REQUIRE(fstat(f->fd, &st) == 0);
    return st.st_nlink != 0;
}
static void count_bytes(size_t n)
{
    REQUIRE(__atomic_add_fetch(&written, n, __ATOMIC_RELAXED) < (uint64_t)256 << 20); /* (G) A36: this suite's cap */
}

os_err __real_os_file_memory(os_file *out);
os_err __wrap_os_file_memory(os_file *out);
os_err __wrap_os_file_memory(os_file *out)
{
    if (refuse_memory) return OS_E_NOMEM;
    os_err e = __real_os_file_memory(out);
    REQUIRE(e == OS_OK);
    if (memory_fd >= 0) close(memory_fd);
    memory_fd = fcntl(out->fd, F_DUPFD_CLOEXEC, 0);
    REQUIRE(memory_fd >= 0);
    return e;
}
os_err __real_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    count_bytes(n);
    if (on_disk(f)) {
        disk_steps++;
        if (disk_full) return OS_E_NOSPC;
    } else if (fail_memory >= 0 && fail_memory-- == 0) {
        return OS_E_NOSPC; /* what strict overcommit answers */
    }
    return __real_os_file_pwrite(f, b, n, at, did);
}
os_err __real_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *b, size_t n, uint64_t at, size_t *did)
{
    count_bytes(n);
    if (!disk_full || !on_disk(f)) return __real_os_file_pwrite_once(f, b, n, at, did);
    if (!disk_room) return OS_E_NOSPC;
    if (n > disk_room) n = disk_room;
    disk_room -= n;
    return __real_os_file_pwrite_once(f, b, n, at, did);
}
os_err __real_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *did);
os_err __wrap_os_file_pread(const os_file *f, void *b, size_t n, uint64_t at, size_t *did)
{
    if (at >= broken_from && on_disk(f)) return OS_E_IO;
    if (broken_from - at < n && on_disk(f)) n = (size_t)(broken_from - at);
    os_err e = __real_os_file_pread(f, b, n, at, did);
    if (e == OS_OK && flip_at >= at && flip_at < at + *did) ((uint8_t *)b)[flip_at - at] ^= 1;
    return e;
}
os_err __real_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f)
{
    if (on_disk(f)) disk_steps++;
    return __real_os_file_sync(f);
}
os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    while (atomic_load(&barrier_waits)) os_sleep_ns(20000);
    return atomic_exchange(&barrier_fails, false) ? OS_E_IO : __real_os_file_sync_data(f);
}
os_err __real_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d)
{
    disk_steps++;
    return dir_fails ? OS_E_IO : __real_os_dir_sync(d);
}
os_err __real_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m);
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m)
{
    disk_steps++;
    os_err e = __real_os_rename_at(a, from, b, to, m);
    return rename_unseen ? OS_E_IO : e;
}
os_err __real_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st);
os_err __wrap_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st);
os_err __wrap_os_stat_at(const os_dir *d, const char *name, unsigned flags, os_stat *st)
{
    return rename_unseen ? OS_E_IO : __real_os_stat_at(d, name, flags, st);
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

/* A start on a copy of these bytes. */
static void judge_bytes(const place *p, const uint8_t *bytes, size_t n, void (*look)(session *s))
{
    char copy[256];
    REQUIRE(snprintf(copy, sizeof copy, "%s/judged", p->dir) < (int)sizeof copy);
    put_file(copy, bytes, n);
    bool full = disk_full;
    disk_full = false;
    session t;
    session_start(&t, pool, reserve, copy, 0);
    REQUIRE(t.result.status == JOURNAL_OK);
    look(&t);
    session_close(&t);
    disk_full = full;
}
static void judge_named(const place *p, void (*look)(session *s))
{
    size_t n;
    uint8_t *bytes = get_file(p->path, &n);
    judge_bytes(p, bytes, n, look);
    free(bytes);
}
static void judge_memory(const place *p, void (*look)(session *s))
{
    struct stat st;
    REQUIRE(memory_fd >= 0 && fstat(memory_fd, &st) == 0);
    uint8_t *bytes = malloc((size_t)st.st_size);
    REQUIRE(bytes != NULL && pread(memory_fd, bytes, (size_t)st.st_size, 0) == st.st_size);
    judge_bytes(p, bytes, (size_t)st.st_size, look);
    free(bytes);
}

/* Calls again until the move has an end, as the session does. */
static journal_err move_in(session *s)
{
    for (unsigned turns = 0;; turns++) {
        REQUIRE(turns < 100000);
        journal_err e = journal_to_memory(s->r.j);
        if (e != JOURNAL_WAIT) return e;
        session_turn(s);
        if (!journal_runnable(s->r.j)) os_sleep_ns(20000);
    }
}
/* The repair on the disk, to its first failure. */
static journal_err mend(session *s)
{
    for (unsigned turns = 0;; turns++) {
        REQUIRE(turns < 100000);
        journal_err e = journal_reconcile(s->r.j);
        if (e != JOURNAL_WAIT) return e;
        session_turn(s);
        if (!journal_runnable(s->r.j)) os_sleep_ns(20000);
    }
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

/* The named image as it was when the disk refused it. */
static uint8_t *left;
static size_t left_n;
static void keep_named(const place *p)
{
    free(left);
    left = get_file(p->path, &left_n);
}
static void named_untouched(const place *p)
{
    size_t n;
    uint8_t *now = get_file(p->path, &n);
    REQUIRE(n == left_n && !memcmp(now, left, n));
    free(now);
    char name[256];
    REQUIRE(snprintf(name, sizeof name, "%s.new", p->path) < (int)sizeof name);
    REQUIRE(access(name, F_OK) != 0);
}

/* ---- a full disk at every record of a session ---- */

enum { ROOMS = 3 };
static const size_t rooms[ROOMS] = {0, 1, 40}; /* nothing, one byte, all but the last byte of a key's 41 (P) */

static session *live;
static place *live_place;
static unsigned moves;

/* What the session does about a record that is held. */
static void held(rig *r)
{
    REQUIRE(r == &live->r && disk_full && journal_state(r->j) == JOURNAL_GAP);
    REQUIRE(!journal_in_memory(r->j));
    REQUIRE(journal_reconcile(r->j) == JOURNAL_WAIT && journal_state(r->j) == JOURNAL_GAP);
    keep_named(live_place);
    disk_steps = 0;
    REQUIRE(move_in(live) == JOURNAL_OK);
    REQUIRE(journal_in_memory(r->j) && journal_state(r->j) == JOURNAL_HEALTHY && disk_steps == 0);
    moves++;
}

static journal_result barrier(session *s, journal_cutoff *payer, journal_position at)
{
    journal_request *q = NULL;
    REQUIRE(journal_sync(s->r.j, payer, at, &q) == JOURNAL_OK);
    for (;;) {
        journal_result got = journal_request_result(q);
        if (got.status != JOURNAL_WAIT) {
            journal_request_release(q);
            return got;
        }
        if (journal_state(s->r.j) == JOURNAL_GAP) held(&s->r);
        session_turn(s);
        if (!journal_runnable(s->r.j)) os_sleep_ns(20000);
    }
}

static uint64_t a_id, b_id;
static void look_named(session *t)
{
    REQUIRE(says(t, a_id, "abc") && says(t, b_id, "peer"));
}
static void look_memory(session *t)
{
    REQUIRE(says(t, a_id, "XYabc") && says(t, b_id, "typed on, peer!"));
    REQUIRE(session_buffer(t, a_id)->pending == NULL);
    const journal_frame *f = session_control(t, a_id, JOURNAL_REC_SAVE);
    journal_save save;
    REQUIRE(f != NULL && journal_save_decode(f, &save) == JOURNAL_CODEC_OK && save.phase == JOURNAL_SAVE_FINISHED);
}

enum { STAGES = 7 };
/* The disk is full from the stage-th point on. */
static void one_stage(int stage, size_t room)
{
    session s;
    place p = place_new();
    char target[256];
    saving v;
    journal_command *group = NULL;
#define AT(n) do { if (stage == (n)) { disk_full = true; disk_room = room; } } while (0)
    session_start(&s, pool, reserve, p.path, 0);
    rig *r = &s.r;
    live = &s;
    live_place = &p;
    moves = 0;
    submit_held = held;
    a_id = rig_owner(r);
    b_id = rig_owner(r);
    submit_insert(r, a_id, 0, "abc");
    submit_insert(r, b_id, 0, "peer");
    journal_request *old = key(r, b_id, 4, '.');
    submit_delete(r, b_id, 4, 1);
    REQUIRE(snprintf(target, sizeof target, "%s/text", p.dir) < (int)sizeof target);
    saving_begin(r, &v, a_id, 0, target, "abc", 3, 7);
    REQUIRE(group_begin(r, a_id, 2, &group) == JOURNAL_OK && member_insert(group, 0, 'X') == JOURNAL_OK);
    AT(0);
    journal_request *torn = NULL;
    if (stage == 0) { /* a key of the other buffer, before PREPARED */
        torn = key(r, b_id, 4, '!');
        REQUIRE(journal_request_result(torn).status == JOURNAL_WAIT);
        held(r);
    }
    AT(1);
    journal_result prepared = saving_prepared(r, &v);
    AT(2);
    REQUIRE(barrier(&s, v.cutoff, prepared.position).publication == JOURNAL_DURABLE);
    REQUIRE(rename(v.temp, v.path) == 0);
    AT(3);
    (void)saving_declared(r, &v);
    AT(4);
    journal_result finished = saving_finished(r, &v);
    AT(5);
    REQUIRE(barrier(&s, v.cutoff, finished.position).publication == JOURNAL_DURABLE);
    journal_cutoff_release(v.cutoff);
    AT(6);
    if (stage) {
        torn = key(r, b_id, 4, '!');
        if (stage == 6) {
            REQUIRE(journal_request_result(torn).status == JOURNAL_WAIT);
            held(r);
        }
    }
    journal_result got = journal_request_result(torn);
    REQUIRE(got.status == JOURNAL_OK && moves == 1);
    /* The rest of the group, and typing after it. */
    REQUIRE(member_insert(group, 1, 'Y') == JOURNAL_OK);
    journal_request_release(journal_command_final(group));
    submit_insert(r, b_id, 0, "typed on, ");
    got = journal_request_result(old); /* a request from before counts in this image too */
    REQUIRE(got.publication == JOURNAL_DURABLE && barrier(&s, NULL, got.position).status == JOURNAL_OK);
    REQUIRE(journal_to_memory(r->j) == JOURNAL_OK && journal_reconcile(r->j) == JOURNAL_OK);
    named_untouched(&p);
    judge_named(&p, look_named);
    judge_memory(&p, look_memory);
    disk_full = false;
    submit_held = NULL;
    journal_request_release(old);
    journal_request_release(torn);
    session_close(&s);
    named_untouched(&p);
    place_remove(&p);
#undef AT
}
static void t_stages(void)
{
    for (int stage = 0; stage < STAGES; stage++)
        for (size_t i = 0; i < ROOMS; i++) one_stage(stage, rooms[i]);
}

/* ---- the smaller cases share one session with a torn key ---- */

typedef struct torn { session s; place p; uint64_t a; journal_request *held; } torn;

static void torn_begin(torn *l)
{
    l->p = place_new();
    session_start(&l->s, pool, reserve, l->p.path, 0);
    l->a = rig_owner(&l->s.r);
    submit_insert(&l->s.r, l->a, 0, "abc");
    disk_full = true;
    disk_room = 7;
    l->held = key(&l->s.r, l->a, 3, 'd');
    REQUIRE(journal_reconcile(l->s.r.j) == JOURNAL_WAIT && journal_state(l->s.r.j) == JOURNAL_GAP);
    keep_named(&l->p);
    a_id = l->a;
}
static void look_abc(session *t) { REQUIRE(says(t, a_id, "abc")); }
static void look_abcd(session *t) { REQUIRE(says(t, a_id, "xabcd")); }
static void look_undone(session *t) { REQUIRE(says(t, a_id, "abcd")); }
static void torn_end(torn *l)
{
    REQUIRE(move_in(&l->s) == JOURNAL_OK);
    REQUIRE(journal_request_result(l->held).publication == JOURNAL_DURABLE); /* once, and without a barrier */
    REQUIRE(try_key(&l->s, l->a) == JOURNAL_OK);
    judge_named(&l->p, look_abc);
    judge_memory(&l->p, look_abcd);
    disk_full = false;
    journal_request_release(l->held);
    session_close(&l->s);
    named_untouched(&l->p);
    place_remove(&l->p);
}

/* No memory, no worker, an image that does not read back: the journal is as it
 * was, says so once, and the next attempt succeeds. */
static void t_refused(void)
{
    torn l;
    torn_begin(&l);
    fail_reserve = 0;
    REQUIRE(journal_to_memory(l.s.r.j) == JOURNAL_NOMEM && journal_state(l.s.r.j) == JOURNAL_GAP);
    refuse_memory = true;
    REQUIRE(move_in(&l.s) == JOURNAL_NOMEM);
    refuse_memory = false;
    REQUIRE(journal_state(l.s.r.j) == JOURNAL_GAP && !journal_in_memory(l.s.r.j));
    unsigned failed = 0;
    for (int n = 0;; n++) {
        fail_memory = n;
        journal_err e = move_in(&l.s);
        if (fail_memory >= 0) { /* past the last write */
            REQUIRE(e == JOURNAL_OK);
            fail_memory = -1;
            break;
        }
        REQUIRE(e == JOURNAL_NOMEM && journal_state(l.s.r.j) == JOURNAL_GAP);
        REQUIRE(journal_request_result(l.held).status == JOURNAL_WAIT && try_key(&l.s, l.a) == JOURNAL_WAIT);
        failed++;
    }
    REQUIRE(failed >= 3); /* the records, the held frame, the seal */
    torn_end(&l);

    torn_begin(&l);
    flip_at = 60;
    REQUIRE(move_in(&l.s) == JOURNAL_IO && journal_state(l.s.r.j) == JOURNAL_GAP);
    flip_at = UINT64_MAX;
    refuse_jobs = 1;
    REQUIRE(journal_to_memory(l.s.r.j) == JOURNAL_WAIT && refuse_jobs == 0);
    /* reconcile reports a failed move as well, and then has the gap again. */
    refuse_memory = true;
    REQUIRE(journal_to_memory(l.s.r.j) == JOURNAL_WAIT && mend(&l.s) == JOURNAL_NOMEM);
    refuse_memory = false;
    disk_full = false; /* there is room again, and nothing has moved */
    REQUIRE(journal_reconcile(l.s.r.j) == JOURNAL_OK && journal_request_result(l.held).status == JOURNAL_OK);
    REQUIRE(!journal_in_memory(l.s.r.j));
    journal_request_release(l.held);
    session_close(&l.s);
    place_remove(&l.p);
}

/* A worker that still syncs the named image is waited for. */
static void t_barrier_running(void)
{
    session s;
    place p = place_new();
    session_start(&s, pool, reserve, p.path, 0);
    a_id = rig_owner(&s.r);
    submit_insert(&s.r, a_id, 0, "abc");
    journal_request *k = key(&s.r, a_id, 3, 'd'), *y = NULL;
    atomic_store(&barrier_waits, true);
    REQUIRE(journal_sync(s.r.j, NULL, journal_request_result(k).position, &y) == JOURNAL_OK);
    session_turn(&s);
    for (int i = 0; i < 3; i++) REQUIRE(journal_to_memory(s.r.j) == JOURNAL_WAIT);
    REQUIRE(journal_state(s.r.j) == JOURNAL_HEALTHY);
    atomic_store(&barrier_waits, false);
    REQUIRE(move_in(&s) == JOURNAL_OK && journal_request_result(y).publication == JOURNAL_DURABLE);
    journal_request_release(k);
    journal_request_release(y);
    session_close(&s);
    place_remove(&p);
}

/* After a lost writeback, wherever the repair on the disk got stuck. */
static void lose_writeback(session *s, uint64_t owner)
{
    journal_request *k = key(&s->r, owner, 0, 'x'), *y = NULL;
    atomic_store(&barrier_fails, true);
    REQUIRE(journal_sync(s->r.j, NULL, journal_request_result(k).position, &y) == JOURNAL_OK);
    REQUIRE(session_finish(s, y).status == JOURNAL_IO && journal_state(s->r.j) == JOURNAL_WRITEBACK_LOST);
    journal_request_release(k);
}
static void t_lost(void)
{
    enum { NO_ROOM, NAME_UNSEEN, DIR_UNSYNCED, STUCK };
    for (int how = 0; how < STUCK; how++) {
        session s;
        place p = place_new();
        session_start(&s, pool, reserve, p.path, 0);
        a_id = rig_owner(&s.r);
        submit_insert(&s.r, a_id, 0, "abcd");
        lose_writeback(&s, a_id);
        disk_full = how == NO_ROOM;
        rename_unseen = how == NAME_UNSEEN;
        dir_fails = how == DIR_UNSYNCED;
        journal_condition stuck = how == NO_ROOM ? JOURNAL_WRITEBACK_LOST
                                : how == NAME_UNSEEN ? JOURNAL_WRITEBACK_LOST : JOURNAL_PARENT_PENDING;
        for (int i = 0; i < 2; i++) REQUIRE(mend(&s) == JOURNAL_IO && journal_state(s.r.j) == stuck);
        /* A move that fails leaves the repair on the disk where it was owed. */
        refuse_memory = true;
        REQUIRE(move_in(&s) == JOURNAL_NOMEM && journal_state(s.r.j) == stuck);
        REQUIRE(try_key(&s, a_id) != JOURNAL_OK && mend(&s) == JOURNAL_IO);
        refuse_memory = false;
        keep_named(&p);
        (void)journal_reconcile(s.r.j); /* one more attempt on the disk is under way: its failure is not this move's */
        REQUIRE(move_in(&s) == JOURNAL_OK && journal_state(s.r.j) == JOURNAL_HEALTHY);
        rename_unseen = dir_fails = disk_full = false;
        judge_named(&p, look_abcd);
        judge_memory(&p, look_abcd);
        submit_delete(&s.r, a_id, 0, 1);
        judge_memory(&p, look_undone);
        /* A barrier that fails now is repaired in memory: the name stays. */
        disk_steps = 0;
        lose_writeback(&s, a_id);
        REQUIRE(mend(&s) == JOURNAL_OK && journal_in_memory(s.r.j) && disk_steps == 0);
        judge_memory(&p, look_abcd);
        named_untouched(&p);
        session_close(&s);
        place_remove(&p);
    }
}

/* A move that failed while the directory was owed leaves nothing behind once
 * the directory is synced: the next loss is a loss again. */
static void t_owed_then_paid(void)
{
    session s;
    place p = place_new();
    session_start(&s, pool, reserve, p.path, 0);
    a_id = rig_owner(&s.r);
    submit_insert(&s.r, a_id, 0, "abc");
    lose_writeback(&s, a_id);
    dir_fails = refuse_memory = true;
    REQUIRE(mend(&s) == JOURNAL_IO && move_in(&s) == JOURNAL_NOMEM);
    dir_fails = refuse_memory = false;
    REQUIRE(mend(&s) == JOURNAL_OK);
    REQUIRE(journal_state(s.r.j) == JOURNAL_HEALTHY && !journal_in_memory(s.r.j));
    journal_request *k = key(&s.r, a_id, 0, 'k');
    lose_writeback(&s, a_id);
    disk_full = true;
    REQUIRE(mend(&s) == JOURNAL_IO);
    for (int i = 0; i < 10; i++) {
        session_turn(&s);
        os_sleep_ns(20000);
    }
    REQUIRE(!journal_runnable(s.r.j) && journal_state(s.r.j) == JOURNAL_WRITEBACK_LOST);
    REQUIRE(journal_request_result(k).publication == JOURNAL_VISIBLE);
    journal_request_release(k);
    disk_full = false;
    REQUIRE(mend(&s) == JOURNAL_OK);
    session_close(&s);
    place_remove(&p);
}

/* The limit is about the disk. In memory nothing would ever make the image
 * small again, so it gives way also with nothing open. */
static void t_limit(void)
{
    enum { FULL = 16384 }; /* (G) a few pages */
    session s;
    place p = place_new();
    session_start(&s, pool, reserve, p.path, FULL);
    a_id = rig_owner(&s.r);
    while (try_key(&s, a_id) == JOURNAL_OK) continue;
    REQUIRE(journal_reconcile(s.r.j) == JOURNAL_OK && try_key(&s, a_id) == JOURNAL_LIMIT);
    REQUIRE(move_in(&s) == JOURNAL_OK);
    unsigned raised = 0, typed = 0;
    for (; typed < 1000; typed++) {
        journal_err e = try_key(&s, a_id);
        if (e == JOURNAL_OK) continue;
        REQUIRE(e == JOURNAL_LIMIT && journal_reconcile(s.r.j) == JOURNAL_OK && try_key(&s, a_id) == JOURNAL_OK);
        raised++;
    }
    REQUIRE(raised > 0);
    session_close(&s);
    place_remove(&p);
}

/* A text on its way to a checkpoint goes on where it was. */
static uint8_t large[3 * JOURNAL_LITERAL_LIMIT];
static void look_large(session *t) { REQUIRE(text_is(t, a_id, large, sizeof large)); }
static void t_checkpoint(void)
{
    memset(large, 'L', sizeof large);
    for (int slices = 0; slices < 3; slices++) {
        session s;
        place p = place_new();
        session_start(&s, pool, reserve, p.path, 0);
        a_id = rig_owner(&s.r);
        submit_insert(&s.r, a_id, 0, "abc");
        piece_tree *t = NULL;
        piece_snapshot *snap = NULL;
        journal_request *q = NULL;
        REQUIRE(piece_open_copy(reserve, large, sizeof large, &t) == PIECE_OK);
        REQUIRE(piece_snapshot_take(t, &snap) == PIECE_OK);
        disk_full = true;
        /* The descriptor and that many slices fit, the next one tears. */
        disk_room = 200 + (size_t)slices * (JOURNAL_LITERAL_LIMIT + 40);
        REQUIRE(journal_checkpoint_request(s.r.j, a_id, snap, (journal_checkpoint_goal){.current_id = 9}, NULL, NULL,
                                           NULL, &q) == JOURNAL_OK);
        while (journal_state(s.r.j) == JOURNAL_HEALTHY) {
            session_turn(&s);
            REQUIRE(journal_request_result(q).status == JOURNAL_WAIT);
        }
        REQUIRE(move_in(&s) == JOURNAL_OK && session_finish(&s, q).status == JOURNAL_OK);
        judge_named(&p, look_abc);
        judge_memory(&p, look_large);
        disk_full = false;
        piece_snapshot_release(snap);
        piece_close(t);
        session_close(&s);
        place_remove(&p);
    }
}

/* ---- a start on an image that cannot be used ---- */

static void start_in_memory(session *s, const place *p)
{
    *s = (session){.r = {.pool = pool, .fd = -1}, .reserve = reserve};
    disk_steps = 0;
    REQUIRE(journal_recover_to_memory(&s->r.j, p->path, pool, reserve, &s->recovery) == JOURNAL_OK);
    session_take(s, p->path);
    REQUIRE(disk_steps == 0);
}
static void start_refused(const place *p)
{
    session s;
    session_start(&s, pool, reserve, p->path, 0);
    REQUIRE(s.result.status == JOURNAL_IO && s.buffers == 0);
    session_close(&s);
}
static void look_nothing(session *t) { REQUIRE(t->buffers == 0); }

/* An image with the text "abc", an open save of it, and "d" typed after. */
static void leave_image(place *p, saving *v)
{
    char target[256];
    session s;
    *p = place_new();
    session_start(&s, pool, reserve, p->path, 0);
    a_id = rig_owner(&s.r);
    submit_insert(&s.r, a_id, 0, "abc");
    REQUIRE(snprintf(target, sizeof target, "%s/text", p->dir) < (int)sizeof target);
    saving_begin(&s.r, v, a_id, 0, target, "abc", 3, 7);
    (void)saving_prepared(&s.r, v);
    submit_insert(&s.r, a_id, 3, "d");
    journal_cutoff_release(v->cutoff);
    session_close(&s);
    keep_named(p);
}
/* The session goes on with key x: the text is "xabcd", and the save ends. */
static void go_on(session *s, saving *v)
{
    rig *r = &s->r;
    REQUIRE(journal_in_memory(r->j) && journal_state(r->j) == JOURNAL_HEALTHY);
    found_buffer *b = session_buffer(s, a_id);
    REQUIRE(says(s, a_id, "abcd") && b->pending != NULL);
    REQUIRE(rename(v->temp, v->path) == 0);
    (void)saving_declared(r, v);
    journal_result at = saving_finished(r, v);
    REQUIRE(barrier(s, b->pending, at.position).publication == JOURNAL_DURABLE);
    REQUIRE(try_key(s, a_id) == JOURNAL_OK);
}
static void look_saved(session *t)
{
    REQUIRE(says(t, a_id, "xabcd") && session_buffer(t, a_id)->pending == NULL);
}

/* The image is whole, its last record is torn, or it is write-protected: all
 * of it goes on. */
static void t_start(void)
{
    for (int tail = 0; tail < 3; tail++) {
        session s;
        place p;
        saving v;
        leave_image(&p, &v);
        REQUIRE(geteuid() != 0);
        if (tail == 2) REQUIRE(chmod(p.path, 0400) == 0); /* whole, and only to be read */
        if (tail == 1) {
            left_n -= 3;
            put_file(p.path, left, left_n);
        }
        dir_fails = tail != 2;
        start_refused(&p);
        dir_fails = false;
        disk_full = true;
        start_in_memory(&s, &p);
        REQUIRE(s.result.status == JOURNAL_OK && s.damages == 0);
        if (tail == 1) { /* 'd' was the torn record */
            REQUIRE(says(&s, a_id, "abc") && session_buffer(&s, a_id)->pending != NULL);
            submit_insert(&s.r, a_id, 3, "d");
            judge_memory(&p, look_undone);
        } else {
            go_on(&s, &v);
            judge_memory(&p, look_saved);
        }
        disk_full = false;
        named_untouched(&p);
        session_close(&s);
        named_untouched(&p);
        judge_named(&p, tail == 1 ? look_abc : look_undone); /* the next start may have the disk again */
        place_remove(&p);
    }
}

/* Damaged in the middle, or unreadable from some byte on: what is whole in
 * front goes on, and the user hears of the image, which stays. */
static void t_start_damaged(void)
{
    enum { FLIPPED, BROKEN_LATE, BROKEN_BETWEEN, BROKEN_AT_ONCE, NOT_OURS, HOWS };
    for (int how = 0; how < HOWS; how++) {
        session s;
        place p;
        saving v;
        leave_image(&p, &v);
        size_t cut = left_n - 60; /* in front of the last record, inside the one before (P: a record is at least 41 bytes) */
        if (how == BROKEN_BETWEEN) cut = left_n - 41; /* (P) in front of the last key: nothing looks torn */
        if (how == FLIPPED) {
            left[cut] ^= 1;
            put_file(p.path, left, left_n);
        }
        char copy[256]; /* one more, set aside by an earlier start: its report must not take the journal's name */
        REQUIRE(snprintf(copy, sizeof copy, "%s.unreported-1", p.path) < (int)sizeof copy);
        put_file(copy, "old", 3);
        if (how == BROKEN_LATE || how == BROKEN_BETWEEN) broken_from = cut;
        if (how == BROKEN_AT_ONCE) broken_from = 0;
        REQUIRE(geteuid() != 0); /* or the mode would refuse nothing */
        if (how == NOT_OURS) REQUIRE(chmod(p.path, 0) == 0);
        if (how == FLIPPED) disk_full = true;
        start_refused(&p);
        start_in_memory(&s, &p);
        broken_from = UINT64_MAX;
        REQUIRE(chmod(p.path, 0600) == 0);
        REQUIRE(s.result.status == JOURNAL_DAMAGED && s.damages == 1 && !strcmp(s.name, p.path));
        REQUIRE(journal_in_memory(s.r.j) && journal_state(s.r.j) == JOURNAL_HEALTHY);
        if (how != BROKEN_AT_ONCE && how != NOT_OURS) {
            REQUIRE(says(&s, a_id, "abc") && s.image_size == (how == FLIPPED ? left_n : cut));
            REQUIRE(!memcmp(s.image, left, s.image_size));
            judge_memory(&p, look_abc);
        } else {
            REQUIRE(s.buffers == 0 && s.image_size == 0);
            judge_memory(&p, look_nothing);
        }
        uint64_t fresh = rig_owner(&s.r);
        submit_insert(&s.r, fresh, 0, "new");
        disk_full = false;
        session_close(&s); /* releases the report: no name changes */
        named_untouched(&p);
        REQUIRE(access(copy, F_OK) == 0);
        place_remove(&p);
    }
}

/* No image yet, and no room or no directory for one. */
static void t_start_absent(void)
{
    for (int no_dir = 0; no_dir < 2; no_dir++) {
        session s;
        place p = place_new(), at = p;
        if (no_dir) REQUIRE(snprintf(at.path, sizeof at.path, "%s/none/journal", p.dir) < (int)sizeof at.path);
        disk_full = true;
        start_refused(&at);
        start_in_memory(&s, &at);
        REQUIRE(s.result.status == JOURNAL_OK && s.buffers == 0 && s.damages == 0);
        a_id = rig_owner(&s.r);
        submit_insert(&s.r, a_id, 0, "abc");
        judge_memory(&p, look_abc);
        disk_full = false;
        session_close(&s);
        REQUIRE(access(at.path, F_OK) != 0);
        place_remove(&p);
    }
}

/* A copy that a start before set aside is for the next start on the disk. */
static void t_start_copies(void)
{
    session s;
    place p;
    saving v;
    char copy[256], done[256];
    leave_image(&p, &v);
    REQUIRE(snprintf(copy, sizeof copy, "%s.unreported-1", p.path) < (int)sizeof copy);
    REQUIRE(snprintf(done, sizeof done, "%s.damaged-1", p.path) < (int)sizeof done);
    put_file(copy, "old", 3);
    start_in_memory(&s, &p);
    REQUIRE(s.result.status == JOURNAL_OK && s.damages == 0);
    session_close(&s);
    REQUIRE(access(copy, F_OK) == 0 && access(done, F_OK) != 0);
    session_start(&s, pool, reserve, p.path, 0);
    REQUIRE(s.result.status == JOURNAL_DAMAGED && s.damages == 1 && !strcmp(s.name, done));
    session_close(&s);
    place_remove(&p);
}

/* Without memory there is no session, and nothing has changed. */
static void t_start_refused(void)
{
    session s;
    place p;
    saving v;
    leave_image(&p, &v);
    refuse_memory = true;
    start_in_memory(&s, &p);
    REQUIRE(s.result.status == JOURNAL_NOMEM && s.buffers == 0);
    session_close(&s);
    refuse_memory = false;
    unsigned failed = 0;
    for (fail_memory = 0;; fail_memory = (int)++failed) {
        start_in_memory(&s, &p);
        bool reached = fail_memory < 0;
        REQUIRE(s.result.status == (reached ? JOURNAL_NOMEM : JOURNAL_OK));
        session_close(&s);
        if (!reached) break;
    }
    fail_memory = -1;
    REQUIRE(failed >= 1);
    named_untouched(&p);
    place_remove(&p);
}

/* ---- two processes: the lock beside the image, and a kill ---- */

static void in_child(const place *p, int ready, bool small)
{
    work_pool *own = fixture_pool();
    piece_reserve *r = NULL;
    session s;
    os_dir dir;
    os_file lock;
    REQUIRE(piece_reserve_create(&r) == PIECE_OK);
    REQUIRE(os_dir_open(&dir, p->dir) == OS_OK);
    REQUIRE(os_file_open_at(&lock, &dir, "lock", OS_OPEN_RDWR | OS_OPEN_CREATE) == OS_OK);
    REQUIRE(os_file_try_lock(&lock, OS_LOCK_EXCLUSIVE) == OS_OK);
    session_start(&s, own, r, p->path, 0);
    uint64_t a = rig_owner(&s.r);
    submit_insert(&s.r, a, 0, "abc");
    disk_full = true;
    disk_room = 7;
    journal_request *q = key(&s.r, a, 3, 'd');
    if (small) {
        /* Nothing more can be reserved: a refusal, and typing waits as before. */
        struct rlimit none = {0, 0};
        REQUIRE(setrlimit(RLIMIT_AS, &none) == 0);
        REQUIRE(journal_to_memory(s.r.j) == JOURNAL_NOMEM && journal_state(s.r.j) == JOURNAL_GAP);
        _exit(0);
    }
    REQUIRE(move_in(&s) == JOURNAL_OK);
    submit_insert(&s.r, a, 0, "in memory ");
    disk_full = false;
    REQUIRE(journal_request_result(q).status == JOURNAL_OK);
    REQUIRE(write(ready, &a, sizeof a) == sizeof a);
    for (;;) pause();
}
static pid_t child(const place *p, int out[2], bool small)
{
    REQUIRE(pipe(out) == 0);
    fflush(NULL);
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (!pid) {
        close(out[0]);
        in_child(p, out[1], small);
    }
    close(out[1]);
    return pid;
}
static void t_two_processes(void)
{
    place p = place_new();
    int from[2], status = 0;
    pid_t pid = child(&p, from, false);
    pool = fixture_pool(); /* only now: a process with threads cannot fork under TSan */
    REQUIRE(read(from[0], &a_id, sizeof a_id) == sizeof a_id); /* it is in memory now */
    os_dir dir;
    os_file lock;
    REQUIRE(os_dir_open(&dir, p.dir) == OS_OK);
    REQUIRE(os_file_open_at(&lock, &dir, "lock", OS_OPEN_RDWR | OS_OPEN_CREATE) == OS_OK);
    REQUIRE(os_file_try_lock(&lock, OS_LOCK_EXCLUSIVE) == OS_E_BUSY);
    REQUIRE(kill(pid, SIGKILL) == 0 && waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));
    REQUIRE(os_file_try_lock(&lock, OS_LOCK_EXCLUSIVE) == OS_OK);
    judge_named(&p, look_abc);
    os_file_close(&lock);
    os_dir_close(&dir);
    close(from[0]);
    place_remove(&p);
}

static void t_small_memory(void)
{
    place p = place_new();
    int from[2], status = 0;
    pid_t pid = child(&p, from, true);
    REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(from[0]);
    place_remove(&p);
}

int main(void)
{
    static const struct { const char *name; void (*run)(void); } all[] = {
        {"small_memory", t_small_memory}, {"two_processes", t_two_processes}, {"stages", t_stages}, {"refused", t_refused}, {"barrier_running", t_barrier_running}, {"lost", t_lost},
        {"owed_then_paid", t_owed_then_paid}, {"limit", t_limit}, {"checkpoint", t_checkpoint},
        {"start", t_start}, {"start_damaged", t_start_damaged}, {"start_absent", t_start_absent},
        {"start_copies", t_start_copies}, {"start_refused", t_start_refused},
    };
    const char *only = getenv("ONLY");
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) {
        if (only && strcmp(only, all[i].name)) continue;
        if (!pool && all[i].run != t_small_memory && all[i].run != t_two_processes) pool = fixture_pool();
        all[i].run();
        REQUIRE(!disk_full && fail_reserve < 0 && fail_memory < 0 && !refuse_jobs && !refuse_memory &&
                broken_from == UINT64_MAX);
        printf("  %s\n", all[i].name);
        fflush(stdout);
    }
    if (pool) work_pool_shutdown(pool);
    free(pool);
    free(left);
    if (memory_fd >= 0) close(memory_fd);
    piece_reserve_destroy(reserve);
    printf("journal_memory_test: ok, %llu bytes written\n", (unsigned long long)written);
    return 0;
}
