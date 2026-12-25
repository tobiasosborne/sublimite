/* A flat model of whole journal images (v2-0fv.29), shared by
 * journal_recover_model_test and journal_recover_fuzz. A stream of choices
 * writes records of every type and role by hand, with no writer, among real
 * files that get saved over and replaced. The truth is one byte array per
 * buffer and the list of places its text could be restarted from; recovery
 * must give back exactly that text, or say it is unresolved exactly when no
 * such place is left. */
#ifndef JOURNAL_MODEL_H
#define JOURNAL_MODEL_H

#include "../journal_recover_fixture.h"

enum { MODEL_OWNERS = 4, MODEL_FILES = 4, MODEL_KEYS = 64, MODEL_IDS = 256, MODEL_LIST = 128, MODEL_TEXT = 512,
       MODEL_TYPES = JOURNAL_REC_CHECKPOINT_TARGET + 1 };

typedef struct model_text { uint32_t n; uint8_t at[MODEL_TEXT]; } model_text;

/* A name on disk; the version moves whenever another file takes it or its
 * content changes. A changed mode does not move it: every text here is shorter
 * than the prefix, so its declaration attests the whole of it. */
typedef struct model_file { char path[256]; unsigned version; model_text now; } model_file;

typedef enum model_key_state { KEY_RESERVED, KEY_STAGED, KEY_ACTIVE } model_key_state;
typedef struct model_key {
    model_key_state state;
    unsigned file, version;
    model_text text;
    journal_generation decl;
    bool declared;
} model_key;

typedef struct model_anchor { uint64_t covered; unsigned key; } model_anchor; /* key 0: stands alone */
typedef struct model_command { uint64_t sequence; unsigned key; bool bad; } model_command;

typedef enum model_save { SAVE_NONE, SAVE_CAPTURED, SAVE_OPEN, SAVE_INSTALLED, SAVE_DECLARED } model_save;
typedef struct model_owner {
    uint64_t id, boundary, base, last;
    model_text text;
    unsigned text_id;       /* 0: the current text has no recorded id */
    model_anchor anchors[MODEL_LIST];
    size_t anchor_count;
    model_command commands[MODEL_LIST];
    size_t command_count;
    /* the open command group */
    bool group;
    unsigned members;
    model_text after;
    model_command pending;
    /* the open checkpoint group */
    int slice;              /* -1: none, 0: BEGUN, 1: slices, 2: TARGET written */
    uint64_t covered;
    model_text pinned;
    unsigned pinned_id, pinned_saved;
    uint32_t written;
    uint64_t checkpoint;    /* sequence of the newest COMMIT */
    uint64_t checkpoint_covered;
    /* the save */
    model_save save;
    unsigned key, file, saved_as;
    uint64_t snapshot;
    model_text saved;
    int view;
} model_owner;

typedef struct model {
    const uint8_t *input;   /* NULL: seed drives the choices */
    size_t left;
    uint64_t seed;
    place where;
    uint8_t *image;
    size_t size, cap;
    uint64_t sequence;
    unsigned serial, overwritten;
    model_file files[MODEL_FILES];
    model_key keys[MODEL_KEYS];
    unsigned key_count;
    model_text ids[MODEL_IDS];
    unsigned id_count;
    bool id_written[MODEL_IDS]; /* a complete record names it */
    model_owner owners[MODEL_OWNERS];
    uint64_t tabs[MODEL_OWNERS], tabs_sequence, tabs_frame;
    size_t tabs_count;
    bool wrote[MODEL_TYPES], phases[JOURNAL_SAVE_CANCELLED + 1];
} model;

/* ---- choices ---- */
static uint32_t pick(model *m, uint32_t below)
{
    if (m->input) {
        if (!m->left) return 0;
        m->left--;
        return *m->input++ % below;
    }
    m->seed = m->seed * UINT64_C(6364136223846793005) + 1442695040888963407u;
    return (uint32_t)(m->seed >> 33) % below;
}
static inline bool model_ended(const model *m) { return m->input && !m->left; }

/* ---- bytes ---- */
static size_t model_record(model *m, uint8_t *out, size_t cap, journal_record_type type, uint64_t owner,
                           const uint8_t *payload, size_t n)
{
    size_t len = 0;
    REQUIRE(journal_record_encode(out, cap, &len, type, type == JOURNAL_REC_PAD ? 0 : m->sequence + 1, owner, payload,
                                  n, m->size - JOURNAL_PREAMBLE_BYTES) == JOURNAL_CODEC_OK);
    return len;
}

