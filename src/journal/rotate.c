/* The worker's half of an image switch (rotate.h). */
#include "journal/rotate.h"

#include <string.h>

void journal_candidate_name(const char *leaf, candidate_kind kind, char out[OS_NAME_MAX])
{
    const char *suffix = kind == CANDIDATE_COPY ? ".copy" : ".new";
    size_t n = strlen(leaf), more = strlen(suffix) + 1;
    ASSERT(n + more <= OS_NAME_MAX); /* recovery admitted the leaf */
    memcpy(out, leaf, n);
    memcpy(out + n, suffix, more);
}

os_err journal_candidate_put(candidate *c, const uint8_t *bytes, size_t n)
{
    for (size_t at = 0, did = 0; at < n; at += did) {
        os_err e = os_file_pwrite(&c->file, bytes + at, n - at, c->file_end + at, &did);
        if (e != OS_OK) return e;
        if (!did) return OS_E_IO;
    }
    c->file_end += n;
    return OS_OK;
}

/* The bytes of whole, valid records at the head of the window. */
static size_t certified(candidate *c, size_t have, uint64_t *sequence)
{
    size_t at = 0;
    if (!c->file_end) {
        journal_preamble p;
        if (journal_preamble_decode(c->window, have, &p) != JOURNAL_CODEC_OK) return 0;
        at = JOURNAL_PREAMBLE_BYTES;
    }
    for (journal_frame f; at < have; at += f.total_len) {
        uint64_t stream = c->file_end + at - JOURNAL_PREAMBLE_BYTES;
        if (journal_record_decode(c->window + at, have - at, stream, *sequence + 1, &f) != JOURNAL_CODEC_OK) break;
        if (f.type != JOURNAL_REC_PAD) *sequence = f.sequence;
    }
    return at;
}

static os_err copy_records(candidate *c)
{
    uint64_t length = c->end.file_end - c->held_length, sequence = 0;
    for (size_t have = 0; c->file_end < length;) {
        uint64_t left = length - c->file_end - have;
        size_t room = CANDIDATE_WINDOW - have, got = 0;
        os_err e = left ? os_file_pread(&c->from, c->window + have, left < room ? (size_t)left : room,
                                        c->file_end + have, &got) : OS_OK;
        if (e != OS_OK) return e;
        have += got;
        size_t whole = certified(c, have, &sequence);
        if (!whole && !got) return OS_E_IO; /* it ends early, or a record is not what was written */
        if (!whole && have == CANDIDATE_WINDOW) return OS_E_IO;
        e = journal_candidate_put(c, c->window, whole);
        if (e != OS_OK) return e;
        have -= whole;
        memmove(c->window, c->window + whole, have);
    }
    if (c->held) {
        journal_frame f;
        if (journal_record_decode(c->held, c->held_length, c->file_end - JOURNAL_PREAMBLE_BYTES, sequence + 1,
                                  &f) != JOURNAL_CODEC_OK) return OS_E_IO;
        if (f.type != JOURNAL_REC_PAD) sequence = f.sequence;
        os_err e = journal_candidate_put(c, c->held, c->held_length);
        if (e != OS_OK) return e;
    }
    return sequence == c->end.sequence ? OS_OK : OS_E_IO;
}

/* A durable end is a sealed one (journal.h section 4). */
static os_err seal(candidate *c)
{
    static const uint8_t zeros[JOURNAL_PAGE_BYTES];
    uint64_t stream = c->file_end - JOURNAL_PREAMBLE_BYTES;
    size_t pad = journal_pad_length(stream), n = 0;
    if (!pad) return OS_OK;
    journal_codec_err err = journal_record_encode(c->window, CANDIDATE_WINDOW, &n, JOURNAL_REC_PAD, 0, 0, zeros,
                                                  pad - JOURNAL_HEADER_BYTES, stream);
    ASSERT(err == JOURNAL_CODEC_OK);
    return journal_candidate_put(c, c->window, n);
}

/* Right after create, which gave back what a kill had left of another
 * rotation or of an unfinished copy. A disk that cannot say is tried. */
static os_err look_for_room(candidate *c)
{
    uint64_t space;
    c->no_room = c->room && os_dir_space(c->dir, &space) == OS_OK && space < c->room;
    return c->no_room ? OS_E_NOSPC : OS_OK;
}

static os_err identify(candidate *c)
{
    os_stat st;
    os_err e = os_file_stat(&c->file, &st);
    if (e == OS_OK) c->inode = st.id;
    return e;
}

os_err journal_candidate_create(candidate *c)
{
    char name[OS_NAME_MAX];
    os_err e;
    c->file = (os_file)OS_FILE_INIT;
    c->file_end = 0;
    switch (c->to) {
    case IMAGE_IN_MEMORY:
        e = os_file_memory(&c->file);
        return e == OS_OK ? identify(c) : e;
    case IMAGE_ON_DISK: break;
    }
    unsigned fresh = c->kind == CANDIDATE_COPY ? OS_OPEN_EXCL : OS_OPEN_TRUNC;
    journal_candidate_name(c->leaf, c->kind, name);
    e = c->kind == CANDIDATE_COPY ? journal_copy_settle(c->dir, c->leaf) : OS_OK;
    if (e != OS_OK) return e;
    e = os_file_open_at(&c->file, c->dir, name, OS_OPEN_RDWR | OS_OPEN_CREATE | OS_OPEN_NOFOLLOW | fresh);
    if (e == OS_OK) e = identify(c);
    c->named = e == OS_OK;
    return e == OS_OK ? look_for_room(c) : e;
}

os_err journal_candidate_finish(candidate *c)
{
    os_err e = seal(c);
    return e == OS_OK ? os_file_sync(&c->file) : e;
}

void journal_candidate_discard(candidate *c)
{
    char name[OS_NAME_MAX];
    if (c->named) {
        journal_candidate_name(c->leaf, c->kind, name);
        /* If not now, the next candidate or start sees to it. */
        if (journal_has_name(c->dir, name, &c->inode)) (void)os_unlink_at(c->dir, name);
    }
    c->named = false;
    os_file_close(&c->file);
}

void journal_candidate_copy(candidate *c)
{
    c->err = journal_candidate_create(c);
    if (c->err == OS_OK) c->err = copy_records(c);
    if (c->err == OS_OK) c->err = journal_candidate_finish(c);
    c->verdict = c->err == OS_OK ? JOURNAL_OK : JOURNAL_IO;
    if (c->err != OS_OK) journal_candidate_discard(c);
}
