/* L2 journal writer (A28, A35; docs/decisions/v2-0fv.28.md). The UI thread
 * owns everything here except a job lent to a worker, from its submission to
 * the delivery that names it. Every record of the named image goes through
 * issue() and its bytes through write_frame(): one record, one attempt. */
#include "journal/rotate.h"
#include "trace/trace.h"

#include <string.h>

/* ---- sizes ---- */

/* (P) The most entries a TABS record can name (journal.h section 6): no
 * session image can carry more buffers. Sources, live commands and cutoffs
 * share the bound: each belongs to a buffer. Storage is reserved address
 * space, backed on first touch. */
#define OWNERS_MAX (((size_t)JOURNAL_MAX_RECORD_BYTES - 40u) / JOURNAL_TABS_ENTRY_BYTES)
/* (P) Per buffer a command, a checkpoint, a control record and a barrier. */
#define REQUESTS_MAX (4u * OWNERS_MAX)
/* (P) A payload window holds what one wire page leaves beside the header. */
#define WINDOW_BYTES (JOURNAL_PAGE_BYTES - JOURNAL_HEADER_BYTES)
/* (G) One worker job reads one piece chunk of text: a page-sized literal per
 * wire page of it (P: 65,536 / 4,096 = 16). Bounds the memory a checkpoint
 * lends and the work a superseded one still finishes. */
#define BATCH (PIECE_CHUNK / JOURNAL_PAGE_BYTES)
/* (P) d + P with d just under the header (section 4). */
#define PAD_MAX (JOURNAL_PAGE_BYTES + JOURNAL_HEADER_BYTES - 1u)
#define TARGET_MAX (60u + JOURNAL_PATH_MAX_BYTES)       /* (P) section 6 */
#define GENERATION_MAX (72u + JOURNAL_PATH_MAX_BYTES)   /* (P) section 6 */
/* (P) A37: PREPARED, a conflict checkpoint, the terminal. */
#define BARRIERS 3u
#define JOURNAL_MAIL UINT32_C(0x4a524e4c)               /* "JRNL" */

/* ---- the ledger ----
 * Capacity promised and not yet spent. Free capacity is what the limits leave
 * after the image and every promise, so a promise can always be kept. */
typedef struct claim {
    uint64_t bytes, sequences;
    size_t requests;
} claim;

struct journal_request {
    journal *j;
    uint32_t refs;          /* the caller's and the pending effect's */
    journal_result result;
    /* a barrier waiting in journal.syncs */
    uint64_t required_end;
    claim seal;
    journal_cutoff *payer;  /* whose credit seal is; NULL: free capacity */
    journal_request *next;
    journal_recovery *recovery; /* the recovery request's items */
    candidate *blocked;         /* a rotation request's, if a buffer stopped it */
};

/* What the image that serves says of a buffer. FORGOTTEN: TABS had left it out,
 * and rotation left its text behind; a command would start from the empty text. */
typedef enum owner_text { TEXT_NONE, TEXT_HELD, TEXT_FORGOTTEN } owner_text;
/* Ordered by id: ids are allocated upward and never retired. */
typedef struct owner {
    uint64_t id;
    journal_position boundary;      /* last complete text boundary */
    uint64_t by_reference;          /* last boundary that needs a source */
    uint64_t binding, saved;        /* last independent decisions; a BASE decides saved anew */
    uint64_t origin_key;
    owner_text text;
    struct journal_command *command;
    struct checkpoint *checkpoint;  /* the producer with write authority */
} owner;

struct journal_command {
    journal *j;
    owner *who;
    claim claim;
    uint64_t members, member_bytes; /* unconsumed */
    size_t largest;                 /* payload of the largest funded frame */
    journal_record_type final_type;
    size_t final_len;
    /* Every generation referred to lies in this range; empty when low > high. */
    uint64_t low, high;
    journal_request *request;
    journal_command *prev, *next;
    uint8_t window[WINDOW_BYTES];
};

/* The producer's one axis: whose move it is and what it writes next. */
typedef enum checkpoint_state {
    CHECKPOINT_DESCRIPTOR,  /* ready */
    CHECKPOINT_UNSUBMITTED, /* the pool refused the next batch */
    CHECKPOINT_READING,     /* a worker holds the batch */
    CHECKPOINT_SLICES,      /* ready */
    CHECKPOINT_TARGET,      /* ready */
    CHECKPOINT_COMMIT,      /* ready */
    CHECKPOINT_REVOKED      /* authority gone, a worker still holds the batch */
} checkpoint_state;

typedef struct checkpoint {
    journal *j;
    owner *who;
    checkpoint_state state;
    journal_err ending;             /* REVOKED: the status to report */
    journal_request *request;
    claim claim;
    struct checkpoint *prev, *next; /* service order, authorized only */
    uint64_t begin;
    journal_checkpoint descriptor;
    size_t target_len;              /* 0: none, or omitted as obsolete */
    size_t next_slice;
    /* the job */
    piece_snapshot *text;
    piece_validate_fn validate;
    void *ctx;
    job_phase phase;
    uint64_t offset;                /* of the batch in the text */
    size_t slices;
    bool trusted;                   /* worker's verdict on the source */
    uint8_t target[TARGET_MAX];
    uint8_t batch[BATCH][WINDOW_BYTES];
} checkpoint;

typedef enum cutoff_phase {
    CUTOFF_CAPTURED, CUTOFF_PREPARED, CUTOFF_DECLARED, CUTOFF_TERMINAL
} cutoff_phase;
struct journal_cutoff {
    journal *j;
    owner *who;
    cutoff_phase phase;
    uint64_t key, token;
    uint64_t sequence;              /* s */
    claim claim;
    uint32_t seals, slots;          /* barriers' PADs and requests left in claim */
    uint64_t terminal_end;          /* of the appended terminal; 0: none yet */
    journal_cutoff *prev, *next;
};

/* A sealed end is final: records that follow a torn PAD or a full pool wait
 * for the next barrier, so one PAD per request is all a seal can cost. */
typedef enum barrier_state {
    BARRIER_IDLE,
    BARRIER_SEALED,     /* submitted.file_end is chosen, no job yet */
    BARRIER_REFUSED,    /* the same, and the pool was full */
    BARRIER_RUNNING
} barrier_state;
typedef struct barrier {
    journal *j;
    os_file file;
    job_phase phase;
    journal_position submitted;
    /* the worker's receipt */
    os_err err;
    os_identity inode;
} barrier;

/* The frame in journal.frame and what its complete write means. */
typedef struct effect {
    journal_record_type type;
    owner *who;
    size_t length;
    journal_position at;
    bool by_reference;
    journal_request *request;
} effect;
/* PENDING: recovery has not handed over the image yet. */
typedef enum image_state { IMAGE_PENDING, IMAGE_OPEN } image_state;
/* Two failures that can coexist and are repaired separately. */
typedef enum append_state { APPEND_CLEAR, APPEND_HELD } append_state;
typedef enum writeback_state { WRITEBACK_INTACT, WRITEBACK_LOST } writeback_state;
/* The one image switch there is: a worker builds journal.candidate, the UI
 * renames it over the named image and routes to it, a worker syncs the
 * directory. From BUILT on this order is fixed; before it all can be dropped.
 * A candidate in memory has no name: it serves from BUILT on, and that is all.
 * One out of memory serves last, once its directory is synced: until then the
 * image in memory is the only one that surely holds everything. */
typedef enum switch_state {
    SWITCH_IDLE,
    SWITCH_BUILDING,        /* a worker holds the candidate */
    SWITCH_BUILT,           /* ready to be renamed */
    SWITCH_FAILED,          /* no candidate came of it; to be reported */
    SWITCH_NAME_UNKNOWN,    /* the rename failed, and the name cannot be seen */
    SWITCH_PARENT,          /* the new image has the name, its directory is not synced */
    SWITCH_PARENT_RUNNING,  /* a worker syncs it */
    SWITCH_PARENT_FAILED    /* the same, and the last attempt failed; to be reported */
} switch_state;
/* A file under the journal's name that this session took over whole. Its inode
 * is proof only while it is open: a deleted file's is given out again. */
typedef struct own_file { os_file file; os_identity inode; } own_file;
/* CLOSED: the name is another file's, and that one cannot be kept. */
typedef enum way_back { WAY_OPEN, WAY_CLOSED } way_back;
/* How the last rotation ended, for whoever meets the limit. */
typedef enum rotation_end { ROTATION_FREE, ROTATION_BLOCKED } rotation_end;
/* The job that syncs the directory. */
typedef struct parent_barrier {
    journal *j;
    job_phase phase;
    os_err err;
} parent_barrier;

struct journal {
    base_arena memory;              /* this struct, frame and scratch */
    base_arena owner_table, source_table, locations;
    size_t owners, sources;
    base_pool requests, commands, checkpoints, cutoffs;
    work_pool *pool;
    image_state image_state;
    os_file image;
    os_identity inode;
    os_dir dir;                     /* closed: the image has no name, so no other can take its place */
    char leaf[OS_NAME_MAX];
    switch_state switching;
    image_place place;              /* of image */
    candidate *candidate;           /* BUILDING to NAME_UNKNOWN; out of memory to the end */
    /* While the image is in memory: what the way back may replace. The second is
     * one whose rename could not be seen. */
    own_file ours[2];
    way_back way_back;
    char kept_aside[OS_NAME_MAX];   /* empty: none */
    switch_state fallback;          /* where a failed candidate leaves this: IDLE, or PARENT still owed */
    parent_barrier parent;
    journal_request *rotation;      /* until its image is durable or given up */
    rotation_end last_rotation;
    /* Every position from before image_epoch is this one now: its record, or
     * what the record did, is in the prefix the rotation wrote. */
    journal_position compacted;
    journal_position before;        /* epoch of the rotation before that; durable end of the image it left */
    journal_recovery *recovery;     /* until its request has a result */
    journal_request *recovery_request;
    uint64_t byte_limit, granted;   /* granted: byte_limit at the start */
    uint64_t refused;               /* bytes of the last claim the limit did not admit; 0: none */
    uint64_t generation_high_water, buffer_high_water;
    journal_position end;           /* where the next record goes */
    journal_position durable;
    claim reserved;
    uint8_t *frame, *scratch;
    effect effect;
    append_state append;
    writeback_state writeback;
    barrier_state barrier_state;
    barrier barrier;
    journal_request *syncs;         /* admitted barriers, oldest first */
    journal_command *live_commands;
    journal_cutoff *live_cutoffs;
    checkpoint *ready_first, *ready_last;
    journal_append_cost cost;
};

#define LIST_PUSH(head, n) do { \
        (n)->prev = NULL; \
        (n)->next = (head); \
        if (head) { (head)->prev = (n); } \
        (head) = (n); \
    } while (0)
#define LIST_REMOVE(head, n) do { \
        if ((n)->prev) { (n)->prev->next = (n)->next; } else { (head) = (n)->next; } \
        if ((n)->next) { (n)->next->prev = (n)->prev; } \
    } while (0)

static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static bool claim_take(journal *j, claim *out, claim want)
{
    if (want.sequences > UINT64_MAX - j->end.sequence - j->reserved.sequences ||
        want.requests > j->requests.capacity - j->requests.live - j->reserved.requests) return false;
    if (want.bytes > j->byte_limit - j->end.file_end - j->reserved.bytes) {
        j->refused = want.bytes;
        return false;
    }
    j->reserved.bytes += want.bytes;
    j->reserved.sequences += want.sequences;
    j->reserved.requests += want.requests;
    *out = want;
    return true;
}

static void claim_spend(journal *j, claim *from, claim use)
{
    ASSERT(from->bytes >= use.bytes && from->sequences >= use.sequences &&
           from->requests >= use.requests);
    from->bytes -= use.bytes;
    from->sequences -= use.sequences;
    from->requests -= use.requests;
    j->reserved.bytes -= use.bytes;
    j->reserved.sequences -= use.sequences;
    j->reserved.requests -= use.requests;
}

