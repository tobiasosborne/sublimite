/* The journal writer against an independent account (v2-0fv.28, send-back
 * round). Four buffers and up to eight saves issue random calls; torn, zero
 * and refused writes, a full pool, a failed sync, a small image, a small
 * request table and the end of the sequence space come in between. Nothing
 * here reads the writer's state. The model sees the calls, their answers and
 * the bytes that reach os_file_pwrite_once, and from these it knows
 *   - what every admitted operation still holds, so it predicts each LIMIT
 *     exactly, and probe() finds a ledger that is off by one byte;
 *   - that a save from PREPARED on always gets its terminal and that
 *     terminal's barrier (A37);
 *   - which checkpoint may commit and which request may join it;
 *   - the text of every buffer, which each origin of the image must yield.
 * Images are memfds: no byte reaches a disk (A36), and CAP_BYTES bounds them.
 *
 *   journal_ledger_test [FIRST COUNT]     seeds; the default range is fixed */
#include "journal_fixture.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <sys/mman.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "seed %" PRIu64 " call %u: %s:%d: FAIL %s\n", seed, call, __FILE__, __LINE__, #x); \
    exit(1); } } while (0)

#define BUFFERS 4
#define SAVES 8
#define CHECKPOINTS 64
#define KEYS 400
#define OBJECTS 4096
#define TEXT_CAP 9000u
/* (P) Section 4: d + 4096 with d at most 31. */
#define SEAL (JOURNAL_PAGE_BYTES + JOURNAL_HEADER_BYTES - 1u)
#define PATH "/dir/file"
#define PATH_BYTES 9u
/* (P) Section 6: header + fixed fields + path. */
#define DECLARATION_BYTES (32u + 72u + PATH_BYTES)
#define FINISHED_BYTES (32u + 40u + PATH_BYTES)
/* (G) They take a few seconds in the slowest lane. */
#define SEEDS 600u
#define CAP_BYTES (UINT64_C(1) << 30)

static uint64_t seed, dice;
static unsigned call;

static uint64_t below(uint64_t n)
{
    dice ^= dice << 13;
    dice ^= dice >> 7;
    dice ^= dice << 17;
    return dice % n;
}

/* ---- the model ----------------------------------------------------------- */
typedef struct text { size_t n; uint8_t b[TEXT_CAP + 400]; } text;
typedef struct promise { uint64_t bytes, sequences; } promise;

/* One request of the writer. It holds its slot until it is done and every
 * handle is back. */
typedef struct object {
    journal_request *q;
    unsigned handles;
    bool done;
    journal_position at;
} object;

typedef struct buffer {
    uint64_t id;
    text visible, ram, after;   /* published; typed; the open command's */
    uint64_t boundary;          /* last published text boundary */
    uint64_t origin;            /* key of the last published BASE or FINISHED */
    uint64_t by_reference;      /* last issued boundary that needs a source */
    uint64_t decided, bound;    /* last issued BASE or SAVE end; last TARGET */
    int checkpoint;             /* newest instance, -1 for none */
    /* the open command */
    journal_command *command;
    int request;
    bool group;
    promise cost;
    uint64_t members;
    size_t member;              /* payload bytes of each member */
    uint64_t refers[8];
    unsigned references;
} buffer;

typedef struct instance {
    bool on;                    /* its request is not terminal */
    bool committed;             /* COMMIT was issued */
    bool restated;              /* its TARGET was issued */
    bool revoked;               /* a request with another decision followed */
    buffer *of;
    promise cost;
    int request;
    uint64_t begin, covered, saved_id;
    int target;                 /* 0 none, else the path's number */
} instance;

typedef struct saving {
    bool on;
    unsigned step;              /* 0 captured 1 PREPARED 2 declared 3 terminal */
    buffer *of;
    journal_cutoff *cut;
    journal_capture_info info;
    text snapshot;
    promise close;              /* declaration and terminal */
    unsigned records, seals, slots;
    uint64_t terminal_end;
    bool terminal_synced;
} saving;

typedef struct barrier {
    int request;
    uint64_t need, seal;
    saving *payer;              /* of the seal; NULL: free capacity */
} barrier;

typedef struct effect { journal_record_type type; buffer *of; uint64_t key; text t; } effect;

static work_pool *pool;
static piece_reserve *reserve;
static rig r;
static buffer buffers[BUFFERS], prober;
static instance instances[CHECKPOINTS];
static saving saves[SAVES];
static barrier barriers[OBJECTS];
static size_t barrier_count;
static object objects[OBJECTS];
static size_t object_count, live_objects;
static int kept[2 * OBJECTS];       /* handles, by object */
static size_t kept_count;
static text content[KEYS];          /* by generation key */
static bool returned[KEYS], allowed[KEYS];
static uint64_t source_of[8];       /* key by inode */
static uint64_t last_key;
static uint64_t limit, slots, durable;
static uint64_t refused;            /* bytes of the last claim that found no room */
static bool lost, high;

/* ---- the image, as the writes make it ------------------------------------ */
typedef enum tear { TEAR_NONE, TEAR_SHORT, TEAR_ZERO, TEAR_ERROR } tear;
static tear next_tear;
/* What the run reached; main() fails when the default range missed one. */
typedef enum reached {
    REACHED_KEY, REACHED_GROUP, REACHED_LOAD, REACHED_RELOAD, REACHED_RELOAD_UNDER_CHECKPOINT,
    REACHED_CHECKPOINT, REACHED_JOIN, REACHED_REPLACEMENT, REACHED_COMMITTED, REACHED_CAPTURE,
    REACHED_TWO_SAVES, REACHED_CAPTURE_WAITS, REACHED_CAPTURE_IN_GAP, REACHED_FINISHED,
    REACHED_CANCELLED, REACHED_FREE_BARRIER, REACHED_CREDIT, REACHED_LAST_CREDIT, REACHED_CREDIT_BACK,
    REACHED_NO_SAVE_REFUSED, REACHED_FULL_TABLE, REACHED_CLOSE_REFUSED, REACHED_CLOSE_IN_GAP,
    REACHED_LOST, REACHED_JUDGED, REACHED_RAISE, REACHED_COUNT
} reached;
static uint64_t hits[REACHED_COUNT];
static uint64_t whole_end, end, sequence, total_bytes, epoch;
static uint8_t held[JOURNAL_MAX_RECORD_BYTES];
static size_t held_bytes;           /* 0: nothing is held */
static effect doing, pending;       /* of the call; of the held record */
static int held_request;            /* its object, or -1; the handle may be gone */
static promise *paying;             /* a control's reservation, or NULL */
static instance *starting;
static _Atomic uint64_t written_end, synced_end;
static _Atomic bool sync_fails;
static unsigned refuse_submits;
static size_t next_slots;

static uint64_t number(const uint8_t *p, unsigned bytes)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}
static size_t frame_bytes(const uint8_t *p) { return (size_t)number(p + 4, 4); }

/* The buffer's newest instance, or NULL once its request is terminal. */
static instance *newest(const buffer *b)
{
    instance *c = b->checkpoint >= 0 ? &instances[b->checkpoint] : NULL;
    return c && c->on && c->of == b ? c : NULL;
}

static void spend(promise *from, size_t bytes)
{
    CHECK(from->bytes >= bytes && from->sequences > 0);
    from->bytes -= bytes;
    from->sequences--;
}

