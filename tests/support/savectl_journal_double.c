#include "savectl_journal_double.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A broken precondition of the signed contract ends the run. */
#define CONTRACT(x) do { if (!(x)) { \
    fprintf(stderr, "savectl_journal_double: contract broken: %s\n", #x); abort(); } } while (0)

enum { REQUESTS = 512, CUTOFFS = 16, CREDITS = 3, RECORD_CREDITS = 2 };

typedef enum cut_phase { CUT_FREE, CUT_CAPTURED, CUT_PREPARED, CUT_DECLARED, CUT_ENDED } cut_phase;
struct journal_cutoff {
    journal *j;
    cut_phase phase;
    uint64_t owner, token, sequence, terminal_end;
    unsigned barriers, records; /* its own credits */
    size_t path_len;
};
typedef enum kind { K_FREE, K_RECORD, K_SYNC, K_CHECKPOINT } kind;
struct journal_request {
    kind kind;
    bool owned;
    journal_result result;
    uint64_t need, order;
    journal_cutoff *payer; /* whose credit a barrier spent */
    unsigned units;
    journal_cutoff *torn;  /* the transaction of a held record */
    cut_phase step;
};
struct journal {
    journal_request requests[REQUESTS];
    journal_cutoff cutoffs[CUTOFFS];
    uint64_t epoch, sequence, end, durable, units, next_id, order;
    journal_condition condition;
    journal_request *gap;
    journal_err refusal[SJ_CALLS];
    unsigned refusals[SJ_CALLS];
    bool held[SJ_CALLS];
    unsigned barrier_in;
    sj_record tear;
    bool tear_reached;
    sj_end barrier_end;
    journal_err checkpoint_end;
    sj_info info;
};

journal *sj_create(uint64_t units)
{
    journal *j = calloc(1, sizeof *j);
    CONTRACT(j != NULL);
    j->epoch = 1;
    j->end = JOURNAL_PREAMBLE_BYTES;
    j->units = units;
    j->next_id = 1;
    j->condition = JOURNAL_HEALTHY;
    return j;
}
sj_info sj_look(const journal *j)
{
    sj_info i = j->info;
    i.units = j->units;
    for (int k = 0; k < REQUESTS; k++) i.requests += j->requests[k].owned;
    for (int k = 0; k < CUTOFFS; k++) i.cutoffs += j->cutoffs[k].phase != CUT_FREE;
    return i;
}
void sj_destroy(journal *j)
{
    sj_info i = sj_look(j);
    CONTRACT(i.requests == 0 && i.cutoffs == 0);
    free(j);
}
uint64_t sj_owner(journal *j) { return j->next_id++; }
void sj_refuse(journal *j, sj_call call, journal_err err, unsigned times)
{
    j->refusal[call] = err;
    j->refusals[call] = times;
}
void sj_tear(journal *j, sj_record which, bool reached)
{
    j->tear = which;
    j->tear_reached = reached;
}
void sj_hold(journal *j, sj_call call, bool held) { j->held[call] = held; }
void sj_next_barrier(journal *j, unsigned skip, sj_end how)
{
    j->barrier_in = skip + 1;
    j->barrier_end = how;
}
void sj_next_checkpoint(journal *j, journal_err err) { j->checkpoint_end = err; }
void sj_set_units(journal *j, uint64_t units) { j->units = units; }

static bool refused(journal *j, sj_call call, journal_err *e)
{
    if (j->refusals[call] == 0) return false;
    j->refusals[call]--;
    *e = j->refusal[call];
    return true;
}
static journal_err condition(const journal *j)
{
    switch (j->condition) {
    case JOURNAL_HEALTHY:
    case JOURNAL_PARENT_PENDING: return JOURNAL_OK;
    case JOURNAL_RECOVERING:
    case JOURNAL_GAP: return JOURNAL_WAIT;
    case JOURNAL_WRITEBACK_LOST:
    case JOURNAL_NAME_UNCERTAIN: return JOURNAL_IO;
    }
    return JOURNAL_IO;
}
static journal_request *request(journal *j, kind k)
{
    for (int i = 0; i < REQUESTS; i++)
        if (j->requests[i].kind == K_FREE) {
            j->requests[i] = (journal_request){.kind = k, .owned = true, .order = ++j->order,
                                               .result = {.status = JOURNAL_WAIT}};
            return &j->requests[i];
        }
    CONTRACT(j == NULL); /* a request is leaked */
    return NULL;
}
static journal_position grow(journal *j, size_t bytes)
{
    j->end += bytes;
    return (journal_position){j->epoch, ++j->sequence, j->end};
}
static void visible(journal *j, journal_request *q, size_t bytes)
{
    q->result = (journal_result){.status = JOURNAL_OK, .publication = JOURNAL_VISIBLE,
                                 .position = grow(j, bytes)};
}

journal_err journal_new_owner(journal *j, uint64_t *owner)
{
    *owner = sj_owner(j);
    return JOURNAL_OK;
}

/* ---- saves ---- */
journal_err journal_capture(journal *j, uint64_t owner, uint64_t displaced_key,
                            size_t destination_bytes, journal_capture_info *info,
                            journal_cutoff **out)
{
    CONTRACT(owner != 0 && destination_bytes >= 1 && destination_bytes <= JOURNAL_PATH_MAX_BYTES);
    (void)displaced_key;
    journal_err e;
    if (refused(j, SJ_CAPTURE, &e) || (e = condition(j)) != JOURNAL_OK) return e;
    if (j->units < CREDITS + RECORD_CREDITS) return JOURNAL_LIMIT;
    journal_cutoff *c = j->cutoffs;
    while (c < j->cutoffs + CUTOFFS && c->phase != CUT_FREE) c++;
    if (c == j->cutoffs + CUTOFFS) return JOURNAL_LIMIT;
    j->units -= CREDITS + RECORD_CREDITS;
    *c = (journal_cutoff){.j = j, .phase = CUT_CAPTURED, .owner = owner, .token = 1000 + j->next_id,
                          .sequence = j->sequence, .barriers = CREDITS, .records = RECORD_CREDITS,
                          .path_len = destination_bytes};
    j->next_id++;
    *info = (journal_capture_info){.position = {j->epoch, j->sequence, j->end}, .token = c->token,
                                   .new_key = c->token};
    *out = c;
    j->info.captures++;
    return JOURNAL_OK;
}
void journal_cutoff_release(journal_cutoff *c)
{
    CONTRACT(c != NULL && c->phase != CUT_FREE);
    /* A definite failure before PREPARED, or a complete terminal. */
    CONTRACT(c->phase == CUT_CAPTURED || c->phase == CUT_ENDED);
    c->j->units += c->barriers + c->records;
    for (int i = 0; i < REQUESTS; i++)
        if (c->j->requests[i].payer == c) c->j->requests[i].payer = NULL;
    c->phase = CUT_FREE;
}
static journal_cutoff *find(journal *j, uint64_t token)
{
    for (int i = 0; i < CUTOFFS; i++)
        if (j->cutoffs[i].phase != CUT_FREE && j->cutoffs[i].token == token) return &j->cutoffs[i];
    return NULL;
}

static sj_record count(journal *j, cut_phase step, const journal_save *save)
{
    if (step == CUT_PREPARED) return j->info.prepared++, SJ_PREPARED;
    if (step == CUT_DECLARED) return j->info.declared++, SJ_DECLARED;
    if (save->phase == JOURNAL_SAVE_FINISHED) return j->info.finished++, SJ_FINISHED;
    j->info.last_cancel = *save;
    return j->info.cancelled++, SJ_CANCELLED;
}

journal_err journal_append(journal *j, const journal_record *r, journal_request **out)
{
    journal_err e;
    if (refused(j, SJ_APPEND, &e) || (e = condition(j)) != JOURNAL_OK) return e;
    journal_frame f = {.type = r->type, .buffer_id = r->owner, .payload = r->payload,
                       .payload_len = r->payload_len};
    journal_save save = {0};
    journal_generation g;
    journal_cutoff *c;
    cut_phase step;
    if (r->type == JOURNAL_REC_GENERATION) {
        CONTRACT(r->owner == 0 && journal_generation_decode(&f, &g) == JOURNAL_CODEC_OK);
        c = find(j, g.key);
        CONTRACT(c != NULL && c->phase == CUT_PREPARED && g.location_len == c->path_len);
        step = CUT_DECLARED;
    } else {
        CONTRACT(r->type == JOURNAL_REC_SAVE && journal_save_decode(&f, &save) == JOURNAL_CODEC_OK);
        c = find(j, save.token);
        CONTRACT(c != NULL && c->owner == r->owner);
        switch (save.phase) {
        case JOURNAL_SAVE_PREPARED:
            CONTRACT(c->phase == CUT_CAPTURED && save.prepared.new_key == c->token &&
                     save.prepared.snapshot_sequence == c->sequence);
            step = CUT_PREPARED;
            break;
        case JOURNAL_SAVE_FINISHED:
            CONTRACT(c->phase == CUT_DECLARED && save.finished.installed_key == c->token);
            step = CUT_ENDED;
            break;
        case JOURNAL_SAVE_CANCELLED:
            CONTRACT(c->phase == CUT_PREPARED || c->phase == CUT_DECLARED);
            /* The named COMMIT is an earlier complete one. */
            CONTRACT(save.cancelled.checkpoint_commit_sequence <= j->info.last_commit);
            step = CUT_ENDED;
            break;
        default: CONTRACT(j == NULL); /* phase */ return JOURNAL_IO;
        }
    }
    if (step == CUT_PREPARED) {
        if (j->units == 0) return JOURNAL_LIMIT;
        j->units--;
    } else if (c->records > 0) { /* a retry of a definite failure pays again */
        c->records--;
    }
    journal_request *q = request(j, K_RECORD);
    *out = q;
    j->info.records++;
    if (count(j, step, &save) == j->tear) {
        j->tear = SJ_NONE;
        q->result.publication = JOURNAL_POSSIBLE;
        q->result.native_error = OS_E_IO;
        q->torn = c;
        q->step = step;
        q->need = JOURNAL_HEADER_BYTES + r->payload_len;
        j->gap = q;
        j->condition = JOURNAL_GAP;
        return JOURNAL_OK;
    }
    visible(j, q, JOURNAL_HEADER_BYTES + r->payload_len);
    c->phase = step;
    if (step == CUT_ENDED) c->terminal_end = j->end;
    return JOURNAL_OK;
}

journal_err journal_reconcile(journal *j)
{
    journal_request *q = j->gap;
    if (q == NULL) return JOURNAL_OK;
    j->gap = NULL;
    j->condition = JOURNAL_HEALTHY;
    if (j->tear_reached) {
        visible(j, q, q->need);
        q->torn->phase = q->step;
        if (q->step == CUT_ENDED) q->torn->terminal_end = j->end;
    } else {
        q->result = (journal_result){.status = JOURNAL_IO, .publication = JOURNAL_ABSENT_EFFECT,
                                     .native_error = OS_E_IO};
        if (q->step != CUT_PREPARED) q->torn->records++;
    }
    if (!q->owned) q->kind = K_FREE;
    return JOURNAL_OK;
}

/* ---- barriers (A37) ---- */
journal_err journal_sync(journal *j, journal_cutoff *payer, journal_position through,
                         journal_request **out)
{
    CONTRACT(payer == NULL || (payer->j == j && payer->phase != CUT_FREE));
    journal_err e;
    if (refused(j, SJ_SYNC, &e)) return e;
    if (j->condition == JOURNAL_WRITEBACK_LOST) return JOURNAL_IO;
    if (through.image_epoch == 0) return JOURNAL_WAIT; /* a request without a result yet */
    CONTRACT(through.image_epoch == j->epoch && through.file_end <= j->end);
    journal_cutoff *spent = NULL;
    unsigned units = 0;
    if (through.file_end > j->durable) { /* (d) a durable position costs nothing */
        bool terminal = payer && payer->terminal_end && through.file_end >= payer->terminal_end;
        if (j->units > 0) { /* (a) free capacity first */
            j->units--;
            units = 1;
        } else if (payer && payer->phase != CUT_CAPTURED && payer->barriers > (terminal ? 0u : 1u)) {
            payer->barriers--; /* (b) from PREPARED on, (c) the last one is the terminal's */
            spent = payer;
        } else {
            return JOURNAL_LIMIT;
        }
    }
    journal_request *q = request(j, K_SYNC);
    q->need = through.file_end;
    q->payer = spent;
    q->units = units;
    *out = q;
    if (through.file_end <= j->durable)
        q->result = (journal_result){.status = JOURNAL_OK, .publication = JOURNAL_DURABLE,
                                     .position = {j->epoch, j->sequence, j->durable}};
    return JOURNAL_OK;
}

static void run_barriers(journal *j)
{
    if (j->held[SJ_SYNC] || j->condition != JOURNAL_HEALTHY) return;
    bool first = true;
    sj_end how = SJ_DURABLE;
    for (int i = 0; i < REQUESTS; i++) {
        journal_request *q = &j->requests[i];
        if (q->kind != K_SYNC || q->result.status != JOURNAL_WAIT) continue;
        if (first) {
            j->info.barriers++;
            if (j->barrier_in > 0 && --j->barrier_in == 0) how = j->barrier_end;
        } else { /* one seal served them all */
            if (q->payer != NULL) q->payer->barriers++;
            j->units += q->units;
        }
        first = false;
        q->result.status = JOURNAL_OK;
        q->result.publication = JOURNAL_DURABLE;
        switch (how) {
        case SJ_DURABLE:
            j->durable = j->end;
            q->result.position = (journal_position){j->epoch, j->sequence, j->end};
            break;
        case SJ_LOST:
            q->result = (journal_result){.status = JOURNAL_IO, .native_error = OS_E_IO};
            break;
        case SJ_OLD_EPOCH:
            q->result.position = (journal_position){j->epoch + 100, j->sequence, j->end};
            break;
        case SJ_SHORT:
            q->result.position = (journal_position){j->epoch, j->sequence, q->need - 1};
            break;
        }
    }
    if (how == SJ_LOST) j->condition = JOURNAL_WRITEBACK_LOST;
}

void sj_recovering(journal *j, bool on)
{
    j->condition = on ? JOURNAL_RECOVERING : JOURNAL_HEALTHY;
}
void sj_recover(journal *j)
{
    if (j->gap != NULL) (void)journal_reconcile(j);
    j->condition = JOURNAL_HEALTHY;
    j->epoch++;
    j->durable = j->end;
    for (int i = 0; i < REQUESTS; i++)
        if (j->requests[i].kind != K_FREE && j->requests[i].result.position.image_epoch != 0)
            j->requests[i].result.position.image_epoch = j->epoch;
}

/* ---- checkpoints ---- */
journal_err journal_checkpoint_request(journal *j, uint64_t owner, piece_snapshot *text,
                                      journal_checkpoint_goal goal, const journal_target *target,
                                      piece_validate_fn validate, void *ctx, journal_request **out)
{
    CONTRACT(owner != 0 && text != NULL && goal.current_id != 0);
    journal_err e;
    if (refused(j, SJ_CHECKPOINT, &e) || (e = condition(j)) != JOURNAL_OK) return e;
    if (j->units < SJ_CHECKPOINT_UNITS) return JOURNAL_LIMIT;
    j->units -= SJ_CHECKPOINT_UNITS;
    j->info.checkpoint_current = goal.current_id;
    j->info.checkpoint_saved = goal.saved_id;
    if (target != NULL) {
        uint8_t room[60 + JOURNAL_PATH_MAX_BYTES];
        size_t len;
        CONTRACT(journal_target_encode(room, sizeof room, &len, target) == JOURNAL_CODEC_OK);
        j->info.target_binding = target->binding;
        j->info.target_presence = target->presence;
        j->info.target_expected = target->expected;
        memset(j->info.target_path, 0, sizeof j->info.target_path);
        if (target->path_len) memcpy(j->info.target_path, target->path, target->path_len);
    }
    journal_request *q = request(j, K_CHECKPOINT);
    const piece_backing *b = piece_view_backing(piece_snapshot_view(text));
    /* The answer of a stale source comes later, as from the worker. */
    if (b != NULL && validate != NULL && !validate(ctx, b)) q->need = JOURNAL_SOURCE;
    *out = q;
    return JOURNAL_OK;
}
static void run_checkpoints(journal *j)
{
    if (j->held[SJ_CHECKPOINT] || condition(j) != JOURNAL_OK) return;
    for (int i = 0; i < REQUESTS; i++) {
        journal_request *q = &j->requests[i];
        if (q->kind != K_CHECKPOINT || q->result.status != JOURNAL_WAIT) continue;
        journal_err end = q->need != 0 ? (journal_err)q->need : j->checkpoint_end;
        j->checkpoint_end = JOURNAL_OK;
        if (end != JOURNAL_OK) {
            q->result = (journal_result){.status = end};
            if (!q->owned) q->kind = K_FREE;
            continue;
        }
        visible(j, q, 4 * JOURNAL_HEADER_BYTES);
        j->info.checkpoints++;
        j->info.last_commit = q->result.position.sequence;
        if (!q->owned) q->kind = K_FREE;
    }
}

/* ---- the turn ---- */
journal_result journal_request_result(const journal_request *q)
{
    CONTRACT(q != NULL && q->owned);
    return q->result;
}
void journal_request_release(journal_request *q)
{
    CONTRACT(q != NULL && q->owned);
    q->owned = false;
    /* An effect in flight keeps the request until it ends. */
    if (q->result.status != JOURNAL_WAIT) q->kind = K_FREE;
}
static void reap(journal *j)
{
    for (int i = 0; i < REQUESTS; i++)
        if (!j->requests[i].owned && j->requests[i].result.status != JOURNAL_WAIT)
            j->requests[i].kind = K_FREE;
}
void journal_service(journal *j)
{
    run_checkpoints(j);
    run_barriers(j);
    reap(j);
}
bool journal_runnable(const journal *j)
{
    for (int i = 0; i < REQUESTS; i++) {
        const journal_request *q = &j->requests[i];
        if (q->result.status != JOURNAL_WAIT) continue;
        if (q->kind == K_SYNC && !j->held[SJ_SYNC] && j->condition == JOURNAL_HEALTHY) return true;
        if (q->kind == K_CHECKPOINT && !j->held[SJ_CHECKPOINT] && condition(j) == JOURNAL_OK)
            return true;
    }
    return false;
}
bool journal_receive(journal *j, const work_msg *msg) { (void)j; (void)msg; return false; }
journal_condition journal_state(const journal *j) { return j->condition; }
