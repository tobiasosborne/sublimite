/* The save controller (docs/decisions/v2-0fv.32.md). One phase, one operation
 * slot. The slot is an operation and its transport; what a transaction still
 * owns is its cutoff, its requests and its temp. A worker job owns s->temp,
 * s->snapshot, s->dest and s->job from a successful submit until its handle is
 * finished; at every other moment the UI does. Completion is read from the
 * handle alone, so no message can be lost, repeated or late. */
#include "savectl/savectl.h"

#include <string.h>

#include "base/base.h"

typedef enum operation {
    OP_NONE,
    /* bulk jobs */
    OP_PREPARE, OP_PUBLISH, OP_BARRIER, OP_VERIFY, OP_CONFIRM, OP_ADOPT, OP_NAMESPACE,
    OP_DISCARD, OP_CHECK, OP_KEEP_OBSERVE, OP_KEEP_CONFIRM, OP_RECOVER, OP_RETIRE,
    /* the session */
    OP_FENCE,
    /* journal records and their barriers */
    OP_PREPARED, OP_PREPARED_SYNC, OP_DECLARE, OP_FINISH, OP_FINISH_SYNC, OP_CANCEL,
    OP_CANCEL_SYNC, OP_PROTECT, OP_PROTECT_SYNC, OP_KEEP_CHECKPOINT, OP_KEEP_SYNC,
    /* the acquisition of a reload: running, ready to take, being dropped */
    OP_ACQUIRE, OP_TAKE, OP_DROP
} operation;

typedef enum transport {
    IDLE,    /* no operation */
    READY,   /* the next tick issues it */
    BLOCKED, /* a dependency refused for now: every tick asks again */
    RUNNING, /* a job, a request or an acquisition is out */
    STOPPED  /* waits for resolve, Keep, a take or a file hint */
} transport;

typedef enum job_state { JOB_NOT_RUN, JOB_RAN } job_state;
/* UNSEEN: the look failed, and nothing depends on it. */
typedef enum verdict { SAME, DIFFERS, GONE, UNSEEN } verdict;
/* What closing may cost: the user's word that the text can go (A38 c). */
typedef enum word { KEEP_TEXT, DISCARD_TEXT } word;
/* What is known of this save's one rename. */
typedef enum exposure { NOT_RENAMED, PERHAPS_RENAMED } exposure;
typedef enum binding_kind { UNTITLED, BOUND, DETACHED } binding_kind;

/* A job's report. A queued job that a cancel removed leaves JOB_NOT_RUN. */
typedef struct job_report {
    job_state state;
    int rc;                    /* file_err of the operation */
    os_err oserr;
    file_pub pub;              /* PUBLISH, BARRIER */
    verdict destination, binding, source;
    file_expectation seen;     /* KEEP_OBSERVE, and the candidate of VERIFY */
    uint32_t prefix_crc32c;    /* VERIFY */
} job_report;

typedef enum request_role {
    R_PREPARED, R_DECLARED, R_FINISHED, R_CANCELLED, R_CHECKPOINT, R_BARRIER, R_ROLES
} request_role;

/* (P) journal.h section 6: 136 fixed bytes of PREPARED, the longest payload
 * written here, and its longest path. */
#define WIRE_MAX (136u + JOURNAL_PATH_MAX_BYTES)

struct savectl {
    base_arena arena; /* holds this object */
    savectl_session session;
    work_pool *pool;
    piece_reserve *reserve;
    journal *log;
    uint64_t buffer_id, current_id, saved_id, request_id;
    uint64_t revision;         /* counts published edits */
    uint64_t hinted, checked;  /* counts file hints; the last one answered */
    savectl_phase phase;
    savectl_closing closing;
    word text;
    savectl_outcome outcome;
    savectl_failure failure;

    operation op;
    transport transport;
    work_handle handle;
    job_report job;

    binding_kind bound;
    file_target binding;
    file_source *source, *retired;
    file_expectation kept;     /* Keep's accepted observation */

    /* The admitted save. cutoff is NULL when there is none. */
    journal_cutoff *cutoff;
    journal_capture_info capture;
    uint64_t content_id;
    piece_snapshot *snapshot;
    exposure renamed;
    file_target dest;
    file_temp temp;
    os_identity incoming;
    file_expectation installed;
    uint32_t prefix_crc32c;
    journal_request *request[R_ROLES];

    /* The reload. */
    struct file *acquired;
    piece_tree *tree;
    work_handle acquisition;
    int acquired_status;
    uint64_t reload_revision, reload_hint;
    savectl_phase former;

    uint8_t wire[WIRE_MAX];
};

/* ---- operations ------------------------------------------------------------ */

typedef enum op_class { CLASS_JOB, CLASS_RECORD, CLASS_BARRIER, CLASS_OTHER } op_class;

static op_class class_of(operation op)
{
    switch (op) {
    case OP_PREPARE: case OP_PUBLISH: case OP_BARRIER: case OP_VERIFY: case OP_CONFIRM:
    case OP_ADOPT: case OP_NAMESPACE: case OP_DISCARD: case OP_CHECK: case OP_KEEP_OBSERVE:
    case OP_KEEP_CONFIRM: case OP_RECOVER: case OP_RETIRE:
        return CLASS_JOB;
    case OP_PREPARED: case OP_DECLARE: case OP_FINISH: case OP_CANCEL: case OP_PROTECT:
    case OP_KEEP_CHECKPOINT:
        return CLASS_RECORD;
    case OP_PREPARED_SYNC: case OP_FINISH_SYNC: case OP_CANCEL_SYNC: case OP_PROTECT_SYNC:
    case OP_KEEP_SYNC:
        return CLASS_BARRIER;
    case OP_NONE: case OP_FENCE: case OP_ACQUIRE: case OP_TAKE: case OP_DROP:
        return CLASS_OTHER;
    }
    return CLASS_OTHER;
}

/* ---- small helpers -------------------------------------------------------- */

static void go(savectl *s, operation op) { s->op = op; s->transport = READY; }
static void block(savectl *s, operation op) { s->op = op; s->transport = BLOCKED; }
/* resolve (or its counterpart in the phase) starts op. */
static void stop(savectl *s, operation op) { s->op = op; s->transport = STOPPED; }
static void rest(savectl *s) { s->op = OP_NONE; s->transport = IDLE; }

static void drop(savectl *s, request_role role)
{
    if (s->request[role] != NULL) journal_request_release(s->request[role]);
    s->request[role] = NULL;
}

static savectl_err of_file(int rc)
{
    switch ((file_err)rc) {
    case FILE_OK: return SAVECTL_OK;
    case FILE_ERR_IO:
    case FILE_ERR_DIRSYNC: return SAVECTL_FILE_IO;
    case FILE_ERR_NOMEM: return SAVECTL_NOMEM;
    case FILE_ERR_NOTREG:
    case FILE_ERR_STATE: /* a mapped snapshot file did not create */
    case FILE_ERR_NOTSUP: return SAVECTL_UNSUPPORTED;
    case FILE_ERR_BUSY:
    case FILE_ERR_POOL: return SAVECTL_BUSY;
    case FILE_ERR_CHANGED:
    case FILE_ERR_CONFLICT: return SAVECTL_CHANGED;
    case FILE_ERR_CANCELLED: return SAVECTL_CLOSED;
    case FILE_ERR_NOSPC: return SAVECTL_LIMIT;
    case FILE_ERR_SOURCE: return SAVECTL_SOURCE;
    }
    return SAVECTL_FILE_IO;
}

static savectl_err of_journal(journal_err e)
{
    switch (e) {
    case JOURNAL_OK: return SAVECTL_OK;
    case JOURNAL_WAIT: return SAVECTL_BUSY;
    case JOURNAL_LIMIT: return SAVECTL_LIMIT;
    case JOURNAL_NOMEM: return SAVECTL_NOMEM;
    case JOURNAL_SOURCE: return SAVECTL_SOURCE;
    case JOURNAL_SUPERSEDED:
    case JOURNAL_DAMAGED:
    case JOURNAL_IO: return SAVECTL_JOURNAL_IO;
    }
    return SAVECTL_JOURNAL_IO;
}

static void blame(savectl *s, savectl_err e)
{
    s->failure = (savectl_failure){.error = e, .origin = SAVECTL_CONTROLLER};
}
static void blame_file(savectl *s, int rc, os_err native)
{
    s->failure = (savectl_failure){of_file(rc), SAVECTL_FILE, rc, (int)native};
}
static void blame_journal(savectl *s, journal_err e, int native)
{
    s->failure = (savectl_failure){of_journal(e), SAVECTL_JOURNAL, (int)e, native};
}
/* The destination is not what was accepted. Where nothing was expected, the
 * user hears that the name exists now. */
static void blame_destination(savectl *s)
{
    blame_file(s, FILE_ERR_CHANGED,
               s->dest.expectation.presence == FILE_ABSENT ? OS_E_EXIST : OS_OK);
}
/* A protection that fails says why; what it protects from stays the error. */
static void blame_protection(savectl *s, savectl_failure why)
{
    if (s->failure.error != SAVECTL_OK) why.error = s->failure.error;
    s->failure = why;
}

/* A name reaches the file system and the journal only if both can hold it. */
static os_err name_fault(const char path[OS_PATH_MAX])
{
    const char *end = memchr(path, '\0', OS_PATH_MAX);
    if (end == NULL) return OS_E_NAMETOOLONG;
    if (path[0] != '/') return OS_E_INVAL;
    if (end[-1] == '/') return OS_E_ISDIR;
    return strlen(strrchr(path, '/') + 1) >= OS_NAME_MAX ? OS_E_NAMETOOLONG : OS_OK;
}

