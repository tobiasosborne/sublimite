/* libFuzzer target for the journal writer (v2-0fv.28). The input is a script
 * of calls by three buffers: keys, groups, by-reference restores, sources,
 * saves, checkpoints, barriers, mail, torn writes, a full worker pool and a
 * failed sync, and the moves of the image into memory and back (v2-a9c), in
 * any order the header allows. A plain byte array per buffer
 * says what the text is. After a torn write and at the end, the landed reader
 * replays the image, and every origin it offers must lead to that text:
 *   - what was reported VISIBLE is there, what is held or aborted is not;
 *   - a checkpoint, a BASE and a finished save all agree with the commands;
 *   - the image is a valid prefix whatever interleaving wrote it.
 * Every image is a memfd, also those with a name on the disk: runs write no
 * byte to a disk (A36). */
#include "../tests/journal_fixture.h"

#include <sys/mman.h>

#undef REQUIRE
#define REQUIRE(c) do { if (!(c)) __builtin_trap(); } while (0)

#define OWNERS 3
#define KEYS 64
/* (P) Past one worker batch: 16 slices of 4,056 B are 64,896 B. */
#define SOURCE_LONG 70000u
#define TEXT_MAX 100000u

/* ---- injection ---- */
static size_t tear;        /* 0: whole; else the next write keeps 1/tear, short */
static bool refuse_submit;
static _Atomic bool fail_sync;

os_err __real_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done)
{
    size_t part = tear ? n - 1 - (n - 1) / tear : n;
    tear = 0;
    return __real_os_file_pwrite_once(f, buf, part, off, done);
}
os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    return fail_sync ? OS_E_IO : __real_os_file_sync_data(f);
}
work_handle __real_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job)
{
    bool refuse = refuse_submit;
    refuse_submit = false;
    return refuse ? (work_handle){0, 0} : __real_work_submit(p, job);
}

/* The disk of a switch: a new file is a memfd, and its names are only said to
 * change. Every candidate made here comes to serve before anyone looks. */
static int newest = -1;
static unsigned candidates;
static void made(const os_file *f)
{
    if (newest >= 0) close(newest);
    newest = fcntl(f->fd, F_DUPFD_CLOEXEC, 0);
    REQUIRE(newest >= 0);
    candidates++;
}
os_err __real_os_file_memory(os_file *out);
os_err __wrap_os_file_memory(os_file *out)
{
    os_err e = __real_os_file_memory(out);
    REQUIRE(e == OS_OK);
    made(out);
    return e;
}
os_err __wrap_os_file_open_at(os_file *out, const os_dir *dir, const char *name, unsigned flags)
{
    (void)dir;
    REQUIRE((flags & OS_OPEN_CREATE) && !strcmp(name, flags & OS_OPEN_EXCL ? "journal.copy" : "journal.new"));
    return __wrap_os_file_memory(out);
}
os_err __wrap_os_rename_at(const os_dir *a, const char *from, const os_dir *b, const char *to, os_rename_mode m)
{
    (void)a, (void)b;
    REQUIRE(m == OS_RENAME_REPLACE && (!strcmp(from, "journal.new") || !strcmp(from, "journal.copy")) && !strcmp(to, "journal"));
    return OS_OK;
}
os_err __wrap_os_stat_at(const os_dir *dir, const char *name, unsigned flags, os_stat *st)
{
    (void)dir, (void)name, (void)flags, (void)st;
    return OS_E_NOENT;
}
os_err __wrap_os_unlink_at(const os_dir *dir, const char *name)
{
    (void)dir, (void)name;
    return OS_E_NOENT;
}
os_err __wrap_os_dir_sync(os_dir *d)
{
    (void)d;
    return OS_OK;
}

/* ---- the model ---- */
typedef struct text { size_t len; uint8_t bytes[TEXT_MAX]; } text;
typedef struct buffer {
    uint64_t id;
    text now;
    journal_command *command;
    uint64_t members;       /* left in the open group */
    text after;             /* the open command's private result */
    journal_cutoff *cut;
    journal_capture_info info;
    unsigned step;          /* 0 captured, 1 PREPARED, 2 declared */
    uint64_t origin;
} buffer;
static buffer buffers[OWNERS];
static text content[KEYS];  /* by generation key */
static text before;         /* before_of's text without the held record */
static buffer *before_of;
static rig r;
static piece_reserve *reserve;
static journal_request *live[1024]; /* (P) 256 calls keep at most 3 each */
static size_t live_count;

