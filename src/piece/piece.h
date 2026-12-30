/* L1 piece: the editor's text store.
 *
 * MODEL. A text is a sequence of bytes, and every byte has a source coordinate:
 * an offset into ORIGINAL, the immutable text its tree was opened from (a
 * private copy, or a borrowed mapped view), or an offset into ADD, the tree's
 * append-only byte store. The description of a text is its coordinate sequence
 * cut into maximal runs of one store whose offsets rise by one (piece_span). It
 * is canonical: it does not depend on how the tree stores its runs.
 *
 * ADD COORDINATES. ADD offsets are logical and contiguous. The n bytes that
 * piece_replace or piece_capture appends occupy [a, a + n), with a the
 * piece_add_length before the call, which then becomes a + n. Only
 * piece_checkpoint_abort lowers it, back to its value at begin.
 *
 * OBJECTS AND THREADS. piece_tree: one buffer's live text and the core that
 * owns its storage; every call taking a piece_tree runs on the UI thread.
 * piece_snapshot: an immutable owned revision; any thread may read, retain and
 * release it, and it outlives its tree. piece_view: what the read calls take,
 * either a tree's live view (UI only; it follows every edit) or a snapshot's
 * view (valid while the snapshot is owned). piece_reserve: the process's spare
 * storage, one per process; only the UI creates, draws from and destroys it. No
 * path takes a lock, so the UI never waits for another thread:
 *  - while a tree is open, storage of a released snapshot queues on the tree
 *    and the UI drains it (piece_reclaim);
 *  - once a tree is closed, the thread that drops the last snapshot frees the
 *    storage, calls the backing's release and hands the extents to the reserve.
 *
 * ERRORS. Preconditions are ASSERTed (os.h): only a caller bug breaks them.
 * Results are returned only for what input or exhaustion produces:
 *  PIECE_ERR_NOMEM  base refused storage the call needs (see STORAGE).
 *  PIECE_ERR_RANGE  the result needs more than PIECE_MAX_HEIGHT branch levels.
 *    Reopening the saved text repacks it.
 * A call that returns an error has changed nothing observable: text,
 * description, ADD length, checkpoint, snapshot cache and every snapshot are as
 * they were.
 *
 * STORAGE. Tree nodes, snapshot headers and checkpoint restore points occupy
 * interchangeable 400 B slots in whole page extents, each owned by one tree's
 * core; text occupies ADD chunks and the private ORIGINAL copy. All of it comes
 * from src/base; nothing here calls malloc. A call that needs storage obtains
 * all of it before it changes anything, from the core and the reserve first and
 * from base for the exact remainder. With no release by another thread in
 * flight, PIECE_ERR_NOMEM means that base refused that remainder; while another
 * thread is releasing, an immediate retry may succeed. Nothing latches: the
 * next call tries afresh. A caller asks nothing before an edit; a compound
 * command runs under a checkpoint, whose abort cannot fail. After each
 * submitted command the UI calls piece_replenish, outside the input-to-submit
 * window, so the next ordinary command calls base only for new ADD chunks. */
#ifndef PIECE_PIECE_H
#define PIECE_PIECE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "os/os.h"

typedef enum piece_err {
    PIECE_OK = 0,
    PIECE_ERR_NOMEM,
    PIECE_ERR_RANGE
} piece_err;

/* (G) Most branch levels above the leaves: the last depth a 32-entry cursor
 * stack, leaf included, can index. An open needs at most 15 levels for any
 * length (P, 24 x 16^14 < UINT64_MAX <= 24 x 16^15). */
#define PIECE_MAX_HEIGHT 31u

typedef struct piece_reserve piece_reserve;
typedef struct piece_tree piece_tree;
typedef struct piece_snapshot piece_snapshot;
typedef struct piece_view piece_view;

/* ---- Coordinates -------------------------------------------------------- */

/* (G, 2^16) The chunk. Chunk k of a store is its bytes [k x PIECE_CHUNK, (k +
 * 1) x PIECE_CHUNK), the last possibly short. */
#define PIECE_CHUNK 65536u

/* A run of the description: len >= 1 bytes from coordinate src on. Bit 63 of
 * src selects ADD; the other bits are the offset in that store. */
typedef struct piece_span {
    uint64_t src;
    uint64_t len;
} piece_span;