static void claim_return(journal *j, claim *c) { claim_spend(j, c, *c); }

/* The promise stays, another holder answers for it. */
static void claim_move(claim *to, claim *from, claim part)
{
    ASSERT(from->bytes >= part.bytes && from->requests >= part.requests);
    from->bytes -= part.bytes;
    from->requests -= part.requests;
    to->bytes += part.bytes;
    to->requests += part.requests;
}

/* ---- requests ---- */

static journal_request *request_new(journal *j, claim *from)
{
    claim_spend(j, from, (claim){.requests = 1});
    journal_request *q = base_pool_get(&j->requests);
    ASSERT(q != NULL); /* the ledger counted it */
    *q = (journal_request){.j = j, .refs = 2, .result = {.status = JOURNAL_WAIT}};
    return q;
}

static void candidate_free(candidate *c)
{
    journal_candidate_discard(c);
    if (c->fresh) journal_recovery_free(c->fresh);
    base_arena memory = c->memory; /* holds c itself */
    base_arena_free(&memory);
}

static void request_drop(journal_request *q)
{
    if (--q->refs) return;
    journal *j = q->j;
    if (q->recovery) journal_recovery_free(q->recovery);
    if (q->blocked) candidate_free(q->blocked);
    base_pool_put(&j->requests, q);
}

static void request_finish(journal_request *q, journal_err status, journal_publication publication,
                           journal_position at)
{
    q->result.status = status;
    q->result.publication = publication;
    q->result.position = at;
    request_drop(q);
}

/* A position in the image that serves now. A copy holds the records of the
 * image before at the same places. A rotated one holds what they did. */
static journal_position carried(const journal *j, journal_position at)
{
    if (!at.image_epoch) return at;
    if (at.image_epoch < j->compacted.image_epoch) at = j->compacted;
    at.image_epoch = j->end.image_epoch;
    return at;
}

/* A rotated image becomes durable with its directory. What was durable in the
 * image before is so all the while: whichever of the two a lost machine shows
 * holds it. */
static bool durable_at(const journal *j, journal_position at)
{
    if (carried(j, at).file_end <= j->durable.file_end) return true;
    return at.image_epoch < j->before.image_epoch ||
           (at.image_epoch < j->compacted.image_epoch && at.file_end <= j->before.file_end);
}

journal_result journal_request_result(const journal_request *q)
{
    ASSERT(q != NULL);
    journal_result r = q->result;
    if (r.publication == JOURNAL_VISIBLE && r.status == JOURNAL_OK && durable_at(q->j, r.position))
        r.publication = JOURNAL_DURABLE;
    r.position = carried(q->j, r.position);
    return r;
}

void journal_request_release(journal_request *q)
{
    ASSERT(q != NULL && q->refs > 0);
    if (q->recovery && q == q->j->recovery_request) journal_recovery_abandon(q->recovery);
    request_drop(q);
}

/* ---- owners and sources ---- */

static owner *owner_find(const journal *j, uint64_t id)
{
    owner *all = (owner *)(void *)j->owner_table.base;
    size_t low = 0, high = j->owners;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (all[mid].id < id) low = mid + 1;
        else high = mid;
    }
    return low < j->owners && all[low].id == id ? &all[low] : NULL;
}

static source *source_at(const journal *j, size_t i)
{
    return (source *)(void *)j->source_table.base + i;
}

static source *source_find(const journal *j, uint64_t key)
{
    size_t low = 0, high = j->sources;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (source_at(j, mid)->decl.key < key) low = mid + 1;
        else high = mid;
    }
    return low < j->sources && source_at(j, low)->decl.key == key ? source_at(j, low) : NULL;
}

/* NULL when no key or no entry is left. */
static source *source_new(journal *j, source_state state)
{
    if (j->generation_high_water == UINT64_MAX) return NULL;
    source *s = base_arena_alloc(&j->source_table, sizeof *s, _Alignof(source));
    if (!s) return NULL;
    j->sources++;
    *s = (source){.decl = {.key = ++j->generation_high_water}, .state = state};
    return s;
}

/* Keeps a private copy of the location. The reservation holds the longest
 * path for every entry, so this cannot run out. */
static void source_describe(journal *j, source *s, const journal_generation *g)
{
    uint8_t *path = base_arena_alloc(&j->locations, g->location_len, 1);
    ASSERT(path != NULL);
    memcpy(path, g->location, g->location_len);
    uint64_t key = s->decl.key;
    s->decl = *g;
    s->decl.key = key;
    s->decl.location = path;
}

static bool source_same_file(const journal_generation *a, const journal_generation *b)
{
    return a->identity.volume == b->identity.volume && a->identity.index_low == b->identity.index_low &&
           a->identity.index_high == b->identity.index_high && a->identity.size == b->identity.size &&
           a->prefix_len == b->prefix_len && a->prefix_crc32c == b->prefix_crc32c &&
           a->location_len == b->location_len && memcmp(a->location, b->location, a->location_len) == 0;
}

static bool source_same(const journal_generation *a, const journal_generation *b)
{
    return source_same_file(a, b) && a->identity.mtime_ns == b->identity.mtime_ns &&
           a->identity.ctime_ns == b->identity.ctime_ns;
}

bool journal_range_allowed(const journal *j, uint64_t generation)
{
    ASSERT(j != NULL);
    const source *s = source_find(j, generation);
    return s && s->state == SOURCE_ACTIVE && !(s->decl.flags & JOURNAL_GENERATION_VALUE_ONLY);
}

static void sources_take(journal *j, const journal_known *known)
{
    for (size_t i = 0; i < known->source_count; i++) {
        source *s = base_arena_alloc(&j->source_table, sizeof *s, _Alignof(source));
        ASSERT(s != NULL);
        *s = known->sources[i];
        if (s->decl.location_len) source_describe(j, s, &known->sources[i].decl);
        j->sources++;
    }
}

/* The reader judges a reference again at its command's final record, so an
 * embargo must not pass a live command that already refers to key. */
static bool provisional_reference(const journal *j, uint64_t key)
{
    for (const journal_command *c = j->live_commands; c; c = c->next)
        if (c->low <= key && key <= c->high) return true;
    return false;
}

/* ---- the append ---- */

/* The one place the UI thread writes the named image. */
static bool write_frame(journal *j)
{
    const effect *e = &j->effect;
    size_t done = 0;
    uint64_t start = os_now_ns();
    trace_record_at(start, TRACE_JOURNAL_APPEND_BEGIN, (uint32_t)e->at.sequence);
    os_err err = os_file_pwrite_once(&j->image, j->frame, e->length, e->at.file_end - e->length, &done);
    uint64_t end = os_now_ns();
    trace_record_at(end, TRACE_JOURNAL_APPEND_END, (uint32_t)e->at.sequence);
    if (end - start > JOURNAL_SLOW_APPEND_NS) j->cost.slow++;
    if (end - start > j->cost.longest_ns) j->cost.longest_ns = end - start;
    if (err == OS_OK && done == e->length) return true;
    if (e->request) {
        e->request->result.publication = JOURNAL_POSSIBLE;
        e->request->result.native_error = (int)err;
    }
    return false;
}

static journal_frame effect_frame(const journal *j)
{
    return (journal_frame){.type = j->effect.type, .sequence = j->effect.at.sequence,
                           .buffer_id = j->effect.who ? j->effect.who->id : 0,
                           .payload = j->frame + JOURNAL_HEADER_BYTES,
                           .payload_len = j->effect.length - JOURNAL_HEADER_BYTES,
                           .total_len = j->effect.length};
}

static void publish_source(journal *j)
{
    journal_frame f = effect_frame(j);
    journal_generation g;
    journal_codec_err err = journal_generation_decode(&f, &g);
    ASSERT(err == JOURNAL_CODEC_OK);
    source *s = source_find(j, g.key);
    switch (s->state) {
    case SOURCE_CLAIMED: s->state = SOURCE_STAGED; break;
    case SOURCE_DECLARING: s->state = SOURCE_ACTIVE; break;
    case SOURCE_STAGED:
    case SOURCE_ACTIVE:
    case SOURCE_ABANDONED: break;
    }
}

static void publish_save(journal *j)
{
    journal_frame f = effect_frame(j);
    owner *who = j->effect.who;
    journal_save save;
    journal_codec_err err = journal_save_decode(&f, &save);
    ASSERT(err == JOURNAL_CODEC_OK);
    switch (save.phase) {
    case JOURNAL_SAVE_PREPARED: return;
    case JOURNAL_SAVE_FINISHED:
        source_find(j, save.finished.installed_key)->state = SOURCE_ACTIVE;
        who->origin_key = save.finished.installed_key;
        break;
    case JOURNAL_SAVE_CANCELLED: break;
    }
    who->binding = who->saved = f.sequence;
}

/* The record is whole in the image: apply its effect, once. */
static void publish(journal *j)
{
    effect *e = &j->effect;
    switch (e->type) {
    case JOURNAL_REC_GENERATION: publish_source(j); break;
    case JOURNAL_REC_SAVE: publish_save(j); break;
    case JOURNAL_REC_TARGET: e->who->binding = e->at.sequence; break;
    case JOURNAL_REC_BASE: {
        journal_frame f = effect_frame(j);
        journal_base b;
        journal_codec_err err = journal_base_decode(&f, &b);
        ASSERT(err == JOURNAL_CODEC_OK);
        e->who->origin_key = b.generation_key;
        e->who->boundary = e->at;
        e->who->by_reference = e->at.sequence;
        e->who->saved = e->at.sequence; /* the text of every older checkpoint is gone */
        e->who->text = TEXT_HELD;
        break;
    }
    case JOURNAL_REC_INSERT:
    case JOURNAL_REC_DELETE:
    case JOURNAL_REC_RESTORE_BASE_RANGE:
    case JOURNAL_REC_COMMAND_COMMIT:
        e->who->boundary = e->at;
        e->who->text = TEXT_HELD;
        if (e->by_reference) e->who->by_reference = e->at.sequence;
        break;
    case JOURNAL_REC_CHECKPOINT_COMMIT: e->who->text = TEXT_HELD; break;
    case JOURNAL_REC_PAD:
    case JOURNAL_REC_VIEW:
    case JOURNAL_REC_TABS:
    case JOURNAL_REC_COMMAND_BEGIN:
    case JOURNAL_REC_COMMAND_INSERT:
    case JOURNAL_REC_COMMAND_DELETE:
    case JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE:
    case JOURNAL_REC_CHECKPOINT_BEGIN:
    case JOURNAL_REC_CHECKPOINT_BY_VALUE:
    case JOURNAL_REC_CHECKPOINT_INSERT:
    case JOURNAL_REC_CHECKPOINT_TARGET: break;
    }
    if (e->request) request_finish(e->request, JOURNAL_OK, JOURNAL_VISIBLE, e->at);
}

/* Frames the payload at the end of the image and writes it once, spending
 * from. Only here is the global sequence known, so the header and the whole
 * CRC are finalized here (A28 rule 1, write model 2.6). A failed write leaves
 * the frame held; nothing else is issued until journal_reconcile lands it.
 * what carries owner, request and by_reference. */
