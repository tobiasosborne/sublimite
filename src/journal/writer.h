/* Module-private half of the writer: what recovery (L2-2b-2) and rotation
 * (L2-2b-3) need from writer.c, and what the writer suites open an image
 * with. Nothing outside src/journal/, tests/, fuzz/ and bench/ includes it. */
#ifndef JOURNAL_WRITER_H
#define JOURNAL_WRITER_H

#include "journal/journal.h"

/* CRC-32/ISCSI continued: extend(0, all) is journal_crc32c(all). */
uint32_t journal_crc32c_extend(uint32_t crc, const uint8_t *data, size_t len);

/* Worker-private between submission and delivery: a delivery refused by a
 * full mailbox is repeated, not the work. */
typedef enum job_phase { JOB_RUN, JOB_DELIVER } job_phase;

/* Where the image that serves is: under its name, or without one in memory
 * (v2-a9c). */
typedef enum image_place { IMAGE_ON_DISK, IMAGE_IN_MEMORY } image_place;

/* An image certified through file_end, whose last non-PAD record is sequence
 * (0: none). The high-waters cover every key and buffer id the image
 * mentions. byte_limit is the largest file end the writer may promise to any
 * producer: at most INT64_MAX (P: the signed file offset of pwrite). A rotated
 * image gets as much again after its last record. */
typedef struct journal_writer_start {
    uint64_t generation_high_water, buffer_high_water;
    uint64_t sequence, file_end, byte_limit;
} journal_writer_start;

typedef enum source_state {
    SOURCE_CLAIMED,     /* a capture's fresh key, no declaration yet */
    SOURCE_DECLARING,   /* declaration issued, not visible */
    SOURCE_STAGED,      /* installed declaration awaiting FINISHED */
    SOURCE_ACTIVE,
    SOURCE_ABANDONED
} source_state;
typedef struct source {
    journal_generation decl;        /* flags are the live restore policy */
    source_state state;
} source;

/* The session an image describes, as recovery read it. Owners ascend by id,
 * sources by key; locations are copied. A save is an open PREPARED: its key is
 * a source in state CLAIMED, and cutoff receives its new holder in the state
 * right after PREPARED: GENERATION, then the terminal, are still to come. */
typedef struct journal_known_owner {
    uint64_t id, origin_key;
    journal_position boundary;      /* file_end 0: no command yet */
    bool text;                      /* the image says what its text is */
} journal_known_owner;
typedef struct journal_known_save {
    uint64_t owner, token, key, sequence;
    size_t destination_bytes;
    journal_cutoff *cutoff;
} journal_known_save;
typedef struct journal_known {
    const journal_known_owner *owners;
    const source *sources;
    journal_known_save *saves;
    size_t owner_count, source_count, save_count;
} journal_known;

/* Opening has three steps, so that recovery can hand out the writer first and
 * touch the image last. new: a writer that admits nothing (JOURNAL_RECOVERING).
 * restore: its tables and the credits of every open save, or JOURNAL_LIMIT
 * when the image cannot hold them (A37); the caller then only closes. adopt:
 * the image itself, taken over on OK and left with the caller otherwise. No
 * byte of it counts as durable yet: a recovered tail may still be page cache
 * only. JOURNAL_IO when the descriptor cannot be identified. */
journal_err journal_writer_new(journal **out, work_pool *pool);
journal_err journal_writer_restore(journal *j, const journal_writer_start *start, const journal_known *known);
journal_err journal_writer_adopt(journal *j, os_file *image, image_place place);
/* Takes over *dir, where the adopted image has the name leaf. Without it the
 * writer cannot put another image in its place: a lost writeback stays. For an
 * image in memory, whole is the file it was read from, if it holds everything
 * that one did, and is taken over too; NULL or closed: no such file. */
void journal_writer_name(journal *j, os_dir *dir, const char *leaf, os_file *whole);

/* The three steps for an image without a session. Takes over *image on OK. */
journal_err journal_writer_open(journal **out, os_file *image,
                                const journal_writer_start *start, work_pool *pool);

/* journal_recover with the byte_limit above. The public call has no limit but
 * the file offset space. */
journal_err journal_recover_within(journal **out, const char *path, work_pool *pool, piece_reserve *reserve,
                                   uint64_t byte_limit, journal_request **recovery);

/* ---- a recovery and its writer ----
 * recover.c drives; the writer routes its calls there from recovering to
 * recovered, and frees it with the last reference to its request. */
typedef struct journal_recovery journal_recovery;
journal_request *journal_writer_recovering(journal *j, journal_recovery *r);
void journal_writer_recovered(journal *j, journal_err status, os_err native_error);
journal_recovery *journal_request_recovery(const journal_request *request);

void journal_recovery_service(journal_recovery *r);
bool journal_recovery_runnable(const journal_recovery *r);
bool journal_recovery_receive(journal_recovery *r, const work_msg *msg);
/* The request is gone before the recovery was over. */
void journal_recovery_abandon(journal_recovery *r);
void journal_recovery_free(journal_recovery *r);

/* A35: how many record writes of this writer held the UI thread longer than
 * JOURNAL_SLOW_APPEND_NS, and the longest one. */
#define JOURNAL_SLOW_APPEND_NS UINT64_C(8000000) /* (G) A35, 8 ms */
typedef struct journal_append_cost {
    uint64_t slow, longest_ns;
} journal_append_cost;
journal_append_cost journal_writer_append_cost(const journal *j);

#endif