static uint64_t emit(model *m, journal_record_type type, uint64_t owner, const uint8_t *payload, size_t n)
{
    REQUIRE(m->cap - m->size > n + 64);
    m->size += model_record(m, m->image + m->size, m->cap - m->size, type, owner, payload, n);
    m->wrote[type] = true;
    if (type != JOURNAL_REC_PAD) m->sequence++;
    return m->sequence;
}

/* ---- texts ---- */
static void edit_text(model_text *t, uint64_t at, uint64_t del, const uint8_t *bytes, size_t n)
{
    REQUIRE(at + del <= t->n && t->n - del + n <= MODEL_TEXT);
    memmove(t->at + at + n, t->at + at + del, t->n - at - del);
    if (n) memcpy(t->at + at, bytes, n);
    t->n = (uint32_t)(t->n - del + n);
}
static bool same_text(const model_text *a, const model_text *b) { return a->n == b->n && !memcmp(a->at, b->at, a->n); }

/* Never the same content twice, so a stale file cannot pass by luck. */
static void fresh_text(model *m, model_text *t)
{
    char s[32];
    int n = snprintf(s, sizeof s, "<%u>", ++m->serial);
    t->n = 0;
    edit_text(t, 0, 0, (const uint8_t *)s, (size_t)n);
    for (uint32_t i = pick(m, 24); i; i--) edit_text(t, t->n, 0, (const uint8_t *)"abcdefgh" + i % 8, 1);
}

static unsigned id_of(model *m, model_owner *o)
{
    if (!o->text_id) {
        o->text_id = ++m->id_count;
        REQUIRE(o->text_id < MODEL_IDS);
        m->ids[o->text_id] = o->text;
    }
    return o->text_id;
}

/* ---- one record or file step each ---- */

static bool key_intact(const model *m, unsigned k)
{
    return !k || (m->keys[k].declared && m->files[m->keys[k].file].version == m->keys[k].version);
}

static void write_generation(model *m, unsigned k)
{
    uint8_t p[72 + 256];
    size_t n = 0;
    REQUIRE(journal_generation_encode(p, sizeof p, &n, &m->keys[k].decl) == JOURNAL_CODEC_OK);
    (void)emit(m, JOURNAL_REC_GENERATION, 0, p, n);
}

/* A new key for what a file holds now, or an old one again as VALUE_ONLY. */
static void step_generation(model *m)
{
    if (m->key_count && pick(m, 4) == 0) {
        unsigned k = 1 + pick(m, m->key_count);
        if (!m->keys[k].declared) return;
        m->keys[k].decl.flags = JOURNAL_GENERATION_VALUE_ONLY;
        write_generation(m, k);
        return;
    }
    if (m->key_count + 1 == MODEL_KEYS) return;
    unsigned f = pick(m, MODEL_FILES), k = ++m->key_count;
    m->keys[k] = (model_key){.state = KEY_ACTIVE, .file = f, .version = m->files[f].version, .text = m->files[f].now,
                             .decl = generation_of(m->files[f].path, k), .declared = true};
    write_generation(m, k);
}

static void anchor(model_owner *o, uint64_t covered, unsigned key)
{
    REQUIRE(o->anchor_count < MODEL_LIST);
    o->anchors[o->anchor_count++] = (model_anchor){covered, key};
}

static void step_base(model *m, model_owner *o)
{
    uint8_t p[16];
    size_t n = 0;
    unsigned k = pick(m, m->key_count + 1);
    if (k && !m->keys[k].declared) return;
    o->text = k ? m->keys[k].text : (model_text){0};
    o->text_id = 0;
    o->group = false; /* its owner aborts it before a reload */
    journal_base b = {.generation_key = k, .content_id = id_of(m, o)};
    REQUIRE(journal_base_encode(p, sizeof p, &n, &b) == JOURNAL_CODEC_OK);
    m->id_written[o->text_id] = true;
    o->base = o->boundary = o->last = emit(m, JOURNAL_REC_BASE, o->id, p, n);
    if (!k || m->keys[k].state == KEY_ACTIVE) anchor(o, o->base, k);
}