static void insert_at(text *t, size_t at, const uint8_t *bytes, size_t n)
{
    REQUIRE(at <= t->len && n <= TEXT_MAX - t->len);
    memmove(t->bytes + at + n, t->bytes + at, t->len - at);
    memcpy(t->bytes + at, bytes, n);
    t->len += n;
}

static void replay_frame(text *t, const image *im, size_t offset)
{
    const uint8_t *p = im->bytes + offset;
    size_t total = (size_t)p[4] | (size_t)p[5] << 8 | (size_t)p[6] << 16;
    journal_frame f = {.type = (journal_record_type)p[8], .payload = p + JOURNAL_HEADER_BYTES,
                       .payload_len = total - JOURNAL_HEADER_BYTES};
    journal_insert in;
    journal_delete del;
    journal_restore back;
    if (f.type == JOURNAL_REC_INSERT || f.type == JOURNAL_REC_COMMAND_INSERT) {
        REQUIRE(journal_insert_decode(&f, &in) == JOURNAL_CODEC_OK);
        insert_at(t, in.destination, in.bytes, in.len);
    } else if (f.type == JOURNAL_REC_DELETE || f.type == JOURNAL_REC_COMMAND_DELETE) {
        REQUIRE(journal_delete_decode(&f, &del) == JOURNAL_CODEC_OK);
        REQUIRE(del.destination <= t->len && del.len <= t->len - del.destination);
        memmove(t->bytes + del.destination, t->bytes + del.destination + del.len,
                t->len - del.destination - del.len);
        t->len -= del.len;
    } else if (f.type == JOURNAL_REC_RESTORE_BASE_RANGE ||
               f.type == JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE) {
        REQUIRE(journal_restore_decode(&f, &back) == JOURNAL_CODEC_OK && back.generation_key < KEYS);
        const text *from = &content[back.generation_key];
        REQUIRE(back.source_offset <= from->len && back.len <= from->len - back.source_offset);
        insert_at(t, back.destination, from->bytes + back.source_offset, back.len);
    }
}

static void replay(text *t, const image *im, const journal_owner_plan *plan, uint64_t covered,
                   const text *want)
{
    for (const journal_operation *op = plan ? plan->commands : NULL; op; op = op->next_owner_command) {
        if (op->final_sequence <= covered) continue;
        REQUIRE(op->use == JOURNAL_ELIGIBLE);
        for (const journal_frame_ref *f = op->frames; f; f = f->next) {
            REQUIRE(f->use == JOURNAL_ELIGIBLE);
            replay_frame(t, im, f->offset);
        }
    }
    REQUIRE(t->len == want->len && memcmp(t->bytes, want->bytes, t->len) == 0);
}

