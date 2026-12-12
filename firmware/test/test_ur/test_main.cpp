// UR crypto-psbt decoding/encoding against SeedSigner's multi-part vector.
// Run: pio test -e test
#include <unity.h>
#include <stdio.h>
#include <string.h>
#include <wally_core.h>
#include "../../src/app/ur.h"
#include "../fixtures/seedsigner_vectors.h"

static UrDecoder dec;

static void expect_base64(const uint8_t *p, size_t n, const char *want) {
    char *b64 = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_base64_from_bytes(p, n, 0, &b64));
    TEST_ASSERT_EQUAL_STRING(want, b64);
    wally_free_string(b64);
}

void test_decode_multipart() {
    ur_decoder_reset(&dec);
    const uint8_t *payload = nullptr;
    size_t plen = 0;
    UrResult r = UR_NOT_UR;
    for (int i = 0; i < UR_MULTISIG_PARTS_N; i++) {
        r = ur_decoder_add(&dec, UR_MULTISIG_PARTS[i], strlen(UR_MULTISIG_PARTS[i]), &payload, &plen);
        TEST_ASSERT_TRUE(r == UR_PROGRESS || r == UR_COMPLETE);
        if (i < UR_MULTISIG_PARTS_N - 1) TEST_ASSERT_EQUAL(UR_PROGRESS, r);
    }
    TEST_ASSERT_EQUAL(UR_COMPLETE, r);
    expect_base64(payload, plen, UR_MULTISIG_BASE64);
}

void test_corrupt_part_rejected() {
    ur_decoder_reset(&dec);
    char s[2000];
    strcpy(s, UR_MULTISIG_PARTS[0]);
    size_t n = strlen(s);
    s[n - 10] = s[n - 10] == 'A' ? 'B' : 'A';   // flip a byteword letter
    const uint8_t *p; size_t pl;
    TEST_ASSERT_EQUAL(UR_BAD, ur_decoder_add(&dec, s, n, &p, &pl));
}

void test_not_ur() {
    const uint8_t *p; size_t pl;
    TEST_ASSERT_EQUAL(UR_NOT_UR, ur_decoder_add(&dec, "cHNidP8B", 8, &p, &pl));
    TEST_ASSERT_EQUAL(UR_WRONG_TYPE, ur_decoder_add(&dec, "ur:crypto-seed/abcd", 19, &p, &pl));
}

// Parts whose header would make the decoder write outside its buffer.
void test_out_of_range_parts_rejected() {
    const uint8_t *p; size_t pl;
    // seq 0 (sequence numbers are 1-based)
    const char *seq0 = "UR:CRYPTO-PSBT/1-2/LPAEAOBBAEHDBKFPFPFPFPFPFPFPFPFPFPDWLDCSWT";
    ur_decoder_reset(&dec);
    TEST_ASSERT_EQUAL(UR_BAD, ur_decoder_add(&dec, seq0, strlen(seq0), &p, &pl));
    // 100 fragments of 200 bytes for a 1-byte message: 20 KB, past the buffer
    static char big[600];
    strcpy(big, "UR:CRYPTO-PSBT/100-100/LPCSIECSIEADAEHDSP");
    for (int i = 0; i < 200; i++) strcat(big, "FP");
    strcat(big, "CYVARDIS");
    ur_decoder_reset(&dec);
    TEST_ASSERT_EQUAL(UR_BAD, ur_decoder_add(&dec, big, strlen(big), &p, &pl));
    TEST_ASSERT_EQUAL(0, (int)dec.found);
}

// A good part of a message past UR_MAX_MESSAGE: reported as too big (the
// scan screen says so), not as damaged, and nothing is stored.
void test_too_big_message() {
    static uint8_t big[UR_MAX_MESSAGE + 1];
    char part[1200];
    size_t n = ur_encode_part(big, sizeof(big), 200, 1, part, sizeof(part));
    TEST_ASSERT_GREATER_THAN(0, n);
    const uint8_t *p; size_t pl;
    ur_decoder_reset(&dec);
    TEST_ASSERT_EQUAL(UR_TOO_BIG, ur_decoder_add(&dec, part, n, &p, &pl));
    TEST_ASSERT_EQUAL(0, (int)dec.seq_len);
}

// A draw of 2^64 - 1024 or more turns into exactly 1.0, which picked one
// past the last fragment: prob[seq_len] for the degree and, in the shuffle,
// a memmove of size_t(-1). Every draw is forced to the top here.
extern uint64_t ur_test_draw;
void test_top_draw_stays_in_range() {
    static uint8_t msg[128 * 10];
    for (size_t i = 0; i < sizeof(msg); i++) msg[i] = uint8_t(i);
    // with their CBOR heads: 10 and UR_MAX_FRAGMENTS fragments of 10 bytes
    const struct { size_t len; uint32_t count; } cases[] = {{98, 10}, {1277, UR_MAX_FRAGMENTS}};
    for (auto c : cases) {
        size_t len = c.len;
        uint32_t count = c.count;
        TEST_ASSERT_EQUAL(count, ur_part_count(len, 10));
        char part[1200];
        ur_test_draw = UINT64_MAX;
        size_t n = ur_encode_part(msg, len, 10, count + 1, part, sizeof(part));
        const uint8_t *p; size_t pl;
        ur_decoder_reset(&dec);
        UrResult r = ur_decoder_add(&dec, part, n, &p, &pl);
        ur_test_draw = 0;
        TEST_ASSERT_GREATER_THAN(0, n);
        TEST_ASSERT_EQUAL(UR_PROGRESS, r);
        TEST_ASSERT_EQUAL(count, dec.seq_len);
    }
}

