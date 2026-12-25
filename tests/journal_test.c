/* L2 journal writer (v2-0fv.28, bead L2-2b-1): the UI append, slots and
 * producers, fair service, the command group, capture, barriers and the
 * failed append. Write, sync, stat, fault-poll and submission failures are
 * injected at the module seams with -Wl,--wrap (Makefile
 * LDFLAGS_journal_test). Images are judged by journal_plan_read alone. */
#include "journal_fixture.h"
#include "trace/trace.h"

#include <stdatomic.h>

static work_pool *pool;
static piece_reserve *reserve;

/* ---- injection ----------------------------------------------------------- */
typedef enum write_fault { WRITE_PASS, WRITE_SHORT, WRITE_ZERO, WRITE_ERROR, WRITE_SLOW } write_fault;
static write_fault next_write;
static unsigned write_calls;
static uint8_t last_write[JOURNAL_MAX_RECORD_BYTES];
static size_t last_len;
static uint64_t last_at;

os_err __real_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done)
{
    write_calls++;
    REQUIRE(n <= sizeof last_write);
    memcpy(last_write, buf, n);
    last_len = n;
    last_at = off;
    write_fault fault = next_write;
    next_write = WRITE_PASS;
    switch (fault) {
    case WRITE_PASS: break;
    case WRITE_SLOW: os_sleep_ns(JOURNAL_SLOW_APPEND_NS + 1000000); break;
    case WRITE_SHORT: return __real_os_file_pwrite_once(f, buf, n / 2, off, done);
    case WRITE_ZERO: *done = 0; return OS_OK;
    case WRITE_ERROR: *done = 0; return OS_E_NOSPC;
    }
    return __real_os_file_pwrite_once(f, buf, n, off, done);
}

static _Atomic bool sync_gate, sync_entered, sync_fails, stat_lies;
os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    atomic_store(&sync_entered, true);
    while (atomic_load(&sync_gate)) os_sleep_ns(20000);
    return atomic_load(&sync_fails) ? OS_E_IO : __real_os_file_sync_data(f);
}
os_err __real_os_file_stat(const os_file *f, os_stat *st);
os_err __wrap_os_file_stat(const os_file *f, os_stat *st)
{
    os_err e = __real_os_file_stat(f, st);
    if (atomic_load(&stat_lies)) st->id.index[0]++;
    return e;
}

static _Atomic bool source_faulted, source_rejected;
os_err __real_os_fault_poll(os_fault_id id, uint64_t *epoch);
os_err __wrap_os_fault_poll(os_fault_id id, uint64_t *epoch)
{
    os_err e = __real_os_fault_poll(id, epoch);
    if (e == OS_OK && atomic_load(&source_faulted)) *epoch = 1;
    return e;
}

static unsigned refuse_submits;
work_handle __real_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job)
{
    if (refuse_submits) {
        refuse_submits--;
        return (work_handle){0, 0};
    }
    return __real_work_submit(p, job);
}

/* Entries of the next journal's request table; 0 leaves it alone. */
static size_t request_slots;
int __real_base_pool_init(base_pool *p, size_t size, size_t align, size_t capacity);
int __wrap_base_pool_init(base_pool *p, size_t size, size_t align, size_t capacity)
{
    size_t n = request_slots; /* the table is the first pool a journal makes */
    request_slots = 0;
    return __real_base_pool_init(p, size, align, n ? n : capacity);
}

/* Occupies the one bulk worker, so a journal job stays queued. */
static _Atomic bool blocker_gate;
static void blocker(work_ctx *c)
{
    (void)c;
    while (atomic_load(&blocker_gate)) os_sleep_ns(20000);
}
static void block_worker(void)
{
    atomic_store(&blocker_gate, true);
    REQUIRE(__real_work_submit(pool, (work_job){.fn = blocker, .cls = WORK_BULK}).epoch != 0);
}

/* ---- text and sources ---------------------------------------------------- */
static uint8_t big[5 * JOURNAL_PAGE_BYTES * 16 + 77]; /* (P) six batches */

static piece_snapshot *snapshot_of(const void *bytes, size_t n, piece_tree **t)
{
    piece_snapshot *s = NULL;
    REQUIRE(piece_open_copy(reserve, bytes, n, t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(*t, &s) == PIECE_OK);
    return s;
}

static journal_request *checkpoint(rig *r, uint64_t owner, piece_snapshot *s,
                                   journal_checkpoint_goal goal, const journal_target *target)
{
    journal_request *q = NULL;
    REQUIRE(journal_checkpoint_request(r->j, owner, s, goal, target, NULL, NULL, &q) == JOURNAL_OK);
    REQUIRE(q != NULL);
    return q;
}

static journal_generation source_named(const char *path, uint64_t inode)
{
    return (journal_generation){.key = 999, .identity = {.volume = 1, .index_low = inode, .size = 5000,
                                                        .mtime_ns = 3, .ctime_ns = 4},
                                .prefix_len = JOURNAL_PREFIX_BYTES, .prefix_crc32c = 77,
                                .flags = JOURNAL_GENERATION_VALUE_ONLY,
                                .location = (const uint8_t *)path, .location_len = strlen(path)};
}

static journal_request *append(rig *r, journal_record_type type, uint64_t owner,
                               const uint8_t *payload, size_t n)
{
    journal_request *q = NULL;
    journal_record rec = {.type = type, .owner = owner, .payload = payload, .payload_len = n};
    REQUIRE(journal_append(r->j, &rec, &q) == JOURNAL_OK && q != NULL);
    return q;
}

static void appended(rig *r, journal_record_type type, uint64_t owner, const uint8_t *payload, size_t n)
{
    journal_request *q = append(r, type, owner, payload, n);
    REQUIRE(journal_request_result(q).status == JOURNAL_OK);
    journal_request_release(q);
}

/* Declares a source and installs it as owner's origin. */
static uint64_t bind_source(rig *r, uint64_t owner, const char *path, uint64_t inode)
{
    journal_generation g = source_named(path, inode);
    journal_request *q = NULL;
    uint64_t k = 0;
    REQUIRE(journal_source_key(r->j, &g, &k, &q) == JOURNAL_OK);
    if (q) journal_request_release(q);
    uint8_t p[16];
    size_t n = 0;
    journal_base b = {.generation_key = k, .content_id = 1};
    REQUIRE(journal_base_encode(p, sizeof p, &n, &b) == JOURNAL_CODEC_OK);
    appended(r, JOURNAL_REC_BASE, owner, p, n);
    return k;
}

static size_t target_payload(uint8_t *p, size_t cap, const char *path)
{
    size_t n = 0;
    journal_target t = {.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_ABSENT,
                        .path = (const uint8_t *)path, .path_len = strlen(path)};
    REQUIRE(journal_target_encode(p, cap, &n, &t) == JOURNAL_CODEC_OK);
    return n;
}

static void fill_restore(journal_command *c, uint64_t k)
{
    size_t n = 0;
    journal_restore v = {.destination = 0, .generation_key = k, .source_offset = 0, .len = 5};
    uint8_t *w = journal_command_payload(c);
    REQUIRE(w && journal_restore_encode(w, 32, &n, &v) == JOURNAL_CODEC_OK && n == 32);
}
static const journal_member_claim ONE_RESTORE = {.count = 1, .framed_bytes = 64, .largest_frame = 64};

/* ---- commands ------------------------------------------------------------ */
static void t_key(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r), b = rig_owner(&r);
    REQUIRE(a != b);
    write_calls = 0;
    journal_request *q = key(&r, a, 0, 'x');
    journal_result got = journal_request_result(q);
    REQUIRE(write_calls == 1 && last_len == 41); /* one write, 41 B (P) */
    REQUIRE(got.status == JOURNAL_OK && got.publication == JOURNAL_VISIBLE);
    REQUIRE(got.position.sequence == 1 && got.position.file_end == 32 + 41 && got.position.image_epoch);
    journal_request_release(q);
    type_key(&r, b, 0, 'y');
    image im;
    image_read(&im, r.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK && image_commands(&im, a) == 1 && image_commands(&im, b) == 1);
    image_free(&im);
    rig_close(&r);
}

/* The caller's commit sits between the last member and the final record:
 * the hook sees every member on disk and no command yet. */
static void t_group_hook(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r), b = rig_owner(&r);
    journal_command *c = NULL;
    REQUIRE(group_begin(&r, a, 2, &c) == JOURNAL_OK);
    REQUIRE(member_insert(c, 0, 'p') == JOURNAL_OK);
    type_key(&r, b, 0, 'k'); /* another buffer's key between members */
    REQUIRE(member_insert(c, 1, 'q') == JOURNAL_OK);
    REQUIRE(journal_command_payload(c) == NULL); /* no member left to fill */
    REQUIRE(journal_state(r.j) == JOURNAL_HEALTHY);
    image im;
    image_read(&im, r.fd); /* the hook */
    REQUIRE(im.err == JOURNAL_CODEC_OK && image_commands(&im, a) == 0 && image_commands(&im, b) == 1);
    REQUIRE(image_count(&im, JOURNAL_REC_COMMAND_INSERT, a) == 2);
    image_free(&im);
    journal_request *q = journal_command_final(c);
    REQUIRE(journal_request_result(q).publication == JOURNAL_VISIBLE);
    journal_request_release(q);
    image_read(&im, r.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK && image_commands(&im, a) == 1);
    image_free(&im);
    rig_close(&r);
}

static void t_group_abort(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    journal_command *c = NULL;
    REQUIRE(group_begin(&r, a, 2, &c) == JOURNAL_OK);
    REQUIRE(member_insert(c, 0, 'p') == JOURNAL_OK);
    journal_command_abort(c);
    type_key(&r, a, 0, 'z');
    image im;
    image_read(&im, r.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK && image_commands(&im, a) == 1);
    image_free(&im);
    rig_close(&r);
}

