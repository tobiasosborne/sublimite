/* libFuzzer target for journal recovery (v2-0fv.29). The first byte says what
 * the crash did to the image's end, or that a rotation follows; the rest is the script of the flat model
 * (tests/support/journal_model.h): records of every type by hand, interleaved
 * groups, saves over real files, foreign replacements. Recovery must return
 * the model's texts, or say unresolved exactly when nothing can restore them,
 * and the session must go on from there. Barriers are no-ops: a run leaves
 * nothing for the disk to keep. */
#include "../tests/support/journal_rotate_model.h"

#undef REQUIRE
#define REQUIRE(c) do { if (!(c)) __builtin_trap(); } while (0)

/* (P) A step adds at most one command, one anchor and two ids: all inside the
 * model's lists. */
#define STEPS 120u

os_err __wrap_os_file_sync(os_file *f);
os_err __wrap_os_file_sync(os_file *f) { (void)f; return OS_OK; }
os_err __wrap_os_dir_sync(os_dir *d);
os_err __wrap_os_dir_sync(os_dir *d) { (void)d; return OS_OK; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static work_pool *pool;
    static piece_reserve *reserve;
    static model m;
    if (!pool) {
        pool = fixture_pool();
        REQUIRE(piece_reserve_create(&reserve) == PIECE_OK);
    }
    if (!size) return 0;
    memset(&m, 0, sizeof m);
    m.input = data + 1;
    m.left = size - 1;
    model_begin(&m);
    for (unsigned i = 0; i < STEPS && !model_ended(&m); i++) model_step(&m);
    if (data[0] % 8 == 7) (void)model_rotate(&m, pool, reserve);
    else model_run(&m, pool, reserve, data[0] % 4);
    model_end(&m);
    return 0;
}
