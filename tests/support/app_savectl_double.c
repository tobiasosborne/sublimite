/* A savectl behind the signed header until v2-0fv.32 lands: one straight
 * road through a save on the real file and journal modules, with scripted
 * refusals, failures and possible effects (app_script.h). It is a test
 * double: it repairs nothing and knows no recovery. */
#include <stdlib.h>
#include <string.h>

#include "app_script.h"
#include "savectl/savectl.h"

#define MAIL UINT32_C(0x53564442)

typedef enum job_kind { JOB_PREPARE, JOB_PUBLISH } job_kind;
typedef enum effect_step {
    STEP_NONE, STEP_FENCE, STEP_PREPARED, STEP_PREPARED_SYNC, STEP_DECLARED, STEP_FINISHED,
    STEP_FINISHED_SYNC, STEP_CANCELLED, STEP_CANCELLED_SYNC, STEP_PROTECT, STEP_PROTECT_SYNC,
    STEP_REPAIR /* waits for savectl_resolve */
} effect_step;

struct savectl {
    savectl_options o;
    savectl_model m;
    file_target binding;
    bool bound;
    /* the open transaction */
    piece_snapshot *snap;
    file_target dest;
    journal_capture_info info;
    journal_cutoff *cutoff;
    uint64_t save_id;
    file_temp temp;
    file_save_outcome outcome;
    file_expectation installed;
    uint32_t prefix_crc;
    int status;
    os_err oserr;
    job_kind kind;
    work_handle job;
    bool delivered;
    effect_step step;
    journal_request *request;
    bool foreign;          /* protection after a complete FINISHED or an event */
    bool token_open, keep;
    file_target observed;
    bool check;
    /* reload */
    file *reload;
    uint32_t reload_generation;
    bool reload_closing;
};

static void run(work_ctx *w)
{
    savectl *s = w->arg;
    if (s->kind == JOB_PREPARE) {
        app_script_hold(&app_script_shared->hold_temp, &app_script_shared->temp_waiting);
        s->status = file_temp_prepare(&s->temp, s->dest.path, s->snap, &s->dest.expectation, 0,
                                      &s->oserr);
        int err = atomic_exchange(&app_script_shared->fail_temp, 0);
        if (err && s->status == FILE_OK) {
            file_temp_discard(&s->temp);
            s->status = FILE_ERR_IO;
            s->oserr = (os_err)err;
        }
        atomic_fetch_add(&app_script_shared->temps, 1);
    } else {
        s->status = file_temp_publish(&s->temp, &s->outcome);
        s->oserr = s->outcome.oserr;
        if (s->status == FILE_OK)
            s->status = file_temp_verify(&s->temp, &s->installed, &s->prefix_crc, &s->oserr);
    }
    work_msg m = { .kind = MAIL, .generation = w->generation };
    memcpy(m.data, &s, sizeof s);
    (void)work_publish(w, &m);
}

static void submit(savectl *s, job_kind kind)
{
    s->kind = kind;
    s->delivered = false;
    s->job = work_submit(s->o.pool, (work_job){ .fn = run, .arg = s, .generation = 1, .cls = WORK_BULK });
    ASSERT(s->job.epoch);
}

static void cut(app_save_cut at)
{
    if (atomic_load(&app_script_shared->cut) != (int)at) return;
    atomic_store(&app_script_shared->reached, (int)at);
    for (;;) (void)pause();
}

static void identity(const os_stat *st, journal_wire_identity *w)
{
    *w = (journal_wire_identity){ st->id.volume, st->id.index[0], st->id.index[1], st->size,
                                  st->mtime_ns, st->ctime_ns };
}

static void target_of(const file_target *t, bool bound, journal_target *out)
{
    *out = (journal_target){ .binding = JOURNAL_TARGET_UNTITLED };
    if (!bound) return;
    out->binding = JOURNAL_TARGET_BOUND;
    out->path = (const uint8_t *)t->path;
    out->path_len = strlen(t->path);
    if (t->expectation.presence == FILE_PRESENT) {
        out->presence = JOURNAL_PRESENT;
        identity(&t->expectation.stat, &out->expected);
    }
}

