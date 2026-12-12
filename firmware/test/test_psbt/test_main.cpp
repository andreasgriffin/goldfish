// PSBT review/signing against SeedSigner's single-frame testnet vector, and
// its native segwit 2-of-3 multisig test wallet.
// Run: pio test -e test
#include <unity.h>
#include <stdio.h>
#include <string.h>
#include <wally_core.h>
#include <wally_bip32.h>
#include <wally_bip39.h>
#include <wally_crypto.h>
#include <wally_psbt.h>
#include <wally_psbt_members.h>
#include <wally_transaction.h>
#include <string>
#include "../../src/app/multisig.h"
#include "../../src/app/psbt_review.h"
#include "../../src/app/ur.h"
#include "../../src/app/wallet.h"
#include "../fixtures/mixed_network_vectors.h"
#include "../fixtures/multisig_vectors.h"
#include "../fixtures/seedsigner_vectors.h"

static uint8_t raw[4096];
static size_t raw_len;

static void load_seed(const char *mnemonic) {
    SeedEntropy e;
    memset(&e, 0, sizeof(e));
    TEST_ASSERT_EQUAL(WALLY_OK, bip39_mnemonic_to_bytes(nullptr, mnemonic, e.bytes, sizeof(e.bytes), &e.len));
    TEST_ASSERT_TRUE(e.len == 16 || e.len == 32);
    TEST_ASSERT_TRUE(wallet_load(e));
}

// SeedSigner's frame as a wallet app has to send it: with the transaction its
// coin comes from. The transaction and its signature stay the same.
static void load_singlesig_frame(bool previous_tx = true) {
    TEST_ASSERT_EQUAL(WALLY_OK, wally_base64_to_bytes(SINGLESIG_FRAME, 0, raw, sizeof(raw), &raw_len));
    TEST_ASSERT_GREATER_THAN(0, raw_len);
    if (!previous_tx) return;
    struct wally_psbt *p = nullptr;
    struct wally_tx *prev = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_bytes(raw, raw_len, 0, &p));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_from_hex(SINGLESIG_PREVIOUS_TX, 0, &prev));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_utxo(p, 0, prev));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_to_bytes(p, 0, raw, sizeof(raw), &raw_len));
    wally_tx_free(prev);
    wally_psbt_free(p);
}

void setUp() {
    multisig_clear();
    load_singlesig_frame();
}

// A segwit v0 signature commits to its own input's amount only. One amount
// on the PSBT's word is safe (given falsely, its signature is invalid), and
// Sparrow's QR sends none: SeedSigner's bare frame, one input, is signed.
void test_one_input_without_previous_tx_signed() {
    load_seed(SINGLESIG_MNEMONIC);
    load_singlesig_frame(false);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL_UINT64(143, r.fee);
    TEST_ASSERT_EQUAL(1, psbt_sign());
}

void test_review_matches_seedsigner() {
    load_seed(SINGLESIG_MNEMONIC);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_TRUE(r.testnet);
    TEST_ASSERT_EQUAL_UINT64(25000, r.input_total);
    TEST_ASSERT_EQUAL_UINT64(24857, r.spend);     // SeedSigner: spend_amount
    TEST_ASSERT_EQUAL_UINT64(0, r.change);
    TEST_ASSERT_EQUAL_UINT64(143, r.fee);
    TEST_ASSERT_EQUAL_UINT32(2, r.fee_rate);       // 143 / 141 vB (two P2WPKH outputs), rounded up
    TEST_ASSERT_EQUAL(FEE_OK, r.fee_level);
    TEST_ASSERT_EQUAL(2, r.n_outputs);
}

// The signed PSBT, trimmed to the transaction and the signature. The same
// bytes uBitcoin produced before the move to libwally.
static const char SIGNED[] =
    "70736274ff010072020000000100e8e5ecbed8722b354904c6c161b089afd4e2b571803dc7f6d18d8403fb451a0100000000"
    "fdffffff02983a00000000000017a91456e55911c769436ce00016bd75150d6070f856e68781260000000000001600141a2c"
    "4e2dd096c3460e2936799c7fe7005887326b0000000000220203f665119bd0b9b6fa3e67272bebe59ddf1a7ed627ad0f301d"
    "84b1b03f2d0e9eb547304402202507d0e0d7986bc711575faca13864dca01f29326b1b725d65eae72d08fa487c0220432daa"
    "2df9215e3f0079600c924bd03ce6ea5a588e407fe3e79928e2c7958c1a01000000";

static void test_signed_ur_exports_seedsigner_transaction() {
    load_seed(SINGLESIG_MNEMONIC);
    PsbtReview review;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &review));
    TEST_ASSERT_EQUAL(1, psbt_sign());
    uint8_t bytes[512];
    const size_t len = psbt_serialize(bytes, sizeof(bytes));
    psbt_clear();
    TEST_ASSERT_EQUAL_UINT32(233, len);

    // Exercise the cached-checksum encoder used by the signed QR screen.
    // CRC32 over CBOR 0x58 0xe9 followed by the uBitcoin signed golden vector.
    const uint32_t checksum = ur_checksum(bytes, len);
    TEST_ASSERT_EQUAL_HEX32(0xe91fc478, checksum);
    const size_t fragment_len = 30;
    TEST_ASSERT_EQUAL_UINT32(8, ur_part_count(len, fragment_len));
    static UrDecoder decoder;
    ur_decoder_reset(&decoder);
    const uint8_t *payload = nullptr;
    size_t payload_len = 0;
    for (unsigned seq = 1; seq <= 8; ++seq) {
        char frame[128], prefix[32];
        const size_t n = ur_encode_part(bytes, len, fragment_len, seq, checksum, frame, sizeof(frame));
        TEST_ASSERT_GREATER_THAN(0, n);
        snprintf(prefix, sizeof(prefix), "UR:CRYPTO-PSBT/%u-8/", seq);
        TEST_ASSERT_EQUAL_STRING_LEN(prefix, frame, strlen(prefix));
        TEST_ASSERT_EQUAL(seq == 8 ? UR_COMPLETE : UR_PROGRESS,
                          ur_decoder_add(&decoder, frame, n, &payload, &payload_len));
    }
    TEST_ASSERT_EQUAL(UR_TYPE_PSBT, decoder.type);
    TEST_ASSERT_NOT_NULL(payload);
    TEST_ASSERT_EQUAL_UINT32(233, payload_len);
    uint8_t expected[(sizeof(SIGNED) - 1) / 2];
    size_t expected_len = 0;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_hex_to_bytes(SIGNED, expected, sizeof(expected), &expected_len));
    TEST_ASSERT_EQUAL(expected_len, payload_len);
    TEST_ASSERT_EQUAL_MEMORY(expected, payload, expected_len);
}

void test_sign_adds_signature() {
    load_seed(SINGLESIG_MNEMONIC);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(1, psbt_sign());
    static uint8_t out[8192];
    size_t n = psbt_serialize(out, sizeof(out));
    static char hex[2 * sizeof(out) + 1];
    for (size_t i = 0; i < n; i++) snprintf(hex + 2 * i, 3, "%02x", out[i]);
    TEST_ASSERT_EQUAL_STRING(SIGNED, hex);
    // Signing again changes nothing: still the one signature.
    TEST_ASSERT_EQUAL(1, psbt_sign());
    static uint8_t again[8192];
    TEST_ASSERT_EQUAL(n, psbt_serialize(again, sizeof(again)));
    TEST_ASSERT_EQUAL_MEMORY(out, again, n);
    TEST_ASSERT_EQUAL(0, psbt_serialize(again, n - 1));   // doesn't fit
    psbt_clear();
}

void test_wrong_seed_rejected() {
    SeedEntropy e;
    memset(&e, 0, sizeof(e));
    e.len = 16;                                   // "abandon ... about"
    TEST_ASSERT_TRUE(wallet_load(e));
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_NOT_OUR_SEED, psbt_load(raw, raw_len, &r));
}

void test_fee_rate() {
    TEST_ASSERT_EQUAL_UINT32(0, psbt_fee_rate(0, 141));
    TEST_ASSERT_EQUAL_UINT32(1, psbt_fee_rate(141, 141));
    TEST_ASSERT_EQUAL_UINT32(2, psbt_fee_rate(142, 141));           // rounds up
    TEST_ASSERT_EQUAL_UINT32(10, psbt_fee_rate(2090, 209));
    TEST_ASSERT_EQUAL_UINT32(68, psbt_input_vsize(0, 0));           // P2WPKH
    TEST_ASSERT_EQUAL_UINT32(105, psbt_input_vsize(2, 3));          // 41 + (2 + 146 + 1 + 105) / 4, rounded up
    TEST_ASSERT_EQUAL_UINT32(445, psbt_input_vsize(15, 15));        // 513-byte script: 3-byte length
}

