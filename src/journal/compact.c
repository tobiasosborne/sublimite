/* The worker's half of an ordinary rotation (rotate.h): the image as recovery
 * would read it now, written again without what no recovery needs. It asks the
 * reader and the rule of choice that a start uses, and reads its own result
 * back through them, so rotation has no opinion of its own on what an image
 * means (docs/decisions/v2-0fv.30.md). */
#include "journal/rotate.h"

#include <string.h>

typedef struct builder {
    candidate *c;
    journal_recovery *old;
    size_t fill;            /* of c->window, not yet in the file */
    uint64_t sequence;
    bool *declared, *kept;  /* by index in old->proofs, and so is */
    uint64_t *copied;       /* one buffer's newest command that copies from the file */
} builder;

/* The first failure stays. */
static void stop(builder *b, journal_err verdict, os_err err)
{
    if (b->c->verdict != JOURNAL_OK) return;
    b->c->verdict = verdict;
    b->c->err = err;
}

/* This buffer cannot be carried: its text depends on a file that does not show
 * itself as recorded, or on a save that is not over. */
static void block(builder *b, const lost_buffer *who, const proof *p)
{
    if (b->c->verdict != JOURNAL_OK) return;
    stop(b, JOURNAL_SOURCE, OS_OK);
    b->c->blocked = who->id;
    b->c->blocked_len = p ? p->path_len : 0;
    if (p) memcpy(b->c->blocked_path, p->path, p->path_len);
}

/* ---- records ---- */

static void flush(builder *b)
{
    os_err e = journal_candidate_put(b->c, b->c->window, b->fill);
    if (e != OS_OK) stop(b, JOURNAL_IO, e);
    b->fill = 0;
}

static void emit(builder *b, journal_record_type type, uint64_t owner, const uint8_t *payload, size_t n)
{
    if (b->c->verdict != JOURNAL_OK) return;
    if (CANDIDATE_WINDOW - b->fill < JOURNAL_HEADER_BYTES + n) flush(b);
    size_t len = 0;
    journal_codec_err err = journal_record_encode(
        b->c->window + b->fill, CANDIDATE_WINDOW - b->fill, &len, type, ++b->sequence, owner, payload, n,
        b->c->file_end + b->fill - JOURNAL_PREAMBLE_BYTES);
    ASSERT(err == JOURNAL_CODEC_OK); /* decoded payloads, or made by an encoder; the window was flushed */
    b->fill += len;
}

static void emit_again(builder *b, uint64_t offset)
{
    journal_frame f = journal_frame_at(b->old->image, offset);
    emit(b, f.type == JOURNAL_REC_CHECKPOINT_TARGET ? JOURNAL_REC_TARGET : f.type, f.buffer_id, f.payload, f.payload_len);
}

static void emit_generation(builder *b, const proof *p, uint32_t flags)
{
    uint8_t payload[72u + JOURNAL_PATH_MAX_BYTES];
    size_t n = 0;
    journal_generation g = {.key = p->key, .identity = p->identity, .prefix_len = (uint32_t)p->checked,
                            .prefix_crc32c = p->crc, .flags = flags, .location = p->path, .location_len = p->path_len};
    journal_codec_err err = journal_generation_encode(payload, sizeof payload, &n, &g);
    ASSERT(err == JOURNAL_CODEC_OK);
    emit(b, JOURNAL_REC_GENERATION, 0, payload, n);
}

/* Before the first record that needs p. The file proved itself just now, by its
 * strict identity or by its whole content, and only that brings new times into
 * the image. */
static void declare(builder *b, const proof *p)
{
    size_t at = (size_t)(p - b->old->proofs);
    if (b->declared[at]) return;
    emit_generation(b, p, 0); /* the policy follows the records it does not bind */
    b->declared[at] = true;
}

static void emit_base(builder *b, const lost_buffer *who, uint64_t key, uint64_t id)
{
    uint8_t payload[16];
    size_t n = 0;
    journal_codec_err err = journal_base_encode(payload, sizeof payload, &n,
                                                &(journal_base){.generation_key = key, .content_id = id});
    ASSERT(err == JOURNAL_CODEC_OK);
    emit(b, JOURNAL_REC_BASE, who->id, payload, n);
}