static size_t target_payload(model *m, uint8_t *p, size_t cap)
{
    const model_file *f = &m->files[pick(m, MODEL_FILES)];
    journal_target t = {.binding = (journal_target_binding)pick(m, 3), .presence = JOURNAL_ABSENT};
    size_t n = 0;
    if (t.binding != JOURNAL_TARGET_UNTITLED) {
        t.path = (const uint8_t *)f->path;
        t.path_len = strlen(f->path);
        t.presence = JOURNAL_PRESENT;
        t.expected = identity_of(f->path);
    }
    REQUIRE(journal_target_encode(p, cap, &n, &t) == JOURNAL_CODEC_OK);
    return n;
}

/* One text operation on t; c learns which file it needs. */
static size_t text_payload(model *m, model_text *t, model_command *c, uint8_t *p, size_t cap, unsigned *role)
{
    size_t n = 0;
    uint64_t at = pick(m, t->n + 1);
    *role = pick(m, 4);
    if (*role == 1 && at < t->n) {
        journal_delete d = {at, 1 + pick(m, (uint32_t)(t->n - at))};
        REQUIRE(journal_delete_encode(p, cap, &n, &d) == JOURNAL_CODEC_OK);
        edit_text(t, at, d.len, NULL, 0);
        return n;
    }
    if (*role == 2 && m->key_count) {
        unsigned k = 1 + pick(m, m->key_count);
        const model_key *key = &m->keys[k];
        if (key->declared && key->text.n && (!c->key || c->key == k) && t->n + key->text.n <= MODEL_TEXT) {
            uint64_t from = pick(m, key->text.n);
            journal_restore r = {at, k, from, 1 + pick(m, (uint32_t)(key->text.n - from))};
            REQUIRE(journal_restore_encode(p, cap, &n, &r) == JOURNAL_CODEC_OK);
            edit_text(t, at, 0, key->text.at + from, r.len);
            c->key = k;
            if (key->state != KEY_ACTIVE || key->decl.flags) c->bad = true;
            return n;
        }
    }
    *role = 0;
    uint8_t bytes[8];
    size_t len = 1 + pick(m, sizeof bytes);
    if (t->n + len > MODEL_TEXT) len = MODEL_TEXT - t->n;
    if (!len) { /* full: make room instead */
        *role = 1;
        journal_delete d = {0, t->n};
        REQUIRE(journal_delete_encode(p, cap, &n, &d) == JOURNAL_CODEC_OK);
        t->n = 0;
        return n;
    }
    for (size_t i = 0; i < len; i++) bytes[i] = (uint8_t)('A' + pick(m, 26));
    journal_insert in = {at, bytes, len};
    REQUIRE(journal_insert_encode(p, cap, &n, &in) == JOURNAL_CODEC_OK);
    edit_text(t, at, 0, bytes, len);
    return n;
}

static void command_done(model_owner *o, model_command c, const model_text *after, uint64_t sequence)
{
    REQUIRE(o->command_count < MODEL_LIST);
    c.sequence = o->boundary = o->last = sequence;
    o->commands[o->command_count++] = c;
    o->text = *after;
    o->text_id = 0;
    o->group = false;
}

static void step_text(model *m, model_owner *o)
{
    static const journal_record_type types[] = {JOURNAL_REC_INSERT, JOURNAL_REC_DELETE, JOURNAL_REC_RESTORE_BASE_RANGE};
    uint8_t p[64];
    unsigned role;
    model_text t = o->text;
    model_command c = {0};
    size_t n = text_payload(m, &t, &c, p, sizeof p, &role);
    command_done(o, c, &t, emit(m, types[role], o->id, p, n)); /* also ends an open group */
}

static void step_group(model *m, model_owner *o)
{
    static const journal_record_type types[] = {JOURNAL_REC_COMMAND_INSERT, JOURNAL_REC_COMMAND_DELETE,
                                                JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE};
    unsigned choice = pick(m, 8);
    if (!o->group || choice == 0) { /* a new BEGIN abandons the old group */
        (void)emit(m, JOURNAL_REC_COMMAND_BEGIN, o->id, NULL, 0);
        o->group = true;
        o->members = 0;
        o->after = o->text;
        o->pending = (model_command){0};
    } else if (o->pending.key && choice == 7) { /* the key is displaced before COMMIT */
        m->keys[o->pending.key].decl.flags = JOURNAL_GENERATION_VALUE_ONLY;
        write_generation(m, o->pending.key);
    } else if (o->members && choice < 4) {
        model_command c = o->pending;
        /* Eligible at the member, and still at COMMIT. */
        if (c.key && (m->keys[c.key].state != KEY_ACTIVE || m->keys[c.key].decl.flags)) c.bad = true;
        command_done(o, c, &o->after, emit(m, JOURNAL_REC_COMMAND_COMMIT, o->id, NULL, 0));
    } else {
        uint8_t p[64];
        unsigned role;
        size_t n = text_payload(m, &o->after, &o->pending, p, sizeof p, &role);
        (void)emit(m, types[role], o->id, p, n);
        o->members++;
    }
}