// A consolidation into a change address is judged against the change, not 0.
void test_fee_base() {
    PsbtReview r = {};
    r.change = 5000;
    TEST_ASSERT_EQUAL_UINT64(5000, psbt_fee_base(r));
    TEST_ASSERT_EQUAL(FEE_OK, psbt_fee_level(200, psbt_fee_base(r), 1));
    r.self = 3000;
    TEST_ASSERT_EQUAL_UINT64(3000, psbt_fee_base(r));
    r.spend = 1000;
    TEST_ASSERT_EQUAL_UINT64(1000, psbt_fee_base(r));
}

void test_fee_level() {
    // By share of the amount
    TEST_ASSERT_EQUAL(FEE_OK, psbt_fee_level(0, 0, 0));
    TEST_ASSERT_EQUAL(FEE_OK, psbt_fee_level(143, 24857, 1));
    TEST_ASSERT_EQUAL(FEE_OK, psbt_fee_level(9999, 100000, 5));
    TEST_ASSERT_EQUAL(FEE_HIGH, psbt_fee_level(10000, 100000, 5));          // exactly 10%
    TEST_ASSERT_EQUAL(FEE_HIGH, psbt_fee_level(49999, 100000, 5));
    TEST_ASSERT_EQUAL(FEE_VERY_HIGH, psbt_fee_level(50000, 100000, 5));     // exactly 50%
    TEST_ASSERT_EQUAL(FEE_VERY_HIGH, psbt_fee_level(1, 0, 1));              // fee, nothing sent
    // By rate, when the amount is big enough to hide the fee
    TEST_ASSERT_EQUAL(FEE_OK, psbt_fee_level(7000, 100000000, 49));
    TEST_ASSERT_EQUAL(FEE_HIGH, psbt_fee_level(7100, 100000000, 50));
    TEST_ASSERT_EQUAL(FEE_HIGH, psbt_fee_level(70000, 100000000, 499));
    TEST_ASSERT_EQUAL(FEE_VERY_HIGH, psbt_fee_level(70500, 100000000, 500));
}

void test_garbage_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    uint8_t junk[64];
    memset(junk, 0x42, sizeof(junk));
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_PARSE_FAILED, psbt_load(junk, sizeof(junk), &r));
}

// Output 1 of SINGLESIG_FRAME (₿9,857) pays our own m/84h/1h/0h/1/0, but the
// frame has no output metadata, so it's reviewed as a spend. This appends a
// BIP32 derivation to that output's map (the last byte of the PSBT is its
// terminator) with our fingerprint, `path` and the real pubkey at it, and
// points the output script at `hash` (nullptr: the key at `path`).
static const uint32_t H = 0x80000000;

// P2WPKH script and pubkey of the loaded seed's key at `path`.
static void p2wpkh_at(const uint32_t path[5], uint8_t pub[33], uint8_t script[22]) {
    struct ext_key k;
    TEST_ASSERT_EQUAL(WALLY_OK, bip32_key_from_parent_path(wallet_root(), path, 5, BIP32_FLAG_KEY_PRIVATE, &k));
    memcpy(pub, k.pub_key, 33);
    script[0] = 0x00;
    script[1] = 20;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_hash160(k.pub_key, 33, script + 2, 20));
}

// Needs the seed loaded.
static void claim_output(const uint32_t path[5], const uint8_t *hash = nullptr) {
    const uint32_t change0[] = {H + 84, H + 1, H, 1, 0};
    uint8_t pub[33], was[22], now[22];
    p2wpkh_at(change0, pub, was);
    p2wpkh_at(path, pub, now);

    uint8_t *spk = nullptr;                       // in the unsigned tx
    for (size_t i = 0; i + sizeof(was) <= raw_len && !spk; i++)
        if (memcmp(raw + i, was, sizeof(was)) == 0) spk = raw + i;
    TEST_ASSERT_NOT_NULL(spk);
    memcpy(spk + 2, hash ? hash : now + 2, 20);

    uint8_t *p = raw + raw_len - 1;               // output 1's map terminator
    TEST_ASSERT_EQUAL(0x00, *p);
    *p++ = 34;                                    // key: type + compressed pubkey
    *p++ = 0x02;                                  // PSBT_OUT_BIP32_DERIVATION
    memcpy(p, pub, 33);
    p += 33;
    *p++ = 4 + 5 * 4;                             // value: fingerprint + path
    wallet_fingerprint(p);
    p += 4;
    for (int i = 0; i < 5; i++)
        for (int b = 0; b < 4; b++) *p++ = uint8_t(path[i] >> (8 * b));   // little-endian
    *p++ = 0x00;
    raw_len = p - raw;
}

static void expect_suspicious() {
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_SUSPICIOUS, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_TRUE(r.outputs[1].suspicious);
    TEST_ASSERT_FALSE(r.outputs[1].is_change);
    TEST_ASSERT_FALSE(r.outputs[1].is_self);
    TEST_ASSERT_EQUAL_UINT64(0, r.change);
    TEST_ASSERT_EQUAL_UINT64(0, r.self);
}

// Our real pubkey and path attached to an output that pays someone else.
void test_foreign_script_with_our_derivation_is_suspicious() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t path[] = {H + 84, H + 1, H, 1, 0};
    uint8_t foreign[20];
    memset(foreign, 0x11, sizeof(foreign));       // P2WPKH of a key we don't have
    claim_output(path, foreign);
    expect_suspicious();
}

void test_real_change_is_change() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t path[] = {H + 84, H + 1, H, 1, 0};
    claim_output(path);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_TRUE(r.outputs[1].is_change);
    TEST_ASSERT_FALSE(r.outputs[1].suspicious);
    TEST_ASSERT_EQUAL_STRING("m/84h/1h/0h/1/0", r.outputs[1].path);
    TEST_ASSERT_EQUAL_UINT64(9857, r.change);
    TEST_ASSERT_EQUAL_UINT64(15000, r.spend);
    TEST_ASSERT_EQUAL_UINT64(143, r.fee);
}

void test_receive_address_is_self() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t path[] = {H + 84, H + 1, H, 0, 3};
    claim_output(path);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_TRUE(r.outputs[1].is_self);
    TEST_ASSERT_FALSE(r.outputs[1].is_change);
    TEST_ASSERT_EQUAL_STRING("m/84h/1h/0h/0/3", r.outputs[1].path);
    TEST_ASSERT_EQUAL_UINT64(9857, r.self);
    TEST_ASSERT_EQUAL_UINT64(0, r.change);
    TEST_ASSERT_EQUAL_UINT64(15000, r.spend);
}

// Really our key and script, but at paths a BIP84 wallet never scans.
void test_our_key_at_odd_path_is_suspicious() {
    const uint32_t paths[][5] = {
        {H + 84, H + 1, H, 2, 0},                 // not receive or change
        {H + 84, H + 1, H, 1, H + 0},             // hardened index
        {H + 84, H + 0, H, 1, 0},                 // mainnet coin, testnet inputs
        {H + 44, H + 1, H, 1, 0},                 // not BIP84
        {H + 84, H + 1, 0, 1, 0},                 // unhardened account
    };
    for (const auto &path : paths) {
        setUp();
        load_seed(SINGLESIG_MNEMONIC);
        claim_output(path);
        expect_suspicious();
    }
}

// One coin of ours at `in_path` (50,000) spent to somebody else (30,000) and
// to our own key at `out_path` (19,000), both paths in the PSBT. Needs the
// seed loaded.
static void spend_with_change(const uint32_t in_path[5], const uint32_t out_path[5]) {
    uint8_t to[22] = {0x00, 20}, txid[32], fp[4], pub[33], script[22];
    memset(to + 2, 0x11, 20);
    memset(txid, 0x22, sizeof(txid));
    wallet_fingerprint(fp);

    struct wally_tx *tx = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_init_alloc(2, 0, 1, 2, &tx));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_input(tx, txid, 32, 0, 0xfffffffd, nullptr, 0, nullptr, 0));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(tx, 30000, to, sizeof(to), 0));
    p2wpkh_at(out_path, pub, script);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(tx, 19000, script, sizeof(script), 0));

    struct wally_psbt *p = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_tx(tx, 0, 0, &p));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_output_keypath(p, 1, pub, sizeof(pub), fp, sizeof(fp), out_path, 5));
    struct wally_tx_output utxo;
    p2wpkh_at(in_path, pub, script);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_output_init(50000, script, sizeof(script), &utxo));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_witness_utxo(p, 0, &utxo));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_input_keypath(p, 0, pub, sizeof(pub), fp, sizeof(fp), in_path, 5));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_to_bytes(p, 0, raw, sizeof(raw), &raw_len));
    wally_psbt_free(p);
    wally_tx_free(tx);
}

