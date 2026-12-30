/* check-layers L2: linked --whole-archive against lower layers only. */
#include <stdio.h>

#include "file/file.h"

int main(void)
{
    /* (P) The check value of CRC-32C, RFC 3720 B.4's polynomial over "123456789". */
    uint32_t got = file_crc32c(0, (const uint8_t *)"123456789", 9);
    if (got != UINT32_C(0xe3069283)) {
        fprintf(stderr, "layer_L2_test: file_crc32c returned %08x\n", (unsigned)got);
        return 1;
    }
    return 0;
}
