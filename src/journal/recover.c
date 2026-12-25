/* The recovery session: one step at a time, the worker reads and the UI owns
 * every tree, the writer and the image's descriptor. */
#include "journal/recover.h"

#include <string.h>

#define RECOVERY_MAIL UINT32_C(0x4a524356) /* "JRCV" */
/* (G) Members one UI turn replays: with RECOVERY_WINDOW literal bytes it keeps
 * a turn's work bounded whatever the image holds. */
#define TURN_MEMBERS 256u

/* ---- the worker's side ---- */

static void run_step(journal_recovery *r, work_ctx *w)
{
    switch (r->step) {
    case STEP_LOAD:
        journal_recovery_load(r);
        if (r->status == JOURNAL_OK) r->status = journal_recovery_index(r);
        for (size_t i = 0; r->status == JOURNAL_OK && i < r->delivered_count && !work_should_stop(w); i++)
            journal_recovery_choose(r, r->delivered[i], w);
        return;
    case STEP_CHOOSE: journal_recovery_choose(r, r->delivered[r->at], w); return;
    case STEP_FETCH: journal_recovery_fetch(r, r->range, r->range_offset, r->range_bytes); return;
    case STEP_SETTLE: journal_recovery_settle(r); return;
    case STEP_BUFFER:
    case STEP_ACQUIRE:
    case STEP_CLOSE:
    case STEP_REPLAY:
    case STEP_FINISH: ASSERT(false); return; /* not a job */
    }
}

/* The message is the job's last touch of r; a refused one is sent again. */
static void recovery_job(work_ctx *w)
{
    journal_recovery *r = w->arg;
    if (r->phase == JOB_RUN) run_step(r, w);
    r->phase = JOB_DELIVER;
    work_msg m = {.kind = RECOVERY_MAIL, .generation = w->generation};
    memcpy(m.data, &r, sizeof r);
    if (!work_publish(w, &m)) (void)work_continue(w);
}

static void lend(journal_recovery *r)
{
    r->phase = JOB_RUN;
    r->lease = LEASE_LENT; /* before the submit: the worker may answer at once */
    r->job = work_submit(r->pool, (work_job){.fn = recovery_job, .arg = r, .generation = RECOVERY_MAIL,
                                         .cls = WORK_BULK});
    if (!r->job.epoch) r->lease = LEASE_REFUSED;
}

/* ---- the source file ---- */

static void close_source(journal_recovery *r, recovery_step then)
{
    file_close_begin(&r->source);
    r->step = STEP_CLOSE;
    r->after_close = then;
}

static void acquire(journal_recovery *r)
{
    const proof *p = r->delivered[r->at]->source;
    char path[OS_PATH_MAX];
    memcpy(path, p->path, p->path_len);
    path[p->path_len] = 0;
    r->lease = LEASE_LENT;
    if (file_open_begin(&r->source, r->pool, path, NULL) == FILE_OK) return;
    /* The pool is full; the object goes back to its zeroed state. */
    file_close_begin(&r->source);
    file_close_finish(&r->source);
    r->source = (file){0};
    r->lease = LEASE_REFUSED;
}

static bool still_proven(const proof *p, const file_expectation *now)
{
    const os_stat *st = &now->stat;
    return now->presence == FILE_PRESENT && st->id.volume == p->identity.volume &&
           st->id.index[0] == p->identity.index_low && st->id.index[1] == p->identity.index_high &&
           st->size == p->identity.size && st->mtime_ns == p->identity.mtime_ns &&
           st->ctime_ns == p->identity.ctime_ns;
}

static void begin_replay(journal_recovery *r)
{
    const lost_buffer *b = r->delivered[r->at];
    const journal_origin *o = b->origin;
    r->operation = o && o->test == JOURNAL_INDEPENDENT_TEXT ? o->source
                                                            : journal_recovery_suffix(b, o ? o->covered : 0);
    r->member = NULL;
}

