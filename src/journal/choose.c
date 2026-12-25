/* What a plan means for each buffer: its newest usable text, its metadata and
 * its content ids. Worker only.
 *
 * The rule of choice. A buffer's text is an origin and every command after it.
 * Origins are tried newest first; one serves if it covers the newest BASE, if
 * the file it stands on proves to be the recorded one, and if a dry run of the
 * commands after it succeeds, with every range they name on a proven file. If
 * none serves the text is unresolved: nothing is ever applied to a file that
 * did not prove itself. */
#include "journal/recover.h"

#include <string.h>

/* ---- order ---- */

static uint64_t key_of(const void *item)
{
    uint64_t key;
    memcpy(&key, item, sizeof key);
    return key;
}

static void sift(uint8_t *a, size_t at, size_t count, size_t stride)
{
    for (size_t child; (child = 2 * at + 1) < count; at = child) {
        if (child + 1 < count && key_of(a + child * stride) < key_of(a + (child + 1) * stride)) child++;
        if (key_of(a + at * stride) >= key_of(a + child * stride)) return;
        for (size_t i = 0; i < stride; i++) {
            uint8_t t = a[at * stride + i];
            a[at * stride + i] = a[child * stride + i];
            a[child * stride + i] = t;
        }
    }
}

void journal_order(void *items, size_t count, size_t stride)
{
    uint8_t *a = items;
    for (size_t i = count / 2; i-- > 0;) sift(a, i, count, stride);
    for (size_t left = count; left > 1;) {
        left--;
        for (size_t i = 0; i < stride; i++) {
            uint8_t t = a[i];
            a[i] = a[left * stride + i];
            a[left * stride + i] = t;
        }
        sift(a, 0, left, stride);
    }
}

void *journal_find(const void *items, size_t count, size_t stride, uint64_t key)
{
    const uint8_t *a = items;
    size_t low = 0;
    while (count) {
        size_t half = count / 2;
        uint64_t k = key_of(a + (low + half) * stride);
        if (k == key) return (void *)(uintptr_t)(a + (low + half) * stride);
        if (k < key) {
            low += half + 1;
            count -= half + 1;
        } else {
            count = half;
        }
    }
    return NULL;
}

/* ---- proof ---- */

static bool same_times(const journal_wire_identity *w, const os_stat *st)
{
    return w->mtime_ns == st->mtime_ns && w->ctime_ns == st->ctime_ns;
}

static bool same_inode(const journal_wire_identity *w, const os_stat *st)
{
    return w->volume == st->id.volume && w->index_low == st->id.index[0] &&
           w->index_high == st->id.index[1] && w->size == st->size;
}

static bool same_stat(const os_stat *a, const os_stat *b)
{
    return os_identity_equal(&a->id, &b->id) && a->size == b->size && a->mtime_ns == b->mtime_ns &&
           a->ctime_ns == b->ctime_ns;
}

/* The descriptor and the name both still show st. */
static bool unmoved(const proof *p, os_file *f, const os_stat *st)
{
    char path[OS_PATH_MAX];
    ASSERT(p->path_len < sizeof path); /* the wire's path bound */
    memcpy(path, p->path, p->path_len);
    path[p->path_len] = 0;
    os_stat held, named;
    return os_file_stat(f, &held) == OS_OK && same_stat(&held, st) &&
           os_stat_path(path, OS_STAT_NOFOLLOW, &named) == OS_OK && same_stat(&named, st);
}

static void note(journal_recovery *r, const proof *p, uint64_t done, work_ctx *w)
{
    if (!r->j) return; /* a rotation's: nobody waits for it */
    checking_note n = {.r = r, .now = {.path = p->path, .path_len = p->path_len, .done = done,
                                       .size = p->identity.size}};
    work_msg m = {.kind = RECOVERY_CHECKING, .generation = w->generation};
    memcpy(m.data, &n, sizeof n);
    (void)work_publish(w, &m);
}

/* Whether the first n bytes of f have this CRC. told: the file the UI hears
 * about meanwhile, or NULL. */