static void emit_descriptor(builder *b, const lost_buffer *who, const journal_checkpoint *c)
{
    uint8_t payload[36];
    size_t n = 0;
    journal_codec_err err = journal_checkpoint_encode(payload, sizeof payload, &n, c);
    ASSERT(err == JOURNAL_CODEC_OK);
    emit(b, JOURNAL_REC_CHECKPOINT_BEGIN, who->id, NULL, 0);
    emit(b, JOURNAL_REC_CHECKPOINT_BY_VALUE, who->id, payload, n);
}

/* ---- a buffer ---- */

static proof *proof_of(const builder *b, uint64_t frame) { return journal_recovery_proof(b->old, frame); }

/* What the buffer was last opened from or saved to; NULL: nothing. */
static proof *newest_file(const builder *b, const lost_buffer *who)
{
    bool saved = who->control[CONTROL_FINISHED] > who->control[CONTROL_BASE];
    return proof_of(b, who->control[saved ? CONTROL_FINISHED_SOURCE : CONTROL_BASE_SOURCE]);
}

static bool range(journal_record_type type)
{
    return type == JOURNAL_REC_RESTORE_BASE_RANGE || type == JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE;
}

static void emit_commands(builder *b, const lost_buffer *who, uint64_t covered)
{
    for (const journal_operation *op = journal_recovery_suffix(who, covered); op; op = op->next_owner_command) {
        for (const journal_frame_ref *m = op->frames; m; m = m->next)
            if (range(journal_frame_at(b->old->image, m->offset).type)) declare(b, proof_of(b, m->declaration));
        bool group = op->final != op->frames->offset;
        if (group) emit(b, JOURNAL_REC_COMMAND_BEGIN, who->id, NULL, 0);
        for (const journal_frame_ref *m = op->frames; m; m = m->next) emit_again(b, m->offset);
        if (group) emit_again(b, op->final);
    }
}

/* Its text alone. The saved association is not carried: it would need a BASE
 * of another text at the same boundary. Unknown costs a prompt. */
static void emit_checkpoint(builder *b, const lost_buffer *who, const journal_operation *commit)
{
    journal_frame f = journal_frame_at(b->old->image, commit->frames->offset);
    journal_checkpoint c;
    journal_codec_err err = journal_checkpoint_decode(&f, &c);
    ASSERT(err == JOURNAL_CODEC_OK); /* the plan calls it an origin */
    c.covered_sequence = c.saved_content_id = 0;
    c.flags = 0;
    emit_descriptor(b, who, &c);
    for (const journal_frame_ref *m = commit->frames->next; m; m = m->next)
        if (journal_frame_at(b->old->image, m->offset).type == JOURNAL_REC_CHECKPOINT_INSERT) emit_again(b, m->offset);
    emit_again(b, commit->final);
}

/* The BASE just written, by value: the file that proved it is read again. */
static void emit_file(builder *b, const lost_buffer *who, proof *p, uint64_t id)
{
    uint8_t payload[8 + JOURNAL_LITERAL_LIMIT];
    uint32_t crc = 0;
    emit_descriptor(b, who, &(journal_checkpoint){.covered_sequence = b->sequence, .content_id = id,
                                                  .saved_content_id = id, .text_len = p->identity.size,
                                                  .flags = JOURNAL_CHECKPOINT_HAS_SAVED});
    for (uint64_t at = 0; at < p->identity.size && b->c->verdict == JOURNAL_OK;) {
        uint64_t left = p->identity.size - at;
        size_t part = left < RECOVERY_WINDOW ? (size_t)left : RECOVERY_WINDOW;
        journal_recovery_fetch(b->old, p, at, part);
        if (p->state != PROOF_GOOD) break;
        crc = journal_crc32c_extend(crc, b->old->window, part);
        for (size_t done = 0; done < part;) {
            size_t n = part - done < JOURNAL_LITERAL_LIMIT ? part - done : JOURNAL_LITERAL_LIMIT, len = 0;
            journal_codec_err err = journal_insert_encode(payload, sizeof payload, &len,
                                                          &(journal_insert){at + done, b->old->window + done, n});
            ASSERT(err == JOURNAL_CODEC_OK);
            emit(b, JOURNAL_REC_CHECKPOINT_INSERT, who->id, payload, len);
            done += n;
        }
        at += part;
    }
    if (p->state != PROOF_GOOD || (p->attested && crc != p->content_crc)) stop(b, JOURNAL_SUPERSEDED, OS_OK); /* it changed meanwhile */
    emit(b, JOURNAL_REC_CHECKPOINT_COMMIT, who->id, NULL, 0);
}

