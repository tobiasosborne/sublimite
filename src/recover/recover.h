/* L2 recover: crash recovery of unsaved texts (docs/decisions/recovery-core.md).
 *
 * The text in memory is the truth. A recovery file `<data>/recover/<id>` is a
 * copy derived from it, one per unsaved text, and can be thrown away and
 * written again at any time. No failure here refuses or undoes an edit or a
 * save: it turns the state OFF, and the answer is a rebuild from the live text.
 *
 * FILE. Records, each: u64 payload length, u32 type, payload, u32 CRC32C of all
 * before it. Integers are little-endian. Record 0 is HEADER, record 1 TEXT.
 *   HEADER  version, identity of BASE, time, path ("" when untitled)
 *   TEXT    runs: the whole text
 *   EDIT    offset, removed length, caret, runs: what replaces them
 *   SAVED   k, identity, path: the text as of record k is exactly this file
 * A run is a range of BASE or literal bytes. BASE is the header's file, always.
 * The content named by TEXT or by any SAVED, plus the edits after it, is the
 * text. No edit after the k of a SAVED uses a range of BASE.
 *
 * THREADS. Each call says UI or worker. For one text the caller runs at most
 * one job at a time, out of: a sync, a rebuild, a save. While a job runs the UI
 * makes no call for that text but recover_edit, recover_base_replaced and, in a
 * save, the save calls. Only the UI renames or removes the file of an open
 * text. Start has files that no open text owns; one thread at a time owns each
 * recover_found.
 *
 * LOCK. The file is locked while its text is open, so a second editor leaves it
 * alone. The lock ends with the process. */
#ifndef RECOVER_RECOVER_H
#define RECOVER_RECOVER_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/base.h"
#include "file/file.h"
#include "os/os.h"
#include "piece/piece.h"

/* A text up to this size is written with literal runs only, so it needs no
 * BASE. (G) 1 MiB = 2^20: the size of the first-viewport read, FILE_PREFIX_MAX,
 * up to which v1 also wrote a text whole. */
#define RECOVER_SELF_CONTAINED_LIMIT UINT64_C(1048576)

/* The most bytes one write on the typing path may have, a new file with its
 * text included; more is a rebuild. (G) 2^16, the largest power of two whose p99
 * is within 2 % of a frame, 0.33 ms (P, 1/60 s = 16.7 ms). (M) [AC] load1 6.4,
 * `law2_recover_test table`: 64 KiB p99 0.23 ms, 128 KiB p99 0.56 ms; 2.8 us per
 * KiB, most of it the CRC32C. */
#define RECOVER_APPEND_MAX 65536u

#define RECOVER_ID_LEN 24u

/* ---- identity of a file -------------------------------------------------- */

typedef enum recover_identity_kind {
    RECOVER_ID_NONE = 0, /* no file */
    RECOVER_ID_CONTENT,  /* size and CRC32C: we read or wrote all of it */
    RECOVER_ID_INODE     /* inode, size and mtime: a mapped file */
} recover_identity_kind;

typedef struct recover_identity {
    recover_identity_kind kind;
    uint64_t size;
    uint64_t index[2]; /* CONTENT: the CRC32C and 0; INODE: the inode words */
    int64_t mtime_ns;  /* INODE only, else 0 */
} recover_identity;

recover_identity recover_id_content(uint64_t size, uint32_t crc32c);
recover_identity recover_id_inode(const os_stat *st);

/* What a recovery file may leave to BASE. */
typedef enum recover_use {
    RECOVER_BASE_GONE = 0, /* nothing: no such file, or another program replaced it */
    RECOVER_BASE_WHOLE,    /* all of it: the clean text equals it (after a save) */
    RECOVER_BASE_RANGES    /* any range: it is the ORIGINAL of the piece tree */
} recover_use;

/* The file a text rests on: the version we read or last saved, never one that
 * another program put there. */
typedef struct recover_base {
    char path[OS_PATH_MAX]; /* canonical; "" untitled */
    recover_identity id;
    recover_use use;
} recover_base;

/* ---- the directory -------------------------------------------------------- */

typedef struct recover_dir {
    os_dir dir;
    uint64_t literal_max;
    uint64_t self_contained; /* RECOVER_SELF_CONTAINED_LIMIT */
    uint64_t id_high;
    _Atomic uint32_t id_low;
    base_arena scratch; /* the UI's one record buffer */
} recover_dir;

/* Creates and opens `<data_dir>/recover`; data_dir exists. A rebuild with more
 * than literal_max literal bytes is not tried: pass the threshold above which
 * files are mapped. Before any other call; it syncs data_dir once. */