static bool content_is(journal_recovery *r, os_file *f, uint64_t n, uint32_t want, const proof *told, work_ctx *w)
{
    uint32_t crc = 0;
    for (uint64_t at = 0, next = 0; at < n;) {
        size_t got = 0;
        if (told && at >= next) {
            note(r, told, at, w);
            next += RECOVERY_NOTE_BYTES;
        }
        size_t part = n - at < RECOVERY_WINDOW ? (size_t)(n - at) : RECOVERY_WINDOW;
        if (work_should_stop(w) || os_file_pread(f, r->window, part, at, &got) != OS_OK || !got) return false;
        crc = journal_crc32c_extend(crc, r->window, got);
        at += got;
    }
    return crc == want;
}

/* Of the recorded identity ctime alone has moved: a mode, an owner or a link
 * count changed, or somebody wrote and gave the mtime back. Only the whole
 * content can tell which, and only if the image knows it. */
static bool content_attested(journal_recovery *r, const proof *p, os_file *f, const os_stat *st, work_ctx *w)
{
    return p->attested && unmoved(p, f, st) && content_is(r, f, st->size, p->content_crc, p, w) && unmoved(p, f, st);
}

/* The bytes are read between two observations of the same descriptor, so what
 * was hashed is what the identity names. */
static bool prove(journal_recovery *r, proof *p, work_ctx *w)
{
    if (p->state != PROOF_UNTRIED) return p->state == PROOF_GOOD;
    p->state = PROOF_BAD;
    os_file f = OS_FILE_INIT;
    os_stat st, after;
    if (journal_recovery_open(p->path, p->path_len, &f, &st) != OS_OK) return false;
    bool good = same_inode(&p->identity, &st);
    if (good && p->kind == PROOF_DECLARED && !same_times(&p->identity, &st))
        good = p->identity.mtime_ns == st.mtime_ns && content_attested(r, p, &f, &st, w);
    else
        good = good && content_is(r, &f, p->checked, p->crc, NULL, w) && os_file_stat(&f, &after) == OS_OK &&
               same_stat(&after, &st);
    os_file_close(&f);
    if (!good) return false;
    p->identity.mtime_ns = st.mtime_ns;
    p->identity.ctime_ns = st.ctime_ns;
    p->state = PROOF_GOOD;
    return true;
}

void journal_recovery_fetch(journal_recovery *r, proof *p, uint64_t offset, size_t n)
{
    os_file f = OS_FILE_INIT;
    os_stat st;
    if (journal_recovery_open(p->path, p->path_len, &f, &st) == OS_OK) {
        size_t at = 0;
        for (size_t got = 1; at < n && got; at += got)
            if (os_file_pread(&f, r->window + at, n - at, offset + at, &got) != OS_OK) got = 0;
        bool good = at == n && os_file_stat(&f, &st) == OS_OK && same_inode(&p->identity, &st) &&
                    same_times(&p->identity, &st);
        os_file_close(&f);
        if (good) return;
    }
    p->state = PROOF_BAD;
}

/* ---- the choice ---- */

proof *journal_recovery_proof(const journal_recovery *r, uint64_t frame)
{
    return frame ? journal_find(r->proofs, r->proof_count, sizeof(proof), frame) : NULL;
}

const journal_operation *journal_recovery_suffix(const lost_buffer *b, uint64_t covered)
{
    const journal_operation *op = b->plan ? b->plan->commands : NULL;
    while (op && op->final_sequence <= covered) op = op->next_owner_command;
    return op;
}

/* Runs the commands after covered on the length alone. *ranged: one of them
 * copies from the generation that is the buffer's own origin. */