/* ---- what a carried text rests on ----
 * The rule: a text needs no file after a rotation that it did not need before.
 * Every origin that serves now is a way to have the text, and it needs its own
 * file, if it has one, and each file that a command after it copies from. The
 * text needs a file if every way does. So the new image gets a way whose files
 * all the others need too. */
typedef struct way {
    const journal_origin *origin;   /* NULL: the empty text */
    const proof *file;              /* its own, NULL: none */
    uint64_t covered;
    bool by_value;                  /* the file's text is written out, so it is not needed */
} way;

static way way_of(const builder *b, const journal_origin *o)
{
    way a = {.origin = o, .covered = o ? o->covered : 0};
    if (o && o->test == JOURNAL_VERIFIED_BASE) a.file = proof_of(b, o->source->frames->declaration);
    if (o && o->test == JOURNAL_INSTALLED_WITNESS) a.file = proof_of(b, o->source->declaration);
    return a;
}

static bool needs(const builder *b, const way *a, size_t i)
{
    return (a->file == &b->old->proofs[i] && !a->by_value) || b->copied[i] > a->covered;
}

static bool needs_no_more(const builder *b, const way *a, const way *than)
{
    for (size_t i = 0; i < b->old->proof_count; i++)
        if (needs(b, a, i) && !needs(b, than, i)) return false;
    return true;
}

/* The newest command that copies from each file. */
static void note_copies(builder *b, const lost_buffer *who)
{
    for (size_t i = 0; i < b->old->proof_count; i++) b->copied[i] = 0;
    for (const journal_operation *op = journal_recovery_suffix(who, 0); op; op = op->next_owner_command)
        for (const journal_frame_ref *m = op->frames; m; m = m->next) {
            const proof *p = range(journal_frame_at(b->old->image, m->offset).type) ? proof_of(b, m->declaration) : NULL;
            if (p) b->copied[p - b->old->proofs] = op->final_sequence;
        }
}

/* Of the ways without a file of their own the one that covers most needs
 * least. False: none serves. */
static bool way_by_value(const builder *b, const lost_buffer *who, work_ctx *w, way *out)
{
    bool found = false;
    *out = way_of(b, NULL);
    for (const journal_origin *o = who->plan->origins; o; o = o->older) {
        way a = way_of(b, o);
        bool own = o->test == JOURNAL_VERIFIED_BASE || o->test == JOURNAL_INDEPENDENT_TEXT;
        if (!own || a.file || o->covered < who->base || (found && o->covered <= out->covered)) continue;
        *out = a;
        found = true;
    }
    proof *over;
    /* The empty text only if nothing says more: a rotated image's checkpoint
     * covers no command, either. */
    return (found || !who->base) && journal_recovery_serves(b->old, who, out->origin, w, &over);
}

/* In this order: the newest way, for it leaves least to carry and keeps the
 * saved mark; the same with its file written out, which must cost no more than
 * the image held of the text already, or than a small text; the best without a
 * file; another file's. A file that does not prove itself now may be away and
 * come back, so it counts as a way too, as long as one of the first three
 * satisfies it; one whose place the newest way's file has was replaced by a
 * save and is gone. If two ways need different files and neither may be written
 * out, the newest stays: the one exception.
 * Nothing covers more than a newest way without a file: a save that ends
 * revokes an older checkpoint (writer.c, restatement_stale). */