static void step_checkpoint(model *m, model_owner *o)
{
    uint8_t p[512];
    size_t n = 0;
    if (o->slice < 0 || pick(m, 12) == 0) {
        (void)emit(m, JOURNAL_REC_CHECKPOINT_BEGIN, o->id, NULL, 0);
        o->slice = 0;
        o->covered = o->boundary;
        o->pinned = o->text;
        o->pinned_id = id_of(m, o);
        o->written = 0;
    } else if (o->slice == 0) {
        unsigned saved = pick(m, 3);
        journal_checkpoint c = {.covered_sequence = o->covered, .content_id = o->pinned_id, .text_len = o->pinned.n,
                                .saved_content_id = saved ? 1 + pick(m, m->id_count) : 0,
                                .flags = saved ? JOURNAL_CHECKPOINT_HAS_SAVED : 0};
        REQUIRE(journal_checkpoint_encode(p, sizeof p, &n, &c) == JOURNAL_CODEC_OK);
        o->pinned_saved = (unsigned)c.saved_content_id;
        (void)emit(m, JOURNAL_REC_CHECKPOINT_BY_VALUE, o->id, p, n);
        o->slice = 1;
    } else if (o->written < o->pinned.n) {
        uint32_t len = 1 + pick(m, o->pinned.n - o->written);
        uint8_t slice[8 + MODEL_TEXT];
        journal_insert in = {o->written, o->pinned.at + o->written, len};
        REQUIRE(journal_insert_encode(slice, sizeof slice, &n, &in) == JOURNAL_CODEC_OK);
        (void)emit(m, JOURNAL_REC_CHECKPOINT_INSERT, o->id, slice, n);
        o->written += len;
    } else if (o->slice == 1 && pick(m, 2)) {
        n = target_payload(m, p, sizeof p);
        (void)emit(m, JOURNAL_REC_CHECKPOINT_TARGET, o->id, p, n);
        o->slice = 2;
    } else {
        o->checkpoint = o->last = emit(m, JOURNAL_REC_CHECKPOINT_COMMIT, o->id, NULL, 0);
        o->checkpoint_covered = o->covered;
        m->id_written[o->pinned_id] = m->id_written[o->pinned_saved] = true;
        anchor(o, o->covered, 0);
        o->slice = -1;
    }
}

static void write_save(model *m, model_owner *o, const journal_save *s)
{
    uint8_t p[136 + 256];
    size_t n = 0;
    REQUIRE(journal_save_encode(p, sizeof p, &n, s) == JOURNAL_CODEC_OK);
    o->last = emit(m, JOURNAL_REC_SAVE, o->id, p, n);
    m->phases[s->phase] = true;
}

static void replace_file(model *m, unsigned f, const model_text *t)
{
    put_foreign(m->files[f].path, t->at, t->n);
    m->files[f].version++;
    m->files[f].now = *t;
}

/* Same inode, size and mtime, one other byte, which no text began with before. */
static void overwrite_file(model *m, unsigned f)
{
    if (!m->files[f].now.n || m->overwritten == 127) return;
    uint8_t byte = (uint8_t)(0x80u + m->overwritten++);
    put_inside(m->files[f].path, 0, &byte, 1);
    m->files[f].version++;
    m->files[f].now.at[0] = byte;
}

static bool suffix_bad(const model_owner *o, uint64_t covered)
{
    for (size_t i = 0; i < o->command_count; i++)
        if (o->commands[i].sequence > covered && o->commands[i].bad) return true;
    return false;
}

