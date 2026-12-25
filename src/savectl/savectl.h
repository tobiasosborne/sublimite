#ifndef SAVECTL_SAVECTL_H
#define SAVECTL_SAVECTL_H

#include <stdbool.h>
#include <stdint.h>
#include "file/file.h"
#include "journal/journal.h"
#include "os/os.h"
#include "piece/piece.h"
#include "work/work.h"

typedef struct savectl savectl;
struct file;
struct journal;

/* A cutoff is the saver's last complete published edit boundary at admission.
 * S is its immutable text snapshot. An image-local boundary is a complete
 * command position meaningful only in the journal image that assigned its
 * sequence. Lowercase s denotes that position for S, qualified by its image.
 * Sealed joining means the next edit cannot join an undo group across the
 * cutoff. The saver can therefore recognize a reachable undo back to S.
 *
 * H is the generation supplying the saver's prior source bytes. G is the
 * displaced generation whose named source the destination rename would
 * replace. Either can be absent, and Save As can give them different keys.
 * An embargo requires all later restores from G to be recorded as literal
 * bytes, including undo and redo. It survives cancellation and reopening.
 * A peer fence is the session owner's reservation on changes to which
 * live buffers, closed-kept buffers and recovered drafts depend on G.
 * The session checks every admission, reopen, import, rebind, eviction
 * and Save As against it. Before permitting rename it establishes that
 * every other dependent has durable literal text and an independent
 * suffix. Hold the fence through actual target publication, including
 * uncertain rename. Independent edits continue. An unavailable owner
 * defers displacement. A generation is the journal key for one source.
 *
 * A witness identifies the synced output by its held file descriptor's
 * volume, inode words, length and CRC32C over the whole text. A binding
 * is the intended canonical path and full tagged expectation of absence
 * or presence with stat. A failed stat is an error. A token names an
 * admitted save of this buffer. Its PREPARED record carries the witness,
 * expected destination and cutoff. Only its barrier permits rename.
 * The installed declaration describes that same fd after rename.
 * Append it before FINISHED. A complete FINISHED supplies an origin
 * candidate. Adopt the saved association only with the verified binding,
 * live and in recovery. Recheck the fd/path before issue and adoption.
 * Report SAVED only on verified durable finish. A complete FINISHED
 * whose installed file is missing or foreign at verification consumes
 * the token. Enter IDLE_CHANGED with saved_id zero and report SAVE_FAILED
 * with CHANGED immediately. Request conflict protection on entry as for
 * an idle detection. FINISHED was the sole terminal.
 *
 * A checkpoint pins published text at its BEGIN. Its typed literals
 * and optional final TARGET describe recoverable text and binding at
 * the covered boundary. Its COMMIT makes that operation visible. A
 * covering barrier is a DURABLE result on the original sync request
 * whose credited position reaches the required file end in its epoch.
 * Journal matches the pinned inode and submitted end internally.
 * Keep and conflict detection use this checkpoint with distinct TARGET
 * expectations, followed by a covering barrier. A cancelled save needs
 * reconciled namespace and an independently usable prior or checkpoint
 * representation, then appended CANCELLED and its barrier. It cannot
 * install the requested saved id. A later command or metadata decision
 * survives any of these cutoffs.
 *
 * IDLE_CLEAN permits ordinary save and IDLE_CHANGED offers Keep or
 * reload. CLEAN means no classified external change: no conflict, not
 * "saved". A cancelled Save As whose name another program took ends
 * there when the buffer's own file is untouched (A38 a), with the saved
 * ID as it was, SAVE_FAILED and CHANGED; native_error is OS_E_EXIST when
 * the name was expected to be free. RELOADING acquires
 * a replacement source. PREPARING secures the temp, peers and PREPARED.
 * WRITING publishes the target. DIRSYNC_RETRY owns an installed target
 * awaiting only its directory barrier. VERIFYING_FD compares the path
 * with the held descriptor. FINISHING owns the verified candidate and
 * drives its publication.
 * RECOVERY_PENDING retains a possible or complete prepare pending
 * cancellation, with a variant for a classified change. CONFLICT_CANCEL
 * revokes finish after a post-rename mismatch and secures dirty text.
 * Logical close refuses new requests while settling admitted effects.
 */
