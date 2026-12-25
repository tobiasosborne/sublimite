/* L2 edit: layout-free edit kernel (smoke stub; the real kernel lands in Wave 1). */
#ifndef EDIT_H
#define EDIT_H

#include <stddef.h>
#include <stdint.h>

typedef struct edit_change {
    uint64_t off, old_len, new_len, revision;
} edit_change; /* replace this envelope of the previous published snapshot
                * with this range of the new one; unchanged gaps may occur */

/* Smoke symbol: proves L2 links downward through L1 into L0. */
size_t edit_smoke(void);

#endif
