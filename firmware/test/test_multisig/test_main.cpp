// Multisig descriptor: SeedSigner's native segwit 2-of-3 test wallet, with
// addresses and scripts worked out by embit.
// Run: pio test -e test
#include <unity.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <wally_core.h>
#include <wally_bip39.h>
#include <wally_address.h>
#include <wally_bip32.h>
#include <wally_descriptor.h>
#include "../../src/app/multisig.h"
#include "../../src/app/ur.h"
#include "../../src/app/wallet.h"
#include "../fixtures/multisig_vectors.h"

static void load_seed(const char *mnemonic) {
    SeedEntropy e;
    memset(&e, 0, sizeof(e));
    TEST_ASSERT_EQUAL(WALLY_OK, bip39_mnemonic_to_bytes(nullptr, mnemonic, e.bytes, sizeof(e.bytes), &e.len));
    TEST_ASSERT_TRUE(wallet_load(e));
}

static MsResult load(const std::string &s) { return multisig_load(s.c_str(), s.size()); }

static std::string replace_all(std::string s, const std::string &from, const std::string &to) {
    for (size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size()) s.replace(at, from.size(), to);
    return s;
}

static std::string no_checksum() {
    std::string s = MS_DESCRIPTOR;
    return s.substr(0, s.find('#'));
}

static void expect_address(const char *want, int chain, uint32_t index) {
    char a[96];
    TEST_ASSERT_GREATER_THAN(0, multisig_address(chain, index, a, sizeof(a)));
    TEST_ASSERT_EQUAL_STRING(want, a);
}

void setUp() {
    multisig_clear();
    load_seed(MS_MNEMONIC);
}

void test_load() {
    TEST_ASSERT_FALSE(multisig_loaded());
    TEST_ASSERT_NULL(multisig_info());
    TEST_ASSERT_EQUAL(MS_OK, load(MS_DESCRIPTOR));
    const MsInfo *i = multisig_info();
    TEST_ASSERT_NOT_NULL(i);
    TEST_ASSERT_EQUAL(2, i->m);
    TEST_ASSERT_EQUAL(3, i->n);
    TEST_ASSERT_TRUE(i->testnet);
    TEST_ASSERT_EQUAL(0, i->ours);
    const uint8_t fps[3][4] = {{0x0f, 0xb8, 0x82, 0xff}, {0x03, 0xcd, 0x0a, 0x2b}, {0x0f, 0x88, 0x90, 0x44}};
    TEST_ASSERT_EQUAL_MEMORY(fps, i->fingerprint, sizeof(fps));
}

void test_addresses() {
    TEST_ASSERT_EQUAL(MS_OK, load(MS_DESCRIPTOR));
    expect_address(MS_ADDR_RECEIVE_0, 0, 0);
    expect_address(MS_ADDR_RECEIVE_4, 0, 4);
    expect_address(MS_ADDR_CHANGE_0, 1, 0);
    expect_address(MS_ADDR_CHANGE_4, 1, 4);
    char a[96];
    TEST_ASSERT_EQUAL(0, multisig_address(2, 0, a, sizeof(a)));
    TEST_ASSERT_EQUAL(0, multisig_address(0, 0x80000000u, a, sizeof(a)));
}

void test_witness_script() {
    TEST_ASSERT_EQUAL(MS_OK, load(MS_DESCRIPTOR));
    uint8_t ws[MS_MAX_WITNESS_SCRIPT], want[MS_MAX_WITNESS_SCRIPT], spk[34];
    size_t want_len = 0;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_hex_to_bytes(MS_WITNESS_SCRIPT_CHANGE_4, want, sizeof(want), &want_len));
    TEST_ASSERT_EQUAL(want_len, multisig_witness_script(1, 4, ws, sizeof(ws)));
    TEST_ASSERT_EQUAL_MEMORY(want, ws, want_len);
    TEST_ASSERT_EQUAL(34, multisig_script(1, 4, spk, sizeof(spk)));
    TEST_ASSERT_EQUAL_HEX8(0x00, spk[0]);
    TEST_ASSERT_EQUAL_HEX8(0x20, spk[1]);
}