/* The file is open, or it is not what was proven a moment ago. */
static void acquired(journal_recovery *r, const file_msg *m)
{
    lost_buffer *b = r->delivered[r->at];
    if (m->kind == FILE_MSG_PREFIX_READY) return;
    r->lease = LEASE_UI;
    if (m->status == FILE_ERR_NOMEM) r->status = JOURNAL_NOMEM;
    if (m->status == FILE_ERR_NOSPC) b->verdict = JOURNAL_LIMIT; /* no fault slot left: a later start can */
    if (r->status != JOURNAL_OK) {
        close_source(r, STEP_FINISH);
    } else if (b->verdict != JOURNAL_OK) {
        close_source(r, STEP_BUFFER);
    } else if (m->status != FILE_OK || !still_proven(b->source, file_baseline(&r->source))) {
        b->source->state = PROOF_BAD;
        close_source(r, STEP_CHOOSE);
    } else {
        int e = file_open_tree(&r->source, r->reserve, &b->tree);
        bool alone = !b->origin || b->origin->test == JOURNAL_INDEPENDENT_TEXT;
        /* The text does not come from the file, only its ranges do. */
        if (e == FILE_OK && alone &&
            piece_replace(b->tree, 0, piece_length(piece_tree_view(b->tree)), NULL, 0) != PIECE_OK)
            e = FILE_ERR_NOMEM;
        if (e != FILE_OK) r->status = JOURNAL_NOMEM;
        else begin_replay(r);
        close_source(r, e == FILE_OK ? STEP_REPLAY : STEP_FINISH);
    }
}

/* ---- text ---- */

static void next_text(journal_recovery *r)
{
    if (r->at == r->delivered_count) {
        r->step = STEP_SETTLE;
        return;
    }
    lost_buffer *b = r->delivered[r->at];
    if (b->verdict != JOURNAL_OK) {
        r->at++;
    } else if (b->source) {
        r->step = STEP_ACQUIRE;
    } else if (piece_open_copy(r->reserve, NULL, 0, &b->tree) == PIECE_OK) {
        begin_replay(r);
        r->step = STEP_REPLAY;
    } else {
        r->status = JOURNAL_NOMEM;
        r->step = STEP_FINISH;
    }
}

/* A command group replays under one piece checkpoint; checkpoint slices and
 * lone operations need none. */
static bool grouped(const journal_recovery *r)
{
    return journal_frame_at(r->image, r->operation->final).type == JOURNAL_REC_COMMAND_COMMIT;
}

static void member_done(journal_recovery *r)
{
    lost_buffer *b = r->delivered[r->at];
    r->range_done = 0;
    r->member = r->member->next;
    if (r->member) return;
    if (grouped(r)) piece_checkpoint_commit(b->tree);
    r->operation = b->origin && r->operation == b->origin->source ? journal_recovery_suffix(b, b->origin->covered)
                                                                  : r->operation->next_owner_command;
}

/* A range of a file that is not under this tree, copied one window at a time. */
static void next_window(journal_recovery *r, const journal_restore *v)
{
    uint64_t left = v->len - r->range_done;
    r->range = journal_find(r->proofs, r->proof_count, sizeof(proof), r->member->declaration);
    r->range_offset = v->source_offset + r->range_done;
    r->range_bytes = left < RECOVERY_WINDOW ? (size_t)left : RECOVERY_WINDOW;
    r->step = STEP_FETCH;
}

/* Applies the current member; *bytes grows by the literals copied. The dry run
 * has checked every bound, so only storage can refuse. */
static piece_err replay_member(journal_recovery *r, size_t *bytes)
{
    const lost_buffer *b = r->delivered[r->at];
    journal_frame f = journal_frame_at(r->image, r->member->offset);
    journal_insert in;
    journal_delete del;
    journal_restore res;
    if (journal_insert_decode(&f, &in) == JOURNAL_CODEC_OK) {
        *bytes += in.len;
        return piece_replace(b->tree, in.destination, 0, in.bytes, in.len);
    }
    if (journal_delete_decode(&f, &del) == JOURNAL_CODEC_OK)
        return piece_replace(b->tree, del.destination, del.len, NULL, 0);
    if (journal_restore_decode(&f, &res) != JOURNAL_CODEC_OK) return PIECE_OK; /* descriptor, TARGET */
    if (b->source && b->source->key == res.generation_key) {
        piece_span from = {.src = res.source_offset, .len = res.len};
        return piece_replace_spans(b->tree, res.destination, 0, &from, NULL, 1);
    }
    next_window(r, &res);
    return PIECE_OK;
}

