/* A small session for the suites of edit beside savectl (v2-27l): two tabs on
 * one named journal, each an edit buffer and a save controller over real
 * files. It holds the host's half of savectl.h: the checkpoint and the fence
 * that protects the other tab, and what edit is told of a save. */
#ifndef TESTS_EDIT_DESK_H
#define TESTS_EDIT_DESK_H

#include "edit_named.h"
#include "savectl/savectl.h"

typedef struct desk desk;
typedef struct tab {
    desk *desk;
    named n;
    savectl *s;
    char path[256];   /* of its binding; empty: none */
    uint64_t key;     /* the generation that binding names */
    uint64_t asked;   /* the content id of its latest save */
    uint64_t found;   /* a restart's buffer without an edit: its content id */
    bool marked;      /* edit holds the bookmark of an open save */
    bool settled;     /* the save has ended, edit has not heard */
    journal_request *cover, *barrier; /* the protection of this tab as a peer */
    bool covered;
} tab;
struct desk {
    session *j;
    tab tab[2];
    uint64_t displaced; /* by the open save */
};

/* Jobs end within the turn that starts them, so a life takes the same steps
 * each time. The rename is on the worker and the UI waits for it. */
static unsigned desk_jobs;
work_handle __real_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job);
work_handle __wrap_work_submit(work_pool *p, work_job job)
{
    work_handle h = __real_work_submit(p, job);
    desk_jobs++;
    while (h.epoch && !work_handle_finished(p, h)) os_sleep_ns(2000);
    return h;
}

/* ---- the session's answers ---- */
static inline savectl_err desk_answer(journal_err e)
{
    switch (e) {
    case JOURNAL_OK: return SAVECTL_OK;
    case JOURNAL_WAIT: return SAVECTL_BUSY;
    case JOURNAL_SOURCE: return SAVECTL_SOURCE;
    case JOURNAL_LIMIT: return SAVECTL_LIMIT;
    case JOURNAL_NOMEM: return SAVECTL_NOMEM;
    case JOURNAL_SUPERSEDED: case JOURNAL_DAMAGED: case JOURNAL_IO: break;
    }
    return SAVECTL_JOURNAL_IO;
}

static inline savectl_err desk_checkpoint(void *ctx, const journal_target *target, journal_request **out)
{
    tab *t = ctx;
    piece_snapshot *text;
    uint64_t id = t->found, saved = t->s ? savectl_get_model(t->s).saved_id : 0;
    if (t->n.edit) {
        edit_boundary at;
        /* A final on its way: the journal's boundary may be ahead of the text. */
        if (edit_read(t->n.edit, &at) == EDIT_FINAL_PENDING) return SAVECTL_BUSY;
        text = piece_snapshot_retain(at.snapshot);
        id = at.content_id;
    } else {
        REQUIRE(piece_snapshot_take(t->n.tree, &text) == PIECE_OK);
    }
    journal_err e = journal_checkpoint_request(t->desk->j->r.j, t->n.owner, text,
                                               (journal_checkpoint_goal){.current_id = id, .saved_id = saved},
                                               target, file_backing_validate, NULL, out);
    piece_snapshot_release(text);
    return desk_answer(e);
}

/* Durable text of a tab whose file a save of the other one replaces. */
static inline savectl_err desk_protect(tab *t)
{
    journal *j = t->desk->j->r.j;
    if (t->covered) return SAVECTL_OK;
    edit_boundary at;
    if (edit_read(t->n.edit, &at) != EDIT_IDLE) return SAVECTL_BUSY;
    if (!t->cover) {
        savectl_err e = desk_checkpoint(t, NULL, &t->cover);
        return e == SAVECTL_OK ? SAVECTL_BUSY : e;
    }
    if (!t->barrier) {
        journal_result got = journal_request_result(t->cover);
        if (got.status == JOURNAL_WAIT) return SAVECTL_BUSY;
        REQUIRE(got.status == JOURNAL_OK);
        journal_err e = journal_sync(j, NULL, got.position, &t->barrier);
        return e == JOURNAL_OK ? SAVECTL_BUSY : desk_answer(e);
    }
    journal_result got = journal_request_result(t->barrier);
    if (got.status == JOURNAL_WAIT) return SAVECTL_BUSY;
    REQUIRE(got.status == JOURNAL_OK && got.publication == JOURNAL_DURABLE);
    journal_request_release(t->barrier);
    journal_request_release(t->cover);
    t->cover = t->barrier = NULL;
    t->covered = true;
    return SAVECTL_OK;
}

static inline savectl_err desk_fence(void *ctx, uint64_t token, os_identity incoming)
{
    tab *t = ctx, *other = &t->desk->tab[t == t->desk->tab];
    (void)token;
    (void)incoming;
    if (!other->n.edit || !t->desk->displaced || other->key != t->desk->displaced) return SAVECTL_OK;
    return desk_protect(other);
}

static inline void desk_release(void *ctx, uint64_t token, savectl_settlement how)
{
    tab *t = ctx;
    REQUIRE(!t->settled && token == savectl_get_model(t->s).request_id);
    if (how.result == SAVECTL_INSTALLED) t->key = how.installed.key;
    t->settled = true;
}