static way way_to_carry(builder *b, const lost_buffer *who, work_ctx *w)
{
    way first = way_of(b, who->origin), alone;
    if (!first.file) return first;
    note_copies(b, who);
    way whole = first;
    whole.by_value = true;
    bool held = way_by_value(b, who, w, &alone);
    bool small = first.file->identity.size <= JOURNAL_SELF_CONTAINED_LIMIT;
    const way pick[] = {first, whole, alone};
    enum { PICKS = sizeof pick / sizeof *pick };
    bool now[PICKS] = {!held || needs_no_more(b, &first, &alone),
                       held ? needs_no_more(b, &whole, &alone) : small, held}, ever[PICKS];
    memcpy(ever, now, sizeof ever);
    way other = first;
    for (const journal_origin *o = who->plan->origins; o; o = o->older) {
        proof *over;
        way a = way_of(b, o);
        if (!a.file || o->covered < who->base) continue;
        bool serves = journal_recovery_serves(b->old, who, o, w, &over);
        if (!serves && a.file->path_len == first.file->path_len &&
            memcmp(a.file->path, first.file->path, a.file->path_len) == 0) continue;
        for (size_t i = 0; i < PICKS; i++) {
            bool fits = needs_no_more(b, &pick[i], &a);
            ever[i] = ever[i] && fits;
            now[i] = now[i] && (fits || !serves);
        }
        if (serves && needs_no_more(b, &a, &other)) other = a;
    }
    for (size_t i = 0; i < PICKS; i++) if (ever[i]) return pick[i];
    for (size_t i = 0; i < PICKS; i++) if (now[i]) return pick[i];
    return other;
}

/* The file whose absence leaves the text unresolved: the newest one it was
 * opened from or saved to, or one that a command copies from. */
static const proof *missing_file(const builder *b, const lost_buffer *who)
{
    const proof *p = newest_file(b, who);
    if (p && p->state != PROOF_GOOD) return p;
    for (const journal_operation *op = journal_recovery_suffix(who, who->base); op; op = op->next_owner_command)
        for (const journal_frame_ref *m = op->frames; m; m = m->next)
            if ((p = proof_of(b, m->declaration)) != NULL && p->state == PROOF_BAD) return p;
    return NULL;
}

/* The place the buffer is bound to, unless its BASE says it. For the place a
 * save outranks every BASE, older or newer. */
static void emit_binding(builder *b, const lost_buffer *who, const proof *under)
{
    uint64_t target = who->control[CONTROL_TARGET], finished = who->control[CONTROL_FINISHED];
    if (target > finished) {
        emit_again(b, target);
        return;
    }
    const proof *p = proof_of(b, who->control[finished ? CONTROL_FINISHED_SOURCE : CONTROL_BASE_SOURCE]);
    if (!p || (under && under->key == p->key)) return;
    uint8_t payload[60u + JOURNAL_PATH_MAX_BYTES];
    size_t n = 0;
    journal_target t = {.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT, .expected = p->identity,
                        .path = p->path, .path_len = p->path_len};
    journal_codec_err err = journal_target_encode(payload, sizeof payload, &n, &t);
    ASSERT(err == JOURNAL_CODEC_OK);
    emit(b, JOURNAL_REC_TARGET, who->id, payload, n);
}