static void issue(journal *j, claim *from, journal_record_type type, const uint8_t *payload, size_t n,
                  effect what)
{
    ASSERT(j->append == APPEND_CLEAR);
    bool pad = type == JOURNAL_REC_PAD;
    uint64_t sequence = j->end.sequence + !pad;
    size_t length = 0;
    journal_codec_err err = journal_record_encode(
        j->frame, JOURNAL_MAX_RECORD_BYTES, &length, type, pad ? 0 : sequence,
        what.who ? what.who->id : 0, payload, n, j->end.file_end - JOURNAL_PREAMBLE_BYTES);
    ASSERT(err == JOURNAL_CODEC_OK); /* payloads come from validating encoders */
    claim_spend(j, from, (claim){.bytes = length, .sequences = !pad});
    j->end.sequence = sequence;
    j->end.file_end += length;
    what.type = type;
    what.length = length;
    what.at = j->end;
    j->effect = what;
    if (write_frame(j)) publish(j);
    else j->append = APPEND_HELD;
}

/* While a rotation is being built the old image serves as ever. From the
 * rename on, and for a copy from its start, everything waits. */
static bool switch_overtakes(const journal *j)
{
    switch (j->switching) {
    case SWITCH_IDLE: return false;
    case SWITCH_BUILDING:
    case SWITCH_BUILT:
    case SWITCH_FAILED: return j->candidate->kind == CANDIDATE_COPY;
    case SWITCH_NAME_UNKNOWN:
    case SWITCH_PARENT:
    case SWITCH_PARENT_RUNNING:
    case SWITCH_PARENT_FAILED: break;
    }
    return true;
}

/* May a new record be admitted now? After a switch only once the directory is
 * synced: until then a lost machine may show either image, so neither may hold
 * a record that the other lacks. */
static journal_err admission(const journal *j)
{
    switch (j->writeback) {
    case WRITEBACK_LOST: return JOURNAL_IO;
    case WRITEBACK_INTACT: break;
    }
    if (switch_overtakes(j)) return JOURNAL_WAIT;
    switch (j->append) {
    case APPEND_HELD: return JOURNAL_WAIT;
    case APPEND_CLEAR: break;
    }
    switch (j->image_state) {
    case IMAGE_PENDING: return JOURNAL_WAIT;
    case IMAGE_OPEN: break;
    }
    return JOURNAL_OK;
}

/* The owner's boundary and decisions move when a record is whole. Until a held
 * one of its own lands they may be out of date, and nothing may rest on them.
 * Every other reader of that state comes after admission. */
static bool record_held(const journal *j, const owner *who)
{
    return j->append == APPEND_HELD && j->effect.who == who;
}

journal_condition journal_state(const journal *j)
{
    ASSERT(j != NULL);
    if (j->writeback == WRITEBACK_LOST) return JOURNAL_WRITEBACK_LOST;
    if (j->switching == SWITCH_NAME_UNKNOWN) return JOURNAL_NAME_UNCERTAIN;
    if (j->append == APPEND_HELD) return JOURNAL_GAP;
    if (j->image_state == IMAGE_PENDING) return JOURNAL_RECOVERING;
    if (!switch_overtakes(j)) return JOURNAL_HEALTHY;
    switch (j->switching) {
    case SWITCH_IDLE: break;
    case SWITCH_BUILDING:
    case SWITCH_BUILT:
    case SWITCH_FAILED:
    case SWITCH_NAME_UNKNOWN: return JOURNAL_RECOVERING;
    case SWITCH_PARENT:
    case SWITCH_PARENT_RUNNING:
    case SWITCH_PARENT_FAILED: return JOURNAL_PARENT_PENDING;
    }
    return JOURNAL_HEALTHY;
}

/* ---- jobs ---- */

typedef enum mail_kind { MAIL_BARRIER, MAIL_CHECKPOINT, MAIL_CANDIDATE, MAIL_PARENT } mail_kind;
typedef struct mail {
    journal *j;
    struct checkpoint *p;           /* CHECKPOINT */
    mail_kind kind;
} mail;
_Static_assert(sizeof(mail) <= WORK_MSG_DATA, "a delivery fits its message");

/* The last touch of the job on success; a refused delivery comes back here. */
static void deliver(work_ctx *w, job_phase *phase, mail what)
{
    work_msg m = {.kind = JOURNAL_MAIL, .generation = w->generation};
    memcpy(m.data, &what, sizeof what);
    *phase = JOB_DELIVER;
    if (!work_publish(w, &m)) (void)work_continue(w);
}

static bool submit(journal *j, void (*fn)(work_ctx *), void *arg)
{
    return work_submit(j->pool, (work_job){.fn = fn, .arg = arg, .generation = JOURNAL_MAIL,
                                           .cls = WORK_BULK}).epoch != 0;
}

/* ---- the switch of images (docs/decisions/v2-0fv.30.md) ---- */

static void build_candidate(work_ctx *w)
{
    candidate *c = w->arg;
    if (c->phase == JOB_RUN && c->kind == CANDIDATE_COPY) journal_candidate_copy(c);
    else if (c->phase == JOB_RUN) journal_candidate_compact(c, w);
    deliver(w, &c->phase, (mail){.j = c->j, .kind = MAIL_CANDIDATE});
}

static void sync_parent(work_ctx *w)
{
    parent_barrier *b = w->arg;
    if (b->phase == JOB_RUN) b->err = os_dir_sync(&b->j->dir);
    deliver(w, &b->phase, (mail){.j = b->j, .kind = MAIL_PARENT});
}

static void candidate_drop(journal *j)
{
    if (j->candidate) candidate_free(j->candidate);
    j->candidate = NULL;
}

/* Lends the image as it stands, with the frame it may miss, to a worker. WAIT
 * with switching as it was: the pool was full. */
static journal_err switch_begin(journal *j, candidate_kind kind, image_place to, uint64_t room)
{
    base_arena memory = {0};
    if (base_arena_init(&memory, sizeof(candidate) + CANDIDATE_WINDOW)) return JOURNAL_NOMEM;
    candidate *c = base_arena_alloc(&memory, sizeof *c + CANDIDATE_WINDOW, _Alignof(candidate));
    c->memory = memory;
    c->j = j;
    c->kind = kind;
    c->phase = JOB_RUN;
    c->to = to;
    c->room = room;
    c->from = j->image;
    c->dir = &j->dir;
    c->leaf = j->leaf;
    c->end = j->end;
    c->generation_high_water = j->generation_high_water;
    c->buffer_high_water = j->buffer_high_water;
    if (j->append == APPEND_HELD) {
        c->held = j->frame;
        c->held_length = j->effect.length;
    }
    c->file = (os_file)OS_FILE_INIT;
    j->candidate = c;
    j->switching = SWITCH_BUILDING;
    if (!submit(j, build_candidate, c)) {
        candidate_drop(j);
        j->switching = j->fallback;
    }
    return JOURNAL_WAIT;
}

static void publish(journal *j);
static void serve_syncs(journal *j, os_err err);
static void sources_take(journal *j, const journal_known *known);

/* The worker read its image as a start would, so the tables are those a start
 * would make. Nothing refers to them now: no save, command or checkpoint. */
static void rotation_route(journal *j, const candidate *c)
{
    const journal_known *known = &c->fresh->known;
    j->before = (journal_position){.image_epoch = j->compacted.image_epoch, .file_end = j->durable.file_end};
    j->end = (journal_position){j->end.image_epoch + 1, c->last_sequence, c->file_end};
    j->compacted = j->end;
    j->durable = (journal_position){.image_epoch = j->end.image_epoch};
    for (size_t i = 0; i < j->owners; i++) {
        owner *who = (owner *)(void *)j->owner_table.base + i;
        const journal_known_owner *k = journal_find(known->owners, known->owner_count, sizeof *k, who->id);
        owner_text text = k && k->text ? TEXT_HELD : who->text == TEXT_NONE ? TEXT_NONE : TEXT_FORGOTTEN;
        *who = (owner){.id = who->id, .origin_key = who->origin_key, .text = text};
        if (k) who->boundary = k->boundary;
        who->boundary.image_epoch = j->end.image_epoch;
    }
    j->sources = 0;
    base_arena_reset_to_mark(&j->source_table, 0);
    base_arena_reset_to_mark(&j->locations, 0);
    sources_take(j, known);
    uint64_t left = (uint64_t)INT64_MAX - j->end.file_end;
    j->byte_limit = j->end.file_end + (j->granted < left ? j->granted : left);
    j->refused = 0;
    j->last_rotation = ROTATION_FREE;
    j->rotation->result.publication = JOURNAL_VISIBLE;
    j->rotation->result.position = j->end;
    candidate_drop(j);
    j->switching = SWITCH_PARENT;
}

/* The image was whole and sealed before it served, and nothing can take it
 * away now: every record in it counts. */
static void switch_settled(journal *j)
{
    j->switching = j->fallback = SWITCH_IDLE;
    j->durable = j->end;
    if (j->rotation) request_finish(j->rotation, JOURNAL_OK, JOURNAL_DURABLE, j->end);
    j->rotation = NULL;
    serve_syncs(j, OS_OK);
}

static void own_drop(own_file *own)
{
    os_file_close(&own->file);
    own->inode = (os_identity){0};
}

/* Takes *from over. One that cannot be identified is not ours. */
static void own_take(own_file *own, os_file *from)
{
    os_stat st;
    own_drop(own);
    own->file = *from;
    *from = (os_file)OS_FILE_INIT;
    if (os_file_is_open(&own->file) && os_file_stat(&own->file, &st) == OS_OK) own->inode = st.id;
    else own_drop(own);
}

/* May the file under the name be replaced? Yes if there is none. What is ours
 * and has the name no more is given up: a deleted file would keep its room. */
static os_err own_look(journal *j, bool *yes)
{
    os_stat st;
    os_err e = os_stat_at(&j->dir, j->leaf, OS_STAT_NOFOLLOW, &st);
    if (e != OS_OK && e != OS_E_NOENT) return e;
    for (int i = 0; i < 2; i++)
        if (e == OS_E_NOENT || !os_identity_equal(&st.id, &j->ours[i].inode)) own_drop(&j->ours[i]);
    *yes = e == OS_E_NOENT || os_file_is_open(&j->ours[0].file) || os_file_is_open(&j->ours[1].file);
    return OS_OK;
}

/* The candidate has the name, or needs none: everything goes to it now. */
static void switch_route(journal *j)
{
    candidate *c = j->candidate;
    bool settled = c->to == IMAGE_IN_MEMORY || j->place == IMAGE_IN_MEMORY; /* no name, or one that is synced */
    if (c->to == IMAGE_ON_DISK) {
        own_drop(&j->ours[0]);
        own_drop(&j->ours[1]);
    } else if (j->place == IMAGE_ON_DISK) {
        own_take(&j->ours[0], &j->image);
    }
    os_file_close(&j->image);
    j->image = c->file;
    c->file = (os_file)OS_FILE_INIT;
    c->named = false;
    j->inode = c->inode;
    if (c->kind == CANDIDATE_COMPACT) {
        rotation_route(j, c);
        return;
    }
    j->end.image_epoch++;
    j->end.file_end = c->file_end;
    j->durable.image_epoch = j->end.image_epoch;
    for (size_t i = 0; i < j->owners; i++) {
        owner *who = (owner *)(void *)j->owner_table.base + i;
        who->boundary = carried(j, who->boundary);
    }
    /* The seal may have taken bytes that were promised. */
    uint64_t promised = j->end.file_end + j->reserved.bytes;
    if (j->byte_limit < promised) j->byte_limit = promised;
    j->writeback = WRITEBACK_INTACT;
    if (j->append == APPEND_HELD) { /* the candidate has the frame */
        j->append = APPEND_CLEAR;
        j->effect.at = carried(j, j->effect.at);
        publish(j);
    }
    /* A sealed end that never went out was one of the image before. */
    ASSERT(j->barrier_state != BARRIER_RUNNING);
    j->barrier_state = BARRIER_IDLE;
    j->place = c->to;
    candidate_drop(j);
    if (settled) switch_settled(j);
    else j->switching = SWITCH_PARENT;
}