static bool suffix_applies(journal_recovery *r, const lost_buffer *b, uint64_t covered, uint64_t length,
                           work_ctx *w, proof **ranged)
{
    for (const journal_operation *op = journal_recovery_suffix(b, covered); op; op = op->next_owner_command) {
        if (op->use != JOURNAL_ELIGIBLE) return false; /* only an origin that covers it can serve */
        for (const journal_frame_ref *m = op->frames; m; m = m->next) {
            journal_frame f = journal_frame_at(r->image, m->offset);
            journal_insert in;
            journal_delete del;
            journal_restore res;
            uint64_t at, added;
            if (journal_insert_decode(&f, &in) == JOURNAL_CODEC_OK) {
                at = in.destination;
                added = in.len;
            } else if (journal_delete_decode(&f, &del) == JOURNAL_CODEC_OK) {
                if (del.destination > length || del.len > length - del.destination) return false;
                length -= del.len;
                continue;
            } else if (journal_restore_decode(&f, &res) == JOURNAL_CODEC_OK) {
                proof *p = journal_recovery_proof(r, m->declaration);
                if (!p || !prove(r, p, w)) return false;
                if (res.generation_key == b->origin_key) *ranged = p;
                at = res.destination;
                added = res.len;
            } else {
                return false;
            }
            if (at > length || added > PIECE_MAX_LENGTH - length) return false;
            length += added;
        }
    }
    return true;
}

bool journal_recovery_serves(journal_recovery *r, const lost_buffer *b, const journal_origin *o, work_ctx *w,
                             proof **over)
{
    uint64_t length = 0;
    proof *under = NULL, *ranged = NULL;
    if (!o) {
        *over = NULL;
        return !b->base && suffix_applies(r, b, 0, 0, w, over);
    }
    if (o->covered < b->base) return false;
    switch (o->test) {
    case JOURNAL_EXPECTED_BINDING: return false; /* the older origins speak for it */
    case JOURNAL_VERIFIED_BASE: {
        journal_frame f = journal_frame_at(r->image, o->source->final);
        journal_base base;
        if (o->source->use != JOURNAL_ELIGIBLE || journal_base_decode(&f, &base) != JOURNAL_CODEC_OK) return false;
        if (!base.generation_key) break;
        under = journal_recovery_proof(r, o->source->frames->declaration);
        if (!under) return false;
        break;
    }
    case JOURNAL_INSTALLED_WITNESS:
        under = journal_recovery_proof(r, o->source->declaration ? o->source->declaration : o->source->final);
        if (!under) return false;
        break;
    case JOURNAL_INDEPENDENT_TEXT: {
        journal_frame f = journal_frame_at(r->image, o->source->frames->offset);
        journal_checkpoint c;
        if (journal_checkpoint_decode(&f, &c) != JOURNAL_CODEC_OK) return false;
        length = c.text_len;
        break;
    }
    }
    if (under) {
        if (!prove(r, under, w)) return false;
        length = under->identity.size;
    }
    if (length > PIECE_MAX_LENGTH || !suffix_applies(r, b, o->covered, length, w, &ranged)) return false;
    /* Checkpoint text stands alone, but ranges of the buffer's own file stay
     * references if the tree is opened over that file. */
    *over = under ? under : ranged;
    return true;
}

void journal_recovery_choose(journal_recovery *r, lost_buffer *b, work_ctx *w)
{
    b->verdict = JOURNAL_OK;
    b->origin = NULL;
    b->source = NULL;
    if (b->saved) (void)prove(r, b->saved, w);
    if (!b->plan) return;
    const journal_origin *o = b->plan->origins;
    while (o && !journal_recovery_serves(r, b, o, w, &b->source)) o = o->older;
    b->origin = o;
    if (!o && !journal_recovery_serves(r, b, NULL, w, &b->source)) {
        b->source = NULL;
        b->verdict = JOURNAL_SOURCE;
    }
}

/* ---- the index ---- */

static void id_seen(journal_recovery *r, uint64_t id)
{
    if (id > r->highest_id) r->highest_id = id;
}

/* The text at covered carried this id. */
static void id_recorded(journal_recovery *r, lost_buffer *b, uint64_t covered, uint64_t id)
{
    id_seen(r, id);
    if (covered < b->id_at) return;
    b->id_at = covered;
    b->id_there = id;
}

/* A decision that restates the saved id keeps it only if it is the id already
 * known to belong to a file. Unknown is the safe answer: it costs a prompt. */
static void saved_restated(lost_buffer *b, bool known, uint64_t id)
{
    if (!known || id != b->saved_id) b->saved = NULL;
}