os_err recover_dir_open(recover_dir *d, const char *data_dir, uint64_t literal_max);
void recover_dir_close(recover_dir *d);
/* Worker. After a removal, and at the end of Start. */
os_err recover_dir_sync(recover_dir *d);

/* ---- one open text -------------------------------------------------------- */

typedef enum recover_state {
    RECOVER_NONE = 0,   /* a clean text: no file */
    RECOVER_CURRENT,    /* the file holds every edit */
    RECOVER_REBUILDING, /* a worker writes a new one */
    RECOVER_OFF         /* a crash loses edits; `why` */
} recover_state;

typedef enum recover_why {
    RECOVER_WHY_NONE = 0,
    RECOVER_WHY_DISK,     /* a call on the recovery file failed: `error` */
    RECOVER_WHY_RECORD,   /* the edit was too large for the typing path */
    RECOVER_WHY_SAVING,   /* a clean text was edited while it was being saved */
    RECOVER_WHY_REPLACED, /* another program replaced BASE */
    RECOVER_WHY_FOUND,    /* brought back by Start and not yet rebuilt */
    RECOVER_WHY_SOURCE,   /* the mapped file shrank or failed under the read */
    RECOVER_WHY_SIZE      /* too many literal bytes: OFF until the next save */
} recover_why;

/* The one replacement that all edits since the rebuild's snapshot add up to. */
typedef struct recover_span { uint64_t off, old_len, new_len; } recover_span;

typedef struct recover_rebuild {
    piece_snapshot *text; /* retained */
    bool on_base;         /* its runs may be ranges of BASE */
    recover_span since;   /* UI */
    uint64_t caret;       /* UI */
    /* The worker's result. */
    os_file fd;           /* `<id>.tmp`, locked; closed when there is none */
    uint64_t end;
    recover_why why;
    os_err error;
} recover_rebuild;

/* Caller storage. Read state, why and error; the rest is private. */
typedef struct recover_file {
    recover_state state;
    recover_why why;
    os_err error;
    recover_dir *dir;
    char id[RECOVER_ID_LEN + 1];
    recover_base base;
    os_file fd;       /* `<id>`, locked; closed when there is none */
    uint64_t end;     /* the length of what we wrote */
    uint64_t records;
    bool on_base;     /* its TEXT is made of ranges of BASE */
    bool snapped;     /* a save took its snapshot since the file was made */
    bool saving;
    bool saved;       /* the running save's SAVED is in the file */
    uint64_t save_k;
    recover_rebuild job;
} recover_file;

/* UI, no I/O. A clean text (it equals the file `base`, or it is untitled and
 * empty). State NONE. */
void recover_init(recover_file *r, recover_dir *d, const recover_base *base);

/* UI, typing path: at most one write, no allocation. After the commit of an
 * edit that replaced [off, off + old_len) by [off, off + new_len) of `now`, and
 * before its frame is submitted. NONE makes the file, CURRENT appends,
 * REBUILDING remembers, OFF does nothing. Any edit: typing, paste, undo, redo,
 * a compound command's envelope. */
void recover_edit(recover_file *r, uint64_t off, uint64_t old_len, uint64_t new_len,
                  uint64_t caret, const piece_view *now);
/* UI. True when the caller should start a rebuild: at once after the call that
 * turned the state OFF, and by a timer after a rebuild that failed. */
bool recover_wants_rebuild(const recover_file *r);
/* UI. Another program replaced the file the text rests on. */
void recover_base_replaced(recover_file *r);
/* UI, no job running. The text is clean again, or the user discarded it:
 * removes the file, then releases the lock; drops a finished rebuild. State
 * NONE; recover_dir_sync is owed. On an error the file is still there and the
 * state is OFF: the caller tries again later. */
os_err recover_remove(recover_file *r);

/* The idle barrier, and step 4 of a save. Worker: syncs the file, then
 * recover/. State CURRENT when the job starts. UI: takes the result; an error
 * turns the state OFF. */
os_err recover_sync(recover_file *r);
void recover_sync_done(recover_file *r, os_err result);

/* A rebuild. UI: begin retains `text`, the current snapshot; not during a save.
 * Worker: run writes and syncs `<id>.tmp`. UI: end appends the edits made
 * meanwhile, whose sum `now` shows, and renames it to `<id>`: CURRENT or OFF. A
 * caller whose text became clean, or is discarded, calls recover_remove instead
 * of end. */
void recover_rebuild_begin(recover_file *r, piece_snapshot *text, uint64_t caret);
void recover_rebuild_run(recover_file *r);
void recover_rebuild_end(recover_file *r, const piece_view *now);