static buffer *owner_of(uint64_t id)
{
    for (size_t i = 0; i < BUFFERS; i++)
        if (buffers[i].id == id) return &buffers[i];
    return id == prober.id ? &prober : NULL;
}

/* A new record leaves the writer: who promised its bytes, and may it go? */
static void record_issued(const uint8_t *p, size_t n)
{
    journal_record_type type = (journal_record_type)number(p + 8, 4);
    buffer *of = owner_of(number(p + 24, 8));
    if (type == JOURNAL_REC_PAD) {
        CHECK(barrier_count > 0 && barriers[0].seal >= n && number(p + 16, 8) == 0);
        barriers[0].seal -= n;
        end += n;
        return;
    }
    CHECK(number(p + 16, 8) == ++sequence);
    end += n;
    instance *c = starting ? starting : of ? newest(of) : NULL;
    switch (type) {
    case JOURNAL_REC_INSERT:
    case JOURNAL_REC_DELETE:
    case JOURNAL_REC_RESTORE_BASE_RANGE:
    case JOURNAL_REC_COMMAND_BEGIN:
    case JOURNAL_REC_COMMAND_COMMIT:
    case JOURNAL_REC_COMMAND_INSERT:
    case JOURNAL_REC_COMMAND_DELETE:
    case JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE:
        CHECK(of != NULL);
        spend(&of->cost, n);
        break;
    case JOURNAL_REC_CHECKPOINT_BEGIN:
    case JOURNAL_REC_CHECKPOINT_BY_VALUE:
    case JOURNAL_REC_CHECKPOINT_INSERT:
    case JOURNAL_REC_CHECKPOINT_TARGET:
    case JOURNAL_REC_CHECKPOINT_COMMIT:
        CHECK(c != NULL && !c->committed && !c->revoked);
        spend(&c->cost, n);
        if (type == JOURNAL_REC_CHECKPOINT_BEGIN) c->begin = sequence;
        if (type == JOURNAL_REC_CHECKPOINT_TARGET) {
            CHECK(c->target && of->bound < c->begin);
            c->restated = true;
        }
        if (type == JOURNAL_REC_CHECKPOINT_COMMIT) {
            CHECK(of->decided < c->begin); /* no reload and no save since BEGIN */
            CHECK(!c->restated || of->bound < c->begin);
            c->committed = true;
            c->cost = (promise){0};
        }
        break;
    case JOURNAL_REC_BASE:
    case JOURNAL_REC_TARGET:
    case JOURNAL_REC_SAVE:
    case JOURNAL_REC_GENERATION:
    case JOURNAL_REC_VIEW:
    case JOURNAL_REC_TABS:
    case JOURNAL_REC_PAD:
        if (paying) spend(paying, n);
        break;
    }
    if (type == JOURNAL_REC_BASE || (type == JOURNAL_REC_SAVE && doing.type == JOURNAL_REC_SAVE))
        of->decided = sequence;
    if (type == JOURNAL_REC_TARGET) of->bound = sequence;
    if (type == JOURNAL_REC_BASE || type == JOURNAL_REC_RESTORE_BASE_RANGE ||
        (type == JOURNAL_REC_COMMAND_COMMIT && of->references)) of->by_reference = sequence;
    if (type == doing.type) {
        pending = doing;
        doing.type = JOURNAL_REC_PAD;
    } else {
        pending.type = JOURNAL_REC_PAD; /* nothing the model waits for */
    }
}

/* The record is whole: what its call meant is published. */
static void record_landed(void)
{
    buffer *of = pending.of;
    switch (pending.type) {
    case JOURNAL_REC_BASE:
    case JOURNAL_REC_INSERT:
    case JOURNAL_REC_DELETE:
    case JOURNAL_REC_RESTORE_BASE_RANGE:
    case JOURNAL_REC_COMMAND_COMMIT:
        of->visible = pending.t;
        of->boundary = sequence;
        if (pending.type == JOURNAL_REC_BASE) of->origin = pending.key;
        break;
    case JOURNAL_REC_SAVE:
        if (pending.key) of->origin = pending.key;
        /* fall through */
    case JOURNAL_REC_GENERATION:
        if (pending.key) allowed[pending.key] = true;
        break;
    case JOURNAL_REC_PAD:
    case JOURNAL_REC_TARGET:
    case JOURNAL_REC_VIEW:
    case JOURNAL_REC_TABS:
    case JOURNAL_REC_COMMAND_BEGIN:
    case JOURNAL_REC_COMMAND_INSERT:
    case JOURNAL_REC_COMMAND_DELETE:
    case JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE:
    case JOURNAL_REC_CHECKPOINT_BEGIN:
    case JOURNAL_REC_CHECKPOINT_BY_VALUE:
    case JOURNAL_REC_CHECKPOINT_INSERT:
    case JOURNAL_REC_CHECKPOINT_TARGET:
    case JOURNAL_REC_CHECKPOINT_COMMIT: break;
    }
    pending.type = JOURNAL_REC_PAD;
}

os_err __real_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done)
{
    CHECK(off == whole_end && frame_bytes(buf) == n && n <= sizeof held);
    if (held_bytes) CHECK(n == held_bytes && memcmp(held, buf, n) == 0);
    else record_issued(buf, n);
    CHECK(end == off + n);
    tear t = next_tear;
    next_tear = TEAR_NONE;
    if (t == TEAR_NONE) {
        held_bytes = 0;
        whole_end += n;
        total_bytes += n;
        atomic_store(&written_end, whole_end);
        record_landed();
        return __real_os_file_pwrite_once(f, buf, n, off, done);
    }
    memcpy(held, buf, n);
    held_bytes = n;
    *done = 0;
    if (t == TEAR_SHORT) return __real_os_file_pwrite_once(f, buf, 1 + below(n - 1), off, done);
    return t == TEAR_ERROR ? OS_E_NOSPC : OS_OK;
}

os_err __wrap_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    (void)f;
    atomic_store(&synced_end, atomic_load(&written_end)); /* no more than this is safe */
    return atomic_load(&sync_fails) ? OS_E_IO : OS_OK;
}

work_handle __real_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job)
{
    if (!refuse_submits) return __real_work_submit(p, job);
    refuse_submits--;
    return (work_handle){0, 0};
}

int __real_base_pool_init(base_pool *p, size_t size, size_t align, size_t capacity);
int __wrap_base_pool_init(base_pool *p, size_t size, size_t align, size_t capacity)
{
    size_t n = next_slots; /* the request table is a journal's first pool */
    next_slots = 0;
    return __real_base_pool_init(p, size, align, n ? n : capacity);
}

/* ---- the account --------------------------------------------------------- */
static promise promised(uint64_t *requests)
{
    promise sum = prober.cost;
    *requests = 0;
    for (size_t i = 0; i < BUFFERS; i++) {
        sum.bytes += buffers[i].cost.bytes;
        sum.sequences += buffers[i].cost.sequences;
    }
    for (size_t i = 0; i < CHECKPOINTS; i++) {
        if (!instances[i].on) continue;
        sum.bytes += instances[i].cost.bytes;
        sum.sequences += instances[i].cost.sequences;
    }
    for (size_t i = 0; i < SAVES; i++) {
        const saving *s = &saves[i];
        if (!s->on) continue;
        sum.bytes += s->close.bytes + s->seals * (uint64_t)SEAL;
        sum.sequences += s->close.sequences;
        *requests += s->records + s->slots;
    }
    for (size_t i = 0; i < barrier_count; i++) sum.bytes += barriers[i].seal;
    return sum;
}