static void text_moved(lost_buffer *b, const journal_operation *op, const journal_frame *final)
{
    b->boundary = (journal_position){.sequence = op->final_sequence, .file_end = op->final + final->total_len};
}

static proof *proof_new(journal_recovery *r, uint64_t frame, const journal_generation *g)
{
    proof *p = &r->proofs[r->proof_count++];
    *p = (proof){.frame = frame, .key = g->key, .path = g->location, .path_len = g->location_len,
                 .identity = g->identity, .checked = g->prefix_len, .crc = g->prefix_crc32c, .flags = g->flags,
                 .attested = g->prefix_len == g->identity.size, .content_crc = g->prefix_crc32c,
                 .source = SOURCE_ACTIVE};
    return p;
}

static void index_declaration(journal_recovery *r, const journal_operation *op, const journal_frame *f)
{
    journal_generation g;
    if (op->use == JOURNAL_UNRESOLVED || journal_generation_decode(f, &g) != JOURNAL_CODEC_OK) return;
    proof *known = journal_recovery_proof(r, op->declaration);
    if (known) known->flags = g.flags; /* the reader let no active one lose any */
    else if (op->use == JOURNAL_STAGED) proof_new(r, op->final, &g)->source = SOURCE_STAGED;
    else (void)proof_new(r, op->final, &g);
}

static void index_prepared(journal_recovery *r, lost_buffer *b, const journal_operation *op,
                           const struct journal_save_prepared *s)
{
    if (op->use != JOURNAL_ELIGIBLE) return;
    id_recorded(r, b, s->snapshot_sequence, s->saved_content_id);
    if (op->terminal) return;
    journal_generation g = {.key = s->new_key, .location = s->path, .location_len = s->path_len,
                            .prefix_crc32c = s->witness.content_crc32c};
    g.identity = (journal_wire_identity){.volume = s->witness.volume, .index_low = s->witness.index_low,
                                         .index_high = s->witness.index_high, .size = s->witness.size};
    b->prepared = proof_new(r, op->final, &g);
    b->prepared->kind = PROOF_WITNESS;
    b->prepared->checked = s->witness.size;
    b->control[CONTROL_PREPARED] = op->final;
}

/* What the save that installed a file had put into it. */
static uint32_t written_content(const journal_recovery *r, const journal_operation *prepared)
{
    journal_frame f = journal_frame_at(r->image, prepared->final);
    journal_save s;
    journal_codec_err err = journal_save_decode(&f, &s);
    ASSERT(err == JOURNAL_CODEC_OK && s.phase == JOURNAL_SAVE_PREPARED); /* the reader matched the two */
    return s.prepared.witness.content_crc32c;
}

/* A terminal ends only its own PREPARED, and the plan has told that one. */
static void index_save(journal_recovery *r, lost_buffer *b, const journal_operation *op, const journal_frame *f)
{
    journal_save s;
    if (journal_save_decode(f, &s) != JOURNAL_CODEC_OK) return;
    if (s.token > r->highest_token) r->highest_token = s.token;
    switch (s.phase) {
    case JOURNAL_SAVE_PREPARED: index_prepared(r, b, op, &s.prepared); return;
    case JOURNAL_SAVE_FINISHED: {
        proof *installed = journal_recovery_proof(r, op->declaration);
        if (op->use != JOURNAL_ELIGIBLE || !installed) return;
        installed->source = SOURCE_ACTIVE;
        installed->attested = true;
        installed->content_crc = written_content(r, op->prepared);
        id_recorded(r, b, s.finished.snapshot_sequence, s.finished.saved_content_id);
        b->saved_id = s.finished.saved_content_id;
        b->saved = installed;
        b->origin_key = s.finished.installed_key;
        b->control[CONTROL_FINISHED] = op->final;
        b->control[CONTROL_FINISHED_SOURCE] = op->declaration;
        b->control[CONTROL_CANCELLED] = 0;
        return;
    }
    case JOURNAL_SAVE_CANCELLED:
        if (op->use != JOURNAL_ELIGIBLE) return;
        if (s.cancelled.flags & JOURNAL_SAVE_CANCEL_HAS_SAVED) id_seen(r, s.cancelled.saved_content_id);
        saved_restated(b, s.cancelled.flags & JOURNAL_SAVE_CANCEL_HAS_SAVED, s.cancelled.saved_content_id);
        b->control[CONTROL_CANCELLED] = op->final;
        return;
    }
}

