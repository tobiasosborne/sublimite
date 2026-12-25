/* Rotation against the flat model of tests/support/journal_model.h (v2-0fv.30):
 * a start after it must say what a start before it says. */
#ifndef TESTS_SUPPORT_JOURNAL_ROTATE_MODEL_H
#define TESTS_SUPPORT_JOURNAL_ROTATE_MODEL_H

#include "journal_model.h"

static inline journal_result rotated(session *s)
{
    journal_request *q = NULL;
    REQUIRE(journal_rotate(s->r.j, &q) == JOURNAL_OK);
    REQUIRE(journal_request_result(q).status == JOURNAL_WAIT);
    return session_finish(s, q);
}

static inline const char *in_place(const place *p, const char *name)
{
    static char path[4][256];
    static unsigned n;
    char *out_path = path[n++ % 4];
    REQUIRE(snprintf(out_path, 256, "%s/%s", p->dir, name) < 256);
    return out_path;
}

typedef struct effective { journal_target_binding binding; size_t len; uint8_t path[256]; } effective;
static inline effective bound_to(session *s, uint64_t owner)
{
    effective e = {JOURNAL_TARGET_UNTITLED, 0, {0}};
    bool settled = false; /* a TARGET or a save outranks every BASE */
    for (size_t i = 0; i < s->controls; i++) {
        const journal_frame *f = &s->control[i];
        journal_target t;
        journal_save v;
        journal_base b;
        const uint8_t *path = NULL;
        size_t len = 0;
        if (f->buffer_id != owner) continue;
        if (journal_target_decode(f, &t) == JOURNAL_CODEC_OK) {
            e.binding = t.binding;
            path = t.path;
            len = t.path_len;
            settled = true;
        } else if (f->type == JOURNAL_REC_SAVE && journal_save_decode(f, &v) == JOURNAL_CODEC_OK &&
                   v.phase == JOURNAL_SAVE_FINISHED) {
            e.binding = JOURNAL_TARGET_BOUND;
            path = v.finished.path;
            len = v.finished.path_len;
            settled = true;
        } else if (!settled && journal_base_decode(f, &b) == JOURNAL_CODEC_OK) {
            e.binding = b.generation_key ? JOURNAL_TARGET_BOUND : JOURNAL_TARGET_UNTITLED;
            for (size_t k = 0; k < s->controls; k++) {
                journal_generation g;
                if (journal_generation_decode(&s->control[k], &g) != JOURNAL_CODEC_OK || g.key != b.generation_key)
                    continue;
                path = g.location;
                len = g.location_len;
            }
        } else {
            continue;
        }
        REQUIRE(len <= sizeof e.path);
        memset(e.path, 0, sizeof e.path);
        e.len = len;
        if (len) memcpy(e.path, path, len);
    }
    return e;
}

/* A saved id may be known again where the old image had only lost track of it,
 * but then a file holds that text now, and a clean buffer holds it too. */
static inline void saved_is_true(const model *m, const found_buffer *b)
{
    if (!b->saved_id) return;
    REQUIRE(b->saved_id <= m->id_count);
    const model_text *t = &m->ids[b->saved_id];
    bool on_disk = false;
    for (unsigned i = 0; i < MODEL_FILES; i++) on_disk = on_disk || same_text(&m->files[i].now, t);
    REQUIRE(on_disk && (b->current_id != b->saved_id || (b->tree && tree_is(b->tree, t->at, t->n))));
}

