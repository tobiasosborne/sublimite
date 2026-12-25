/* L2 journal recovery against the flat model (v2-0fv.29). The table at the end
 * says how many generated images held each record type; a type no image holds
 * fails the suite, because the oracle would then not cover the wire. */
#include "support/journal_model.h"

/* Barriers are the kill suite's and the fault suite's subject. */
os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f) { (void)f; return OS_OK; }
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d) { (void)d; return OS_OK; }

#define CASES 600u

static unsigned seed_now;
static bool done;
static void name_seed(void)
{
    if (!done) fprintf(stderr, "failed at SEEDS=%u-%u\n", seed_now, seed_now + 1);
}

int main(void)
{
    (void)atexit(name_seed);
    static const char *const names[MODEL_TYPES] = {
        "PAD", "GENERATION", "BASE", "TARGET", "INSERT", "DELETE", "RESTORE_BASE_RANGE", "COMMAND_BEGIN",
        "COMMAND_COMMIT", "CHECKPOINT_BY_VALUE", "SAVE", "VIEW", "TABS", "COMMAND_INSERT", "COMMAND_DELETE",
        "COMMAND_RESTORE_BASE_RANGE", "CHECKPOINT_BEGIN", "CHECKPOINT_COMMIT", "CHECKPOINT_INSERT",
        "CHECKPOINT_TARGET"};
    static const char *const phases[] = {"", "SAVE(PREPARED)", "SAVE(FINISHED)", "SAVE(CANCELLED)"};
    unsigned held[MODEL_TYPES] = {0}, in_phase[JOURNAL_SAVE_CANCELLED + 1] = {0}, resolved = 0, unresolved = 0, open = 0;
    work_pool *pool = fixture_pool();
    piece_reserve *reserve;
    REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    unsigned first = 0, last = CASES;
    const char *part = getenv("SEEDS"); /* first-end: a part of the run, without the table */
    if (part) REQUIRE(sscanf(part, "%u-%u", &first, &last) == 2);
    model *m = malloc(sizeof *m);
    REQUIRE(m != NULL);
    for (unsigned i = first; i < last; i++) {
        seed_now = i;
        memset(m, 0, sizeof *m);
        m->seed = i * UINT64_C(0x9e3779b97f4a7c15) + 1;
        model_begin(m);
        for (uint32_t steps = 5 + pick(m, 120); steps; steps--) model_step(m);
        for (unsigned o = 0; o < MODEL_OWNERS; o++) {
            if (!owner_delivered(m, &m->owners[o])) continue;
            if (owner_resolved(m, &m->owners[o])) resolved++;
            else unresolved++;
            open += m->owners[o].save >= SAVE_OPEN;
        }
        model_run(m, pool, reserve, i % 4);
        for (unsigned t = 0; t < MODEL_TYPES; t++) held[t] += m->wrote[t];
        for (unsigned t = 1; t <= JOURNAL_SAVE_CANCELLED; t++) in_phase[t] += m->phases[t];
        model_end(m);
    }
    free(m);
    work_pool_shutdown(pool);
    free(pool);
    piece_reserve_destroy(reserve);
    done = true;
    if (part) return 0;
    for (unsigned t = 0; t < MODEL_TYPES; t++) {
        printf("%-27s in %3u of %u images\n", names[t], held[t], CASES);
        REQUIRE(held[t] > 0);
    }
    for (unsigned t = 1; t <= JOURNAL_SAVE_CANCELLED; t++) {
        printf("%-27s in %3u of %u images\n", phases[t], in_phase[t], CASES);
        REQUIRE(in_phase[t] > 0);
    }
    printf("buffers: %u with text, %u unresolved, %u with an open save\n", resolved, unresolved, open);
    REQUIRE(unresolved > 0 && open > 0);
    puts("journal_recover_model_test: ok");
    return 0;
}
