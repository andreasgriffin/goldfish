// Haller-2 Lite word reader against handwritten strip fixtures.
#include <unity.h>
#include <string.h>
#include "../../src/app/seed_create.h"
#include "../../src/app/word_reader.h"
#include "../fixtures/word_vectors.h"

void setUp() { TEST_ASSERT_TRUE(word_reader_init()); }
void tearDown() { word_reader_free(); }

static void test_haller_words_match() {
    int correct = 0;
    for (int v = 0; v < WV_N; v++) {
        WordResult r;
        bool ok = word_reader_read(wv_strip[v], nullptr, &r);
        if (ok && r.word >= 0 && strcmp(seed_word(r.word), wv_word[v]) == 0) correct++;
    }
    TEST_ASSERT_GREATER_OR_EQUAL(1, correct);
}

static int banned;
static bool not_banned(int w) { return w != banned; }

static void test_allowed_filter() {
    WordResult r;
    (void)word_reader_read(wv_strip[0], nullptr, &r);
    TEST_ASSERT_GREATER_OR_EQUAL(0, r.word);
    banned = r.word;
    (void)word_reader_read(wv_strip[0], not_banned, &r);
    TEST_ASSERT_NOT_EQUAL(banned, r.word);
}

static void test_blank_strip() {
    static uint8_t blank[WR_H * WR_W];
    memset(blank, 200, sizeof(blank));
    WordResult r;
    TEST_ASSERT_FALSE(word_reader_read(blank, nullptr, &r));
    TEST_ASSERT_EQUAL(-1, r.word);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_haller_words_match);
    RUN_TEST(test_allowed_filter);
    RUN_TEST(test_blank_strip);
    return UNITY_END();
}