// Loads it: ours on chain `chain` (1 change, 0 receive), far or not, and
// signed either way: far is a warning on the screen, not a refusal.
static void expect_ours(int chain, bool far, const char *path) {
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(chain == 1, r.outputs[1].is_change);
    TEST_ASSERT_EQUAL(chain == 0, r.outputs[1].is_self);
    TEST_ASSERT_EQUAL_MESSAGE(far, r.outputs[1].far, path);
    TEST_ASSERT_EQUAL_STRING(path, r.outputs[1].path);
    TEST_ASSERT_FALSE(r.outputs[0].far);
    TEST_ASSERT_EQUAL_UINT64(19000, chain ? r.change : r.self);
    TEST_ASSERT_EQUAL(1, psbt_sign());
}

// Below PSBT_FREE_INDEXES an address of ours is ordinary with no input to
// vouch for it (a raised gap limit finds it); from there on it is flagged.
void test_index_past_the_free_indexes_is_far() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t in[] = {H + 84, H, H, 0, 0};
    const uint32_t c99[] = {H + 84, H, H, 1, 99}, c100[] = {H + 84, H, H, 1, 100};
    const uint32_t r99[] = {H + 84, H, H, 0, 99}, r100[] = {H + 84, H, H, 0, 100};
    const uint32_t huge[] = {H + 84, H, H, 1, 2000000000};
    spend_with_change(in, c99); expect_ours(1, false, "m/84h/0h/0h/1/99");
    spend_with_change(in, c100); expect_ours(1, true, "m/84h/0h/0h/1/100");
    spend_with_change(in, r99); expect_ours(0, false, "m/84h/0h/0h/0/99");
    spend_with_change(in, r100); expect_ours(0, true, "m/84h/0h/0h/0/100");
    spend_with_change(in, huge); expect_ours(1, true, "m/84h/0h/0h/1/2000000000");
    PsbtReview r;
    psbt_load(raw, raw_len, &r);
    TEST_ASSERT_EQUAL_UINT32(2000000000, r.outputs[1].index);
}

// An input at index n shows the wallet got that far, so its scan reaches n +
// PSBT_GAP_LIMIT, on either chain: receive and change grow at their own pace.
void test_an_input_vouches_for_the_next_indexes() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t in_c150[] = {H + 84, H, H, 1, 150}, in_r150[] = {H + 84, H, H, 0, 150};
    const uint32_t c170[] = {H + 84, H, H, 1, 170}, c171[] = {H + 84, H, H, 1, 171};
    const uint32_t r170[] = {H + 84, H, H, 0, 170}, r171[] = {H + 84, H, H, 0, 171};
    spend_with_change(in_c150, c170); expect_ours(1, false, "m/84h/0h/0h/1/170");
    spend_with_change(in_c150, c171); expect_ours(1, true, "m/84h/0h/0h/1/171");
    spend_with_change(in_r150, r170); expect_ours(0, false, "m/84h/0h/0h/0/170");
    spend_with_change(in_r150, r171); expect_ours(0, true, "m/84h/0h/0h/0/171");
    spend_with_change(in_r150, c170); expect_ours(1, false, "m/84h/0h/0h/1/170");
    spend_with_change(in_c150, r171); expect_ours(0, true, "m/84h/0h/0h/0/171");
}

// A coin sent to a high index of ours on purpose must not vouch for the ones
// after it: from PSBT_SCAN_LIMIT on, an index is far whatever is spent.
void test_no_input_vouches_past_the_scan_limit() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t in990[] = {H + 84, H, H, 1, 990}, in5000[] = {H + 84, H, H, 1, 5000};
    const uint32_t c999[] = {H + 84, H, H, 1, 999}, c1000[] = {H + 84, H, H, 1, 1000}, c5001[] = {H + 84, H, H, 1, 5001};
    spend_with_change(in990, c999); expect_ours(1, false, "m/84h/0h/0h/1/999");
    spend_with_change(in990, c1000); expect_ours(1, true, "m/84h/0h/0h/1/1000");
    spend_with_change(in5000, c5001); expect_ours(1, true, "m/84h/0h/0h/1/5001");
}

// Our key, but in an account the transaction doesn't spend from: with the
// account free too, nobody would find it. Refused, at any index.
void test_output_in_another_account_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t in[] = {H + 84, H, H, 0, 0};
    const uint32_t outs[][5] = {
        {H + 84, H, H + 1, 1, 0},
        {H + 84, H, H + 1, 0, 0},
        {H + 84, H, H + 1987654321, 1, 2000000000},
    };
    for (const auto &out : outs) {
        spend_with_change(in, out);
        PsbtReview r;
        TEST_ASSERT_EQUAL(PSBT_OTHER_ACCOUNT, psbt_load(raw, raw_len, &r));
        TEST_ASSERT_FALSE(r.outputs[1].is_change || r.outputs[1].is_self);
        TEST_ASSERT_EQUAL_UINT64(0, r.change + r.self);
        TEST_ASSERT_EQUAL(0, psbt_sign());
    }
    // The same account as the input, other than account 0: fine.
    const uint32_t in5[] = {H + 84, H, H + 5, 0, 0}, out5[] = {H + 84, H, H + 5, 1, 0};
    spend_with_change(in5, out5);
    expect_ours(1, false, "m/84h/0h/5h/1/0");
}

// Re-serializes the PSBT in `raw` after changing it with libwally.
static void edit_psbt(void (*edit)(struct wally_psbt *)) {
    struct wally_psbt *p = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_bytes(raw, raw_len, 0, &p));
    edit(p);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_to_bytes(p, 0, raw, sizeof(raw), &raw_len));
    wally_psbt_free(p);
}

// A sighash other than ALL would leave outputs out of the signature: what the
// screen showed is then not what was signed.
void test_other_sighash_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    PsbtReview r;
    edit_psbt([](struct wally_psbt *p) {
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_sighash(p, 0, WALLY_SIGHASH_NONE));
    });
    TEST_ASSERT_EQUAL(PSBT_SIGHASH, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());

    setUp();
    edit_psbt([](struct wally_psbt *p) {
        TEST_ASSERT_EQUAL(WALLY_OK,
                          wally_psbt_set_input_sighash(p, 0, WALLY_SIGHASH_ALL | WALLY_SIGHASH_ANYONECANPAY));
    });
    TEST_ASSERT_EQUAL(PSBT_SIGHASH, psbt_load(raw, raw_len, &r));

    setUp();                                      // ALL, spelled out, is fine
    edit_psbt([](struct wally_psbt *p) {
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_sighash(p, 0, WALLY_SIGHASH_ALL));
    });
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(1, psbt_sign());
    psbt_clear();
}

// A PSBT that already carries our signature still counts as signed.
void test_already_signed() {
    load_seed(SINGLESIG_MNEMONIC);
    edit_psbt([](struct wally_psbt *p) {
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_sign_bip32(p, wallet_root(), EC_FLAG_GRIND_R));
        TEST_ASSERT_EQUAL(1, p->inputs[0].signatures.num_items);
    });
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(1, psbt_sign());
    static uint8_t out[8192];
    TEST_ASSERT_GREATER_THAN(0, psbt_serialize(out, sizeof(out)));
    psbt_clear();
}

// The same transaction as PSBT v2: amounts and scripts live in the output maps.
void test_psbt_v2() {
    load_seed(SINGLESIG_MNEMONIC);
    edit_psbt([](struct wally_psbt *p) {
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_version(p, 0, WALLY_PSBT_VERSION_2));
    });
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_TRUE(r.testnet);
    TEST_ASSERT_EQUAL_UINT64(25000, r.input_total);
    TEST_ASSERT_EQUAL_UINT64(24857, r.spend);
    TEST_ASSERT_EQUAL_UINT64(143, r.fee);
    TEST_ASSERT_EQUAL(2, r.n_outputs);
    TEST_ASSERT_EQUAL_UINT64(15000, r.outputs[0].amount);
    TEST_ASSERT_EQUAL_STRING("2N1Agr9voB5g4BhaTihLCuGFTFbbPBHVt7T", r.outputs[0].address);
    TEST_ASSERT_EQUAL_STRING("tb1qrgkyutwsjmp5vr3fxeuecll8qpvgwvnth2wa5k", r.outputs[1].address);
    TEST_ASSERT_EQUAL(1, psbt_sign());
    psbt_clear();
}

