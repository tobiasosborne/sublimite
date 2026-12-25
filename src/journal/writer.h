/* Module-private half of the writer: what recovery (L2-2b-2) and rotation
 * (L2-2b-3) need from writer.c, and what the journal suites open an image
 * with until journal_recover exists. Nothing outside src/journal/, tests/,
 * fuzz/ and bench/ includes it. */
#ifndef JOURNAL_WRITER_H
#define JOURNAL_WRITER_H

#include "journal/journal.h"

/* An image certified through file_end, whose last non-PAD record is sequence
 * (0: none). The high-waters cover every key and buffer id the image
 * mentions. byte_limit is the largest file end the writer may promise to any
 * producer: at most INT64_MAX (P: the signed file offset of pwrite). Rotation
 * passes its budget here. */
typedef struct journal_writer_start {
    uint64_t generation_high_water, buffer_high_water;
    uint64_t sequence, file_end, byte_limit;
} journal_writer_start;

/* Takes over *image (readable and writable) on OK and leaves it with the
 * caller otherwise. No byte of it counts as durable yet: a recovered tail may
 * still be page cache only. JOURNAL_NOMEM, or JOURNAL_IO when the descriptor
 * cannot be identified. */
journal_err journal_writer_open(journal **out, os_file *image,
                                const journal_writer_start *start, work_pool *pool);

/* A35: how many record writes of this writer held the UI thread longer than
 * JOURNAL_SLOW_APPEND_NS, and the longest one. */
#define JOURNAL_SLOW_APPEND_NS UINT64_C(8000000) /* (G) A35, 8 ms */
typedef struct journal_append_cost {
    uint64_t slow, longest_ns;
} journal_append_cost;
journal_append_cost journal_writer_append_cost(const journal *j);

#endif