static void fail(savectl *s, savectl_err e, savectl_origin from, int code, int native)
{
    s->m.failure = (savectl_failure){ e, from, code, native };
}

savectl_err savectl_create(savectl **out, const savectl_options *o)
{
    app_script_map();
    ASSERT(o->session.checkpoint && o->session.fence && o->session.release_fence && o->log);
    savectl *s = calloc(1, sizeof *s);
    ASSERT(s);
    s->o = *o;
    s->o.recovery = NULL;
    if (o->binding) {
        s->binding = *o->binding;
        s->bound = true;
    }
    if (o->source) (void)file_source_retain(o->source);
    s->m = (savectl_model){ .phase = SAVECTL_IDLE_CLEAN, .current_id = o->current_id,
                            .saved_id = o->saved_id, .dirty = o->current_id != o->saved_id || !o->saved_id };
    if (o->recovery && o->recovery->intended && !o->binding &&
        o->recovery->intended->binding == JOURNAL_TARGET_BOUND) {
        s->m.phase = SAVECTL_IDLE_CHANGED;
        fail(s, SAVECTL_CHANGED, SAVECTL_CONTROLLER, 0, 0);
    }
    *out = s;
    return SAVECTL_OK;
}

static void refresh(savectl *s) { s->m.dirty = !s->m.saved_id || s->m.saved_id != s->m.current_id; }

void savectl_content_identity(savectl *s, uint64_t id)
{
    s->m.current_id = id;
    refresh(s);
}

savectl_model savectl_get_model(const savectl *s) { return s->m; }

const file_expectation *savectl_target_identity(const savectl *s)
{
    return s->bound ? &s->binding.expectation : NULL;
}

savectl_err savectl_save_request(savectl *s, const savectl_request *r)
{
    int e = atomic_exchange(&app_script_shared->refuse_request, 0);
    if (e) return (savectl_err)e;
    if (s->m.closing != SAVECTL_OPEN) return SAVECTL_CLOSED;
    if (s->m.phase == SAVECTL_IDLE_CHANGED) return SAVECTL_CHANGED;
    if (s->m.phase != SAVECTL_IDLE_CLEAN || r->content_id != s->m.current_id) return SAVECTL_BUSY;
    journal_err je = journal_capture(s->o.log, s->o.buffer_id, r->displaced_key,
                                     strlen(r->destination->path), &s->info, &s->cutoff);
    if (je == JOURNAL_WAIT) return SAVECTL_BUSY;
    if (je != JOURNAL_OK) return SAVECTL_LIMIT;
    atomic_fetch_add(&app_script_shared->captures, 1);
    s->snap = piece_snapshot_retain(r->snapshot);
    s->dest = *r->destination;
    s->save_id = r->content_id;
    s->token_open = true;
    s->m.request_id = s->info.token;
    s->m.outcome = SAVECTL_ADMITTED;
    s->m.phase = SAVECTL_PREPARING;
    s->m.failure = (savectl_failure){ 0 };
    cut(CUT_CAPTURED);
    submit(s, JOB_PREPARE);
    return SAVECTL_OK;
}

static void settle(savectl *s, savectl_destination_result result)
{
    savectl_settlement end = { .result = result };
    if (result == SAVECTL_INSTALLED) {
        end.installed.key = s->info.new_key;
        end.installed.stat = s->installed.stat;
    }
    s->o.session.release_fence(s->o.session.ctx, s->info.token, end);
    journal_cutoff_release(s->cutoff);
    s->cutoff = NULL;
    s->token_open = false;
    if (s->snap) piece_snapshot_release(s->snap);
    s->snap = NULL;
    file_temp_discard(&s->temp);
    file_temp_forget(&s->temp);
}

static savectl_err append(savectl *s, journal_record_type type, const uint8_t *p, size_t n)
{
    journal_record r = { type, type == JOURNAL_REC_GENERATION ? 0 : s->o.buffer_id, p, n };
    journal_err e = journal_append(s->o.log, &r, &s->request);
    return e == JOURNAL_OK ? SAVECTL_OK : SAVECTL_BUSY;
}