static void emit_buffer(builder *b, const lost_buffer *who, work_ctx *w)
{
    if (!who->plan) return; /* TABS names it, and that is all */
    if (who->prepared || who->verdict != JOURNAL_OK) {
        block(b, who, who->prepared ? who->prepared : missing_file(b, who));
        return;
    }
    const way chosen = way_to_carry(b, who, w);
    const journal_origin *o = chosen.origin;
    const proof *under = chosen.file;
    uint64_t id = 0;
    if (o && o->test == JOURNAL_VERIFIED_BASE) {
        journal_frame f = journal_frame_at(b->old->image, o->source->final);
        journal_base base;
        journal_codec_err err = journal_base_decode(&f, &base);
        ASSERT(err == JOURNAL_CODEC_OK);
        id = base.content_id;
        if (under) declare(b, under);
        emit_base(b, who, base.generation_key, id);
    } else if (o && o->test == JOURNAL_INSTALLED_WITNESS) {
        journal_frame f = journal_frame_at(b->old->image, o->source->final);
        journal_save s;
        journal_codec_err err = journal_save_decode(&f, &s);
        ASSERT(err == JOURNAL_CODEC_OK && s.phase == JOURNAL_SAVE_FINISHED); /* no PREPARED is open */
        id = s.finished.saved_content_id;
        declare(b, under);
        emit_base(b, who, under->key, id);
    } else if (o) {
        emit_checkpoint(b, who, o->source);
    }
    if (chosen.by_value) emit_file(b, who, &b->old->proofs[under - b->old->proofs], id);
    emit_commands(b, who, chosen.covered);
    emit_binding(b, who, under);
    if (who->control[CONTROL_VIEW]) emit_again(b, who->control[CONTROL_VIEW]);
}

/* ---- the image ---- */

/* A key some record used and no carried one needs is forgotten. One that no
 * record used yet waits for its BASE, and the origin of a live buffer is what
 * its next save displaces: these stay declared. */
static void keep_keys(builder *b)
{
    journal_recovery *old = b->old;
    for (size_t i = 0; i < old->proof_count; i++) b->kept[i] = true;
    for (const journal_operation *op = old->plan.operations; op; op = op->next) {
        journal_record_type type = journal_frame_at(old->image, op->final).type;
        proof *p = type == JOURNAL_REC_SAVE ? proof_of(b, op->declaration) : NULL;
        if (p) b->kept[p - old->proofs] = false;
        if (type == JOURNAL_REC_GENERATION) continue;
        for (const journal_frame_ref *m = op->frames; m; m = m->next)
            if ((p = proof_of(b, m->declaration)) != NULL) b->kept[p - old->proofs] = false;
    }
    for (size_t i = 0; i < old->delivered_count; i++) {
        const lost_buffer *who = old->delivered[i];
        const proof *p = newest_file(b, who);
        if (p) b->kept[p - old->proofs] = true;
    }
    for (size_t i = 0; i < old->proof_count; i++) {
        const proof *p = &old->proofs[i];
        if (p->kind != PROOF_DECLARED || p->source != SOURCE_ACTIVE) continue;
        if (b->declared[i] ? p->flags != 0 : b->kept[i]) emit_generation(b, p, p->flags);
    }
}

/* TABS counts a buffer it leaves out as closed unless a later record speaks for
 * it, so the ones it lists come before it and the others after. */
static void emit_session(builder *b, journal_tabs_entry *entries, uint32_t cap, work_ctx *w)
{
    journal_recovery *old = b->old;
    uint32_t count = 0, active = 0;
    if (old->tabs) {
        journal_frame f = journal_frame_at(old->image, old->tabs);
        journal_codec_err err = journal_tabs_decode(&f, entries, cap, &count, &active);
        ASSERT(err == JOURNAL_CODEC_OK);
        journal_order(entries, count, sizeof *entries);
    }
    for (unsigned after = 0; after < 2; after++) {
        for (size_t i = 0; i < old->delivered_count; i++) {
            const lost_buffer *who = old->delivered[i];
            bool listed = journal_find(entries, count, sizeof *entries, who->id) != NULL;
            if (listed != (after != 0)) emit_buffer(b, who, w);
        }
        if (!after && old->tabs) emit_again(b, old->tabs);
    }
    keep_keys(b);
}