#define PIECE_SPAN_ADD (UINT64_C(1) << 63)

/* (G) The largest text. It leaves bit 63 of an offset or a newline sum free for
 * a flag. */
#define PIECE_MAX_LENGTH (UINT64_C(1) << 60)

/* Newline counts carried beside a span: an optional parallel array for undo.
 * For a span [a, b) of one store, i = floor(a / PIECE_CHUNK) and j = floor((b -
 * 1) / PIECE_CHUNK) are its first and last occupied chunks. When i == j, head
 * counts the whole span and tail is 0. Otherwise head counts its part in chunk
 * i, tail its part in chunk j; whole chunks between them count from the store's
 * chunk totals. Each field is at most PIECE_CHUNK, or PIECE_NL_UNKNOWN when any
 * of its part is uncounted.
 * Provenance, a precondition of piece_replace_spans: a record is valid only for
 * the exact span piece_iter_next_span described it with on a view of the same
 * tree, or for the union piece_span_nl_join made of such records. A caller that
 * clips a span describes it again with end. ORIGINAL must be of the same
 * validated source generation. A record of an ADD span dies when an abort
 * lowers ADD below the span's end. */
typedef struct piece_span_nl {
    uint32_t head;
    uint32_t tail;
} piece_span_nl;

#define PIECE_NL_UNKNOWN UINT32_MAX

/* Joins the records for two source-adjacent spans, in source order: the result
 * describes {left.src, left.len + right.len}. Both records must have the
 * provenance above for the same tree and source generation. An unknown
 * contribution makes that edge unknown. Pure and O(1).
 * ASSERT: both spans are nonempty, adjacent and in the same store. */
piece_span_nl piece_span_nl_join(piece_span left, piece_span_nl left_nl,
                                 piece_span right, piece_span_nl right_nl);

/* A mapped ORIGINAL: the view's bytes, its fault registration and the lifetime
 * of the mapping that owns both (os.h, mapped-file fault service). acquire adds
 * one owner and release drops one; either may run on any thread, and the last
 * release retires the fault id and unmaps. After a fault the bytes read zero
 * from the faulting page on: a reader that must trust mapped bytes calls
 * os_fault_poll on `fault` once, after the last load its result depends on, and
 * requires epoch 0. One poll suffices because an epoch never decreases. */
typedef struct piece_backing {
    const uint8_t *bytes;
    size_t len;
    os_fault_id fault;
    void *ctx;
    void (*acquire)(void *ctx);
    void (*release)(void *ctx);
} piece_backing;

/* Checks the live identity of this mapped backing; true means a verified match.
 * It runs on the calling thread, changes neither piece nor its owners, and does
 * not wait. The caller keeps ctx alive until the borrowing operation ends. */
typedef bool (*piece_validate_fn)(void *ctx, const piece_backing *backing);

/* ---- Reserve and trees -------------------------------------------------- */

/* The process reserve: whole free page extents that any tree may draw.
 * PIECE_ERR_NOMEM.
 * ASSERT: out != NULL. */
piece_err piece_reserve_create(piece_reserve **out);
/* Returns every extent to base. ASSERT: every tree opened on r is closed and
 * every snapshot of them released. */
void piece_reserve_destroy(piece_reserve *r);

/* Opens a tree over a private copy of bytes[0, n): ORIGINAL = those bytes, ADD
 * empty, text = ORIGINAL. The caller may free bytes on return. O(n).
 * PIECE_ERR_NOMEM.
 * ASSERT: r, out != NULL; bytes != NULL when n > 0; n <= PIECE_MAX_LENGTH. */
piece_err piece_open_copy(piece_reserve *r, const uint8_t *bytes, size_t n,
                          piece_tree **out);
/* Opens a tree over b's view without copying or reading it: ORIGINAL =
 * b->bytes[0, b->len). The tree copies *b and acquires one owner, which it
 * releases when its last owner (tree or snapshot) dies, on that thread; the
 * caller keeps its own. O(b->len / PIECE_CHUNK). PIECE_ERR_NOMEM.
 * ASSERT: r, b, out, b->bytes, acquire, release != NULL; b->fault is an issued
 * id; 0 < b->len <= PIECE_MAX_LENGTH. */