/* Capacity is exhausted between the members and the final record. */
static void t_final_reserved(void)
{
    rig r;
    /* (P) Two owners' records: BEGIN 32 + two 41 B members + COMMIT 32, and one
     * spare 41 B key. */
    rig_open(&r, pool, 32 + 32 + 82 + 32 + 41);
    uint64_t a = rig_owner(&r), b = rig_owner(&r);
    journal_command *c = NULL, *other = NULL;
    REQUIRE(group_begin(&r, a, 2, &c) == JOURNAL_OK);
    REQUIRE(member_insert(c, 0, 'p') == JOURNAL_OK);
    type_key(&r, b, 0, 'k'); /* takes the last free byte */
    /* 73 B are unwritten, and all of them are promised. */
    REQUIRE(journal_command_begin(r.j, b, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9,
                                  &other) == JOURNAL_LIMIT && other == NULL);
    REQUIRE(member_insert(c, 1, 'q') == JOURNAL_OK);
    REQUIRE(journal_command_begin(r.j, b, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9,
                                  &other) == JOURNAL_LIMIT && other == NULL);
    journal_request *q = journal_command_final(c);
    journal_result got = journal_request_result(q);
    REQUIRE(got.status == JOURNAL_OK && got.position.file_end == 32 + 32 + 82 + 32 + 41);
    journal_request_release(q);
    rig_close(&r);

    /* The same with the sequence space: BEGIN, two members and COMMIT take the
     * last four numbers. */
    int fd = fixture_file();
    os_file f = os_file_from_fd(fcntl(fd, F_DUPFD_CLOEXEC, 0));
    journal_writer_start start = {.sequence = UINT64_MAX - 4, .file_end = 32, .byte_limit = INT64_MAX};
    r = (rig){.pool = pool, .fd = fd};
    REQUIRE(journal_writer_open(&r.j, &f, &start, pool) == JOURNAL_OK);
    a = rig_owner(&r);
    b = rig_owner(&r);
    REQUIRE(group_begin(&r, a, 3, &c) == JOURNAL_LIMIT);
    REQUIRE(group_begin(&r, a, 2, &c) == JOURNAL_OK);
    REQUIRE(journal_command_begin(r.j, b, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9,
                                  &other) == JOURNAL_LIMIT);
    REQUIRE(member_insert(c, 0, 'p') == JOURNAL_OK && member_insert(c, 1, 'q') == JOURNAL_OK);
    q = journal_command_final(c);
    REQUIRE(journal_request_result(q).position.sequence == UINT64_MAX);
    journal_request_release(q);
    rig_close(&r);
}

/* ---- failed appends ------------------------------------------------------ */

/* The held frame: suspended, no other record admitted, and the retry writes
 * the same bytes at the same offset. */
static void repair_held(rig *r, uint64_t bystander)
{
    static uint8_t held[JOURNAL_MAX_RECORD_BYTES];
    size_t len = last_len;
    uint64_t at = last_at;
    memcpy(held, last_write, len);
    unsigned calls = write_calls;
    REQUIRE(journal_state(r->j) == JOURNAL_GAP);
    journal_command *c = NULL;
    REQUIRE(journal_command_begin(r->j, bystander, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9,
                                  &c) == JOURNAL_WAIT && c == NULL);
    journal_service(r->j);
    REQUIRE(!journal_runnable(r->j) && write_calls == calls); /* nothing passes it */
    next_write = WRITE_ZERO; /* one failed retry keeps ownership */
    REQUIRE(journal_reconcile(r->j) == JOURNAL_WAIT && journal_state(r->j) == JOURNAL_GAP);
    REQUIRE(journal_reconcile(r->j) == JOURNAL_OK && journal_state(r->j) == JOURNAL_HEALTHY);
    REQUIRE(write_calls == calls + 2 && last_len == len && last_at == at &&
            memcmp(held, last_write, len) == 0);
    REQUIRE(journal_reconcile(r->j) == JOURNAL_OK && write_calls == calls + 2);
}

static void t_failed_append(void)
{
    for (write_fault f = WRITE_SHORT; f <= WRITE_ERROR; f++) {
        rig r;
        rig_open(&r, pool, 0);
        uint64_t a = rig_owner(&r), b = rig_owner(&r);
        /* A key: success withheld until the bytes are whole. */
        next_write = f;
        journal_request *q = key(&r, a, 0, 'x');
        journal_result got = journal_request_result(q);
        REQUIRE(got.status == JOURNAL_WAIT && got.publication == JOURNAL_POSSIBLE);
        REQUIRE((f == WRITE_ERROR) == (got.native_error == (int)OS_E_NOSPC));
        repair_held(&r, b);
        got = journal_request_result(q);
        REQUIRE(got.status == JOURNAL_OK && got.publication == JOURNAL_VISIBLE &&
                got.position.sequence == 1 && got.position.file_end == 73);
        journal_request_release(q);
        /* BEGIN: admitted, its members wait. */
        journal_command *c = NULL;
        next_write = f;
        REQUIRE(group_begin(&r, a, 2, &c) == JOURNAL_OK && c != NULL);
        REQUIRE(journal_command_payload(c) == NULL);
        repair_held(&r, b);
        /* A member: consumed; the next one keeps its loan and bytes. */
        next_write = f;
        REQUIRE(member_insert(c, 1, 'p') == JOURNAL_OK);
        repair_held(&r, b);
        fill_insert(c, 2, "q", 1);
        next_write = f;
        journal_request *k = key(&r, b, 0, 'k');
        REQUIRE(journal_command_member(c, JOURNAL_REC_COMMAND_INSERT, 9) == JOURNAL_WAIT);
        REQUIRE(journal_reconcile(r.j) == JOURNAL_OK);
        journal_request_release(k);
        REQUIRE(journal_command_member(c, JOURNAL_REC_COMMAND_INSERT, 9) == JOURNAL_OK);
        /* The final record. */
        next_write = f;
        q = journal_command_final(c);
        REQUIRE(journal_request_result(q).status == JOURNAL_WAIT);
        repair_held(&r, b);
        REQUIRE(journal_request_result(q).publication == JOURNAL_VISIBLE);
        journal_request_release(q);
        /* A member held across its command's abort stays inert. */
        REQUIRE(group_begin(&r, a, 1, &c) == JOURNAL_OK);
        next_write = f;
        REQUIRE(member_insert(c, 3, 'r') == JOURNAL_OK);
        journal_command_abort(c);
        repair_held(&r, b);
        image im;
        image_read(&im, r.fd);
        REQUIRE(im.err == JOURNAL_CODEC_OK && image_commands(&im, a) == 2 && image_commands(&im, b) == 1);
        image_free(&im);
        rig_close(&r);
    }
}

static void t_failed_checkpoint_records(void)
{
    /* Every record of a checkpoint and of its barrier is held once. */
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r), b = rig_owner(&r);
    piece_tree *t;
    size_t text = JOURNAL_LITERAL_LIMIT + 9;
    piece_snapshot *s = snapshot_of(big, text, &t);
    journal_target target = {.binding = JOURNAL_TARGET_BOUND, .path = (const uint8_t *)"/t", .path_len = 2};
    next_write = WRITE_SHORT;
    journal_request *q = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 7}, &target);
    unsigned held = 0;
    while (journal_request_result(q).status == JOURNAL_WAIT) {
        if (journal_state(r.j) == JOURNAL_GAP) {
            held++;
            repair_held(&r, b);
        }
        next_write = WRITE_SHORT;
        rig_turn(&r);
    }
    /* (P) BEGIN, descriptor, two slices, TARGET, COMMIT. */
    REQUIRE(held == 6);
    REQUIRE(journal_request_result(q).publication == JOURNAL_VISIBLE);
    journal_position end = journal_request_result(q).position;
    journal_request_release(q);
    REQUIRE(journal_sync(r.j, NULL, end, &q) == JOURNAL_OK);
    next_write = WRITE_SHORT;
    rig_turn(&r); /* the seal */
    REQUIRE(journal_request_result(q).status == JOURNAL_WAIT);
    repair_held(&r, b);
    next_write = WRITE_PASS;
    REQUIRE(rig_finish(&r, q).publication == JOURNAL_DURABLE);
    image im;
    image_read(&im, r.fd);
    static uint8_t got[sizeof big];
    uint64_t covered = 1;
    REQUIRE(im.err == JOURNAL_CODEC_OK && image_checkpoint(&im, a, got, sizeof got, &covered) == text);
    REQUIRE(memcmp(got, big, text) == 0 && covered == 0);
    image_free(&im);
    piece_snapshot_release(s);
    piece_close(t);
    rig_close(&r);
}