/* The rotation is over without a new image; the old one never stopped. */
static void rotation_give_up(journal *j, journal_err why)
{
    journal_request *q = j->rotation;
    j->rotation = NULL;
    j->switching = SWITCH_IDLE;
    j->last_rotation = why == JOURNAL_SOURCE ? ROTATION_BLOCKED : ROTATION_FREE;
    q->result.native_error = (int)j->candidate->err;
    if (why == JOURNAL_SOURCE) {
        q->blocked = j->candidate;
        j->candidate = NULL;
    }
    candidate_drop(j);
    request_finish(q, why, JOURNAL_ABSENT_EFFECT, (journal_position){0});
}

/* Is the image still the one the candidate was made of, with nothing open and
 * nothing owed to a barrier of it? */
static bool rotation_matches(const journal *j)
{
    const candidate *c = j->candidate;
    return j->append == APPEND_CLEAR && j->writeback == WRITEBACK_INTACT &&
           j->end.image_epoch == c->end.image_epoch && j->end.sequence == c->end.sequence &&
           j->end.file_end == c->end.file_end && j->generation_high_water == c->generation_high_water &&
           j->buffer_high_water == c->buffer_high_water && !j->live_commands && !j->live_cutoffs &&
           !j->checkpoints.live && !j->syncs && j->barrier_state == BARRIER_IDLE;
}

/* After a rename that reported an error: which image has the name? */
static void switch_look(journal *j)
{
    os_stat st;
    os_err e = os_stat_at(&j->dir, j->leaf, OS_STAT_NOFOLLOW, &st);
    if (e == OS_OK && os_identity_equal(&st.id, &j->candidate->inode)) switch_route(j);
    else j->switching = e == OS_OK || e == OS_E_NOENT ? SWITCH_FAILED : SWITCH_NAME_UNKNOWN;
    if (j->switching == SWITCH_FAILED) j->candidate->verdict = JOURNAL_IO;
}

/* An image out of memory gets its name, and the one in memory serves until the
 * directory is synced. Whatever comes of it, that one can go on: under the name
 * is then a true earlier state, or a file that was never this session's. */
static void switch_return(journal *j)
{
    char name[OS_NAME_MAX];
    candidate *c = j->candidate;
    bool replace = false;
    c->err = own_look(j, &replace);
    if (c->err == OS_OK && !replace) {
        c->err = journal_candidate_exchange(&j->dir, j->leaf, &c->inode, j->kept_aside);
        if (c->err != OS_OK) j->way_back = WAY_CLOSED;
    } else if (c->err == OS_OK) {
        os_stat st = {0};
        journal_candidate_name(j->leaf, c->kind, name);
        c->err = os_rename_at(&j->dir, name, &j->dir, j->leaf, OS_RENAME_REPLACE);
        os_err seen = c->err == OS_OK ? OS_OK : os_stat_at(&j->dir, j->leaf, OS_STAT_NOFOLLOW, &st);
        if (seen != OS_OK) {
            if (!os_file_is_open(&j->ours[0].file)) own_take(&j->ours[0], &j->ours[1].file);
            own_take(&j->ours[1], &c->file);
        } else if (os_identity_equal(&st.id, &c->inode)) c->err = OS_OK;
    }
    j->switching = c->err == OS_OK ? SWITCH_PARENT : SWITCH_FAILED;
}

static void switch_rename(journal *j)
{
    char name[OS_NAME_MAX];
    if (j->candidate->to == IMAGE_IN_MEMORY) {
        switch_route(j);
        return;
    }
    if (j->place == IMAGE_IN_MEMORY) {
        switch_return(j);
        return;
    }
    journal_candidate_name(j->leaf, j->candidate->kind, name);
    j->candidate->err = os_rename_at(&j->dir, name, &j->dir, j->leaf, OS_RENAME_REPLACE);
    if (j->candidate->err == OS_OK) switch_route(j);
    else switch_look(j);
}

static void switch_step(journal *j)
{
    switch (j->switching) {
    case SWITCH_IDLE:
    case SWITCH_BUILDING:
    case SWITCH_NAME_UNKNOWN:
    case SWITCH_PARENT_RUNNING:
    case SWITCH_PARENT_FAILED: return;
    case SWITCH_FAILED: /* a copy's caller hears of it from reconcile */
        if (j->candidate->kind == CANDIDATE_COMPACT) rotation_give_up(j, j->candidate->verdict);
        return;
    case SWITCH_BUILT:
        if (j->candidate->kind == CANDIDATE_COMPACT && !rotation_matches(j)) rotation_give_up(j, JOURNAL_SUPERSEDED);
        else switch_rename(j);
        return;
    case SWITCH_PARENT:
        j->parent = (parent_barrier){.j = j, .phase = JOB_RUN};
        j->switching = SWITCH_PARENT_RUNNING; /* before the submit: the worker may answer at once */
        if (!submit(j, sync_parent, &j->parent)) j->switching = SWITCH_PARENT;
        return;
    }
}

static journal_err switch_failed(journal *j)
{
    const candidate *c = j->candidate;
    /* A machine that counts its memory strictly answers a write there NOSPC. */
    bool memory = c->to == IMAGE_IN_MEMORY && (c->err == OS_E_NOMEM || c->err == OS_E_NOSPC);
    bool closed = c->to == IMAGE_ON_DISK && j->way_back == WAY_CLOSED, no_room = c->no_room;
    candidate_drop(j);
    j->switching = j->fallback;
    if (closed) return JOURNAL_DAMAGED;
    if (no_room) return JOURNAL_LIMIT;
    return memory ? JOURNAL_NOMEM : JOURNAL_IO;
}

/* What a failed attempt reports it reports once; the next call tries again. */
static journal_err switch_drive(journal *j)
{
    switch (j->switching) {
    case SWITCH_IDLE: return switch_begin(j, CANDIDATE_COPY, j->place, 0); /* a repair stays where the image is */
    case SWITCH_FAILED: return switch_failed(j);
    case SWITCH_NAME_UNKNOWN:
        switch_look(j);
        return j->switching == SWITCH_NAME_UNKNOWN ? JOURNAL_IO : JOURNAL_WAIT;
    case SWITCH_PARENT_FAILED:
        j->switching = SWITCH_PARENT;
        return JOURNAL_IO;
    case SWITCH_BUILDING:
    case SWITCH_BUILT:
    case SWITCH_PARENT:
    case SWITCH_PARENT_RUNNING: break;
    }
    return JOURNAL_WAIT;
}

/* The image is at its limit and cannot be replaced by a smaller one now: what
 * is open pins it, it is in memory, or rotation just said that a buffer cannot
 * be carried. The limit is only a number, so it gives way by the claim it
 * refused. */
static journal_err make_room(journal *j)
{
    bool pinned = j->live_cutoffs || j->live_commands || j->place == IMAGE_IN_MEMORY || j->last_rotation == ROTATION_BLOCKED;
    if (!j->refused || !pinned) return JOURNAL_OK;
    uint64_t taken = j->end.file_end + j->reserved.bytes;
    if (j->refused > (uint64_t)INT64_MAX - taken) return JOURNAL_LIMIT;
    if (j->byte_limit < taken + j->refused) j->byte_limit = taken + j->refused;
    j->refused = 0;
    return JOURNAL_OK;
}

journal_err journal_reconcile(journal *j)
{
    ASSERT(j != NULL);
    bool lost = j->writeback == WRITEBACK_LOST && (j->place == IMAGE_IN_MEMORY || os_dir_is_open(&j->dir));
    if (lost && j->switching != SWITCH_IDLE && !switch_overtakes(j)) return JOURNAL_WAIT; /* service ends the rotation */
    if (lost || switch_overtakes(j)) return switch_drive(j);
    if (j->append == APPEND_HELD) {
        if (!write_frame(j)) return JOURNAL_WAIT;
        j->append = APPEND_CLEAR;
        publish(j);
    }
    journal_err e = admission(j);
    return e == JOURNAL_OK ? make_room(j) : e;
}

bool journal_in_memory(const journal *j)
{
    ASSERT(j != NULL);
    return j->place == IMAGE_IN_MEMORY;
}

journal_err journal_to_memory(journal *j)
{
    ASSERT(j != NULL);
    if (j->image_state == IMAGE_PENDING) return JOURNAL_WAIT;
    if (j->switching != SWITCH_IDLE && !switch_overtakes(j)) return JOURNAL_WAIT; /* service ends the rotation */
    switch (j->switching) {
    case SWITCH_IDLE: break;
    case SWITCH_FAILED:
        if (j->candidate->to == IMAGE_IN_MEMORY) return switch_failed(j);
        candidate_drop(j);
        break;
    case SWITCH_NAME_UNKNOWN:
        /* Either image under the name is a true earlier state. If this move
         * fails, the one that serves cannot be trusted to be the named one. */
        own_take(&j->ours[1], &j->candidate->file);
        if (j->rotation) rotation_give_up(j, JOURNAL_IO);
        candidate_drop(j);
        j->writeback = WRITEBACK_LOST;
        break;
    case SWITCH_PARENT:
    case SWITCH_PARENT_FAILED:
        if (j->place == IMAGE_IN_MEMORY) return JOURNAL_WAIT; /* the way back, up to its end */
        j->fallback = SWITCH_PARENT;
        break;
    case SWITCH_BUILDING:
    case SWITCH_BUILT:
    case SWITCH_PARENT_RUNNING: return JOURNAL_WAIT;
    }
    j->switching = j->fallback; /* what was found above is given up, or owed again after a failure */
    if (j->place == IMAGE_IN_MEMORY && j->writeback == WRITEBACK_INTACT) return JOURNAL_OK;
    if (j->barrier_state == BARRIER_RUNNING) return JOURNAL_WAIT;
    return switch_begin(j, CANDIDATE_COPY, IMAGE_IN_MEMORY, 0);
}

journal_err journal_to_disk(journal *j, uint64_t spare)
{
    ASSERT(j != NULL);
    if (j->image_state == IMAGE_PENDING) return JOURNAL_WAIT;
    if (j->place == IMAGE_ON_DISK) return journal_reconcile(j);
    if (j->switching != SWITCH_IDLE) return switch_drive(j);
    if (j->way_back == WAY_CLOSED || !os_dir_is_open(&j->dir)) return JOURNAL_DAMAGED;
    if (j->barrier_state == BARRIER_RUNNING) return JOURNAL_WAIT;
    bool replace;
    (void)own_look(j, &replace); /* asked again at the rename; now only for the room of a deleted one */
    uint64_t image = j->end.file_end + JOURNAL_PAGE_BYTES; /* and its seal */
    return switch_begin(j, CANDIDATE_COPY, IMAGE_ON_DISK, image + (spare < UINT64_MAX - image ? spare : UINT64_MAX - image));
}

const char *journal_kept_aside(const journal *j)
{
    ASSERT(j != NULL);
    return j->kept_aside[0] ? j->kept_aside : NULL;
}

journal_append_cost journal_writer_append_cost(const journal *j) { return j->cost; }

/* ---- lineage and controls ---- */

journal_err journal_new_owner(journal *j, uint64_t *id)
{
    ASSERT(j != NULL && id != NULL);
    if (j->image_state == IMAGE_PENDING) return JOURNAL_WAIT; /* the high-water is not known yet */
    if (j->buffer_high_water == UINT64_MAX) return JOURNAL_LIMIT;
    owner *who = base_arena_alloc(&j->owner_table, sizeof *who, _Alignof(owner));
    if (!who) return JOURNAL_LIMIT;
    j->owners++;
    *who = (owner){.id = ++j->buffer_high_water, .boundary.image_epoch = j->end.image_epoch};
    *id = who->id;
    return JOURNAL_OK;
}

static void issue_source(journal *j, claim *from, const source *s, journal_request *request)
{
    size_t n = 0;
    journal_codec_err err = journal_generation_encode(j->scratch, GENERATION_MAX, &n, &s->decl);
    ASSERT(err == JOURNAL_CODEC_OK); /* a validated acquisition */
    issue(j, from, JOURNAL_REC_GENERATION, j->scratch, n, (effect){.request = request});
}

