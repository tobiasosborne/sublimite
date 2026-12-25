#ifndef TESTS_EDIT_JOURNAL_H
#define TESTS_EDIT_JOURNAL_H

#include <string.h>

#include "journal/journal.h"
#include "os/os.h"

/* The flat double answers the calls edit makes under their real names. Its
 * SUPPORT_TEST_HOOKS object carries the names below instead, so that
 * edit_double_test can link it beside the writer it stands for. */
__typeof__(journal_range_allowed) ej_range_allowed;
__typeof__(journal_command_begin) ej_command_begin;
__typeof__(journal_command_payload) ej_command_payload;
__typeof__(journal_command_member) ej_command_member;
__typeof__(journal_command_abort) ej_command_abort;
__typeof__(journal_command_final) ej_command_final;
__typeof__(journal_request_result) ej_request_result;
__typeof__(journal_request_release) ej_request_release;
__typeof__(journal_state) ej_state;
__typeof__(journal_reconcile) ej_reconcile;

/* The six separable begin claims from the runtime contract. */
typedef enum edit_journal_claim {
    EJ_COMMAND, EJ_BYTES, EJ_SEQUENCES, EJ_WINDOW, EJ_REQUEST, EJ_IMAGE_PIN,
    EJ_CLAIMS
} edit_journal_claim;

typedef struct edit_journal_info {
    size_t frames, bytes, largest, committed, open, requests, reserved_bytes;
    size_t inserts, deletes, ranges, aborts, finals;
} edit_journal_info;

journal *ej_create(size_t bytes, size_t frames);
void ej_destroy(journal *j);
void ej_original(journal *j, uint64_t key, const uint8_t *bytes, size_t len);
/* The embargo of journal_capture: WAIT, and nothing installed, while an open
 * command refers to the generation. */
journal_err ej_embargo(journal *j);
void ej_refuse_begin(journal *j, edit_journal_claim claim, journal_err err);
void ej_refuse_member(journal *j, journal_err err);
void ej_short(journal *j, journal_record_type type);
void ej_health(journal *j, journal_condition state);
/* A barrier that will fail is under way; WRITEBACK_LOST then is its end. */
void ej_doomed(journal *j);
/* A new image after a lost writeback; a torn record is whole in it. */
bool ej_fresh_image(journal *j);
/* The suite wraps journal_command_abort for itself and passes it on. */
void ej_aborting(journal_command *c);
edit_journal_info ej_info(const journal *j);
/* The accepted record at index, by physical order. */
typedef struct edit_journal_record {
    journal_record_type type;
    uint64_t owner;
    const uint8_t *payload;
    size_t len;
} edit_journal_record;
edit_journal_record ej_record(const journal *j, size_t index);
const uint8_t *ej_original_of(const journal *j, uint64_t key, size_t *len);

static inline uint64_t ej_word(const uint8_t *p)
{
    uint64_t v = 0;
    for (size_t i = sizeof v; i != 0; i--) v = (v << 8) | p[i - 1];
    return v;
}

static inline size_t ej_apply(const journal *j, const edit_journal_record *r, uint8_t *text,
                              size_t len, size_t cap)
{
    size_t off = (size_t)ej_word(r->payload);
    ASSERT(off <= len);
    if (r->type == JOURNAL_REC_DELETE || r->type == JOURNAL_REC_COMMAND_DELETE) {
        ASSERT(r->len == 2 * sizeof(uint64_t));
        size_t n = (size_t)ej_word(r->payload + 8);
        ASSERT(n && n <= len - off);
        memmove(text + off, text + off + n, len - off - n);
        return len - n;
    }
    ASSERT(r->len > sizeof(uint64_t));
    const uint8_t *src = r->payload + 8;
    size_t n = r->len - sizeof(uint64_t);
    if (r->type == JOURNAL_REC_RESTORE_BASE_RANGE || r->type == JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE) {
        ASSERT(r->len == 4 * sizeof(uint64_t));
        size_t whole, from = (size_t)ej_word(r->payload + 16);
        src = ej_original_of(j, ej_word(r->payload + 8), &whole);
        n = (size_t)ej_word(r->payload + 24);
        ASSERT(from <= whole && n <= whole - from);
        src += from;
    }
    ASSERT(n && n <= cap - len);
    memmove(text + off + n, text + off, len - off);
    memcpy(text + off, src, n);
    return len + n;
}

/* Read accepted logical effects from the physical ledger, omitting any
 * unfinished group. Bytes are decoded independently of the wire codec. */
static inline size_t ej_read(const journal *j, uint64_t owner, const uint8_t *base, size_t len,
                             uint8_t *out, size_t cap)
{
    ASSERT(len <= cap);
    if (len) memcpy(out, base, len);
    size_t group = SIZE_MAX, frames = ej_info(j).frames;
    for (size_t i = 0; i < frames; i++) {
        edit_journal_record r = ej_record(j, i);
        if (r.owner != owner) continue;
        if (r.type == JOURNAL_REC_COMMAND_BEGIN) {
            group = i + 1;
        } else if (r.type == JOURNAL_REC_COMMAND_COMMIT) {
            ASSERT(group != SIZE_MAX);
            for (size_t k = group; k < i; k++) {
                edit_journal_record member = ej_record(j, k);
                if (member.owner == owner) len = ej_apply(j, &member, out, len, cap);
            }
            group = SIZE_MAX;
        } else if (r.type == JOURNAL_REC_INSERT || r.type == JOURNAL_REC_DELETE ||
                   r.type == JOURNAL_REC_RESTORE_BASE_RANGE) {
            len = ej_apply(j, &r, out, len, cap);
        }
    }
    return len;
}

#endif