static journal_wire_identity wire_of(const file_expectation *e)
{
    if (e->presence == FILE_ABSENT) return (journal_wire_identity){0};
    return (journal_wire_identity){e->stat.id.volume, e->stat.id.index[0], e->stat.id.index[1],
                                   e->stat.size, e->stat.mtime_ns, e->stat.ctime_ns};
}
static bool same_wire(const file_expectation *e, journal_presence presence,
                      const journal_wire_identity *w)
{
    journal_wire_identity x = wire_of(e);
    return (e->presence == FILE_PRESENT) == (presence == JOURNAL_PRESENT) &&
           x.volume == w->volume && x.index_low == w->index_low && x.index_high == w->index_high &&
           x.size == w->size && x.mtime_ns == w->mtime_ns && x.ctime_ns == w->ctime_ns;
}
static file_expectation expectation_of(journal_presence presence, const journal_wire_identity *w)
{
    file_expectation e = {.presence = FILE_ABSENT};
    if (presence == JOURNAL_PRESENT) {
        e.presence = FILE_PRESENT;
        e.stat = (os_stat){.id = {w->volume, {w->index_low, w->index_high}}, .kind = OS_KIND_FILE,
                           .size = w->size, .mtime_ns = w->mtime_ns, .ctime_ns = w->ctime_ns};
    }
    return e;
}
static journal_target target_of(const savectl *s, const file_expectation *e)
{
    journal_target t = {.binding = JOURNAL_TARGET_UNTITLED};
    switch (s->bound) {
    case UNTITLED: return t;
    case BOUND: t.binding = JOURNAL_TARGET_BOUND; break;
    case DETACHED: t.binding = JOURNAL_TARGET_DETACHED; break;
    }
    t.presence = e->presence == FILE_PRESENT ? JOURNAL_PRESENT : JOURNAL_ABSENT;
    t.expected = wire_of(e);
    t.path = (const uint8_t *)s->binding.path;
    t.path_len = strlen(s->binding.path);
    return t;
}

static bool same_path(const savectl *s)
{
    return s->bound == BOUND && strcmp(s->binding.path, s->dest.path) == 0;
}

static bool moved(verdict v) { return v == DIFFERS || v == GONE; }

/* An external change loses the saved text's file. A buffer that still equals
 * it stays clean, so that an unmodified text can be reloaded silently (A28);
 * without a file there is nothing to reload, and no saved text (A38 b). */
static void lose_saved(savectl *s, verdict home)
{
    if (home == GONE || s->current_id != s->saved_id) s->saved_id = 0;
}

/* ---- the worker's half ------------------------------------------------------ */

static int look(const file_target *t, verdict *v, os_err *oe)
{
    file_expectation now;
    int rc = file_expectation_observe_path(t->path, &now, oe);
    if (rc == FILE_OK)
        *v = file_expectation_diff(&t->expectation, &now) == FILE_CHG_NONE ? SAME
             : now.presence == FILE_ABSENT                                 ? GONE
                                                                           : DIFFERS;
    return rc;
}

/* The binding and the bytes the live text reads. An unreadable source counts
 * as changed: nothing proves it intact. */
static int look_home(savectl *s, job_report *r)
{
    os_err ignored = OS_OK;
    if (s->source != NULL && file_source_validate(s->source, &ignored) != FILE_OK)
        r->source = DIFFERS;
    return s->bound == BOUND ? look(&s->binding, &r->binding, &r->oserr) : FILE_OK;
}

/* Path and held descriptor still are the verified file, times included. */
static int confirm(savectl *s, job_report *r)
{
    file_target t = s->dest;
    t.expectation = s->installed;
    file_expectation held;
    int rc = look(&t, &r->destination, &r->oserr);
    if (rc == FILE_OK) rc = file_expectation_observe_fd(&s->temp.fd, &held, &r->oserr);
    if (rc == FILE_OK && file_expectation_diff(&s->installed, &held) != FILE_CHG_NONE)
        r->destination = DIFFERS;
    return rc;
}

static void drop_custody(savectl *s)
{
    file_temp_discard(&s->temp);
    if (s->snapshot != NULL) piece_snapshot_release(s->snapshot);
    s->snapshot = NULL;
}

/* A missing barrier is worth retrying only while the name is still ours. */
static void installed_or_lost(savectl *s, job_report *r)
{
    if (r->pub != FILE_PUB_INSTALLED_UNSYNCED) return;
    file_expectation now;
    os_err oe = OS_OK;
    const file_witness *w = &s->temp.witness;
    if (file_expectation_observe_path(s->dest.path, &now, &oe) == FILE_OK &&
        now.presence == FILE_PRESENT && now.stat.id.volume == w->volume &&
        now.stat.id.index[0] == w->index_low && now.stat.id.index[1] == w->index_high)
        return;
    r->pub = FILE_PUB_CONFLICT;
    r->rc = FILE_ERR_CONFLICT;
}

static bool custody_stale(savectl *s)
{
    os_err ignored = OS_OK;
    /* The custody's own source: the controller's may be a later one (F5). */
    return s->temp.source != NULL && file_source_validate(s->temp.source, &ignored) != FILE_OK;
}

static void publish(savectl *s, job_report *r)
{
    file_save_outcome out;
    /* The temp holds S, proved when it was written. Over the own name a source
     * that changed since is a conflict all the same. Elsewhere the rename harms
     * nothing, and adoption reports the source (A38 d). */
    if (same_path(s) && custody_stale(s)) {
        r->rc = FILE_ERR_SOURCE;
        r->pub = FILE_PUB_PRE_RENAME;
        file_temp_discard(&s->temp);
    } else {
        r->rc = file_temp_publish(&s->temp, &out);
        if (out.pub == FILE_PUB_RENAME_UNCERTAIN) r->rc = file_temp_retry_barrier(&s->temp, &out);
        r->pub = out.pub;
        r->oserr = out.oserr;
        installed_or_lost(s, r);
    }
    if (r->pub != FILE_PUB_PRE_RENAME) return;
    /* Refused: a changed destination is the strongest news. */
    os_err ignored = OS_OK;
    if (look(&s->dest, &r->destination, &ignored) == FILE_OK && moved(r->destination))
        r->rc = FILE_ERR_CHANGED;
}

/* Settle the names of a save that is to be cancelled. */
static int reconcile_names(savectl *s, job_report *r)
{
    drop_custody(s);
    char parent[OS_PATH_MAX];
    size_t n = (size_t)(strrchr(s->dest.path, '/') - s->dest.path);
    memcpy(parent, s->dest.path, n == 0 ? 1 : n);
    parent[n == 0 ? 1 : n] = '\0';
    os_dir dir = OS_DIR_INIT;
    r->oserr = os_dir_open(&dir, parent);
    if (r->oserr == OS_OK) {
        r->oserr = os_dir_sync(&dir);
        os_dir_close(&dir);
    } else if (r->oserr == OS_E_NOENT || r->oserr == OS_E_NOTDIR) {
        r->oserr = OS_OK; /* the directory is gone: no name of ours is in it */
    }
    if (r->oserr != OS_OK) return FILE_ERR_IO;
    int rc = look(&s->dest, &r->destination, &r->oserr);
    if (rc != FILE_OK) return rc;
    rc = look_home(s, r);
    if (rc == FILE_OK || same_path(s)) return rc;
    /* A Save As ends without it (A38 e); what it leaves unsaid is not claimed. */
    r->binding = UNSEEN;
    r->oserr = OS_OK;
    return FILE_OK;
}

static void recover(savectl *s, job_report *r)
{
    file_witness want = s->temp.witness;
    r->rc = file_temp_recover(&s->temp, s->dest.path, &want, &r->oserr);
    s->temp.witness = want; /* a refusal empties the temp */
    if (r->rc != FILE_ERR_CHANGED && r->rc != FILE_ERR_NOTREG) return;
    file_expectation now;
    journal_wire_identity old = wire_of(&s->dest.expectation);
    int rc = file_expectation_observe_path(s->dest.path, &now, &r->oserr);
    if (rc != FILE_OK) {
        r->rc = rc;
        return;
    }
    bool prior = same_wire(&now, s->dest.expectation.presence == FILE_PRESENT ? JOURNAL_PRESENT
                                                                            : JOURNAL_ABSENT, &old);
    r->destination = prior ? SAME : now.presence == FILE_ABSENT ? GONE : DIFFERS;
    if (prior) s->dest.expectation = now; /* the wire carries no mode or owner */
}