static void step_save(model *m, model_owner *o)
{
    const model_file *f = &m->files[o->file];
    journal_save s = {.token = o->key};
    if (o->save >= SAVE_OPEN && pick(m, 5) == 0) {
        bool preserved = o->checkpoint && pick(m, 2) && !suffix_bad(o, o->checkpoint_covered);
        s.phase = JOURNAL_SAVE_CANCELLED;
        s.cancelled.checkpoint_commit_sequence = preserved ? o->checkpoint : 0;
        s.cancelled.saved_content_id = pick(m, 2) ? 1 + pick(m, m->id_count) : 0;
        s.cancelled.flags = s.cancelled.saved_content_id ? JOURNAL_SAVE_CANCEL_HAS_SAVED : 0;
        write_save(m, o, &s);
        o->save = SAVE_NONE;
        return;
    }
    switch (o->save) {
    case SAVE_NONE:
        if (m->key_count + 1 == MODEL_KEYS) return;
        o->file = pick(m, MODEL_FILES);
        o->key = ++m->key_count;
        o->saved = o->text;
        o->saved_as = id_of(m, o);
        o->snapshot = o->boundary;
        o->save = SAVE_CAPTURED;
        m->keys[o->key] = (model_key){.state = KEY_RESERVED, .file = o->file, .text = o->saved};
        break;
    case SAVE_CAPTURED: {
        char temp[300];
        REQUIRE(snprintf(temp, sizeof temp, "%s.t%d", f->path, (int)(o - m->owners)) < (int)sizeof temp);
        put_file(temp, o->saved.at, o->saved.n);
        journal_wire_identity w = identity_of(temp);
        s.phase = JOURNAL_SAVE_PREPARED;
        s.prepared = (struct journal_save_prepared){
            .new_key = o->key, .snapshot_sequence = o->snapshot, .saved_content_id = o->saved_as,
            .expected_presence = JOURNAL_PRESENT, .expected = identity_of(f->path),
            .witness = {w.volume, w.index_low, w.index_high, w.size, journal_crc32c(o->saved.at, o->saved.n)},
            .path = (const uint8_t *)f->path, .path_len = strlen(f->path)};
        write_save(m, o, &s);
        m->id_written[o->saved_as] = true;
        o->save = SAVE_OPEN;
        break;
    }
    case SAVE_OPEN: {
        char temp[300];
        REQUIRE(snprintf(temp, sizeof temp, "%s.t%d", f->path, (int)(o - m->owners)) < (int)sizeof temp);
        REQUIRE(rename(temp, f->path) == 0);
        m->files[o->file].now = o->saved;
        m->keys[o->key].version = ++m->files[o->file].version;
        o->save = SAVE_INSTALLED;
        break;
    }
    case SAVE_INSTALLED:
        if (f->version != m->keys[o->key].version) break; /* a foreign file: only CANCELLED is left */
        m->keys[o->key].decl = generation_of(f->path, o->key);
        m->keys[o->key].declared = true;
        m->keys[o->key].state = KEY_STAGED;
        write_generation(m, o->key);
        o->save = SAVE_DECLARED;
        break;
    case SAVE_DECLARED:
        if (f->version == m->keys[o->key].version && pick(m, 4) == 0) {
            /* Its times move, and the next session declares it as it finds it. */
            change_mode(f->path);
            m->keys[o->key].decl = generation_of(f->path, o->key);
            write_generation(m, o->key);
            break;
        }
        if (pick(m, 8) == 0) { /* a declaration of something else: ignored (A39) */
            journal_generation honest = m->keys[o->key].decl;
            m->keys[o->key].decl.identity.ctime_ns++;
            m->keys[o->key].decl.identity.index_low++;
            write_generation(m, o->key);
            m->keys[o->key].decl = honest;
            break;
        }
        s.phase = JOURNAL_SAVE_FINISHED;
        s.finished = (struct journal_save_finished){
            .installed_key = o->key, .snapshot_sequence = o->snapshot, .saved_content_id = o->saved_as,
            .path = (const uint8_t *)f->path, .path_len = strlen(f->path)};
        write_save(m, o, &s);
        m->keys[o->key].state = KEY_ACTIVE;
        anchor(o, o->snapshot, o->key);
        o->save = SAVE_NONE;
        break;
    }
}