journal_err journal_source_key(journal *j, const journal_generation *g, uint64_t *key,
                               journal_request **declaration)
{
    ASSERT(j != NULL && g != NULL && key != NULL && declaration != NULL);
    for (size_t i = 0; i < j->sources; i++) {
        const source *s = source_at(j, i);
        bool visible = s->state == SOURCE_ACTIVE;
        if ((!visible && s->state != SOURCE_DECLARING) || !source_same(&s->decl, g)) continue;
        if (!visible) return JOURNAL_WAIT;
        *key = s->decl.key;
        *declaration = NULL;
        return JOURNAL_OK;
    }
    journal_err e = admission(j);
    if (e != JOURNAL_OK) return e;
    claim c;
    if (!claim_take(j, &c, (claim){JOURNAL_HEADER_BYTES + 72u + g->location_len, 1, 1}))
        return JOURNAL_LIMIT;
    source *s = source_new(j, SOURCE_DECLARING);
    if (!s) {
        claim_return(j, &c);
        return JOURNAL_LIMIT;
    }
    source_describe(j, s, g);
    s->decl.flags = 0;
    *key = s->decl.key;
    *declaration = request_new(j, &c);
    issue_source(j, &c, s, *declaration);
    return JOURNAL_OK;
}

static journal_cutoff *cutoff_find(const journal *j, uint64_t key)
{
    journal_cutoff *c = j->live_cutoffs;
    while (c && c->key != key) c = c->next;
    return c;
}

/* A token is unique only with its owner: another writer may have chosen it. */
static journal_cutoff *cutoff_of(const journal *j, const owner *who, uint64_t token)
{
    journal_cutoff *c = j->live_cutoffs;
    while (c && (c->who != who || c->token != token)) c = c->next;
    return c;
}

/* Which reservation a transaction record spends, and the step it takes. The
 * order is the wire's (section 7); a caller that breaks it has a bug. */
static cutoff_phase save_step(const journal_cutoff *c, const owner *who, const journal_save *save)
{
    ASSERT(c != NULL && c->who == who);
    switch (save->phase) {
    case JOURNAL_SAVE_PREPARED:
        ASSERT(c->phase == CUTOFF_CAPTURED && save->prepared.new_key == c->key &&
               save->prepared.snapshot_sequence == c->sequence);
        return CUTOFF_PREPARED;
    case JOURNAL_SAVE_FINISHED:
        ASSERT(c->phase == CUTOFF_DECLARED && save->finished.installed_key == c->key);
        return CUTOFF_TERMINAL;
    case JOURNAL_SAVE_CANCELLED: break;
    }
    ASSERT(c->phase == CUTOFF_PREPARED || c->phase == CUTOFF_DECLARED);
    return CUTOFF_TERMINAL;
}

journal_err journal_append(journal *j, const journal_record *r, journal_request **out)
{
    ASSERT(j != NULL && r != NULL && out != NULL);
    journal_err e = admission(j);
    if (e != JOURNAL_OK) return e;
    owner *who = r->owner ? owner_find(j, r->owner) : NULL;
    ASSERT((who == NULL) == (r->owner == 0)); /* new_owner issued it */
    if (who && who->text == TEXT_FORGOTTEN && r->type != JOURNAL_REC_BASE) return JOURNAL_SOURCE;
    journal_frame f = {.type = r->type, .buffer_id = r->owner, .payload = r->payload,
                       .payload_len = r->payload_len};
    claim own = {0};
    journal_cutoff *cut = NULL;
    cutoff_phase step = CUTOFF_CAPTURED;
    source *redeclared = NULL;
    journal_generation g = {0};
    journal_save save;
    journal_base base;
    journal_codec_err err = JOURNAL_CODEC_OK;
    switch (r->type) {
    case JOURNAL_REC_GENERATION: {
        err = journal_generation_decode(&f, &g);
        ASSERT(err == JOURNAL_CODEC_OK);
        source *s = source_find(j, g.key);
        if (!s && j->compacted.image_epoch) return JOURNAL_SOURCE; /* a rotation forgot it */
        ASSERT(s != NULL && (s->state == SOURCE_CLAIMED || s->state == SOURCE_ACTIVE));
        if (s->state == SOURCE_CLAIMED) {
            cut = cutoff_find(j, g.key);
            ASSERT(cut != NULL && cut->phase == CUTOFF_PREPARED);
            step = CUTOFF_DECLARED;
            source_describe(j, s, &g);
            break;
        }
        /* Strict identity, monotone flags (section 5). A rotation may have
         * taken newer times into the image, which its caller cannot know. */
        ASSERT(j->compacted.image_epoch ? source_same_file(&s->decl, &g) : source_same(&s->decl, &g));
        ASSERT((s->decl.flags & ~g.flags) == 0);
        if (s->decl.flags != g.flags && provisional_reference(j, g.key)) return JOURNAL_WAIT;
        redeclared = s;
        break;
    }
    case JOURNAL_REC_SAVE:
        err = journal_save_decode(&f, &save);
        ASSERT(err == JOURNAL_CODEC_OK);
        cut = cutoff_of(j, who, save.token);
        step = save_step(cut, who, &save);
        break;
    case JOURNAL_REC_BASE:
        err = journal_base_decode(&f, &base);
        ASSERT(err == JOURNAL_CODEC_OK);
        if (base.generation_key && j->compacted.image_epoch && !source_find(j, base.generation_key))
            return JOURNAL_SOURCE;
        ASSERT(base.generation_key == JOURNAL_GENERATION_ABSENT ||
               (source_find(j, base.generation_key) &&
                source_find(j, base.generation_key)->state == SOURCE_ACTIVE));
        break;
    case JOURNAL_REC_TARGET:
    case JOURNAL_REC_VIEW:
    case JOURNAL_REC_TABS: break;
    case JOURNAL_REC_PAD:
    case JOURNAL_REC_INSERT:
    case JOURNAL_REC_DELETE:
    case JOURNAL_REC_RESTORE_BASE_RANGE:
    case JOURNAL_REC_COMMAND_BEGIN:
    case JOURNAL_REC_COMMAND_COMMIT:
    case JOURNAL_REC_COMMAND_INSERT:
    case JOURNAL_REC_COMMAND_DELETE:
    case JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE:
    case JOURNAL_REC_CHECKPOINT_BEGIN:
    case JOURNAL_REC_CHECKPOINT_BY_VALUE:
    case JOURNAL_REC_CHECKPOINT_INSERT:
    case JOURNAL_REC_CHECKPOINT_TARGET:
    case JOURNAL_REC_CHECKPOINT_COMMIT:
        ASSERT(false); /* the writer's own and the command slot's records */
    }
    claim *from = &own;
    /* PREPARED precedes any commitment, so it may still be refused. What
     * follows it closes the transaction from the capture's credits. */
    if (cut && step != CUTOFF_PREPARED) from = &cut->claim;
    else if (!claim_take(j, &own, (claim){JOURNAL_HEADER_BYTES + r->payload_len, 1, 1}))
        return JOURNAL_LIMIT;
    if (cut) cut->phase = step;
    *out = request_new(j, from);
    if (redeclared) { /* as the image has it, or the reader would refuse it */
        redeclared->decl.flags = g.flags;
        issue_source(j, from, redeclared, *out);
        return JOURNAL_OK;
    }
    issue(j, from, r->type, r->payload, r->payload_len, (effect){.who = who, .request = *out});
    if (cut && step == CUTOFF_TERMINAL) cut->terminal_end = j->end.file_end;
    return JOURNAL_OK;
}

/* ---- commands ---- */

static bool standalone_text(journal_record_type type)
{
    return type == JOURNAL_REC_INSERT || type == JOURNAL_REC_DELETE ||
           type == JOURNAL_REC_RESTORE_BASE_RANGE;
}

journal_err journal_command_begin(journal *j, uint64_t id, journal_member_claim m,
                                  journal_record_type final_type, size_t final_len,
                                  journal_command **out)
{
    ASSERT(j != NULL && out != NULL);
    owner *who = owner_find(j, id);
    ASSERT(who != NULL && who->command == NULL); /* one command slot per buffer */
    bool group = final_type == JOURNAL_REC_COMMAND_COMMIT;
    ASSERT(group ? m.count > 0 && final_len == 0 && m.largest_frame > JOURNAL_HEADER_BYTES &&
                       m.largest_frame <= JOURNAL_PAGE_BYTES
                 : m.count == 0 && standalone_text(final_type) && final_len <= WINDOW_BYTES);
    journal_err e = admission(j);
    if (e != JOURNAL_OK) return e;
    if (who->text == TEXT_FORGOTTEN) return JOURNAL_SOURCE;
    claim want = {JOURNAL_HEADER_BYTES + final_len, 1, 1};
    if (group) {
        if (m.framed_bytes > UINT64_MAX - 2 * JOURNAL_MARKER_BYTES || m.count > UINT64_MAX - 2)
            return JOURNAL_LIMIT;
        want = (claim){m.framed_bytes + 2 * JOURNAL_MARKER_BYTES, m.count + 2, 1};
    }
    claim got;
    if (!claim_take(j, &got, want)) return JOURNAL_LIMIT;
    journal_command *c = base_pool_get(&j->commands);
    ASSERT(c != NULL); /* one per owner */
    c->j = j;
    c->who = who;
    c->claim = got;
    c->members = m.count;
    c->member_bytes = m.framed_bytes;
    c->largest = group ? m.largest_frame - JOURNAL_HEADER_BYTES : final_len;
    c->final_type = final_type;
    c->final_len = final_len;
    /* A by-reference singleton may name any key from its begin on. */
    bool ranged = final_type == JOURNAL_REC_RESTORE_BASE_RANGE;
    c->low = ranged ? 0 : UINT64_MAX;
    c->high = ranged ? UINT64_MAX : 0;
    c->request = request_new(j, &c->claim);
    LIST_PUSH(j->live_commands, c);
    who->command = c;
    *out = c;
    if (group) issue(j, &c->claim, JOURNAL_REC_COMMAND_BEGIN, NULL, 0, (effect){.who = who});
    return JOURNAL_OK;
}

uint8_t *journal_command_payload(journal_command *c)
{
    ASSERT(c != NULL);
    if (admission(c->j) != JOURNAL_OK) return NULL;
    if (c->final_type == JOURNAL_REC_COMMAND_COMMIT && c->members == 0) return NULL;
    return c->window;
}

static uint64_t restore_key(journal_record_type type, const uint8_t *payload, size_t n)
{
    journal_frame f = {.type = type, .payload = payload, .payload_len = n};
    journal_restore r;
    journal_codec_err err = journal_restore_decode(&f, &r);
    ASSERT(err == JOURNAL_CODEC_OK); /* the caller's encoder made it */
    return r.generation_key;
}

journal_err journal_command_member(journal_command *c, journal_record_type type, size_t n)
{
    ASSERT(c != NULL && c->final_type == JOURNAL_REC_COMMAND_COMMIT);
    ASSERT(type == JOURNAL_REC_COMMAND_INSERT || type == JOURNAL_REC_COMMAND_DELETE ||
           type == JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE);
    ASSERT(c->members > 0 && n <= c->largest && c->member_bytes >= JOURNAL_HEADER_BYTES + n);
    journal *j = c->j;
    journal_err e = admission(j);
    if (e != JOURNAL_OK) return e;
    if (type == JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE) {
        uint64_t k = restore_key(type, c->window, n);
        if (!journal_range_allowed(j, k)) return JOURNAL_SOURCE;
        if (k < c->low) c->low = k;
        if (k > c->high) c->high = k;
    }
    c->members--;
    c->member_bytes -= JOURNAL_HEADER_BYTES + n;
    issue(j, &c->claim, type, c->window, n, (effect){.who = c->who});
    return JOURNAL_OK;
}