static void run(work_ctx *ctx)
{
    savectl *s = ctx->arg;
    job_report *r = &s->job;
    r->state = JOB_RAN;
    switch (s->op) {
    case OP_PREPARE: {
        /* Nothing is copied from a source that is known to have changed; prepare
         * validates it again after the last byte. */
        const piece_backing *from = piece_view_backing(piece_snapshot_view(s->snapshot));
        r->rc = from != NULL && !file_backing_validate(NULL, from)
                    ? FILE_ERR_SOURCE
                    : file_temp_prepare_job(&s->temp, s->dest.path, s->snapshot,
                                            &s->dest.expectation, 0, ctx, &r->oserr);
        piece_snapshot_release(s->snapshot); /* the last owner's work stays off the UI */
        s->snapshot = NULL;
        return;
    }
    case OP_PUBLISH:
        publish(s, r);
        return;
    case OP_BARRIER: {
        file_save_outcome out;
        r->rc = file_temp_retry_barrier(&s->temp, &out);
        r->pub = out.pub;
        r->oserr = out.oserr;
        installed_or_lost(s, r);
        return;
    }
    case OP_VERIFY:
        r->rc = file_temp_verify(&s->temp, &r->seen, &r->prefix_crc32c, &r->oserr);
        return;
    case OP_CONFIRM:
        r->rc = confirm(s, r);
        return;
    case OP_ADOPT:
        r->rc = confirm(s, r);
        if (r->rc != FILE_OK || r->destination != SAME) return;
        if (custody_stale(s)) r->source = DIFFERS;
        drop_custody(s);
        return;
    case OP_NAMESPACE:
        r->rc = reconcile_names(s, r);
        return;
    case OP_DISCARD: {
        drop_custody(s);
        os_err ignored = OS_OK;
        (void)look(&s->dest, &r->destination, &ignored); /* no observation, no verdict */
        return;
    }
    case OP_CHECK:
        r->rc = look_home(s, r);
        return;
    case OP_KEEP_OBSERVE:
        r->rc = look_home(s, r);
        if (r->rc == FILE_OK && s->bound == BOUND)
            r->rc = file_expectation_observe_path(s->binding.path, &r->seen, &r->oserr);
        return;
    case OP_KEEP_CONFIRM: {
        file_target t = s->binding;
        t.expectation = s->kept;
        r->rc = look_home(s, r);
        if (r->rc == FILE_OK && s->bound == BOUND) r->rc = look(&t, &r->binding, &r->oserr);
        return;
    }
    case OP_RECOVER:
        recover(s, r);
        return;
    case OP_RETIRE:
        file_source_release(s->retired);
        return;
    case OP_NONE: case OP_FENCE: case OP_PREPARED: case OP_PREPARED_SYNC: case OP_DECLARE:
    case OP_FINISH: case OP_FINISH_SYNC: case OP_CANCEL: case OP_CANCEL_SYNC: case OP_PROTECT:
    case OP_PROTECT_SYNC: case OP_KEEP_CHECKPOINT: case OP_KEEP_SYNC: case OP_ACQUIRE:
    case OP_TAKE: case OP_DROP:
        ASSERT(false);
    }
}

/* ---- requests ----------------------------------------------------------------- */

typedef enum effect { WAITING, POSSIBLE, VISIBLE, FAILED } effect;

static effect effect_of(const journal_request *q)
{
    journal_result r = journal_request_result(q);
    switch (r.publication) {
    case JOURNAL_VISIBLE:
    case JOURNAL_DURABLE: return r.status == JOURNAL_WAIT ? WAITING : VISIBLE;
    case JOURNAL_POSSIBLE: return POSSIBLE;
    case JOURNAL_ABSENT_EFFECT: break;
    }
    return r.status == JOURNAL_WAIT ? WAITING : FAILED;
}
/* No request: nothing is outstanding. */
static bool unsettled(const journal_request *q)
{
    return q != NULL && (effect_of(q) == POSSIBLE || effect_of(q) == WAITING);
}
static void blame_request(savectl *s, request_role role)
{
    journal_result r = journal_request_result(s->request[role]);
    /* A torn write reports WAIT, and a barrier that ended short of the record or
     * in another image reports OK. Neither made the record safe. */
    bool unsafe = r.status == JOURNAL_WAIT || r.status == JOURNAL_OK;
    blame_journal(s, unsafe ? JOURNAL_IO : r.status, r.native_error);
}

/* The barrier's own request must be DURABLE through the record, in its image. */
static effect barrier_effect(const savectl *s, request_role role)
{
    journal_result b = journal_request_result(s->request[R_BARRIER]);
    if (b.status == JOURNAL_WAIT) return WAITING;
    journal_position need = journal_request_result(s->request[role]).position;
    return b.status == JOURNAL_OK && b.publication == JOURNAL_DURABLE &&
           b.position.image_epoch == need.image_epoch && b.position.file_end >= need.file_end
               ? VISIBLE : FAILED;
}

/* Submit s->wire. False: refused for good, and blamed. */
static bool append(savectl *s, request_role role, journal_record_type type, size_t len)
{
    journal_record rec = {type, s->buffer_id, s->wire, len};
    if (type == JOURNAL_REC_GENERATION) rec.owner = 0; /* the whole image's */
    journal_err e = journal_append(s->log, &rec, &s->request[role]);
    s->transport = e == JOURNAL_OK ? RUNNING : BLOCKED;
    if (e == JOURNAL_OK && effect_of(s->request[role]) == POSSIBLE) {
        s->outcome = SAVECTL_SAVE_FAILED; /* the session reconciles, this waits */
        blame_request(s, role);
    }
    if (e == JOURNAL_OK || e == JOURNAL_WAIT) return true;
    blame_journal(s, e, 0);
    return false;
}
/* A barrier through role's record, paid by this save (A37). */
static journal_err barrier(savectl *s, request_role role)
{
    journal_position through = journal_request_result(s->request[role]).position;
    journal_err e = journal_sync(s->log, s->cutoff, through, &s->request[R_BARRIER]);
    s->transport = e == JOURNAL_OK ? RUNNING : BLOCKED;
    return e;
}

/* ---- transitions ---------------------------------------------------------------- */

/* The end of an admitted save. The model is final before the session hears. */
static void settle(savectl *s, savectl_phase phase, savectl_outcome outcome,
                   savectl_settlement how)
{
    for (int i = 0; i < R_ROLES; i++) drop(s, (request_role)i);
    journal_cutoff *cutoff = s->cutoff;
    s->cutoff = NULL;
    s->phase = phase;
    s->outcome = outcome;
    rest(s);
    journal_cutoff_release(cutoff);
    s->session.release_fence(s->session.ctx, s->capture.token, how);
}

static savectl_settlement destination(const savectl *s)
{
    return (savectl_settlement){.result = s->job.destination == SAME ? SAVECTL_PRIOR
                                                                    : SAVECTL_FOREIGN};
}

/* Before PREPARED: nothing on disk changed but our temp. */
static void withdraw(savectl *s) { go(s, OP_DISCARD); }

static void pending(savectl *s, savectl_phase phase)
{
    s->phase = phase;
    s->outcome = SAVECTL_SAVE_FAILED;
    if (phase == SAVECTL_RECOVERY_PENDING_CHANGED) {
        /* A foreign Save As destination says nothing about our own file. */
        verdict home = same_path(s) ? s->job.destination : s->job.binding;
        if (same_path(s) || moved(home) || s->job.source == DIFFERS) lose_saved(s, home);
        go(s, OP_PROTECT);
    } else {
        stop(s, OP_NAMESPACE);
    }
}

/* After the rename the name is not ours: revoke the finish. */
static void conflict(savectl *s, int rc, os_err native)
{
    blame_file(s, rc, native);
    s->failure.error = SAVECTL_CHANGED;
    s->phase = SAVECTL_CONFLICT_CANCEL;
    s->outcome = SAVECTL_SAVE_FAILED;
    s->saved_id = 0;
    go(s, OP_PROTECT);
}

/* FINISHED is complete and the installed file is not at its name. */
static void consumed(savectl *s)
{
    if (s->phase != SAVECTL_CONFLICT_CANCEL) conflict(s, FILE_ERR_CONFLICT, OS_OK);
    s->phase = SAVECTL_IDLE_CHANGED;
    s->bound = BOUND;
    s->binding = s->dest;
    s->binding.expectation = s->installed;
    if (s->op == OP_NAMESPACE || s->op == OP_CANCEL) go(s, OP_DISCARD); /* secured already */
}

/* The conflict checkpoint is as safe as its phase needs, or waived. */
static void secured(savectl *s)
{
    if (s->phase != SAVECTL_IDLE_CHANGED) {
        stop(s, OP_NAMESPACE); /* CANCELLED will name the checkpoint */
    } else if (s->cutoff != NULL) {
        go(s, OP_DISCARD);
    } else {
        drop(s, R_CHECKPOINT);
        rest(s);
    }
}

static void idle_conflict(savectl *s, savectl_err e, int rc, verdict home)
{
    blame_file(s, rc, OS_OK);
    s->failure.error = e;
    s->phase = SAVECTL_IDLE_CHANGED;
    lose_saved(s, home);
    go(s, OP_PROTECT);
}

/* After a close nobody is left to ask: a look that failed owes nothing, nor
 * does a protection that its own source denies. While a save still holds its
 * cutoff that takes the user's word, and with an open token also that nothing
 * was renamed (A38 c). */
static bool waived(const savectl *s)
{
    if (s->closing != SAVECTL_CLOSE_PENDING || s->transport != STOPPED) return false;
    if (s->op == OP_CHECK) return true;
    if (s->op != OP_PROTECT) return false;
    if (s->phase == SAVECTL_IDLE_CHANGED) return s->cutoff == NULL || s->text == DISCARD_TEXT;
    return s->text == DISCARD_TEXT && s->renamed == NOT_RENAMED;
}

/* Where CANCELLED leaves the buffer, by the look before it. A Save As whose
 * destination alone is another's leaves no conflict (A38 a). */
static bool at_peace(const savectl *s)
{
    return s->phase == SAVECTL_RECOVERY_PENDING_CLEAN ||
           (s->phase == SAVECTL_RECOVERY_PENDING_CHANGED && !same_path(s) &&
            !moved(s->job.binding) && s->job.source == SAME);
}
static void cancelled(savectl *s, savectl_outcome outcome)
{
    if (s->phase == SAVECTL_RECOVERY_PENDING_CHANGED && at_peace(s))
        outcome = SAVECTL_SAVE_FAILED; /* the news is that the name is taken */
    if (s->job.binding == UNSEEN) s->hinted++;
    settle(s, at_peace(s) ? SAVECTL_IDLE_CLEAN : SAVECTL_IDLE_CHANGED, outcome, destination(s));
}