piece_err piece_open_mapped(piece_reserve *r, const piece_backing *b,
                            piece_tree **out);
/* Ends the tree: its live view and every iterator over it die. Snapshots live
 * on; each owns the text it shows. ASSERT: no checkpoint is open. */
void piece_close(piece_tree *t);

/* The tree's live view: the current text, UI only. The pointer is fixed
 * until close; what it shows follows every edit. */
const piece_view *piece_tree_view(const piece_tree *t);
/* Length of the tree's ADD store: the coordinate the next appended byte takes.
 * O(1). */
uint64_t piece_add_length(const piece_tree *t);

/* ---- Reading ------------------------------------------------------------ */

/* Every read is total on its view: no allocation, no error, no write to any
 * shared state, so readers on several threads never contend. Reading mapped
 * bytes may fault them in. h is the tree's number of branch levels. */

uint64_t piece_length(const piece_view *v); /* O(1) */
/* O(h). ASSERT: off < piece_length(v). */
uint8_t piece_byte_at(const piece_view *v, uint64_t off);
/* The mapped ORIGINAL's backing, or NULL when ORIGINAL is a private copy.
 * The pointer is valid while v is; a reader that needs the mapping beyond
 * that copies the struct and calls acquire. O(1). */
const piece_backing *piece_view_backing(const piece_view *v);

/* Caller-allocated cursor; the words are private. Size (P): view, position and
 * revision (3 words), one node pointer per level, leaves included, one child
 * index byte per level, and the current run's pointer and remaining length (2
 * words). */
#define PIECE_ITER_WORDS (3u + (PIECE_MAX_HEIGHT + 1u) + (PIECE_MAX_HEIGHT + 1u) / 8u + 2u)
typedef struct piece_iter {
    uint64_t priv[PIECE_ITER_WORDS];
} piece_iter;

/* Binds it to v at off. An iterator over a live view reads the revision
 * current at its last init or seek: an edit of the tree ends that revision,
 * and next or next_span before the following seek is an ASSERT. An iterator
 * over a snapshot view lives while the snapshot is owned. O(h).
 * ASSERT: off <= piece_length(v). */
void piece_iter_init(piece_iter *it, const piece_view *v, uint64_t off);
/* Repositions on the view's current revision. O(h).
 * ASSERT: off <= piece_length(view). */
void piece_iter_seek(piece_iter *it, uint64_t off);
/* Points *p at the next run of bytes and returns its length n >= 1, or returns
 * 0 at the end. Runs concatenate to the text from the position on; each lies
 * inside one span of the description and may have any length. The bytes live as
 * long as the iterator's revision. Amortised O(1) per run. */
size_t piece_iter_next(piece_iter *it, const uint8_t **p);
/* Stores in *out the part before end of the description's span that holds the
 * position, and steps past it; returns false when the position is at end or at
 * the text's end. Successive spans are never mergeable, except that the last
 * one is cut at end. With nl == NULL it reads no text byte, so describing a
 * mapped range faults nothing in; with nl it also stores the span's counts
 * (piece_span_nl), reading at most PIECE_CHUNK / 2 mapped bytes per span end.
 * O(descriptors the span covers).
 * ASSERT: out != NULL. */
bool piece_iter_next_span(piece_iter *it, uint64_t end, piece_span *out,
                          piece_span_nl *nl);

/* ---- Editing ------------------------------------------------------------ */

/* Every edit is atomic: it returns PIECE_OK with the edit made, or an error
 * with nothing changed. The empty edit (del == 0 and nothing inserted) changes
 * nothing and returns PIECE_OK. Any other successful replace ends the live
 * view's revision (live iterators need a seek) and invalidates the snapshot
 * cache; snapshots are unaffected. An edit reads mapped text only to count
 * newlines where it cuts: at most 2 x 32,768 = 65,536 B (P, the shorter half of
 * each of two cut chunks), and none of what it inserts. */

/* Replaces [off, off + del) with a copy of bytes[0, n). The bytes are appended
 * to ADD at [a, a + n), a = piece_add_length(t). del == 0 inserts, n == 0
 * deletes. bytes must not point into this tree's storage (not checked): use
 * piece_replace_spans for text that is already in the tree. O(h + n) plus
 * releasing the removed nodes.
 * PIECE_ERR_NOMEM; PIECE_ERR_RANGE.
 * ASSERT: off <= length, del <= length - off, bytes != NULL when n > 0, length
 * - del + n <= PIECE_MAX_LENGTH. */
