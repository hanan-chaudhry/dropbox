#include "base64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond, name) do { \
    if (cond) { \
        printf("PASS %s\n", (name)); \
    } else { \
        printf("FAIL %s\n", (name)); \
        failures++; \
    } \
} while (0)

static int encode_matches(const unsigned char *in, size_t in_len,
                          const char *expected) {
    size_t expected_len = strlen(expected);
    size_t need = base64_encoded_len(in_len);
    char *out = need == 0 ? NULL : malloc(need);
    size_t got = (size_t)-1;
    int rc = base64_encode(in, in_len, out, need, &got);
    int ok = rc == 0 && got == need && need == expected_len &&
             (need == 0 || memcmp(out, expected, need) == 0);
    free(out);
    return ok;
}

static int decode_matches(const char *in, const unsigned char *expected,
                          size_t expected_len) {
    size_t in_len = strlen(in);
    size_t cap = (in_len / 4) * 3;
    unsigned char *out = cap == 0 ? NULL : malloc(cap);
    size_t got = (size_t)-1;
    int rc = base64_decode(in, in_len, out, cap, &got);
    int ok = rc == 0 && got == expected_len &&
             (expected_len == 0 || memcmp(out, expected, expected_len) == 0);
    free(out);
    return ok;
}

static int decode_rejects(const char *in) {
    unsigned char out[64];
    size_t got = 0;
    return base64_decode(in, strlen(in), out, sizeof(out), &got) == -1;
}

static int too_small_encode(const unsigned char *in, size_t in_len,
                            size_t cap) {
    char out[8];
    size_t got = 0;
    return base64_encode(in, in_len, out, cap, &got) == -1 && got == 0;
}

static int too_small_decode(const char *in, size_t cap) {
    unsigned char out[8];
    size_t got = 0;
    return base64_decode(in, strlen(in), out, cap, &got) == -1 && got == 0;
}

static void test_vectors(void) {
    CHECK(encode_matches((const unsigned char *)"", 0, ""),
          "encode empty");
    CHECK(encode_matches((const unsigned char *)"f", 1, "Zg=="),
          "encode f");
    CHECK(encode_matches((const unsigned char *)"fo", 2, "Zm8="),
          "encode fo");
    CHECK(encode_matches((const unsigned char *)"foo", 3, "Zm9v"),
          "encode foo");
    CHECK(encode_matches((const unsigned char *)"foob", 4, "Zm9vYg=="),
          "encode foob");
    CHECK(encode_matches((const unsigned char *)"fooba", 5, "Zm9vYmE="),
          "encode fooba");
    CHECK(encode_matches((const unsigned char *)"foobar", 6, "Zm9vYmFy"),
          "encode foobar");

    CHECK(decode_matches("", (const unsigned char *)"", 0),
          "decode empty");
    CHECK(decode_matches("Zg==", (const unsigned char *)"f", 1),
          "decode f");
    CHECK(decode_matches("Zm8=", (const unsigned char *)"fo", 2),
          "decode fo");
    CHECK(decode_matches("Zm9v", (const unsigned char *)"foo", 3),
          "decode foo");
    CHECK(decode_matches("Zm9vYg==", (const unsigned char *)"foob", 4),
          "decode foob");
    CHECK(decode_matches("Zm9vYmE=", (const unsigned char *)"fooba", 5),
          "decode fooba");
    CHECK(decode_matches("Zm9vYmFy", (const unsigned char *)"foobar", 6),
          "decode foobar");
}

static void test_lengths(void) {
    CHECK(base64_encoded_len(0) == 0, "encoded length 0");
    CHECK(base64_encoded_len(1) == 4, "encoded length 1");
    CHECK(base64_encoded_len(2) == 4, "encoded length 2");
    CHECK(base64_encoded_len(3) == 4, "encoded length 3");
    CHECK(base64_encoded_len(4) == 8, "encoded length 4");
    CHECK(base64_encoded_len(262144) == 349528, "encoded length max");

    CHECK(too_small_encode((const unsigned char *)"foo", 3, 3) == 1,
          "encode rejects short output");
    CHECK(too_small_encode((const unsigned char *)"foob", 4, 7) == 1,
          "encode rejects short output with padding");
    CHECK(too_small_decode("Zm9v", 2) == 1, "decode rejects short output");
    CHECK(too_small_decode("Zm8=", 1) == 1,
          "decode rejects short output with padding");
    CHECK(!too_small_decode("Zm8=", 2), "decode accepts exact output capacity");
}