static void replay(journal_recovery *r)
{
    piece_tree *t = r->delivered[r->at]->tree;
    size_t bytes = 0;
    for (size_t i = 0; r->operation && i < TURN_MEMBERS && bytes < RECOVERY_WINDOW; i++) {
        piece_err e = PIECE_OK;
        if (!r->member) {
            if (grouped(r)) e = piece_checkpoint_begin(t);
            if (e == PIECE_OK) r->member = r->operation->frames; /* non-NULL while an operation is under way */
        }
        if (e == PIECE_OK) e = replay_member(r, &bytes);
        if (e != PIECE_OK) {
            r->status = JOURNAL_NOMEM;
            r->step = STEP_FINISH;
            return;
        }
        if (r->step == STEP_FETCH) return;
        member_done(r);
    }
    if (r->operation) return;
    r->at++;
    r->step = STEP_BUFFER;
}

static void drop_tree(journal_recovery *r, lost_buffer *b)
{
    if (!b->tree) return;
    if (r->member && b == r->delivered[r->at]) {
        if (grouped(r)) piece_checkpoint_abort(b->tree);
        r->member = NULL;
    }
    piece_close(b->tree);
    b->tree = NULL;
}

static void fetched(journal_recovery *r)
{
    lost_buffer *b = r->delivered[r->at];
    if (r->range->state == PROOF_BAD) {
        drop_tree(r, b);
        r->range_done = 0;
        r->step = STEP_CHOOSE;
        return;
    }
    journal_frame f = journal_frame_at(r->image, r->member->offset);
    journal_restore res;
    journal_codec_err err = journal_restore_decode(&f, &res);
    ASSERT(err == JOURNAL_CODEC_OK); /* next_window came from it */
    r->step = STEP_REPLAY;
    if (piece_replace(b->tree, res.destination + r->range_done, 0, r->window, r->range_bytes) != PIECE_OK) {
        r->status = JOURNAL_NOMEM;
        r->step = STEP_FINISH;
        return;
    }
    r->range_done += r->range_bytes;
    if (r->range_done == res.len) member_done(r);
    else next_window(r, &res);
}

/* ---- the writer ---- */

/* Funds every open save before the image is touched: an image too full to end
 * one is refused (A37). */
static void fund_writer(journal_recovery *r)
{
    journal_known *k = &r->known;
    source *sources = (source *)(uintptr_t)k->sources;
    for (size_t i = 0; i < r->proof_count; i++) {
        const proof *p = &r->proofs[i];
        source *s = journal_find(sources, k->source_count, sizeof *s, p->key);
        if (s && p->kind == PROOF_DECLARED && p->source == SOURCE_ACTIVE && p->state != PROOF_GOOD)
            s->decl.flags |= JOURNAL_GENERATION_VALUE_ONLY;
    }
    for (size_t i = 0; i < r->delivered_count; i++) {
        const lost_buffer *b = r->delivered[i];
        if (!b->prepared) continue;
        journal_frame f = journal_frame_at(r->image, (size_t)b->prepared->frame);
        journal_save save;
        journal_codec_err err = journal_save_decode(&f, &save);
        ASSERT(err == JOURNAL_CODEC_OK); /* the index read it */
        source *displaced = journal_find(sources, k->source_count, sizeof *displaced, save.prepared.previous_key);
        if (displaced) displaced->decl.flags |= JOURNAL_GENERATION_VALUE_ONLY;
        k->saves[k->save_count++] = (journal_known_save){
            .owner = b->id, .token = save.token, .key = b->prepared->key,
            .sequence = save.prepared.snapshot_sequence, .destination_bytes = save.prepared.path_len};
    }
    const journal_logical_plan *plan = &r->plan;
    size_t end = plan->prefix.valid_bytes ? plan->prefix.valid_bytes : JOURNAL_PREAMBLE_BYTES;
    uint64_t keys = plan->generation_high_water;
    /* A new token is a new key, and must not meet an old token either. */
    if (r->highest_token > keys) keys = r->highest_token;
    r->status = journal_writer_restore(r->j, &(journal_writer_start){
        .generation_high_water = keys, .buffer_high_water = plan->buffer_high_water,
        .sequence = plan->prefix.last_sequence, .file_end = end, .byte_limit = r->byte_limit}, k);
    for (size_t i = 0; i < k->save_count; i++) {
        lost_buffer *b = journal_find(r->buffers, r->buffer_count, sizeof *b, k->saves[i].owner);
        b->pending = k->saves[i].cutoff;
    }
}

