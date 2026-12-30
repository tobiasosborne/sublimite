#include "find_fixture.h"

#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "find_fault_test:%d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

/* (P) Two short mapped runs with an ADD separator. The wrapped iterator
 * supplies the second run only after zeroing its backing tail, simulating
 * recovery immediately before the first load in that run. The whole fixture
 * fits inside one polling interval, including the final short candidate. */
static uint8_t backing_bytes[] = "pristine|suffix";
static const size_t split = sizeof "pristine|"-1;
static const os_fault_id fault = {.gen = 1}; /* (P) one synthetic live id */
static bool recovered;
static size_t polls, before_recovery;
static unsigned owners;

os_err __real_os_fault_poll(os_fault_id id, uint64_t *epoch);
os_err __wrap_os_fault_poll(os_fault_id id, uint64_t *epoch)
{
    if (id.gen != fault.gen || id.slot != fault.slot) return __real_os_fault_poll(id, epoch);
    polls++;
    if (!recovered) before_recovery++;
    *epoch = recovered;
    return OS_OK;
}

size_t __real_piece_iter_next(piece_iter *it, const uint8_t **bytes);
size_t __wrap_piece_iter_next(piece_iter *it, const uint8_t **bytes)
{
    size_t n = __real_piece_iter_next(it, bytes);
    if (n && *bytes == backing_bytes + split) {
        memset(backing_bytes + split, 0, sizeof backing_bytes - 1 - split);
        recovered = true;
    }
    return n;
}

static void acquire(void *ctx) { (*(unsigned *)ctx)++; }
static void release(void *ctx) { (*(unsigned *)ctx)--; }

static bool record(void *ctx, uint64_t number, find_match match)
{
    (void)number;
    (void)match;
    (*(size_t *)ctx)++;
    return true;
}

static void restore(void)
{
    memcpy(backing_bytes + split, "suffix", sizeof "suffix");
    recovered = false;
    polls = before_recovery = 0;
}

int main(void)
{
    piece_reserve *reserve;
    piece_tree *tree;
    piece_snapshot *snapshot;
    piece_backing backing = {backing_bytes, sizeof backing_bytes - 1, fault,
                             &owners, acquire, release};
    CHECK(piece_reserve_create(&reserve) == PIECE_OK);
    CHECK(piece_open_mapped(reserve, &backing, &tree) == PIECE_OK);
    CHECK(piece_replace(tree, split, 0, (const uint8_t *)"!", 1) == PIECE_OK);
    CHECK(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    find_source source = {.view = piece_snapshot_view(snapshot)};
    /* (P) One zero byte would match every byte of the recovered suffix. */
    const uint8_t zero = 0;
    const find_options plain = {0};
    size_t emitted = 0;
    find_visit visit = {.window_end = UINT64_MAX, .wanted = FIND_NONE, .emit = record, .user = &emitted};
    find_code code = find_all(&source, &zero, sizeof zero, plain, NULL, &visit);
    printf("mapped mid-find: recovered=%d pristine_polls=%zu polls=%zu code=%d emitted=%zu\n",
           recovered, before_recovery, polls, (int)code, emitted);
    CHECK(recovered && before_recovery && polls > before_recovery);
    CHECK(code == FIND_CANCELLED && emitted == 0 && visit.total == 0);

    restore();
    find_match match;
    CHECK(find_next(&source, &zero, sizeof zero, plain, 0, NULL, &match) == FIND_CANCELLED);
    CHECK(recovered && match.start == FIND_NONE);

    /* Nothing is handed out here, but the count would miss the lost bytes. */
    restore();
    CHECK(find_all(&source, (const uint8_t *)"fix", 3, plain, NULL, &visit) == FIND_CANCELLED);
    CHECK(recovered && emitted == 0 && visit.total == 0);

    /* (P) Once the file has changed, even a search that reads nothing fails. */
    CHECK(find_all(&source, NULL, 0, plain, NULL, &visit) == FIND_CANCELLED);
    piece_snapshot_release(snapshot);
    piece_reserve_destroy(reserve);
    CHECK(owners == 0);
    puts("find_fault_test: recovered zero suffix never reached a result or sink");
    return 0;
}