// An input that brings the whole previous transaction instead of a witness
// UTXO: the amount is in there, and libwally signs it the same way.
void test_non_witness_utxo_input() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t path[] = {H + 84, H + 1, H, 0, 0};
    uint8_t pub[33], ours[22], theirs[22] = {0x00, 20};
    p2wpkh_at(path, pub, ours);
    memset(theirs + 2, 0x11, 20);

    struct wally_tx *prev = nullptr, *tx = nullptr;
    uint8_t txid[32] = {0};
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_init_alloc(2, 0, 1, 1, &prev));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_input(prev, txid, 32, 0, 0xfffffffd, nullptr, 0, nullptr, 0));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(prev, 50000, ours, sizeof(ours), 0));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_get_txid(prev, txid, sizeof(txid)));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_init_alloc(2, 0, 1, 1, &tx));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_input(tx, txid, 32, 0, 0xfffffffd, nullptr, 0, nullptr, 0));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(tx, 49000, theirs, sizeof(theirs), 0));

    struct wally_psbt *p = nullptr;
    uint8_t fp[4];
    wallet_fingerprint(fp);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_tx(tx, 0, 0, &p));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_utxo(p, 0, prev));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_input_keypath(p, 0, pub, sizeof(pub), fp, sizeof(fp), path, 5));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_to_bytes(p, 0, raw, sizeof(raw), &raw_len));
    wally_psbt_free(p);
    wally_tx_free(tx);
    wally_tx_free(prev);

    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL_UINT64(50000, r.input_total);
    TEST_ASSERT_EQUAL_UINT64(49000, r.spend);
    TEST_ASSERT_EQUAL_UINT64(1000, r.fee);
    TEST_ASSERT_EQUAL(1, psbt_sign());
    psbt_clear();
}

// ------------------------------------------------------------ multisig
// 2-of-3 wsh(sortedmulti): 100,000,000 in; change 99,649,000 at 1/4, a
// self-transfer of 100,000 at 0/2, 250,000 to somebody else; fee 1,000.
static void load_multisig(const char *psbt_b64, const char *mnemonic = MS_MNEMONIC, bool descriptor = true) {
    load_seed(mnemonic);
    if (descriptor) TEST_ASSERT_EQUAL(MS_OK, multisig_load(MS_DESCRIPTOR, strlen(MS_DESCRIPTOR)));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_base64_to_bytes(psbt_b64, 0, raw, sizeof(raw), &raw_len));
}

void test_multisig_review() {
    load_multisig(MS_PSBT);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(2, r.ms_m);
    TEST_ASSERT_EQUAL(3, r.ms_n);
    TEST_ASSERT_TRUE(r.testnet);
    TEST_ASSERT_EQUAL_UINT64(100000000, r.input_total);
    TEST_ASSERT_EQUAL_UINT64(99649000, r.change);
    TEST_ASSERT_EQUAL_UINT64(100000, r.self);
    TEST_ASSERT_EQUAL_UINT64(250000, r.spend);
    TEST_ASSERT_EQUAL_UINT64(1000, r.fee);
    TEST_ASSERT_EQUAL_UINT32(5, r.fee_rate);   // ~240 vB: a 2-of-3 input is 105 vB, not P2WPKH's 68
    TEST_ASSERT_EQUAL(3, r.n_outputs);
    TEST_ASSERT_TRUE(r.outputs[0].is_change);
    TEST_ASSERT_EQUAL_STRING(MS_ADDR_CHANGE_4, r.outputs[0].address);
    TEST_ASSERT_EQUAL_STRING("m/48h/1h/0h/2h/1/4", r.outputs[0].path);
    TEST_ASSERT_TRUE(r.outputs[1].is_self);
    TEST_ASSERT_FALSE(r.outputs[2].is_change || r.outputs[2].is_self || r.outputs[2].suspicious);
    psbt_clear();
}

// Without the descriptor nothing in the PSBT can be checked: no review, no signature.
void test_multisig_needs_descriptor() {
    load_multisig(MS_PSBT, MS_MNEMONIC, false);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_NEEDS_DESCRIPTOR, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());
    psbt_clear();
}

// Is `der_sig` (DER plus sighash byte, hex) a signature by `pubkey` over input 0 of `p`?
static bool signs_input(struct wally_psbt *p, const uint8_t *pubkey, const uint8_t *der_sig, size_t der_len) {
    struct wally_tx *tx = nullptr;
    uint8_t hash[32], compact[EC_SIGNATURE_LEN], ws[MS_MAX_WITNESS_SCRIPT];
    size_t ws_len = 0;
    bool ok = der_len > 1 && der_sig[der_len - 1] == WALLY_SIGHASH_ALL &&
              wally_psbt_get_global_tx_alloc(p, &tx) == WALLY_OK &&
              wally_psbt_get_input_witness_script(p, 0, ws, sizeof(ws), &ws_len) == WALLY_OK && ws_len <= sizeof(ws) &&
              wally_psbt_get_input_signature_hash(p, 0, tx, ws, ws_len, 0, hash, sizeof(hash)) == WALLY_OK &&
              wally_ec_sig_from_der(der_sig, der_len - 1, compact, sizeof(compact)) == WALLY_OK &&
              wally_ec_sig_verify(pubkey, EC_PUBLIC_KEY_LEN, hash, sizeof(hash), EC_FLAG_ECDSA, compact,
                                  sizeof(compact)) == WALLY_OK;
    if (tx) wally_tx_free(tx);
    return ok;
}

// Our signature is valid for the transaction, over the same hash embit signed.
void test_multisig_sign() {
    load_multisig(MS_PSBT);
    struct wally_psbt *before = nullptr, *after = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_bytes(raw, raw_len, 0, &before));
    uint8_t pub[EC_PUBLIC_KEY_LEN], embit_sig[80];
    size_t n = 0, embit_len = 0;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_hex_to_bytes(MS_SIG_PUBKEY, pub, sizeof(pub), &n));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_hex_to_bytes(MS_SIG, embit_sig, sizeof(embit_sig), &embit_len));
    TEST_ASSERT_TRUE(signs_input(before, pub, embit_sig, embit_len));

    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(1, psbt_sign());
    static uint8_t out[8192];
    size_t out_len = psbt_serialize(out, sizeof(out));
    TEST_ASSERT_GREATER_THAN(0, out_len);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_bytes(out, out_len, 0, &after));
    TEST_ASSERT_EQUAL(1, after->inputs[0].signatures.num_items);
    const struct wally_map_item &sig = after->inputs[0].signatures.items[0];
    TEST_ASSERT_EQUAL(EC_PUBLIC_KEY_LEN, sig.key_len);
    TEST_ASSERT_EQUAL_MEMORY(pub, sig.key, EC_PUBLIC_KEY_LEN);
    TEST_ASSERT_TRUE(signs_input(before, pub, sig.value, sig.value_len));
    wally_psbt_free(before);
    wally_psbt_free(after);
    psbt_clear();
}

// ------------------------------------------------------------ nonces
// The device has no random number generator, so a signature's nonce can only
// come from the key and the transaction (RFC 6979, with libwally's low-R
// grinding, which is deterministic too). That is checkable from outside: a
// signer that hid data in its nonces could not keep giving the same bytes.

// Our signature on input 0 of the PSBT in `raw`, reviewed and signed from scratch.
static std::string sign_raw() {
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(1, psbt_sign());
    static uint8_t out[8192];
    size_t n = psbt_serialize(out, sizeof(out));
    TEST_ASSERT_GREATER_THAN(0, n);
    struct wally_psbt *p = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_bytes(out, n, 0, &p));
    TEST_ASSERT_EQUAL(1, p->inputs[0].signatures.num_items);
    const struct wally_map_item &sig = p->inputs[0].signatures.items[0];
    std::string der((const char *)sig.value, sig.value_len);
    wally_psbt_free(p);
    psbt_clear();
    return der;
}

// r of a DER signature (30 len 02 rlen r 02 slen s, then the sighash byte):
// the x coordinate of the nonce point, so the same r means the same nonce.
static std::string sig_r(const std::string &der) {
    TEST_ASSERT_TRUE(der.size() > 4 && der[0] == 0x30 && der[2] == 0x02 && size_t(4 + der[3]) < der.size());
    return der.substr(4, size_t(der[3]));
}

// A signature equals the one another implementation gives, byte for byte.
static void assert_sig_is(const char *hex, const std::string &der) {
    uint8_t want[80];
    size_t want_len = 0;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_hex_to_bytes(hex, want, sizeof(want), &want_len));
    TEST_ASSERT_EQUAL(want_len, der.size());
    TEST_ASSERT_EQUAL_MEMORY(want, der.data(), want_len);
}