typedef enum savectl_phase {
    SAVECTL_IDLE_CLEAN, SAVECTL_IDLE_CHANGED, SAVECTL_RELOADING,
    SAVECTL_PREPARING, SAVECTL_WRITING, SAVECTL_VERIFYING_FD,
    SAVECTL_DIRSYNC_RETRY, SAVECTL_FINISHING,
    SAVECTL_RECOVERY_PENDING_CLEAN, SAVECTL_RECOVERY_PENDING_CHANGED,
    SAVECTL_CONFLICT_CANCEL
} savectl_phase;
typedef enum savectl_closing {
    SAVECTL_OPEN, SAVECTL_CLOSE_PENDING
} savectl_closing;
typedef enum savectl_err {
    SAVECTL_OK, SAVECTL_BUSY, SAVECTL_CLOSED, SAVECTL_CHANGED,
    SAVECTL_SOURCE, SAVECTL_NOMEM, SAVECTL_LIMIT, SAVECTL_UNSUPPORTED,
    SAVECTL_FILE_IO, SAVECTL_JOURNAL_IO
} savectl_err;
typedef enum savectl_outcome {
    SAVECTL_NO_SAVE, SAVECTL_ADMITTED, SAVECTL_SAVED, SAVECTL_CANCELLED,
    SAVECTL_SAVE_FAILED
} savectl_outcome;
typedef enum savectl_origin {
    SAVECTL_CONTROLLER, SAVECTL_FILE, SAVECTL_JOURNAL
} savectl_origin;

/* The status presenter uses error to distinguish readiness, closed
 * admission, changed destination, unverifiable source, refused memory,
 * exhausted limits, unsupported operations and service I/O. Diagnostics
 * use origin to decode the active service's exact code. native_error is
 * the OS error captured at that failure, or zero if none was supplied.
 * A controller-origin diagnostic has service_error zero. */
typedef struct savectl_failure {
    savectl_err error;
    savectl_origin origin;
    int service_error; /* The origin says which service's code this is. */
    int native_error;
} savectl_failure;
typedef struct savectl_model {
    savectl_phase phase;
    savectl_closing closing;
    uint64_t current_id, saved_id, request_id;
    bool dirty;
    savectl_outcome outcome;
    savectl_failure failure;
} savectl_model;

/* The session owns generation membership. ctx identifies the saver.
 * checkpoint requests a by-value checkpoint of the saver's current published
 * boundary, with the supplied TARGET and matching saved association. Return
 * one owned journal request on success. Use the validator of the pinned
 * backing for mapped reads. The session's peer policy must establish that no
 * unprotected dependent can lose its source through displacement. It may
 * refuse admission when another owner depends on the displaced generation. A
 * session admitting that displacement secures durable independent peer
 * coverage and suffixes under the fence.
 *
 * Capture associates the caller's existing destination claim with the
 * admitted token before yielding. On refusal before capture the caller
 * unwinds the intake claim. After temp sync and before PREPARED, fence
 * atomically extends this claim to incoming, the volume and both inode words
 * of the prepared fd. Compare live owners, acquisitions about to publish and
 * competing claims. Refuse an intersecting held reservation without waiting
 * on its holder. Each subsequent call checks the same claim. Return BUSY
 * while an eligible dependency progresses. Before OK, fund the eventual
 * index publication and secure required coverage. Serialize callbacks with
 * affected membership publications. Independent typing continues.
 *
 * Invoke release_fence exactly once per admitted token at definitive
 * settlement, including a definite failure before the first fence call.
 * Serialize release with final model publication before new admission. The
 * callback applies the indicated index action before dropping the matching
 * claim. A possible append, uncertain rename, pending barrier or obligatory
 * conflict checkpoint keeps the claim. A complete FINISHED with failed
 * verification reports its outcome immediately; release follows durable
 * conflict protection.
 *
 * PRIOR leaves the prior destination ownership in place on definitive pre-
 * prepare failure or durable cancellation on the prior branch. INSTALLED
 * transfers the reserved destination to the saver on verified durable
 * FINISHED. Its key and full fd stat identify that same installed
 * generation. Publish the new claim, release the superseded one and
 * reconcile any still-displaced bindings together. FOREIGN withdraws
 * authority relying on a disproved destination and preserves independently
 * verified claims and recoverable text. It applies to a classified foreign
 * destination on definitive failure or protected cancellation, including
 * conflict protection after a complete FINISHED. A Save As onto a taken
 * name is FOREIGN also when the buffer itself ends IDLE_CLEAN. Classify the destination
 * itself: a conflict solely on the saver's old source during Save As does
 * not disprove the destination. The three outcomes correspond to retaining,
 * transferring and withdrawing ownership. */