static void judge(void)
{
    static text got;
    image im;
    image_read(&im, newest >= 0 ? newest : r.fd);
    if (journal_state(r.j) != JOURNAL_GAP)
        REQUIRE(im.err == JOURNAL_CODEC_OK && im.plan.prefix.valid_bytes == im.size);
    for (size_t i = 0; i < OWNERS; i++) {
        buffer *b = &buffers[i];
        const text *want = before_of == b ? &before : &b->now;
        const journal_owner_plan *plan = image_owner(&im, b->id);
        bool rooted = false;
        for (const journal_origin *o = plan ? plan->origins : NULL; o; o = o->older) {
            journal_frame f;
            uint64_t key = 0;
            got.len = 0;
            const uint8_t *p = im.bytes + o->source->final;
            size_t total = (size_t)p[4] | (size_t)p[5] << 8 | (size_t)p[6] << 16;
            f = (journal_frame){.type = (journal_record_type)p[8], .payload = p + JOURNAL_HEADER_BYTES,
                                .payload_len = total - JOURNAL_HEADER_BYTES};
            uint64_t covered = o->covered;
            switch (o->test) {
            case JOURNAL_EXPECTED_BINDING: continue; /* delegates to the older origins */
            case JOURNAL_INDEPENDENT_TEXT:
                for (const journal_frame_ref *m = o->source->frames; m; m = m->next) {
                    const uint8_t *q = im.bytes + m->offset;
                    if (q[8] != JOURNAL_REC_CHECKPOINT_INSERT) continue;
                    size_t n = ((size_t)q[4] | (size_t)q[5] << 8 | (size_t)q[6] << 16) - 40;
                    insert_at(&got, got.len, q + 40, n);
                }
                break;
            case JOURNAL_VERIFIED_BASE:
                if (f.type != JOURNAL_REC_BASE) continue;
                journal_base base;
                REQUIRE(journal_base_decode(&f, &base) == JOURNAL_CODEC_OK);
                key = base.generation_key;
                break;
            case JOURNAL_INSTALLED_WITNESS:
                if (f.type != JOURNAL_REC_SAVE) continue;
                journal_save save;
                REQUIRE(journal_save_decode(&f, &save) == JOURNAL_CODEC_OK);
                key = save.phase == JOURNAL_SAVE_FINISHED ? save.finished.installed_key
                                                         : save.prepared.new_key;
                break;
            }
            if (key) insert_at(&got, 0, content[key].bytes, content[key].len);
            replay(&got, &im, plan, covered, want);
            rooted = true;
            /* A reload: what is older belongs to the text before it. Anything
             * newer has to lead to the present text. */
            if (o->test == JOURNAL_VERIFIED_BASE) break;
        }
        if (!rooted) {
            got.len = 0;
            replay(&got, &im, plan, 0, want);
        }
    }
    image_free(&im);
}

/* Applies next to b and remembers the old text while the record is held. */
static void applied(buffer *b, const text *next)
{
    if (journal_state(r.j) == JOURNAL_GAP) {
        before.len = b->now.len;
        memcpy(before.bytes, b->now.bytes, b->now.len);
        before_of = b;
    }
    b->now.len = next->len;
    memcpy(b->now.bytes, next->bytes, next->len);
}

static void keep(journal_request *q)
{
    if (live_count == sizeof live / sizeof live[0]) journal_request_release(q);
    else live[live_count++] = q;
}

static bool healthy(void) { return journal_state(r.j) == JOURNAL_HEALTHY; }

/* ---- the calls ---- */
static bool one_text(buffer *b, uint8_t arg, bool group)
{
    uint8_t *w = journal_command_payload(b->command);
    if (!w) return false;
    static uint8_t bytes[4000];
    size_t n = 0, room = TEXT_MAX - b->after.len;
    uint64_t at = b->after.len ? arg * UINT64_C(37) % (b->after.len + 1) : 0;
    if (group && arg % 4 == 2 && b->origin && content[b->origin].len) {
        const text *from = &content[b->origin];
        journal_restore v = {.destination = at, .generation_key = b->origin, .source_offset = arg % from->len};
        v.len = 1 + (from->len - v.source_offset - 1) / 5;
        if (v.len > room) return false;
        REQUIRE(journal_restore_encode(w, 32, &n, &v) == JOURNAL_CODEC_OK);
        journal_err e = journal_command_member(b->command, JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE, n);
        REQUIRE(e == (journal_range_allowed(r.j, b->origin) ? JOURNAL_OK : JOURNAL_SOURCE));
        if (e != JOURNAL_OK) return false;
        insert_at(&b->after, at, from->bytes + v.source_offset, v.len);
        return true;
    }
    size_t len = group ? 24 : arg < 200 ? 1 : 4000;
    if (len > room) return false;
    memset(bytes, 'a' + arg % 26, len);
    journal_insert in = {.destination = at, .bytes = bytes, .len = len};
    REQUIRE(journal_insert_encode(w, 8 + len, &n, &in) == JOURNAL_CODEC_OK);
    if (group) REQUIRE(journal_command_member(b->command, JOURNAL_REC_COMMAND_INSERT, n) == JOURNAL_OK);
    insert_at(&b->after, at, bytes, len);
    return true;
}

static void begin_after(buffer *b)
{
    b->after.len = b->now.len;
    memcpy(b->after.bytes, b->now.bytes, b->now.len);
}

static void finish_command(buffer *b)
{
    journal_request *q = journal_command_final(b->command);
    b->command = NULL;
    applied(b, &b->after);
    keep(q);
}