static void keep_failed(savectl *s)
{
    drop(s, R_CHECKPOINT);
    go(s, OP_PROTECT); /* the prompt stays, and so does what it protects from */
}

static void adopted(savectl *s)
{
    s->bound = BOUND;
    s->binding = s->dest;
    s->binding.expectation = s->installed;
    s->saved_id = s->content_id;
    s->failure = (savectl_failure){0};
    settle(s, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED,
           (savectl_settlement){SAVECTL_INSTALLED, {s->capture.new_key, s->installed.stat}});
}

/* The finish, from what the two requests prove. */
static void next_finish(savectl *s)
{
    static const struct { request_role role; operation op; } steps[] = {
        {R_DECLARED, OP_DECLARE}, {R_FINISHED, OP_FINISH}};
    for (size_t i = 0; i < 2; i++) {
        request_role role = steps[i].role;
        if (s->request[role] != NULL && effect_of(s->request[role]) == FAILED) drop(s, role);
        if (s->request[role] == NULL) {
            go(s, steps[i].op);
            return;
        }
        if (unsettled(s->request[role])) {
            s->op = steps[i].op;
            s->transport = RUNNING;
            return;
        }
    }
    go(s, OP_FINISH_SYNC);
}

static void finish_failed(savectl *s)
{
    s->outcome = SAVECTL_SAVE_FAILED;
    stop(s, OP_CONFIRM);
}

/* ---- landing a job ---------------------------------------------------------------- */

static void land_publish(savectl *s)
{
    const job_report *r = &s->job;
    s->renamed = r->state == JOB_NOT_RUN || r->pub == FILE_PUB_NONE || r->pub == FILE_PUB_PRE_RENAME
                     ? NOT_RENAMED : PERHAPS_RENAMED;
    if (r->state == JOB_NOT_RUN) { /* withdrawn by close before the rename */
        blame(s, SAVECTL_CLOSED);
        pending(s, SAVECTL_RECOVERY_PENDING_CLEAN);
        return;
    }
    switch (r->pub) {
    case FILE_PUB_NONE:
    case FILE_PUB_PRE_RENAME:
        if (r->rc == FILE_ERR_CHANGED) {
            blame_destination(s);
            pending(s, SAVECTL_RECOVERY_PENDING_CHANGED);
        } else {
            blame_file(s, r->rc, r->oserr);
            pending(s, SAVECTL_RECOVERY_PENDING_CLEAN);
        }
        return;
    case FILE_PUB_INSTALLED_UNSYNCED:
        blame_file(s, r->rc, r->oserr);
        s->outcome = SAVECTL_SAVE_FAILED;
        s->phase = SAVECTL_DIRSYNC_RETRY;
        stop(s, OP_BARRIER);
        return;
    case FILE_PUB_CONFLICT:
    case FILE_PUB_RENAME_UNCERTAIN:
        if (r->rc == FILE_ERR_SOURCE) break; /* the name is ours, only the source moved */
        conflict(s, r->rc, r->oserr);
        return;
    case FILE_PUB_VERIFIED:
        break;
    }
    s->phase = SAVECTL_VERIFYING_FD;
    go(s, OP_VERIFY);
}

static void land_namespace(savectl *s)
{
    const job_report *r = &s->job;
    if (r->rc != FILE_OK) {
        blame_file(s, r->rc, r->oserr);
        stop(s, OP_NAMESPACE);
        return;
    }
    bool home = moved(r->binding) || r->source == DIFFERS;
    if (home) lose_saved(s, r->binding);
    if (s->phase == SAVECTL_RECOVERY_PENDING_CLEAN && (home || moved(r->destination))) {
        if (moved(r->destination)) blame_destination(s);
        else blame_file(s, moved(r->binding) ? FILE_ERR_CHANGED : FILE_ERR_SOURCE, OS_OK);
        pending(s, SAVECTL_RECOVERY_PENDING_CHANGED); /* and one more resolve */
        return;
    }
    go(s, OP_CANCEL);
}

static void land_discard(savectl *s)
{
    if (s->phase == SAVECTL_IDLE_CHANGED) { /* a consumed FINISHED, now protected */
        settle(s, s->phase, s->outcome, (savectl_settlement){.result = SAVECTL_FOREIGN});
        return;
    }
    verdict home = s->job.destination;
    bool lost = moved(home) && same_path(s);
    if (s->failure.error == SAVECTL_SOURCE) s->hinted++; /* the check says what is left */
    settle(s, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, destination(s));
    if (lost) idle_conflict(s, SAVECTL_CHANGED, FILE_ERR_CHANGED, home);
}

static void land_keep(savectl *s)
{
    const job_report *r = &s->job;
    int rc = r->rc;
    if (rc == FILE_OK && r->source == DIFFERS) rc = FILE_ERR_SOURCE;
    bool observing = s->op == OP_KEEP_OBSERVE, there = r->seen.presence == FILE_PRESENT;
    if (rc == FILE_OK && observing && there && r->seen.stat.kind != OS_KIND_FILE)
        rc = FILE_ERR_NOTREG;
    if (rc == FILE_OK && !observing && moved(r->binding)) rc = FILE_ERR_CHANGED;
    if (rc != FILE_OK) {
        blame_file(s, rc, r->oserr);
        keep_failed(s);
    } else if (observing) {
        s->kept = r->seen;
        s->saved_id = 0; /* the text on disk is not ours */
        go(s, OP_KEEP_CHECKPOINT);
    } else {
        s->binding.expectation = s->kept;
        drop(s, R_CHECKPOINT);
        s->phase = SAVECTL_IDLE_CLEAN;
        s->failure = (savectl_failure){0};
        rest(s);
    }
}

static void land_job(savectl *s)
{
    const job_report *r = &s->job;
    switch (s->op) {
    case OP_PREPARE:
        if (s->closing == SAVECTL_CLOSE_PENDING) blame(s, SAVECTL_CLOSED);
        else if (r->rc != FILE_OK) blame_file(s, r->rc, r->oserr);
        else {
            const file_witness *w = &s->temp.witness;
            s->incoming = (os_identity){w->volume, {w->index_low, w->index_high}};
            go(s, OP_FENCE);
            return;
        }
        withdraw(s);
        return;
    case OP_PUBLISH:
    case OP_BARRIER:
        land_publish(s);
        return;
    case OP_VERIFY:
        if (r->rc != FILE_OK && r->rc != FILE_ERR_SOURCE) {
            conflict(s, r->rc, r->oserr);
            return;
        }
        if (r->rc == FILE_ERR_SOURCE) s->hinted++; /* reported by the check after adoption */
        s->installed = r->seen;
        s->prefix_crc32c = r->prefix_crc32c;
        s->phase = SAVECTL_FINISHING;
        go(s, OP_DECLARE);
        return;
    case OP_CONFIRM:
    case OP_ADOPT:
        if (r->rc != FILE_OK) {
            blame_file(s, r->rc, r->oserr);
            finish_failed(s);
        } else if (r->destination == SAME) {
            if (s->op == OP_CONFIRM) {
                next_finish(s);
                return;
            }
            if (r->source == DIFFERS) s->hinted++; /* saved; the check reports the source */
            adopted(s);
        } else if (s->request[R_FINISHED] != NULL && effect_of(s->request[R_FINISHED]) == VISIBLE) {
            consumed(s);
        } else {
            conflict(s, FILE_ERR_CONFLICT, OS_OK);
        }
        return;
    case OP_NAMESPACE:
        land_namespace(s);
        return;
    case OP_DISCARD:
        land_discard(s);
        return;
    case OP_CHECK:
        if (s->phase == SAVECTL_IDLE_CHANGED) { /* asked only whether the file is gone */
            rest(s);
            if (r->binding == GONE) idle_conflict(s, SAVECTL_CHANGED, FILE_ERR_CHANGED, GONE);
            else if (r->source == DIFFERS) stop(s, OP_PROTECT); /* still denied */
            return;
        }
        if (r->rc != FILE_OK) { /* the binding stands, but no save until it is seen */
            blame_file(s, r->rc, r->oserr);
            stop(s, OP_CHECK);
            if (s->hinted != s->checked) s->transport = READY; /* a hint came meanwhile */
            return;
        }
        rest(s);
        if (moved(r->binding)) idle_conflict(s, SAVECTL_CHANGED, FILE_ERR_CHANGED, r->binding);
        else if (r->source == DIFFERS) idle_conflict(s, SAVECTL_SOURCE, FILE_ERR_SOURCE, SAME);
        return;
    case OP_KEEP_OBSERVE:
    case OP_KEEP_CONFIRM:
        land_keep(s);
        return;
    case OP_RECOVER:
        if (r->rc == FILE_OK) {
            s->phase = SAVECTL_DIRSYNC_RETRY;
            go(s, OP_BARRIER);
        } else if (r->rc != FILE_ERR_CHANGED && r->rc != FILE_ERR_NOTREG) {
            blame_file(s, r->rc, r->oserr);
            stop(s, OP_RECOVER);
        } else if (r->destination == SAME) {
            /* The displaced file is still there. An absent one proves nothing. */
            if (s->dest.expectation.presence == FILE_PRESENT) s->renamed = NOT_RENAMED;
            pending(s, SAVECTL_RECOVERY_PENDING_CLEAN);
        } else {
            blame_destination(s);
            pending(s, SAVECTL_RECOVERY_PENDING_CHANGED);
        }
        return;
    case OP_RETIRE:
        s->retired = NULL;
        rest(s);
        return;
    case OP_NONE: case OP_FENCE: case OP_PREPARED: case OP_PREPARED_SYNC: case OP_DECLARE:
    case OP_FINISH: case OP_FINISH_SYNC: case OP_CANCEL: case OP_CANCEL_SYNC: case OP_PROTECT:
    case OP_PROTECT_SYNC: case OP_KEEP_CHECKPOINT: case OP_KEEP_SYNC: case OP_ACQUIRE:
    case OP_TAKE: case OP_DROP:
        ASSERT(false);
    }
}