static journal_recovery *plan_of(candidate *c, const os_file *image, uint64_t size, work_ctx *w)
{
    base_arena memory = {0};
    size_t align = _Alignof(max_align_t);
    if (base_arena_init(&memory, sizeof(journal_recovery) + RECOVERY_WINDOW + 2 * align)) {
        c->verdict = JOURNAL_NOMEM;
        return NULL;
    }
    journal_recovery *r = base_arena_alloc(&memory, sizeof *r, align);
    r->window = base_arena_alloc(&memory, RECOVERY_WINDOW, align);
    r->memory = memory;
    r->dir = r->home = (os_dir)OS_DIR_INIT;
    r->named = (os_file)OS_FILE_INIT;
    r->file = *image; /* borrowed */
    journal_recovery_read(r, size);
    r->file = (os_file)OS_FILE_INIT;
    if (r->status == JOURNAL_OK && r->verdict != IMAGE_SOUND) { /* it does not read back as it was written */
        r->status = JOURNAL_IO;
        r->native_error = OS_E_IO;
    }
    if (r->status == JOURNAL_OK) r->status = journal_recovery_index(r);
    for (size_t i = 0; r->status == JOURNAL_OK && i < r->delivered_count; i++)
        journal_recovery_choose(r, r->delivered[i], w);
    if (r->status == JOURNAL_OK) return r;
    c->verdict = r->status;
    c->err = r->native_error;
    journal_recovery_free(r);
    return NULL;
}

/* What a start on the candidate finds is what a start on the old image finds.
 * If not, a file changed in between. */
static bool same_session(const journal_recovery *old, const journal_recovery *fresh)
{
    for (size_t i = 0; i < old->delivered_count; i++) {
        const lost_buffer *a = old->delivered[i];
        const lost_buffer *b = journal_find(fresh->buffers, fresh->buffer_count, sizeof *b, a->id);
        if (b ? a->verdict != b->verdict : a->verdict != JOURNAL_OK || a->boundary.sequence) return false;
    }
    return true;
}

void journal_candidate_compact(candidate *c, work_ctx *w)
{
    c->verdict = JOURNAL_OK;
    c->file = (os_file)OS_FILE_INIT;
    journal_recovery *old = plan_of(c, &c->from, c->end.file_end, w);
    if (!old) return;
    base_arena tables = {0};
    size_t entries = old->tabs ? (journal_frame_at(old->image, old->tabs).payload_len - 8) / JOURNAL_TABS_ENTRY_BYTES : 0;
    size_t align = _Alignof(max_align_t);
    if (base_arena_init(&tables, old->proof_count * (2 * sizeof(bool) + sizeof(uint64_t)) + entries * sizeof(journal_tabs_entry) +
                                      4 * align)) {
        c->verdict = JOURNAL_NOMEM;
        journal_recovery_free(old);
        return;
    }
    builder b = {.c = c, .old = old};
    b.declared = base_arena_alloc(&tables, old->proof_count * sizeof(bool), align); /* fresh, so zero */
    b.kept = base_arena_alloc(&tables, old->proof_count * sizeof(bool), align);
    b.copied = base_arena_alloc(&tables, old->proof_count * sizeof(uint64_t), align);
    os_err e = journal_candidate_create(c);
    if (e != OS_OK) stop(&b, JOURNAL_IO, e);
    journal_preamble_encode(c->window, c->generation_high_water, c->buffer_high_water);
    b.fill = JOURNAL_PREAMBLE_BYTES;
    emit_session(&b, base_arena_alloc(&tables, entries * sizeof(journal_tabs_entry), align), (uint32_t)entries, w);
    flush(&b);
    if (c->verdict == JOURNAL_OK) {
        c->fresh = plan_of(c, &c->file, c->file_end, w);
        c->last_sequence = b.sequence;
    }
    if (c->verdict == JOURNAL_OK && (!same_session(old, c->fresh) || work_should_stop(w)))
        c->verdict = JOURNAL_SUPERSEDED;
    if (c->verdict == JOURNAL_OK && (e = journal_candidate_finish(c)) != OS_OK) stop(&b, JOURNAL_IO, e);
    if (c->verdict != JOURNAL_OK) journal_candidate_discard(c);
    base_arena_free(&tables);
    journal_recovery_free(old);
}