static void erase(buffer *b, uint8_t arg)
{
    if (b->command || !b->now.len) return;
    if (journal_command_begin(r.j, b->id, (journal_member_claim){0}, JOURNAL_REC_DELETE, 16,
                              &b->command) != JOURNAL_OK) return;
    journal_delete d = {.destination = arg * UINT64_C(37) % b->now.len};
    d.len = 1 + (b->now.len - d.destination - 1) / 3;
    size_t n = 0;
    REQUIRE(journal_delete_encode(journal_command_payload(b->command), 16, &n, &d) == JOURNAL_CODEC_OK);
    begin_after(b);
    memmove(b->after.bytes + d.destination, b->after.bytes + d.destination + d.len,
            b->after.len - d.destination - d.len);
    b->after.len -= d.len;
    finish_command(b);
}

static void type(buffer *b, uint8_t arg)
{
    size_t len = arg < 200 ? 1 : 4000;
    if (b->command || len > TEXT_MAX - b->now.len) return;
    journal_err e = journal_command_begin(r.j, b->id, (journal_member_claim){0}, JOURNAL_REC_INSERT,
                                          8 + len, &b->command);
    if (e != JOURNAL_OK) return;
    begin_after(b);
    REQUIRE(one_text(b, arg, false));
    finish_command(b);
}

/* (P) Every member is 64 B framed: 24 literal bytes, or RESTORE's operands. */
static void group(buffer *b, uint8_t arg)
{
    if (!b->command) {
        uint64_t n = 1 + arg % 5;
        journal_member_claim m = {.count = n, .framed_bytes = n * 64, .largest_frame = 64};
        if (journal_command_begin(r.j, b->id, m, JOURNAL_REC_COMMAND_COMMIT, 0, &b->command) != JOURNAL_OK)
            return;
        b->members = n;
        begin_after(b);
        return;
    }
    if (!healthy()) return;
    if (!b->members) {
        finish_command(b);
        return;
    }
    if (one_text(b, arg, true)) b->members--;
}

static size_t save_bytes(uint8_t *p, size_t cap, const journal_save *s)
{
    size_t n = 0;
    REQUIRE(journal_save_encode(p, cap, &n, s) == JOURNAL_CODEC_OK);
    return n;
}

static bool append(journal_record_type type, uint64_t owner, const uint8_t *p, size_t n)
{
    journal_request *q = NULL;
    journal_record rec = {.type = type, .owner = owner, .payload = p, .payload_len = n};
    if (journal_append(r.j, &rec, &q) != JOURNAL_OK) return false;
    keep(q);
    return true;
}

static journal_generation declared(uint64_t key, uint64_t inode, size_t size)
{
    return (journal_generation){.key = key, .identity = {.volume = 1, .index_low = inode, .size = size},
                                .prefix_len = size < JOURNAL_PREFIX_BYTES ? (uint32_t)size
                                                                          : JOURNAL_PREFIX_BYTES,
                                .location = (const uint8_t *)"/f", .location_len = 2};
}

static void open_source(buffer *b, uint8_t arg)
{
    if (b->command || b->cut) return; /* a save or an open command excludes a reload */
    size_t size = arg % 4 == 3 ? SOURCE_LONG : 100u * (1u + arg % 4);
    journal_generation g = declared(0, 1 + arg % 4, size);
    journal_request *q = NULL;
    uint64_t key = 0;
    if (journal_source_key(r.j, &g, &key, &q) != JOURNAL_OK) return;
    REQUIRE(key);
    if (key >= KEYS) {
        if (q) keep(q);
        return;
    }
    if (q) {
        keep(q);
        content[key].len = size;
        for (size_t i = 0; i < size; i++) content[key].bytes[i] = (uint8_t)('A' + (i * 7 + arg % 4) % 26);
    }
    if (!healthy()) return;
    uint8_t p[16];
    size_t n = 0;
    journal_base base = {.generation_key = key, .content_id = 1};
    REQUIRE(journal_base_encode(p, sizeof p, &n, &base) == JOURNAL_CODEC_OK);
    if (!append(JOURNAL_REC_BASE, b->id, p, n)) return;
    b->origin = key;
    applied(b, &content[key]);
}

