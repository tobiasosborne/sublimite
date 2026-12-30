#include "base/base.h"
#include "find_fixture.h"

#include <stdio.h>

int main(void)
{
    /* (P) A run ends inside the first word, and letters around the second copy
     * refuse it. The long needle takes the search without the filter. */
    static const uint8_t text[] = "Ab xaby";
    static uint8_t long_text[6000], long_needle[2500];
    memset(long_text, 'a', sizeof long_text);
    memset(long_needle, 'a', sizeof long_needle);
    const size_t cut = 1;
    find_fixture f = find_fixture_snapshot(text, sizeof text - 1, &cut, 1);
    find_fixture g = find_fixture_snapshot(long_text, sizeof long_text, &cut, 1);
    const find_options options = {.fold_ascii = true, .whole_word = true};
    static find_result result;
    find_match match;

    bool active = base_malloc_guard_active();
    ASSERT(active);
    base_malloc_guard_begin();
    ASSERT(find_result_run(find_all, &f.source, (const uint8_t *)"ab", 2, options, NULL, &result) == FIND_OK);
    ASSERT(result.total == 1 && result.offsets[0] == 0);
    ASSERT(find_next(&f.source, (const uint8_t *)"ab", 2, options, 0, NULL, &match) == FIND_OK);
    ASSERT(match.start == 0 && match.end == 2);
    ASSERT(find_result_run(find_all, &f.source, (const uint8_t *)"b", 1, (find_options){0}, NULL, &result) == FIND_OK);
    ASSERT(result.total == 2);
    ASSERT(find_result_run(find_all, &g.source, long_needle, sizeof long_needle, (find_options){0}, NULL,
                           &result) == FIND_OK);
    ASSERT(result.total == 2);
    size_t other;
    size_t allocations = base_malloc_guard_end(&other);

    find_fixture_release(&g);
    find_fixture_release(&f);
    printf("find allocation guard: active=%d count=%zu other=%zu\n", active, allocations, other);
    return allocations != 0;
}
