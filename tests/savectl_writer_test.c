/* savectl on the landed journal writer. */
#define SAVECTL_REAL_WRITER
#include "support/savectl_scenarios.h"

int main(void)
{
    run_scenarios();
    printf("savectl_writer_test: ok\n");
    return 0;
}