static void save_step(buffer *b, uint8_t arg)
{
    uint8_t p[256];
    size_t n = 0;
    if (!b->cut) {
        /* PREPARED takes a cutoff that names a boundary. */
        if (!b->now.len) return;
        if (journal_capture(r.j, b->id, b->origin, 2, &b->info, &b->cut) != JOURNAL_OK) return;
        REQUIRE(b->info.prior_key == b->origin && !journal_range_allowed(r.j, b->origin));
        REQUIRE(!journal_range_allowed(r.j, b->info.new_key));
        b->step = 0;
        if (b->info.new_key < KEYS && b->info.position.sequence) {
            text *c = &content[b->info.new_key];
            c->len = b->now.len;
            memcpy(c->bytes, b->now.bytes, c->len);
            return;
        }
        journal_cutoff_release(b->cut);
        b->cut = NULL;
        return;
    }
    if (!healthy()) return;
    size_t size = content[b->info.new_key].len;
    uint64_t inode = 100 + b->info.new_key;
    journal_save s = {.token = b->info.token};
    if (b->step == 0) {
        s.phase = JOURNAL_SAVE_PREPARED;
        s.prepared.previous_key = b->info.prior_key;
        s.prepared.new_key = b->info.new_key;
        s.prepared.snapshot_sequence = b->info.position.sequence;
        s.prepared.saved_content_id = 1;
        s.prepared.expected_presence = b->info.prior_key ? JOURNAL_PRESENT : JOURNAL_ABSENT;
        if (b->info.prior_key) s.prepared.expected = declared(0, 1, 100).identity;
        s.prepared.witness = (journal_save_witness){.volume = 1, .index_low = inode, .size = size};
        s.prepared.path = (const uint8_t *)"/f";
        s.prepared.path_len = 2;
        if (append(JOURNAL_REC_SAVE, b->id, p, save_bytes(p, sizeof p, &s))) b->step = 1;
        return;
    }
    if (arg % 8 == 7) { /* the credits of the capture always suffice */
        s.phase = JOURNAL_SAVE_CANCELLED;
        REQUIRE(append(JOURNAL_REC_SAVE, b->id, p, save_bytes(p, sizeof p, &s)));
    } else if (b->step == 1) {
        journal_generation g = declared(b->info.new_key, inode, size);
        REQUIRE(journal_generation_encode(p, sizeof p, &n, &g) == JOURNAL_CODEC_OK);
        REQUIRE(append(JOURNAL_REC_GENERATION, 0, p, n));
        b->step = 2;
        return;
    } else {
        s.phase = JOURNAL_SAVE_FINISHED;
        s.finished.installed_key = b->info.new_key;
        s.finished.snapshot_sequence = b->info.position.sequence;
        s.finished.saved_content_id = 1;
        s.finished.path = (const uint8_t *)"/f";
        s.finished.path_len = 2;
        REQUIRE(append(JOURNAL_REC_SAVE, b->id, p, save_bytes(p, sizeof p, &s)));
        /* A held FINISHED installs its key when it lands, after the release. */
        if (!healthy()) REQUIRE(journal_reconcile(r.j) == JOURNAL_OK);
        b->origin = b->info.new_key;
    }
    /* So does its last barrier, whatever the others did (A37). */
    journal_request *last = live[live_count - 1], *q = NULL;
    if (healthy() && journal_request_result(last).status == JOURNAL_OK) {
        REQUIRE(journal_sync(r.j, b->cut, journal_request_result(last).position, &q) == JOURNAL_OK);
        keep(q);
    }
    journal_cutoff_release(b->cut);
    b->cut = NULL;
}

static void checkpoint(buffer *b)
{
    piece_tree *t = NULL;
    piece_snapshot *s = NULL;
    REQUIRE(piece_open_copy(reserve, b->now.bytes, b->now.len, &t) == PIECE_OK);
    REQUIRE(piece_snapshot_take(t, &s) == PIECE_OK);
    journal_request *q = NULL;
    if (journal_checkpoint_request(r.j, b->id, s, (journal_checkpoint_goal){.current_id = 1}, NULL, NULL,
                                   NULL, &q) == JOURNAL_OK) keep(q);
    piece_snapshot_release(s);
    piece_close(t);
}

