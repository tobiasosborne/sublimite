#ifndef LAYOUT_TEST_H
#define LAYOUT_TEST_H

#include "layout/layout.h"

/* Linked only into layout_test. A worker's bytes count when its job is
 * submitted, so reading the meter never races it. */
typedef struct layout_meter {
    uint64_t raw_bytes, copied_bytes, decoder_steps, staged_bytes, seam_decodes;
    uint64_t line_stages, intervals, probes, rows, cells, rank_queries;
    uint64_t window_bytes, plan_visits, motion_intervals;
    bool rank_wait;
} layout_meter;

layout_meter layout_test_meter(const layout *);

#endif