// Low R: r fits in 32 bytes with its top bit clear, so DER needs no 0x00 pad.
static void assert_low_r(const std::string &der) {
    const std::string r = sig_r(der);
    TEST_ASSERT_TRUE(r.size() <= 32);
    TEST_ASSERT_TRUE((uint8_t)r[0] < 0x80);
}

// The same seed and PSBT give the same signature, byte for byte, also after
// the seed was wiped and loaded again.
void test_signing_is_deterministic() {
    load_seed(SINGLESIG_MNEMONIC);
    const std::string first = sign_raw();
    TEST_ASSERT_TRUE(first == sign_raw());
    wallet_wipe();
    load_seed(SINGLESIG_MNEMONIC);
    TEST_ASSERT_TRUE(first == sign_raw());
    // And the very bytes embit's RFC 6979 gives (its r is already low, so
    // grinding changes nothing).
    assert_sig_is(SINGLESIG_SIG, first);

    // Multisig: the same.
    load_multisig(MS_PSBT);
    const std::string ms = sign_raw();
    wallet_wipe();
    multisig_clear();
    load_multisig(MS_PSBT);
    TEST_ASSERT_TRUE(ms == sign_raw());
    assert_sig_is(MS_SIG, ms);
}

// With the locktime one higher, RFC 6979's first nonce gives a high R, so the
// signature is ground to a low one, as embit (and Bitcoin Core) grind it.
// Without grinding the signature would be a byte longer and still valid.
void test_low_r_grinding_matches_embit() {
    load_seed(SINGLESIG_MNEMONIC);
    edit_psbt([](struct wally_psbt *p) { p->tx->locktime += 1; });
    const std::string der = sign_raw();
    assert_low_r(der);
    assert_sig_is(SINGLESIG_SIG_LOCKTIME_1, der);
}

// Spend two synthetic outputs to the same P2WPKH key. Only the output index
// differs between the inputs, so the signer must distinguish their outpoints.
void test_same_key_two_inputs_sign_deterministically() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t path[] = {H + 84, H + 1, H, 0, 0};
    uint8_t pub[33], ours[22], fp[4];
    p2wpkh_at(path, pub, ours);
    wallet_fingerprint(fp);
    const uint8_t recipient[22] = {0x00, 20, 0x11};
    // Both inputs spend outputs of one previous transaction, attached in full.
    struct wally_tx *prev = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_init_alloc(2, 0, 1, 2, &prev));
    const uint8_t prev_in[32] = {0x42};
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_input(prev, prev_in, sizeof(prev_in), 0, 0xfffffffd, nullptr, 0, nullptr, 0));
    for (int i = 0; i < 2; i++)
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(prev, 25000, ours, sizeof(ours), 0));
    uint8_t txid[32];
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_get_txid(prev, txid, sizeof(txid)));
    struct wally_tx *tx = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_init_alloc(2, 0, 2, 1, &tx));
    for (uint32_t i = 0; i < 2; i++)
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_input(tx, txid, sizeof(txid), i, 0xfffffffd, nullptr, 0, nullptr, 0));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(tx, 49000, recipient, sizeof(recipient), 0));
    struct wally_psbt *p = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_tx(tx, 0, 0, &p));
    wally_tx_free(tx);
    struct wally_tx_output *utxo = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_output_init_alloc(25000, ours, sizeof(ours), &utxo));
    for (size_t i = 0; i < 2; i++) {
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_utxo(p, i, prev));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_witness_utxo(p, i, utxo));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_input_keypath(p, i, pub, sizeof(pub), fp, sizeof(fp), path, 5));
    }
    wally_tx_output_free(utxo);
    wally_tx_free(prev);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_to_bytes(p, 0, raw, sizeof(raw), &raw_len));
    wally_psbt_free(p);

    std::string first[2];
    for (int pass = 0; pass < 2; pass++) {
        PsbtReview r;
        TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));   // original unsigned bytes each time
        TEST_ASSERT_EQUAL(2, psbt_sign());
        uint8_t out[1024];
        size_t n = psbt_serialize(out, sizeof(out));
        TEST_ASSERT_GREATER_THAN(0, n);
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_bytes(out, n, 0, &p));
        TEST_ASSERT_EQUAL(2, p->num_inputs);
        for (size_t i = 0; i < 2; i++) {
            TEST_ASSERT_EQUAL(1, p->inputs[i].signatures.num_items);
            const auto &sig = p->inputs[i].signatures.items[0];
            TEST_ASSERT_EQUAL(sizeof(pub), sig.key_len);
            TEST_ASSERT_EQUAL_MEMORY(pub, sig.key, sizeof(pub));
            std::string der((const char *)sig.value, sig.value_len);
            if (pass == 0) first[i] = der;
            else TEST_ASSERT_TRUE(first[i] == der);
        }
        wally_psbt_free(p);
        psbt_clear();
    }
    TEST_ASSERT_TRUE(sig_r(first[0]) != sig_r(first[1]));
}

// The smallest change to the transaction gives another nonce. Two signatures
// by one key that share a nonce over different transactions give the key away.
void test_any_change_gives_another_nonce() {
    static void (*const edits[])(struct wally_psbt *) = {
        [](struct wally_psbt *p) { p->tx->outputs[0].satoshi -= 1; },   // one unit less in output 0, one more in fee
        [](struct wally_psbt *p) { p->tx->locktime += 1; },
        [](struct wally_psbt *p) { p->tx->inputs[0].sequence -= 1; },
        [](struct wally_psbt *p) {                                       // one bit of the address paid (the last output)
            struct wally_tx_output &o = p->tx->outputs[p->tx->num_outputs - 1];
            o.script[o.script_len - 1] ^= 1;
        },
    };
    for (int multi = 0; multi < 2; multi++) {
        std::string seen[1 + sizeof(edits) / sizeof(edits[0])];
        size_t n = 0;
        for (size_t e = 0; e <= sizeof(edits) / sizeof(edits[0]); e++) {
            wallet_wipe();
            setUp();
            if (multi) load_multisig(MS_PSBT);
            else load_seed(SINGLESIG_MNEMONIC);
            if (e) edit_psbt(edits[e - 1]);
            const std::string der = sign_raw();
            assert_low_r(der);
            const std::string r = sig_r(der);
            for (size_t k = 0; k < n; k++) TEST_ASSERT_TRUE(r != seen[k]);
            seen[n++] = r;
        }
    }
}

// A cosigner signed first: ours is added, theirs is kept.
void test_multisig_second_signature() {
    load_multisig(MS_PSBT_COSIGNED);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(1, psbt_sign());
    static uint8_t out[8192];
    size_t out_len = psbt_serialize(out, sizeof(out));
    struct wally_psbt *after = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_bytes(out, out_len, 0, &after));
    TEST_ASSERT_EQUAL(2, after->inputs[0].signatures.num_items);
    wally_psbt_free(after);
    psbt_clear();
}

// The other cosigner's seed reviews and signs the same transaction.
void test_multisig_other_cosigner() {
    load_multisig(MS_PSBT, MS_MNEMONIC_2);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL_UINT64(99649000, r.change);
    TEST_ASSERT_EQUAL(1, psbt_sign());
    psbt_clear();
}

// Change that keeps the wallet's key paths and witness script but pays another script.
void test_multisig_fake_change() {
    load_multisig(MS_PSBT_TAMPERED);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_SUSPICIOUS, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_TRUE(r.outputs[0].suspicious);
    TEST_ASSERT_FALSE(r.outputs[0].is_change);
    TEST_ASSERT_EQUAL_UINT64(0, r.change);
    TEST_ASSERT_EQUAL(0, psbt_sign());
    psbt_clear();
}

// The same keys as a 3-of-3 are a different wallet: its scripts differ.
void test_multisig_wrong_wallet() {
    load_seed(MS_MNEMONIC);
    std::string d = MS_DESCRIPTOR;
    d = d.substr(0, d.find('#'));
    d.replace(d.find("(2,"), 3, "(3,");
    TEST_ASSERT_EQUAL(MS_OK, multisig_load(d.c_str(), d.size()));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_base64_to_bytes(MS_PSBT, 0, raw, sizeof(raw), &raw_len));
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_WRONG_WALLET, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());
    psbt_clear();
}

// A single-sig transaction is reviewed as before with a descriptor loaded.
void test_single_sig_with_descriptor_loaded() {
    load_seed(MS_MNEMONIC);
    TEST_ASSERT_EQUAL(MS_OK, multisig_load(MS_DESCRIPTOR, strlen(MS_DESCRIPTOR)));
    load_seed(SINGLESIG_MNEMONIC);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, r.ms_m);
    TEST_ASSERT_EQUAL_UINT64(24857, r.spend);
    psbt_clear();
}