static uint64_t free_bytes(void)
{
    uint64_t requests;
    promise p = promised(&requests);
    CHECK(end + p.bytes <= limit && p.sequences <= UINT64_MAX - sequence);
    return limit - end - p.bytes;
}

static bool fits(uint64_t bytes, uint64_t sequences, uint64_t requests)
{
    uint64_t reserved;
    promise p = promised(&reserved);
    CHECK(live_objects + reserved <= slots);
    return bytes <= free_bytes() && sequences <= UINT64_MAX - sequence - p.sequences &&
           requests <= slots - live_objects - reserved;
}

/* A claim got LIMIT. Only a want of bytes can be met by a higher limit. */
static void refuse(uint64_t bytes, uint64_t sequences, uint64_t requests)
{
    if (fits(0, sequences, requests)) refused = bytes;
}

/* While a save or a command is open rotation cannot help, so reconcile makes
 * room for that claim and not a byte more (A40). */
static void reconciled(void)
{
    uint64_t requests;
    bool open = prober.cost.bytes != 0;
    for (size_t i = 0; i < SAVES; i++) open |= saves[i].on;
    for (size_t i = 0; i < BUFFERS; i++) open |= buffers[i].command != NULL;
    if (!refused || !open) return;
    uint64_t least = end + promised(&requests).bytes + refused;
    hits[REACHED_RAISE] += least > limit;
    if (limit < least) limit = least;
    refused = 0;
}

/* The answer to a call that needs a new record. */
static journal_err admitted(uint64_t bytes, uint64_t sequences, uint64_t requests)
{
    if (lost) return JOURNAL_IO;
    if (held_bytes) return JOURNAL_WAIT;
    if (fits(bytes, sequences, requests)) return JOURNAL_OK;
    refuse(bytes, sequences, requests);
    return JOURNAL_LIMIT;
}

static bool usable(void) { return !lost && !held_bytes; }

static int object_new(journal_request *q)
{
    CHECK(object_count < OBJECTS);
    objects[object_count] = (object){.q = q, .handles = 1};
    live_objects++;
    return (int)object_count++;
}

static void object_drop(int i)
{
    if (objects[i].done && objects[i].handles == 0) live_objects--;
}

static void object_release(int i)
{
    journal_request_release(objects[i].q);
    objects[i].handles--;
    object_drop(i);
}

static void object_done(int i, journal_position at)
{
    CHECK(!objects[i].done);
    objects[i].done = true;
    objects[i].at = at;
    object_drop(i);
}

static void keep(int i) { kept[kept_count++] = i; }

/* The request of the record the call just issued. */
static int issued(journal_request *q)
{
    int i = object_new(q);
    journal_result got = journal_request_result(q);
    if (held_bytes) {
        CHECK(got.status == JOURNAL_WAIT && got.publication == JOURNAL_POSSIBLE);
    } else {
        CHECK(got.status == JOURNAL_OK && got.position.sequence == sequence &&
              got.position.file_end == end);
        CHECK(epoch == 0 || epoch == got.position.image_epoch);
        epoch = got.position.image_epoch;
        object_done(i, got.position);
    }
    keep(i);
    return i;
}

/* Reads the answers that worker mail and service may have changed. */
static void settle(void)
{
    lost = journal_state(r.j) == JOURNAL_WRITEBACK_LOST;
    if (lost) CHECK(atomic_load(&sync_fails));
    else CHECK(journal_state(r.j) == (held_bytes ? JOURNAL_GAP : JOURNAL_HEALTHY));
    if (held_request >= 0 && !held_bytes) {
        object_done(held_request, (journal_position){epoch, sequence, end});
        held_request = -1;
    }
    for (size_t i = 0; i < CHECKPOINTS; i++) {
        instance *c = &instances[i];
        if (!c->on) continue;
        journal_result got = journal_request_result(objects[c->request].q);
        if (got.status == JOURNAL_WAIT) continue;
        hits[REACHED_COMMITTED] += got.status == JOURNAL_OK;
        if (got.status == JOURNAL_OK) CHECK(c->committed);
        else CHECK(!c->committed && (got.status == JOURNAL_SUPERSEDED || (got.status == JOURNAL_IO && lost)));
        c->on = false;
        object_done(c->request, got.position);
    }
    size_t left = 0;
    for (size_t i = 0; i < barrier_count; i++) {
        barrier b = barriers[i];
        journal_result got = journal_request_result(objects[b.request].q);
        if (got.status == JOURNAL_WAIT) {
            barriers[left++] = b;
            continue;
        }
        if (got.status == JOURNAL_OK) {
            CHECK(got.publication == JOURNAL_DURABLE && got.position.file_end >= b.need &&
                  got.position.file_end <= atomic_load(&synced_end));
            if (got.position.file_end > durable) durable = got.position.file_end;
        } else {
            CHECK(got.status == JOURNAL_IO && lost);
        }
        if (b.payer && b.seal == SEAL) {
            b.payer->seals++;
            hits[REACHED_CREDIT_BACK]++;
        }
        object_done(b.request, got.position);
    }
    barrier_count = left;
    for (size_t i = kept_count > 20 ? kept_count - 20 : 0; i < kept_count; i++) {
        const object *o = &objects[kept[i]];
        if (!o->done) continue;
        journal_result got = journal_request_result(o->q);
        if (got.status == JOURNAL_OK)
            CHECK((got.publication == JOURNAL_DURABLE) == (got.position.file_end <= durable));
    }
    uint64_t k = 1 + below(KEYS - 1);
    CHECK(journal_range_allowed(r.j, k) == allowed[k]);
}

/* Compares the whole ledger from outside. A claim of one byte more than the
 * model has free is refused; a claim of all of it is granted. */
static void probe(void)
{
    if (!usable() || !fits(33, 3, 1)) return;
    uint64_t room = free_bytes();
    journal_command *c = NULL;
    if (room >= 97) {
        journal_member_claim over = {.count = 1, .framed_bytes = room - 64 + 1, .largest_frame = 40};
        CHECK(journal_command_begin(r.j, prober.id, over, JOURNAL_REC_COMMAND_COMMIT, 0, &c) ==
              JOURNAL_LIMIT);
        refuse(room + 1, 3, 1);
        if (below(16) == 0) { /* writes its BEGIN */
            journal_member_claim all = {.count = 1, .framed_bytes = room - 64, .largest_frame = 40};
            prober.cost = (promise){room, 3};
            live_objects++;
            CHECK(journal_command_begin(r.j, prober.id, all, JOURNAL_REC_COMMAND_COMMIT, 0, &c) ==
                  JOURNAL_OK);
            journal_command_abort(c);
            live_objects--;
            prober.cost = (promise){0};
            return;
        }
    }
    size_t most = room < JOURNAL_PAGE_BYTES ? (size_t)room : JOURNAL_PAGE_BYTES;
    CHECK(journal_command_begin(r.j, prober.id, (journal_member_claim){0}, JOURNAL_REC_INSERT, most - 32,
                                &c) == JOURNAL_OK);
    journal_command_abort(c);
}