static void step_tabs(model *m)
{
    uint8_t p[8 + 12 * MODEL_OWNERS];
    journal_tabs_entry e[MODEL_OWNERS] = {{0}};
    size_t n = 0;
    uint32_t count = pick(m, MODEL_OWNERS + 1), mask = 0;
    bool twice = false;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t k = pick(m, 8) ? (i + m->serial) % MODEL_OWNERS : pick(m, MODEL_OWNERS);
        twice = twice || (mask >> k & 1);
        mask |= 1u << k;
        e[i] = (journal_tabs_entry){m->owners[k].id, pick(m, 3) ? JOURNAL_TABS_OPEN : JOURNAL_TABS_CLOSED_KEPT};
    }
    REQUIRE(journal_tabs_encode(p, sizeof p, &n, e, count, JOURNAL_TABS_NO_ACTIVE) == JOURNAL_CODEC_OK);
    size_t at = m->size;
    uint64_t sequence = emit(m, JOURNAL_REC_TABS, 0, p, n);
    if (twice) return;
    m->tabs_sequence = sequence;
    m->tabs_frame = at;
    m->tabs_count = count;
    for (uint32_t i = 0; i < count; i++) m->tabs[i] = e[i].buffer_id;
}

static void model_step(model *m)
{
    model_owner *o = &m->owners[pick(m, MODEL_OWNERS)];
    uint8_t p[400];
    switch (pick(m, 16)) {
    case 0: step_generation(m); break;
    case 1: step_base(m, o); break;
    case 2: o->last = emit(m, JOURNAL_REC_TARGET, o->id, p, target_payload(m, p, sizeof p)); break;
    case 3: {
        o->view = (int)pick(m, 200);
        const uint8_t view[5] = {1, 0, 0, 0, (uint8_t)o->view};
        o->last = emit(m, JOURNAL_REC_VIEW, o->id, view, sizeof view);
        break;
    }
    case 4: step_tabs(m); break;
    case 5: {
        static const uint8_t zeros[JOURNAL_PAGE_BYTES];
        size_t pad = journal_pad_length(m->size - JOURNAL_PREAMBLE_BYTES);
        if (pad && pick(m, 4) == 0) (void)emit(m, JOURNAL_REC_PAD, 0, zeros, pad - JOURNAL_HEADER_BYTES);
        break;
    }
    case 6:
        switch (pick(m, 8)) {
        case 0:
        case 1: {
            model_text t;
            fresh_text(m, &t);
            replace_file(m, pick(m, MODEL_FILES), &t);
            break;
        }
        case 2:
        case 3: change_mode(m->files[pick(m, MODEL_FILES)].path); break;
        case 4: overwrite_file(m, pick(m, MODEL_FILES)); break;
        default: break;
        }
        break;
    case 7:
    case 8: step_text(m, o); break;
    case 9:
    case 10: step_group(m, o); break;
    case 11:
    case 12:
    case 13: step_checkpoint(m, o); break;
    default: step_save(m, o); break;
    }
}

static void model_begin(model *m)
{
    m->where = place_new();
    m->cap = (size_t)4 << 20;
    m->image = malloc(m->cap);
    REQUIRE(m->image != NULL);
    journal_preamble_encode(m->image, 0, 0);
    m->size = JOURNAL_PREAMBLE_BYTES;
    for (unsigned i = 0; i < MODEL_FILES; i++) {
        model_file *f = &m->files[i];
        REQUIRE(snprintf(f->path, sizeof f->path, "%s/f%u", m->where.dir, i) < (int)sizeof f->path);
        fresh_text(m, &f->now);
        put_file(f->path, f->now.at, f->now.n);
    }
    for (unsigned i = 0; i < MODEL_OWNERS; i++) m->owners[i] = (model_owner){.id = i + 1, .slice = -1, .view = -1};
}

static void model_end(model *m)
{
    place_remove(&m->where);
    free(m->image);
}

/* ---- the verdict ---- */

static bool owner_resolved(const model *m, const model_owner *o)
{
    model_anchor all[MODEL_LIST + 2];
    size_t n = o->anchor_count;
    memcpy(all, o->anchors, n * sizeof *all);
    if (!o->base) all[n++] = (model_anchor){0, 0};
    bool installed = o->save == SAVE_INSTALLED || o->save == SAVE_DECLARED;
    if (installed && m->files[o->file].version == m->keys[o->key].version) all[n++] = (model_anchor){o->snapshot, 0};
    for (size_t i = 0; i < n; i++) {
        bool serves = all[i].covered >= o->base && key_intact(m, all[i].key) && !suffix_bad(o, all[i].covered);
        for (size_t k = 0; serves && k < o->command_count; k++)
            if (o->commands[k].sequence > all[i].covered) serves = key_intact(m, o->commands[k].key);
        if (serves) return true;
    }
    return false;
}