// A wallet app that has our key as a bare xpub, without its origin, writes
// fingerprint 00000000 or no key path at all. Still refused, but told apart
// from another seed's transaction so the user knows to re-add the key.
static void zero_our_fingerprints(struct wally_psbt *p) {
    uint8_t fp[4];
    wallet_fingerprint(fp);
    for (size_t i = 0; i < p->num_inputs; i++)
        for (size_t k = 0; k < p->inputs[i].keypaths.num_items; k++) {
            uint8_t *v = p->inputs[i].keypaths.items[k].value;
            if (memcmp(v, fp, 4) == 0) memset(v, 0, 4);
        }
}

void test_missing_fingerprint_told_apart() {
    load_seed(SINGLESIG_MNEMONIC);
    edit_psbt(zero_our_fingerprints);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_NO_FINGERPRINT, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());

    setUp();                                      // no key path at all
    edit_psbt([](struct wally_psbt *p) { wally_map_clear(&p->inputs[0].keypaths); });
    TEST_ASSERT_EQUAL(PSBT_NO_FINGERPRINT, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());

    // Multisig: the cosigners' fingerprints are there, ours is zeroed.
    load_seed(MS_MNEMONIC);
    TEST_ASSERT_EQUAL(MS_OK, multisig_load(MS_DESCRIPTOR, strlen(MS_DESCRIPTOR)));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_base64_to_bytes(MS_PSBT, 0, raw, sizeof(raw), &raw_len));
    edit_psbt(zero_our_fingerprints);
    TEST_ASSERT_EQUAL(PSBT_NO_FINGERPRINT, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());

    // Another wallet's input, one of whose cosigners is zeroed: ours isn't
    // among its keys, so it's "different wallet", not "missing fingerprint".
    TEST_ASSERT_EQUAL(WALLY_OK, wally_base64_to_bytes(MS_PSBT, 0, raw, sizeof(raw), &raw_len));
    edit_psbt([](struct wally_psbt *p) {
        uint8_t fp[4];
        wallet_fingerprint(fp);
        for (size_t k = 0; k < p->inputs[0].keypaths.num_items; k++) {
            uint8_t *v = p->inputs[0].keypaths.items[k].value;
            if (memcmp(v, fp, 4) == 0) memset(v, 0xee, 4);               // ours: someone else's now
            else if (memcmp(v, "\x03\xcd\x0a\x2b", 4) == 0) memset(v, 0, 4);
        }
    });
    TEST_ASSERT_EQUAL(PSBT_NOT_OUR_SEED, psbt_load(raw, raw_len, &r));
    psbt_clear();
}

// Past PSBT_MAX_OUTPUTS the review can't list every output: refused, with its
// own reason (not "unsupported wallet").
void test_too_many_outputs_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    edit_psbt([](struct wally_psbt *p) {
        static const uint8_t script[22] = {0x00, 20, 0x33};
        struct wally_tx_output o;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_output_init(1, script, sizeof(script), &o));
        // Pay one more output than fits, taken from the first one's amount.
        while (p->num_outputs <= PSBT_MAX_OUTPUTS) {
            p->tx->outputs[0].satoshi -= 1;
            TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_tx_output_at(p, uint32_t(p->num_outputs), 0, &o));
        }
    });
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_TOO_MANY_OUTPUTS, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());

    setUp();                                      // exactly PSBT_MAX_OUTPUTS is fine
    edit_psbt([](struct wally_psbt *p) {
        static const uint8_t script[22] = {0x00, 20, 0x33};
        struct wally_tx_output o;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_output_init(1, script, sizeof(script), &o));
        while (p->num_outputs < PSBT_MAX_OUTPUTS) {
            p->tx->outputs[0].satoshi -= 1;
            TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_tx_output_at(p, uint32_t(p->num_outputs), 0, &o));
        }
    });
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(PSBT_MAX_OUTPUTS, r.n_outputs);
    psbt_clear();
}

// Output 0 of SINGLESIG_FRAME (₿15,000 to someone else) paid to `script`
// instead, the amount unchanged.
static uint8_t pay_script[80];
static size_t pay_script_len;
static PsbtError pay_to(const uint8_t *script, size_t len, PsbtReview *r) {
    setUp();
    memcpy(pay_script, script, len);
    pay_script_len = len;
    edit_psbt([](struct wally_psbt *p) {
        struct wally_tx_output o;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_output_init(p->tx->outputs[0].satoshi, pay_script, pay_script_len, &o));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_remove_output(p, 0));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_tx_output_at(p, 0, 0, &o));
    });
    return psbt_load(raw, raw_len, r);
}

// Coins to a script with no address can't be shown for what they are: the
// screen would only say "(non-standard output)". Refused, never signed.
void test_output_without_address_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    uint8_t key[33];
    memset(key, 0x02, sizeof(key));
    uint8_t p2pk[35] = {33};
    memcpy(p2pk + 1, key, 33);
    p2pk[34] = 0xac;                              // <key> OP_CHECKSIG
    uint8_t bare_ms[37] = {0x51, 33};
    memcpy(bare_ms + 2, key, 33);
    bare_ms[35] = 0x51;
    bare_ms[36] = 0xae;                           // 1 <key> 1 OP_CHECKMULTISIG
    const uint8_t burn[] = {0x6a, 2, 'h', 'i'};   // OP_RETURN, with coins in it
    const uint8_t junk[] = {0xff, 0xff};
    const struct { const uint8_t *s; size_t n; } refused[] = {
        {p2pk, sizeof(p2pk)}, {bare_ms, sizeof(bare_ms)}, {burn, sizeof(burn)}, {junk, sizeof(junk)},
    };
    PsbtReview r;
    for (const auto &x : refused) {
        TEST_ASSERT_EQUAL(PSBT_NO_ADDRESS, pay_to(x.s, x.n, &r));
        TEST_ASSERT_EQUAL_STRING("(non-standard output)", r.outputs[0].address);
        TEST_ASSERT_EQUAL(0, psbt_sign());
    }

    // Every kind of address still pays: P2WPKH, P2WSH (a multisig wallet's),
    // P2TR, P2PKH and P2SH.
    uint8_t p2wpkh[22] = {0x00, 20}, p2wsh[34] = {0x00, 32}, p2tr[34] = {0x51, 32};
    uint8_t p2pkh[25] = {0x76, 0xa9, 20}, p2sh[23] = {0xa9, 20};
    memset(p2wpkh + 2, 0x11, 20);
    memset(p2wsh + 2, 0x22, 32);
    memset(p2tr + 2, 0x33, 32);
    memset(p2pkh + 3, 0x44, 20);
    p2pkh[23] = 0x88;
    p2pkh[24] = 0xac;
    memset(p2sh + 2, 0x55, 20);
    p2sh[22] = 0x87;
    const struct { const uint8_t *s; size_t n; const char *prefix; } paid[] = {
        {p2wpkh, sizeof(p2wpkh), "tb1q"}, {p2wsh, sizeof(p2wsh), "tb1q"}, {p2tr, sizeof(p2tr), "tb1p"},
        {p2pkh, sizeof(p2pkh), "m"}, {p2sh, sizeof(p2sh), "2"},
    };
    for (const auto &x : paid) {
        TEST_ASSERT_EQUAL(PSBT_OK, pay_to(x.s, x.n, &r));
        TEST_ASSERT_EQUAL(0, strncmp(r.outputs[0].address, x.prefix, strlen(x.prefix)));
        TEST_ASSERT_EQUAL_UINT64(15000 + 9857, r.spend);   // output 1, ours, comes without its path
        TEST_ASSERT_EQUAL(1, psbt_sign());
    }

    // Segwit versions and lengths without spending rules yet have an address,
    // but coins there are any miner's: version 2 and 16, and version 1 that
    // isn't taproot's 32 bytes (pay-to-anchor among them).
    uint8_t v2[34] = {0x52, 32}, v16[4] = {0x60, 2, 0x77, 0x77}, v1_short[22] = {0x51, 20};
    const uint8_t anchor[] = {0x51, 2, 0x4e, 0x73};
    memset(v2 + 2, 0x66, 32);
    memset(v1_short + 2, 0x88, 20);
    const struct { const uint8_t *s; size_t n; const char *prefix; } unknown[] = {
        {v2, sizeof(v2), "tb1z"}, {v16, sizeof(v16), "tb1s"}, {v1_short, sizeof(v1_short), "tb1p"},
        {anchor, sizeof(anchor), "tb1p"},
    };
    for (const auto &x : unknown) {
        TEST_ASSERT_EQUAL(PSBT_UNKNOWN_ADDRESS, pay_to(x.s, x.n, &r));
        TEST_ASSERT_EQUAL(0, strncmp(r.outputs[0].address, x.prefix, strlen(x.prefix)));
        TEST_ASSERT_EQUAL(0, psbt_sign());
    }

    // A data-only OP_RETURN moves nothing: still signed.
    setUp();
    edit_psbt([](struct wally_psbt *p) {
        static const uint8_t data[] = {0x6a, 2, 'h', 'i'};
        struct wally_tx_output o;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_output_init(0, data, sizeof(data), &o));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_tx_output_at(p, uint32_t(p->num_outputs), 0, &o));
    });
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(3, r.n_outputs);
    TEST_ASSERT_EQUAL(1, psbt_sign());

    // So does a pay-to-anchor of zero, as TRUC transactions carry.
    setUp();
    edit_psbt([](struct wally_psbt *p) {
        static const uint8_t anchor[] = {0x51, 2, 0x4e, 0x73};
        struct wally_tx_output o;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_output_init(0, anchor, sizeof(anchor), &o));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_tx_output_at(p, uint32_t(p->num_outputs), 0, &o));
    });
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(3, r.n_outputs);
    TEST_ASSERT_EQUAL(1, psbt_sign());
}