/* ---- replay -------------------------------------------------------------- */
static void insert_at(text *t, size_t at, const uint8_t *b, size_t n)
{
    CHECK(at <= t->n && n <= sizeof t->b - t->n);
    memmove(t->b + at + n, t->b + at, t->n - at);
    memcpy(t->b + at, b, n);
    t->n += n;
}

static void delete_at(text *t, size_t at, size_t n)
{
    CHECK(at <= t->n && n <= t->n - at);
    memmove(t->b + at, t->b + at + n, t->n - at - n);
    t->n -= n;
}

static void replay(text *t, const image *im, const journal_operation *op)
{
    CHECK(op->use == JOURNAL_ELIGIBLE);
    for (const journal_frame_ref *m = op->frames; m; m = m->next) {
        const uint8_t *p = im->bytes + m->offset;
        journal_record_type type = (journal_record_type)number(p + 8, 4);
        uint64_t at = number(p + 32, 8);
        if (type == JOURNAL_REC_INSERT || type == JOURNAL_REC_COMMAND_INSERT) {
            insert_at(t, at, p + 40, frame_bytes(p) - 40);
        } else if (type == JOURNAL_REC_DELETE || type == JOURNAL_REC_COMMAND_DELETE) {
            delete_at(t, at, number(p + 40, 8));
        } else {
            uint64_t key = number(p + 40, 8), from = number(p + 48, 8), n = number(p + 56, 8);
            CHECK(key < KEYS && from <= content[key].n && n <= content[key].n - from);
            insert_at(t, at, content[key].b + from, n);
        }
    }
}

/* The text an origin starts from. False when it delegates to an older one. */
static bool origin_text(text *t, const image *im, const journal_origin *o)
{
    const uint8_t *p = im->bytes + o->source->final;
    uint64_t key = 0;
    t->n = 0;
    switch (o->test) {
    case JOURNAL_EXPECTED_BINDING: return false;
    case JOURNAL_INDEPENDENT_TEXT:
        for (const journal_frame_ref *m = o->source->frames; m; m = m->next) {
            const uint8_t *q = im->bytes + m->offset;
            if (number(q + 8, 4) == JOURNAL_REC_CHECKPOINT_INSERT)
                insert_at(t, t->n, q + 40, frame_bytes(q) - 40);
        }
        return true;
    case JOURNAL_VERIFIED_BASE: key = number(p + 32, 8); break;
    case JOURNAL_INSTALLED_WITNESS: {
        journal_frame f = {.type = JOURNAL_REC_SAVE, .payload = p + 32, .payload_len = frame_bytes(p) - 32};
        journal_save v;
        CHECK(journal_save_decode(&f, &v) == JOURNAL_CODEC_OK);
        key = v.phase == JOURNAL_SAVE_FINISHED ? v.finished.installed_key : v.prepared.new_key;
        break;
    }
    }
    CHECK(key < KEYS);
    if (key) *t = content[key];
    return true;
}

/* What a crash would leave now, read by the landed reader. */
static void judge(void)
{
    static text t;
    if (high) return; /* the reader starts at sequence 1 */
    hits[REACHED_JUDGED]++;
    image im;
    image_read(&im, r.fd);
    CHECK(im.plan.prefix.valid_bytes == whole_end && (held_bytes || im.err == JOURNAL_CODEC_OK));
    for (const journal_operation *op = im.plan.operations; op; op = op->next)
        CHECK(op->use != JOURNAL_UNRESOLVED);
    for (size_t i = 0; i < BUFFERS; i++) {
        const buffer *b = &buffers[i];
        const journal_owner_plan *plan = image_owner(&im, b->id);
        bool rooted = false;
        const journal_origin *o = plan ? plan->origins : NULL;
        while (o || !rooted) {
            uint64_t covered = 0;
            bool last = !o;
            t.n = 0;
            if (o) {
                covered = o->covered;
                last = o->test == JOURNAL_VERIFIED_BASE; /* older ones precede a reload */
                bool delegates = !origin_text(&t, &im, o);
                o = o->older;
                if (delegates) continue;
            }
            for (const journal_operation *op = plan ? plan->commands : NULL; op; op = op->next_owner_command)
                if (op->final_sequence > covered) replay(&t, &im, op);
            CHECK(t.n == b->visible.n && memcmp(t.b, b->visible.b, t.n) == 0);
            rooted = true;
            if (last) break;
        }
    }
    image_free(&im);
}

/* ---- commands ------------------------------------------------------------ */
typedef enum edit { EDIT_INSERT, EDIT_DELETE, EDIT_RESTORE } edit;

/* Encodes a random edit of t in w and applies it. 0: none is possible. */
static size_t make_edit(edit e, uint8_t *w, size_t bytes, text *t, uint64_t *key)
{
    static uint8_t literal[JOURNAL_PAGE_BYTES];
    size_t n = 0;
    *key = 0;
    switch (e) {
    case EDIT_INSERT: {
        if (t->n + bytes > TEXT_CAP) return 0;
        memset(literal, 'a' + (int)below(26), bytes);
        journal_insert v = {.destination = below(t->n + 1), .bytes = literal, .len = bytes};
        CHECK(journal_insert_encode(w, 8 + bytes, &n, &v) == JOURNAL_CODEC_OK);
        insert_at(t, v.destination, literal, bytes);
        return n;
    }
    case EDIT_DELETE: {
        if (!t->n) return 0;
        journal_delete v = {.destination = below(t->n)};
        v.len = 1 + below(t->n - v.destination);
        CHECK(journal_delete_encode(w, 16, &n, &v) == JOURNAL_CODEC_OK);
        delete_at(t, v.destination, v.len);
        return n;
    }
    case EDIT_RESTORE: break;
    }
    uint64_t k = 1 + below(KEYS - 1);
    for (unsigned i = 0; i < KEYS && !(allowed[k] && content[k].n); i++) k = k % (KEYS - 1) + 1;
    if (!allowed[k] || !content[k].n) return 0;
    journal_restore v = {.destination = below(t->n + 1), .generation_key = k,
                         .source_offset = below(content[k].n)};
    v.len = 1 + below(content[k].n - v.source_offset);
    if (v.len > 200) v.len = 200;
    if (t->n + v.len > TEXT_CAP) return 0;
    CHECK(journal_restore_encode(w, 32, &n, &v) == JOURNAL_CODEC_OK);
    insert_at(t, v.destination, content[k].b + v.source_offset, v.len);
    *key = k;
    return n;
}

static void command_over(buffer *b)
{
    b->command = NULL;
    b->cost = (promise){0};
    b->references = 0;
}

static void finish(buffer *b, journal_record_type type)
{
    doing.type = type;
    doing.of = b;
    doing.t = b->after;
    live_objects--; /* begin's slot is the object now */
    int i = issued(journal_command_final(b->command));
    CHECK(b->cost.bytes == 0 && b->cost.sequences == 0);
    if (held_bytes) held_request = i;
    b->ram = b->after;
    command_over(b);
}