static void index_checkpoint(journal_recovery *r, lost_buffer *b, const journal_operation *op)
{
    journal_frame f = journal_frame_at(r->image, op->frames->offset);
    journal_checkpoint c;
    if (op->use != JOURNAL_ELIGIBLE || journal_checkpoint_decode(&f, &c) != JOURNAL_CODEC_OK) return;
    id_recorded(r, b, c.covered_sequence, c.content_id);
    if (c.flags & JOURNAL_CHECKPOINT_HAS_SAVED) id_seen(r, c.saved_content_id);
    if (op->saved) saved_restated(b, c.flags & JOURNAL_CHECKPOINT_HAS_SAVED, c.saved_content_id);
    if (op->binding) b->control[CONTROL_TARGET] = op->binding;
}

static void index_base(journal_recovery *r, lost_buffer *b, const journal_operation *op, const journal_frame *f)
{
    journal_base base;
    if (journal_base_decode(f, &base) != JOURNAL_CODEC_OK) return;
    text_moved(b, op, f);
    b->base = op->final_sequence;
    b->origin_key = base.generation_key;
    id_recorded(r, b, op->final_sequence, base.content_id);
    b->saved_id = base.content_id;
    b->saved = journal_recovery_proof(r, op->frames->declaration);
    b->control[CONTROL_BASE] = op->final;
    b->control[CONTROL_BASE_SOURCE] = op->frames->declaration;
}

static void index_operation(journal_recovery *r, const journal_operation *op)
{
    journal_frame f = journal_frame_at(r->image, op->final);
    lost_buffer *b = op->owner ? journal_find(r->buffers, r->buffer_count, sizeof *b, op->owner) : NULL;
    if (b) b->last_record = op->final_sequence;
    switch (f.type) {
    case JOURNAL_REC_GENERATION: index_declaration(r, op, &f); return;
    case JOURNAL_REC_BASE: index_base(r, b, op, &f); return;
    case JOURNAL_REC_TARGET: b->control[CONTROL_TARGET] = op->final; return;
    case JOURNAL_REC_VIEW: b->control[CONTROL_VIEW] = op->final; return;
    case JOURNAL_REC_SAVE: index_save(r, b, op, &f); return;
    case JOURNAL_REC_CHECKPOINT_COMMIT: index_checkpoint(r, b, op); return;
    case JOURNAL_REC_INSERT:
    case JOURNAL_REC_DELETE:
    case JOURNAL_REC_RESTORE_BASE_RANGE:
    case JOURNAL_REC_COMMAND_COMMIT:
        text_moved(b, op, &f);
        return;
    case JOURNAL_REC_TABS: /* read before the buffers */
    case JOURNAL_REC_PAD:
    case JOURNAL_REC_COMMAND_BEGIN:
    case JOURNAL_REC_COMMAND_INSERT:
    case JOURNAL_REC_COMMAND_DELETE:
    case JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE:
    case JOURNAL_REC_CHECKPOINT_BEGIN:
    case JOURNAL_REC_CHECKPOINT_BY_VALUE:
    case JOURNAL_REC_CHECKPOINT_INSERT:
    case JOURNAL_REC_CHECKPOINT_TARGET: return; /* no operation ends in these */
    }
}

/* Whether the entries name no buffer twice; leaves them in id order. */
static bool tabs_read(const journal_recovery *r, size_t frame, journal_tabs_entry *entries, uint32_t cap,
                      uint32_t *count)
{
    journal_frame f = journal_frame_at(r->image, frame);
    uint32_t active;
    if (journal_tabs_decode(&f, entries, cap, count, &active) != JOURNAL_CODEC_OK) return false;
    journal_order(entries, *count, sizeof *entries);
    for (uint32_t i = 1; i < *count; i++)
        if (entries[i].buffer_id == entries[i - 1].buffer_id) return false;
    return true;
}