void test_path() {
    TEST_ASSERT_EQUAL(MS_OK, load(MS_DESCRIPTOR));
    const uint32_t H = 0x80000000;
    int chain = -1;
    uint32_t index = 99;
    const uint32_t ok[] = {H + 48, H + 1, H, H + 2, 1, 4};
    TEST_ASSERT_TRUE(multisig_path(ok, 6, &chain, &index));
    TEST_ASSERT_EQUAL(1, chain);
    TEST_ASSERT_EQUAL(4, index);
    const uint32_t other_account[] = {H + 48, H + 1, H + 1, H + 2, 1, 4};
    const uint32_t chain2[] = {H + 48, H + 1, H, H + 2, 2, 4};
    const uint32_t hardened[] = {H + 48, H + 1, H, H + 2, 1, H + 4};
    TEST_ASSERT_FALSE(multisig_path(other_account, 6, &chain, &index));
    TEST_ASSERT_FALSE(multisig_path(chain2, 6, &chain, &index));
    TEST_ASSERT_FALSE(multisig_path(hardened, 6, &chain, &index));
    TEST_ASSERT_FALSE(multisig_path(ok, 5, &chain, &index));
}

// The same wallet however the coordinator writes the two chains.
void test_spellings() {
    for (const char *form : {"/0/*", "/{0,1}/*"}) {
        multisig_clear();
        TEST_ASSERT_EQUAL(MS_OK, load(replace_all(no_checksum(), "/<0;1>/*", form)));
        expect_address(MS_ADDR_RECEIVE_4, 0, 4);
        expect_address(MS_ADDR_CHANGE_4, 1, 4);
    }
    multisig_clear();
    TEST_ASSERT_EQUAL(MS_OK, load("  " + replace_all(no_checksum(), "h/", "'/") + "\n"));
    expect_address(MS_ADDR_CHANGE_4, 1, 4);    // After comment lines, as Bitcoin Safe's "Coldcard" export: receive chain only, with its checksum.
    multisig_clear();
    TEST_ASSERT_EQUAL(MS_OK, load("# Coldcard descriptor export of wallet: MyWallet\n" + no_checksum()));
    expect_address(MS_ADDR_CHANGE_4, 1, 4);
    multisig_clear();
    TEST_ASSERT_EQUAL(MS_UNSUPPORTED, load("# a note\n#\nsh(" + no_checksum() + ")"));
    TEST_ASSERT_EQUAL(MS_BAD, load("# a note\n" + std::string(MS_DESCRIPTOR).substr(0, 40)));
    TEST_ASSERT_EQUAL(MS_NOT_DESCRIPTOR, load("# only a comment"));
}

void test_bad_checksum() {
    std::string s = MS_DESCRIPTOR;
    s[s.size() - 1] = s[s.size() - 1] == 'q' ? 'p' : 'q';
    TEST_ASSERT_EQUAL(MS_BAD, load(s));
    // also when the checksum belongs to a /0/* descriptor
    TEST_ASSERT_EQUAL(MS_BAD, load(replace_all(no_checksum(), "/<0;1>/*", "/0/*") + "#qqqqqqqq"));
    TEST_ASSERT_FALSE(multisig_loaded());
}

void test_not_descriptor() {
    TEST_ASSERT_EQUAL(MS_NOT_DESCRIPTOR, load("tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl"));
    TEST_ASSERT_EQUAL(MS_NOT_DESCRIPTOR, load(""));
    TEST_ASSERT_EQUAL(MS_BAD, load("wsh(sortedmulti(2,"));
}

void test_unsupported() {
    TEST_ASSERT_EQUAL(MS_UNSUPPORTED, load(replace_all(no_checksum(), "sortedmulti", "multi")));
    TEST_ASSERT_EQUAL(MS_UNSUPPORTED, load("sh(" + no_checksum() + ")"));
    TEST_ASSERT_EQUAL(MS_UNSUPPORTED, load(replace_all(no_checksum(), "/<0;1>/*", "/*")));
    TEST_ASSERT_EQUAL(MS_BAD, load(replace_all(no_checksum(), "sortedmulti(2,", "sortedmulti(4,")));   // 4 of 3
    TEST_ASSERT_FALSE(multisig_loaded());
}