static void barrier(const buffer *b)
{
    journal_position through = {0};
    for (size_t i = 0; i < live_count; i++) {
        journal_result got = journal_request_result(live[i]);
        if (got.status == JOURNAL_OK && got.position.file_end > through.file_end) through = got.position;
    }
    journal_request *q = NULL;
    if (through.file_end && journal_sync(r.j, b->cut, through, &q) == JOURNAL_OK) keep(q);
}

/* A switch is driven to its end: nothing here fails for good but the sync. A
 * record torn once more is held and not a switch; a checkpoint's can tear in the
 * very turn that ends one. */
static void mend(void)
{
    journal_err e;
    unsigned was = candidates;
    while ((e = journal_reconcile(r.j)) == JOURNAL_WAIT && journal_state(r.j) != JOURNAL_GAP) rig_turn(&r);
    if (e != JOURNAL_WAIT || candidates != was) before_of = NULL; /* a new image has the held record */
}
static void move(void)
{
    bool back = journal_in_memory(r.j);
    journal_err e;
    do {
        e = back ? journal_to_disk(r.j, 0) : journal_to_memory(r.j);
        if (e == JOURNAL_WAIT) rig_turn(&r);
    } while (e == JOURNAL_WAIT);
    REQUIRE(e == JOURNAL_OK && journal_in_memory(r.j) == !back);
    before_of = NULL;
}

static void step(uint8_t op, uint8_t arg)
{
    buffer *b = &buffers[op / 16 % OWNERS];
    switch (op % 16) {
    case 0: type(b, arg); break;
    case 1: erase(b, arg); break;
    case 2: case 3: case 4: group(b, arg); break;
    case 5:
        if (b->command) journal_command_abort(b->command);
        b->command = NULL;
        break;
    case 6: case 7: journal_service(r.j); break;
    case 8: (void)work_mailbox_drain(r.pool, fixture_route, r.j); break;
    case 9: checkpoint(b); break;
    case 10: barrier(b); break;
    case 11: tear = 1 + arg; break;
    case 12: mend(); break;
    case 13: open_source(b, arg); break;
    case 14: save_step(b, arg); break;
    case 15:
        if (arg % 8 == 0) refuse_submit = true;
        else if (arg == 255) fail_sync = true;
        else if (arg % 8 == 1) move();
        else for (int i = 0; i < 8; i++) rig_turn(&r);
        break;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static work_pool *pool;
    /* From "nothing but keys fits" to "nothing is refused". */
    static const uint64_t limits[] = {600, 9000, 40000, 1u << 20};
    if (!pool) {
        pool = fixture_pool();
        REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    }
    /* (G) 256 calls reach every pair of states; more only slows a run. */
    if (size < 1 || size > 513) return 0;
    rig_open_fd(&r, pool, memfd_create("journal", MFD_CLOEXEC), limits[data[0] % 4]);
    os_dir here;
    REQUIRE(os_dir_open(&here, ".") == OS_OK);
    journal_writer_name(r.j, &here, "journal", (os_identity){0});
    newest = -1;
    tear = 0;
    refuse_submit = false;
    fail_sync = false;
    before_of = NULL;
    live_count = 0;
    for (size_t i = 0; i < OWNERS; i++) {
        buffer *b = &buffers[i];
        b->id = rig_owner(&r);
        b->now.len = b->after.len = 0;
        b->command = NULL;
        b->cut = NULL;
        b->origin = 0;
    }
    unsigned judged = 0;
    for (size_t i = 1; i + 1 < size; i += 2) {
        bool whole = journal_state(r.j) != JOURNAL_GAP;
        step(data[i], data[i + 1]);
        /* The image a crash would leave now. */
        if (whole && journal_state(r.j) == JOURNAL_GAP && judged++ < 4) judge();
    }
    tear = 0;
    refuse_submit = false;
    fail_sync = false;
    mend();
    for (size_t i = 0; i < OWNERS; i++) {
        if (buffers[i].command) journal_command_abort(buffers[i].command);
        if (buffers[i].cut) journal_cutoff_release(buffers[i].cut);
    }
    for (size_t i = 0; i < live_count; i++) (void)rig_wait(&r, live[i]);
    judge();
    for (size_t i = 0; i < live_count; i++) journal_request_release(live[i]);
    rig_close(&r);
    if (newest >= 0) close(newest);
    return 0;
}