/* A save, UI. begin: at the snapshot; not during a rebuild. record: the temp is
 * written and synced and `id` is its content; true when recover_sync must
 * succeed or fail before the temp is renamed over path. end: `now` is the file
 * the text rests on after the rename and the directory sync, never before both;
 * NULL when the save failed before the rename. After end the caller removes
 * (clean) or rebuilds (recover_wants_rebuild). */
void recover_save_begin(recover_file *r);
bool recover_save_record(recover_file *r, const char *path, const recover_identity *id);
void recover_save_end(recover_file *r, const recover_base *now);

/* ---- Start ---------------------------------------------------------------- */

typedef struct recover_ids {
    base_arena arena;
    char (*id)[RECOVER_ID_LEN + 1];
    size_t count;
} recover_ids;

/* Any thread. Deletes the `<id>.tmp` that nobody holds and lists every `<id>`,
 * those of other running editors included. */
os_err recover_list(recover_dir *d, recover_ids *out);
void recover_ids_free(recover_ids *ids);

typedef enum recover_case {
    RECOVER_NOT_OURS = 0, /* another editor's, gone, or it promised nothing (and
                           * is deleted): nothing to do, nothing to free */
    RECOVER_SAME,         /* the text equals the file: recover_found_remove */
    RECOVER_UNSAVED,      /* an ordinary unsaved text of `base.path` */
    RECOVER_BESIDE,       /* the file at `path` is another version: an unsaved
                           * text named after it with .recovered */
    RECOVER_LOST          /* no text; recover_found_keep */
} recover_case;

typedef struct recover_found {
    recover_case what;
    bool damaged;  /* a bad record with more behind it: the text, if any, is what
                    * came before. Else LOST means that BASE is gone. */
    char path[OS_PATH_MAX]; /* the file it is about; "" untitled */
    recover_base base;      /* what the text rests on once it is open */
    char source[OS_PATH_MAX]; /* open this file for recover_replay; "" none */
    file_expectation seen;    /* `source` as it was compared */
    char kept[RECOVER_ID_LEN + sizeof ".kept"]; /* recover_found_keep's name */
    uint64_t caret, length;
    int64_t time_ns; /* when the file was made */
    /* Private. */
    char id[RECOVER_ID_LEN + 1];
    os_file fd;
    base_arena bytes;
    uint64_t end, from;
    recover_identity beside; /* the file at `path`, to compare with */
} recover_found;

/* Any thread; reads the whole recovery file and the files it names. Locks
 * `<id>` and finds its case. An error: it could not be read or compared now; it
 * stays where it is and nothing is held. */
os_err recover_take(recover_dir *d, const char *id, recover_found *f);

typedef enum recover_replayed {
    RECOVER_REPLAYED = 0,
    RECOVER_CHANGED, /* `opened` is not what recover_take compared: free, take again */
    RECOVER_NOMEM    /* the tree is to be closed; free leaves the file for later */
} recover_replayed;

/* UI. UNSAVED or BESIDE only. Turns t, just opened on `source` (`opened` is its
 * baseline) or empty (NULL), into the text. The case may become SAME (or
 * LOST, when there is a damaged file to keep and no text to show). Two texts for
 * one path: the caller treats the second as BESIDE. */
recover_replayed recover_replay(recover_found *f, piece_tree *t, const file_expectation *opened);

/* Any thread. SAME: syncs the file at `path` and its directory, then removes
 * `<id>`. On an error it stays for the next Start. */
os_err recover_found_remove(recover_dir *d, recover_found *f);
/* Any thread. LOST or damaged, after the user was shown `kept` and why: renames
 * `<id>` to it. */
os_err recover_found_keep(recover_dir *d, recover_found *f);
/* UI, no I/O. Hands an UNSAVED or BESIDE text to r, OFF and to be rebuilt under
 * the same id before anything is appended. A damaged one gets a new id: keep the
 * old file after that rebuild, so that a kill between them shows the text twice
 * and never not at all. path: the new name of a BESIDE text, else NULL. */
void recover_found_adopt(recover_found *f, recover_file *r, recover_dir *d, const char *path);
/* Any thread, once per successful take. What is still at `<id>` stays. */
void recover_found_free(recover_found *f);

/* ---- the reader alone ------------------------------------------------------ */

typedef struct recover_summary {
    recover_identity base;
    int64_t time_ns;
    char path[OS_PATH_MAX];
    uint64_t records, end; /* whole records, and the bytes they take */
    uint64_t length;       /* of the text after them */
    uint64_t caret;
    bool needs_base, damaged;
} recover_summary;

/* Any bytes at all. True when a text can be read from bytes[0, out->end). */
bool recover_read(const uint8_t *bytes, uint64_t n, recover_summary *out);

#endif