// Every error has its own text: none falls through to an empty screen.
void test_error_texts() {
    for (int e = PSBT_PARSE_FAILED; e <= PSBT_UNKNOWN_ADDRESS; e++)
        TEST_ASSERT_GREATER_THAN(20, strlen(psbt_error_text(PsbtError(e))));
}

// A made-up transaction that pays `amount` to `script` in its output 0, for
// an input to spend. *txid gets its id. Free it with wally_tx_free.
static struct wally_tx *funding_tx(const uint8_t *script, size_t script_len, uint64_t amount, uint8_t txid[32]) {
    struct wally_tx *prev = nullptr;
    uint8_t from[32];
    memset(from, 0x33, sizeof(from));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_init_alloc(2, 0, 1, 1, &prev));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_input(prev, from, 32, 0, 0xffffffff, nullptr, 0, nullptr, 0));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(prev, amount, script, script_len, 0));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_get_txid(prev, txid, 32));
    return prev;
}

// Two coins of ours (50,000 each, receive 0 and 1) spent to somebody else
// (99,000), each with its previous transaction or without.
static void two_coins(bool previous_0, bool previous_1) {
    const uint32_t paths[2][5] = {{H + 84, H + 1, H, 0, 0}, {H + 84, H + 1, H, 0, 1}};
    const bool previous[2] = {previous_0, previous_1};
    uint8_t to[22] = {0x00, 20}, fp[4], pub[2][33], script[2][22], txid[2][32];
    struct wally_tx *prev[2], *tx = nullptr;
    memset(to + 2, 0x11, 20);
    wallet_fingerprint(fp);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_init_alloc(2, 0, 2, 1, &tx));
    for (int i = 0; i < 2; i++) {
        p2wpkh_at(paths[i], pub[i], script[i]);
        prev[i] = funding_tx(script[i], sizeof(script[i]), 50000, txid[i]);
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_input(tx, txid[i], 32, 0, 0xfffffffd, nullptr, 0, nullptr, 0));
    }
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(tx, 99000, to, sizeof(to), 0));
    struct wally_psbt *p = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_tx(tx, 0, 0, &p));
    for (int i = 0; i < 2; i++) {
        struct wally_tx_output utxo;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_output_init(50000, script[i], sizeof(script[i]), &utxo));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_witness_utxo(p, i, &utxo));
        if (previous[i]) TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_utxo(p, i, prev[i]));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_input_keypath(p, i, pub[i], 33, fp, sizeof(fp), paths[i], 5));
        wally_tx_free(prev[i]);
    }
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_to_bytes(p, 0, raw, sizeof(raw), &raw_len));
    wally_psbt_free(p);
    wally_tx_free(tx);
}

// Two coins: a wallet app could ask twice for this payment, each time giving
// one input's amount falsely and the other's previous transaction, and
// combine the valid signature of each round into a transaction with a fee
// neither review showed. So with more than one input, each needs its previous
// transaction: none or only one of the two is refused, both signs.
void test_two_inputs_without_previous_tx_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    PsbtReview r;
    for (int with = 0; with < 3; with++) {
        two_coins(with == 1, with == 2);
        TEST_ASSERT_EQUAL(PSBT_NO_PREVIOUS_TX, psbt_load(raw, raw_len, &r));
        TEST_ASSERT_EQUAL(0, psbt_sign());
    }
    two_coins(true, true);
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL_UINT64(1000, r.fee);
    TEST_ASSERT_EQUAL(2, psbt_sign());
}

// Our fingerprint, path and real pubkey on an input whose script pays someone
// else: not our coin, so the whole transaction is refused (not signed).
void test_input_with_foreign_script_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    const uint32_t path[] = {H + 84, H + 1, H, 0, 0};
    uint8_t pub[33], ours[22], theirs[22] = {0x00, 20};
    p2wpkh_at(path, pub, ours);
    memset(theirs + 2, 0x11, 20);

    struct wally_tx *tx = nullptr;
    uint8_t txid[32];
    struct wally_tx *prev = funding_tx(theirs, sizeof(theirs), 50000, txid);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_init_alloc(2, 0, 1, 1, &tx));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_input(tx, txid, 32, 0, 0xfffffffd, nullptr, 0, nullptr, 0));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(tx, 49000, theirs, sizeof(theirs), 0));

    struct wally_psbt *p = nullptr;
    struct wally_tx_output utxo;
    uint8_t fp[4];
    wallet_fingerprint(fp);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_tx(tx, 0, 0, &p));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_output_init(50000, theirs, sizeof(theirs), &utxo));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_witness_utxo(p, 0, &utxo));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_utxo(p, 0, prev));
    wally_tx_free(prev);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_input_keypath(p, 0, pub, sizeof(pub), fp, sizeof(fp), path, 5));
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_to_bytes(p, 0, raw, sizeof(raw), &raw_len));
    wally_psbt_free(p);
    wally_tx_free(tx);

    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_NOT_OUR_SEED, psbt_load(raw, raw_len, &r));
}

// A transaction without outputs isn't valid: refused at review, not at signing.
void test_no_outputs_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    edit_psbt([](struct wally_psbt *p) {
        while (p->num_outputs) TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_remove_output(p, 0));
    });
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_PARSE_FAILED, psbt_load(raw, raw_len, &r));
}

// A finalized input drops partial signatures when serialized: the signed QR
// would carry no signature from us. Written into the raw bytes, since libwally
// strips the key paths of an input it finalizes itself.
void test_finalized_input_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    size_t at = 5;                                // after "psbt\xff": walk the global map
    while (raw[at] != 0x00) {
        TEST_ASSERT_TRUE(raw[at] < 0xfd);         // single-byte key length
        at += 1 + raw[at];
        size_t vlen = raw[at], skip = 1;
        if (vlen == 0xfd) { vlen = raw[at + 1] | (raw[at + 2] << 8); skip = 3; }
        at += skip + vlen;
    }
    at++;                                         // input 0's map starts here
    const uint8_t final_scriptsig[] = {0x01, 0x07, 0x01, 0x51};   // PSBT_IN_FINAL_SCRIPTSIG = OP_1
    memmove(raw + at + sizeof(final_scriptsig), raw + at, raw_len - at);
    memcpy(raw + at, final_scriptsig, sizeof(final_scriptsig));
    raw_len += sizeof(final_scriptsig);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_PARSE_FAILED, psbt_load(raw, raw_len, &r));
}

// A full previous transaction that isn't the one this input spends: the
// amount shown would come from the witness UTXO, signing from the other copy.
void test_mismatched_previous_tx_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    edit_psbt([](struct wally_psbt *p) {
        struct wally_tx *prev = nullptr;
        uint8_t txid[32] = {0}, script[22] = {0x00, 20};
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_init_alloc(2, 0, 1, 1, &prev));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_input(prev, txid, 32, 0, 0xfffffffd, nullptr, 0, nullptr, 0));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_tx_add_raw_output(prev, 300000, script, sizeof(script), 0));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_input_set_utxo(&p->inputs[0], prev));
        wally_tx_free(prev);
    });
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_PARSE_FAILED, psbt_load(raw, raw_len, &r));
}