/* ---- landing a request -------------------------------------------------------------- */

/* The source denies the protection: not again until somebody asks. A hint that
 * came asks for the file first, which may be gone (A38 b). */
static void denied(savectl *s)
{
    if (s->phase == SAVECTL_IDLE_CHANGED && s->cutoff == NULL && s->closing == SAVECTL_OPEN &&
        s->saved_id != 0 && s->hinted != s->checked)
        go(s, OP_CHECK);
    else
        stop(s, OP_PROTECT);
}

static void land_checkpoint(savectl *s, effect e, operation again, operation sync)
{
    if (e == VISIBLE) {
        go(s, sync);
        return;
    }
    journal_result r = journal_request_result(s->request[R_CHECKPOINT]);
    savectl_failure why = {of_journal(r.status), SAVECTL_JOURNAL, (int)r.status, r.native_error};
    drop(s, R_CHECKPOINT);
    if (r.status == JOURNAL_SUPERSEDED) { /* a newer decision: ask for this one again */
        block(s, again);
        return;
    }
    if (again == OP_KEEP_CHECKPOINT) {
        s->failure = why;
        keep_failed(s);
        return;
    }
    blame_protection(s, why);
    if (r.status == JOURNAL_SOURCE) denied(s);
    else block(s, again);
}

static void land_barrier_failure(savectl *s)
{
    savectl_failure before = s->failure;
    blame_request(s, R_BARRIER);
    savectl_failure why = s->failure;
    drop(s, R_BARRIER);
    switch (s->op) {
    case OP_PREPARED_SYNC:
        pending(s, SAVECTL_RECOVERY_PENDING_CLEAN);
        return;
    case OP_FINISH_SYNC:
        finish_failed(s);
        return;
    case OP_CANCEL_SYNC:
        stop(s, OP_NAMESPACE);
        return;
    case OP_KEEP_SYNC:
        keep_failed(s);
        return;
    case OP_PROTECT_SYNC: /* the writer may start a new image: a new checkpoint */
        s->failure = before;
        blame_protection(s, why);
        drop(s, R_CHECKPOINT);
        block(s, OP_PROTECT);
        return;
    case OP_NONE: case OP_PREPARE: case OP_PUBLISH: case OP_BARRIER: case OP_VERIFY:
    case OP_CONFIRM: case OP_ADOPT: case OP_NAMESPACE: case OP_DISCARD: case OP_CHECK:
    case OP_KEEP_OBSERVE: case OP_KEEP_CONFIRM: case OP_RECOVER: case OP_RETIRE: case OP_FENCE:
    case OP_PREPARED: case OP_DECLARE: case OP_FINISH: case OP_CANCEL: case OP_PROTECT:
    case OP_KEEP_CHECKPOINT: case OP_ACQUIRE: case OP_TAKE: case OP_DROP:
        ASSERT(false);
    }
}

static void land_request(savectl *s, effect e)
{
    if (e == VISIBLE && class_of(s->op) == CLASS_BARRIER) drop(s, R_BARRIER);
    switch (s->op) {
    case OP_PREPARED:
        if (e == VISIBLE) {
            go(s, OP_PREPARED_SYNC);
            return;
        }
        blame_request(s, R_PREPARED);
        if (e == FAILED) withdraw(s);
        else pending(s, SAVECTL_RECOVERY_PENDING_CLEAN);
        return;
    case OP_DECLARE:
    case OP_FINISH: {
        request_role role = s->op == OP_DECLARE ? R_DECLARED : R_FINISHED;
        if (e == VISIBLE) {
            go(s, s->op == OP_DECLARE ? OP_CONFIRM : OP_FINISH_SYNC);
            return;
        }
        blame_request(s, role);
        finish_failed(s);
        return;
    }
    case OP_CANCEL:
        if (e == VISIBLE) {
            go(s, OP_CANCEL_SYNC);
            return;
        }
        blame_request(s, R_CANCELLED);
        drop(s, R_CANCELLED);
        stop(s, OP_NAMESPACE);
        return;
    case OP_PROTECT:
        land_checkpoint(s, e, OP_PROTECT, OP_PROTECT_SYNC);
        return;
    case OP_KEEP_CHECKPOINT:
        land_checkpoint(s, e, OP_KEEP_CHECKPOINT, OP_KEEP_SYNC);
        return;
    case OP_PREPARED_SYNC:
        if (e == FAILED) {
            land_barrier_failure(s);
        } else if (s->closing == SAVECTL_CLOSE_PENDING) {
            blame(s, SAVECTL_CLOSED);
            pending(s, SAVECTL_RECOVERY_PENDING_CLEAN);
        } else {
            s->phase = SAVECTL_WRITING;
            go(s, OP_FENCE);
        }
        return;
    case OP_FINISH_SYNC:
        if (e == FAILED) {
            land_barrier_failure(s);
        } else {
            go(s, OP_ADOPT);
        }
        return;
    case OP_CANCEL_SYNC:
        if (e == FAILED) land_barrier_failure(s);
        else cancelled(s, SAVECTL_CANCELLED);
        return;
    case OP_PROTECT_SYNC:
        if (e == FAILED) land_barrier_failure(s);
        else secured(s);
        return;
    case OP_KEEP_SYNC:
        if (e == FAILED) {
            land_barrier_failure(s);
        } else {
            go(s, OP_KEEP_CONFIRM);
        }
        return;
    case OP_NONE: case OP_PREPARE: case OP_PUBLISH: case OP_BARRIER: case OP_VERIFY:
    case OP_CONFIRM: case OP_ADOPT: case OP_NAMESPACE: case OP_DISCARD: case OP_CHECK:
    case OP_KEEP_OBSERVE: case OP_KEEP_CONFIRM: case OP_RECOVER: case OP_RETIRE: case OP_FENCE:
    case OP_ACQUIRE: case OP_TAKE: case OP_DROP:
        ASSERT(false);
    }
}

/* ---- issuing ----------------------------------------------------------------------------- */

static void issue_fence(savectl *s)
{
    if (s->closing == SAVECTL_CLOSE_PENDING && s->phase == SAVECTL_PREPARING) {
        blame(s, SAVECTL_CLOSED);
        withdraw(s);
        return;
    }
    if (s->closing == SAVECTL_CLOSE_PENDING && s->phase == SAVECTL_WRITING) {
        blame(s, SAVECTL_CLOSED);
        pending(s, SAVECTL_RECOVERY_PENDING_CLEAN);
        return;
    }
    savectl_err e = s->session.fence(s->session.ctx, s->capture.token, s->incoming);
    if (e == SAVECTL_BUSY) {
        s->transport = BLOCKED;
        return;
    }
    if (e != SAVECTL_OK) blame(s, e);
    if (s->phase == SAVECTL_PREPARING) {
        if (e == SAVECTL_OK) go(s, OP_PREPARED);
        else withdraw(s);
    } else if (s->phase == SAVECTL_WRITING) {
        if (e == SAVECTL_OK) go(s, OP_PUBLISH);
        else pending(s, SAVECTL_RECOVERY_PENDING_CLEAN);
    } else if (e == SAVECTL_OK) {
        go(s, OP_RECOVER);
    } else {
        stop(s, OP_FENCE);
    }
}

static void issue_prepared(savectl *s)
{
    if (s->closing == SAVECTL_CLOSE_PENDING) {
        blame(s, SAVECTL_CLOSED);
        withdraw(s);
        return;
    }
    const file_witness *w = &s->temp.witness;
    journal_save rec = {.phase = JOURNAL_SAVE_PREPARED, .token = s->capture.token};
    rec.prepared = (struct journal_save_prepared){
        .previous_key = s->capture.prior_key,
        .new_key = s->capture.new_key,
        .snapshot_sequence = s->capture.position.sequence,
        .saved_content_id = s->content_id,
        .expected_presence = s->dest.expectation.presence == FILE_PRESENT ? JOURNAL_PRESENT
                                                                          : JOURNAL_ABSENT,
        .expected = wire_of(&s->dest.expectation),
        .witness = {w->volume, w->index_low, w->index_high, w->size, w->content_crc32c},
        .path = (const uint8_t *)s->dest.path,
        .path_len = strlen(s->dest.path)};
    size_t len = 0;
    journal_codec_err bad = journal_save_encode(s->wire, sizeof s->wire, &len, &rec);
    ASSERT(bad == JOURNAL_CODEC_OK); /* admission checked the only free field, the name */
    if (!append(s, R_PREPARED, JOURNAL_REC_SAVE, len)) withdraw(s);
}