piece_err piece_replace(piece_tree *t, uint64_t off, uint64_t del,
                        const uint8_t *bytes, size_t n);

/* Replaces [off, off + del) with the bytes that spans[0, count) name, by
 * reference: no byte of the inserted source is copied and no mapped byte of it
 * is read. nl is NULL or the count records of the spans (piece_span_nl; its
 * provenance rule is a precondition of this call). A mapped part without a
 * known count goes in unknown and is eligible for piece_lines_resolve at once;
 * private storage is always counted. The sanitizer lanes recount each known
 * record; the shipped build does not check them. A span is valid for t when it
 * lies inside ORIGINAL, or inside ADD below piece_add_length(t) and came from t
 * (described from t's live view or a snapshot of t, returned by piece_capture,
 * or the coordinates of a piece_replace) with no checkpoint abort since that
 * lowered the ADD length below its end. The bounds are ASSERTed; the origin
 * cannot be checked: an ADD span from an aborted checkpoint that lies below the
 * regrown ADD length names other bytes, and passing it is a caller bug. ADD
 * does not grow. O(h) per boundary plus O(descriptors inserted).
 * PIECE_ERR_NOMEM; PIECE_ERR_RANGE.
 * ASSERT: off <= length, del <= length - off, spans != NULL when count > 0,
 * every span has len >= 1 and lies inside its store, and length - del plus the
 * spans' lengths is at most PIECE_MAX_LENGTH. */
piece_err piece_replace_spans(piece_tree *t, uint64_t off, uint64_t del,
                              const piece_span *spans, const piece_span_nl *nl,
                              size_t count);

/* Appends a copy of text[off, off + len) to ADD and stores its coordinates in
 * *out, {PIECE_SPAN_ADD | a, len}; the text is unchanged and live iterators
 * stay valid. This is how undo captures a literal that piece_replace_spans
 * reinserts later. For mapped bytes, validate with the backing's fault id
 * around the call. O(h + len). PIECE_ERR_NOMEM.
 * ASSERT: len >= 1, off + len <= length, out != NULL. */
piece_err piece_capture(piece_tree *t, uint64_t off, uint64_t len,
                        piece_span *out);

/* ---- Snapshots ---------------------------------------------------------- */

/* Takes an owned, immutable snapshot of the current text and stores it in *out.
 * It pins the current text, ORIGINAL and the ADD prefix [0,
 * piece_add_length(t)) at the instant of the take. A snapshot taken while a
 * checkpoint is open is provisional: release every ownership of it before
 * aborting that checkpoint; commit makes the surviving ones ordinary. Snapshots
 * taken before begin are ordinary.
 * Repeated takes of an unchanged text share one header, so they claim nothing.
 * PIECE_ERR_NOMEM, with *out NULL. O(1): no node is copied. Live iterators stay
 * valid. ASSERT: out != NULL. */
piece_err piece_snapshot_take(piece_tree *t, piece_snapshot **out);
/* Adds an owner and returns s. Any thread, O(1), claims nothing. ASSERT: s is
 * owned. */
piece_snapshot *piece_snapshot_retain(piece_snapshot *s);
/* Drops one owner, exactly once per owner. Any thread, O(1). The last
 * release of an open tree's snapshot queues its exclusive storage for
 * piece_reclaim; after close it returns that storage itself. */
void piece_snapshot_release(piece_snapshot *s);
/* The snapshot's view, valid while s is owned. O(1). */
const piece_view *piece_snapshot_view(const piece_snapshot *s);

typedef enum piece_read_result {
    PIECE_READ_OK, PIECE_READ_RANGE, PIECE_READ_CONFLICT
} piece_read_result;