// Scripts a native single-sig input never has: libwally would sign with them,
// so signing would fail (or sign something else) after review passed.
void test_extra_input_scripts_rejected() {
    static const uint8_t script[] = {0x00, 0x14, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    static uint8_t saved[4096];
    static size_t saved_len;
    load_seed(SINGLESIG_MNEMONIC);
    memcpy(saved, raw, raw_len);
    saved_len = raw_len;
    PsbtReview r;
    edit_psbt([](struct wally_psbt *p) {
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_input_set_redeem_script(&p->inputs[0], script, sizeof(script)));
    });
    TEST_ASSERT_EQUAL(PSBT_PARSE_FAILED, psbt_load(raw, raw_len, &r));
    memcpy(raw, saved, saved_len);
    raw_len = saved_len;
    edit_psbt([](struct wally_psbt *p) {
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_input_set_witness_script(&p->inputs[0], script, sizeof(script)));
    });
    TEST_ASSERT_EQUAL(PSBT_PARSE_FAILED, psbt_load(raw, raw_len, &r));
}

// The input pays the descriptor's P2WSH, but the PSBT carries another witness
// script: libwally would sign with it, so review refuses.
void test_multisig_wrong_witness_script() {
    load_multisig(MS_PSBT);
    edit_psbt([](struct wally_psbt *p) {
        uint8_t ws[600];
        size_t n = 0;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_get_input_witness_script(p, 0, ws, sizeof(ws), &n));
        ws[n - 2] ^= 0x01;                        // flip a bit in the last pubkey
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_input_set_witness_script(&p->inputs[0], ws, n));
    });
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_WRONG_WALLET, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());
    psbt_clear();
}

// A second key path with our fingerprint on the same input, for a key the
// input's script doesn't pay: every claim has to verify, not just one.
void test_second_unverified_claim_rejected() {
    load_seed(SINGLESIG_MNEMONIC);
    edit_psbt([](struct wally_psbt *p) {
        const uint32_t other[] = {H + 84, H + 1, H, 0, 7};
        uint8_t pub[33], script[22], fp[4];
        p2wpkh_at(other, pub, script);
        wallet_fingerprint(fp);
        // The unverified one goes first: that's the key libwally would sign with.
        struct wally_map *kp = &p->inputs[0].keypaths;
        uint8_t real_pub[33], real_val[64];
        size_t real_len = kp->items[0].value_len;
        memcpy(real_pub, kp->items[0].key, 33);
        memcpy(real_val, kp->items[0].value, real_len);
        TEST_ASSERT_EQUAL(WALLY_OK, wally_map_clear(kp));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_add_input_keypath(p, 0, pub, sizeof(pub), fp, sizeof(fp), other, 5));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_map_add(kp, real_pub, 33, real_val, real_len));
        TEST_ASSERT_EQUAL(2, kp->num_items);
        TEST_ASSERT_EQUAL_MEMORY(pub, kp->items[0].key, 33);
    });
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_NOT_OUR_SEED, psbt_load(raw, raw_len, &r));
}

// A signature from our key that is already in the PSBT but signs something
// else: psbt_sign must not hand it out as ours.
void test_bogus_existing_signature_not_signed() {
    load_seed(SINGLESIG_MNEMONIC);
    edit_psbt([](struct wally_psbt *p) {
        const struct wally_map_item &kp = p->inputs[0].keypaths.items[0];
        uint32_t path[5];
        size_t path_len = 0;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_map_keypath_get_item_path(&p->inputs[0].keypaths, 0, path, 5, &path_len));
        struct ext_key k;
        TEST_ASSERT_EQUAL(WALLY_OK, bip32_key_from_parent_path(wallet_root(), path, path_len, BIP32_FLAG_KEY_PRIVATE, &k));
        uint8_t hash[32], sig[64], der[73];
        size_t der_len = 0;
        memset(hash, 0x42, sizeof(hash));         // not this transaction's sighash
        TEST_ASSERT_EQUAL(WALLY_OK, wally_ec_sig_from_bytes(k.priv_key + 1, 32, hash, 32, EC_FLAG_ECDSA, sig, 64));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_ec_sig_to_der(sig, 64, der, sizeof(der) - 1, &der_len));
        der[der_len++] = WALLY_SIGHASH_ALL;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_input_add_signature(&p->inputs[0], kp.key, kp.key_len, der, der_len));
    });
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_OK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());
    static uint8_t out[8192];
    TEST_ASSERT_EQUAL(0, psbt_serialize(out, sizeof(out)));
    psbt_clear();
}

// One input at m/84'/0'/..., the other at m/84'/1'/...: no one network for
// the addresses and labels, so the review refuses it in either order.
static void check_mixed_network(const char *b64) {
    load_seed(SINGLESIG_MNEMONIC);
    TEST_ASSERT_EQUAL(WALLY_OK, wally_base64_to_bytes(b64, 0, raw, sizeof(raw), &raw_len));
    // Two inputs need their previous transactions, or they are refused for
    // that first: each input spends a made-up one paying its witness UTXO.
    struct wally_psbt *p = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_from_bytes(raw, raw_len, 0, &p));
    for (size_t i = 0; i < p->num_inputs; i++) {
        const struct wally_tx_output *u = p->inputs[i].witness_utxo;
        struct wally_tx *prev = funding_tx(u->script, u->script_len, u->satoshi, p->tx->inputs[i].txhash);
        p->tx->inputs[i].index = 0;
        TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_set_input_utxo(p, i, prev));
        wally_tx_free(prev);
    }
    TEST_ASSERT_EQUAL(WALLY_OK, wally_psbt_to_bytes(p, 0, raw, sizeof(raw), &raw_len));
    wally_psbt_free(p);
    PsbtReview r;
    TEST_ASSERT_EQUAL(PSBT_MIXED_NETWORK, psbt_load(raw, raw_len, &r));
    TEST_ASSERT_EQUAL(0, psbt_sign());
    psbt_clear();
}

void test_mixed_network_mainnet_first() { check_mixed_network(MIXED_NET_MAIN_FIRST); }
void test_mixed_network_testnet_first() { check_mixed_network(MIXED_NET_TEST_FIRST); }

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_review_matches_seedsigner);
    RUN_TEST(test_sign_adds_signature);
    RUN_TEST(test_signed_ur_exports_seedsigner_transaction);
    RUN_TEST(test_wrong_seed_rejected);
    RUN_TEST(test_garbage_rejected);
    RUN_TEST(test_foreign_script_with_our_derivation_is_suspicious);
    RUN_TEST(test_one_input_without_previous_tx_signed);
    RUN_TEST(test_two_inputs_without_previous_tx_rejected);
    RUN_TEST(test_real_change_is_change);
    RUN_TEST(test_receive_address_is_self);
    RUN_TEST(test_index_past_the_free_indexes_is_far);
    RUN_TEST(test_an_input_vouches_for_the_next_indexes);
    RUN_TEST(test_no_input_vouches_past_the_scan_limit);
    RUN_TEST(test_output_in_another_account_rejected);
    RUN_TEST(test_our_key_at_odd_path_is_suspicious);
    RUN_TEST(test_other_sighash_rejected);
    RUN_TEST(test_already_signed);
    RUN_TEST(test_psbt_v2);
    RUN_TEST(test_non_witness_utxo_input);
    RUN_TEST(test_multisig_review);
    RUN_TEST(test_multisig_needs_descriptor);
    RUN_TEST(test_multisig_sign);
    RUN_TEST(test_multisig_second_signature);
    RUN_TEST(test_multisig_other_cosigner);
    RUN_TEST(test_multisig_fake_change);
    RUN_TEST(test_multisig_wrong_wallet);
    RUN_TEST(test_signing_is_deterministic);
    RUN_TEST(test_same_key_two_inputs_sign_deterministically);
    RUN_TEST(test_low_r_grinding_matches_embit);
    RUN_TEST(test_any_change_gives_another_nonce);
    RUN_TEST(test_single_sig_with_descriptor_loaded);
    RUN_TEST(test_input_with_foreign_script_rejected);
    RUN_TEST(test_missing_fingerprint_told_apart);
    RUN_TEST(test_too_many_outputs_rejected);
    RUN_TEST(test_output_without_address_rejected);
    RUN_TEST(test_error_texts);
    RUN_TEST(test_no_outputs_rejected);
    RUN_TEST(test_finalized_input_rejected);
    RUN_TEST(test_mismatched_previous_tx_rejected);
    RUN_TEST(test_extra_input_scripts_rejected);
    RUN_TEST(test_multisig_wrong_witness_script);
    RUN_TEST(test_second_unverified_claim_rejected);
    RUN_TEST(test_bogus_existing_signature_not_signed);
    RUN_TEST(test_mixed_network_mainnet_first);
    RUN_TEST(test_mixed_network_testnet_first);
    RUN_TEST(test_fee_rate);
    RUN_TEST(test_fee_level);
    RUN_TEST(test_fee_base);
    return UNITY_END();
}