static void adopt(journal_recovery *r)
{
    r->step = STEP_FINISH;
    if (r->verdict == IMAGE_TORN && r->to == IMAGE_ON_DISK) /* in memory there is no tail */
        r->native_error = os_file_set_size(&r->file, r->plan.prefix.valid_bytes);
    r->status = r->native_error == OS_OK ? journal_writer_adopt(r->j, &r->file, r->to) : JOURNAL_IO;
    if (r->status == JOURNAL_OK) journal_writer_name(
        r->j, &r->home, journal_recovery_leaf(r), r->verdict == IMAGE_DAMAGED ? (os_identity){0} : r->named);
}

/* Everything the cursor has not handed out. */
static void drop_untaken(journal_recovery *r)
{
    for (size_t i = 0; i < r->delivered_count; i++) {
        lost_buffer *b = r->delivered[i];
        drop_tree(r, b);
        if (b->pending) journal_cutoff_release(b->pending);
        b->pending = NULL;
    }
    r->delivered_count = r->control_count = 0;
}

/* The last use of r here: the request may have no holder left. */
static void finish(journal_recovery *r)
{
    journal_err status = r->status;
    if (status != JOURNAL_OK) {
        drop_untaken(r);
        r->aside_count = 0; /* still on disk, and reported by the start that succeeds */
    } else {
        for (size_t i = 0; i < r->delivered_count; i++)
            if (r->delivered[i]->verdict != JOURNAL_OK) status = JOURNAL_SOURCE;
        if (r->aside_count) status = JOURNAL_DAMAGED;
    }
    journal_writer_recovered(r->j, status, r->native_error);
}

/* ---- the end before the end ---- */

/* The session is not wanted: everything rebuilt so far goes, and from here no
 * step touches the image. */
static void give_up(journal_recovery *r)
{
    r->status = JOURNAL_SUPERSEDED; /* nobody is left to read it */
    r->lease = LEASE_UI;
    if (r->step == STEP_CLOSE) r->after_close = STEP_FINISH;
    else r->step = STEP_FINISH;
}

void journal_recovery_abandon(journal_recovery *r)
{
    r->checking = (journal_checking){0};
    switch (r->lease) {
    case LEASE_UI:
    case LEASE_REFUSED:
        if (r->step != STEP_FINISH) give_up(r);
        return;
    case LEASE_LENT: break;
    case LEASE_RECALLED: ASSERT(false); return; /* the request goes once */
    }
    switch (r->step) {
    case STEP_LOAD:
    case STEP_CHOOSE:
    case STEP_FETCH:
        work_cancel(r->pool, r->job);
        r->lease = LEASE_RECALLED;
        return;
    case STEP_ACQUIRE: r->status = JOURNAL_SUPERSEDED; return; /* its message closes the file */
    case STEP_SETTLE: return; /* names on disk are being changed: that ends in order */
    case STEP_BUFFER:
    case STEP_CLOSE:
    case STEP_REPLAY:
    case STEP_FINISH: ASSERT(false); return; /* no job was out */
    }
}

/* ---- the turn ---- */

void journal_recovery_service(journal_recovery *r)
{
    switch (r->lease) {
    case LEASE_LENT: return;
    case LEASE_RECALLED:
        if (work_handle_finished(r->pool, r->job)) give_up(r);
        return;
    case LEASE_UI:
    case LEASE_REFUSED: break;
    }
    switch (r->step) {
    case STEP_LOAD:
    case STEP_FETCH:
    case STEP_CHOOSE:
    case STEP_SETTLE: lend(r); return;
    case STEP_ACQUIRE: acquire(r); return;
    case STEP_BUFFER:
        next_text(r);
        if (r->step == STEP_SETTLE) fund_writer(r);
        if (r->status != JOURNAL_OK) r->step = STEP_FINISH;
        return;
    case STEP_CLOSE:
        if (!file_close_ready(&r->source)) return;
        file_close_finish(&r->source);
        r->source = (file){0};
        r->step = r->after_close;
        return;
    case STEP_REPLAY: replay(r); return;
    case STEP_FINISH: finish(r); return;
    }
}

