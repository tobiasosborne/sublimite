/* Private to recovery (v2-0fv.29): repair.c holds the image file, choose.c
 * reads the plan and picks each buffer's origin, recover.c runs the session.
 * Design and what each item's owner does: docs/decisions/v2-0fv.29.md.
 *
 * Order of effects: the image is read whole, every text is rebuilt in memory,
 * the writer is funded, and only then is a byte on disk changed. A recovery
 * that fails leaves the image as it was, and so does one that goes on in
 * memory (v2-a9c): that one writes nothing to the disk at all. */
#ifndef JOURNAL_RECOVER_H
#define JOURNAL_RECOVER_H

#include "file/file.h"
#include "journal/writer.h"

/* A frame at an offset that a plan names, so already validated. */
journal_frame journal_frame_at(const uint8_t *image, size_t offset);

/* A file the image describes: a GENERATION by its strict identity and prefix,
 * or the temp of an open PREPARED by inode, size and whole content, since its
 * rename moved the times. If of a GENERATION's identity ctime alone has moved,
 * a CRC of the whole content serves too, where the image holds one: from the
 * PREPARED that wrote the file, or the prefix CRC of a file no longer than the
 * prefix (v2-5ps). A proof is tried once, and again never after it failed: a
 * source that changed under recovery stays refused. */
typedef enum proof_kind { PROOF_DECLARED, PROOF_WITNESS } proof_kind;
typedef enum proof_state { PROOF_UNTRIED, PROOF_GOOD, PROOF_BAD } proof_state;
typedef struct proof {
    uint64_t frame;                 /* of the record; the sort key */
    proof_kind kind;
    proof_state state;
    uint64_t key;                   /* the generation */
    const uint8_t *path;
    size_t path_len;
    journal_wire_identity identity; /* its times become those of the file that proved it */
    uint64_t checked;               /* bytes under crc, from the start */
    uint32_t crc;
    bool attested;                  /* the image knows the CRC of the whole content */
    uint32_t content_crc;
    uint32_t flags;                 /* DECLARED: of the newest record that counts */
    source_state source;            /* DECLARED: STAGED until its FINISHED; WITNESS: CLAIMED if selected */
} proof;

/* The selected metadata of one owner, by frame offset; 0: none. */
typedef enum control_kind {
    CONTROL_BASE_SOURCE, CONTROL_BASE, CONTROL_TARGET, CONTROL_FINISHED_SOURCE, CONTROL_FINISHED,
    CONTROL_CANCELLED, CONTROL_VIEW, CONTROL_PREPARED, CONTROL_KINDS
} control_kind;

typedef struct lost_buffer {
    uint64_t id;                    /* the sort key */
    const journal_owner_plan *plan; /* NULL: only TABS names it */
    /* what the image says */
    journal_position boundary;      /* last text operation */
    uint64_t base;                  /* sequence of the newest BASE */
    uint64_t last_record;
    uint64_t origin_key;
    uint64_t id_at, id_there;       /* newest recorded boundary and its content id */
    uint64_t saved_id;
    proof *saved;                   /* what must hold for saved_id; NULL: unknown */
    proof *prepared;                /* the open transaction's witness */
    uint64_t control[CONTROL_KINDS];
    /* what recovery chose: OK, or why the text is unresolved */
    journal_err verdict;
    const journal_origin *origin;   /* NULL: the empty text at sequence 0 */
    proof *source;                  /* the file under the tree; NULL: none */
    /* what the cursor hands out */
    piece_tree *tree;
    journal_cutoff *pending;
} lost_buffer;

typedef enum image_verdict {
    IMAGE_ABSENT,   /* no file, or an empty one */
    IMAGE_SOUND,
    IMAGE_TORN,     /* the last append stopped part way */
    IMAGE_DAMAGED   /* anything else: set aside, or left where it is by a start in memory */
} image_verdict;

/* A whole damaged image. On disk it is "<journal>.unreported-i" until a
 * session has taken every report and released the request; then it gets its
 * name, "<journal>.damaged-N". So a start that dies loses no report. */
typedef struct aside {
    const char *name;               /* a path, the one to report */
    const uint8_t *image;           /* NULL, and size 0: unreadable */
    size_t size;
} aside;
/* (P) ".unreported-" or ".damaged-", ten digits and the final zero. */
#define ASIDE_SUFFIX (12u + 10u + 1u)

typedef enum recovery_step {
    STEP_LOAD,      /* worker: read, index, choose */
    STEP_BUFFER,    /* next text */
    STEP_ACQUIRE,   /* file module: its source */
    STEP_CLOSE,     /* the file object retires, then step after_close */
    STEP_REPLAY,
    STEP_FETCH,     /* worker: a range of a file that is not under the tree */
    STEP_CHOOSE,    /* worker: the source changed, choose again */
    STEP_SETTLE,    /* worker: names and images on disk */
    STEP_FINISH
} recovery_step;
/* Whose move it is, whatever the step. A LENT recovery is the worker's, and a
 * RECALLED one until the cancelled job has returned. */
