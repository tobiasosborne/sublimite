#ifndef FONT_ASYNC_TEST_HOOKS_H
#define FONT_ASYNC_TEST_HOOKS_H
#include "font/font_async.h"

typedef struct font_async_counts {
    size_t hashed, copied, compared, ways, rows, cells, entries, jobs, heads;
} font_async_counts;

font_async_counts font_async_test_counts(font_async *);
void font_async_test_collide(font_async *);
#endif