static void single(buffer *b)
{
    static const journal_record_type types[] = {JOURNAL_REC_INSERT, JOURNAL_REC_DELETE,
                                                JOURNAL_REC_RESTORE_BASE_RANGE};
    static uint8_t w[JOURNAL_PAGE_BYTES];
    if (b->command) return;
    edit e = (edit)below(3);
    uint64_t key;
    b->after = b->ram;
    size_t n = make_edit(e, w, below(9) ? 1 + below(20) : 1 + below(3000), &b->after, &key);
    if (!n) return;
    journal_err want = admitted(32 + n, 1, 1);
    CHECK(journal_command_begin(r.j, b->id, (journal_member_claim){0}, types[e], n, &b->command) == want);
    if (want != JOURNAL_OK) return;
    live_objects++;
    b->cost = (promise){32 + n, 1};
    if (below(20) == 0) {
        journal_command_abort(b->command);
        live_objects--;
        command_over(b);
        return;
    }
    if (key) b->refers[b->references++] = key;
    memcpy(journal_command_payload(b->command), w, n);
    hits[REACHED_KEY]++;
    finish(b, types[e]);
}

static void group(buffer *b)
{
    static uint8_t w[JOURNAL_PAGE_BYTES];
    if (!b->command) {
        uint64_t n = 1 + below(5);
        b->member = below(2) ? 32 : JOURNAL_PAGE_BYTES - 32;
        journal_member_claim m = {n, n * (32 + b->member), 32 + b->member};
        journal_err want = admitted(m.framed_bytes + 64, n + 2, 1);
        if (want == JOURNAL_OK) b->cost = (promise){m.framed_bytes + 64, n + 2};
        CHECK(journal_command_begin(r.j, b->id, m, JOURNAL_REC_COMMAND_COMMIT, 0, &b->command) == want);
        if (want != JOURNAL_OK) return;
        live_objects++;
        b->members = n;
        b->after = b->ram;
        return;
    }
    uint8_t *lent = journal_command_payload(b->command);
    CHECK((lent != NULL) == (usable() && b->members > 0));
    if (!usable()) return;
    if (!b->members) {
        hits[REACHED_GROUP]++;
        finish(b, JOURNAL_REC_COMMAND_COMMIT);
        return;
    }
    bool restore = b->member == 32 && below(2);
    uint64_t key;
    text *t = &b->after;
    size_t n = make_edit(restore ? EDIT_RESTORE : EDIT_INSERT, w, b->member - 8, t, &key);
    if (!n) return;
    memcpy(lent, w, n);
    CHECK(journal_command_member(b->command, restore ? JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE
                                                     : JOURNAL_REC_COMMAND_INSERT, n) == JOURNAL_OK);
    if (key) b->refers[b->references++] = key;
    b->members--;
}

static void abandon(buffer *b)
{
    if (!b->command) return;
    journal_command_abort(b->command);
    live_objects--;
    command_over(b);
}

/* ---- controls ------------------------------------------------------------ */
/* A control paid by from, or by free capacity. True when it was issued. */
static bool control(journal_record_type type, uint64_t owner, const uint8_t *p, size_t n, promise *from)
{
    journal_request *q = NULL;
    journal_record rec = {.type = type, .owner = owner, .payload = p, .payload_len = n};
    journal_err want = from ? lost ? JOURNAL_IO : held_bytes ? JOURNAL_WAIT : JOURNAL_OK
                            : admitted(32 + n, 1, 1);
    paying = from;
    CHECK(journal_append(r.j, &rec, &q) == want);
    paying = NULL;
    doing.type = JOURNAL_REC_PAD;
    if (want != JOURNAL_OK) return false;
    int i = issued(q);
    if (held_bytes) held_request = i;
    return true;
}

static journal_generation declared(uint64_t key, uint64_t inode, size_t size)
{
    return (journal_generation){.key = key, .identity = {.volume = 1, .index_low = inode, .size = size},
                                .prefix_len = size < 4096 ? (uint32_t)size : 4096,
                                .location = (const uint8_t *)PATH, .location_len = PATH_BYTES};
}

/* Opens or reloads a buffer. A save or an open command excludes a reload. */
static void load(buffer *b)
{
    if (b->command || last_key > KEYS - 10) return;
    for (size_t i = 0; i < SAVES; i++)
        if (saves[i].on && saves[i].of == b) return;
    uint64_t inode = 1 + below(7), key = UINT64_MAX, known = source_of[inode];
    journal_generation g = declared(0, inode, inode * 31);
    journal_request *q = NULL;
    journal_err want = JOURNAL_OK;
    if (!known) {
        want = admitted(DECLARATION_BYTES, 1, 1);
        doing.type = JOURNAL_REC_GENERATION;
        doing.key = last_key + 1;
    } else if (held_bytes && pending.type == JOURNAL_REC_GENERATION && pending.key == known) {
        want = JOURNAL_WAIT; /* its declaration is the held record */
    }
    CHECK(journal_source_key(r.j, &g, &key, &q) == want);
    doing.type = JOURNAL_REC_PAD;
    if (want != JOURNAL_OK) {
        CHECK(key == UINT64_MAX && q == NULL);
        return;
    }
    CHECK(key == (known ? known : ++last_key) && (q == NULL) == (known != 0));
    if (!known) {
        source_of[inode] = key;
        returned[key] = true;
        content[key].n = inode * 31;
        for (size_t i = 0; i < content[key].n; i++) content[key].b[i] = (uint8_t)('0' + i * inode % 10);
        int i = issued(q);
        if (held_bytes) held_request = i;
    }
    if (!usable()) return;
    uint8_t p[16];
    size_t n = 0;
    journal_base v = {.generation_key = key, .content_id = 1};
    CHECK(journal_base_encode(p, sizeof p, &n, &v) == JOURNAL_CODEC_OK);
    bool reload = b->boundary != 0;
    bool under = newest(b) && !newest(b)->committed;
    doing = (effect){.type = JOURNAL_REC_BASE, .of = b, .key = key};
    doing.t = content[key];
    if (!control(JOURNAL_REC_BASE, b->id, p, n, NULL)) return;
    b->ram = content[key];
    hits[reload ? REACHED_RELOAD : REACHED_LOAD]++;
    hits[REACHED_RELOAD_UNDER_CHECKPOINT] += under;
}

static journal_target target_named(int number)
{
    return (journal_target){.binding = JOURNAL_TARGET_BOUND,
                            .path = (const uint8_t *)(number == 1 ? "/t1" : "/t2"), .path_len = 3};
}

static void target(buffer *b)
{
    uint8_t p[128];
    size_t n = 0;
    journal_target t = target_named(1 + (int)below(2));
    CHECK(journal_target_encode(p, sizeof p, &n, &t) == JOURNAL_CODEC_OK);
    (void)control(JOURNAL_REC_TARGET, b->id, p, n, NULL);
}