// Nesting deeper than wsh(sortedmulti( is refused before libwally recurses
// into it (#132); a real descriptor still loads.
void test_too_deep() {
    std::string s = "wsh(";
    for (int i = 0; i < 190; i++) s += "sh(";
    s += "0";
    for (int i = 0; i < 190; i++) s += ")";
    TEST_ASSERT_EQUAL(MS_BAD, load(s + ")"));
    TEST_ASSERT_EQUAL(MS_BAD, load("wsh(sh(" + no_checksum().substr(4) + ")"));   // one level too deep
    TEST_ASSERT_FALSE(multisig_loaded());
    TEST_ASSERT_EQUAL(MS_OK, load(MS_DESCRIPTOR));
}

// Keys without [fingerprint/path]: refused, with their own reason. Ours with
// fingerprint 00000000 can't be found; a cosigner's is no problem.
void test_no_origin() {
    std::string d = no_checksum();
    std::string bare = d;
    size_t at = bare.find("[03cd0a2b/48h/1h/0h/2h]");
    bare.erase(at, strlen("[03cd0a2b/48h/1h/0h/2h]"));
    TEST_ASSERT_EQUAL(MS_NO_ORIGIN, load(bare));
    TEST_ASSERT_EQUAL(MS_NO_ORIGIN, load(replace_all(d, "[0fb882ff/", "[00000000/")));
    TEST_ASSERT_FALSE(multisig_loaded());
    TEST_ASSERT_EQUAL(MS_OK, load(replace_all(d, "[03cd0a2b/", "[00000000/")));
}

void test_not_ours() {
    SeedEntropy e;
    memset(&e, 0, sizeof(e));
    e.len = 16;                                   // "abandon ... about"
    TEST_ASSERT_TRUE(wallet_load(e));
    TEST_ASSERT_EQUAL(MS_NOT_OURS, load(MS_DESCRIPTOR));
}

// Our fingerprint on somebody else's key: not our wallet.
void test_our_fingerprint_on_another_key() {
    TEST_ASSERT_EQUAL(MS_NOT_OURS, load(replace_all(replace_all(no_checksum(), "0fb882ff", "00000000"), "03cd0a2b", "0fb882ff")));
}

void test_same_key_twice() {
    std::string s = no_checksum(), first = s.substr(s.find('['), s.find(',', s.find('[')) - s.find('['));
    TEST_ASSERT_EQUAL(MS_BAD, load(s.substr(0, s.size() - 2) + "," + first + "))"));
}

// The same key and chain code with other metadata (parent fingerprint, depth or
// child number) spells a different tpub but is the same key: libwally's parse
// rejects it, since it compares the derived public keys, not the text.
void test_same_key_other_metadata() {
    static const char k2[] = "tpubDEPEYgTj1ddmZqDdpiq5Gjttx3CnNSFppSaUa5eHAUVNMD2FE1ihGA2EMP92mzmSUGJsTAgMhBTACd9xsRDB5K4GKJH8RzbRuFUrmVVLR15";
    static const char k3[] = "tpubDFQDKbH2mDqNDPNaUVxM6R5mHhzC4u5F6mNnUkCf6gBMbcENMQ1ZGFLZc3QwgdEv2f34wkTvLMG5kD8AZEZRhat1HQDj42eVxQSxbcqxn31";
    for (int change = 0; change < 3; change++) {
        // Changed metadata alone is fine: key 3's own twin in its place loads.
        for (const char *from : {k3, k2}) {
            struct ext_key k;
            TEST_ASSERT_EQUAL(WALLY_OK, bip32_key_from_base58(from, &k));
            if (change == 0) k.parent160[0] ^= 0x01;
            if (change == 1) k.depth += 1;
            if (change == 2) k.child_num ^= 0x01;
            char *twin = nullptr;
            TEST_ASSERT_EQUAL(WALLY_OK, bip32_key_to_base58(&k, BIP32_FLAG_KEY_PUBLIC, &twin));
            TEST_ASSERT_TRUE(strcmp(twin, from) != 0);
            std::string s = replace_all(no_checksum(), k3, twin);
            wally_free_string(twin);
            multisig_clear();
            if (from == k3) {
                TEST_ASSERT_EQUAL(MS_OK, load(s));
                continue;
            }
            struct wally_descriptor *d = nullptr;
            TEST_ASSERT_EQUAL(WALLY_EINVAL, wally_descriptor_parse(s.c_str(), nullptr, WALLY_NETWORK_NONE, 0, &d));
            TEST_ASSERT_EQUAL(MS_BAD, load(s));
            TEST_ASSERT_FALSE(multisig_loaded());
        }
    }
}