bool journal_recovery_runnable(const journal_recovery *r)
{
    if (r->step == STEP_CLOSE) return file_close_ready((file *)(uintptr_t)&r->source);
    return r->lease == LEASE_UI || (r->lease == LEASE_RECALLED && work_handle_finished(r->pool, r->job));
}

bool journal_recovery_receive(journal_recovery *r, const work_msg *m)
{
    if (r->step == STEP_ACQUIRE && r->lease == LEASE_LENT && m->slot_ == r->source.open_job.h.slot &&
        m->epoch_ == r->source.open_job.h.epoch) {
        file_msg got;
        if (file_msg_decode(m, &got) == 0) acquired(r, &got);
        return true;
    }
    journal_recovery *to;
    memcpy(&to, m->data, sizeof to);
    if ((m->kind != RECOVERY_MAIL && m->kind != RECOVERY_CHECKING) || to != r) return false;
    if (m->kind == RECOVERY_CHECKING) {
        checking_note n;
        memcpy(&n, m->data, sizeof n);
        r->checking = n.now;
        return true;
    }
    r->checking = (journal_checking){0};
    r->lease = LEASE_UI;
    if (r->status != JOURNAL_OK) {
        r->step = STEP_FINISH;
        return true;
    }
    switch (r->step) {
    case STEP_LOAD:
    case STEP_CHOOSE: r->step = STEP_BUFFER; break;
    case STEP_FETCH: fetched(r); break;
    case STEP_SETTLE: adopt(r); break;
    case STEP_BUFFER:
    case STEP_ACQUIRE:
    case STEP_CLOSE:
    case STEP_REPLAY:
    case STEP_FINISH: ASSERT(false); break; /* no job was out */
    }
    return true;
}

void journal_recovery_free(journal_recovery *r)
{
    drop_untaken(r);
    if (r->cursor != CURSOR_DAMAGE) journal_recovery_reported(r);
    os_file_close(&r->file);
    os_dir_close(&r->dir);
    os_dir_close(&r->home);
    base_arena_free(&r->aside_memory);
    base_arena_free(&r->index_memory);
    base_arena_free(&r->plan_memory);
    base_arena_free(&r->image_memory);
    base_arena memory = r->memory; /* holds r itself */
    base_arena_free(&memory);
}

/* ---- the calls ---- */

static journal_err recover_to(image_place to, journal **out, const char *path, work_pool *pool,
                              piece_reserve *reserve, uint64_t byte_limit, journal_request **recovery)
{
    ASSERT(out != NULL && path != NULL && pool != NULL && reserve != NULL && recovery != NULL);
    size_t len = strlen(path);
    const char *slash = strrchr(path, '/');
    size_t leaf = len - (slash ? (size_t)(slash - path) + 1 : 0);
    if (len >= OS_PATH_MAX || !leaf || leaf + ASIDE_SUFFIX > OS_NAME_MAX) return JOURNAL_LIMIT;
    base_arena memory = {0};
    size_t align = _Alignof(max_align_t);
    if (base_arena_init(&memory, sizeof(journal_recovery) + RECOVERY_WINDOW + 2 * align)) return JOURNAL_NOMEM;
    journal_recovery *r = base_arena_alloc(&memory, sizeof *r, align); /* zeroed: a fresh reservation */
    r->pool = pool;
    r->reserve = reserve;
    r->byte_limit = byte_limit;
    r->to = to;
    r->dir = r->home = (os_dir)OS_DIR_INIT;
    r->file = (os_file)OS_FILE_INIT;
    memcpy(r->path, path, len + 1);
    r->window = base_arena_alloc(&memory, RECOVERY_WINDOW, align);
    r->memory = memory;
    journal *j;
    journal_err e = journal_writer_new(&j, pool);
    if (e != JOURNAL_OK) {
        base_arena_free(&memory);
        return e;
    }
    r->j = j;
    *recovery = journal_writer_recovering(j, r);
    *out = j;
    lend(r);
    return JOURNAL_OK;
}

