/* recover, between its own files: the record writer and the record reader. */
#ifndef RECOVER_PRIVATE_H
#define RECOVER_PRIVATE_H

#include "recover/recover.h"

enum { REC_HEADER = 1, REC_TEXT, REC_EDIT, REC_SAVED };

#define REC_VERSION 1u
/* (P) u64 length, u32 type before the payload; u32 CRC after it. */
#define REC_HEAD 12u
#define REC_FRAME (REC_HEAD + 4u)
/* (P) kind u32, then size, two index words and mtime. */
#define REC_IDENTITY 36u
/* (P) version, identity, time; the path follows. */
#define REC_HEADER_FIXED (4u + REC_IDENTITY + 8u)
/* (P) k, identity; the path follows: at most 4,156 B with the frame. */
#define REC_SAVED_FIXED (8u + REC_IDENTITY)
/* (P) offset, removed length, caret; the runs follow. */
#define REC_EDIT_FIXED 24u
/* A run's length word: with this bit a BASE offset follows, else the bytes. */
#define RUN_BASE (UINT64_C(1) << 63)

/* Records go into buf; with an fd a full buf is written at `at` and reused (a
 * worker), without one it sets `full` (the typing path, one write later). */
typedef struct rec_sink {
    uint8_t *buf;
    size_t cap, n, crc_from;
    uint32_t crc;
    os_file *fd;
    uint64_t at;
    os_err err;
    bool full;
} rec_sink;

void rec_put_header(rec_sink *s, const recover_base *base, int64_t time_ns);
/* TEXT of all of v, or, with v NULL, the one run that is all of BASE. */
void rec_put_text(rec_sink *s, const piece_view *v, bool ranges, uint64_t base_size);
void rec_put_edit(rec_sink *s, recover_span e, uint64_t caret, const piece_view *now, bool ranges);
void rec_put_saved(rec_sink *s, uint64_t k, const recover_identity *id, const char *path);
void rec_flush(rec_sink *s);
/* The literal bytes among the runs of all of v. */
uint64_t rec_literal(const piece_view *v, bool ranges);

typedef struct rec {
    uint32_t type;
    const uint8_t *p;
    uint64_t n;
} rec;

/* The record at *at if it is whole, stepping past it. */
bool rec_next(const uint8_t *b, uint64_t end, uint64_t *at, rec *out);
/* A whole SAVED; the path is copied out. */
bool rec_saved(const rec *r, uint64_t *k, recover_identity *id, char path[OS_PATH_MAX]);

/* Walks the TEXT or EDIT r over a text of *len bytes; ranges must lie inside
 * base_size. False when it does not fit. With t the change is made on it, and
 * *err says when storage was refused. */
bool rec_apply(const rec *r, uint64_t base_size, uint64_t *len, uint64_t *caret, bool *ranged,
               piece_tree *t, piece_err *err);

/* A text that Start brought back: OFF, WHY_FOUND. */
void recover_off(recover_file *r);
bool recover_id_equal(const recover_identity *a, const recover_identity *b);
void recover_new_id(recover_dir *d, char out[RECOVER_ID_LEN + 1]);
/* name + suffix, NUL included, into a buffer of RECOVER_ID_LEN + 6. */
void recover_name(char *out, const char *id, const char *suffix);
/* Opens the file at path for reading, and its directory; close both on any
 * result. */
os_err recover_open_path(const char *path, os_dir *dir, os_file *f);
/* Syncs the file at path, then its directory. A file that is gone, or that we
 * may no longer read, has nothing to sync. */
os_err recover_sync_path(const char *path);

#endif