// A descriptor belongs to the seed it was loaded with.
void test_dropped_with_the_seed() {
    TEST_ASSERT_EQUAL(MS_OK, load(MS_DESCRIPTOR));
    TEST_ASSERT_FALSE(multisig_other_key());
    TEST_ASSERT_TRUE(wallet_set_passphrase("x"));
    TEST_ASSERT_FALSE(multisig_loaded());
    TEST_ASSERT_TRUE(multisig_other_key());
    char a[96];
    TEST_ASSERT_EQUAL(0, multisig_address(0, 0, a, sizeof(a)));
    TEST_ASSERT_TRUE(wallet_set_passphrase(""));
    TEST_ASSERT_TRUE(multisig_loaded());
    load_seed(MS_MNEMONIC_2);                     // another cosigner: still not the seed it was checked against
    TEST_ASSERT_FALSE(multisig_loaded());
    TEST_ASSERT_EQUAL(MS_OK, load(MS_DESCRIPTOR));
    TEST_ASSERT_EQUAL(1, multisig_info()->ours);
}

static UrDecoder dec;

void test_ur_crypto_output() {
    const uint8_t *payload = nullptr;
    size_t len = 0;
    ur_decoder_reset(&dec);
    TEST_ASSERT_EQUAL(UR_COMPLETE, ur_decoder_add(&dec, MS_UR_OUTPUT, strlen(MS_UR_OUTPUT), &payload, &len));
    TEST_ASSERT_EQUAL(UR_TYPE_OUTPUT, dec.type);
    TEST_ASSERT_EQUAL(MS_OK, multisig_load_ur_output(payload, len));
    TEST_ASSERT_EQUAL(2, multisig_info()->m);
    TEST_ASSERT_EQUAL(3, multisig_info()->n);
    TEST_ASSERT_TRUE(multisig_info()->testnet);
    expect_address(MS_ADDR_RECEIVE_0, 0, 0);
    expect_address(MS_ADDR_CHANGE_4, 1, 4);

    // Truncated or padded CBOR is refused, wherever it is cut.
    static uint8_t copy[1024];
    TEST_ASSERT_LESS_THAN(sizeof(copy), len);
    memcpy(copy, payload, len);
    multisig_clear();
    for (size_t n = 0; n < len; n++) TEST_ASSERT_NOT_EQUAL(MS_OK, multisig_load_ur_output(copy, n));
    copy[len] = 0;
    TEST_ASSERT_NOT_EQUAL(MS_OK, multisig_load_ur_output(copy, len + 1));
    TEST_ASSERT_FALSE(multisig_loaded());
}

// Sparrow leaves the children out of each key: read as <0;1>/*.
void test_ur_crypto_output_sparrow() {
    const uint8_t *payload = nullptr;
    size_t len = 0;
    load_seed(SPARROW_MNEMONIC);
    ur_decoder_reset(&dec);
    TEST_ASSERT_EQUAL(UR_COMPLETE, ur_decoder_add(&dec, SPARROW_UR_OUTPUT, strlen(SPARROW_UR_OUTPUT), &payload, &len));
    TEST_ASSERT_EQUAL(UR_TYPE_OUTPUT, dec.type);
    TEST_ASSERT_EQUAL(MS_OK, multisig_load_ur_output(payload, len));
    TEST_ASSERT_EQUAL(2, multisig_info()->m);
    TEST_ASSERT_EQUAL(3, multisig_info()->n);
    TEST_ASSERT_EQUAL(2, multisig_info()->ours);
    TEST_ASSERT_TRUE(multisig_info()->testnet);
    expect_address(SPARROW_ADDR_RECEIVE_0, 0, 0);
    expect_address(SPARROW_ADDR_CHANGE_4, 1, 4);
    multisig_clear();
}