/* Copies the next slice of span, starting at byte skip within the span. s is an
 * owned snapshot. The caller guarantees that span belongs to s's tree and to
 * its ORIGINAL generation or ADD checkpoint lineage. Any byte of ORIGINAL or of
 * the ADD prefix s pinned can be read, including bytes absent from the
 * snapshot's text.
 * The whole span is checked before anything is copied: PIECE_READ_RANGE when it
 * is empty or leaves the store, when skip > len, or when capacity is 0 before
 * the end. At skip == len it returns OK with *written = 0. Otherwise it copies
 * at least one byte, at most capacity and never past a chunk end, and stores
 * the count in *written; advance skip by it.
 * A nonempty slice of a mapped ORIGINAL requires validate. After copying, OK
 * needs validate(ctx, backing) true and the backing's fault poll pristine; else
 * PIECE_READ_CONFLICT. ADD, private ORIGINAL and the end position need neither.
 * On either error *written = 0. RANGE leaves dst untouched. On CONFLICT dst may
 * have been overwritten and must be discarded. The caller must also validate
 * the enclosing operation before publishing any result that depends on mapped
 * reads.
 * Any thread that holds s may call; validate must be suitable for that thread,
 * and allocation-free on the typing path. Outputs are disjoint from each other
 * and from the stores. NULL dst is allowed at zero capacity. Allocates
 * nothing. */
piece_read_result piece_snapshot_read_span(const piece_snapshot *s,
                                           piece_span span, uint64_t skip,
                                           uint8_t *dst, size_t capacity,
                                           size_t *written,
                                           piece_validate_fn validate, void *ctx);

/* ---- Checkpoint --------------------------------------------------------- */

/* One atomic group of edits per tree, at most one open. Snapshots and spans
 * obtained before begin stay valid across commit and abort.
 * Begin records the current text and ADD length as the point abort returns to.
 * Commit keeps the current text and ADD and makes the checkpoint's provisional
 * snapshots ordinary. O(1). PIECE_ERR_NOMEM.
 * ASSERT: no checkpoint is open. */
piece_err piece_checkpoint_begin(piece_tree *t);
/* Allocates nothing; cannot fail; O(1). ASSERT: a checkpoint is open. */
void piece_checkpoint_commit(piece_tree *t);
/* Restores the text, description and ADD length of begin, ends the live view's
 * revision and closes the checkpoint. ADD spans that end above the restored
 * length must not be used again. O(1), allocates nothing and cannot fail.
 * ASSERT: a checkpoint is open and none of its provisional snapshots is
 * live. */
void piece_checkpoint_abort(piece_tree *t);

/* ---- Maintenance (UI, outside the input-to-submit window) --------------- */

/* Post-submit top-up: brings the free slots t's next command can draw without
 * base to W(h) = 1 + (4h + 3) + (2 min(PIECE_MAX_HEIGHT, h + 1) + 3) + 1 (P:
 * checkpoint begin, a deletion, a one-chunk insertion, a take; W(0) = 10, W(31)
 * = 194), then returns whole free extents above that target to base. Call it
 * after every submitted command, after open, and on switching the active tree.
 * PIECE_ERR_NOMEM when base refused; the caller may ignore it, since every
 * command obtains its own storage. The text, snapshots and checkpoint are
 * unchanged. */
piece_err piece_replenish(piece_tree *t);
/* Reclaims the storage of released snapshots queued on t. Performs at most
 * budget steps, each dropping one reference to a slot or chunk, and returns
 * whole empty extents to the reserve; true while queued work remains. budget 0
 * only asks. Allocates nothing. Skipping it costs latency, never a refused
 * edit: an edit drains the queue itself before it reports PIECE_ERR_NOMEM, and
 * close drains the rest. piece_lines_resolve never drains it, so the
 * post-submit order is piece_reclaim, piece_lines_resolve, piece_replenish. */
bool piece_reclaim(piece_tree *t, size_t budget);

/* ---- Lines --------------------------------------------------------------- */