/* A saved association holds for the place the buffer is bound to. */
static bool saved_is_bound(const journal_recovery *r, const lost_buffer *b)
{
    if (!b->control[CONTROL_TARGET] || b->control[CONTROL_TARGET] < b->control[CONTROL_FINISHED]) return true;
    journal_frame f = journal_frame_at(r->image, b->control[CONTROL_TARGET]);
    journal_target t;
    return journal_target_decode(&f, &t) == JOURNAL_CODEC_OK && t.binding == JOURNAL_TARGET_BOUND &&
           t.path_len == b->saved->path_len && !memcmp(t.path, b->saved->path, t.path_len);
}

typedef struct keyed { uint64_t key; proof *p; } keyed;

/* The writer's source table: every active declaration, and the bare key of
 * every open save, by key. Whoever ends that save observes the installed file
 * itself and declares it, whether or not an earlier session had: its times may
 * have moved since. What was not proven in this recovery is restored by
 * value from now on (journal.h, capture). */
/* Whether a record says the buffer's text. A save alone does not: what it
 * wrote was the empty text then. */
static bool says_text(const lost_buffer *b)
{
    for (const journal_origin *o = b->plan ? b->plan->origins : NULL; o; o = o->older)
        if (o->test == JOURNAL_INDEPENDENT_TEXT) return true;
    return b->boundary.sequence != 0;
}

static void known_sources(journal_recovery *r, keyed *order, source *out)
{
    for (size_t i = 0; i < r->proof_count; i++) order[i] = (keyed){r->proofs[i].key, &r->proofs[i]};
    journal_order(order, r->proof_count, sizeof *order);
    size_t n = 0;
    for (size_t i = 0, next; i < r->proof_count; i = next) {
        const proof *declared = NULL;
        bool open = false;
        for (next = i; next < r->proof_count && order[next].key == order[i].key; next++) {
            const proof *p = order[next].p;
            if (p->source == SOURCE_CLAIMED) open = true;
            else if (p->kind == PROOF_DECLARED && p->source == SOURCE_ACTIVE) declared = p;
        }
        if (open) {
            out[n] = (source){.decl = {.key = order[i].key}, .state = SOURCE_CLAIMED};
        } else if (!declared) { /* abandoned */
            continue;
        } else {
            uint32_t prefix = (uint32_t)declared->checked;
            out[n] = (source){.decl = {.key = declared->key, .identity = declared->identity, .prefix_len = prefix,
                                       .prefix_crc32c = declared->crc, .flags = declared->flags,
                                       .location = declared->path, .location_len = declared->path_len},
                              .state = SOURCE_ACTIVE};
        }
        n++;
    }
    r->known.sources = out;
    r->known.source_count = n;
}