static void test_boundaries(void) {
    static const size_t sizes[] = { 1, 2, 3, 4, 262144 };

    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        size_t raw_len = sizes[i];
        unsigned char *raw = malloc(raw_len);
        size_t wire_len = base64_encoded_len(raw_len);
        char *wire = wire_len == 0 ? NULL : malloc(wire_len);
        unsigned char *back = malloc(raw_len);
        size_t encoded_len = 0;
        size_t decoded_len = 0;
        char name[64];

        if (raw == NULL || (wire_len != 0 && wire == NULL) || back == NULL) {
            printf("FAIL boundary %zu allocation\n", raw_len);
            failures++;
            free(raw);
            free(wire);
            free(back);
            continue;
        }

        memset(raw, 'x', raw_len);
        int enc_ok = base64_encode(raw, raw_len, wire, wire_len,
                                   &encoded_len) == 0 &&
                     encoded_len == wire_len;
        int dec_ok = base64_decode(wire, wire_len, back, raw_len,
                                   &decoded_len) == 0 &&
                     decoded_len == raw_len && memcmp(raw, back, raw_len) == 0;

        snprintf(name, sizeof(name), "boundary round trip %zu", raw_len);
        CHECK(enc_ok && wire_len == ((raw_len + 2) / 3) * 4 &&
              dec_ok, name);

        free(raw);
        free(wire);
        free(back);
    }
}

static void test_all_bytes(void) {
    unsigned char raw[256];
    size_t wire_len = base64_encoded_len(sizeof(raw));
    char *wire = malloc(wire_len);
    unsigned char back[256];
    size_t encoded_len = 0;
    size_t decoded_len = 0;
    int enc_ok;
    int dec_ok;

    for (size_t i = 0; i < sizeof(raw); i++)
        raw[i] = (unsigned char)i;

    enc_ok = wire != NULL &&
             base64_encode(raw, sizeof(raw), wire, wire_len,
                           &encoded_len) == 0 &&
             encoded_len == wire_len;
    dec_ok = base64_decode(wire, wire_len, back, sizeof(back),
                           &decoded_len) == 0 &&
             decoded_len == sizeof(raw) &&
             memcmp(raw, back, sizeof(raw)) == 0;

    CHECK(enc_ok && dec_ok, "all byte values round trip");
    free(wire);
}

static void test_invalid(void) {
    CHECK(decode_rejects("Zm$v"), "invalid character");
    CHECK(decode_rejects("Zm 9"), "invalid whitespace");
    CHECK(decode_rejects("Zm9\n"), "invalid newline");
    CHECK(decode_rejects("Z"), "invalid length 1");
    CHECK(decode_rejects("Zg"), "invalid length 2");
    CHECK(decode_rejects("Zg="), "invalid length 3");
    CHECK(decode_rejects("Zm9v!"), "invalid length 5");
    CHECK(decode_rejects("Zm9vYg!"), "invalid length 7");
    CHECK(decode_rejects("===="), "invalid all padding");
    CHECK(decode_rejects("A==="), "invalid padding count");
    CHECK(decode_rejects("AA=A"), "invalid padding position");
    CHECK(decode_rejects("Zm=v"), "invalid padding character");
    CHECK(decode_rejects("="), "invalid lone padding");
    CHECK(decode_rejects("AB=="), "invalid non-canonical trailing bits");
    CHECK(decode_rejects("AAB="), "invalid non-canonical padding bits");
    CHECK(decode_rejects("ABC="), "invalid non-canonical padding bits 2");
}

static void test_nulls(void) {
    size_t got = 99;

    CHECK(base64_encoded_len(0) == 0, "encoded length zero");
    CHECK(base64_encode(NULL, 0, NULL, 0, &got) == 0 && got == 0,
          "encode zero length null pointers");
    CHECK(base64_decode(NULL, 0, NULL, 0, &got) == 0 && got == 0,
          "decode zero length null pointers");
    CHECK(base64_encode(NULL, 1, NULL, 0, &got) == -1,
          "encode rejects null input");
    CHECK(base64_encode((const unsigned char *)"a", 1, NULL, 4, &got) == -1,
          "encode rejects null output");
    CHECK(base64_decode(NULL, 4, NULL, 3, &got) == -1,
          "decode rejects null input");
    CHECK(base64_decode("Zm9v", 4, NULL, 3, &got) == -1,
          "decode rejects null output");
    CHECK(base64_encode((const unsigned char *)"a", 1, NULL, 4, NULL) == -1,
          "encode rejects null length pointer");
    CHECK(base64_decode("Zg==", 4, NULL, 2, NULL) == -1,
          "decode rejects null length pointer");
}

int main(void) {
    test_vectors();
    test_lengths();
    test_boundaries();
    test_all_bytes();
    test_invalid();
    test_nulls();

    if (failures != 0) {
        printf("%d BASE64 TEST(S) FAILED\n", failures);
        return 1;
    }

    printf("ALL BASE64 TESTS PASSED\n");
    return 0;
}
