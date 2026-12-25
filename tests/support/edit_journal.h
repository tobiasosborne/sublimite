#ifndef TESTS_EDIT_JOURNAL_H
#define TESTS_EDIT_JOURNAL_H

#include "journal/journal.h"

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
edit_journal_info ej_info(const journal *j);
/* The accepted record at index, by physical order. */
typedef struct edit_journal_record {
    journal_record_type type;
    uint64_t owner;
    const uint8_t *payload;
    size_t len;
} edit_journal_record;
edit_journal_record ej_record(const journal *j, size_t index);
/* Read accepted logical effects from the physical ledger, omitting any
 * unfinished group. Bytes are decoded independently of the wire codec. */
size_t ej_read(const journal *j, uint64_t owner, const uint8_t *base, size_t len,
               uint8_t *out, size_t cap);

#endif
