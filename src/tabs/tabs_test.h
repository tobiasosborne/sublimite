#ifndef TABS_TEST_H
#define TABS_TEST_H

#include <stdint.h>

/* Tab records touched since the start. Only in the TABS_TEST_HOOKS variant. */
uint64_t tabs_test_visits(void);

#endif
