#ifndef GARAGE_TEST_ZLIB_H
#define GARAGE_TEST_ZLIB_H
#define Z_OK 0
int uncompress(unsigned char *dest, unsigned long *dest_len,
               const unsigned char *source, unsigned long source_len);
#endif