static bool owner_delivered(const model *m, const model_owner *o)
{
    if (!m->tabs_sequence) return o->last || o->group || o->slice >= 0;
    if (o->save >= SAVE_OPEN || o->last > m->tabs_sequence) return true;
    for (size_t i = 0; i < m->tabs_count; i++)
        if (m->tabs[i] == o->id) return true;
    return false;
}

static void check_ids(const model *m, const model_owner *o, const found_buffer *b)
{
    REQUIRE(b->current_id != 0);
    if (b->tree && b->current_id <= m->id_count && m->id_written[b->current_id])
        REQUIRE(same_text(&m->ids[b->current_id], &o->text));
    if (!b->saved_id) return;
    REQUIRE(b->saved_id <= m->id_count);
    bool on_disk = false; /* a saved id is vouched for by a file that holds its text now */
    for (unsigned i = 0; i < MODEL_FILES; i++)
        on_disk = on_disk || same_text(&m->files[i].now, &m->ids[b->saved_id]);
    REQUIRE(on_disk);
}

/* TELL=1 with one seed: what the model knows of a buffer, beside what came back. */
static void tell_owner(const model *m, const model_owner *o, const found_buffer *b)
{
    if (!getenv("TELL")) return;
    fprintf(stderr, "buffer %d: base %d, boundary %d, save %d of key %u at %d in file %u\n want ", (int)o->id,
            (int)o->base, (int)o->boundary, (int)o->save, o->key, (int)o->snapshot, o->file);
    (void)fwrite(o->text.at, 1, o->text.n, stderr);
    fprintf(stderr, "\n got  ");
    piece_iter it;
    const uint8_t *run;
    if (b->tree) piece_iter_init(&it, piece_tree_view(b->tree), 0);
    for (size_t n; b->tree && (n = piece_iter_next(&it, &run));) (void)fwrite(run, 1, n, stderr);
    fprintf(stderr, "%s\n", b->tree ? "" : "(unresolved)");
    for (size_t i = 0; i < o->anchor_count; i++)
        fprintf(stderr, " anchor covers %d on key %u%s\n", (int)o->anchors[i].covered, o->anchors[i].key,
                key_intact(m, o->anchors[i].key) ? "" : " (gone)");
    for (size_t i = 0; i < o->command_count; i++)
        if (o->commands[i].key)
            fprintf(stderr, " command %d on key %u%s%s\n", (int)o->commands[i].sequence, o->commands[i].key,
                    o->commands[i].bad ? " (bad)" : "", key_intact(m, o->commands[i].key) ? "" : " (gone)");
}

/* The session against the truth. An abandoned open group may or may not name
 * its owner, so only owners with a complete record are demanded. */
static void model_check(model *m, session *s, bool damaged)
{
    bool lost = false;
    for (unsigned i = 0; i < MODEL_OWNERS; i++) {
        const model_owner *o = &m->owners[i];
        found_buffer *b = session_buffer(s, o->id);
        REQUIRE((b != NULL) == owner_delivered(m, o));
        if (!b) continue;
        bool resolved = owner_resolved(m, o);
        tell_owner(m, o, b);
        REQUIRE((b->tree != NULL) == resolved);
        lost = lost || !resolved;
        if (resolved) REQUIRE(tree_is(b->tree, o->text.at, o->text.n));
        REQUIRE((b->pending != NULL) == (o->save >= SAVE_OPEN));
        if (b->pending) {
            const journal_frame *f = session_control(s, o->id, JOURNAL_REC_SAVE);
            journal_save save;
            REQUIRE(f && journal_save_decode(f, &save) == JOURNAL_CODEC_OK && save.token == o->key &&
                    save.phase == JOURNAL_SAVE_PREPARED);
        }
        const journal_frame *view = session_control(s, o->id, JOURNAL_REC_VIEW);
        REQUIRE(o->view < 0 ? !view : view && view->payload[4] == (uint8_t)o->view);
        check_ids(m, o, b);
    }
    const journal_frame *tabs = session_control(s, 0, JOURNAL_REC_TABS);
    REQUIRE(m->tabs_sequence ? tabs && tabs->sequence == m->tabs_sequence : !tabs);
    REQUIRE(s->result.status == (damaged ? JOURNAL_DAMAGED : lost ? JOURNAL_SOURCE : JOURNAL_OK));
    for (size_t i = 1; i < s->controls; i++) REQUIRE(s->control[i - 1].sequence < s->control[i].sequence);
}

