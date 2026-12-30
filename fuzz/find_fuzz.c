/* The search against the model that tries every start. Byte 0 of the input: its
 * two high bits are the options, the rest the length of the text, which
 * follows; what is left is the needle. */
#include "../tests/find_fixture.h"

static void check(const find_source *s, const uint8_t *h, size_t hn, const uint8_t *n, size_t nn,
                  find_options options, size_t off)
{
    static find_result want, got;
    find_model_all(h, hn, n, nn, options, &want);
    ASSERT(find_result_run(find_all, s, n, nn, options, NULL, &got) == FIND_OK);
    ASSERT(find_result_same(&got, &want));
    find_match m;
    ASSERT(find_next(s, n, nn, options, off, NULL, &m) == FIND_OK);
    uint64_t at = find_model_next(h, hn, n, nn, options, off);
    ASSERT(m.start == at && m.end == (at == FIND_NONE ? FIND_NONE : at + nn));
}

static void check_both(const uint8_t *h, size_t hn, size_t run, const uint8_t *n, size_t nn,
                       find_options options, size_t off)
{
    check(&(find_source){.bytes = h, .length = hn}, h, hn, n, nn, options, off);
    size_t cuts[512], count = 0;
    for (size_t at = run; at < hn && count < sizeof cuts / sizeof cuts[0]; at += run) cuts[count++] = at;
    find_fixture f = find_fixture_snapshot(h, hn, cuts, count);
    check(&f.source, h, hn, n, nn, options, off);
    find_fixture_release(&f);
}

/* A needle too long for the windows in which short runs are gathered, and a
 * text of the same period, so that much of it nearly matches. */
static void long_needle(const uint8_t *data, size_t size, find_options options)
{
    static uint8_t h[6200], n[3072];
    static const uint8_t alphabet[] = {'a', 'A', 'b', 'B', 0, '!', 0xff, '_'};
    size_t nn = 2049 + ((size_t)data[1] << 8 | data[2]) % 1024, hn = 2 * nn + 50, period = 1 + data[3] % 7u;
    for (size_t i = 0; i < hn; i++) h[i] = alphabet[data[(4 + i % period) % size] % sizeof alphabet];
    memcpy(n, h, nn);
    if (data[4] % 4u) n[data[4] % 4u == 1 ? 0 : data[4] % 4u == 2 ? nn / 2 : nn - 1] = 0xff;
    if (data[5] & 1u) memcpy(h + 17, n, nn);
    if (data[6] & 1u) memcpy(h + nn + 33, n, nn);
    check_both(h, hn, 16 + data[7] % 16u, n, nn, options, (size_t)data[size - 1] * hn / 256);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!size) return 0;
    find_options options = {.fold_ascii = (data[0] & 0x80u) != 0, .whole_word = (data[0] & 0x40u) != 0};
    size_t hn = data[0] & 63u;
    if (!hn && size >= 8) long_needle(data, size, options);
    if (hn > size - 1) hn = size - 1;
    size_t nn = size - 1 - hn;
    check_both(data + 1, hn, 1 + nn % 3, data + 1 + hn, nn, options, data[size - 1] % (hn + 1));
    return 0;
}
