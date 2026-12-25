/* The image file of a recovery: read it, judge its tail, and settle its name.
 * Worker only, but for the names at release. Under any cut the journal's name
 * holds a complete image: the old one until the rename, the new one after it. */
#include "journal/recover.h"
#include "journal/rotate.h"

#include <string.h>

static uint32_t word(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t sequence_at(const uint8_t *record)
{
    return word(record + 16) | (uint64_t)word(record + 20) << 32;
}

static bool parent_of(const char *path, char dir[OS_PATH_MAX])
{
    const char *slash = strrchr(path, '/');
    size_t n = slash ? (size_t)(slash - path) : 0;
    if (!slash) memcpy(dir, ".", 2);
    else if (!n) memcpy(dir, "/", 2);
    else {
        memcpy(dir, path, n);
        dir[n] = 0;
    }
    return slash != NULL;
}

static const char *leaf_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

const char *journal_recovery_leaf(const journal_recovery *r) { return leaf_of(r->path); }

os_err journal_recovery_open(const uint8_t *path, size_t len, os_file *out, os_stat *st)
{
    char name[OS_PATH_MAX], parent[OS_PATH_MAX];
    ASSERT(len < sizeof name); /* the wire's path bound */
    memcpy(name, path, len);
    name[len] = 0;
    (void)parent_of(name, parent);
    os_dir dir = OS_DIR_INIT;
    os_err e = os_dir_open(&dir, parent);
    if (e != OS_OK) return e;
    e = os_file_open_at(out, &dir, leaf_of(name), OS_OPEN_READ | OS_OPEN_NOFOLLOW | OS_OPEN_NONBLOCK);
    os_dir_close(&dir);
    if (e != OS_OK) return e;
    e = os_file_stat(out, st);
    if (e == OS_OK && st->kind != OS_KIND_FILE) e = OS_E_INVAL;
    if (e != OS_OK) os_file_close(out);
    return e;
}

static bool record_at(const uint8_t *p, size_t n, uint64_t stream)
{
    journal_frame f;
    if (n < JOURNAL_HEADER_BYTES || memcmp(p, "SJR1", 4)) return false;
    uint64_t expected = word(p + 8) == JOURNAL_REC_PAD ? 1 : sequence_at(p);
    return expected && journal_record_decode(p, n, stream, expected, &f) == JOURNAL_CODEC_OK;
}

/* Is the tail one append that stopped part way? Everything there must agree
 * with the record the writer would have put next, nothing complete may follow,
 * and the bytes must not be a whole record whose length field was damaged. */
static bool tail_is_torn(const uint8_t *p, size_t n, uint64_t stream, uint64_t sequence)
{
    if (memcmp(p, "SJR1", n < 4 ? n : 4)) return false;
    if (n >= 8) {
        uint32_t length = word(p + 4);
        if (length < JOURNAL_HEADER_BYTES || length > JOURNAL_MAX_RECORD_BYTES || length <= n) return false;
    }
    if (n >= 12) {
        uint32_t type = word(p + 8);
        if (type > JOURNAL_REC_CHECKPOINT_TARGET) return false;
        if (type == JOURNAL_REC_PAD && word(p + 4) != journal_pad_length(stream)) return false;
        if (n >= 24 && sequence_at(p) != (type == JOURNAL_REC_PAD ? 0 : sequence)) return false;
    }
    if (n >= JOURNAL_HEADER_BYTES) {
        const uint8_t zero[4] = {0};
        uint32_t whole = (uint32_t)n;
        const uint8_t length[4] = {(uint8_t)whole, (uint8_t)(whole >> 8), (uint8_t)(whole >> 16), (uint8_t)(whole >> 24)};
        uint32_t crc = journal_crc32c(p, 4);
        crc = journal_crc32c_extend(crc, length, 4);
        crc = journal_crc32c_extend(crc, p + 8, 4);
        crc = journal_crc32c_extend(crc, zero, 4);
        if (journal_crc32c_extend(crc, p + 16, n - 16) == word(p + 12)) return false;
    }
    for (size_t i = 1; i < n; i++)
        if (p[i] == 'S' && record_at(p + i, n - i, stream + i)) return false;
    return true;
}

static os_err read_image(journal_recovery *r, uint64_t size)
{
    if (!size) return OS_OK;
    if (size > SIZE_MAX || base_arena_init(&r->image_memory, (size_t)size)) return OS_E_NOMEM;
    uint8_t *to = base_arena_alloc(&r->image_memory, (size_t)size, 1);
    os_err e = OS_OK;
    size_t at = 0;
    for (size_t got = 1; e == OS_OK && got && at < size; at += got)
        if ((e = os_file_pread(&r->file, to + at, (size_t)size - at, at, &got)) != OS_OK) got = 0;
    r->image = to; /* what there is of it */
    r->size = at;
    if (e != OS_OK) return e;
    return at == size ? OS_OK : OS_E_IO; /* it shrank: somebody else writes it */
}

static void fail(journal_recovery *r, os_err e)
{
    r->status = e == OS_E_NOMEM ? JOURNAL_NOMEM : JOURNAL_IO;
    r->native_error = e;
}

void journal_recovery_read(journal_recovery *r, uint64_t size)
{
    os_err e = read_image(r, size);
    bool whole = e == OS_OK;
    if (!whole && e != OS_E_NOMEM && r->to == IMAGE_IN_MEMORY) { /* what could be read has to do */
        r->verdict = IMAGE_DAMAGED;
        e = OS_OK;
    }
    if (e != OS_OK) {
        fail(r, e);
        return;
    }
    if (!r->size) return;
    /* (P) No record is shorter than its header, so this bounds every count;
     * the reservation is touched only as far as the plan grows. */
    size_t n = r->size / JOURNAL_HEADER_BYTES;
    size_t bytes = journal_plan_workspace_size(n, n, n, n);
    if (!bytes || base_arena_init(&r->plan_memory, bytes)) {
        r->status = JOURNAL_NOMEM;
        return;
    }
    journal_codec_err read = journal_plan_read(r->image, r->size, &r->plan_memory, &r->plan);
    size_t valid = r->plan.prefix.valid_bytes;
    switch (read) {
    case JOURNAL_CODEC_OK: r->verdict = IMAGE_SOUND; break;
    case JOURNAL_CODEC_TRUNCATED:
        r->verdict = valid && tail_is_torn(r->image + valid, r->size - valid, valid - JOURNAL_PREAMBLE_BYTES,
                                           r->plan.prefix.last_sequence + 1) ? IMAGE_TORN : IMAGE_DAMAGED;
        break;
    case JOURNAL_CODEC_INVALID:
    case JOURNAL_CODEC_FOREIGN:
    case JOURNAL_CODEC_UNSUPPORTED:
    case JOURNAL_CODEC_SEQUENCE: r->verdict = IMAGE_DAMAGED; break;
    case JOURNAL_CODEC_NO_SPACE: r->status = JOURNAL_NOMEM; return;
    }
    if (!whole) r->verdict = IMAGE_DAMAGED; /* also when it stops between two records */
}

void journal_recovery_load(journal_recovery *r)
{
    char parent[OS_PATH_MAX];
    bool memory = r->to == IMAGE_IN_MEMORY;
    (void)parent_of(r->path, parent);
    os_err e = os_dir_open(&r->dir, parent);
    if (e == OS_OK)
        e = os_file_open_at(&r->file, &r->dir, leaf_of(r->path),
                            (memory ? OS_OPEN_READ : OS_OPEN_RDWR) | OS_OPEN_NOFOLLOW | OS_OPEN_NONBLOCK);
    if (e == OS_E_NOENT && (os_dir_is_open(&r->dir) || memory)) return; /* IMAGE_ABSENT */
    os_stat st;
    if (e == OS_OK) e = os_file_stat(&r->file, &st);
    if (e == OS_OK && st.kind != OS_KIND_FILE) e = OS_E_INVAL;
    if (e == OS_OK) journal_recovery_read(r, st.size);
    else if (memory && e != OS_E_NOMEM) r->verdict = IMAGE_DAMAGED; /* nothing of it can be read */
    else fail(r, e);
}

/* text at to; returns its end. Admission bounded the path and the leaf, so
 * every name made here fits its buffer. */
static char *put(char *to, const char *text)
{
    size_t n = strlen(text);
    memcpy(to, text, n + 1);
    return to + n;
}

static void put_number(char *to, uint32_t value)
{
    char digits[11]; /* (P) 2^32 - 1 has ten */
    char *at = digits + sizeof digits - 1;
    *at = 0;
    do *--at = (char)('0' + value % 10); while (value /= 10);
    (void)put(to, at);
}

/* The new file *out gets these bytes, synced, or is closed. */
static os_err fill(os_file *out, const uint8_t *bytes, size_t n)
{
    os_err e = OS_OK;
    for (size_t at = 0, did = 0; e == OS_OK && at < n; at += did) {
        e = os_file_pwrite(out, bytes + at, n - at, at, &did);
        if (e == OS_OK && !did) e = OS_E_IO;
    }
    if (e == OS_OK) e = os_file_sync(out);
    if (e != OS_OK) os_file_close(out);
    return e;
}

/* A complete synced file under the working name, open in *out. A part of one
 * does not stay: on a full disk it would keep the last free bytes. */
static os_err write_whole(const os_dir *dir, const char *name, const uint8_t *bytes, size_t n, os_file *out)
{
    os_err e = os_file_open_at(out, dir, name, OS_OPEN_RDWR | OS_OPEN_CREATE | OS_OPEN_TRUNC | OS_OPEN_NOFOLLOW);
    if (e != OS_OK) return e;
    e = fill(out, bytes, n);
    if (e != OS_OK) (void)os_unlink_at(dir, name);
    return e;
}

/* Reads a copy's bytes to at. A copy that cannot be read is still reported,
 * by its name alone. */
static void read_copy(const journal_recovery *r, const char *leaf, uint8_t *to, aside *out)
{
    os_file f = OS_FILE_INIT;
    size_t at = 0;
    if (os_file_open_at(&f, &r->dir, leaf, OS_OPEN_READ | OS_OPEN_NOFOLLOW | OS_OPEN_NONBLOCK) != OS_OK) return;
    for (size_t got = 1; got && at < out->size; at += got)
        if (os_file_pread(&f, to + at, out->size - at, at, &got) != OS_OK) got = 0;
    os_file_close(&f);
    if (at == out->size) out->image = to;
}

static const char *unreported(const journal_recovery *r, uint32_t serial, char leaf[OS_NAME_MAX])
{
    put_number(put(put(leaf, leaf_of(r->path)), ".unreported-"), serial);
    return leaf;
}

/* Finds every copy whose report nobody took, and gives each the name it will
 * have: the next free "<journal>.damaged-N". The session owns the journal's
 * names, so a name seen free stays free. One entry more is for this image. */
static os_err find_copies(journal_recovery *r)
{
    char leaf[OS_NAME_MAX];
    os_stat st;
    size_t bytes = 0;
    uint32_t count = 0;
    os_err e;
    for (; (e = os_stat_at(&r->dir, unreported(r, count + 1, leaf), OS_STAT_NOFOLLOW, &st)) == OS_OK; count++)
        if (st.kind == OS_KIND_FILE && st.size < SIZE_MAX / 2 - bytes) bytes += (size_t)st.size;
    if (e != OS_E_NOENT) return e;
    if (!count && r->verdict != IMAGE_DAMAGED) return OS_OK;
    size_t align = _Alignof(max_align_t), stride = sizeof(aside) + strlen(r->path) + ASIDE_SUFFIX;
    if (base_arena_init(&r->aside_memory, (count + (size_t)1) * stride + bytes + align)) return OS_E_NOMEM;
    r->asides = base_arena_alloc(&r->aside_memory, (count + (size_t)1) * sizeof(aside), align);
    for (uint32_t i = 0, serial = 0; i <= count; i++) {
        char *name = base_arena_alloc(&r->aside_memory, strlen(r->path) + ASIDE_SUFFIX, 1);
        do {
            put_number(put(put(name, r->path), ".damaged-"), ++serial);
            e = os_stat_at(&r->dir, leaf_of(name), OS_STAT_NOFOLLOW, &st);
        } while (e == OS_OK);
        if (e != OS_E_NOENT) return e;
        r->asides[i] = (aside){.name = name};
        if (i == count || os_stat_at(&r->dir, unreported(r, i + 1, leaf), OS_STAT_NOFOLLOW, &st) != OS_OK ||
            st.kind != OS_KIND_FILE || !st.size || st.size > SIZE_MAX) continue;
        uint8_t *to = base_arena_alloc(&r->aside_memory, (size_t)st.size, 1);
        if (!to) continue; /* it grew: somebody else writes it */
        r->asides[i].size = (size_t)st.size;
        read_copy(r, leaf, to, &r->asides[i]);
        if (!r->asides[i].image) r->asides[i].size = 0;
    }
    r->aside_count = count;
    return OS_OK;
}

/* from gets the name to, which must be free. The session's lock covers all the
 * journal's names, so where the filesystem cannot check it in the same step, a
 * look before it is enough. */
static os_err move_free(const os_dir *dir, const char *from, const char *to)
{
    os_stat st;
    os_err e = os_rename_at(dir, from, dir, to, OS_RENAME_NOREPLACE);
    if (e != OS_E_NOTSUP) return e;
    e = os_stat_at(dir, to, OS_STAT_NOFOLLOW, &st);
    if (e == OS_E_NOENT) return os_rename_at(dir, from, dir, to, OS_RENAME_REPLACE);
    return e == OS_OK ? OS_E_EXIST : e;
}

/* from gets the first free name "<leaf><suffix>N", left in to. */
static os_err take_number(const os_dir *dir, const char *from, const char *leaf, const char *suffix,
                          char to[OS_NAME_MAX])
{
    os_err e = OS_E_EXIST;
    for (uint32_t n = 1; n && e == OS_E_EXIST; n++) {
        put_number(put(put(to, leaf), suffix), n);
        e = move_free(dir, from, to);
    }
    return e;
}

/* Do these bytes prove that the copy was never finished? A finished one is
 * whole records and ends sealed. */
static bool copy_is_unfinished(const uint8_t *p, size_t n)
{
    journal_preamble head;
    uint64_t sequence = 0;
    if (!n) return true;
    if (journal_preamble_decode(p, n, &head) != JOURNAL_CODEC_OK) return false;
    size_t at = JOURNAL_PREAMBLE_BYTES;
    for (journal_frame f; at < n; at += f.total_len) {
        uint64_t stream = at - JOURNAL_PREAMBLE_BYTES;
        if (journal_record_decode(p + at, n - at, stream, sequence + 1, &f) != JOURNAL_CODEC_OK)
            return tail_is_torn(p + at, n - at, stream, sequence + 1);
        if (f.type != JOURNAL_REC_PAD) sequence = f.sequence;
    }
    return journal_pad_length(at - JOURNAL_PREAMBLE_BYTES) != 0;
}

/* What cannot be read proves nothing. */
static bool file_is_unfinished(const os_dir *dir, const char *name)
{
    os_file f = OS_FILE_INIT;
    os_stat st;
    base_arena memory = {0};
    if (os_file_open_at(&f, dir, name, OS_OPEN_READ | OS_OPEN_NOFOLLOW | OS_OPEN_NONBLOCK) != OS_OK) return false;
    bool regular = os_file_stat(&f, &st) == OS_OK && st.kind == OS_KIND_FILE, yes = regular && !st.size;
    if (regular && st.size && st.size <= SIZE_MAX && !base_arena_init(&memory, (size_t)st.size)) {
        size_t n = (size_t)st.size, at = 0;
        uint8_t *bytes = base_arena_alloc(&memory, n, 1);
        for (size_t got = 1; got && at < n; at += got)
            if (os_file_pread(&f, bytes + at, n - at, at, &got) != OS_OK) got = 0;
        yes = at == n && copy_is_unfinished(bytes, n);
        base_arena_free(&memory);
    }
    os_file_close(&f);
    return yes;
}

os_err journal_copy_settle(const os_dir *dir, const char *leaf)
{
    char name[OS_NAME_MAX], kept[OS_NAME_MAX];
    os_stat st;
    journal_candidate_name(leaf, CANDIDATE_COPY, name);
    os_err e = os_stat_at(dir, name, OS_STAT_NOFOLLOW, &st);
    if (e != OS_OK) return e == OS_E_NOENT ? OS_OK : e;
    if (file_is_unfinished(dir, name)) return os_unlink_at(dir, name);
    return take_number(dir, name, leaf, ".unreported-", kept);
}

/* Keeps the whole image as an unreported copy, unless a start that died after
 * the copy has kept it already. */
static os_err set_aside(journal_recovery *r, const char *working)
{
    size_t n = r->aside_count;
    if (!n || r->asides[n - 1].size != r->size || memcmp(r->asides[n - 1].image, r->image, r->size)) {
        char leaf[OS_NAME_MAX];
        os_file copy = OS_FILE_INIT;
        os_err e = write_whole(&r->dir, working, r->image, r->size, &copy);
        os_file_close(&copy);
        if (e == OS_OK)
            e = move_free(&r->dir, working, unreported(r, (uint32_t)n + 1, leaf));
        if (e != OS_OK) return e;
        r->asides[n].image = r->image;
        r->asides[n].size = r->size;
        r->aside_count++;
    }
    return os_dir_sync(&r->dir);
}

/* Last one first, so that a stop part way leaves no gap in front of a copy
 * still to report. What fails here is reported again, also where a way back
 * has taken the promised name for another file meanwhile. */
void journal_recovery_reported(journal_recovery *r)
{
    char leaf[OS_NAME_MAX];
    if (r->to == IMAGE_IN_MEMORY) return; /* the image was reported under its own name */
    for (size_t i = r->aside_count; i-- > 0;)
        if (move_free(&r->dir, unreported(r, (uint32_t)i + 1, leaf), leaf_of(r->asides[i].name)) != OS_OK) return;
}

bool journal_has_name(const os_dir *dir, const char *name, const os_identity *id)
{
    os_stat st;
    return os_stat_at(dir, name, OS_STAT_NOFOLLOW, &st) == OS_OK && os_identity_equal(&st.id, id);
}

/* At a kill in front of the exchange the candidate is one more unreported
 * copy; after it, the image that had the name is. */
os_err journal_candidate_exchange(const os_dir *dir, const char *leaf, const os_identity *image,
                                  char kept[OS_NAME_MAX])
{
    char name[OS_NAME_MAX];
    journal_candidate_name(leaf, CANDIDATE_COPY, name);
    os_err e = take_number(dir, name, leaf, ".unreported-", kept);
    if (e == OS_OK) e = os_rename_at(dir, kept, dir, leaf, OS_RENAME_EXCHANGE);
    if (e != OS_OK && !journal_has_name(dir, leaf, image)) {
        if (journal_has_name(dir, kept, image)) (void)os_unlink_at(dir, kept);
        kept[0] = 0;
        return e;
    }
    if (take_number(dir, kept, leaf, ".damaged-", name) == OS_OK) (void)put(kept, name);
    return OS_OK;
}

/* What of the image is whole, or the head of an empty one, in place of file. */
static os_err new_image(journal_recovery *r, const char *working)
{
    uint8_t preamble[JOURNAL_PREAMBLE_BYTES];
    const uint8_t *bytes = r->image;
    size_t n = r->plan.prefix.valid_bytes;
    if (!n) {
        journal_preamble_encode(preamble, 0, 0);
        bytes = preamble;
        n = sizeof preamble;
    }
    os_err e = OS_OK;
    switch (r->to) {
    case IMAGE_ON_DISK:
        os_file_close(&r->file);
        e = write_whole(&r->dir, working, bytes, n, &r->file);
        if (e == OS_OK) e = os_rename_at(&r->dir, working, &r->dir, leaf_of(r->path), OS_RENAME_REPLACE);
        break;
    case IMAGE_IN_MEMORY:
        /* All of it is in bytes: the way back may replace the file, and knows
         * it for as long as it is open. */
        if (r->verdict == IMAGE_DAMAGED) os_file_close(&r->file);
        r->named = r->file;
        e = os_file_memory(&r->file);
        if (e != OS_OK && os_file_is_open(&r->named)) { /* perhaps for want of one descriptor */
            os_file_close(&r->named);
            e = os_file_memory(&r->file);
        }
        if (e == OS_OK) e = fill(&r->file, bytes, n);
        if (e == OS_E_NOSPC) e = OS_E_NOMEM; /* a machine that counts its memory strictly */
        break;
    }
    return e;
}

/* The disk is only looked at. A damaged image is reported where it is. */
static os_err settle_in_memory(journal_recovery *r)
{
    char parent[OS_PATH_MAX];
    (void)parent_of(r->path, parent);
    (void)os_dir_open(&r->home, parent); /* without it the writer has no name to go back to */
    if (r->verdict == IMAGE_DAMAGED) {
        if (base_arena_init(&r->aside_memory, sizeof(aside) + _Alignof(max_align_t))) return OS_E_NOMEM;
        r->asides = base_arena_alloc(&r->aside_memory, sizeof(aside), _Alignof(max_align_t));
        r->asides[0] = (aside){.name = r->path, .image = r->size ? r->image : NULL, .size = r->size};
        r->aside_count = 1;
    }
    return new_image(r, NULL);
}

void journal_recovery_settle(journal_recovery *r)
{
    char working[OS_NAME_MAX], parent[OS_PATH_MAX];
    if (r->to == IMAGE_IN_MEMORY) {
        os_err e = settle_in_memory(r);
        if (e != OS_OK) fail(r, e);
        return;
    }
    (void)put(put(working, leaf_of(r->path)), ".new");
    /* What a rotation or a start left that never got the name: the name holds
     * all of it (rotate.h). */
    (void)os_unlink_at(&r->dir, working);
    (void)parent_of(r->path, parent);
    os_err e = os_dir_open(&r->home, parent);
    if (e == OS_OK) e = journal_copy_settle(&r->dir, leaf_of(r->path));
    if (e == OS_OK) e = find_copies(r);
    switch (r->verdict) {
    case IMAGE_DAMAGED:
        if (e == OS_OK) e = set_aside(r, working);
        if (e == OS_OK) e = new_image(r, working);
        break;
    case IMAGE_ABSENT:
        if (e == OS_OK) e = new_image(r, working);
        break;
    case IMAGE_SOUND:
    case IMAGE_TORN: break; /* the UI cuts the tail when it adopts */
    }
    /* Also for an old name: an earlier start may have died before this. */
    if (e == OS_OK) e = os_dir_sync(&r->dir);
    if (e != OS_OK) fail(r, e);
}
