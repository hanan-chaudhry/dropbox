
#ifndef BASE64_H
#define BASE64_H

#include <stddef.h>

size_t base64_encoded_len(size_t raw_len);
int base64_encode(const unsigned char *in, size_t in_len, char *out, size_t out_cap, size_t *out_len);
int base64_decode(const char *in, size_t in_len, unsigned char *out, size_t out_cap, size_t *out_len);
#endif
