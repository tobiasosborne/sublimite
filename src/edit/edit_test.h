#ifndef EDIT_TEST_H
#define EDIT_TEST_H

#include "edit/edit.h"

/* Only EDIT_TEST_HOOKS builds export this. */
undo_stats edit_test_undo_stats(const edit_buffer *b);

#endif