/* The step's own request: 0 waiting, 1 done, -1 failed. */
static int poll(savectl *s, journal_position *at)
{
    journal_result r = journal_request_result(s->request);
    if (r.status == JOURNAL_WAIT) return 0;
    journal_request_release(s->request);
    s->request = NULL;
    if (at) *at = r.position;
    if (r.status == JOURNAL_OK) return 1;
    fail(s, SAVECTL_JOURNAL_IO, SAVECTL_JOURNAL, (int)r.status, r.native_error);
    return -1;
}

static bool sync_to(savectl *s, journal_position at)
{
    return journal_sync(s->o.log, s->cutoff, at, &s->request) == JOURNAL_OK;
}

static bool prepared(savectl *s)
{
    uint8_t p[5000];
    size_t n = 0;
    journal_save v = { .phase = JOURNAL_SAVE_PREPARED, .token = s->info.token };
    v.prepared.previous_key = s->info.prior_key;
    v.prepared.new_key = s->info.new_key;
    v.prepared.snapshot_sequence = s->info.position.sequence;
    v.prepared.saved_content_id = s->save_id;
    if (s->dest.expectation.presence == FILE_PRESENT) {
        v.prepared.expected_presence = JOURNAL_PRESENT;
        identity(&s->dest.expectation.stat, &v.prepared.expected);
    }
    v.prepared.witness = (journal_save_witness){ s->temp.witness.volume, s->temp.witness.index_low,
        s->temp.witness.index_high, s->temp.witness.size, s->temp.witness.content_crc32c };
    v.prepared.path = (const uint8_t *)s->dest.path;
    v.prepared.path_len = strlen(s->dest.path);
    ASSERT(journal_save_encode(p, sizeof p, &n, &v) == JOURNAL_CODEC_OK);
    return append(s, JOURNAL_REC_SAVE, p, n) == SAVECTL_OK;
}

static bool declared(savectl *s)
{
    uint8_t p[5000];
    size_t n = 0;
    journal_generation g = { .key = s->info.new_key, .prefix_crc32c = s->prefix_crc,
                             .location = (const uint8_t *)s->dest.path,
                             .location_len = strlen(s->dest.path) };
    identity(&s->installed.stat, &g.identity);
    g.prefix_len = (uint32_t)(g.identity.size < 4096 ? g.identity.size : 4096);
    ASSERT(journal_generation_encode(p, sizeof p, &n, &g) == JOURNAL_CODEC_OK);
    return append(s, JOURNAL_REC_GENERATION, p, n) == SAVECTL_OK;
}

static bool finished(savectl *s)
{
    uint8_t p[5000];
    size_t n = 0;
    journal_save v = { .phase = JOURNAL_SAVE_FINISHED, .token = s->info.token };
    v.finished.installed_key = s->info.new_key;
    v.finished.snapshot_sequence = s->info.position.sequence;
    v.finished.saved_content_id = s->save_id;
    v.finished.path = (const uint8_t *)s->dest.path;
    v.finished.path_len = strlen(s->dest.path);
    ASSERT(journal_save_encode(p, sizeof p, &n, &v) == JOURNAL_CODEC_OK);
    return append(s, JOURNAL_REC_SAVE, p, n) == SAVECTL_OK;
}

static bool cancelled(savectl *s)
{
    uint8_t p[256];
    size_t n = 0;
    journal_save v = { .phase = JOURNAL_SAVE_CANCELLED, .token = s->info.token };
    v.cancelled.outcome = JOURNAL_SAVE_CANCEL_PRIOR_TARGET;
    ASSERT(journal_save_encode(p, sizeof p, &n, &v) == JOURNAL_CODEC_OK);
    return append(s, JOURNAL_REC_SAVE, p, n) == SAVECTL_OK;
}

static void idle(savectl *s, savectl_phase phase)
{
    s->m.phase = phase;
    s->step = STEP_NONE;
    refresh(s);
}