// ------------------------------------------------------------ setup file
static const char *const MS_TPUBS[3] = {
    "tpubDF3QYaRazZ44jHz3jaSPRGCLVYj7D8j4mVVUTCr3CHsfuvoV2Z73eTcvHc8sP3Dj58yEfkG57iBpKTuHv3dNAUcFufCxx26SAbrWque5gts",
    "tpubDEPEYgTj1ddmZqDdpiq5Gjttx3CnNSFppSaUa5eHAUVNMD2FE1ihGA2EMP92mzmSUGJsTAgMhBTACd9xsRDB5K4GKJH8RzbRuFUrmVVLR15",
    "tpubDFQDKbH2mDqNDPNaUVxM6R5mHhzC4u5F6mNnUkCf6gBMbcENMQ1ZGFLZc3QwgdEv2f34wkTvLMG5kD8AZEZRhat1HQDj42eVxQSxbcqxn31",
};
static const char *const MS_FPS[3] = {"0fb882ff", "03cd0a2b", "0f889044"};

// The wallet as Bitcoin Safe and Coldcard write it.
static std::string setup_file(const char *policy = "2 of 3", const char *format = "P2WSH") {
    std::string s = "# Passport Multisig setup file (created by Bitcoin Safe)\n\nName: MyWallet\nPolicy: ";
    s += policy;
    s += "\n";
    if (format) s += std::string("Format: ") + format + "\n";
    for (int i = 0; i < 3; i++) s += std::string("\nDerivation: m/48'/1'/0'/2'\n") + MS_FPS[i] + ": " + MS_TPUBS[i] + "\n";
    return s;
}

// The tpub as a Vpub (SLIP-132).
static std::string vpub(const char *tpub) {
    uint8_t ser[BIP32_SERIALIZED_LEN + 4];
    size_t got = 0;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_base58_to_bytes(tpub, BASE58_FLAG_CHECKSUM, ser, sizeof(ser), &got));
    ser[0] = 0x02; ser[1] = 0x57; ser[2] = 0x54; ser[3] = 0x83;
    char *out = nullptr;
    TEST_ASSERT_EQUAL(WALLY_OK, wally_base58_from_bytes(ser, BIP32_SERIALIZED_LEN, BASE58_FLAG_CHECKSUM, &out));
    std::string v = out;
    wally_free_string(out);
    TEST_ASSERT_EQUAL('V', v[0]);
    return v;
}

void test_setup_file() {
    TEST_ASSERT_EQUAL(MS_OK, load(setup_file()));
    TEST_ASSERT_EQUAL(2, multisig_info()->m);
    TEST_ASSERT_EQUAL(3, multisig_info()->n);
    TEST_ASSERT_TRUE(multisig_info()->testnet);
    TEST_ASSERT_EQUAL(0, multisig_info()->ours);
    expect_address(MS_ADDR_RECEIVE_4, 0, 4);
    expect_address(MS_ADDR_CHANGE_4, 1, 4);
}

// Other ways it is written: one Derivation for all keys, M/N, CRLF, h, upper-case labels, Vpub.
void test_setup_file_spellings() {
    std::string one = "Name: x\r\nPOLICY: 2/3\r\nformat: p2wsh\r\nDerivation: m/48h/1h/0h/2h\r\n";
    for (int i = 0; i < 3; i++) one += std::string(MS_FPS[i]) + ": " + MS_TPUBS[i] + "\r\n";
    TEST_ASSERT_EQUAL(MS_OK, load(one));
    expect_address(MS_ADDR_CHANGE_4, 1, 4);
    multisig_clear();
    std::string s = setup_file();
    for (const char *t : MS_TPUBS) s = replace_all(s, t, vpub(t));
    TEST_ASSERT_EQUAL(MS_OK, load(replace_all(s, "0fb882ff", "0FB882FF")));
    TEST_ASSERT_TRUE(multisig_info()->testnet);
    expect_address(MS_ADDR_RECEIVE_4, 0, 4);
}