typedef enum savectl_destination_result {
    SAVECTL_PRIOR, SAVECTL_INSTALLED, SAVECTL_FOREIGN
} savectl_destination_result;
typedef struct savectl_settlement {
    savectl_destination_result result;
    struct { uint64_t key; os_stat stat; } installed; /* INSTALLED only */
} savectl_settlement;
typedef struct savectl_session {
    void *ctx;
    savectl_err (*checkpoint)(void *ctx, const journal_target *target,
                              journal_request **out);
    savectl_err (*fence)(void *ctx, uint64_t token, os_identity incoming);
    void (*release_fence)(void *ctx, uint64_t token,
                          savectl_settlement settlement);
} savectl_session;
/* Restart input: the selected open PREPARED, if any, and its matching
 * cutoff, taken by the controller on a successful create. */
typedef struct savectl_recovery {
    const journal_target *intended;
    const journal_save *prepared;
    journal_cutoff *pending;
} savectl_recovery;
typedef struct savectl_options {
    savectl_session session;
    work_pool *pool;
    piece_reserve *reserve;
    struct journal *log;
    file_source *source;
    const file_target *binding;
    uint64_t buffer_id, current_id, saved_id;
    const savectl_recovery *recovery;    /* NULL for a fresh open */
} savectl_options;
typedef struct savectl_request {
    piece_snapshot *snapshot;
    const file_target *destination;
    uint64_t displaced_key; /* The session resolves G for this destination. */
    uint64_t content_id;
} savectl_request;
typedef struct savectl_reload_result {
    piece_tree *tree;
    struct file *source;
} savectl_reload_result;

/* The UI owner makes every call. Required pointers, live objects and the
 * calling thread are caller invariants checked by ASSERT. The shared pool,
 * reserve and required session journal outlive the controller and its work.
 * The source can be NULL for private text and the binding for untitled text.
 * Inputs are borrowed unless the call explicitly transfers ownership on
 * success. Accepted operations retain the pins and
 * wire-slice storage they need until physical completion. A refusal leaves
 * outputs and ownership unchanged. All UI calls do bounded control work.
 *
 * file_target is a borrowed path/expectation value. Copy it into controller
 * storage on successful create, save admission or rebase. A null binding
 * represents untitled or detached text. The session preserves the intended
 * former target when needed. A named absent target carries its canonical
 * name and FILE_ABSENT. Resolve the parent and validate the leaf for a new
 * name. Refuse an overlong name or failed observation with its diagnosis.
 * Observe new targets using file_expectation_observe_path/at. Recheck the
 * accepted expectation for a bound name; an observation by itself grants no
 * authority to overwrite a changed target. target_identity borrows the
 * accepted file_expectation until the next controller call and returns NULL
 * when unbound.
 *
 * source is the nullable owned-backing type file_source. The caller lends
 * its reference; create retains it on success. An acquisition owner gets its
 * reference through file_source_acquire. Release the controller's reference
 * after its borrowers retire. An acquisition or watch owner retains its own
 * struct file storage. Private text can use the temp core with no opened
 * source. savectl_take_reload still transfers the acquired tree and file to
 * the UI for installation.
 *
 * NULL recovery starts a fresh open controller in IDLE_CLEAN. On recovery
 * copy the effective TARGET, any selected PREPARED and their referenced
 * bytes. Take its matching cutoff on successful create. Before admission
 * compare a fresh full file observation with the selected wire expectation
 * and verified origin. Supply a binding only with its real full expectation.
 * Distinguish intentional absence/untitled from a missing expected file.
 * Preserve a mismatching intended TARGET. Accept a verified saved ID only
 * together with its matching binding. Idle foreign/missing enters
 * IDLE_CHANGED and requests protection before save. Observation failure
 * retains the staged draft and diagnosis for retry; unresolved text remains
 * evidence-only.
 *
 * With an open prepare, reinstall the session reservation before enabling
 * opens or saves. Reconcile the old expectation, installed whole-file
 * witness and namespace under it. Prior enters recovery-pending
 * cancellation. Foreign enters changed protection/cancellation. A matched
 * installed candidate requires file_temp_recover custody, target-parent
 * barrier and fresh verification before FINISHING. Reuse the original token,
 * position and installed key. Failure preserves the obligation. Recovery
 * authorizes no second rename. A selected complete FINISHED has no open
 * token. Settle the recovered transaction using the staged unlogged tree
 * when needed, then construct edit with reconciled IDs. Its new history has
 * no pre-crash edit bookmark.
 *
 * Edit IDs start at 1 (G, first nonzero identity per edit). A saved ID of
 * 0 means unknown (G, edit's reserved ID). Create can report BUSY during
 * prior recovery, SOURCE for missing validation, NOMEM or LIMIT. */
