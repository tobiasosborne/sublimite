/* Linked into the editor that tests/preview_run.c uses for its cases on the
 * answer of a save: while the file named by PREVIEW_RUN_SETTLED exists, a job
 * has ended when it is asked for. A save then starts and ends in one turn. */
#include <stdlib.h>
#include <unistd.h>

#include "work/work.h"

bool __real_work_handle_finished(const work_pool *p, work_handle h);
bool __wrap_work_handle_finished(const work_pool *p, work_handle h);
bool __wrap_work_handle_finished(const work_pool *p, work_handle h)
{
    const char *flag = getenv("PREVIEW_RUN_SETTLED");
    while (flag && access(flag, F_OK) == 0 && !__real_work_handle_finished(p, h)) (void)usleep(200);
    return __real_work_handle_finished(p, h);
}