void test_setup_file_refused() {
    TEST_ASSERT_EQUAL(MS_NOT_P2WSH, load(setup_file("2 of 3", "P2SH")));
    TEST_ASSERT_EQUAL(MS_NOT_P2WSH, load(setup_file("2 of 3", "P2SH-P2WSH")));
    TEST_ASSERT_EQUAL(MS_NOT_P2WSH, load(setup_file("2 of 3", nullptr)));    // Coldcard reads that as P2SH
    TEST_ASSERT_EQUAL(MS_BAD, load(setup_file("2 of 4")));
    TEST_ASSERT_EQUAL(MS_BAD, load(setup_file("4 of 3")));
    TEST_ASSERT_EQUAL(MS_BAD, load(setup_file("two of three")));
    TEST_ASSERT_EQUAL(MS_BAD, load(setup_file("99999999999 of 3")));
    TEST_ASSERT_EQUAL(MS_BAD, load(setup_file("2 of 3 of 4")));
    TEST_ASSERT_EQUAL(MS_UNSUPPORTED, load(setup_file("2 of 16")));
    TEST_ASSERT_EQUAL(MS_BAD, load(setup_file() + "a note without a label\n"));   // still a setup file, so it says so
    TEST_ASSERT_EQUAL(MS_BAD, load(setup_file() + "Policy: 2 of 3\n"));            // twice, even the same
    TEST_ASSERT_EQUAL(MS_BAD, load(replace_all(setup_file(), "Format: P2WSH\n", "Format: P2SH\nFormat: P2WSH\n")));
    TEST_ASSERT_EQUAL(MS_UNSUPPORTED, load(setup_file() + "Sorted: no\n"));          // a line it doesn't know
    TEST_ASSERT_EQUAL(MS_NOT_DESCRIPTOR, load("bitcoin:tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl\nlabel: x"));
    TEST_ASSERT_EQUAL(MS_BAD, load(replace_all(setup_file(), "m/48'/1'", "48'/1'")));
    TEST_ASSERT_EQUAL(MS_BAD, load(replace_all(setup_file(), MS_TPUBS[1], "tpubbroken")));
    TEST_ASSERT_EQUAL(MS_NO_ORIGIN, load(replace_all(setup_file(), "Derivation: m/48'/1'/0'/2'\n", "")));
    TEST_ASSERT_EQUAL(MS_NOT_OURS, load(replace_all(setup_file(), "0fb882ff", "0fb882fe")));
    TEST_ASSERT_EQUAL(MS_NOT_DESCRIPTOR, load("Name: a note\nnothing else"));
    TEST_ASSERT_EQUAL(MS_NOT_DESCRIPTOR, load("bitcoin:tb1q6rz28mcfaxtmd6v789l9rrlrusdprr9pqcpvkl"));
    TEST_ASSERT_FALSE(multisig_loaded());
}

// The largest wallet, 15 keys, each with its own Derivation line and a long name,
// as Bitcoin Safe writes it: fits the text buffer. Our seed's keys at 15 accounts.
void test_setup_file_15_keys() {
    std::string s = "#  Multisig setup file (created by Bitcoin Safe)\n#\nName: " + std::string(40, 'w') +
                    "\nPolicy: 8 of 15\nFormat: P2WSH\n\n";
    for (uint32_t i = 0; i < 15; i++) {
        uint32_t path[4] = {BIP32_INITIAL_HARDENED_CHILD | 48, BIP32_INITIAL_HARDENED_CHILD | 1,
                            BIP32_INITIAL_HARDENED_CHILD | i, BIP32_INITIAL_HARDENED_CHILD | 2};
        struct ext_key k;
        char *xpub = nullptr;
        TEST_ASSERT_EQUAL(WALLY_OK, bip32_key_from_parent_path(wallet_root(), path, 4, BIP32_FLAG_KEY_PUBLIC, &k));
        TEST_ASSERT_EQUAL(WALLY_OK, bip32_key_to_base58(&k, BIP32_FLAG_KEY_PUBLIC, &xpub));
        char line[200];
        snprintf(line, sizeof(line), "Derivation: m/48h/1h/%uh/2h\n0fb882ff: %s%s", unsigned(i), xpub, i < 14 ? "\n" : "");
        s += line;
        wally_free_string(xpub);
    }
    TEST_ASSERT_GREATER_THAN(2300, s.size());
    TEST_ASSERT_EQUAL(MS_OK, load(s));
    TEST_ASSERT_EQUAL(8, multisig_info()->m);
    TEST_ASSERT_EQUAL(15, multisig_info()->n);
}