/* ---- checkpoints --------------------------------------------------------- */
static void t_fair_service(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r), b = rig_owner(&r), c = rig_owner(&r);
    piece_tree *t;
    piece_snapshot *s = snapshot_of(big, sizeof big, &t);
    journal_request *qa = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1}, NULL);
    journal_request *qc = checkpoint(&r, c, s, (journal_checkpoint_goal){.current_id = 1}, NULL);
    journal_command *g = NULL;
    REQUIRE(group_begin(&r, c, 1000, &g) == JOURNAL_OK); /* a long command, open throughout */
    uint64_t members = 0, keys = 0;
    while (journal_request_result(qa).status == JOURNAL_WAIT ||
           journal_request_result(qc).status == JOURNAL_WAIT) {
        /* Input first: the key is whole within its own turn, by its own write. */
        write_calls = 0;
        type_key(&r, b, keys++, 'k');
        REQUIRE(write_calls == 1);
        if (members < 1000) {
            REQUIRE(member_insert(g, members++, 'm') == JOURNAL_OK && write_calls == 2);
        }
        /* The journal adds at most one checkpoint record per turn. */
        write_calls = 0;
        rig_turn(&r);
        REQUIRE(write_calls <= 1);
    }
    journal_request_release(qa);
    journal_request_release(qc);
    journal_command_abort(g);
    image im;
    image_read(&im, r.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK && image_commands(&im, b) == keys);
    static uint8_t got[sizeof big];
    uint64_t covered;
    REQUIRE(image_checkpoint(&im, a, got, sizeof got, &covered) == sizeof big &&
            memcmp(got, big, sizeof big) == 0);
    REQUIRE(image_checkpoint(&im, c, got, sizeof got, &covered) == sizeof big);
    /* The two instances alternate: neither ran more than one batch ahead. */
    size_t at = 0;
    uint64_t seq = 0;
    journal_frame f;
    long lead = 0;
    while (image_next(&im, &at, &seq, &f)) {
        if (f.type != JOURNAL_REC_CHECKPOINT_INSERT) continue;
        lead += f.buffer_id == a ? 1 : -1;
        REQUIRE(labs(lead) <= 32);
    }
    image_free(&im);

    /* A barrier is submitted while a checkpoint still has records ready. */
    qa = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1}, NULL);
    journal_request *k = key(&r, b, keys, 'k'), *y = NULL;
    REQUIRE(journal_sync(r.j, NULL, journal_request_result(k).position, &y) == JOURNAL_OK);
    journal_request_release(k);
    REQUIRE(rig_finish(&r, y).status == JOURNAL_OK);
    REQUIRE(journal_request_result(qa).status == JOURNAL_WAIT);
    REQUIRE(rig_finish(&r, qa).status == JOURNAL_OK);
    piece_snapshot_release(s);
    piece_close(t);
    rig_close(&r);
}

/* Write model 1.3: the journal never holds two open checkpoints of a buffer. */
static void t_one_checkpoint_per_buffer(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    piece_tree *t, *t2;
    piece_snapshot *s = snapshot_of(big, sizeof big, &t), *s2 = snapshot_of("new", 3, &t2);
    journal_checkpoint_goal any = {.current_id = 1};
    journal_request *first = checkpoint(&r, a, s, any, NULL);
    journal_request *joined = checkpoint(&r, a, s, any, NULL);
    REQUIRE(joined == first); /* satisfied: the same producer */
    rig_turn(&r);
    rig_turn(&r);
    journal_request *k = key(&r, a, 0, 'x');
    journal_position boundary = journal_request_result(k).position;
    journal_request_release(k);
    journal_checkpoint_goal newer = {.minimum = boundary, .current_id = 2};
    journal_request *second = checkpoint(&r, a, s2, newer, NULL);
    REQUIRE(second != first);
    REQUIRE(rig_finish(&r, second).status == JOURNAL_OK);
    REQUIRE(rig_wait(&r, first).status == JOURNAL_SUPERSEDED);
    REQUIRE(journal_request_result(first).publication == JOURNAL_ABSENT_EFFECT);
    journal_request_release(first);
    journal_request_release(joined);
    image im;
    image_read(&im, r.fd);
    uint8_t got[8];
    uint64_t covered = 0;
    REQUIRE(im.err == JOURNAL_CODEC_OK);
    REQUIRE(image_count(&im, JOURNAL_REC_CHECKPOINT_BEGIN, a) == 2);
    REQUIRE(image_count(&im, JOURNAL_REC_CHECKPOINT_COMMIT, a) == 1);
    REQUIRE(image_checkpoint(&im, a, got, sizeof got, &covered) == 3 && memcmp(got, "new", 3) == 0 &&
            covered == boundary.sequence);
    /* After the second BEGIN every member is the second instance's. */
    size_t at = 0;
    uint64_t seq = 0;
    journal_frame f;
    unsigned begins = 0, late = 0;
    while (image_next(&im, &at, &seq, &f)) {
        begins += f.type == JOURNAL_REC_CHECKPOINT_BEGIN;
        late += begins == 2 && f.type == JOURNAL_REC_CHECKPOINT_INSERT;
    }
    REQUIRE(late == 1);
    image_free(&im);

    /* A changed binding or saved id is not satisfied either; a refused
     * replacement still revokes the producer it invalidates. */
    journal_target target = {.binding = JOURNAL_TARGET_BOUND, .path = (const uint8_t *)"/t", .path_len = 2};
    first = checkpoint(&r, a, s, any, NULL);
    second = checkpoint(&r, a, s, any, &target);
    REQUIRE(second != first);
    joined = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1, .saved_id = 5}, &target);
    REQUIRE(joined != second);
    k = NULL;
    next_write = WRITE_SHORT;
    journal_request *torn = key(&r, rig_owner(&r), 0, 'y');
    REQUIRE(journal_checkpoint_request(r.j, a, s, any, &target, NULL, NULL, &k) == JOURNAL_WAIT &&
            k == NULL);
    REQUIRE(journal_reconcile(r.j) == JOURNAL_OK);
    journal_request_release(torn);
    REQUIRE(rig_finish(&r, first).status == JOURNAL_SUPERSEDED);
    REQUIRE(rig_finish(&r, second).status == JOURNAL_SUPERSEDED);
    REQUIRE(rig_finish(&r, joined).status == JOURNAL_SUPERSEDED);
    piece_snapshot_release(s);
    piece_snapshot_release(s2);
    piece_close(t);
    piece_close(t2);
    rig_close(&r);
}

/* A replacement refused for coverage leaves the old producer usable. */
static void t_refused_replacement(void)
{
    rig r;
    /* (P) Room for the 5-byte checkpoint (32 + 68 + 45 + 32) and one key. */
    rig_open(&r, pool, 32 + 177 + 41);
    uint64_t a = rig_owner(&r);
    piece_tree *t;
    piece_snapshot *s = snapshot_of("hello", 5, &t);
    journal_request *first = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1}, NULL);
    journal_request *k = key(&r, a, 0, 'x'), *none = NULL;
    journal_checkpoint_goal newer = {.minimum = journal_request_result(k).position, .current_id = 2};
    journal_request_release(k);
    REQUIRE(journal_checkpoint_request(r.j, a, s, newer, NULL, NULL, NULL, &none) == JOURNAL_LIMIT &&
            none == NULL);
    REQUIRE(rig_finish(&r, first).status == JOURNAL_OK);
    piece_snapshot_release(s);
    piece_close(t);
    rig_close(&r);
}

/* A delivery of an abandoned instance arrives after its replacement's BEGIN. */
static void t_stale_delivery(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    piece_tree *t, *t2;
    piece_snapshot *s = snapshot_of(big, sizeof big, &t), *s2 = snapshot_of("two", 3, &t2);
    block_worker();
    journal_request *first = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1}, NULL);
    rig_turn(&r); /* descriptor; the slices job is now queued behind the blocker */
    REQUIRE(!journal_runnable(r.j));
    journal_request *second =
        checkpoint(&r, a, s2, (journal_checkpoint_goal){.current_id = 2, .saved_id = 9}, NULL);
    rig_turn(&r);
    /* Revoked, but its worker still holds the snapshot: not terminal yet. */
    REQUIRE(journal_request_result(first).status == JOURNAL_WAIT);
    REQUIRE(journal_close(r.j) == JOURNAL_WAIT);
    atomic_store(&blocker_gate, false);
    REQUIRE(rig_finish(&r, second).status == JOURNAL_OK);
    REQUIRE(rig_finish(&r, first).status == JOURNAL_SUPERSEDED);
    image im;
    image_read(&im, r.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK);
    REQUIRE(image_count(&im, JOURNAL_REC_CHECKPOINT_INSERT, a) == 1); /* only "two" */
    image_free(&im);
    piece_snapshot_release(s);
    piece_snapshot_release(s2);
    piece_close(t);
    piece_close(t2);
    rig_close(&r);
}

/* Restatements older than an independent decision. */
static size_t save_payload(uint8_t *p, size_t cap, const journal_save *s);
static void t_stale_restatement(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    piece_tree *t;
    piece_snapshot *s = snapshot_of("text", 4, &t);
    uint8_t p[256];
    size_t n = target_payload(p, sizeof p, "/new");
    journal_target old = {.binding = JOURNAL_TARGET_BOUND, .path = (const uint8_t *)"/old", .path_len = 4};
    /* The TARGET is still unwritten: omitted. */
    journal_request *q = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1}, &old);
    appended(&r, JOURNAL_REC_TARGET, a, p, n);
    REQUIRE(rig_finish(&r, q).status == JOURNAL_OK);
    image im;
    image_read(&im, r.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK && image_count(&im, JOURNAL_REC_CHECKPOINT_TARGET, a) == 0);
    image_free(&im);
    /* Already written: the checkpoint is superseded. */
    q = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1}, &old);
    unsigned targets = 0;
    while (!targets) {
        rig_turn(&r);
        image_read(&im, r.fd);
        targets = image_count(&im, JOURNAL_REC_CHECKPOINT_TARGET, a);
        image_free(&im);
    }
    appended(&r, JOURNAL_REC_TARGET, a, p, n);
    REQUIRE(rig_finish(&r, q).status == JOURNAL_SUPERSEDED);
    /* A save decided since BEGIN: the saved id in the descriptor is stale. */
    type_key(&r, a, 0, 'x');
    journal_capture_info info;
    journal_cutoff *cut = NULL;
    REQUIRE(journal_capture(r.j, a, 0, 2, &info, &cut) == JOURNAL_OK);
    journal_save v = {.phase = JOURNAL_SAVE_PREPARED, .token = info.token};
    v.prepared.new_key = info.new_key;
    v.prepared.snapshot_sequence = info.position.sequence;
    v.prepared.saved_content_id = 1;
    v.prepared.expected_presence = JOURNAL_ABSENT;
    v.prepared.witness = (journal_save_witness){.volume = 1, .index_low = 30, .size = 5};
    v.prepared.path = (const uint8_t *)"/f";
    v.prepared.path_len = 2;
    appended(&r, JOURNAL_REC_SAVE, a, p, save_payload(p, sizeof p, &v));
    q = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1, .saved_id = 1}, NULL);
    journal_save x = {.phase = JOURNAL_SAVE_CANCELLED, .token = info.token};
    appended(&r, JOURNAL_REC_SAVE, a, p, save_payload(p, sizeof p, &x));
    journal_cutoff_release(cut);
    REQUIRE(rig_finish(&r, q).status == JOURNAL_SUPERSEDED);
    piece_snapshot_release(s);
    piece_close(t);
    rig_close(&r);
}