journal_err journal_recover_within(journal **out, const char *path, work_pool *pool, piece_reserve *reserve,
                                   uint64_t byte_limit, journal_request **recovery)
{
    return recover_to(IMAGE_ON_DISK, out, path, pool, reserve, byte_limit, recovery);
}

journal_err journal_recover(journal **out, const char *path, work_pool *pool, piece_reserve *reserve,
                            journal_request **recovery)
{
    return recover_to(IMAGE_ON_DISK, out, path, pool, reserve, (uint64_t)INT64_MAX, recovery);
}

journal_err journal_recover_to_memory(journal **out, const char *path, work_pool *pool, piece_reserve *reserve,
                                      journal_request **recovery)
{
    return recover_to(IMAGE_IN_MEMORY, out, path, pool, reserve, (uint64_t)INT64_MAX, recovery);
}

bool journal_recovery_checking(const journal_request *recovery, journal_checking *out)
{
    ASSERT(recovery != NULL && out != NULL);
    const journal_recovery *r = journal_request_recovery(recovery);
    ASSERT(r != NULL); /* a recovery request */
    if (!r->checking.path) return false;
    *out = r->checking;
    return true;
}

static journal_recovery_item buffer_item(journal_recovery *r, lost_buffer *b)
{
    bool recorded = b->id_there && b->id_at == b->boundary.sequence;
    uint64_t current = b->id_there;
    uint64_t saved = b->saved && b->saved->state == PROOF_GOOD ? b->saved_id : 0;
    if (!recorded && r->highest_id < UINT64_MAX) {
        current = ++r->highest_id;
    } else if (!recorded) { /* every id is taken: the last one again, and never clean */
        current = UINT64_MAX;
        saved = 0;
    }
    journal_recovery_item item = {.kind = JOURNAL_BUFFER};
    item.value.buffer.owner = b->id;
    item.value.buffer.current_id = current;
    item.value.buffer.saved_id = saved;
    item.value.buffer.tree = b->tree;
    item.value.buffer.pending = b->pending;
    b->tree = NULL;
    b->pending = NULL;
    return item;
}

static journal_recovery_item evidence(journal_err reason, aside of)
{
    journal_recovery_item item = {.kind = JOURNAL_EVIDENCE};
    item.value.evidence.reason = reason;
    item.value.evidence.name = of.name;
    item.value.evidence.image = of.image;
    item.value.evidence.size = of.size;
    return item;
}

bool journal_recovery_next(journal_request *recovery, journal_recovery_item *out)
{
    ASSERT(recovery != NULL && out != NULL);
    journal_recovery *r = journal_request_recovery(recovery);
    ASSERT(r != NULL); /* a recovery request */
    if (journal_request_result(recovery).status == JOURNAL_WAIT) return false;
    switch (r->cursor) {
    case CURSOR_DAMAGE:
        if (r->next < r->aside_count) {
            *out = evidence(JOURNAL_DAMAGED, r->asides[r->next++]);
            return true;
        }
        r->cursor = CURSOR_BUFFER;
        r->next = 0;
        break;
    case CURSOR_REASON:
        r->cursor = CURSOR_BUFFER;
        *out = evidence(r->delivered[r->next++]->verdict, (aside){r->path, r->image, r->size});
        return true;
    case CURSOR_BUFFER:
    case CURSOR_CONTROL: break;
    }
    if (r->cursor == CURSOR_BUFFER && r->next < r->delivered_count) {
        lost_buffer *b = r->delivered[r->next];
        *out = buffer_item(r, b);
        if (b->verdict == JOURNAL_OK) r->next++;
        else r->cursor = CURSOR_REASON;
        return true;
    }
    if (r->cursor == CURSOR_BUFFER) {
        r->cursor = CURSOR_CONTROL;
        r->next = 0;
    }
    if (r->next == r->control_count) return false;
    *out = (journal_recovery_item){.kind = JOURNAL_CONTROL,
                                   .value.control = journal_frame_at(r->image, (size_t)r->controls[r->next++])};
    return true;
}
