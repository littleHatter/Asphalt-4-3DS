#include "inflate.h"
#include "zlib.h"

int uncompress(unsigned char *dest, unsigned long *dest_len,
               const unsigned char *source, unsigned long source_len)
{
    if (*dest_len > INT32_MAX || source_len > UINT32_MAX || source_len < 6)
        return -3;
    if ((source[0] & 15) != 8 || source[0] >> 4 > 7 ||
        ((source[0] << 8) | source[1]) % 31 || (source[1] & 32))
        return -3;
    uint32_t consumed;
    int32_t size = garage_inflate(dest, *dest_len, source + 2, source_len - 6, &consumed);
    if (size < 0)
        return -3;
    uint32_t a = 1, b = 0;
    for (int32_t i = 0; i < size; ++i) {
        a = (a + dest[i]) % 65521;
        b = (b + a) % 65521;
    }
    const unsigned char *tail = source + 2 + consumed;
    uint32_t expected = (uint32_t)tail[0] << 24 | (uint32_t)tail[1] << 16 |
                        (uint32_t)tail[2] << 8 | tail[3];
    if ((b << 16 | a) != expected)
        return -3;
    *dest_len = size;
    return Z_OK;
}