/* A reload under the same buffer: the checkpoint of the text before it never
 * completes, in no state of its worker, and no request joins it. */
static void t_reload_ends_checkpoints(void)
{
    for (int turns = 0; turns < 4; turns++) {
        rig r;
        rig_open(&r, pool, 0);
        uint64_t a = rig_owner(&r), covered = 0;
        (void)bind_source(&r, a, "/f", 10);
        piece_tree *told, *tnew;
        piece_snapshot *old = snapshot_of(big, sizeof big, &told), *new = snapshot_of("new", 3, &tnew);
        journal_checkpoint_goal any = {.current_id = 1};
        journal_request *q = checkpoint(&r, a, old, any, NULL), *joined = NULL;
        for (int i = 0; i < turns; i++) rig_turn(&r);
        journal_generation g = source_named("/f", 11);
        journal_request *d = NULL;
        uint64_t k = 0;
        REQUIRE(journal_source_key(r.j, &g, &k, &d) == JOURNAL_OK);
        journal_request_release(d);
        uint8_t p[16];
        size_t n = 0;
        journal_base b = {.generation_key = k, .content_id = 2};
        REQUIRE(journal_base_encode(p, sizeof p, &n, &b) == JOURNAL_CODEC_OK);
        if (turns == 3) next_write = WRITE_SHORT;
        d = append(&r, JOURNAL_REC_BASE, a, p, n);
        if (turns == 3) {
            /* While the BASE is held the old instance is not yet overtaken. */
            REQUIRE(journal_checkpoint_request(r.j, a, new, any, NULL, NULL, NULL, &joined) ==
                        JOURNAL_WAIT && joined == NULL);
            REQUIRE(journal_reconcile(r.j) == JOURNAL_OK);
        }
        journal_request_release(d);
        type_key(&r, a, 0, '!');
        if (turns % 2) {
            joined = checkpoint(&r, a, new, any, NULL);
            REQUIRE(joined != q && rig_finish(&r, joined).status == JOURNAL_OK);
        }
        REQUIRE(rig_finish(&r, q).status == JOURNAL_SUPERSEDED);
        image im;
        image_read(&im, r.fd);
        REQUIRE(im.err == JOURNAL_CODEC_OK);
        REQUIRE(image_count(&im, JOURNAL_REC_CHECKPOINT_COMMIT, a) == (turns % 2 ? 1u : 0u));
        const journal_origin *newest = image_owner(&im, a)->origins;
        covered = newest->covered;
        REQUIRE(newest->test == (turns % 2 ? JOURNAL_INDEPENDENT_TEXT : JOURNAL_VERIFIED_BASE));
        REQUIRE(covered > 4); /* (P) GENERATION, BASE, BEGIN, GENERATION precede the reload */
        image_free(&im);
        piece_snapshot_release(old);
        piece_snapshot_release(new);
        piece_close(told);
        piece_close(tnew);
        rig_close(&r);
    }
}

/* What a held record will change is not known to be true: no request joins an
 * instance on the strength of the state before it. */
static void t_no_join_behind_a_held_record(void)
{
    for (int held = 0; held < 2; held++) {
        rig r;
        rig_open(&r, pool, 0);
        uint64_t a = rig_owner(&r), g = bind_source(&r, a, "/f", 10);
        piece_tree *t;
        piece_snapshot *s = snapshot_of("abcde", 5, &t);
        journal_checkpoint_goal any = {.current_id = 1};
        journal_target to = {.binding = JOURNAL_TARGET_BOUND, .path = (const uint8_t *)"/old", .path_len = 4};
        journal_request *q = checkpoint(&r, a, s, any, held ? &to : NULL), *k, *none = NULL;
        if (held == 0) { /* an undo by reference */
            journal_command *c = NULL;
            REQUIRE(journal_command_begin(r.j, a, (journal_member_claim){0},
                                          JOURNAL_REC_RESTORE_BASE_RANGE, 32, &c) == JOURNAL_OK);
            fill_restore(c, g);
            next_write = WRITE_SHORT;
            k = journal_command_final(c);
        } else { /* a new destination */
            uint8_t p[128];
            size_t n = target_payload(p, sizeof p, "/new");
            next_write = WRITE_SHORT;
            k = append(&r, JOURNAL_REC_TARGET, a, p, n);
        }
        REQUIRE(journal_checkpoint_request(r.j, a, s, any, held ? &to : NULL, NULL, NULL, &none) ==
                    JOURNAL_WAIT && none == NULL);
        REQUIRE(journal_reconcile(r.j) == JOURNAL_OK);
        journal_request *fresh = checkpoint(&r, a, s, any, held ? &to : NULL);
        REQUIRE(fresh != q && rig_finish(&r, q).status == JOURNAL_SUPERSEDED);
        REQUIRE(rig_finish(&r, fresh).status == JOURNAL_OK);
        journal_request_release(k);
        piece_snapshot_release(s);
        piece_close(t);
        rig_close(&r);
    }
}

/* A caller may read the empty position of a held record and call sync only
 * after the repair. The answer goes by the argument, not by the writer. */
static void t_sync_of_a_position_read_too_early(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    uint8_t p[128];
    size_t n = target_payload(p, sizeof p, "/new");
    next_write = WRITE_SHORT;
    journal_request *k = append(&r, JOURNAL_REC_TARGET, a, p, n), *y = NULL;
    journal_position early = journal_request_result(k).position;
    REQUIRE(early.image_epoch == 0);
    REQUIRE(journal_sync(r.j, NULL, early, &y) == JOURNAL_WAIT && !y);
    REQUIRE(journal_reconcile(r.j) == JOURNAL_OK);
    REQUIRE(journal_request_result(k).position.image_epoch != 0);
    REQUIRE(journal_sync(r.j, NULL, early, &y) == JOURNAL_WAIT && !y);
    REQUIRE(journal_sync(r.j, NULL, journal_request_result(k).position, &y) == JOURNAL_OK);
    REQUIRE(rig_finish(&r, y).publication == JOURNAL_DURABLE);
    journal_request_release(k);
    rig_close(&r);
}

static void backing_hold(void *ctx) { (void)ctx; }
static bool validate(void *ctx, const piece_backing *b)
{
    (void)ctx;
    (void)b;
    return !atomic_load(&source_rejected);
}

static void t_source_failure(void)
{
    int fd = fixture_file();
    REQUIRE(write(fd, big, sizeof big) == (ssize_t)sizeof big);
    os_file f = os_file_from_fd(fd);
    os_map m;
    REQUIRE(os_map_file(&m, &f, 0, sizeof big) == OS_OK);
    piece_backing b = {.bytes = m.addr, .len = m.len, .acquire = backing_hold, .release = backing_hold};
    REQUIRE(os_fault_register(&m, &b.fault) == OS_OK);
    piece_tree *t;
    piece_snapshot *s;
    REQUIRE(piece_open_mapped(reserve, &b, &t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(t, &s) == PIECE_OK);
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    journal_checkpoint_goal goal = {.current_id = 1};
    for (int mode = 0; mode < 3; mode++) {
        atomic_store(&source_rejected, mode == 0);
        atomic_store(&source_faulted, mode == 1);
        journal_request *q = NULL;
        REQUIRE(journal_checkpoint_request(r.j, a, s, goal, NULL, validate, NULL, &q) == JOURNAL_OK);
        REQUIRE(rig_finish(&r, q).status == (mode < 2 ? JOURNAL_SOURCE : JOURNAL_OK));
        image im;
        image_read(&im, r.fd);
        REQUIRE(im.err == JOURNAL_CODEC_OK);
        REQUIRE(image_count(&im, JOURNAL_REC_CHECKPOINT_COMMIT, a) == (mode < 2 ? 0u : 1u));
        image_free(&im);
    }
    piece_snapshot_release(s);
    piece_close(t);
    os_fault_retire(b.fault);
    os_unmap(&m);
    os_file_close(&f);
    rig_close(&r);
}

static void t_submission_refused(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    piece_tree *t;
    piece_snapshot *s = snapshot_of("abc", 3, &t);
    journal_request *q = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1}, NULL);
    REQUIRE(journal_runnable(r.j));
    refuse_submits = 2;
    rig_turn(&r);
    REQUIRE(!journal_runnable(r.j)); /* waiting for a pool slot */
    rig_turn(&r);
    REQUIRE(refuse_submits == 0);
    journal_result got = rig_finish(&r, q);
    REQUIRE(got.status == JOURNAL_OK);
    REQUIRE(journal_sync(r.j, NULL, got.position, &q) == JOURNAL_OK && journal_runnable(r.j));
    refuse_submits = 1;
    rig_turn(&r);
    REQUIRE(!journal_runnable(r.j) && refuse_submits == 0);
    REQUIRE(rig_finish(&r, q).publication == JOURNAL_DURABLE);
    /* An empty text needs no job and no slice. */
    piece_tree *te;
    piece_snapshot *se = snapshot_of("", 0, &te);
    refuse_submits = 1;
    REQUIRE(rig_finish(&r, checkpoint(&r, a, se, (journal_checkpoint_goal){.current_id = 1}, NULL)).status
            == JOURNAL_OK);
    REQUIRE(refuse_submits == 1);
    refuse_submits = 0;
    piece_snapshot_release(s);
    piece_snapshot_release(se);
    piece_close(t);
    piece_close(te);
    rig_close(&r);
}