static void job_done(savectl *s)
{
    s->delivered = false;
    s->job = (work_handle){ 0 };
    if (s->kind == JOB_PREPARE) {
        if (s->status != FILE_OK) {
            fail(s, s->status == FILE_ERR_CHANGED ? SAVECTL_CHANGED : SAVECTL_FILE_IO, SAVECTL_FILE,
                 s->status, (int)s->oserr);
            s->m.outcome = SAVECTL_SAVE_FAILED;
            settle(s, SAVECTL_PRIOR);
            idle(s, SAVECTL_IDLE_CLEAN);
            return;
        }
        cut(CUT_TEMP);
        s->step = STEP_FENCE;
        return;
    }
    if (s->status != FILE_OK) {
        fail(s, SAVECTL_FILE_IO, SAVECTL_FILE, s->status, (int)s->oserr);
        s->m.phase = SAVECTL_RECOVERY_PENDING_CLEAN;
        s->step = STEP_CANCELLED;
        return;
    }
    cut(CUT_RENAMED);
    s->m.phase = SAVECTL_FINISHING;
    s->step = STEP_DECLARED;
    if (app_script_once(&app_script_shared->fail_finish)) {
        fail(s, SAVECTL_JOURNAL_IO, SAVECTL_JOURNAL, JOURNAL_IO, OS_E_IO);
        s->step = STEP_REPAIR;
    }
}

/* Protection of a changed binding: a by-value checkpoint naming the target,
 * then its barrier. */
static void protect(savectl *s)
{
    journal_target t;
    target_of(s->keep ? &s->observed : &s->binding, s->bound, &t);
    if (s->o.session.checkpoint(s->o.session.ctx, &t, &s->request) == SAVECTL_OK)
        s->step = STEP_PROTECT_SYNC;
}

static bool issued(savectl *s, effect_step from)
{
    switch (from) {
    case STEP_FENCE: {
        os_identity in = { s->temp.witness.volume, { s->temp.witness.index_low, s->temp.witness.index_high } };
        savectl_err e = s->o.session.fence(s->o.session.ctx, s->info.token, in);
        if (e == SAVECTL_OK) s->step = STEP_PREPARED;
        return e == SAVECTL_OK;
    }
    case STEP_PREPARED: return s->request || prepared(s);
    case STEP_DECLARED: return s->request || declared(s);
    case STEP_FINISHED: return s->request || finished(s);
    case STEP_CANCELLED: return s->request || cancelled(s);
    case STEP_PROTECT: protect(s); return false;
    case STEP_NONE: case STEP_PREPARED_SYNC: case STEP_FINISHED_SYNC: case STEP_CANCELLED_SYNC:
    case STEP_PROTECT_SYNC: case STEP_REPAIR: break;
    }
    return s->request != NULL;
}