static void command_end(journal_command *c)
{
    journal *j = c->j;
    claim_return(j, &c->claim);
    c->who->command = NULL;
    LIST_REMOVE(j->live_commands, c);
    base_pool_put(&j->commands, c);
}

void journal_command_abort(journal_command *c)
{
    ASSERT(c != NULL);
    base_pool_put(&c->j->requests, c->request); /* never shown to the caller */
    command_end(c);
}

journal_request *journal_command_final(journal_command *c)
{
    ASSERT(c != NULL && c->members == 0 && c->member_bytes == 0);
    journal *j = c->j;
    ASSERT(admission(j) == JOURNAL_OK); /* checked by the caller before its RAM commit */
    if (c->final_type == JOURNAL_REC_RESTORE_BASE_RANGE)
        ASSERT(journal_range_allowed(j, restore_key(c->final_type, c->window, c->final_len)));
    journal_request *q = c->request;
    issue(j, &c->claim, c->final_type, c->window, c->final_len,
          (effect){.who = c->who, .request = q, .by_reference = c->low <= c->high});
    command_end(c);
    return q;
}

/* ---- capture ---- */

/* (P) Section 6: the installed GENERATION if it is still to come, then
 * FINISHED, which is longer than CANCELLED for any path. */
static claim closing_claim(size_t destination_bytes, bool declaration)
{
    claim c = {JOURNAL_HEADER_BYTES + 40u + destination_bytes, 1, 1};
    if (declaration) {
        c.bytes += JOURNAL_HEADER_BYTES + 72u + destination_bytes;
        c.sequences++;
        c.requests++;
    }
    return c;
}

journal_err journal_capture(journal *j, uint64_t id, uint64_t displaced_key, size_t destination_bytes,
                            journal_capture_info *info, journal_cutoff **out)
{
    ASSERT(j != NULL && info != NULL && out != NULL);
    ASSERT(destination_bytes > 0 && destination_bytes <= JOURNAL_PATH_MAX_BYTES);
    owner *who = owner_find(j, id);
    source *displaced = displaced_key ? source_find(j, displaced_key) : NULL;
    ASSERT(who != NULL);
    journal_err e = admission(j);
    if (e != JOURNAL_OK) return e;
    if (who->text == TEXT_FORGOTTEN) return JOURNAL_SOURCE;
    if (!displaced && j->compacted.image_epoch) displaced_key = 0; /* forgotten: nothing can refer to it */
    /* Only now: a torn declaration is a gap, not yet an active source. */
    ASSERT(!displaced_key || (displaced && displaced->state == SOURCE_ACTIVE));
    bool embargo = displaced && !(displaced->decl.flags & JOURNAL_GENERATION_VALUE_ONLY);
    if (embargo && provisional_reference(j, displaced_key)) return JOURNAL_WAIT;
    claim want = closing_claim(destination_bytes, true);
    want.bytes += BARRIERS * PAD_MAX;
    want.requests += BARRIERS;
    if (embargo) {
        want.bytes += JOURNAL_HEADER_BYTES + 72u + displaced->decl.location_len;
        want.sequences++;
    }
    claim got;
    if (!claim_take(j, &got, want)) return JOURNAL_LIMIT;
    journal_cutoff *c = base_pool_get(&j->cutoffs);
    source *fresh = c ? source_new(j, SOURCE_CLAIMED) : NULL;
    if (!fresh) {
        if (c) base_pool_put(&j->cutoffs, c);
        claim_return(j, &got);
        return JOURNAL_LIMIT;
    }
    /* The fresh key is unique in the lineage, so it serves as the token. */
    *c = (journal_cutoff){.j = j, .who = who, .key = fresh->decl.key, .token = fresh->decl.key,
                          .claim = got,
                          .seals = BARRIERS, .slots = BARRIERS,
                          .sequence = who->boundary.sequence};
    LIST_PUSH(j->live_cutoffs, c);
    *info = (journal_capture_info){.position = who->boundary, .prior_key = who->origin_key,
                                   .token = c->token, .new_key = c->key};
    *out = c;
    if (embargo) {
        displaced->decl.flags |= JOURNAL_GENERATION_VALUE_ONLY;
        issue_source(j, &c->claim, displaced, NULL);
    }
    return JOURNAL_OK;
}

void journal_cutoff_release(journal_cutoff *c)
{
    ASSERT(c != NULL);
    journal *j = c->j;
    source *s = source_find(j, c->key);
    if (s->state != SOURCE_ACTIVE) s->state = SOURCE_ABANDONED;
    for (journal_request *q = j->syncs; q; q = q->next)
        if (q->payer == c) q->payer = NULL; /* its unspent seal will be free */
    claim_return(j, &c->claim);
    LIST_REMOVE(j->live_cutoffs, c);
    base_pool_put(&j->cutoffs, c);
}

/* ---- checkpoints: the worker's half ---- */

static size_t slice_bytes(const checkpoint *p, size_t i)
{
    uint64_t left = p->descriptor.text_len - p->offset - (uint64_t)i * JOURNAL_LITERAL_LIMIT;
    return left < JOURNAL_LITERAL_LIMIT ? (size_t)left : JOURNAL_LITERAL_LIMIT;
}

/* Encodes one batch of CHECKPOINT_INSERT payloads, then closes the source
 * check over every byte it read. */
static void read_batch(work_ctx *w)
{
    checkpoint *p = w->arg;
    if (p->phase == JOB_RUN) {
        const piece_view *v = piece_snapshot_view(p->text);
        piece_iter it;
        const uint8_t *run = NULL;
        size_t have = 0;
        piece_iter_init(&it, v, p->offset);
        for (size_t i = 0; i < p->slices; i++) {
            size_t n = slice_bytes(p, i);
            put64(p->batch[i], p->offset + (uint64_t)i * JOURNAL_LITERAL_LIMIT);
            for (size_t at = 0; at < n;) {
                if (!have) have = piece_iter_next(&it, &run);
                size_t k = have < n - at ? have : n - at;
                memcpy(p->batch[i] + 8 + at, run, k);
                run += k;
                have -= k;
                at += k;
            }
        }
        const piece_backing *b = piece_view_backing(v);
        uint64_t epoch = 1;
        p->trusted = !b || (p->validate(p->ctx, b) && os_fault_poll(b->fault, &epoch) == OS_OK &&
                            epoch == 0);
    }
    deliver(w, &p->phase, (mail){.j = p->j, .p = p, .kind = MAIL_CHECKPOINT});
}

/* ---- checkpoints: the UI's half ---- */

static void ready_remove(checkpoint *p)
{
    journal *j = p->j;
    if (p->next) p->next->prev = p->prev;
    else j->ready_last = p->prev;
    LIST_REMOVE(j->ready_first, p);
}

static void ready_append(checkpoint *p)
{
    journal *j = p->j;
    p->next = NULL;
    p->prev = j->ready_last;
    if (p->prev) p->prev->next = p;
    else j->ready_first = p;
    j->ready_last = p;
}

/* No worker holds the producer: give back everything it pinned. */
static void checkpoint_retire(checkpoint *p)
{
    journal *j = p->j;
    if (p->request) request_finish(p->request, p->ending, JOURNAL_ABSENT_EFFECT, (journal_position){0});
    piece_snapshot_release(p->text);
    claim_return(j, &p->claim);
    base_pool_put(&j->checkpoints, p);
}

/* Takes write authority away now. The request becomes terminal once no worker
 * can touch the text any more. */
static void checkpoint_revoke(checkpoint *p, journal_err ending)
{
    p->who->checkpoint = NULL;
    p->ending = ending;
    ready_remove(p);
    if (p->state == CHECKPOINT_READING) p->state = CHECKPOINT_REVOKED;
    else checkpoint_retire(p);
}

static void submit_batch(checkpoint *p)
{
    uint64_t left = p->descriptor.text_len - p->offset;
    p->slices = left >= (uint64_t)BATCH * JOURNAL_LITERAL_LIMIT
                    ? BATCH : (size_t)((left + JOURNAL_LITERAL_LIMIT - 1) / JOURNAL_LITERAL_LIMIT);
    p->next_slice = 0;
    p->phase = JOB_RUN;
    p->state = submit(p->j, read_batch, p) ? CHECKPOINT_READING : CHECKPOINT_UNSUBMITTED;
}

/* A batch is consumed (or the descriptor written): what comes next? */
static void checkpoint_advance(checkpoint *p)
{
    if (p->offset < p->descriptor.text_len) submit_batch(p);
    else p->state = p->target_len ? CHECKPOINT_TARGET : CHECKPOINT_COMMIT;
}

/* Has a decision newer than BEGIN overtaken what the instance restates? */
static bool restatement_stale(const checkpoint *p)
{
    return p->who->saved > p->begin ||
           (p->target_len && p->state == CHECKPOINT_COMMIT && p->who->binding > p->begin);
}

/* One service opportunity. True when it issued a record. */
static bool checkpoint_step(checkpoint *p)
{
    journal *j = p->j;
    effect of = {.who = p->who};
    switch (p->state) {
    case CHECKPOINT_UNSUBMITTED: submit_batch(p); return false;
    case CHECKPOINT_READING:
    case CHECKPOINT_REVOKED: return false;
    case CHECKPOINT_DESCRIPTOR:
    case CHECKPOINT_SLICES:
    case CHECKPOINT_TARGET:
    case CHECKPOINT_COMMIT: break;
    }
    if (restatement_stale(p)) {
        checkpoint_revoke(p, JOURNAL_SUPERSEDED);
        return false;
    }
    if (p->state == CHECKPOINT_DESCRIPTOR) {
        size_t n = 0;
        journal_codec_err err = journal_checkpoint_encode(j->scratch, GENERATION_MAX, &n, &p->descriptor);
        ASSERT(err == JOURNAL_CODEC_OK);
        issue(j, &p->claim, JOURNAL_REC_CHECKPOINT_BY_VALUE, j->scratch, n, of);
        checkpoint_advance(p);
        return true;
    }
    if (p->state == CHECKPOINT_SLICES) {
        size_t n = slice_bytes(p, p->next_slice);
        issue(j, &p->claim, JOURNAL_REC_CHECKPOINT_INSERT, p->batch[p->next_slice], 8 + n, of);
        if (++p->next_slice == p->slices) {
            uint64_t left = p->descriptor.text_len - p->offset, batch = (uint64_t)BATCH * JOURNAL_LITERAL_LIMIT;
            p->offset += left < batch ? left : batch;
            checkpoint_advance(p);
        }
        return true;
    }
    if (p->state == CHECKPOINT_TARGET) {
        p->state = CHECKPOINT_COMMIT;
        if (p->who->binding <= p->begin) {
            issue(j, &p->claim, JOURNAL_REC_CHECKPOINT_TARGET, p->target, p->target_len, of);
            return true;
        }
        p->target_len = 0; /* obsolete and still unwritten: omit it */
    }
    of.request = p->request;
    p->request = NULL;
    issue(j, &p->claim, JOURNAL_REC_CHECKPOINT_COMMIT, NULL, 0, of);
    p->who->checkpoint = NULL;
    ready_remove(p);
    checkpoint_retire(p);
    return true;
}