/* ---- barriers ------------------------------------------------------------ */
static void t_sync_watermark(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    journal_request *k1 = key(&r, a, 0, 'x'), *y1 = NULL, *y2 = NULL;
    atomic_store(&sync_entered, false);
    atomic_store(&sync_gate, true);
    REQUIRE(journal_sync(r.j, NULL, journal_request_result(k1).position, &y1) == JOURNAL_OK);
    REQUIRE(journal_request_result(y1).status == JOURNAL_WAIT);
    rig_turn(&r);
    while (!atomic_load(&sync_entered)) os_sleep_ns(20000);
    /* Appended on the same descriptor while the barrier runs. */
    journal_request *k2 = key(&r, a, 1, 'y');
    REQUIRE(journal_sync(r.j, NULL, journal_request_result(k2).position, &y2) == JOURNAL_OK);
    REQUIRE(journal_close(r.j) == JOURNAL_WAIT);
    atomic_store(&sync_gate, false);
    while (journal_request_result(y1).status == JOURNAL_WAIT)
        (void)work_mailbox_drain(pool, fixture_route, r.j);
    journal_result got = journal_request_result(y1);
    REQUIRE(got.publication == JOURNAL_DURABLE && got.position.sequence == 1);
    REQUIRE(got.position.file_end == JOURNAL_PAGE_BYTES); /* sealed: 73 rounds to one page */
    REQUIRE(journal_request_result(k1).publication == JOURNAL_DURABLE);
    REQUIRE(journal_request_result(k2).publication == JOURNAL_VISIBLE);
    REQUIRE(journal_request_result(y2).status == JOURNAL_WAIT);
    REQUIRE(rig_wait(&r, y2).position.sequence == 2);
    REQUIRE(journal_request_result(k2).publication == JOURNAL_DURABLE);
    /* Already covered: no further barrier. */
    journal_request *y3 = NULL;
    REQUIRE(journal_sync(r.j, NULL, journal_request_result(k2).position, &y3) == JOURNAL_OK);
    REQUIRE(journal_request_result(y3).publication == JOURNAL_DURABLE);
    journal_request *all[] = {k1, k2, y1, y2, y3};
    for (size_t i = 0; i < 5; i++) journal_request_release(all[i]);
    image im;
    image_read(&im, r.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK && im.size == 2 * JOURNAL_PAGE_BYTES);
    image_free(&im);
    rig_close(&r);
}

/* A seal is written once, whatever delays the barrier behind it: records that
 * follow a refused submission or a torn PAD do not ask for a second one, and
 * the late barrier credits the sealed end alone. */
static void t_sealed_once(void)
{
    for (int torn = 0; torn < 2; torn++) {
        rig r;
        rig_open(&r, pool, 0);
        uint64_t a = rig_owner(&r);
        journal_request *k1 = key(&r, a, 0, 'x'), *y = NULL;
        REQUIRE(journal_sync(r.j, NULL, journal_request_result(k1).position, &y) == JOURNAL_OK);
        if (torn) next_write = WRITE_SHORT;
        else refuse_submits = 1;
        journal_service(r.j);
        if (torn) {
            REQUIRE(journal_state(r.j) == JOURNAL_GAP && journal_reconcile(r.j) == JOURNAL_OK);
            REQUIRE(journal_runnable(r.j)); /* sealed and never offered to the pool */
        }
        journal_request *k2 = key(&r, a, 1, 'y');
        REQUIRE(rig_wait(&r, y).position.file_end == JOURNAL_PAGE_BYTES);
        REQUIRE(journal_request_result(k1).publication == JOURNAL_DURABLE);
        REQUIRE(journal_request_result(k2).publication == JOURNAL_VISIBLE);
        image im;
        image_read(&im, r.fd);
        REQUIRE(im.err == JOURNAL_CODEC_OK && image_count(&im, JOURNAL_REC_PAD, 0) == 1);
        image_free(&im);
        journal_request_release(k1);
        journal_request_release(k2);
        journal_request_release(y);
        rig_close(&r);
    }
}

static void t_sync_failure(void)
{
    for (int other_inode = 0; other_inode < 2; other_inode++) {
        rig r;
        rig_open(&r, pool, 0);
        uint64_t a = rig_owner(&r);
        piece_tree *t;
        piece_snapshot *s = snapshot_of(big, sizeof big, &t);
        journal_request *k = key(&r, a, 0, 'x'), *y = NULL;
        REQUIRE(journal_sync(r.j, NULL, journal_request_result(k).position, &y) == JOURNAL_OK);
        journal_request *q = checkpoint(&r, a, s, (journal_checkpoint_goal){.current_id = 1}, NULL);
        atomic_store(other_inode ? &stat_lies : &sync_fails, true);
        journal_result got = rig_finish(&r, y);
        atomic_store(&stat_lies, false);
        atomic_store(&sync_fails, false);
        REQUIRE(got.status == JOURNAL_IO && got.publication != JOURNAL_DURABLE);
        REQUIRE(journal_request_result(k).publication == JOURNAL_VISIBLE);
        REQUIRE(journal_state(r.j) == JOURNAL_WRITEBACK_LOST && !journal_runnable(r.j));
        /* Suspended: nothing is admitted, and producers end. */
        journal_command *c = NULL;
        REQUIRE(journal_command_begin(r.j, a, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c) ==
                JOURNAL_IO);
        y = NULL;
        REQUIRE(journal_sync(r.j, NULL, journal_request_result(k).position, &y) == JOURNAL_IO && y == NULL);
        REQUIRE(journal_reconcile(r.j) == JOURNAL_IO);
        REQUIRE(rig_finish(&r, q).status == JOURNAL_IO);
        journal_request_release(k);
        piece_snapshot_release(s);
        piece_close(t);
        rig_close(&r);
    }
}

/* ---- lineage and capture ------------------------------------------------- */
static void t_source_key(void)
{
    rig r;
    rig_open(&r, pool, 0);
    journal_generation g = source_named("/f", 10), h = source_named("/f", 11);
    uint64_t k = 0, k2 = 0;
    journal_request *q = NULL, *q2 = NULL;
    REQUIRE(journal_source_key(r.j, &g, &k, &q) == JOURNAL_OK && k == 1 && q);
    REQUIRE(journal_request_result(q).publication == JOURNAL_VISIBLE);
    journal_request_release(q);
    REQUIRE(journal_range_allowed(r.j, k)); /* the input flags are ignored */
    REQUIRE(!journal_range_allowed(r.j, 0) && !journal_range_allowed(r.j, 2));
    q = NULL;
    REQUIRE(journal_source_key(r.j, &g, &k2, &q) == JOURNAL_OK && k2 == k && q == NULL);
    /* A torn declaration serializes lookups of the same source. */
    next_write = WRITE_SHORT;
    REQUIRE(journal_source_key(r.j, &h, &k2, &q) == JOURNAL_OK && k2 == 2 && q);
    REQUIRE(!journal_range_allowed(r.j, 2));
    uint64_t untouched = 55;
    REQUIRE(journal_source_key(r.j, &h, &untouched, &q2) == JOURNAL_WAIT && untouched == 55 && !q2);
    REQUIRE(journal_reconcile(r.j) == JOURNAL_OK && journal_range_allowed(r.j, 2));
    REQUIRE(journal_source_key(r.j, &h, &untouched, &q2) == JOURNAL_OK && untouched == 2 && !q2);
    journal_request_release(q);
    rig_close(&r);

    /* Exhausted counters refuse and leave the outputs alone. */
    int fd = fixture_file();
    os_file f = os_file_from_fd(fcntl(fd, F_DUPFD_CLOEXEC, 0));
    journal_writer_start start = {.generation_high_water = UINT64_MAX, .buffer_high_water = UINT64_MAX - 1,
                                  .file_end = 32, .byte_limit = INT64_MAX};
    r = (rig){.pool = pool, .fd = fd};
    REQUIRE(journal_writer_open(&r.j, &f, &start, pool) == JOURNAL_OK);
    untouched = 55;
    q2 = NULL;
    REQUIRE(journal_source_key(r.j, &h, &untouched, &q2) == JOURNAL_LIMIT && untouched == 55 && !q2);
    REQUIRE(journal_new_owner(r.j, &k) == JOURNAL_OK && k == UINT64_MAX);
    REQUIRE(journal_new_owner(r.j, &untouched) == JOURNAL_LIMIT && untouched == 55);
    rig_close(&r);
}

static bool info_is(const journal_capture_info *i, uint8_t byte)
{
    journal_capture_info want;
    memset(&want, byte, sizeof want);
    return memcmp(i, &want, sizeof want) == 0;
}

