
#include <stddef.h>
#include <stdint.h>
#include "base64.h"

static const char base64_alphabet[] ="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static int base64_value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
size_t base64_encoded_len(size_t raw_len) {
    if (raw_len == 0) return 0;
    if (raw_len > SIZE_MAX - 2) return 0;
    size_t groups = (raw_len + 2) / 3;
    if (groups > SIZE_MAX / 4) return 0;
    return groups * 4;
}
static void encode_quantum(const unsigned char *in,size_t len,char *out) {
    unsigned int b0 = in[0];
    unsigned int b1 = (len > 1) ? in[1] : 0;
    unsigned int b2 = (len > 2) ? in[2] : 0;
    out[0] = base64_alphabet[b0 >> 2];
    out[1] = base64_alphabet[((b0 & 0x03) << 4) | (b1 >> 4)];
    if (len > 1)
        out[2] = base64_alphabet[((b1 & 0x0F) << 2) | (b2 >> 6)];
    else
        out[2] = '=';
    if (len > 2)
        out[3] = base64_alphabet[b2 & 0x3F];
    else
        out[3] = '=';
}

int base64_encode(const unsigned char *in,size_t in_len,char *out,size_t out_cap,size_t *out_len) {
    if (out_len == NULL) return -1;
    *out_len = 0;
    if (in_len > 0 && (in == NULL || out == NULL))
        return -1;
    if (in_len == 0) return 0;
    size_t required = base64_encoded_len(in_len);
    if (required == 0 || out_cap < required)
        return -1;
    size_t input_pos = 0;
    size_t output_pos = 0;
    while (input_pos < in_len) {
        size_t remaining = in_len - input_pos;
        size_t chunk = (remaining >= 3) ? 3 : remaining;
        encode_quantum(in + input_pos,chunk,out + output_pos);
        input_pos += chunk;
        output_pos += 4;
    }
    *out_len = output_pos;
    return 0;
}
static int decode_quantum(const char *in,unsigned char *out,size_t padding) {
    int a = base64_value((unsigned char)in[0]);
    int b = base64_value((unsigned char)in[1]);
    if (a < 0 || b < 0) return -1;
    if (padding == 2) {
        if (in[2] != '=' || in[3] != '=') return -1;
        if ((b & 0x0F) != 0) return -1;
        out[0] = (unsigned char)((a << 2) | (b >> 4));
        return 0;
    }
    int c = base64_value((unsigned char)in[2]);
    if (c < 0) return -1;
    if (padding == 1) {
        if (in[3] != '=') return -1;
        if ((c & 0x03) != 0) return -1;
        out[0] = (unsigned char)((a << 2) | (b >> 4));
        out[1] = (unsigned char)((b << 4) | (c >> 2));
        return 0;
    }
    int d = base64_value((unsigned char)in[3]);
    if (d < 0) return -1;
    out[0] = (unsigned char)((a << 2) | (b >> 4));
    out[1] = (unsigned char)((b << 4) | (c >> 2));
    out[2] = (unsigned char)((c << 6) | d);
    return 0;
}
int base64_decode(const char *in,size_t in_len,unsigned char *out,size_t out_cap,size_t *out_len) {
    if (out_len == NULL) return -1;
    *out_len = 0;
    if (in_len == 0) return 0;
    if (in == NULL || out == NULL) return -1;

    /* Base64 length must be divisible by 4. */
    if (in_len % 4 != 0)
        return -1;

    size_t groups = in_len / 4;

    /* Prevent overflow in groups * 3. */
    if (groups > SIZE_MAX / 3)
        return -1;

    size_t max_decoded = groups * 3;

    /* Determine padding from the final quantum. */
    size_t padding = 0;

    if (in[in_len - 1] == '=')
        padding++;

    if (in[in_len - 2] == '=')
        padding++;

    /* A group cannot have 3 or 4 padding characters. */
    if (padding > 2)
        return -1;

    size_t required = max_decoded - padding;

    /* The caller only has to provide room for the bytes actually produced. */
    if (out_cap < required)
        return -1;

    size_t output_pos = 0;

    for (size_t i = 0; i < groups; i++) {
        const char *quantum = in + (i * 4);

        size_t quantum_padding = 0;

        if (i == groups - 1)
            quantum_padding = padding;

        /*
         * Padding is allowed only in the final quantum.
         */
        if (i != groups - 1) {
            for (size_t j = 0; j < 4; j++) {
                if (quantum[j] == '=')
                    return -1;
            }
        }

        unsigned char decoded[3];

        if (decode_quantum(quantum,
                           decoded,
                           quantum_padding) != 0)
            return -1;

        size_t bytes = 3 - quantum_padding;

        for (size_t j = 0; j < bytes; j++)
            out[output_pos++] = decoded[j];
    }

    if (output_pos != required)
        return -1;

    *out_len = output_pos;

    return 0;
}