/* The session goes on: a key in every readable buffer, open saves finished if
 * their file is there and cancelled otherwise. The next start agrees. */
static void model_go_on(model *m, session *s, work_pool *pool, piece_reserve *reserve)
{
    bool had[MODEL_OWNERS] = {false};
    for (unsigned i = 0; i < MODEL_OWNERS; i++) {
        model_owner *o = &m->owners[i];
        found_buffer *b = session_buffer(s, o->id);
        if (!b) {
            o->last = o->base = 0; /* discarded for good unless it speaks again */
            continue;
        }
        if (b->pending && o->save >= SAVE_INSTALLED && m->files[o->file].version == m->keys[o->key].version) {
            saving v = {.owner = o->id, .id = o->saved_as, .info = {.token = o->key, .new_key = o->key}};
            v.info.position.sequence = o->snapshot;
            REQUIRE(snprintf(v.path, sizeof v.path, "%s", m->files[o->file].path) < (int)sizeof v.path);
            saving_declared(&s->r, &v);
            o->last = saving_finished(&s->r, &v).position.sequence;
            o->save = SAVE_NONE;
        } else if (b->pending) {
            o->last = submit_cancelled(&s->r, o->id, o->key, 0, 0).position.sequence;
            o->save = SAVE_NONE;
        }
        had[i] = b->tree != NULL;
        if (!b->tree || o->text.n == MODEL_TEXT) continue;
        type_key(&s->r, o->id, o->text.n, '+');
        edit_text(&o->text, o->text.n, 0, (const uint8_t *)"+", 1);
    }
    session_close(s);
    for (unsigned i = 0; i < MODEL_FILES; i++) change_mode(m->files[i].path);
    session_start(s, pool, reserve, m->where.path, 0);
    REQUIRE(s->result.status == JOURNAL_OK || s->result.status == JOURNAL_SOURCE);
    for (unsigned i = 0; i < MODEL_OWNERS; i++) {
        const model_owner *o = &m->owners[i];
        found_buffer *b = session_buffer(s, o->id);
        if (b && b->tree) REQUIRE(tree_is(b->tree, o->text.at, o->text.n));
        REQUIRE(!had[i] || (b && b->tree));
        if (b) REQUIRE(!b->pending);
    }
    session_close(s);
}

/* The image as a crash leaves it, then two starts. how: 0 whole, 1 torn, 2
 * followed by bytes that are no record, 3 one flipped bit anywhere. */
static inline void model_run(model *m, work_pool *pool, piece_reserve *reserve, unsigned how)
{
    size_t n = m->size;
    session s;
    if (how == 1 || how == 2) {
        uint8_t p[12];
        size_t len = 0;
        journal_insert in = {0, (const uint8_t *)"tail", 4};
        REQUIRE(journal_insert_encode(p, sizeof p, &len, &in) == JOURNAL_CODEC_OK);
        len = model_record(m, m->image + n, m->cap - n, JOURNAL_REC_INSERT, 1, p, len);
        n += how == 1 ? 1 + pick(m, (uint32_t)len - 1) : len;
        if (how == 2) m->image[m->size + 40] ^= 4;
    }
    if (how == 3) {
        uint32_t at = pick(m, 256) << 16 | pick(m, 256) << 8 | pick(m, 256);
        m->image[at % n] ^= (uint8_t)(1u << pick(m, 8));
    }
    put_file(m->where.path, m->image, n);
    session_start(&s, pool, reserve, m->where.path, 0);
    if (how < 3) {
        model_check(m, &s, how == 2);
        model_go_on(m, &s, pool, reserve);
        return;
    }
    /* Only the damaged record is lost, and the evidence is all there. */
    REQUIRE(s.result.status == JOURNAL_DAMAGED && s.damages == 1 && s.image_size == n);
    session_close(&s); /* then the copy has its name */
    size_t size;
    uint8_t *kept = get_file(s.name, &size);
    REQUIRE(size == n && !memcmp(kept, m->image, n));
    free(kept);
    session_start(&s, pool, reserve, m->where.path, 0);
    REQUIRE(s.result.status == JOURNAL_OK || s.result.status == JOURNAL_SOURCE);
    session_close(&s);
}

#endif