static void t_capture_embargo(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r), b = rig_owner(&r);
    uint64_t g = bind_source(&r, a, "/f", 10);
    REQUIRE(bind_source(&r, b, "/f", 10) == g);
    journal_request *k = key(&r, a, 0, 'x');
    journal_position s = journal_request_result(k).position;
    journal_request_release(k);
    REQUIRE(journal_range_allowed(r.j, g));
    journal_capture_info info;
    journal_cutoff *cut = NULL;
    REQUIRE(journal_capture(r.j, a, g, 2, &info, &cut) == JOURNAL_OK && cut);
    REQUIRE(info.position.sequence == s.sequence && info.position.file_end == s.file_end &&
            info.position.image_epoch == s.image_epoch);
    REQUIRE(info.prior_key == g && info.new_key > g && info.token != 0);
    REQUIRE(!journal_range_allowed(r.j, g) && !journal_range_allowed(r.j, info.new_key));
    /* For every owner: a by-reference member is refused and consumes nothing. */
    uint64_t owners[] = {a, b};
    for (int i = 0; i < 2; i++) {
        journal_command *c = NULL;
        REQUIRE(journal_command_begin(r.j, owners[i], ONE_RESTORE, JOURNAL_REC_COMMAND_COMMIT, 0, &c) ==
                JOURNAL_OK);
        fill_restore(c, g);
        REQUIRE(journal_command_member(c, JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE, 32) == JOURNAL_SOURCE);
        journal_command_abort(c);
    }
    journal_cutoff_release(cut);
    REQUIRE(!journal_range_allowed(r.j, g) && !journal_range_allowed(r.j, info.new_key));
    /* The policy is on the wire, not only in memory. */
    image im;
    image_read(&im, r.fd);
    size_t at = 0;
    uint64_t seq = 0;
    journal_frame f;
    journal_generation d = {0};
    while (image_next(&im, &at, &seq, &f))
        if (f.type == JOURNAL_REC_GENERATION) REQUIRE(journal_generation_decode(&f, &d) == JOURNAL_CODEC_OK);
    REQUIRE(im.err == JOURNAL_CODEC_OK && d.key == g && d.flags == JOURNAL_GENERATION_VALUE_ONLY);
    image_free(&im);
    /* No displacement: nothing is embargoed or written. */
    write_calls = 0;
    REQUIRE(journal_capture(r.j, a, 0, 2, &info, &cut) == JOURNAL_OK && write_calls == 0);
    journal_cutoff_release(cut);
    rig_close(&r);
}

static void t_capture_refused(void)
{
    rig r;
    /* (P) A source of 106 B (32 + 72 + 2) and its BASE of 48 B, then room for
     * one more source: less than any closing charge. */
    rig_open(&r, pool, 32 + 106 + 48 + 106);
    uint64_t a = rig_owner(&r);
    uint64_t g = bind_source(&r, a, "/f", 10);
    journal_capture_info info;
    memset(&info, 0xa5, sizeof info);
    journal_cutoff *cut = NULL;
    write_calls = 0;
    REQUIRE(journal_capture(r.j, a, g, 2, &info, &cut) == JOURNAL_LIMIT);
    REQUIRE(cut == NULL && info_is(&info, 0xa5) && write_calls == 0 && journal_range_allowed(r.j, g));
    /* Reserves nothing: neither the bytes nor the next key are gone. */
    journal_generation h = source_named("/h", 20);
    journal_request *d = NULL;
    uint64_t next = 0;
    REQUIRE(journal_source_key(r.j, &h, &next, &d) == JOURNAL_OK && next == g + 1);
    journal_request_release(d);
    /* A gap refuses too. */
    rig_close(&r);
    rig_open(&r, pool, 0);
    a = rig_owner(&r);
    g = bind_source(&r, a, "/f", 10);
    next_write = WRITE_SHORT;
    journal_request *k = key(&r, a, 0, 'x');
    REQUIRE(journal_capture(r.j, a, g, 2, &info, &cut) == JOURNAL_WAIT && !cut && info_is(&info, 0xa5));
    REQUIRE(journal_reconcile(r.j) == JOURNAL_OK && journal_range_allowed(r.j, g));
    journal_request_release(k);
    rig_close(&r);
}

/* A torn write is no caller's bug (A15): the calls that follow it wait. */
static void t_capture_of_a_torn_declaration(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r), k = 0;
    type_key(&r, a, 0, 'x');
    journal_generation g = source_named("/f", 10);
    journal_request *d = NULL, *y = NULL;
    next_write = WRITE_SHORT;
    REQUIRE(journal_source_key(r.j, &g, &k, &d) == JOURNAL_OK && k == 1);
    journal_capture_info info;
    memset(&info, 0xa5, sizeof info);
    journal_cutoff *cut = NULL;
    REQUIRE(journal_capture(r.j, a, k, 2, &info, &cut) == JOURNAL_WAIT && !cut && info_is(&info, 0xa5));
    REQUIRE(journal_reconcile(r.j) == JOURNAL_OK);
    REQUIRE(journal_capture(r.j, a, k, 2, &info, &cut) == JOURNAL_OK);
    journal_cutoff_release(cut);
    journal_request_release(d);
    /* The position of a held record is not known yet. */
    next_write = WRITE_SHORT;
    d = key(&r, a, 1, 'y');
    REQUIRE(journal_sync(r.j, NULL, journal_request_result(d).position, &y) == JOURNAL_WAIT && !y);
    REQUIRE(journal_reconcile(r.j) == JOURNAL_OK);
    REQUIRE(journal_sync(r.j, NULL, journal_request_result(d).position, &y) == JOURNAL_OK);
    REQUIRE(rig_finish(&r, y).publication == JOURNAL_DURABLE);
    journal_request_release(d);
    rig_close(&r);
}

/* A member refused for its embargoed reference consumed nothing. By value it
 * fits the claim only when the literal does; else the group begins again. */
static void t_refused_member_by_value(void)
{
    for (int fits = 0; fits < 2; fits++) {
        rig r;
        rig_open(&r, pool, 0);
        uint64_t a = rig_owner(&r), b = rig_owner(&r), g = bind_source(&r, a, "/f", 10);
        journal_command *c = NULL;
        journal_capture_info info;
        journal_cutoff *cut = NULL;
        REQUIRE(journal_command_begin(r.j, a, ONE_RESTORE, JOURNAL_REC_COMMAND_COMMIT, 0, &c) == JOURNAL_OK);
        REQUIRE(journal_capture(r.j, b, g, 2, &info, &cut) == JOURNAL_OK);
        fill_restore(c, g);
        write_calls = 0;
        REQUIRE(journal_command_member(c, JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE, 32) == JOURNAL_SOURCE);
        REQUIRE(write_calls == 0);
        size_t n = fits ? 24 : 100; /* (P) the claim holds 64 - 32 - 8 = 24 */
        if (!fits) {
            journal_command_abort(c);
            journal_member_claim m = {.count = 1, .framed_bytes = 40 + n, .largest_frame = 40 + n};
            REQUIRE(journal_command_begin(r.j, a, m, JOURNAL_REC_COMMAND_COMMIT, 0, &c) == JOURNAL_OK);
        }
        fill_insert(c, 0, big, n);
        REQUIRE(journal_command_member(c, JOURNAL_REC_COMMAND_INSERT, 8 + n) == JOURNAL_OK);
        journal_request_release(journal_command_final(c));
        image im;
        image_read(&im, r.fd);
        REQUIRE(im.err == JOURNAL_CODEC_OK && image_commands(&im, a) == 1);
        image_free(&im);
        journal_cutoff_release(cut);
        rig_close(&r);
    }
}

/* A provisional command that already emitted a reference to the displaced
 * generation cannot become visible after the capture: the capture waits for it. */
static void t_capture_provisional_reference(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r), b = rig_owner(&r);
    uint64_t g = bind_source(&r, a, "/f", 10), h = bind_source(&r, b, "/h", 20);
    journal_capture_info info;
    memset(&info, 0xa5, sizeof info);
    journal_cutoff *cut = NULL;
    for (int finish = 0; finish < 2; finish++) {
        journal_command *c = NULL;
        REQUIRE(journal_command_begin(r.j, b, ONE_RESTORE, JOURNAL_REC_COMMAND_COMMIT, 0, &c) == JOURNAL_OK);
        fill_restore(c, g);
        REQUIRE(journal_command_member(c, JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE, 32) == JOURNAL_OK);
        REQUIRE(journal_capture(r.j, a, g, 2, &info, &cut) == JOURNAL_WAIT);
        REQUIRE(!cut && info_is(&info, 0xa5) && journal_range_allowed(r.j, g));
        /* An unrelated generation is not held up. */
        if (!finish) {
            REQUIRE(journal_capture(r.j, a, h, 2, &info, &cut) == JOURNAL_OK);
            journal_cutoff_release(cut);
            cut = NULL;
            memset(&info, 0xa5, sizeof info);
            journal_command_abort(c);
        } else {
            journal_request_release(journal_command_final(c));
        }
    }
    /* A funded by-reference singleton counts from its begin. */
    journal_command *one = NULL;
    REQUIRE(journal_command_begin(r.j, b, (journal_member_claim){0}, JOURNAL_REC_RESTORE_BASE_RANGE, 32,
                                  &one) == JOURNAL_OK);
    fill_restore(one, g);
    REQUIRE(journal_capture(r.j, a, g, 2, &info, &cut) == JOURNAL_WAIT);
    journal_request_release(journal_command_final(one));
    /* No reference is live any more. */
    REQUIRE(journal_capture(r.j, a, g, 2, &info, &cut) == JOURNAL_OK);
    image im;
    image_read(&im, r.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK);
    for (const journal_operation *op = im.plan.operations; op; op = op->next)
        REQUIRE(op->use == JOURNAL_ELIGIBLE); /* no command was caught by the embargo */
    REQUIRE(image_commands(&im, b) == 2);
    image_free(&im);
    journal_cutoff_release(cut);
    rig_close(&r);
}

static size_t save_payload(uint8_t *p, size_t cap, const journal_save *s)
{
    size_t n = 0;
    REQUIRE(journal_save_encode(p, cap, &n, s) == JOURNAL_CODEC_OK);
    return n;
}