static void issue_declare(savectl *s)
{
    uint64_t size = s->installed.stat.size;
    journal_generation rec = {
        .key = s->capture.new_key,
        .identity = wire_of(&s->installed),
        .prefix_len = size < JOURNAL_PREFIX_BYTES ? (uint32_t)size : JOURNAL_PREFIX_BYTES,
        .prefix_crc32c = s->prefix_crc32c,
        .location = (const uint8_t *)s->dest.path,
        .location_len = strlen(s->dest.path)};
    size_t len = 0;
    journal_codec_err bad = journal_generation_encode(s->wire, sizeof s->wire, &len, &rec);
    ASSERT(bad == JOURNAL_CODEC_OK);
    if (!append(s, R_DECLARED, JOURNAL_REC_GENERATION, len)) finish_failed(s);
}

static void issue_finish(savectl *s)
{
    journal_save rec = {.phase = JOURNAL_SAVE_FINISHED, .token = s->capture.token};
    rec.finished = (struct journal_save_finished){
        .installed_key = s->capture.new_key,
        .snapshot_sequence = s->capture.position.sequence,
        .saved_content_id = s->content_id,
        .path = (const uint8_t *)s->dest.path,
        .path_len = strlen(s->dest.path)};
    size_t len = 0;
    journal_codec_err bad = journal_save_encode(s->wire, sizeof s->wire, &len, &rec);
    ASSERT(bad == JOURNAL_CODEC_OK);
    if (!append(s, R_FINISHED, JOURNAL_REC_SAVE, len)) finish_failed(s);
}

static void issue_cancel(savectl *s)
{
    /* A possible PREPARED or FINISHED is a gap: append answers WAIT below, and
     * the next tick comes back here with the record classified. */
    if (s->request[R_PREPARED] != NULL && effect_of(s->request[R_PREPARED]) == FAILED) {
        /* PREPARED never reached the image: there is no token to cancel. */
        cancelled(s, SAVECTL_SAVE_FAILED);
        return;
    }
    if (s->request[R_CANCELLED] != NULL) { /* only its barrier failed */
        go(s, OP_CANCEL_SYNC);
        return;
    }
    /* s->job still is the report on the names. */
    bool verified = s->saved_id != 0 && s->job.binding == SAME && s->job.source == SAME;
    journal_save rec = {.phase = JOURNAL_SAVE_CANCELLED, .token = s->capture.token};
    rec.cancelled = (struct journal_save_cancelled){
        .saved_content_id = verified ? s->saved_id : 0,
        .outcome = !at_peace(s)        ? JOURNAL_SAVE_CANCEL_CONFLICT
                   : s->bound == BOUND ? JOURNAL_SAVE_CANCEL_PRIOR_TARGET
                                       : JOURNAL_SAVE_CANCEL_UNTITLED,
        .flags = verified ? JOURNAL_SAVE_CANCEL_HAS_SAVED : 0};
    if (s->request[R_CHECKPOINT] != NULL)
        rec.cancelled.checkpoint_commit_sequence =
            journal_request_result(s->request[R_CHECKPOINT]).position.sequence;
    size_t len = 0;
    journal_codec_err bad = journal_save_encode(s->wire, sizeof s->wire, &len, &rec);
    ASSERT(bad == JOURNAL_CODEC_OK);
    if (!append(s, R_CANCELLED, JOURNAL_REC_SAVE, len)) stop(s, OP_NAMESPACE);
}

static void issue_checkpoint(savectl *s)
{
    bool keep = s->op == OP_KEEP_CHECKPOINT;
    journal_target t = target_of(s, keep ? &s->kept : &s->binding.expectation);
    savectl_err e = s->session.checkpoint(s->session.ctx, &t, &s->request[R_CHECKPOINT]);
    s->transport = e == SAVECTL_OK ? RUNNING : BLOCKED;
    if (e == SAVECTL_OK || e == SAVECTL_BUSY) return;
    savectl_failure why = {.error = e, .origin = SAVECTL_CONTROLLER};
    if (keep) {
        s->failure = why;
        keep_failed(s);
        return;
    }
    blame_protection(s, why);
    if (e == SAVECTL_SOURCE) denied(s);
}

static void issue_sync(savectl *s, request_role role)
{
    journal_err e = barrier(s, role);
    if (e == JOURNAL_OK || e == JOURNAL_WAIT) return;
    savectl_failure before = s->failure;
    blame_journal(s, e, 0);
    if (s->op == OP_PREPARED_SYNC) {
        pending(s, SAVECTL_RECOVERY_PENDING_CLEAN);
    } else if (s->op == OP_FINISH_SYNC) {
        finish_failed(s);
    } else if (s->op == OP_CANCEL_SYNC) {
        stop(s, OP_NAMESPACE);
    } else if (s->op == OP_KEEP_SYNC) {
        keep_failed(s);
    } else {
        savectl_failure why = s->failure;
        s->failure = before;
        blame_protection(s, why);
        /* An open token's CANCELLED comes later in the image, and its barrier
         * is always funded (A37): that one covers this COMMIT too. */
        if (e == JOURNAL_LIMIT && s->phase != SAVECTL_IDLE_CHANGED) secured(s);
    }
}

static void issue(savectl *s)
{
    switch (s->op) {
    case OP_PREPARE: case OP_PUBLISH: case OP_BARRIER: case OP_VERIFY: case OP_CONFIRM:
    case OP_ADOPT: case OP_NAMESPACE: case OP_DISCARD: case OP_CHECK: case OP_KEEP_OBSERVE:
    case OP_KEEP_CONFIRM: case OP_RECOVER: case OP_RETIRE: {
        s->job = (job_report){.state = JOB_NOT_RUN, .rc = FILE_OK};
        if (s->op == OP_CHECK) s->checked = s->hinted; /* a later hint asks again */
        work_job job = {.fn = run, .arg = s, .cls = WORK_BULK};
        s->handle = work_submit(s->pool, job);
        s->transport = s->handle.epoch == 0 ? BLOCKED : RUNNING;
        return;
    }
    case OP_FENCE: issue_fence(s); return;
    case OP_PREPARED: issue_prepared(s); return;
    case OP_DECLARE: issue_declare(s); return;
    case OP_FINISH: issue_finish(s); return;
    case OP_CANCEL: issue_cancel(s); return;
    case OP_PROTECT:
    case OP_KEEP_CHECKPOINT: issue_checkpoint(s); return;
    case OP_PREPARED_SYNC: issue_sync(s, R_PREPARED); return;
    case OP_FINISH_SYNC: issue_sync(s, R_FINISHED); return;
    case OP_CANCEL_SYNC: issue_sync(s, R_CANCELLED); return;
    case OP_PROTECT_SYNC:
    case OP_KEEP_SYNC: issue_sync(s, R_CHECKPOINT); return;
    case OP_DROP:
        file_close_begin(s->acquired);
        s->transport = RUNNING;
        return;
    case OP_NONE:
    case OP_ACQUIRE:
    case OP_TAKE:
        ASSERT(false);
    }
}

/* ---- the reload ------------------------------------------------------------------------------ */

static size_t file_extent(void)
{
    size_t page = os_page_size();
    return (sizeof(struct file) + page - 1) / page * page;
}
static bool revoked(const savectl *s)
{
    return s->closing == SAVECTL_CLOSE_PENDING || s->revision != s->reload_revision ||
           s->hinted != s->reload_hint;
}
/* The change that this reload was to answer is still news. */
static void abandon_reload(savectl *s)
{
    s->hinted++;
    if (s->tree != NULL) piece_close(s->tree);
    s->tree = NULL;
    go(s, OP_DROP);
}
static bool acquisition_over(const savectl *s)
{
    return file_open_ready(s->acquired) || s->acquired_status != FILE_OK;
}
static void land_acquisition(savectl *s)
{
    int rc = s->acquired_status;
    if (rc == FILE_OK) rc = file_open_tree(s->acquired, s->reserve, &s->tree);
    if (rc == FILE_OK) {
        stop(s, OP_TAKE);
        return;
    }
    blame_file(s, rc, file_os_err(s->acquired));
    abandon_reload(s);
}
static void free_file(struct file *f)
{
    file_close_finish(f);
    os_vm_release(f, file_extent());
}
static void free_acquired(savectl *s)
{
    free_file(s->acquired);
    s->acquired = NULL;
    s->phase = s->former;
    rest(s);
    if (s->phase == SAVECTL_IDLE_CHANGED) go(s, OP_PROTECT);
}

/* ---- the engine --------------------------------------------------------------------------------- */

static request_role role_of(operation op)
{
    switch (op) {
    case OP_PREPARED: case OP_PREPARED_SYNC: return R_PREPARED;
    case OP_DECLARE: return R_DECLARED;
    case OP_FINISH: case OP_FINISH_SYNC: return R_FINISHED;
    case OP_CANCEL: case OP_CANCEL_SYNC: return R_CANCELLED;
    case OP_PROTECT: case OP_PROTECT_SYNC: case OP_KEEP_CHECKPOINT: case OP_KEEP_SYNC:
        return R_CHECKPOINT;
    case OP_NONE: case OP_PREPARE: case OP_PUBLISH: case OP_BARRIER: case OP_VERIFY:
    case OP_CONFIRM: case OP_ADOPT: case OP_NAMESPACE: case OP_DISCARD: case OP_CHECK:
    case OP_KEEP_OBSERVE: case OP_KEEP_CONFIRM: case OP_RECOVER: case OP_RETIRE: case OP_FENCE:
    case OP_ACQUIRE: case OP_TAKE: case OP_DROP:
        break;
    }
    ASSERT(false);
    return R_BARRIER;
}