// One wallet at a time: with replace = false a loaded wallet stays, whatever is scanned.
void test_no_replace() {
    TEST_ASSERT_EQUAL(MS_OK, multisig_load(MS_DESCRIPTOR, strlen(MS_DESCRIPTOR), false));   // nothing loaded yet
    std::string same = replace_all(no_checksum(), "<0;1>", "0");                             // another spelling
    TEST_ASSERT_EQUAL(MS_SAME, multisig_load(same.c_str(), same.size(), false));
    std::string other = replace_all(no_checksum(), "sortedmulti(2,", "sortedmulti(1,");      // a 1-of-3
    TEST_ASSERT_EQUAL(MS_IN_USE, multisig_load(other.c_str(), other.size(), false));
    TEST_ASSERT_EQUAL(2, multisig_info()->m);                                                // kept
    std::string theirs = replace_all(no_checksum(), "0fb882ff", "0fb882fe");                 // not ours: says so first
    TEST_ASSERT_EQUAL(MS_NOT_OURS, multisig_load(theirs.c_str(), theirs.size(), false));
    TEST_ASSERT_EQUAL(MS_OK, load(other));                                                   // replace = true, as before
    TEST_ASSERT_EQUAL(1, multisig_info()->m);
    // Held for another key (another cosigner here, as for another passphrase): kept too.
    load_seed(MS_MNEMONIC_2);
    TEST_ASSERT_TRUE(multisig_other_key());
    TEST_ASSERT_EQUAL(MS_IN_USE, multisig_load(MS_DESCRIPTOR, strlen(MS_DESCRIPTOR), false));
    TEST_ASSERT_TRUE(multisig_other_key());
    load_seed(MS_MNEMONIC);
    TEST_ASSERT_EQUAL(1, multisig_info()->m);                                                // the 1-of-3 is back
}

// Our key in the wallet: the one at the descriptor's path, as Connect wallet's multisig key.
void test_export_key() {
    char out[200], want[200];
    TEST_ASSERT_EQUAL(0, multisig_export_key(out, sizeof(out)));   // no wallet
    TEST_ASSERT_EQUAL(MS_OK, load(MS_DESCRIPTOR));
    TEST_ASSERT_GREATER_THAN(0, multisig_export_key(out, sizeof(out)));
    wallet_set_testnet(true);
    wallet_export_xpub(want, sizeof(want), true);
    wallet_set_testnet(false);
    TEST_ASSERT_EQUAL_STRING(want, out);
    TEST_ASSERT_EQUAL_STRING_LEN("[0fb882ff/48h/1h/0h/2h]tpub", out, 27);
    TEST_ASSERT_EQUAL(0, multisig_export_key(out, 40));            // doesn't fit: nothing
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_load);
    RUN_TEST(test_addresses);
    RUN_TEST(test_witness_script);
    RUN_TEST(test_path);
    RUN_TEST(test_spellings);
    RUN_TEST(test_bad_checksum);
    RUN_TEST(test_not_descriptor);
    RUN_TEST(test_unsupported);
    RUN_TEST(test_too_deep);
    RUN_TEST(test_no_origin);
    RUN_TEST(test_not_ours);
    RUN_TEST(test_our_fingerprint_on_another_key);
    RUN_TEST(test_same_key_twice);
    RUN_TEST(test_same_key_other_metadata);
    RUN_TEST(test_dropped_with_the_seed);
    RUN_TEST(test_ur_crypto_output);
    RUN_TEST(test_ur_crypto_output_sparrow);
    RUN_TEST(test_setup_file);
    RUN_TEST(test_setup_file_spellings);
    RUN_TEST(test_setup_file_refused);
    RUN_TEST(test_setup_file_15_keys);
    RUN_TEST(test_no_replace);
    RUN_TEST(test_export_key);
    return UNITY_END();
}