journal_err journal_recovery_index(journal_recovery *r)
{
    /* Sizes first: the counts of the certified plan. */
    size_t owners = 0, proofs = 0, tabs = 0;
    uint32_t widest = 0;
    for (const journal_owner_plan *o = r->plan.owners; o; o = o->next) owners++;
    for (const journal_operation *op = r->plan.operations; op; op = op->next) {
        journal_frame f = journal_frame_at(r->image, op->final);
        proofs += f.type == JOURNAL_REC_GENERATION || f.type == JOURNAL_REC_SAVE;
        if (f.type != JOURNAL_REC_TABS) continue;
        uint32_t count = (uint32_t)((f.payload_len - 8) / JOURNAL_TABS_ENTRY_BYTES);
        if (count > widest) widest = count;
        tabs++;
    }
    size_t buffers = owners + widest, controls = buffers * CONTROL_KINDS + 1;
    size_t align = _Alignof(max_align_t);
    /* (P) Every term is at most a few words per 12 bytes of image. */
    size_t bytes = buffers * (sizeof(lost_buffer) + sizeof(lost_buffer *) + sizeof(journal_known_owner) +
                              sizeof(journal_known_save)) +
                   proofs * (sizeof(proof) + sizeof(keyed) + sizeof(source)) + controls * sizeof(uint64_t) +
                   tabs * sizeof(size_t) + widest * sizeof(journal_tabs_entry) + 10 * align;
    if (base_arena_init(&r->index_memory, bytes)) return JOURNAL_NOMEM;
    base_arena *a = &r->index_memory;
    r->buffers = base_arena_alloc(a, buffers * sizeof(lost_buffer), align);
    r->delivered = base_arena_alloc(a, buffers * sizeof(lost_buffer *), align);
    r->proofs = base_arena_alloc(a, proofs * sizeof(proof), align);
    r->controls = base_arena_alloc(a, controls * sizeof(uint64_t), align);
    journal_known_owner *known_owners = base_arena_alloc(a, buffers * sizeof *known_owners, align);
    r->known.saves = base_arena_alloc(a, buffers * sizeof(journal_known_save), align);
    keyed *order = base_arena_alloc(a, proofs * sizeof *order, align);
    source *sources = base_arena_alloc(a, proofs * sizeof *sources, align);
    size_t *tab_frames = base_arena_alloc(a, tabs * sizeof *tab_frames, align);
    journal_tabs_entry *entries = base_arena_alloc(a, widest * sizeof *entries, align);
    ASSERT(entries != NULL);

    /* The effective TABS: the newest that names no buffer twice. */
    tabs = 0;
    for (const journal_operation *op = r->plan.operations; op; op = op->next)
        if (journal_frame_at(r->image, op->final).type == JOURNAL_REC_TABS) tab_frames[tabs++] = op->final;
    uint32_t count = 0;
    while (tabs && !tabs_read(r, tab_frames[tabs - 1], entries, widest, &count)) tabs--;
    size_t effective = tabs ? tab_frames[tabs - 1] : 0;
    if (!effective) count = 0;
    r->tabs = effective;

    for (const journal_owner_plan *o = r->plan.owners; o; o = o->next)
        r->buffers[r->buffer_count++] = (lost_buffer){.id = o->owner, .plan = o};
    journal_order(r->buffers, r->buffer_count, sizeof(lost_buffer));
    size_t planned = r->buffer_count;
    for (uint32_t i = 0; i < count; i++)
        if (!journal_find(r->buffers, planned, sizeof(lost_buffer), entries[i].buffer_id))
            r->buffers[r->buffer_count++] = (lost_buffer){.id = entries[i].buffer_id};
    journal_order(r->buffers, r->buffer_count, sizeof(lost_buffer));

    for (const journal_operation *op = r->plan.operations; op; op = op->next) index_operation(r, op);

    for (size_t i = 0; i < r->buffer_count; i++)
        if (r->buffers[i].prepared) r->buffers[i].prepared->source = SOURCE_CLAIMED;
    known_sources(r, order, sources);

    uint64_t tabs_sequence = effective ? journal_frame_at(r->image, effective).sequence : 0;
    if (effective) r->controls[r->control_count++] = effective;
    for (size_t i = 0; i < r->buffer_count; i++) {
        lost_buffer *b = &r->buffers[i];
        known_owners[i] = (journal_known_owner){.id = b->id, .origin_key = b->origin_key, .boundary = b->boundary,
                                                .text = says_text(b)};
        if (b->saved && !saved_is_bound(r, b)) b->saved = NULL;
        /* Left out by the last TABS and silent since: the user closed it. */
        if (effective && !b->prepared && b->last_record < tabs_sequence &&
            !journal_find(entries, count, sizeof *entries, b->id)) continue;
        r->delivered[r->delivered_count++] = b;
        for (size_t k = 0; k < CONTROL_KINDS; k++)
            if (b->control[k]) r->controls[r->control_count++] = b->control[k];
    }
    r->known.owners = known_owners;
    r->known.owner_count = r->buffer_count;
    journal_order(r->controls, r->control_count, sizeof(uint64_t));
    size_t kept = 0;
    for (size_t i = 0; i < r->control_count; i++) /* buffers share declarations */
        if (!kept || r->controls[kept - 1] != r->controls[i]) r->controls[kept++] = r->controls[i];
    r->control_count = kept;
    return JOURNAL_OK;
}