savectl_err savectl_create(savectl **out, const savectl_options *options);

/* The caller's duty after every edit: publish the committed revision here,
 * also when undo restores a previous ID. Dirty, the admission of a save and
 * the text a checkpoint is asked for all rest on it, and it invalidates older
 * reload results. No I/O. */
void savectl_content_identity(savectl *s, uint64_t current_id);

/* The model is a value copy. Dirty means saved_id is zero or differs from
 * current_id. Outcome belongs to the latest admitted request_id, the
 * capture token for this buffer. NO_SAVE precedes admission. ADMITTED
 * retains an open request, SAVED reports verified durable finish and
 * CANCELLED reports durable cancellation. SAVE_FAILED carries the
 * failure diagnosis, also for the settled Save As onto a taken name.
 * Deletion of the bound file makes the saved ID unknown (A38 b), and a file
 * that appears under the name later does not bring it back. After any other
 * external change a buffer that still equals its saved text keeps the ID,
 * so that it can be reloaded silently (A28). An ambiguous effect still owns its cutoff. Failure
 * describes the most recent operation failure, including asynchronous I/O.
 * On failed verification of a complete FINISHED, publish SAVE_FAILED
 * with CHANGED on entry to IDLE_CHANGED. Checkpoint progress and its
 * settlement leave this outcome and error in place. If protection fails,
 * origin, service_error and native_error identify the retry cause.
 * target_identity borrows the binding expectation until the next controller
 * call. An unbound target returns NULL. Tick owns the installed declaration,
 * token and FINISHED append. The host observes the request through this model. */
savectl_model savectl_get_model(const savectl *s);
const file_expectation *savectl_target_identity(const savectl *s);

/* Admit only from open IDLE_CLEAN with a validated destination and
 * matching published snapshot and content ID. In one UI transition
 * reserve all resources, pass the destination byte length to
 * journal_capture to pin s and embargo G,
 * receive s, H, token and new key in journal_capture_info and the owned
 * cutoff separately, and have edit seal joining. A provisional G operand must finish
 * before capture or be aborted and restaged by value. BUSY covers a
 * stale boundary, outstanding check or conflicting dependency. CLOSED,
 * CHANGED, SOURCE, LIMIT and NOMEM describe pre-admission refusal.
 * Success retains the cutoff while file writes and syncs S.
 *
 * A capture that must WAIT answers BUSY, with JOURNAL_WAIT as the model's
 * service_error. Nothing was admitted: ask again next turn, with a fresh
 * snapshot and content ID, because the text may have changed since.
 *
 * FILE_IO while the last look at the bound name failed: a save over that
 * name waits until it can be seen, and this call looks again. A save to
 * another name is admitted (A38 e), and the look stays owed. S's source is
 * validated through its held descriptor before the temp is written and
 * after its last byte, and a temp that failed it is never published. A
 * save over the bound name validates it once more before the rename; a Save
 * As does not (A38 d). A source that changed later is reported after SAVED,
 * by IDLE_CHANGED with SOURCE. */
savectl_err savectl_save_request(savectl *s, const savectl_request *request);

/* Queue the sole eligible action, including during close. Retry the
 * directory barrier in DIRSYNC_RETRY or failed finish in FINISHING.
 * Both RECOVERY_PENDING variants authorize cancel. In CONFLICT_CANCEL
 * reconcile any possible finish first and cancel only a still-open token.
 * Return BUSY elsewhere or while the action is pending. */
savectl_err savectl_resolve(savectl *s);

/* Coalesce watch and focus hints and schedule an off-path identity check.
 * In IDLE_CHANGED it asks only whether the file is gone (A38 b), and offers a
 * protection that its source denied another try. */