/* ---- checkpoints --------------------------------------------------------- */
static void checkpoint(buffer *b, uint64_t saved_id, int number)
{
    instance *old = newest(b), *c = instances;
    if (old && (old->committed || old->revoked)) old = NULL;
    while (c->on) c++; /* four live ones and few retiring: never all */
    journal_checkpoint_goal goal = {.current_id = 1, .saved_id = saved_id};
    if (below(2) && b->boundary) goal.minimum = (journal_position){epoch, b->boundary, 0};
    journal_target t = target_named(number);
    /* (P) Section 6: a target of 32 + 60 + 3 B, slices of 40 + 4,056 B, and
     * BEGIN, descriptor and COMMIT of 32 + 68 + 32 B. */
    uint64_t extra = number ? 95 : 0;
    uint64_t slices = (b->visible.n + JOURNAL_LITERAL_LIMIT - 1) / JOURNAL_LITERAL_LIMIT;
    promise cost = {b->visible.n + 40 * slices + 132 + extra, slices + 3 + (number != 0)};
    bool stale = old && (b->decided > old->begin || (old->restated && b->bound > old->begin));
    bool other = old && (old->saved_id != saved_id ||
                         (number && (number != old->target || b->bound > old->begin)));
    bool may_join = old && !stale && !other && goal.minimum.sequence <= old->covered &&
                    b->by_reference <= old->covered;
    bool room = fits(cost.bytes, cost.sequences, 1), was_lost = lost;
    piece_tree *tree;
    piece_snapshot *snap;
    CHECK(piece_open_copy(reserve, b->visible.b, b->visible.n, &tree) == PIECE_OK);
    CHECK(piece_snapshot_take(tree, &snap) == PIECE_OK);
    journal_request *q = NULL;
    *c = (instance){.on = true, .of = b, .cost = cost, .covered = b->boundary, .saved_id = saved_id,
                    .target = number};
    starting = c;
    journal_err e = journal_checkpoint_request(r.j, b->id, snap, goal, number ? &t : NULL, NULL, NULL, &q);
    starting = NULL;
    piece_snapshot_release(snap);
    piece_close(tree);
    CHECK((e == JOURNAL_OK) == (q != NULL));
    if (e == JOURNAL_OK && old && q == objects[old->request].q) {
        CHECK(may_join);
        c->on = false;
        objects[old->request].handles++;
        keep(old->request);
        hits[REACHED_JOIN]++;
        return;
    }
    /* Every new instance is caused: a satisfying one is reused. */
    CHECK(!may_join || held_bytes || was_lost);
    /* A held TARGET has decided nothing yet. */
    if (old && other && (!held_bytes || old->saved_id != saved_id || (number && number != old->target)))
        old->revoked = true;
    if (e == JOURNAL_OK) {
        c->request = object_new(q);
        keep(c->request);
        b->checkpoint = (int)(c - instances);
        hits[REACHED_CHECKPOINT]++;
        hits[REACHED_REPLACEMENT] += old != NULL;
    } else {
        c->on = false;
    }
    bool old_paid = old && (stale || other);
    int was = old ? old->request : -1;
    settle(); /* the old instance may have returned its claim before the new one was asked for */
    if (was_lost) CHECK(e == JOURNAL_IO);
    else if (e == JOURNAL_WAIT) CHECK(held_bytes);
    else if (e == JOURNAL_LIMIT) {
        CHECK(!held_bytes && !fits(cost.bytes, cost.sequences, 1));
        refuse(cost.bytes, cost.sequences, 1);
    }
    else CHECK(e == JOURNAL_OK && (room || (old_paid && objects[was].done)));
}

/* ---- barriers ------------------------------------------------------------ */
static void sync_to(saving *payer, journal_position through)
{
    bool safe = through.file_end <= durable;
    bool terminal = payer && payer->terminal_end && through.file_end >= payer->terminal_end;
    unsigned kept_back = terminal ? 0 : 1;
    bool credit = payer && payer->step >= 1;
    bool seal_free = !safe && fits(SEAL, 0, 0);
    bool seal_credit = !safe && !seal_free && credit && payer->seals > kept_back;
    bool slot_free = fits(0, 0, 1);
    bool slot_credit = !slot_free && credit && payer->slots > kept_back;
    journal_err want = lost ? JOURNAL_IO
                       : !through.image_epoch ? JOURNAL_WAIT
                       : (safe || seal_free || seal_credit) && (slot_free || slot_credit) ? JOURNAL_OK
                                                                                          : JOURNAL_LIMIT;
    if (terminal && !payer->terminal_synced && !lost) CHECK(want == JOURNAL_OK);
    journal_request *q = NULL;
    CHECK(journal_sync(r.j, payer ? payer->cut : NULL, through, &q) == want);
    CHECK((want == JOURNAL_OK) == (q != NULL));
    if (want == JOURNAL_LIMIT && !safe && !seal_free && !seal_credit) refused = SEAL;
    hits[REACHED_NO_SAVE_REFUSED] += !payer && want == JOURNAL_LIMIT;
    if (want != JOURNAL_OK) return;
    hits[REACHED_FULL_TABLE] += slot_credit;
    if (terminal) payer->terminal_synced = true;
    if (slot_credit) payer->slots--;
    int i = object_new(q);
    keep(i);
    if (safe) {
        journal_result got = journal_request_result(q);
        CHECK(got.status == JOURNAL_OK && got.publication == JOURNAL_DURABLE);
        object_done(i, got.position);
        return;
    }
    if (seal_credit) payer->seals--;
    hits[seal_credit ? REACHED_CREDIT : REACHED_FREE_BARRIER]++;
    hits[REACHED_LAST_CREDIT] += seal_credit && payer->seals == 0;
    barriers[barrier_count++] = (barrier){.request = i, .need = through.file_end, .seal = SEAL,
                                          .payer = seal_credit ? payer : NULL};
}

/* A random open save; NULL when there is none. */
static saving *any_save(void)
{
    size_t at = below(SAVES);
    for (size_t i = 0; i < SAVES; i++)
        if (saves[(at + i) % SAVES].on) return &saves[(at + i) % SAVES];
    return NULL;
}

/* A barrier of a draft or of any save, for any position somebody holds. */
static void any_sync(void)
{
    journal_position through = {0};
    if (kept_count && below(4)) through = objects[kept[kept_count - 1 - below(kept_count < 10 ? kept_count : 10)]].at;
    else if (!held_bytes && epoch) through = (journal_position){epoch, sequence, end};
    if (through.image_epoch == 0 && below(8)) return;
    sync_to(below(3) ? any_save() : NULL, through);
}

/* ---- saves --------------------------------------------------------------- */
static void save_over(saving *s)
{
    journal_cutoff_release(s->cut);
    for (size_t i = 0; i < barrier_count; i++)
        if (barriers[i].payer == s) barriers[i].payer = NULL;
    s->on = false;
}