static void visible(savectl *s)
{
    journal_position at;
    int got = poll(s, &at);
    if (got == 0) return;
    if (got < 0) {
        if (s->step != STEP_PROTECT_SYNC) s->step = STEP_REPAIR;
        else s->step = STEP_PROTECT;
        return;
    }
    switch (s->step) {
    case STEP_PREPARED: if (sync_to(s, at)) s->step = STEP_PREPARED_SYNC; break;
    case STEP_PREPARED_SYNC:
        cut(CUT_PREPARED);
        s->step = STEP_NONE;
        s->m.phase = SAVECTL_WRITING;
        submit(s, JOB_PUBLISH);
        break;
    case STEP_DECLARED: cut(CUT_DECLARED); s->step = STEP_FINISHED; break;
    case STEP_FINISHED:
        cut(CUT_FINISHED);
        if (app_script_once(&app_script_shared->foreign_after_finish)) {
            fail(s, SAVECTL_CHANGED, SAVECTL_CONTROLLER, 0, 0);
            s->m.outcome = SAVECTL_SAVE_FAILED;
            s->m.saved_id = 0;
            idle(s, SAVECTL_IDLE_CHANGED);
            s->foreign = true;
            s->binding = s->dest;
            s->bound = true;
            s->step = STEP_PROTECT;
            break;
        }
        if (sync_to(s, at)) s->step = STEP_FINISHED_SYNC;
        break;
    case STEP_FINISHED_SYNC:
        cut(CUT_DURABLE);
        s->binding = s->dest;
        s->binding.expectation = s->installed;
        s->bound = true;
        s->m.saved_id = s->save_id;
        s->m.outcome = SAVECTL_SAVED;
        settle(s, SAVECTL_INSTALLED);
        idle(s, SAVECTL_IDLE_CLEAN);
        break;
    case STEP_CANCELLED: if (sync_to(s, at)) s->step = STEP_CANCELLED_SYNC; break;
    case STEP_CANCELLED_SYNC:
        s->m.outcome = SAVECTL_CANCELLED;
        settle(s, SAVECTL_PRIOR);
        idle(s, SAVECTL_IDLE_CLEAN);
        break;
    case STEP_PROTECT_SYNC:
        /* The double settles at the checkpoint itself, without its barrier. */
        if (s->foreign && s->token_open) settle(s, SAVECTL_FOREIGN);
        if (s->keep) {
            s->binding = s->observed;
            s->m.saved_id = 0;
            s->keep = false;
            s->m.failure = (savectl_failure){ 0 };
            idle(s, SAVECTL_IDLE_CLEAN);
        }
        s->step = STEP_NONE;
        s->foreign = false;
        break;
    case STEP_NONE: case STEP_FENCE: case STEP_PROTECT: case STEP_REPAIR: break;
    }
}

static void check(savectl *s)
{
    s->check = false;
    if (!s->bound || s->m.phase != SAVECTL_IDLE_CLEAN) return;
    file_expectation now;
    os_err err;
    if (file_expectation_observe_path(s->binding.path, &now, &err) != FILE_OK) return;
    if (file_expectation_diff(&s->binding.expectation, &now) == FILE_CHG_NONE) return;
    s->m.saved_id = 0;
    fail(s, SAVECTL_CHANGED, SAVECTL_CONTROLLER, 0, 0);
    idle(s, SAVECTL_IDLE_CHANGED);
    s->step = STEP_PROTECT;
}

static void reload_step(savectl *s)
{
    file *f = s->reload;
    if (!f || !s->reload_closing || !file_close_ready(f)) return;
    file_close_finish(f);
    free(f);
    s->reload = NULL;
    s->reload_closing = false;
}

static bool can_step(const savectl *s)
{
    if (s->delivered || (s->check && s->m.phase == SAVECTL_IDLE_CLEAN)) return true;
    if (s->request) return journal_request_result(s->request).status != JOURNAL_WAIT;
    if (journal_state(s->o.log) != JOURNAL_HEALTHY) return false;
    return s->step == STEP_PREPARED || s->step == STEP_DECLARED || s->step == STEP_FINISHED ||
           s->step == STEP_CANCELLED;
}

bool savectl_runnable(const savectl *s) { return can_step(s); }

void savectl_tick(savectl *s)
{
    reload_step(s);
    if (s->delivered && work_handle_finished(s->o.pool, s->job)) job_done(s);
    if (s->check) check(s);
    if (issued(s, s->step) && s->request) visible(s);
}

bool savectl_receive(savectl *s, const work_msg *m)
{
    if (m->kind == MAIL) {
        savectl *to;
        memcpy(&to, m->data, sizeof to);
        if (to != s) return false;
        s->delivered = true;
        return true;
    }
    file_msg got;
    if (!s->reload || s->reload_closing || file_msg_decode(m, &got) != 0 || got.f != s->reload) return false;
    if (got.kind == FILE_MSG_OPEN_FAILED) {
        fail(s, SAVECTL_FILE_IO, SAVECTL_FILE, got.status, got.oserr);
        file_close_begin(s->reload);
        s->reload_closing = true;
        idle(s, s->bound && s->m.saved_id ? SAVECTL_IDLE_CLEAN : SAVECTL_IDLE_CHANGED);
    }
    return true;
}