/* What the running operation has come to. */
static effect running(const savectl *s)
{
    switch (class_of(s->op)) {
    case CLASS_JOB: return work_handle_finished(s->pool, s->handle) ? VISIBLE : WAITING;
    case CLASS_RECORD: return effect_of(s->request[role_of(s->op)]);
    case CLASS_BARRIER: return barrier_effect(s, role_of(s->op));
    case CLASS_OTHER: break;
    }
    if (s->op == OP_ACQUIRE) return acquisition_over(s) ? VISIBLE : WAITING;
    return file_close_ready(s->acquired) ? VISIBLE : WAITING;
}
/* append reported a torn record; its reconciliation is the next news. Only
 * PREPARED changes the phase over it. */
static bool old_news(const savectl *s, effect e)
{
    return e == WAITING || (e == POSSIBLE && s->op != OP_PREPARED);
}

static bool finish_revealed(const savectl *s)
{
    if (s->transport == RUNNING && class_of(s->op) == CLASS_JOB) return false; /* it reads us */
    return s->phase == SAVECTL_CONFLICT_CANCEL && s->request[R_FINISHED] != NULL &&
           effect_of(s->request[R_FINISHED]) == VISIBLE;
}
static bool reload_revoked(const savectl *s)
{
    return s->phase == SAVECTL_RELOADING && s->op != OP_DROP && revoked(s);
}

/* Work an idle slot finds for itself. */
static operation errand(const savectl *s)
{
    if (s->retired != NULL) return OP_RETIRE;
    if (s->closing == SAVECTL_CLOSE_PENDING) return s->source != NULL ? OP_RETIRE : OP_NONE;
    /* A changed file that still counts as the saved text's can yet be deleted. */
    bool asks = s->phase == SAVECTL_IDLE_CLEAN ||
                (s->phase == SAVECTL_IDLE_CHANGED && s->saved_id != 0);
    return asks && s->hinted != s->checked ? OP_CHECK : OP_NONE;
}

/* One step. False: nothing more can happen in this turn. */
static bool step(savectl *s, bool *wrote)
{
    if (finish_revealed(s)) {
        consumed(s);
        return true;
    }
    if (reload_revoked(s)) {
        blame(s, s->closing == SAVECTL_CLOSE_PENDING ? SAVECTL_CLOSED : SAVECTL_CHANGED);
        abandon_reload(s);
        return true;
    }
    switch (s->transport) {
    case IDLE: {
        operation next = errand(s);
        if (next == OP_NONE) return false;
        if (next == OP_RETIRE && s->retired == NULL) {
            s->retired = s->source;
            s->source = NULL;
        }
        go(s, next);
        return true;
    }
    case READY:
    case BLOCKED: {
        operation op = s->op;
        bool record = class_of(op) == CLASS_RECORD;
        /* One record per turn (A28), also when a job ends within the turn. */
        if (record && *wrote) return false;
        issue(s);
        *wrote = *wrote || (record && s->transport == RUNNING);
        return s->transport != BLOCKED || s->op != op;
    }
    case RUNNING: {
        effect e = running(s);
        if (old_news(s, e)) return false;
        switch (class_of(s->op)) {
        case CLASS_JOB: land_job(s); break;
        case CLASS_RECORD:
        case CLASS_BARRIER: land_request(s, e); break;
        case CLASS_OTHER:
            if (s->op == OP_ACQUIRE) land_acquisition(s);
            else free_acquired(s);
            break;
        }
        return true;
    }
    case STOPPED:
        if (!waived(s)) return false;
        if (s->op == OP_PROTECT) secured(s);
        else rest(s);
        return true;
    }
    return false;
}

/* ---- public ----------------------------------------------------------------------------------------- */

void savectl_tick(savectl *s)
{
    ASSERT(s != NULL);
    bool wrote = false;
    while (step(s, &wrote)) {}
}

bool savectl_runnable(const savectl *s)
{
    ASSERT(s != NULL);
    if (finish_revealed(s) || reload_revoked(s)) return true;
    switch (s->transport) {
    case IDLE: return errand(s) != OP_NONE;
    case READY: return true;
    case RUNNING: return !old_news(s, running(s));
    case BLOCKED: return false;
    case STOPPED: return waived(s);
    }
    return false;
}

bool savectl_receive(savectl *s, const work_msg *msg)
{
    ASSERT(s != NULL && msg != NULL);
    /* The slot is compared first: decode follows the pointer in the message. */
    if (s->acquisition.epoch == 0 || msg->slot_ != s->acquisition.slot ||
        msg->epoch_ != s->acquisition.epoch)
        return false;
    file_msg m;
    if (s->acquired != NULL && file_msg_decode(msg, &m) == 0) s->acquired_status = m.status;
    return true;
}

static savectl_err create_recovered(savectl *s, const savectl_options *o)
{
    const savectl_recovery *r = o->recovery;
    const journal_target *t = r->intended;
    if (t != NULL && t->binding != JOURNAL_TARGET_UNTITLED) {
        ASSERT(t->path_len < OS_PATH_MAX);
        bool same = o->binding != NULL && strlen(o->binding->path) == t->path_len &&
                    memcmp(o->binding->path, t->path, t->path_len) == 0 &&
                    same_wire(&o->binding->expectation, t->presence, &t->expected);
        if (!same) { /* keep what the journal says the text belongs to */
            memset(&s->binding, 0, sizeof s->binding);
            memcpy(s->binding.path, t->path, t->path_len);
            s->binding.expectation = expectation_of(t->presence, &t->expected);
            s->saved_id = 0;
        }
        s->bound = t->binding == JOURNAL_TARGET_BOUND ? BOUND : DETACHED;
        if (!same && s->bound == BOUND && r->prepared == NULL)
            idle_conflict(s, SAVECTL_CHANGED, FILE_ERR_CHANGED, DIFFERS);
    }
    if (r->prepared == NULL) return SAVECTL_OK;
    ASSERT(r->pending != NULL && r->prepared->phase == JOURNAL_SAVE_PREPARED);
    const struct journal_save_prepared *p = &r->prepared->prepared;
    ASSERT(p->path_len < OS_PATH_MAX);
    memcpy(s->dest.path, p->path, p->path_len);
    if (name_fault(s->dest.path) != OS_OK) return SAVECTL_FILE_IO;
    s->dest.expectation = expectation_of(p->expected_presence, &p->expected);
    s->temp.witness = (file_witness){p->witness.volume, p->witness.index_low,
                                     p->witness.index_high, p->witness.size,
                                     p->witness.content_crc32c};
    s->incoming = (os_identity){p->witness.volume, {p->witness.index_low, p->witness.index_high}};
    s->capture = (journal_capture_info){.position = {.sequence = p->snapshot_sequence},
                                        .prior_key = p->previous_key,
                                        .token = r->prepared->token, .new_key = p->new_key};
    s->content_id = p->saved_content_id;
    s->request_id = r->prepared->token;
    s->outcome = SAVECTL_ADMITTED;
    s->cutoff = r->pending;
    s->renamed = PERHAPS_RENAMED;
    s->phase = SAVECTL_RECOVERY_PENDING_CLEAN;
    go(s, OP_FENCE);
    return SAVECTL_OK;
}

savectl_err savectl_create(savectl **out, const savectl_options *o)
{
    ASSERT(out != NULL && o != NULL && o->pool != NULL && o->reserve != NULL && o->log != NULL);
    ASSERT(o->session.checkpoint != NULL && o->session.fence != NULL &&
           o->session.release_fence != NULL && o->buffer_id != 0 && o->current_id != 0);
    if (journal_state(o->log) == JOURNAL_RECOVERING) return SAVECTL_BUSY;
    if (o->binding != NULL && name_fault(o->binding->path) != OS_OK) return SAVECTL_FILE_IO;
    os_err oe = OS_OK;
    if (o->source != NULL && file_source_validate(o->source, &oe) != FILE_OK) return SAVECTL_SOURCE;
    base_arena arena;
    if (base_arena_init(&arena, sizeof(savectl)) != 0) return SAVECTL_NOMEM;
    savectl *s = base_arena_alloc(&arena, sizeof *s, _Alignof(savectl));
    ASSERT(s != NULL);
    /* A fresh reservation reads as zero. */
    s->arena = arena;
    s->session = o->session;
    s->pool = o->pool;
    s->reserve = o->reserve;
    s->log = o->log;
    s->buffer_id = o->buffer_id;
    s->current_id = o->current_id;
    s->saved_id = o->saved_id;
    s->temp.fd = (os_file)OS_FILE_INIT;
    s->temp.dir = (os_dir)OS_DIR_INIT;
    if (o->binding != NULL) {
        s->bound = BOUND;
        s->binding = *o->binding;
    }
    if (o->recovery != NULL) {
        savectl_err e = create_recovered(s, o);
        if (e != SAVECTL_OK) {
            base_arena_free(&arena);
            return e;
        }
    }
    if (o->source != NULL) s->source = file_source_retain(o->source);
    *out = s;
    return SAVECTL_OK;
}

void savectl_content_identity(savectl *s, uint64_t current_id)
{
    ASSERT(s != NULL && current_id != 0);
    s->current_id = current_id;
    s->revision++;
}

savectl_model savectl_get_model(const savectl *s)
{
    ASSERT(s != NULL);
    return (savectl_model){.phase = s->phase, .closing = s->closing, .current_id = s->current_id,
                           .saved_id = s->saved_id, .request_id = s->request_id,
                           .dirty = s->saved_id == 0 || s->saved_id != s->current_id,
                           .outcome = s->outcome, .failure = s->failure};
}