static void capture(void)
{
    saving *s = saves;
    while (s < saves + SAVES && s->on) s++;
    buffer *b = &buffers[below(BUFFERS)];
    if (s == saves + SAVES || !b->boundary || last_key > KEYS - 10) return;
    uint64_t key = 0;
    if (last_key && below(4)) key = 1 + below(last_key);
    if (!returned[key]) key = 0;
    /* A save displaces what its caller got from the journal, torn or not. */
    bool embargo = key && allowed[key], refers = false, near = false;
    for (size_t i = 0; embargo && i < BUFFERS; i++) {
        uint64_t low = UINT64_MAX, most = 0;
        for (unsigned k = 0; k < buffers[i].references; k++) {
            uint64_t v = buffers[i].refers[k];
            refers |= v == key;
            low = v < low ? v : low;
            most = v > most ? v : most;
        }
        near |= low <= key && key <= most; /* WAIT is allowed, not required */
    }
    promise close = {DECLARATION_BYTES + FINISHED_BYTES + (embargo ? DECLARATION_BYTES : 0), 2 + embargo};
    uint64_t before = refused;
    journal_err want = admitted(close.bytes + 3 * (uint64_t)SEAL, close.sequences, 5);
    if (usable() && refers) want = JOURNAL_WAIT;
    journal_capture_info info, untouched;
    memset(&info, 0x5a, sizeof info);
    memset(&untouched, 0x5a, sizeof untouched);
    journal_cutoff *cut = NULL;
    s->close = close;
    paying = &s->close;
    journal_err e = journal_capture(r.j, b->id, key, PATH_BYTES, &info, &cut);
    paying = NULL;
    CHECK(e == want || (e == JOURNAL_WAIT && near && usable()));
    if (e == JOURNAL_WAIT) refused = before; /* nothing was claimed */
    hits[REACHED_CAPTURE_WAITS] += usable() && e == JOURNAL_WAIT;
    hits[REACHED_CAPTURE_IN_GAP] += held_bytes && key && !allowed[key];
    if (e != JOURNAL_OK) {
        CHECK(cut == NULL && memcmp(&info, &untouched, sizeof info) == 0);
        return;
    }
    CHECK(info.new_key == ++last_key && info.token == last_key && info.prior_key == b->origin &&
          info.position.sequence == b->boundary);
    if (key) allowed[key] = false;
    *s = (saving){.on = true, .of = b, .cut = cut, .info = info, .close = s->close, .records = 2,
                  .seals = 3, .slots = 3};
    s->snapshot = b->visible;
    content[last_key] = b->visible;
    hits[REACHED_CAPTURE]++;
    unsigned open = 0;
    for (size_t i = 0; i < SAVES; i++) open += saves[i].on && saves[i].step >= 1;
    hits[REACHED_TWO_SAVES] += open >= 2;
}

/* The next record of one save, and often the barrier savectl asks for. */
static void save(void)
{
    saving *s = any_save();
    if (!s) return;
    if (s->step == 3 || (s->step == 0 && below(6) == 0)) {
        if (s->step == 3 && !s->terminal_synced && usable() && below(8)) {
            sync_to(s, (journal_position){epoch, sequence, end});
            return;
        }
        save_over(s);
        return;
    }
    uint8_t p[300];
    size_t n = 0;
    uint64_t key = s->info.new_key;
    journal_save v = {.token = s->info.token};
    journal_record_type type = JOURNAL_REC_SAVE;
    unsigned next = 3;
    if (s->step == 0) {
        v.phase = JOURNAL_SAVE_PREPARED;
        v.prepared.previous_key = s->info.prior_key;
        v.prepared.new_key = key;
        v.prepared.snapshot_sequence = s->info.position.sequence;
        v.prepared.saved_content_id = 1;
        v.prepared.expected_presence = JOURNAL_ABSENT;
        v.prepared.witness = (journal_save_witness){.volume = 1, .index_low = 1000 + key, .size = s->snapshot.n};
        v.prepared.path = (const uint8_t *)PATH;
        v.prepared.path_len = PATH_BYTES;
        next = 1;
    } else if (below(4) == 0) {
        v.phase = JOURNAL_SAVE_CANCELLED;
        doing = (effect){.type = JOURNAL_REC_SAVE, .of = s->of};
    } else if (s->step == 1) {
        type = JOURNAL_REC_GENERATION;
        journal_generation g = declared(key, 1000 + key, s->snapshot.n);
        CHECK(journal_generation_encode(p, sizeof p, &n, &g) == JOURNAL_CODEC_OK);
        next = 2;
    } else {
        v.phase = JOURNAL_SAVE_FINISHED;
        v.finished.installed_key = key;
        v.finished.snapshot_sequence = s->info.position.sequence;
        v.finished.saved_content_id = 1;
        v.finished.path = (const uint8_t *)PATH;
        v.finished.path_len = PATH_BYTES;
        doing = (effect){.type = JOURNAL_REC_SAVE, .of = s->of, .key = key};
    }
    if (type == JOURNAL_REC_SAVE) CHECK(journal_save_encode(p, sizeof p, &n, &v) == JOURNAL_CODEC_OK);
    if (!control(type, type == JOURNAL_REC_SAVE ? s->of->id : 0, p, n, next == 1 ? NULL : &s->close)) return;
    s->step = next;
    if (next != 1) s->records--;
    if (next == 3) {
        s->terminal_end = end;
        returned[key] = v.phase == JOURNAL_SAVE_FINISHED;
        hits[v.phase == JOURNAL_SAVE_FINISHED ? REACHED_FINISHED : REACHED_CANCELLED]++;
    }
    if (next != 2 && below(2)) sync_to(s, objects[kept[kept_count - 1]].at);
}

/* ---- the run ------------------------------------------------------------- */
static void turn(void)
{
    (void)work_mailbox_drain(pool, fixture_route, r.j);
    settle();
    journal_service(r.j);
}

static void mend(void)
{
    if (held_bytes && below(3) == 0) next_tear = (tear)(1 + below(3));
    journal_err e = journal_reconcile(r.j);
    CHECK(e == (held_bytes ? JOURNAL_WAIT : lost ? JOURNAL_IO : JOURNAL_OK));
    if (e == JOURNAL_OK) reconciled();
}

static void let_go(void)
{
    if (!kept_count) return;
    size_t at = below(kept_count);
    int i = kept[at];
    if (!objects[i].done && i != held_request) return; /* the model still reads it */
    object_release(i);
    kept[at] = kept[--kept_count];
}

static void try_close(void)
{
    bool live = live_objects > 0;
    for (size_t i = 0; i < SAVES; i++) live |= saves[i].on;
    if (!live) return; /* it would succeed */
    CHECK(journal_close(r.j) == JOURNAL_WAIT);
    hits[REACHED_CLOSE_REFUSED]++;
}

static void one_call(void)
{
    buffer *b = &buffers[below(BUFFERS)];
    uint64_t dial = below(100);
    if (dial < 14) single(b);
    else if (dial < 34) group(b);
    else if (dial < 37) abandon(b);
    else if (dial < 42) load(b);
    else if (dial < 44) target(b);
    else if (dial < 51) checkpoint(b, below(4) == 0, (int)below(3));
    else if (dial < 53) {
        checkpoint(b, 0, 1);
        checkpoint(b, 1, 2); /* another decision replaces it at once */
    } else if (dial < 59) capture();
    else if (dial < 73) save();
    else if (dial < 80) any_sync();
    else if (dial < 86) turn();
    else if (dial < 89) journal_service(r.j);
    else if (dial < 91) for (int i = 0; i < 8; i++) turn();
    else if (dial < 94) mend();
    else if (dial < 95) judge();
    else if (dial < 96) try_close();
    else let_go();
}

/* Every save past PREPARED ends while one command of another buffer holds all
 * that is free. Two barriers come from its credits, a third is refused, and
 * its terminal's is granted (A37). */