/* A line break is '\n'. Lines are numbered from 0: a text with k newlines has k
 * + 1 lines, line i > 0 starts one past the i-th newline, and a text ending in
 * '\n' ends with an empty line that starts at its length.
 *
 * KNOWLEDGE. Private storage (ADD, and a private-copy ORIGINAL) is always
 * counted, so a private-copy tree always answers exactly. Mapped ORIGINAL
 * starts unknown: a worker counts its chunks (piece_lines_count), the UI adopts
 * the counts (piece_lines_adopt) and piece_lines_resolve writes them into the
 * tree. An edit never blocks on an unknown count, and an edit, undo or redo
 * keeps every known count known. An exact answer is the true count. Once every
 * chunk of a trusted backing is adopted and piece_lines_resolve reports no work
 * left, every query on the live view, and on snapshots taken after that, is
 * exact. A snapshot's answers do not change while its backing is trusted.
 *
 * READS OF MAPPED TEXT (P, per call). An edit: at most 65,536 B (see Editing).
 * piece_iter_next_span with nl: at most 32,768 B per span end inside a counted
 * chunk. A query: at most PIECE_CHUNK. piece_lines_resolve: at most PIECE_CHUNK
 * per entry that is a part of a chunk.
 *
 * FAULTS. Every scan of mapped bytes ends with one poll of the backing's fault
 * id, after every load the result depends on; the result counts only when the
 * poll reports epoch 0. Otherwise a query answers inexact with lower bound 0
 * (line 0 excepted), and a cut or a resolve leaves its entry unknown. Exactness
 * is promised for a trusted backing only: after a fault the file's owner
 * reloads onto a fresh backing, and an overwrite that raises no fault is found
 * by the owner's validation. */

/* Rank: newlines in [0, off). True when *count is exact. False when text before
 * off is uncounted or a poll failed: *count is then a lower bound, the counted
 * part, or 0 after a failed poll. Scans at most PIECE_CHUNK bytes. O(h).
 * ASSERT: off <= piece_length(v), count != NULL. */
bool piece_lines_before(const piece_view *v, uint64_t off, uint64_t *count);

/* Select: the start of line `line` in *off, and in *before the newlines in [0,
 * *off). Past the last line, *off = piece_length(v) and *before is the total.
 * True when *off is exact. False when uncounted text before the line's start
 * blocks the search: *off is where that text starts, *before the exact count
 * before it (less than line), and the line starts after *off. After a failed
 * poll: false with *off = *before = 0; line 0 is always (0, 0, true). Scans at
 * most PIECE_CHUNK bytes. O(h). ASSERT: off, before != NULL. */
bool piece_lines_start(const piece_view *v, uint64_t line, uint64_t *off,
                       uint64_t *before);

/* Counts the newlines of chunks [first, first + n) of b into counts[0, n), then
 * polls b->fault once; false, counts to be discarded, unless it reports epoch
 * 0. Any thread while the caller owns a backing reference; touches no tree,
 * allocates nothing, reads at most n x PIECE_CHUNK bytes. ASSERT: b, counts !=
 * NULL; first + n <= ceil(b->len / PIECE_CHUNK). */
bool piece_lines_count(const piece_backing *b, uint64_t first,
                       uint32_t *counts, size_t n);

/* Stores a batch that piece_lines_count produced on the backing whose fault id
 * is source in t's chunk table. Returns false and stores nothing when source is
 * not t's backing (a batch for a closed or reloaded buffer), when a poll of it
 * fails or reports a nonzero epoch, or when a count disagrees with one the
 * table holds (the source changed). Changes no answer until
 * piece_lines_resolve. UI only, O(n), allocates nothing.
 * ASSERT: ORIGINAL is mapped; first + n <= its chunk count; each count is at
 * most its chunk's length. */
bool piece_lines_adopt(piece_tree *t, os_fault_id source, uint64_t first,
                       const uint32_t *counts, size_t n);

/* Writes adopted counts into the live tree, in document order from where the
 * last call stopped. Snapshots keep their answers. One call enters at most
 * budget nodes and updates at most 16 children's reference counts per copied
 * branch, so it touches at most 17 x budget nodes (P, the branch fanout is 16).
 * It copies the nodes a snapshot shares: from the core's free slots, the
 * reserve and base, never from the retirement queue, so run piece_reclaim first
 * and piece_replenish after. When a copy cannot be funded the call stops there:
 * PIECE_OK if it wrote something before, else PIECE_ERR_NOMEM, which changes
 * nothing and can be retried.
 * *more is false when no work remains for the current text and table; a later
 * adoption can make more. With text and table unchanged and storage granted, a
 * call with budget >= h + 1 either reports *more false or makes progress. Any
 * successful live edit, any abort, and an adoption that adds a chunk restart
 * the walk. Live iterators may need a seek afterwards; the text is unchanged.
 * UI only, outside the input-to-submit window. ASSERT: more != NULL. */
piece_err piece_lines_resolve(piece_tree *t, size_t budget, bool *more);

#endif