journal_err journal_checkpoint_request(journal *j, uint64_t id, piece_snapshot *text,
                                       journal_checkpoint_goal goal, const journal_target *target,
                                       piece_validate_fn validate, void *ctx, journal_request **out)
{
    ASSERT(j != NULL && text != NULL && out != NULL);
    owner *who = owner_find(j, id);
    const piece_view *v = piece_snapshot_view(text);
    ASSERT(who != NULL && (validate != NULL || !piece_view_backing(v)));
    goal.minimum = carried(j, goal.minimum);
    /* What a rotation wrote is older than every checkpoint there is or will
     * be. The position may lie past this buffer's own boundary: it is the end
     * of that prefix, whoever read it, and whenever. */
    if (goal.minimum.sequence <= j->compacted.sequence) goal.minimum = (journal_position){0};
    ASSERT(goal.minimum.sequence == 0 || (goal.minimum.image_epoch == j->end.image_epoch &&
                                          goal.minimum.sequence <= who->boundary.sequence));
    size_t target_len = 0;
    if (target) {
        journal_codec_err err = journal_target_encode(j->scratch, TARGET_MAX, &target_len, target);
        ASSERT(err == JOURNAL_CODEC_OK);
    }
    checkpoint *old = who->checkpoint;
    if (old) {
        bool same_target = !target_len || (target_len == old->target_len && who->binding <= old->begin &&
                                           memcmp(j->scratch, old->target, target_len) == 0);
        if (restatement_stale(old) || old->descriptor.saved_content_id != goal.saved_id || !same_target) {
            /* A changed decision ends the old instance even if its
             * replacement is refused below. */
            checkpoint_revoke(old, JOURNAL_SUPERSEDED);
            old = NULL;
        } else if (!record_held(j, who) && goal.minimum.sequence <= old->descriptor.covered_sequence &&
                   who->by_reference <= old->descriptor.covered_sequence) {
            old->request->refs++;
            *out = old->request;
            return JOURNAL_OK;
        }
    }
    journal_err e = admission(j);
    if (e != JOURNAL_OK) return e;
    uint64_t length = piece_length(v);
    uint64_t slices = length / JOURNAL_LITERAL_LIMIT + (length % JOURNAL_LITERAL_LIMIT != 0);
    /* (P) Section 6; length is at most 2^60 (piece.h), so nothing wraps. */
    claim want = {length + slices * (JOURNAL_HEADER_BYTES + 8u) + 2u * JOURNAL_MARKER_BYTES + 68u +
                      (target_len ? JOURNAL_HEADER_BYTES + target_len : 0),
                  slices + 3u + (target_len != 0), 1};
    claim got;
    if (!claim_take(j, &got, want)) return JOURNAL_LIMIT;
    checkpoint *p = base_pool_get(&j->checkpoints);
    if (!p) { /* as many producers as the pool has job slots: one must retire */
        claim_return(j, &got);
        return JOURNAL_WAIT;
    }
    if (old) checkpoint_revoke(old, JOURNAL_SUPERSEDED);
    p->j = j;
    p->who = who;
    p->state = CHECKPOINT_DESCRIPTOR;
    p->claim = got;
    p->descriptor = (journal_checkpoint){
        .covered_sequence = who->boundary.sequence, .content_id = goal.current_id,
        .saved_content_id = goal.saved_id, .text_len = length,
        .flags = goal.saved_id ? JOURNAL_CHECKPOINT_HAS_SAVED : 0};
    p->target_len = target_len;
    memcpy(p->target, j->scratch, target_len);
    p->text = piece_snapshot_retain(text);
    p->validate = validate;
    p->ctx = ctx;
    p->offset = 0;
    p->request = request_new(j, &p->claim);
    who->checkpoint = p;
    ready_append(p);
    *out = p->request;
    issue(j, &p->claim, JOURNAL_REC_CHECKPOINT_BEGIN, NULL, 0, (effect){.who = who});
    p->begin = j->end.sequence;
    return JOURNAL_OK;
}

/* ---- barriers ---- */

/* One part of a barrier's cost: free capacity first, then a credit of payer.
 * Its last credit is kept for its own terminal (A37). *paid names the payer
 * when a credit was spent. */
static bool barrier_fund(journal *j, claim want, journal_cutoff *payer, uint32_t *credits, uint32_t kept,
                         claim *out, journal_cutoff **paid)
{
    uint64_t refused = j->refused;
    *paid = NULL;
    if (claim_take(j, out, want)) return true;
    if (!payer || payer->phase == CUTOFF_CAPTURED || *credits <= kept) return false;
    j->refused = refused; /* paid for: nobody was refused */
    (*credits)--;
    *out = (claim){0};
    claim_move(out, &payer->claim, want);
    *paid = payer;
    return true;
}

/* Gives back a seal, or what one PAD left of it. Only a whole one is still a
 * credit of its payer. */
static void seal_return(journal *j, claim *seal, journal_cutoff *payer)
{
    if (payer && seal->bytes == PAD_MAX) {
        claim_move(&payer->claim, seal, *seal);
        payer->seals++;
    } else {
        claim_return(j, seal);
    }
}

journal_err journal_sync(journal *j, journal_cutoff *payer, journal_position through,
                         journal_request **out)
{
    ASSERT(j != NULL && out != NULL && (payer == NULL || payer->j == j));
    if (j->writeback == WRITEBACK_LOST) return JOURNAL_IO;
    /* The caller read a result that was not there yet. It may be by now. */
    if (through.image_epoch == 0) return JOURNAL_WAIT;
    through = carried(j, through);
    ASSERT(through.image_epoch == j->end.image_epoch && through.file_end <= j->end.file_end);
    bool durable = through.file_end <= j->durable.file_end; /* not durable_at: this image must hold it */
    bool terminal = payer && payer->terminal_end && through.file_end >= payer->terminal_end;
    uint32_t kept = terminal ? 0 : 1;
    claim seal = {0}, slot;
    journal_cutoff *seal_payer = NULL, *slot_payer;
    if (!durable && !barrier_fund(j, (claim){.bytes = PAD_MAX}, payer, payer ? &payer->seals : NULL, kept,
                                  &seal, &seal_payer)) return JOURNAL_LIMIT;
    if (!barrier_fund(j, (claim){.requests = 1}, payer, payer ? &payer->slots : NULL, kept, &slot,
                      &slot_payer)) {
        seal_return(j, &seal, seal_payer);
        return JOURNAL_LIMIT;
    }
    journal_request *q = request_new(j, &slot);
    *out = q;
    if (durable) {
        request_finish(q, JOURNAL_OK, JOURNAL_DURABLE, j->durable);
        return JOURNAL_OK;
    }
    q->seal = seal;
    q->payer = seal_payer;
    q->required_end = through.file_end;
    journal_request **tail = &j->syncs;
    while (*tail) tail = &(*tail)->next;
    *tail = q;
    return JOURNAL_OK;
}

static void run_barrier(work_ctx *w)
{
    barrier *b = w->arg;
    if (b->phase == JOB_RUN) {
        os_stat st = {0};
        b->err = os_file_sync_data(&b->file);
        if (b->err == OS_OK) b->err = os_file_stat(&b->file, &st);
        b->inode = st.id;
    }
    deliver(w, &b->phase, (mail){.j = b->j, .kind = MAIL_BARRIER});
}

/* Seals the image as it stands for the oldest request and sends it to the
 * disk; every request inside the seal is served by it. */
static void barrier_step(journal *j)
{
    static const uint8_t zeros[PAD_MAX - JOURNAL_HEADER_BYTES];
    barrier *b = &j->barrier;
    if (j->barrier_state == BARRIER_RUNNING) return;
    if (j->barrier_state == BARRIER_IDLE) {
        if (!j->syncs) return;
        size_t pad = journal_pad_length(j->end.file_end - JOURNAL_PREAMBLE_BYTES);
        if (pad)
            issue(j, &j->syncs->seal, JOURNAL_REC_PAD, zeros, pad - JOURNAL_HEADER_BYTES, (effect){0});
        j->barrier_state = BARRIER_SEALED;
        b->submitted = j->end;
        if (j->append == APPEND_HELD) return;
    }
    b->j = j;
    b->file = j->image;
    b->phase = JOB_RUN;
    j->barrier_state = submit(j, run_barrier, b) ? BARRIER_RUNNING : BARRIER_REFUSED;
}

/* Ends every admitted barrier that the durable end covers; after a loss, all. */
static void serve_syncs(journal *j, os_err err)
{
    for (journal_request **at = &j->syncs; *at;) {
        journal_request *q = *at;
        bool covered = q->required_end <= j->durable.file_end;
        if (!covered && j->writeback == WRITEBACK_INTACT) {
            at = &q->next;
            continue;
        }
        *at = q->next;
        seal_return(j, &q->seal, q->payer);
        q->result.native_error = covered ? 0 : (int)err;
        if (covered) request_finish(q, JOURNAL_OK, JOURNAL_DURABLE, j->durable);
        else request_finish(q, JOURNAL_IO, JOURNAL_POSSIBLE, (journal_position){0});
    }
}

/* The directory is synced: the image has its name for good. Only now one in
 * memory is let go. If not, it serves on as after any failed way back. */
static void parent_received(journal *j)
{
    ASSERT(j->switching == SWITCH_PARENT_RUNNING);
    switch (j->place) {
    case IMAGE_ON_DISK:
        if (j->parent.err == OS_OK) switch_settled(j);
        else j->switching = SWITCH_PARENT_FAILED;
        return;
    case IMAGE_IN_MEMORY:
        j->candidate->err = j->parent.err;
        if (j->parent.err == OS_OK) {
            switch_route(j);
            return;
        }
        own_take(&j->ours[0], &j->candidate->file); /* it has the name now */
        own_drop(&j->ours[1]);
        j->switching = SWITCH_FAILED;
        return;
    }
}

static void barrier_received(journal *j)
{
    const barrier *b = &j->barrier;
    ASSERT(j->barrier_state == BARRIER_RUNNING);
    j->barrier_state = BARRIER_IDLE;
    if (b->err == OS_OK && os_identity_equal(&b->inode, &j->inode) &&
        b->submitted.image_epoch == j->end.image_epoch) {
        j->durable = b->submitted;
    } else {
        /* The kernel may have dropped the dirty pages: no later barrier on this
         * image can vouch for them. */
        j->writeback = WRITEBACK_LOST;
        while (j->ready_first) checkpoint_revoke(j->ready_first, JOURNAL_IO);
    }
    serve_syncs(j, b->err);
}

/* ---- rotation ---- */

journal_err journal_rotate(journal *j, journal_request **out)
{
    ASSERT(j != NULL && out != NULL);
    if (j->place == IMAGE_IN_MEMORY) return JOURNAL_SUPERSEDED;
    journal_err e = admission(j);
    if (e != JOURNAL_OK) return e;
    if (j->switching != SWITCH_IDLE || j->live_cutoffs || j->live_commands || j->checkpoints.live || j->syncs ||
        j->barrier_state != BARRIER_IDLE) return JOURNAL_WAIT;
    if (!os_dir_is_open(&j->dir)) return JOURNAL_IO;
    claim one;
    if (!claim_take(j, &one, (claim){.requests = 1})) return JOURNAL_LIMIT;
    e = switch_begin(j, CANDIDATE_COMPACT, IMAGE_ON_DISK, 0);
    if (j->switching == SWITCH_IDLE) {
        claim_return(j, &one);
        return e;
    }
    j->rotation = request_new(j, &one);
    *out = j->rotation;
    return JOURNAL_OK;
}

bool journal_rotation_blocked(const journal_request *rotation, journal_blocked *out)
{
    ASSERT(rotation != NULL && out != NULL);
    const candidate *c = rotation->blocked;
    if (!c) return false;
    *out = (journal_blocked){.owner = c->blocked, .path = c->blocked_path, .path_len = c->blocked_len};
    return true;
}

/* ---- the turn ---- */