void savectl_file_event(savectl *s);
/* Reload accepts discarding local edits through the captured revision.
 * Keep accepts the observed destination after securing the current text.
 * Both require an open idle controller and Keep requires IDLE_CHANGED.
 * Admission may return BUSY, CLOSED, SOURCE or FILE_IO, and reload NOMEM
 * when there is no memory for the acquisition. An asynchronous failure
 * leaves the old tree installed and supplies a model diagnostic. A reload
 * that fails or is superseded leaves the change it answered to a new check. */
savectl_err savectl_reload(savectl *s);
savectl_err savectl_keep(savectl *s);
/* Transfer the ready, validated tree and source to the UI owner. The
 * caller installs both with fresh history and the supplied new domain's
 * initial ID in the same session publication before dispatching input.
 * Return BUSY while unready, CLOSED on close or CHANGED if superseded. The
 * caller owns out->source until savectl_release_source gives it back. */
savectl_err savectl_take_reload(savectl *s, uint64_t new_id,
                                savectl_reload_result *out);
/* Close and free a source that savectl_take_reload handed over, its storage
 * included. BUSY while a job of it still runs: call again next turn. OK ends
 * its life. Snapshots, trees and controllers hold the backing on their own. */
savectl_err savectl_release_source(struct file *source);
/* Adopt an idle peer's reconciled binding. NULL detaches the peer and
 * keeps its former target in the session root. Preserve text and history.
 * Return BUSY, CLOSED or CHANGED if another disposition owns the peer. */
savectl_err savectl_rebase_target(savectl *s, const file_target *binding);

/* Receive acknowledges messages routed to this controller. Tick
 * advances the eligible action on delivery, capacity or a session
 * dependency change. The session routes journal_receive separately
 * and calls journal_service each turn. The session owns journal_recover
 * and drains its completed request with journal_recovery_next. It uses
 * journal_rotate for compaction and journal_close at shutdown. Neither
 * controller call waits.
 * For a record use journal_append, inspect journal_request_result,
 * and use journal_sync through its visible position. Adopt only a
 * DURABLE result covering that position in the same image epoch. Use
 * journal_request_release on retirement and journal_cutoff_release
 * after definitive settlement. A possible
 * write retains its request while the session checks journal_state
 * and drives journal_reconcile. */ 
bool savectl_receive(savectl *s, const work_msg *msg);
void savectl_tick(savectl *s);
/* Inspect present continuations on the UI without I/O. Return true for a
 * ready control record, adoption or retirement. A worker, explicit retry or
 * unchanged session dependency alone is quiescent. The host offers another
 * tick on delivery, capacity return or relevant fence/checkpoint progress.
 * Apply the writer's single-record quantum inside tick. Request barriers
 * through journal_sync. Only a covering DURABLE result permits the dependent
 * step. Runnable work schedules an immediate turn; there is no retry timer. */
bool savectl_runnable(const savectl *s);

/* Begin close idempotently. Refuse fresh requests and reload installation
 * while settling admitted effects. The session owner secures kept text
 * or settles explicit discard and detaches membership before destruction.
 *
 * The caller's duty before it: ask the user when the model is dirty, and
 * whenever the phase is IDLE_CHANGED even if it is not. An unmodified text
 * there can be the last copy of what the file held. After close nobody can be
 * asked: a look that failed is dropped, and so is an idle conflict's
 * protection that its source denies, unless a save still waits for it.
 *
 * Discard is close_begin plus the user's explicit word that this text can go,
 * idempotent and also valid after close_begin. It matters while a token is
 * open and the conflict checkpoint is refused with SOURCE. If this save's
 * rename is known not to have happened, resolve then writes CANCELLED without
 * a checkpoint, and it claims none (A38 c). It matters as well after a
 * complete FINISHED whose file is not at its name: the temp's descriptor then
 * holds the last intact copy, and only this word drops it. After a rename, or with its
 * outcome unknown, an open token stays until a checkpoint succeeds, which takes a
 * text that does not read the changed source.
 *
 * Destroy returns BUSY unless closing, idle and clear of all outstanding
 * holds and obligations. On success it releases setup references and
 * consumes the object. Final backing cleanup runs off the UI path. */
void savectl_close_begin(savectl *s);
void savectl_discard(savectl *s);
savectl_err savectl_destroy(savectl *s);
#endif