static void end_saves_in_a_full_image(void)
{
    journal_command *ballast = NULL;
    if (usable() && free_bytes() >= 97 && fits(97, 3, 1)) {
        journal_member_claim all = {.count = 1, .framed_bytes = free_bytes() - 64, .largest_frame = 40};
        prober.cost = (promise){all.framed_bytes + 64, 3};
        live_objects++;
        CHECK(journal_command_begin(r.j, prober.id, all, JOURNAL_REC_COMMAND_COMMIT, 0, &ballast) ==
              JOURNAL_OK);
    }
    for (saving *s = saves; s < saves + SAVES; s++) {
        if (!s->on) continue;
        uint8_t p[300];
        size_t n = 0;
        for (int i = 0; i < 3 && usable(); i++) sync_to(s, (journal_position){epoch, sequence, end});
        if (usable() && (s->step == 1 || s->step == 2)) {
            journal_save v = {.phase = JOURNAL_SAVE_CANCELLED, .token = s->info.token};
            CHECK(journal_save_encode(p, sizeof p, &n, &v) == JOURNAL_CODEC_OK);
            doing = (effect){.type = JOURNAL_REC_SAVE, .of = s->of};
            CHECK(control(JOURNAL_REC_SAVE, s->of->id, p, n, &s->close));
            s->step = 3;
            s->records--;
            s->terminal_end = end;
            sync_to(s, (journal_position){epoch, sequence, end});
        }
        save_over(s);
    }
    if (!ballast) return;
    journal_command_abort(ballast);
    live_objects--;
    prober.cost = (promise){0};
}

/* The held key is the only copy of its text, and nobody holds its request. */
static void close_behind_a_held_key(void)
{
    if (!usable() || !fits(41, 1, 1)) return;
    CHECK(live_objects == 0);
    prober.cost = (promise){41, 1};
    next_tear = (tear)(1 + below(3));
    int i = issued(key(&r, prober.id, 0, 'h'));
    held_request = i;
    object_release(i);
    kept_count--;
    CHECK(held_bytes && journal_close(r.j) == JOURNAL_WAIT);
    hits[REACHED_CLOSE_IN_GAP]++;
    CHECK(journal_reconcile(r.j) == JOURNAL_OK);
    settle();
}

static void open_image(void)
{
    /* (P) A capture claims about 12,700 B: none fits, one, two, or many. */
    static const uint64_t limits[] = {700, 13500, 16000, 28000, 45000, UINT64_C(1) << 40};
    uint8_t preamble[JOURNAL_PREAMBLE_BYTES];
    limit = limits[below(6)] + below(500);
    high = below(8) == 0;
    slots = below(3) ? 4 * (uint64_t)OBJECTS : 8 + below(30);
    sequence = high ? UINT64_MAX - 1 - below(60) : 0;
    r = (rig){.pool = pool, .fd = memfd_create("journal", MFD_CLOEXEC)};
    CHECK(r.fd >= 0);
    journal_preamble_encode(preamble, 0, 0);
    CHECK(pwrite(r.fd, preamble, sizeof preamble, 0) == (ssize_t)sizeof preamble);
    os_file file = os_file_from_fd(fcntl(r.fd, F_DUPFD_CLOEXEC, 0));
    journal_writer_start start = {.sequence = sequence, .file_end = sizeof preamble, .byte_limit = limit};
    next_slots = slots;
    CHECK(journal_writer_open(&r.j, &file, &start, pool) == JOURNAL_OK);
    whole_end = end = sizeof preamble;
}

static void run(void)
{
    dice = seed * UINT64_C(0x9E3779B97F4A7C15) | 1;
    for (int i = 0; i < 5; i++) (void)below(2);
    memset(instances, 0, sizeof instances);
    memset(saves, 0, sizeof saves);
    memset(returned, 0, sizeof returned);
    memset(allowed, 0, sizeof allowed);
    memset(source_of, 0, sizeof source_of);
    memset(content, 0, sizeof content);
    memset(buffers, 0, sizeof buffers);
    barrier_count = object_count = live_objects = kept_count = held_bytes = 0;
    durable = last_key = epoch = refused = 0;
    held_request = -1;
    lost = false;
    next_tear = TEAR_NONE;
    refuse_submits = 0;
    doing.type = pending.type = JOURNAL_REC_PAD;
    atomic_store(&sync_fails, false);
    atomic_store(&synced_end, 0);
    open_image();
    atomic_store(&written_end, whole_end);
    for (size_t i = 0; i < BUFFERS; i++) {
        buffers[i].checkpoint = -1;
        CHECK(journal_new_owner(r.j, &buffers[i].id) == JOURNAL_OK);
    }
    prober = (buffer){.checkpoint = -1};
    CHECK(journal_new_owner(r.j, &prober.id) == JOURNAL_OK);
    /* One key tells the image epoch. */
    prober.cost = (promise){41, 1};
    int first = issued(key(&r, prober.id, 0, 'e'));
    CHECK(epoch != 0 && objects[first].done);
    bool torn = below(4) != 0;
    unsigned calls = 50 + (unsigned)below(450);
    for (call = 0; call < calls; call++) {
        if (torn && !held_bytes && below(12) == 0) next_tear = (tear)(1 + below(3));
        if (below(40) == 0) refuse_submits = 1 + (unsigned)below(3);
        if (below(3000) == 0) atomic_store(&sync_fails, true);
        one_call();
        settle();
        probe();
    }
    /* Everything ends, and every promise comes back. */
    next_tear = TEAR_NONE;
    refuse_submits = 0;
    if (held_bytes && journal_reconcile(r.j) == JOURNAL_OK) reconciled();
    settle();
    CHECK(!held_bytes);
    for (size_t i = 0; i < BUFFERS; i++) abandon(&buffers[i]);
    end_saves_in_a_full_image();
    for (unsigned idle = 0;;) {
        size_t open = barrier_count;
        for (size_t i = 0; i < CHECKPOINTS; i++) open += instances[i].on;
        if (!open) break;
        turn();
        settle();
        if (journal_runnable(r.j)) continue;
        os_sleep_ns(20000);
        CHECK(++idle < 500000); /* (P) 10 s without one step */
    }
    hits[REACHED_LOST] += lost;
    probe();
    judge();
    while (kept_count) object_release(kept[--kept_count]);
    close_behind_a_held_key();
    CHECK(live_objects == 0);
    uint64_t requests;
    promise rest = promised(&requests);
    CHECK(!rest.bytes && !rest.sequences && !requests);
    CHECK(journal_close(r.j) == JOURNAL_OK);
    close(r.fd);
}

int main(int argc, char **argv)
{
    uint64_t first = argc > 1 ? strtoull(argv[1], NULL, 10) : 1;
    uint64_t count = argc > 2 ? strtoull(argv[2], NULL, 10) : argc > 1 ? 1 : SEEDS;
    pool = fixture_pool();
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    for (seed = first; seed < first + count; seed++) {
        run();
        CHECK(total_bytes <= CAP_BYTES);
    }
    if (argc == 1)
        for (size_t i = 0; i < REACHED_COUNT; i++)
            if (!hits[i]) {
                fprintf(stderr, "journal_ledger_test: the seeds never reached state %zu\n", i);
                return 1;
            }
    printf("journal_ledger_test: %" PRIu64 " seeds, %" PRIu64 " KiB in memory\n", count, total_bytes / 1024);
    if (argc > 1)
        for (size_t i = 0; i < REACHED_COUNT; i++) printf(" %zu:%" PRIu64, i, hits[i]);
    if (argc > 1) printf("\n");
    return 0;
}