bool journal_receive(journal *j, const work_msg *m)
{
    ASSERT(j != NULL && m != NULL);
    if (j->recovery) return journal_recovery_receive(j->recovery, m);
    mail got;
    if (m->kind != JOURNAL_MAIL) return false;
    memcpy(&got, m->data, sizeof got);
    if (got.j != j) return false;
    switch (got.kind) {
    case MAIL_BARRIER: barrier_received(j); return true;
    case MAIL_CANDIDATE:
        ASSERT(j->switching == SWITCH_BUILDING);
        j->switching = j->candidate->verdict == JOURNAL_OK ? SWITCH_BUILT : SWITCH_FAILED;
        return true;
    case MAIL_PARENT: parent_received(j); return true;
    case MAIL_CHECKPOINT: break;
    }
    checkpoint *p = got.p;
    /* The producer outlives its delivery, so its own state says whether this
     * delivery still has authority. */
    if (p->state == CHECKPOINT_REVOKED) {
        checkpoint_retire(p);
        return true;
    }
    ASSERT(p->state == CHECKPOINT_READING && p->who->checkpoint == p);
    p->state = CHECKPOINT_SLICES;
    if (!p->trusted) checkpoint_revoke(p, JOURNAL_SOURCE);
    return true;
}

void journal_service(journal *j)
{
    ASSERT(j != NULL);
    if (j->recovery) journal_recovery_service(j->recovery);
    switch_step(j);
    if (admission(j) != JOURNAL_OK) return;
    /* One record of the checkpoint class. Every producer visited moves behind
     * the others, so ready instances take turns. */
    checkpoint *last = j->ready_last;
    for (checkpoint *p = j->ready_first; p; p = j->ready_first) {
        bool full_round = p == last;
        ready_remove(p);
        ready_append(p);
        if (checkpoint_step(p) || full_round) break;
    }
    if (j->append == APPEND_CLEAR) barrier_step(j);
}

bool journal_runnable(const journal *j)
{
    ASSERT(j != NULL);
    if (j->recovery) return journal_recovery_runnable(j->recovery);
    if (j->switching == SWITCH_BUILT || j->switching == SWITCH_PARENT ||
        (j->switching == SWITCH_FAILED && j->candidate->kind == CANDIDATE_COMPACT)) return true;
    if (admission(j) != JOURNAL_OK) return false;
    if (j->barrier_state == BARRIER_SEALED || (j->barrier_state == BARRIER_IDLE && j->syncs)) return true;
    for (const checkpoint *p = j->ready_first; p; p = p->next) {
        switch (p->state) {
        case CHECKPOINT_DESCRIPTOR:
        case CHECKPOINT_SLICES:
        case CHECKPOINT_TARGET:
        case CHECKPOINT_COMMIT: return true;
        case CHECKPOINT_UNSUBMITTED:
        case CHECKPOINT_READING:
        case CHECKPOINT_REVOKED: break;
        }
    }
    return false;
}

/* ---- lifetime ---- */

static void release_storage(journal *j)
{
    base_pool_free(&j->cutoffs);
    base_pool_free(&j->checkpoints);
    base_pool_free(&j->commands);
    base_pool_free(&j->requests);
    base_arena_free(&j->locations);
    base_arena_free(&j->source_table);
    base_arena_free(&j->owner_table);
    base_arena memory = j->memory; /* holds j itself */
    base_arena_free(&memory);
}

journal_err journal_writer_new(journal **out, work_pool *pool)
{
    ASSERT(out != NULL && pool != NULL);
    base_arena memory = {0};
    /* (P) Three allocations, each padded by less than its alignment. */
    size_t align = _Alignof(max_align_t);
    if (base_arena_init(&memory, sizeof(journal) + JOURNAL_MAX_RECORD_BYTES + GENERATION_MAX + 3 * align))
        return JOURNAL_NOMEM;
    journal *j = base_arena_alloc(&memory, sizeof *j, align);
    *j = (journal){.pool = pool, .image = OS_FILE_INIT, .dir = OS_DIR_INIT, .byte_limit = INT64_MAX,
                   .ours = {{.file = OS_FILE_INIT}, {.file = OS_FILE_INIT}}};
    j->frame = base_arena_alloc(&memory, JOURNAL_MAX_RECORD_BYTES, align);
    j->scratch = base_arena_alloc(&memory, GENERATION_MAX, align);
    j->memory = memory;
    if (base_arena_init(&j->owner_table, OWNERS_MAX * sizeof(owner)) ||
        base_arena_init(&j->source_table, OWNERS_MAX * sizeof(source)) ||
        base_arena_init(&j->locations, OWNERS_MAX * JOURNAL_PATH_MAX_BYTES) ||
        base_pool_init(&j->requests, sizeof(journal_request), _Alignof(journal_request), REQUESTS_MAX) ||
        base_pool_init(&j->commands, sizeof(journal_command), _Alignof(journal_command), OWNERS_MAX) ||
        base_pool_init(&j->checkpoints, sizeof(checkpoint), _Alignof(checkpoint), WORK_MAX_JOBS) ||
        base_pool_init(&j->cutoffs, sizeof(journal_cutoff), _Alignof(journal_cutoff), OWNERS_MAX)) {
        release_storage(j);
        return JOURNAL_NOMEM;
    }
    *out = j;
    return JOURNAL_OK;
}

/* Each open save gets back what it still needs to end: its closing records
 * and the terminal's barrier first, for all of them, then further barriers as
 * far as the image has room. Any of the three may have been spent before the
 * crash, and the last one is never spent by anything but the terminal (A37). */
static bool restore_credits(journal *j, const journal_known *known)
{
    for (unsigned round = 0; round < BARRIERS; round++) {
        for (size_t i = 0; i < known->save_count; i++) {
            journal_cutoff *c = known->saves[i].cutoff;
            claim want = {PAD_MAX, 0, 1}, got;
            if (!claim_take(j, &got, want)) {
                if (round) return true;
                return false;
            }
            claim_move(&c->claim, &got, want);
            c->seals++;
            c->slots++;
        }
    }
    return true;
}

journal_err journal_writer_restore(journal *j, const journal_writer_start *start, const journal_known *known)
{
    ASSERT(j != NULL && start != NULL && known != NULL && j->image_state == IMAGE_PENDING);
    ASSERT(start->file_end >= JOURNAL_PREAMBLE_BYTES && start->byte_limit <= (uint64_t)INT64_MAX);
    if (start->file_end > start->byte_limit || known->owner_count > OWNERS_MAX ||
        known->source_count > OWNERS_MAX) return JOURNAL_LIMIT;
    j->byte_limit = j->granted = start->byte_limit;
    j->generation_high_water = start->generation_high_water;
    j->buffer_high_water = start->buffer_high_water;
    j->end = (journal_position){.image_epoch = 1, .sequence = start->sequence, .file_end = start->file_end};
    j->durable = (journal_position){.image_epoch = 1};
    for (size_t i = 0; i < known->owner_count; i++) {
        const journal_known_owner *k = &known->owners[i];
        owner *who = base_arena_alloc(&j->owner_table, sizeof *who, _Alignof(owner));
        ASSERT(who != NULL);
        /* Decisions and references matter only to checkpoints of this process,
         * and each of those begins after the recovered prefix. */
        *who = (owner){.id = k->id, .boundary = k->boundary, .origin_key = k->origin_key,
                       .text = k->text ? TEXT_HELD : TEXT_NONE};
        who->boundary.image_epoch = 1;
        j->owners++;
    }
    sources_take(j, known);
    for (size_t i = 0; i < known->save_count; i++) {
        journal_known_save *k = &known->saves[i];
        claim got;
        if (!claim_take(j, &got, closing_claim(k->destination_bytes, true)))
            return JOURNAL_LIMIT;
        journal_cutoff *c = base_pool_get(&j->cutoffs);
        ASSERT(c != NULL); /* one per owner */
        *c = (journal_cutoff){.j = j, .who = owner_find(j, k->owner), .phase = CUTOFF_PREPARED, .key = k->key,
                              .token = k->token, .sequence = k->sequence, .claim = got};
        LIST_PUSH(j->live_cutoffs, c);
        k->cutoff = c;
    }
    bool funded = restore_credits(j, known);
    j->refused = 0; /* no caller was */
    return funded ? JOURNAL_OK : JOURNAL_LIMIT;
}

journal_err journal_writer_adopt(journal *j, os_file *image, image_place place)
{
    ASSERT(j != NULL && image != NULL && j->image_state == IMAGE_PENDING);
    os_stat st;
    if (os_file_stat(image, &st) != OS_OK) return JOURNAL_IO;
    j->inode = st.id;
    j->image = *image;
    *image = (os_file)OS_FILE_INIT;
    j->place = place;
    j->image_state = IMAGE_OPEN;
    return JOURNAL_OK;
}

void journal_writer_name(journal *j, os_dir *dir, const char *leaf, os_file *whole)
{
    size_t n = strlen(leaf);
    ASSERT(n < sizeof j->leaf);
    memcpy(j->leaf, leaf, n + 1);
    j->dir = *dir;
    if (whole) own_take(&j->ours[0], whole);
    *dir = (os_dir)OS_DIR_INIT;
}

journal_err journal_writer_open(journal **out, os_file *image, const journal_writer_start *start,
                                work_pool *pool)
{
    journal *j = NULL;
    journal_err e = journal_writer_new(&j, pool);
    if (e != JOURNAL_OK) return e;
    e = journal_writer_restore(j, start, &(journal_known){0});
    if (e == JOURNAL_OK) e = journal_writer_adopt(j, image, IMAGE_ON_DISK);
    if (e == JOURNAL_OK) *out = j;
    else release_storage(j);
    return e;
}

journal_request *journal_writer_recovering(journal *j, journal_recovery *r)
{
    claim one;
    bool taken = claim_take(j, &one, (claim){.requests = 1});
    ASSERT(taken); /* the writer is new */
    j->recovery = r;
    j->recovery_request = request_new(j, &one);
    j->recovery_request->recovery = r;
    return j->recovery_request;
}

void journal_writer_recovered(journal *j, journal_err status, os_err native_error)
{
    journal_request *q = j->recovery_request;
    j->recovery = NULL;
    j->recovery_request = NULL;
    q->result.native_error = (int)native_error;
    request_finish(q, status, JOURNAL_ABSENT_EFFECT, (journal_position){0});
}

journal_recovery *journal_request_recovery(const journal_request *q) { return q->recovery; }

journal_err journal_close(journal *j)
{
    ASSERT(j != NULL);
    /* The next call of a move or a repair would report that it failed and go on
     * from there. Who quits calls none, so the journal goes on by itself. */
    if (j->switching == SWITCH_FAILED && j->candidate->kind == CANDIDATE_COPY) {
        candidate_drop(j);
        j->switching = j->fallback;
    }
    /* A rotation that waits for the name or the directory may wait for ever, and
     * every barrier with it. Whichever image the name shows holds every record.
     * After a lost writeback no barrier is answered before a repair. */
    bool stuck = j->switching == SWITCH_NAME_UNKNOWN || j->switching == SWITCH_PARENT_FAILED ||
                 j->writeback == WRITEBACK_LOST;
    uint32_t ours = 0; /* requests that nobody else holds */
    if (stuck && j->rotation) ours += j->rotation->refs == 1;
    if (stuck) for (const journal_request *q = j->syncs; q; q = q->next) ours += q->refs == 1;
    if (j->requests.live > ours || j->commands.live || j->checkpoints.live || j->cutoffs.live ||
        j->barrier_state == BARRIER_RUNNING || j->switching == SWITCH_BUILDING ||
        j->switching == SWITCH_PARENT_RUNNING) return JOURNAL_WAIT;
    if (ours && j->rotation) request_drop(j->rotation);
    for (journal_request *q = j->syncs, *next; ours && q; q = next) {
        next = q->next;
        request_drop(q);
    }
    candidate_drop(j);
    os_file_close(&j->image);
    own_drop(&j->ours[0]);
    own_drop(&j->ours[1]);
    os_dir_close(&j->dir);
    release_storage(j);
    return JOURNAL_OK;
}
