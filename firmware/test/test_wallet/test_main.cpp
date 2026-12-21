// Wallet derivation against the BIP84 test vector ("abandon ... about").
// Run: pio test -e test
#include <unity.h>
#include <string.h>
#include <wally_core.h>
#include <wally_bip32.h>
#include "../../src/app/wallet.h"
#include "../fixtures/bip39_vectors.h"

static SeedEntropy zero_entropy_12() {
    SeedEntropy e;
    memset(&e, 0, sizeof(e));
    e.len = 16;                     // all-zero entropy = "abandon x11 about"
    return e;
}

void test_fingerprint() {
    TEST_ASSERT_TRUE(wallet_load(zero_entropy_12()));
    char fp[9];
    wallet_fingerprint_hex(fp);
    TEST_ASSERT_EQUAL_STRING("73c5da0a", fp);
    TEST_ASSERT_EQUAL(12, wallet_word_count());
    char fp2[9];
    TEST_ASSERT_TRUE(seed_fingerprint_hex(zero_entropy_12(), fp2));   // same, without loading
    TEST_ASSERT_EQUAL_STRING("73c5da0a", fp2);
}

void test_xpub() {
    TEST_ASSERT_TRUE(wallet_load(zero_entropy_12()));
    char out[200];
    TEST_ASSERT_GREATER_THAN(0, wallet_export_xpub(out, sizeof(out)));
    // BIP84 account 0 key, as an xpub
    TEST_ASSERT_EQUAL_STRING(
        "[73c5da0a/84h/0h/0h]xpub6CatWdiZiodmUeTDp8LT5or8nmbKNcuyvz7WyksVFkKB4RHwCD3XyuvPEbvqAQY3rAPshWcMLoP2fMFMKHPJ4ZeZXYVUhLv1VMrjPC7PW6V",
        out);
}

void test_tpub() {
    TEST_ASSERT_TRUE(wallet_load(zero_entropy_12()));
    wallet_set_testnet(true);
    char out[200];
    size_t n = wallet_export_xpub(out, sizeof(out));
    wallet_set_testnet(false);
    TEST_ASSERT_GREATER_THAN(0, n);
    // m/84'/1'/0' of the same seed, the account Sparrow derives on testnet/signet
    TEST_ASSERT_EQUAL_STRING(
        "[73c5da0a/84h/1h/0h]tpubDC8msFGeGuwnKG9Upg7DM2b4DaRqg3CUZa5g8v2SRQ6K4NSkxUgd7HsL2XVWbVm39yBA4LAxysQAm397zwQSQoQgewGiYZqrA9DsP4zbQ1M",
        out);
}