savectl_err savectl_resolve(savectl *s)
{
    if (s->step != STEP_REPAIR) return SAVECTL_BUSY;
    s->m.failure = (savectl_failure){ 0 };
    s->step = s->m.phase == SAVECTL_FINISHING ? STEP_DECLARED : STEP_CANCELLED;
    return SAVECTL_OK;
}

void savectl_file_event(savectl *s) { s->check = true; }

static bool open_idle(const savectl *s, savectl_err *e)
{
    int scripted = atomic_exchange(&app_script_shared->refuse_action, 0);
    *e = scripted ? (savectl_err)scripted : s->m.closing != SAVECTL_OPEN ? SAVECTL_CLOSED : SAVECTL_OK;
    if (*e == SAVECTL_OK && ((s->m.phase != SAVECTL_IDLE_CLEAN && s->m.phase != SAVECTL_IDLE_CHANGED) ||
                             s->step != STEP_NONE || !s->bound || s->reload)) *e = SAVECTL_BUSY;
    return *e == SAVECTL_OK;
}

savectl_err savectl_reload(savectl *s)
{
    savectl_err e;
    if (!open_idle(s, &e)) return e;
    s->reload = calloc(1, sizeof *s->reload);
    ASSERT(s->reload);
    file_open_opts opts = { .generation = ++s->reload_generation };
    ASSERT(file_open_begin(s->reload, s->o.pool, s->binding.path, &opts) == FILE_OK);
    s->m.phase = SAVECTL_RELOADING;
    s->m.failure = (savectl_failure){ 0 };
    return SAVECTL_OK;
}

savectl_err savectl_take_reload(savectl *s, uint64_t new_id, savectl_reload_result *out)
{
    if (s->m.closing != SAVECTL_OPEN) return SAVECTL_CLOSED;
    if (!s->reload || s->reload_closing || !file_open_ready(s->reload)) return SAVECTL_BUSY;
    piece_tree *t;
    if (file_open_tree(s->reload, s->o.reserve, &t) != FILE_OK) return SAVECTL_NOMEM;
    s->binding.expectation = *file_baseline(s->reload);
    file_source *old = s->o.source;
    if (file_source_acquire(s->reload, &s->o.source) != FILE_OK) s->o.source = NULL;
    if (old) file_source_release(old);
    *out = (savectl_reload_result){ t, s->reload };
    s->reload = NULL;
    s->m.current_id = s->m.saved_id = new_id;
    idle(s, SAVECTL_IDLE_CLEAN);
    return SAVECTL_OK;
}

savectl_err savectl_keep(savectl *s)
{
    savectl_err e;
    if (!open_idle(s, &e)) return e;
    if (s->m.phase != SAVECTL_IDLE_CHANGED) return SAVECTL_BUSY;
    os_err err;
    s->observed = s->binding;
    if (file_expectation_observe_path(s->binding.path, &s->observed.expectation, &err) != FILE_OK)
        return SAVECTL_FILE_IO;
    s->keep = true;
    s->step = STEP_PROTECT;
    return SAVECTL_OK;
}

savectl_err savectl_rebase_target(savectl *s, const file_target *binding)
{
    if (s->m.closing != SAVECTL_OPEN) return SAVECTL_CLOSED;
    s->bound = binding != NULL;
    if (binding) s->binding = *binding;
    return SAVECTL_OK;
}

void savectl_close_begin(savectl *s)
{
    s->m.closing = SAVECTL_CLOSE_PENDING;
    if (s->reload && !s->reload_closing) {
        file_close_begin(s->reload);
        s->reload_closing = true;
        idle(s, SAVECTL_IDLE_CLEAN);
    }
}

savectl_err savectl_destroy(savectl *s)
{
    bool resting = s->m.phase == SAVECTL_IDLE_CLEAN || s->m.phase == SAVECTL_IDLE_CHANGED;
    if (s->m.closing != SAVECTL_CLOSE_PENDING || !resting || s->token_open || s->request || s->reload ||
        !work_handle_finished(s->o.pool, s->job)) return SAVECTL_BUSY;
    if (s->o.source) file_source_release(s->o.source);
    free(s);
    return SAVECTL_OK;
}