/* ---- turns ---- */
static inline void desk_route(const work_msg *m, void *ud)
{
    desk *d = ud;
    if (journal_receive(d->j->r.j, m)) return;
    for (size_t i = 0; i < 2; i++)
        if (d->tab[i].s && savectl_receive(d->tab[i].s, m)) return;
    file_msg ours;
    (void)file_msg_decode(m, &ours);
}

/* One turn without input. A torn record is repaired as soon as it is seen. */
static inline void desk_turn(desk *d)
{
    journal *j = d->j->r.j;
    (void)work_mailbox_drain(d->j->r.pool, desk_route, d);
    if (journal_state(j) == JOURNAL_GAP) REQUIRE(journal_reconcile(j) == JOURNAL_OK);
    journal_service(j);
    for (size_t i = 0; i < 2; i++) {
        tab *t = &d->tab[i];
        if (!t->s) continue;
        savectl_tick(t->s);
        if (!t->settled) continue;
        t->settled = false;
        if (!t->marked) continue;
        t->marked = false;
        savectl_model m = savectl_get_model(t->s);
        edit_save_boundary(t->n.edit, m.outcome == SAVECTL_SAVED ? EDIT_SAVE_INSTALLED : EDIT_SAVE_RELEASED);
        if (!m.saved_id) edit_save_boundary(t->n.edit, EDIT_SAVE_FORGOTTEN);
    }
}

/* Turns until nothing moves without the user. A refused step is asked again
 * every tick, so a few still turns decide it. */
static inline void desk_settle(desk *d)
{
    for (int still = 0, turns = 0; still < 4; turns++) {
        REQUIRE(turns < 100000); /* (G) a stop for work that never ends */
        unsigned jobs = desk_jobs;
        desk_turn(d);
        bool more = jobs != desk_jobs || work_mailbox_pending(d->j->r.pool) || journal_runnable(d->j->r.j) ||
                    journal_state(d->j->r.j) == JOURNAL_GAP;
        for (size_t i = 0; i < 2; i++) more |= d->tab[i].s && savectl_runnable(d->tab[i].s);
        still = more ? 0 : still + 1;
    }
}

/* ---- a tab ---- */
static inline void desk_observe(const char *path, file_target *t)
{
    os_err oe = OS_OK;
    memset(t, 0, sizeof *t);
    REQUIRE(snprintf(t->path, sizeof t->path, "%s", path) < (int)sizeof t->path);
    REQUIRE(file_expectation_observe_path(path, &t->expectation, &oe) == FILE_OK);
}

static inline savectl_options tab_options(tab *t, uint64_t id, uint64_t saved)
{
    return (savectl_options){.session = {t, desk_checkpoint, desk_fence, desk_release}, .pool = t->desk->j->r.pool,
                             .reserve = t->desk->j->reserve, .log = t->desk->j->r.j, .buffer_id = t->n.owner,
                             .current_id = id, .saved_id = saved};
}

/* path NULL: untitled. */
static inline tab *tab_open(desk *d, size_t slot, const char *path)
{
    tab *t = &d->tab[slot];
    *t = (tab){.desk = d};
    if (!path) {
        named_untitled(d->j, &t->n);
        savectl_options o = tab_options(t, 1, 0);
        REQUIRE(savectl_create(&t->s, &o) == SAVECTL_OK);
        return t;
    }
    named_file(d->j, &t->n, path);
    submit_target(&d->j->r, t->n.owner, path);
    t->key = t->n.source;
    REQUIRE(snprintf(t->path, sizeof t->path, "%s", path) < (int)sizeof t->path);
    file_target at = {.expectation = *file_baseline(t->n.f)};
    memcpy(at.path, path, strlen(path));
    savectl_options o = tab_options(t, 1, 1);
    o.binding = &at;
    REQUIRE(file_source_acquire(t->n.f, &o.source) == FILE_OK);
    REQUIRE(savectl_create(&t->s, &o) == SAVECTL_OK);
    file_source_release(o.source);
    return t;
}

static inline edit_boundary tab_at(const tab *t)
{
    edit_boundary at;
    (void)edit_read(t->n.edit, &at);
    return at;
}
static inline savectl_model tab_model(const tab *t) { return savectl_get_model(t->s); }

/* The reply of a finished command, and what the controller is owed for it. */
static inline void tab_submit(tab *t)
{
    ef_submit(t->n.edit);
    savectl_content_identity(t->s, tab_at(t).content_id);
}

/* Saves over path; displaced is the key of the generation there, or 0. */
static inline savectl_err tab_save(tab *t, const char *path, uint64_t displaced)
{
    edit_boundary at;
    REQUIRE(edit_read(t->n.edit, &at) == EDIT_IDLE);
    file_target to;
    desk_observe(path, &to);
    const file_expectation *own = savectl_target_identity(t->s);
    if (own && !strcmp(path, t->path)) to.expectation = *own;
    savectl_err e = savectl_save_request(t->s, &(savectl_request){.snapshot = at.snapshot, .destination = &to,
                                                                  .displaced_key = displaced,
                                                                  .content_id = at.content_id});
    if (e != SAVECTL_OK) return e;
    edit_save_boundary(t->n.edit, EDIT_SAVE_CAPTURED);
    t->marked = true;
    t->asked = at.content_id;
    t->desk->displaced = displaced;
    REQUIRE(snprintf(t->path, sizeof t->path, "%s", path) < (int)sizeof t->path);
    return SAVECTL_OK;
}