// The key for a multisig wallet: BIP-48 account 0, script type 2 (P2WSH),
// as a plain xpub / tpub. Expected values worked out by embit.
void test_multisig_keys() {
    TEST_ASSERT_TRUE(wallet_load(zero_entropy_12()));
    char out[200];
    TEST_ASSERT_GREATER_THAN(0, wallet_export_xpub(out, sizeof(out), true));
    TEST_ASSERT_EQUAL_STRING(
        "[73c5da0a/48h/0h/0h/2h]xpub6DkFAXWQ2dHxq2vatrt9qyA3bXYU4ToWQwCHbf5XB2mSTexcHZCeKS1VZYcPoBd5X8yVcbXFHJR9R8UCVpt82VX1VhR28mCyxUFL4r6KFrf",
        out);
    wallet_set_testnet(true);
    size_t n = wallet_export_xpub(out, sizeof(out), true);
    wallet_set_testnet(false);
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING(
        "[73c5da0a/48h/1h/0h/2h]tpubDFH9dgzveyD8zTbPUFuLrGmCydNvxehyNdUXKJAQN8x4aZ4j6UZqGfnqFrD4NqyaTVGKbvEW54tsvPTK2UoSbCC1PJY8iCNiwTL3RWZEheQ",
        out);
    // and back to the single-sig account
    TEST_ASSERT_GREATER_THAN(0, wallet_export_xpub(out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING_LEN("[73c5da0a/84h/0h/0h]xpub", out, 24);
}

void test_wipe() {
    // A zero fixture would also pass if Forget reset only the length.
    SeedEntropy seed = {};
    seed.len = sizeof(seed.bytes);
    memset(seed.bytes, 0xa5, sizeof(seed.bytes));
    TEST_ASSERT_TRUE(wallet_load(seed));
    SeedEntropy e;
    TEST_ASSERT_TRUE(wallet_entropy(&e));
    TEST_ASSERT_EQUAL_MEMORY(seed.bytes, e.bytes, sizeof(e.bytes));
    TEST_ASSERT_NOT_NULL(wallet_root());
    wallet_wipe();
    TEST_ASSERT_FALSE(wallet_has_seed());
    TEST_ASSERT_NULL(wallet_root());
    TEST_ASSERT_EQUAL(0, wallet_word_count());
    TEST_ASSERT_FALSE(wallet_entropy(&e));
    TEST_ASSERT_EQUAL(0, e.len);
    const uint8_t zeros[sizeof(e.bytes)] = {};
    TEST_ASSERT_EQUAL_MEMORY(zeros, e.bytes, sizeof(e.bytes));
    char out[200];
    TEST_ASSERT_EQUAL(0, wallet_export_xpub(out, sizeof(out)));
}

// BIP39 test vector (Trezor's vectors.json): "abandon ... about" with the
// passphrase TREZOR gives this root key.
void test_passphrase() {
    TEST_ASSERT_TRUE(wallet_load(zero_entropy_12()));
    TEST_ASSERT_FALSE(wallet_has_passphrase());
    TEST_ASSERT_TRUE(wallet_set_passphrase("TREZOR"));
    TEST_ASSERT_TRUE(wallet_has_passphrase());
    char *xprv = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, bip32_key_to_base58(wallet_root(), BIP32_FLAG_KEY_PRIVATE, &xprv));
    TEST_ASSERT_EQUAL_STRING(
        "xprv9s21ZrQH143K3h3fDYiay8mocZ3afhfULfb5GX8kCBdno77K4HiA15Tg23wpbeF1pLfs1c5SPmYHrEpTuuRhxMwvKDwqdKiGJS9XFKzUsAF",
        xprv);
    wally_free_string(xprv);
    char fp[9];
    wallet_fingerprint_hex(fp);
    TEST_ASSERT_EQUAL_STRING("b4e3f5ed", fp);         // hash160 of that key's public key
    // The seed itself is unchanged: same backup, same word count.
    SeedEntropy e;
    TEST_ASSERT_TRUE(wallet_entropy(&e));
    TEST_ASSERT_EQUAL(16, e.len);
    TEST_ASSERT_EQUAL(12, wallet_word_count());

    TEST_ASSERT_TRUE(wallet_set_passphrase(""));      // back to the seed alone
    TEST_ASSERT_FALSE(wallet_has_passphrase());
    wallet_fingerprint_hex(fp);
    TEST_ASSERT_EQUAL_STRING("73c5da0a", fp);

    TEST_ASSERT_TRUE(wallet_set_passphrase("TREZOR"));
    wallet_wipe();                                    // wiped with the seed
    TEST_ASSERT_FALSE(wallet_has_passphrase());
    TEST_ASSERT_FALSE(wallet_set_passphrase("TREZOR"));
    TEST_ASSERT_TRUE(wallet_load(zero_entropy_12())); // a fresh load has none
    wallet_fingerprint_hex(fp);
    TEST_ASSERT_EQUAL_STRING("73c5da0a", fp);
}

// 24 words: all-zero 32-byte entropy = "abandon x23 art". BIP-84's vectors
// are 12 words only, so the fingerprint and key were worked out by embit.
void test_24_words() {
    SeedEntropy e;
    memset(&e, 0, sizeof(e));
    e.len = 32;
    TEST_ASSERT_TRUE(wallet_load(e));
    TEST_ASSERT_EQUAL(24, wallet_word_count());
    char fp[9];
    wallet_fingerprint_hex(fp);
    TEST_ASSERT_EQUAL_STRING("5436d724", fp);
    char out[200];
    TEST_ASSERT_GREATER_THAN(0, wallet_export_xpub(out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING(
        "[5436d724/84h/0h/0h]xpub6Bner3L3tdQW367NmmMsWKtMfP7hbu4JxdtbSGdWWjSzLkSUEnT7G9h5GFWUXtifeRhHiUXJuek1qeaTJqnXkveWpiHp8rmt53E8HTMshg9",
        out);
    wallet_wipe();
}

// Every 12- and 24-word BIP-39 vector: the entropy, loaded with the
// passphrase TREZOR, gives the vector's root key.
void test_bip39_vectors() {
    for (int i = 0; i < BIP39_VECTOR_COUNT; i++) {
        const Bip39Vector &v = BIP39_VECTORS[i];
        SeedEntropy e;
        memset(&e, 0, sizeof(e));
        TEST_ASSERT_EQUAL(WALLY_OK, wally_hex_to_bytes(v.entropy_hex, e.bytes, sizeof(e.bytes), &e.len));
        TEST_ASSERT_TRUE(wallet_load(e));
        TEST_ASSERT_EQUAL(e.len == 16 ? 12 : 24, wallet_word_count());
        TEST_ASSERT_TRUE(wallet_set_passphrase("TREZOR"));
        char *xprv = nullptr;
        TEST_ASSERT_EQUAL(WALLY_OK, bip32_key_to_base58(wallet_root(), BIP32_FLAG_KEY_PRIVATE, &xprv));
        TEST_ASSERT_EQUAL_STRING_MESSAGE(v.xprv, xprv, v.entropy_hex);
        wally_free_string(xprv);
        wallet_wipe();
    }
}

// The exported key follows the passphrase: same path, the passphrase's root.
// Expected values worked out by embit.
void test_passphrase_export() {
    TEST_ASSERT_TRUE(wallet_load(zero_entropy_12()));
    TEST_ASSERT_TRUE(wallet_set_passphrase("TREZOR"));
    char out[200];
    TEST_ASSERT_GREATER_THAN(0, wallet_export_xpub(out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING(
        "[b4e3f5ed/84h/0h/0h]xpub6Crgkie5Rb7wDabkf4Uf6A2qnuERMA3p2QrnmHNQDrsXTaGvz9zugU38Apne8WqrcbSjdLwbhtfHrzWjNCJPVAkkNoQhMfzhBm8rKMA8KxH",
        out);
    wallet_set_testnet(true);
    size_t n = wallet_export_xpub(out, sizeof(out));
    wallet_set_testnet(false);
    TEST_ASSERT_GREATER_THAN(0, n);
    TEST_ASSERT_EQUAL_STRING(
        "[b4e3f5ed/84h/1h/0h]tpubDC3QUzyNJLFENW1qz75ATkef1wkGURb2bvPiBd7ty35wpR9oTzV12aHjzWFr9eZDnL5H9Wqbq6riaHcfa4FR4iv22uFLufe7Ldor9jr2MJF",
        out);
    wallet_wipe();
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_fingerprint);
    RUN_TEST(test_xpub);
    RUN_TEST(test_tpub);
    RUN_TEST(test_multisig_keys);
    RUN_TEST(test_wipe);
    RUN_TEST(test_passphrase);
    RUN_TEST(test_24_words);
    RUN_TEST(test_bip39_vectors);
    RUN_TEST(test_passphrase_export);
    return UNITY_END();
}
