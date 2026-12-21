// The hole punch backup's dot layout (washer.h): the counts a reader of the
// washer relies on, and that the drawing keeps the dots apart and off the rim.
#include <unity.h>

#include <math.h>

#include "../../src/app/washer.h"

void setUp() {}
void tearDown() {}

static int quarter(const WasherDot &d) {   // 0: 12 to 3 o'clock, then clockwise
    if (d.x > 0 && d.y < 0) return 0;
    if (d.x > 0 && d.y > 0) return 1;
    if (d.x < 0 && d.y > 0) return 2;
    return 3;
}
static float radius(const WasherDot &d) { return sqrtf((float)d.x * d.x + (float)d.y * d.y); }
static float apart(const WasherDot &a, const WasherDot &b) {
    float dx = a.x - b.x, dy = a.y - b.y;
    return sqrtf(dx * dx + dy * dy);
}

static void test_front_unveil() {
    WasherDot d[WASHER_FRONT_MAX];
    TEST_ASSERT_EQUAL(1 + 1 + 9 + 0 + 8, washer_front(1908, d));
    TEST_ASSERT_EQUAL(0, d[0].x);                    // 12 o'clock, by the edge
    TEST_ASSERT_EQUAL(-1110, d[0].y);
}

static void test_front_every_number() {
    for (int number = 1; number <= 2048; number++) {
        WasherDot d[WASHER_FRONT_MAX];
        int n = washer_front(number, d), got[4] = {0, 0, 0, 0};
        const int want[4] = {number / 1000, number / 100 % 10, number / 10 % 10, number % 10};
        TEST_ASSERT_EQUAL(1 + want[0] + want[1] + want[2] + want[3], n);
        TEST_ASSERT_TRUE(radius(d[0]) > WASHER_CLEAR + 60 && radius(d[0]) < WASHER_R - 60);
        for (int i = 1; i < n; i++) {
            got[quarter(d[i])]++;
            // clear of the cross's lines, the hole and the rim
            TEST_ASSERT_TRUE(abs(d[i].x) > 100 && abs(d[i].y) > 100);
            TEST_ASSERT_TRUE(radius(d[i]) > WASHER_HOLE + 120 && radius(d[i]) < WASHER_CLEAR - 100);
            for (int j = 1; j < i; j++) TEST_ASSERT_TRUE(apart(d[i], d[j]) > 170);
        }
        TEST_ASSERT_EQUAL_INT_ARRAY(want, got, 4);
    }
}

static void test_front_not_a_word() {
    WasherDot d[WASHER_FRONT_MAX];
    TEST_ASSERT_EQUAL(0, washer_front(0, d));
    TEST_ASSERT_EQUAL(0, washer_front(2049, d));
    TEST_ASSERT_EQUAL(0, washer_front(-3, d));
}

static void test_back() {
    for (int place = 1; place <= 24; place++) {
        WasherDot d[WASHER_BACK_MAX];
        TEST_ASSERT_EQUAL(place, washer_back(place, d));
        for (int i = 0; i < place; i++) {
            TEST_ASSERT_TRUE(radius(d[i]) > WASHER_HOLE + 120 && radius(d[i]) < WASHER_CLEAR - 100);   // never where the front's mark goes
            for (int j = 0; j < i; j++) TEST_ASSERT_TRUE(apart(d[i], d[j]) > 170);
        }
    }
    WasherDot d[WASHER_BACK_MAX];
    TEST_ASSERT_EQUAL(0, washer_back(0, d));
    TEST_ASSERT_EQUAL(0, washer_back(25, d));
    washer_back(1, d);
    TEST_ASSERT_EQUAL(0, d[0].x);                    // the first at the top
    TEST_ASSERT_TRUE(d[0].y < 0);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_front_unveil);
    RUN_TEST(test_front_every_number);
    RUN_TEST(test_front_not_a_word);
    RUN_TEST(test_back);
    return UNITY_END();
}