/* Every way out that needs no word of the user: close, and resolve as often
 * as it is taken. (P) The longest is five resolves (savectl_rig.h). */
static inline bool tab_shut(tab *t)
{
    savectl_close_begin(t->s);
    desk_settle(t->desk);
    for (int i = 0; savectl_destroy(t->s) != SAVECTL_OK; i++) {
        if (i == 5) return false;
        (void)savectl_resolve(t->s);
        desk_settle(t->desk);
    }
    t->s = NULL;
    return true;
}

/* The user has given the text up, and only then: the buffer goes on with a new
 * empty tree. Emptying the old one would keep its mapped backing, whose
 * source savectl cannot use. The new edit is made first, so a refusal leaves
 * the tab as it was. The id is above every one a save can still name. */
static inline void tab_give_up(tab *t)
{
    savectl_discard(t->s);
    named fresh = t->n;
    REQUIRE(piece_open_copy(t->desk->j->reserve, NULL, 0, &fresh.tree) == PIECE_OK);
    uint64_t id = tab_at(t).content_id, saved = tab_model(t).saved_id;
    if (id < saved) id = saved;
    if (id < t->asked) id = t->asked;
    edit_options o = {.tree = fresh.tree, .journal = t->desk->j->r.j, .buffer_id = t->n.owner,
                      .history_cap_bytes = undo_default_cap_bytes(), .current_id = id + 1};
    REQUIRE(edit_create(&fresh.edit, &o) == EDIT_OK);
    if (t->marked) edit_save_boundary(t->n.edit, EDIT_SAVE_RELEASED);
    t->marked = false;
    edit_destroy(t->n.edit);
    t->n = fresh;
    savectl_content_identity(t->s, id + 1);
}

/* After its controller has gone. */
static inline void tab_close(tab *t)
{
    REQUIRE(!t->s && !t->cover && !t->barrier);
    named_close(t->desk->j, &t->n);
}

/* ---- a restart ---- */
/* Ends the open save of a recovered buffer as a host would before it makes an
 * edit of it. A buffer without text keeps its save (v2-0fv.29, section 1)
 * until the user gives it up: then it, too, goes on with an empty tree. */
static inline void desk_finish_save(session *s, found_buffer *f, bool given_up)
{
    if (!f->pending || (!f->tree && !given_up)) return;
    bool textless = !f->tree;
    if (textless) {
        REQUIRE(piece_open_copy(s->reserve, NULL, 0, &f->tree) == PIECE_OK);
        f->current_id++;
    }
    desk d = {.j = s};
    tab *t = &d.tab[0];
    *t = (tab){.desk = &d, .n = {.owner = f->owner, .tree = f->tree}, .found = f->current_id};
    static journal_target intended;
    static journal_save prepared;
    intended = (journal_target){.binding = JOURNAL_TARGET_UNTITLED};
    journal_generation newest = {0};
    for (size_t i = 0; i < s->controls; i++) {
        const journal_frame *c = &s->control[i];
        if (c->type == JOURNAL_REC_GENERATION)
            REQUIRE(journal_generation_decode(c, &newest) == JOURNAL_CODEC_OK);
        if (c->buffer_id != f->owner) continue;
        if (c->type == JOURNAL_REC_TARGET || c->type == JOURNAL_REC_CHECKPOINT_TARGET)
            REQUIRE(journal_target_decode(c, &intended) == JOURNAL_CODEC_OK);
        if (c->type != JOURNAL_REC_SAVE) continue;
        REQUIRE(journal_save_decode(c, &prepared) == JOURNAL_CODEC_OK);
        if (prepared.phase == JOURNAL_SAVE_FINISHED) /* it moves the target too */
            intended = (journal_target){.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT,
                                        .expected = newest.identity, .path = prepared.finished.path,
                                        .path_len = prepared.finished.path_len};
    }
    REQUIRE(prepared.phase == JOURNAL_SAVE_PREPARED);
    file_target now;
    savectl_options o = tab_options(t, f->current_id, f->saved_id);
    if (intended.binding == JOURNAL_TARGET_BOUND) {
        REQUIRE(intended.path_len < sizeof t->path);
        memcpy(t->path, intended.path, intended.path_len);
        desk_observe(t->path, &now);
        o.binding = &now;
    }
    o.recovery = &(savectl_recovery){&intended, &prepared, f->pending};
    REQUIRE(savectl_create(&t->s, &o) == SAVECTL_OK);
    f->pending = NULL;
    if (textless) savectl_discard(t->s);
    desk_settle(&d);
    REQUIRE(tab_shut(t));
}

#endif