void test_encode_roundtrip() {
    // decode the vector, re-encode with a different fragment size, decode again
    ur_decoder_reset(&dec);
    const uint8_t *payload = nullptr; size_t plen = 0;
    for (int i = 0; i < UR_MULTISIG_PARTS_N; i++)
        ur_decoder_add(&dec, UR_MULTISIG_PARTS[i], strlen(UR_MULTISIG_PARTS[i]), &payload, &plen);
    static uint8_t psbt[8192];
    memcpy(psbt, payload, plen);

    size_t count = ur_part_count(plen, 100);
    TEST_ASSERT_GREATER_THAN(1, count);
    static UrDecoder d2;
    ur_decoder_reset(&d2);
    char part[1200];
    UrResult r = UR_NOT_UR;
    const uint8_t *p2 = nullptr; size_t pl2 = 0;
    for (uint32_t seq = 1; seq <= count; seq++) {
        size_t n = ur_encode_part(psbt, plen, 100, seq, part, sizeof(part));
        TEST_ASSERT_GREATER_THAN(0, n);
        r = ur_decoder_add(&d2, part, n, &p2, &pl2);
    }
    TEST_ASSERT_EQUAL(UR_COMPLETE, r);
    TEST_ASSERT_EQUAL(plen, pl2);
    TEST_ASSERT_EQUAL_MEMORY(psbt, p2, plen);
}

void test_encode_large_part() {
    // The full-screen QR's 2 px size sends 690 bytes a part: more than we read
    // ourselves (256), so only its shape is checked here; e2e reads it back.
    static uint8_t msg[5777];
    for (size_t i = 0; i < sizeof(msg); i++) msg[i] = uint8_t(i * 31 + 7);
    static char big[1600];
    TEST_ASSERT_EQUAL(9, ur_part_count(sizeof(msg), 690));
    size_t n = ur_encode_part(msg, sizeof(msg), 690, 1, big, sizeof(big));
    TEST_ASSERT_GREATER_THAN(2 * 690, n);
    TEST_ASSERT_EQUAL_STRING_LEN("UR:CRYPTO-PSBT/1-9/", big, 19);
    TEST_ASSERT_EQUAL(0, ur_encode_part(msg, sizeof(msg), UR_MAX_SEND_FRAGMENT + 1, 1, big, sizeof(big)));
}

void test_encode_fountain() {
    // A camera that joins after the pure fragments, or misses some, completes
    // from the fountain-coded parts that follow them.
    ur_decoder_reset(&dec);
    const uint8_t *payload = nullptr; size_t plen = 0;
    for (int i = 0; i < UR_MULTISIG_PARTS_N; i++)
        ur_decoder_add(&dec, UR_MULTISIG_PARTS[i], strlen(UR_MULTISIG_PARTS[i]), &payload, &plen);
    static uint8_t psbt[8192];
    memcpy(psbt, payload, plen);
    size_t count = ur_part_count(plen, 64);
    char part[1200];
    for (uint32_t skip = 0; skip < 2; skip++) {   // 0: none of the pure parts; 1: every other one
        static UrDecoder d2;
        ur_decoder_reset(&d2);
        UrResult r = UR_NOT_UR;
        const uint8_t *p2 = nullptr; size_t pl2 = 0;
        uint32_t seq = skip ? 1 : uint32_t(count) + 1;
        for (; seq < 10 * count && r != UR_COMPLETE; seq++) {
            if (skip && seq <= count && seq % 2) continue;
            size_t n = ur_encode_part(psbt, plen, 64, seq, part, sizeof(part));
            TEST_ASSERT_GREATER_THAN(0, n);
            r = ur_decoder_add(&d2, part, n, &p2, &pl2);
        }
        TEST_ASSERT_EQUAL(UR_COMPLETE, r);
        TEST_ASSERT_EQUAL(plen, pl2);
        TEST_ASSERT_EQUAL_MEMORY(psbt, p2, plen);
        printf("fountain, skip=%u: %u fragments, complete at part %u\n", unsigned(skip), unsigned(count), unsigned(seq - 1));
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_decode_multipart);
    RUN_TEST(test_corrupt_part_rejected);
    RUN_TEST(test_not_ur);
    RUN_TEST(test_encode_roundtrip);
    RUN_TEST(test_encode_fountain);
    RUN_TEST(test_encode_large_part);
    RUN_TEST(test_out_of_range_parts_rejected);
    RUN_TEST(test_too_big_message);
    RUN_TEST(test_top_draw_stays_in_range);
    return UNITY_END();
}