/* Two starts say the same: every text, every name, every view and the tabs. */
static inline void same_sessions(const model *m, session *a, session *b)
{
    for (size_t i = 0; i < a->buffers; i++) {
        found_buffer *x = &a->buffer[i], *y = session_buffer(b, x->owner);
        if (!y) { /* nothing was ever said of it but an abandoned group */
            REQUIRE(x->tree && !piece_length(piece_tree_view(x->tree)));
            REQUIRE(!session_control(a, x->owner, JOURNAL_REC_VIEW) && !session_control(a, x->owner, JOURNAL_REC_BASE));
            continue;
        }
        REQUIRE((x->tree != NULL) == (y->tree != NULL));
        if (x->tree) {
            size_t n = (size_t)piece_length(piece_tree_view(x->tree));
            uint8_t text[MODEL_TEXT + 64];
            piece_iter it;
            const uint8_t *run;
            size_t at = 0;
            REQUIRE(n <= sizeof text);
            piece_iter_init(&it, piece_tree_view(x->tree), 0);
            for (size_t k; (k = piece_iter_next(&it, &run)); at += k) memcpy(text + at, run, k);
            REQUIRE(tree_is(y->tree, text, n));
        }
        saved_is_true(m, y);
        effective p = bound_to(a, x->owner), q = bound_to(b, x->owner);
        REQUIRE(p.binding == q.binding && p.len == q.len && !memcmp(p.path, q.path, sizeof p.path));
        const journal_frame *v = session_control(a, x->owner, JOURNAL_REC_VIEW);
        const journal_frame *w = session_control(b, x->owner, JOURNAL_REC_VIEW);
        REQUIRE((v != NULL) == (w != NULL) && (!v || !memcmp(v->payload, w->payload, v->payload_len)));
    }
    for (size_t i = 0; i < b->buffers; i++) REQUIRE(session_buffer(a, b->buffer[i].owner) != NULL);
    const journal_frame *v = session_control(a, 0, JOURNAL_REC_TABS), *w = session_control(b, 0, JOURNAL_REC_TABS);
    REQUIRE((v != NULL) == (w != NULL));
    if (v) REQUIRE(v->payload_len == w->payload_len && !memcmp(v->payload, w->payload, v->payload_len));
}

/* Ends every open save, by FINISHED where its file is there. */
static inline void model_settle(model *m, session *s)
{
    for (unsigned i = 0; i < MODEL_OWNERS; i++) {
        model_owner *o = &m->owners[i];
        found_buffer *b = session_buffer(s, o->id);
        if (!b || !b->pending) continue;
        if (o->save >= SAVE_INSTALLED && m->files[o->file].version == m->keys[o->key].version) {
            saving v = {.owner = o->id, .id = o->saved_as, .info = {.token = o->key, .new_key = o->key}};
            v.info.position.sequence = o->snapshot;
            REQUIRE(snprintf(v.path, sizeof v.path, "%s", m->files[o->file].path) < (int)sizeof v.path);
            saving_declared(&s->r, &v);
            (void)saving_finished(&s->r, &v);
        } else {
            (void)submit_cancelled(&s->r, o->id, o->key, 0, 0);
        }
    }
    session_drop(s);
}

/* Rotates the image the model wrote. False: an unresolved text stopped it. */
static inline bool model_rotate(model *m, work_pool *pool, piece_reserve *reserve)
{
    put_file(m->where.path, m->image, m->size);
    session s, old, fresh;
    session_start(&s, pool, reserve, m->where.path, 0);
    model_settle(m, &s);
    size_t n;
    uint8_t *whole = get_file(m->where.path, &n);
    const char *copy = in_place(&m->where, "before");
    put_file(copy, whole, n);
    free(whole);
    journal_result got = rotated(&s);
    if (got.status != JOURNAL_OK) {
        REQUIRE(got.status == JOURNAL_SOURCE);
        size_t still;
        uint8_t *kept = get_file(m->where.path, &still);
        REQUIRE(still == n);
        free(kept);
    }
    session_close(&s);
    session_start(&old, pool, reserve, copy, 0);
    session_start(&fresh, pool, reserve, m->where.path, 0);
    same_sessions(m, &old, &fresh);
    /* Only an unresolved text may stop it. */
    if (got.status == JOURNAL_SOURCE) REQUIRE(old.result.status == JOURNAL_SOURCE);
    /* And it goes on: a key in every text, then once more. */
    for (unsigned o = 0; o < MODEL_OWNERS; o++) {
        found_buffer *b = session_buffer(&fresh, m->owners[o].id);
        if (!b || !b->tree) continue;
        submit_insert(&fresh.r, b->owner, 0, "~");
        submit_insert(&old.r, b->owner, 0, "~");
    }
    session_drop(&fresh);
    (void)rotated(&fresh);
    session_close(&fresh);
    session_close(&old);
    session_start(&old, pool, reserve, copy, 0);
    session_start(&fresh, pool, reserve, m->where.path, 0);
    same_sessions(m, &old, &fresh);
    session_close(&fresh);
    session_close(&old);
    return got.status == JOURNAL_OK;
}

#endif