const file_expectation *savectl_target_identity(const savectl *s)
{
    ASSERT(s != NULL);
    return s->bound == BOUND ? &s->binding.expectation : NULL;
}

savectl_err savectl_save_request(savectl *s, const savectl_request *q)
{
    ASSERT(s != NULL && q != NULL && q->snapshot != NULL && q->destination != NULL &&
           q->content_id != 0);
    if (s->closing == SAVECTL_CLOSE_PENDING) return SAVECTL_CLOSED;
    if (s->phase == SAVECTL_IDLE_CHANGED) return SAVECTL_CHANGED;
    if (s->phase != SAVECTL_IDLE_CLEAN) return SAVECTL_BUSY;
    const file_target *d = q->destination;
    bool unseen = s->transport == STOPPED; /* the last look at the binding failed */
    if (unseen && strncmp(d->path, s->binding.path, OS_PATH_MAX) == 0) {
        go(s, OP_CHECK);
        return SAVECTL_FILE_IO;
    }
    if ((!unseen && s->transport != IDLE) || errand(s) != OP_NONE || q->content_id != s->current_id)
        return SAVECTL_BUSY;
    os_err fault = name_fault(d->path);
    if (fault != OS_OK) {
        blame_file(s, FILE_ERR_IO, fault);
        return SAVECTL_FILE_IO;
    }
    if (d->expectation.presence == FILE_PRESENT && d->expectation.stat.kind != OS_KIND_FILE)
        return SAVECTL_UNSUPPORTED;
    /* An observation is no authority over the accepted binding. */
    if (s->bound == BOUND && strcmp(d->path, s->binding.path) == 0 &&
        file_expectation_diff(&s->binding.expectation, &d->expectation) != FILE_CHG_NONE)
        return SAVECTL_CHANGED;
    journal_err e = journal_capture(s->log, s->buffer_id, q->displaced_key, strlen(d->path),
                                    &s->capture, &s->cutoff);
    if (e != JOURNAL_OK) {
        blame_journal(s, e, 0);
        return of_journal(e);
    }
    if (unseen) s->hinted++; /* that look is still owed (A38 e) */
    s->renamed = NOT_RENAMED;
    s->dest = *d;
    s->snapshot = piece_snapshot_retain(q->snapshot);
    s->content_id = q->content_id;
    s->request_id = s->capture.token;
    s->outcome = SAVECTL_ADMITTED;
    s->failure = (savectl_failure){0};
    s->phase = SAVECTL_PREPARING;
    go(s, OP_PREPARE);
    return SAVECTL_OK;
}

savectl_err savectl_resolve(savectl *s)
{
    ASSERT(s != NULL);
    switch (s->phase) {
    case SAVECTL_FINISHING:
        /* A torn record waits for the session; the name can be checked now. */
        if (s->transport == RUNNING && class_of(s->op) == CLASS_RECORD && running(s) == POSSIBLE) {
            go(s, OP_CONFIRM);
            return SAVECTL_OK;
        }
        break;
    case SAVECTL_DIRSYNC_RETRY:
    case SAVECTL_RECOVERY_PENDING_CLEAN:
    case SAVECTL_RECOVERY_PENDING_CHANGED:
    case SAVECTL_CONFLICT_CANCEL:
        break;
    case SAVECTL_IDLE_CLEAN:
    case SAVECTL_IDLE_CHANGED:
    case SAVECTL_RELOADING:
    case SAVECTL_PREPARING:
    case SAVECTL_WRITING:
    case SAVECTL_VERIFYING_FD:
        return SAVECTL_BUSY;
    }
    if (s->transport != STOPPED) return SAVECTL_BUSY;
    s->transport = READY;
    return SAVECTL_OK;
}

void savectl_file_event(savectl *s)
{
    ASSERT(s != NULL);
    s->hinted++;
    /* A check that saw nothing, a protection whose source was stale. */
    if (s->transport == STOPPED &&
        (s->phase == SAVECTL_IDLE_CLEAN || s->phase == SAVECTL_IDLE_CHANGED))
        s->transport = READY;
}

/* Idle, open, and no effect of an earlier decision outstanding. A protection
 * that is not running gives way: Keep and reload each replace it. */
static savectl_err available(const savectl *s)
{
    if (s->closing == SAVECTL_CLOSE_PENDING) return SAVECTL_CLOSED;
    if (s->phase != SAVECTL_IDLE_CLEAN && s->phase != SAVECTL_IDLE_CHANGED) return SAVECTL_BUSY;
    return s->cutoff != NULL || s->transport == RUNNING ? SAVECTL_BUSY : SAVECTL_OK;
}

savectl_err savectl_reload(savectl *s)
{
    ASSERT(s != NULL);
    savectl_err e = available(s);
    if (e != SAVECTL_OK) return e;
    if (s->bound != BOUND) return SAVECTL_FILE_IO; /* there is nothing to read */
    if (s->retired != NULL) return SAVECTL_BUSY;
    void *room;
    if (os_vm_reserve(&room, file_extent()) != OS_OK) return SAVECTL_NOMEM;
    int rc = file_open_begin(room, s->pool, s->binding.path, NULL);
    if (rc != FILE_OK) { /* the pool is full: nothing was submitted */
        os_vm_release(room, file_extent());
        return of_file(rc);
    }
    drop(s, R_CHECKPOINT);
    s->acquired = room;
    s->acquisition = s->acquired->open_job.h;
    s->acquired_status = FILE_OK;
    s->reload_revision = s->revision;
    s->reload_hint = s->checked = s->hinted; /* this observation answers them */
    s->former = s->phase;
    s->phase = SAVECTL_RELOADING;
    s->op = OP_ACQUIRE;
    s->transport = RUNNING;
    return SAVECTL_OK;
}

savectl_err savectl_keep(savectl *s)
{
    ASSERT(s != NULL);
    savectl_err e = available(s);
    if (e != SAVECTL_OK) return e;
    if (s->phase != SAVECTL_IDLE_CHANGED) return SAVECTL_BUSY;
    drop(s, R_CHECKPOINT);
    go(s, OP_KEEP_OBSERVE);
    s->checked = s->hinted;
    return SAVECTL_OK;
}

savectl_err savectl_take_reload(savectl *s, uint64_t new_id, savectl_reload_result *out)
{
    ASSERT(s != NULL && out != NULL && new_id != 0);
    if (s->closing == SAVECTL_CLOSE_PENDING) return SAVECTL_CLOSED;
    if (s->phase != SAVECTL_RELOADING) return SAVECTL_BUSY;
    if (revoked(s)) return SAVECTL_CHANGED;
    if (s->op != OP_TAKE) return SAVECTL_BUSY;
    *out = (savectl_reload_result){s->tree, s->acquired};
    s->retired = s->source;
    int rc = file_source_acquire(s->acquired, &s->source);
    ASSERT(rc == FILE_OK);
    s->binding.expectation = *file_baseline(s->acquired);
    s->acquired = NULL;
    s->tree = NULL;
    s->current_id = s->saved_id = new_id;
    s->revision++;
    s->failure = (savectl_failure){0};
    s->phase = SAVECTL_IDLE_CLEAN;
    rest(s);
    return SAVECTL_OK;
}

savectl_err savectl_release_source(struct file *source)
{
    ASSERT(source != NULL);
    file_close_begin(source);
    if (!file_close_ready(source)) return SAVECTL_BUSY;
    free_file(source);
    return SAVECTL_OK;
}

savectl_err savectl_rebase_target(savectl *s, const file_target *binding)
{
    ASSERT(s != NULL);
    if (s->closing == SAVECTL_CLOSE_PENDING) return SAVECTL_CLOSED;
    if (s->phase == SAVECTL_IDLE_CHANGED) return SAVECTL_CHANGED;
    if (s->phase != SAVECTL_IDLE_CLEAN || s->transport != IDLE) return SAVECTL_BUSY;
    if (binding == NULL) {
        if (s->bound == BOUND) s->bound = DETACHED;
        s->saved_id = 0;
        return SAVECTL_OK;
    }
    if (name_fault(binding->path) != OS_OK) return SAVECTL_CHANGED;
    if (s->bound != BOUND || strcmp(s->binding.path, binding->path) != 0 ||
        file_expectation_diff(&s->binding.expectation, &binding->expectation) != FILE_CHG_NONE)
        s->saved_id = 0;
    s->bound = BOUND;
    s->binding = *binding;
    return SAVECTL_OK;
}

void savectl_close_begin(savectl *s)
{
    ASSERT(s != NULL);
    if (s->closing == SAVECTL_CLOSE_PENDING) return;
    s->closing = SAVECTL_CLOSE_PENDING;
    if (s->transport == RUNNING && (s->op == OP_PREPARE || s->op == OP_PUBLISH))
        work_cancel(s->pool, s->handle);
}

void savectl_discard(savectl *s)
{
    ASSERT(s != NULL);
    s->text = DISCARD_TEXT;
    savectl_close_begin(s);
}

savectl_err savectl_destroy(savectl *s)
{
    ASSERT(s != NULL);
    /* A token always has an operation, so an idle slot owes nothing. */
    if (s->closing != SAVECTL_CLOSE_PENDING || s->transport != IDLE ||
        s->source != NULL || s->retired != NULL ||
        (s->phase != SAVECTL_IDLE_CLEAN && s->phase != SAVECTL_IDLE_CHANGED))
        return SAVECTL_BUSY;
    base_arena arena = s->arena;
    base_arena_free(&arena);
    return SAVECTL_OK;
}