/* The closing credits: the whole save closes in an image with no room left. */
static void t_save_closes(void)
{
    for (int cancel = 0; cancel < 2; cancel++) {
        rig r;
        rig_open(&r, pool, 64 * 1024);
        uint64_t a = rig_owner(&r), b = rig_owner(&r);
        uint64_t g = bind_source(&r, a, "/f", 10);
        journal_capture_info info;
        journal_cutoff *cut = NULL;
        REQUIRE(journal_capture(r.j, a, g, 2, &info, &cut) == JOURNAL_OK);
        uint8_t p[256];
        journal_generation n = source_named("/f", 30);
        journal_save s = {.phase = JOURNAL_SAVE_PREPARED, .token = info.token};
        s.prepared.previous_key = info.prior_key;
        s.prepared.new_key = info.new_key;
        s.prepared.snapshot_sequence = info.position.sequence;
        s.prepared.saved_content_id = 1;
        s.prepared.expected_presence = JOURNAL_PRESENT;
        s.prepared.witness = (journal_save_witness){.volume = 1, .index_low = 30, .size = 5000};
        s.prepared.path = (const uint8_t *)"/f";
        s.prepared.path_len = 2;
        appended(&r, JOURNAL_REC_SAVE, a, p, save_payload(p, sizeof p, &s));
        /* Another buffer fills the image. */
        journal_command *c = NULL;
        uint64_t at = 0;
        while (journal_command_begin(r.j, b, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c) ==
               JOURNAL_OK) {
            fill_insert(c, at++, "k", 1);
            journal_request_release(journal_command_final(c));
        }
        journal_request *q = NULL, *y = NULL;
        journal_result got;
        if (cancel) {
            journal_save x = {.phase = JOURNAL_SAVE_CANCELLED, .token = info.token};
            q = append(&r, JOURNAL_REC_SAVE, a, p, save_payload(p, sizeof p, &x));
        } else {
            size_t len = 0;
            n.key = info.new_key;
            n.flags = 0;
            REQUIRE(journal_generation_encode(p, sizeof p, &len, &n) == JOURNAL_CODEC_OK);
            appended(&r, JOURNAL_REC_GENERATION, 0, p, len);
            REQUIRE(!journal_range_allowed(r.j, info.new_key)); /* staged */
            journal_save x = {.phase = JOURNAL_SAVE_FINISHED, .token = info.token};
            x.finished.installed_key = info.new_key;
            x.finished.snapshot_sequence = info.position.sequence;
            x.finished.saved_content_id = 1;
            x.finished.path = (const uint8_t *)"/f";
            x.finished.path_len = 2;
            q = append(&r, JOURNAL_REC_SAVE, a, p, save_payload(p, sizeof p, &x));
        }
        got = journal_request_result(q);
        REQUIRE(got.status == JOURNAL_OK);
        journal_request_release(q);
        REQUIRE(journal_sync(r.j, cut, got.position, &y) == JOURNAL_OK);
        REQUIRE(rig_finish(&r, y).publication == JOURNAL_DURABLE);
        journal_cutoff_release(cut);
        REQUIRE(journal_range_allowed(r.j, info.new_key) == !cancel);
        image im;
        image_read(&im, r.fd);
        REQUIRE(im.err == JOURNAL_CODEC_OK);
        for (const journal_operation *op = im.plan.operations; op; op = op->next)
            REQUIRE(op->use != JOURNAL_UNRESOLVED);
        image_free(&im);
        if (!cancel) {
            /* The installed file is now the active declaration of its source. */
            uint64_t k = 0;
            q = NULL;
            REQUIRE(journal_source_key(r.j, &n, &k, &q) == JOURNAL_OK && k == info.new_key && !q);
        }
        rig_close(&r);
    }
}

/* ---- who pays for a barrier (A37) ----------------------------------------- */
typedef struct saving {
    uint64_t owner;
    journal_capture_info info;
    journal_cutoff *cut;
} saving;

static saving save_begin(rig *r, uint64_t owner)
{
    saving s = {.owner = owner};
    REQUIRE(journal_capture(r->j, owner, 0, 2, &s.info, &s.cut) == JOURNAL_OK);
    return s;
}

static journal_position record_at(rig *r, journal_record_type type, uint64_t owner, const uint8_t *p,
                                  size_t n)
{
    journal_request *q = append(r, type, owner, p, n);
    journal_result got = journal_request_result(q);
    REQUIRE(got.status == JOURNAL_OK);
    journal_request_release(q);
    return got.position;
}

static journal_position save_prepared(rig *r, const saving *s)
{
    uint8_t p[256];
    journal_save v = {.phase = JOURNAL_SAVE_PREPARED, .token = s->info.token};
    v.prepared.new_key = s->info.new_key;
    v.prepared.snapshot_sequence = s->info.position.sequence;
    v.prepared.saved_content_id = 1;
    v.prepared.expected_presence = JOURNAL_ABSENT;
    v.prepared.witness = (journal_save_witness){.volume = 1, .index_low = 100 + s->owner, .size = 5000};
    v.prepared.path = (const uint8_t *)"/f";
    v.prepared.path_len = 2;
    return record_at(r, JOURNAL_REC_SAVE, s->owner, p, save_payload(p, sizeof p, &v));
}

static journal_position save_finished(rig *r, const saving *s)
{
    uint8_t p[256];
    size_t n = 0;
    journal_generation g = source_named("/f", 100 + s->owner);
    g.key = s->info.new_key;
    g.flags = 0;
    REQUIRE(journal_generation_encode(p, sizeof p, &n, &g) == JOURNAL_CODEC_OK);
    (void)record_at(r, JOURNAL_REC_GENERATION, 0, p, n);
    journal_save v = {.phase = JOURNAL_SAVE_FINISHED, .token = s->info.token};
    v.finished.installed_key = s->info.new_key;
    v.finished.snapshot_sequence = s->info.position.sequence;
    v.finished.saved_content_id = 1;
    v.finished.path = (const uint8_t *)"/f";
    v.finished.path_len = 2;
    return record_at(r, JOURNAL_REC_SAVE, s->owner, p, save_payload(p, sizeof p, &v));
}

static journal_position save_cancelled(rig *r, const saving *s)
{
    uint8_t p[256];
    journal_save v = {.phase = JOURNAL_SAVE_CANCELLED, .token = s->info.token};
    return record_at(r, JOURNAL_REC_SAVE, s->owner, p, save_payload(p, sizeof p, &v));
}

/* Keys of owner until not one more fits. The last one's position. */
static journal_position fill(rig *r, uint64_t owner)
{
    journal_position last = {0};
    journal_command *c = NULL;
    while (journal_command_begin(r->j, owner, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &c) ==
           JOURNAL_OK) {
        fill_insert(c, 0, "k", 1);
        journal_request *q = journal_command_final(c);
        last = journal_request_result(q).position;
        journal_request_release(q);
    }
    return last;
}

/* A barrier to its end. The status is the admission's. */
static journal_err synced(rig *r, journal_cutoff *payer, journal_position through)
{
    journal_request *q = NULL;
    journal_err e = journal_sync(r->j, payer, through, &q);
    REQUIRE((e == JOURNAL_OK) == (q != NULL));
    if (e == JOURNAL_OK) REQUIRE(rig_finish(r, q).publication == JOURNAL_DURABLE);
    return e;
}

/* Two saves, and nobody else asks for a barrier. What the first one returns
 * is typed away; the second still ends. */
static void t_two_saves_in_a_full_image(void)
{
    rig r;
    rig_open(&r, pool, 60000);
    uint64_t a = rig_owner(&r), b = rig_owner(&r), c = rig_owner(&r);
    type_key(&r, a, 0, 'a');
    type_key(&r, b, 0, 'b');
    saving sa = save_begin(&r, a), sb = save_begin(&r, b);
    journal_position pa = save_prepared(&r, &sa);
    (void)save_prepared(&r, &sb);
    (void)fill(&r, c);
    REQUIRE(synced(&r, sa.cut, pa) == JOURNAL_OK);
    REQUIRE(synced(&r, sa.cut, save_finished(&r, &sa)) == JOURNAL_OK);
    journal_cutoff_release(sa.cut);
    (void)fill(&r, c);
    REQUIRE(synced(&r, sb.cut, save_finished(&r, &sb)) == JOURNAL_OK);
    journal_cutoff_release(sb.cut);
    rig_close(&r);
}

/* (a) A barrier of no save has free capacity or nothing. With room in the
 * image a save pays none of its own, however many barriers it asks for. */
static void t_free_capacity_pays_first(void)
{
    rig r;
    rig_open(&r, pool, 100000);
    uint64_t a = rig_owner(&r), c = rig_owner(&r);
    type_key(&r, a, 0, 'a');
    saving s = save_begin(&r, a);
    journal_position at = save_prepared(&r, &s);
    for (int i = 0; i < 5; i++) {
        REQUIRE(synced(&r, s.cut, at) == JOURNAL_OK);
        journal_request *k = key(&r, c, 0, 'k');
        at = journal_request_result(k).position;
        journal_request_release(k);
    }
    /* All three of its credits are still there. */
    for (int i = 0; i < 2; i++) {
        at = fill(&r, c);
        REQUIRE(at.sequence != 0);
        REQUIRE(synced(&r, NULL, at) == JOURNAL_LIMIT);
        REQUIRE(synced(&r, s.cut, at) == JOURNAL_OK);
    }
    (void)fill(&r, c);
    REQUIRE(synced(&r, s.cut, save_finished(&r, &s)) == JOURNAL_OK);
    journal_cutoff_release(s.cut);
    rig_close(&r);
}

/* (b) Before PREPARED no credit serves, not its own and not another save's. */
static void t_no_credit_before_prepared(void)
{
    rig r;
    rig_open(&r, pool, 60000);
    uint64_t a = rig_owner(&r), b = rig_owner(&r), c = rig_owner(&r);
    type_key(&r, a, 0, 'a');
    type_key(&r, b, 0, 'b');
    saving sa = save_begin(&r, a), sb = save_begin(&r, b);
    journal_position pa = save_prepared(&r, &sa), at = fill(&r, c);
    REQUIRE(synced(&r, sb.cut, at) == JOURNAL_LIMIT);
    journal_cutoff_release(sb.cut);
    (void)fill(&r, c);
    REQUIRE(synced(&r, sa.cut, pa) == JOURNAL_OK);
    (void)fill(&r, c);
    REQUIRE(synced(&r, sa.cut, save_cancelled(&r, &sa)) == JOURNAL_OK);
    journal_cutoff_release(sa.cut);
    rig_close(&r);
}