typedef enum recovery_lease {
    LEASE_UI,
    LEASE_REFUSED,  /* pool full */
    LEASE_LENT,
    LEASE_RECALLED  /* nobody holds the request any more */
} recovery_lease;

typedef enum cursor_state { CURSOR_DAMAGE, /* over asides, then */ CURSOR_BUFFER, CURSOR_REASON, CURSOR_CONTROL } cursor_state;

/* (G) One worker read, and the literal bytes one UI turn replays. */
#define RECOVERY_WINDOW ((size_t)1 << 20)

struct journal_recovery {
    base_arena memory;              /* this struct and window */
    journal *j;
    work_pool *pool;
    piece_reserve *reserve;
    uint64_t byte_limit;
    image_place to;                 /* where the writer will serve from */
    recovery_step step, after_close;
    recovery_lease lease;
    work_handle job;                /* the last one lent to */
    journal_checking checking;      /* UI: the last note; path NULL: none */
    job_phase phase;
    journal_err status;
    os_err native_error;
    uint8_t *window;
    /* repair.c */
    char path[OS_PATH_MAX];
    aside *asides;                  /* damaged images nobody was told of, oldest first */
    size_t aside_count;
    os_dir dir, home;               /* the same directory; home becomes the writer's */
    os_file file;
    os_file named;                  /* for a start in memory: the file whose whole image was read */
    image_verdict verdict;
    base_arena image_memory, plan_memory, index_memory, aside_memory;
    const uint8_t *image;
    size_t size;
    journal_logical_plan plan;
    /* choose.c */
    lost_buffer *buffers, **delivered;
    size_t buffer_count, delivered_count;
    proof *proofs;
    size_t proof_count;
    uint64_t *controls;
    size_t control_count;
    size_t tabs;                    /* offset of the TABS that counts; 0: none */
    uint64_t highest_token, highest_id;
    journal_known known;
    /* recover.c */
    size_t at;                      /* in delivered */
    file source;
    const journal_operation *operation;
    const journal_frame_ref *member;
    proof *range;                   /* FETCH */
    uint64_t range_offset, range_done;
    size_t range_bytes;
    cursor_state cursor;
    size_t next;
};

/* The worker tells the UI how far the reading of a whole file is. A message
 * that finds the mailbox full is dropped: the next one says more. */
#define RECOVERY_CHECKING UINT32_C(0x4a434b47) /* "JCKG" */
typedef struct checking_note {
    journal_recovery *r;
    journal_checking now;
} checking_note;
_Static_assert(sizeof(checking_note) <= WORK_MSG_DATA, "a note is one message");
/* (G) Bytes between two notes. (E) 64 MiB is 0.16 to 0.18 s: 100 MiB took 248
 * to 284 ms cold (M, 2026-12-25 [AC], load 10.6). */
#define RECOVERY_NOTE_BYTES ((uint64_t)64 << 20)

/* Worker calls. Each leaves r->status, and w stops a long read. */
void journal_recovery_load(journal_recovery *r);
/* The first size bytes of file, and their plan; load is this for a name. */
void journal_recovery_read(journal_recovery *r, uint64_t size);
void journal_recovery_settle(journal_recovery *r);
const char *journal_recovery_leaf(const journal_recovery *r);
/* UI, at release: the reports were taken. */
void journal_recovery_reported(journal_recovery *r);
/* Opens a regular file by the bytes of its canonical path. */
os_err journal_recovery_open(const uint8_t *path, size_t len, os_file *out, os_stat *st);

journal_err journal_recovery_index(journal_recovery *r);
void journal_recovery_choose(journal_recovery *r, lost_buffer *b, work_ctx *w);
/* Reads n bytes at offset of p's file into window, or refuses the proof. */
void journal_recovery_fetch(journal_recovery *r, proof *p, uint64_t offset, size_t n);
/* Whether o, a buffer's origin (NULL: the empty text), and every command after
 * it can be had now. *over: the file its tree is opened over, or NULL. */
bool journal_recovery_serves(journal_recovery *r, const lost_buffer *b, const journal_origin *o, work_ctx *w,
                             proof **over);
/* The proof made of that GENERATION; NULL: none. */
proof *journal_recovery_proof(const journal_recovery *r, uint64_t frame);
/* The first command after covered. */
const journal_operation *journal_recovery_suffix(const lost_buffer *b, uint64_t covered);

/* Items led by a uint64_t key: ascending order in place, and lookup. */
void journal_order(void *items, size_t count, size_t stride);
void *journal_find(const void *items, size_t count, size_t stride, uint64_t key);

#endif