/* (c) One save alone in a full image: two barriers before the terminal, a
 * third is refused, and the terminal's is not. */
static void t_last_credit_is_the_terminals(void)
{
    for (int cancel = 0; cancel < 2; cancel++) {
        rig r;
        rig_open(&r, pool, 60000);
        uint64_t a = rig_owner(&r), c = rig_owner(&r);
        type_key(&r, a, 0, 'a');
        saving s = save_begin(&r, a);
        (void)save_prepared(&r, &s);
        for (int i = 0; i < 3; i++) {
            journal_position at = fill(&r, c);
            REQUIRE(at.sequence != 0);
            REQUIRE(synced(&r, s.cut, at) == (i < 2 ? JOURNAL_OK : JOURNAL_LIMIT));
        }
        REQUIRE(synced(&r, s.cut, cancel ? save_cancelled(&r, &s) : save_finished(&r, &s)) == JOURNAL_OK);
        journal_cutoff_release(s.cut);
        rig_close(&r);
    }
}

/* (d) A durable position costs no seal, and one seal pays once: what the
 * other requests under it did not use returns to its own cutoff, or is free
 * after that cutoff's release. */
static void t_unspent_credit_returns(void)
{
    rig r;
    rig_open(&r, pool, 60000);
    uint64_t a = rig_owner(&r), b = rig_owner(&r), c = rig_owner(&r);
    type_key(&r, a, 0, 'a');
    type_key(&r, b, 0, 'b');
    saving sa = save_begin(&r, a), sb = save_begin(&r, b);
    journal_position pa = save_prepared(&r, &sa), pb = save_prepared(&r, &sb), at = fill(&r, c);
    /* The seal of sb carries all three requests. */
    journal_request *q[3] = {0};
    REQUIRE(journal_sync(r.j, sb.cut, pb, &q[0]) == JOURNAL_OK);
    REQUIRE(journal_sync(r.j, sa.cut, pa, &q[1]) == JOURNAL_OK);
    REQUIRE(journal_sync(r.j, sa.cut, at, &q[2]) == JOURNAL_OK);
    for (int i = 0; i < 3; i++) REQUIRE(rig_finish(&r, q[i]).publication == JOURNAL_DURABLE);
    for (int i = 0; i < 9; i++) REQUIRE(synced(&r, i % 2 ? sa.cut : NULL, pa) == JOURNAL_OK);
    /* So sa has three again: two for other records, one for its terminal. */
    for (int i = 0; i < 2; i++) {
        at = fill(&r, c);
        REQUIRE(at.sequence != 0 && synced(&r, sa.cut, at) == JOURNAL_OK);
    }
    at = fill(&r, c);
    REQUIRE(journal_sync(r.j, sb.cut, at, &q[0]) == JOURNAL_OK);
    REQUIRE(journal_sync(r.j, sa.cut, save_finished(&r, &sa), &q[1]) == JOURNAL_OK);
    journal_cutoff_release(sa.cut);
    REQUIRE(rig_finish(&r, q[0]).publication == JOURNAL_DURABLE);
    REQUIRE(rig_finish(&r, q[1]).publication == JOURNAL_DURABLE);
    /* The third was not needed, and its cutoff is gone: it is free. */
    journal_request *k = key(&r, c, 0, 'k');
    REQUIRE(synced(&r, NULL, journal_request_result(k).position) == JOURNAL_OK);
    journal_request_release(k);
    journal_cutoff_release(sb.cut);
    rig_close(&r);
}

/* The request table is a capacity like any other: with none of it free a save
 * still gets its three barriers and its terminal. */
static void t_save_closes_in_a_full_request_table(void)
{
    rig r;
    journal_request *held[16], *q[3];
    size_t n = 0;
    request_slots = 12;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r), c = rig_owner(&r);
    type_key(&r, a, 0, 'a');
    saving s = save_begin(&r, a);
    journal_position at = save_prepared(&r, &s);
    journal_command *none = NULL;
    while (journal_command_begin(r.j, c, (journal_member_claim){0}, JOURNAL_REC_INSERT, 9, &none) ==
           JOURNAL_OK) {
        fill_insert(none, 0, "k", 1);
        held[n++] = journal_command_final(none);
    }
    REQUIRE(n > 1);
    REQUIRE(synced(&r, NULL, at) == JOURNAL_LIMIT);
    REQUIRE(journal_sync(r.j, s.cut, at, &q[0]) == JOURNAL_OK);
    REQUIRE(journal_sync(r.j, s.cut, journal_request_result(held[n - 1]).position, &q[1]) == JOURNAL_OK);
    uint8_t p[256];
    journal_save v = {.phase = JOURNAL_SAVE_CANCELLED, .token = s.info.token};
    journal_request *end = append(&r, JOURNAL_REC_SAVE, a, p, save_payload(p, sizeof p, &v));
    REQUIRE(journal_sync(r.j, s.cut, journal_request_result(end).position, &q[2]) == JOURNAL_OK);
    for (int i = 0; i < 3; i++) REQUIRE(rig_finish(&r, q[i]).publication == JOURNAL_DURABLE);
    journal_request_release(end);
    while (n) journal_request_release(held[--n]);
    journal_cutoff_release(s.cut);
    rig_close(&r);
}

/* ---- lifetime and cost --------------------------------------------------- */
static void t_close_waits(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    journal_request *q = key(&r, a, 0, 'x');
    REQUIRE(journal_close(r.j) == JOURNAL_WAIT); /* a held completed request */
    journal_request_release(q);
    journal_command *c = key_begin(&r, a, 1);
    REQUIRE(journal_close(r.j) == JOURNAL_WAIT);
    journal_command_abort(c);
    journal_capture_info info;
    journal_cutoff *cut;
    REQUIRE(journal_capture(r.j, a, 0, 2, &info, &cut) == JOURNAL_OK);
    REQUIRE(journal_close(r.j) == JOURNAL_WAIT);
    journal_cutoff_release(cut);
    /* A held key is the only copy of its text: closing would drop it, also
     * after its caller let go of the request. */
    next_write = WRITE_ERROR;
    journal_request_release(key(&r, a, 1, 'y'));
    REQUIRE(journal_close(r.j) == JOURNAL_WAIT);
    REQUIRE(journal_reconcile(r.j) == JOURNAL_OK && journal_close(r.j) == JOURNAL_OK);
    image im;
    image_read(&im, r.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK && image_commands(&im, a) == 2);
    image_free(&im);
    close(r.fd);
    /* Another client's mail is not the journal's. */
    rig_open(&r, pool, 0);
    work_msg foreign = {.kind = 1};
    REQUIRE(!journal_receive(r.j, &foreign));
    rig_close(&r);
}

static void t_append_cost(void)
{
    rig r;
    rig_open(&r, pool, 0);
    uint64_t a = rig_owner(&r);
    REQUIRE(trace_thread_register() >= 0);
    type_key(&r, a, 0, 'x');
    journal_append_cost cost = journal_writer_append_cost(r.j);
    /* A loaded box may delay any write, so only the forced one is asserted. */
    uint64_t before = cost.slow;
    next_write = WRITE_SLOW;
    type_key(&r, a, 1, 'y');
    cost = journal_writer_append_cost(r.j);
    REQUIRE(cost.slow == before + 1 && cost.longest_ns > JOURNAL_SLOW_APPEND_NS);
    /* The span pairs by sequence. */
    os_file f = os_file_from_fd(fixture_file());
    trace_loaded d;
    REQUIRE(trace_dump(&f) == 0 && trace_fmt_load_dump(&f, &d) == 0);
    uint64_t lat[8];
    size_t n = 0;
    REQUIRE(trace_fmt_latencies(d.recs, d.nrecs, TRACE_JOURNAL_APPEND_BEGIN, TRACE_JOURNAL_APPEND_END,
                                lat, 8, &n) == 0 && n == 2);
    REQUIRE(lat[0] > JOURNAL_SLOW_APPEND_NS || lat[1] > JOURNAL_SLOW_APPEND_NS);
    trace_fmt_dump_free(&d);
    trace_thread_release();
    os_file_close(&f);
    rig_close(&r);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*fn)(void); } tests[] = {
#define T(x) {#x, x}
        T(t_key), T(t_group_hook), T(t_group_abort), T(t_final_reserved), T(t_failed_append),
        T(t_failed_checkpoint_records), T(t_fair_service), T(t_one_checkpoint_per_buffer),
        T(t_refused_replacement), T(t_stale_delivery), T(t_stale_restatement), T(t_reload_ends_checkpoints), T(t_no_join_behind_a_held_record),
        T(t_sync_of_a_position_read_too_early),
        T(t_source_failure),
        T(t_submission_refused), T(t_sync_watermark), T(t_sealed_once), T(t_sync_failure), T(t_source_key),
        T(t_capture_embargo), T(t_capture_refused), T(t_capture_provisional_reference), T(t_capture_of_a_torn_declaration),
        T(t_refused_member_by_value),
        T(t_save_closes), T(t_two_saves_in_a_full_image),
        T(t_free_capacity_pays_first), T(t_no_credit_before_prepared), T(t_last_credit_is_the_terminals),
        T(t_unspent_credit_returns), T(t_save_closes_in_a_full_request_table), T(t_close_waits), T(t_append_cost),
    };
    for (size_t i = 0; i < sizeof big; i++) big[i] = (uint8_t)('a' + i % 23);
    pool = fixture_pool();
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    unsigned ran = 0;
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        fprintf(stderr, "  %s\n", tests[i].name);
        tests[i].fn();
        ran++;
    }
    REQUIRE(ran > 0);
    work_pool_shutdown(pool);
    (void)work_mailbox_drain(pool, fixture_route, NULL);
    piece_reserve_destroy(reserve);
    free(pool);
    printf("journal_test: %u tests passed\n", ran);
    return 0;
}
