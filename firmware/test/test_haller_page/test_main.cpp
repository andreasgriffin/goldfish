// Focused Haller full-page detector tests. The former test_page_reader suite
// exercises the retired Goldfish detector's old geometric heuristics.
#include <unity.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/app/page_reader.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "../../src/sim/stb_image.h"

static void test_detect_printed_seed_image() {
    int w, h, n;
    uint8_t *img = stbi_load("sim/samples/printed_seed_12.png", &w, &h, &n, 1);
    TEST_ASSERT_NOT_NULL(img);
    Page page = {};
    const bool ok = page_find(img, w, h, &page);
    stbi_image_free(img);
    TEST_ASSERT_TRUE(ok);
    int found = 0, guessed = 0;
    for (int i = 0; i < page.n; i++) {
        if (page.words[i].guessed) guessed++;
        else found++;
    }
    printf("Haller full-resolution printed page: %d boxes, %d guessed\n", found, guessed);
    TEST_ASSERT_EQUAL(12, found);
    TEST_ASSERT_EQUAL(0, guessed);
}

static void test_detect_printed_seed_camera_frame() {
    int w, h, n;
    uint8_t *img = stbi_load("sim/samples/printed_seed_12.png", &w, &h, &n, 1);
    TEST_ASSERT_NOT_NULL(img);
    static uint8_t camera[240 * 180];
    memset(camera, 230, sizeof(camera));
    const int rw = (w * 180 < h * 240) ? w * 180 / h : 240;
    const int rh = (w * 180 < h * 240) ? 180 : h * 240 / w;
    const int ox = (240 - rw) / 2, oy = (180 - rh) / 2;
    for (int y = 0; y < rh; y++)
        for (int x = 0; x < rw; x++) {
            const int x0 = x * w / rw, x1 = (x + 1) * w / rw;
            const int y0 = y * h / rh, y1 = (y + 1) * h / rh;
            unsigned sum = 0, count = 0;
            for (int sy = y0; sy < y1; sy++)
                for (int sx = x0; sx < x1; sx++) sum += img[sy * w + sx], count++;
            camera[(oy + y) * 240 + ox + x] = uint8_t(sum / count);
        }
    stbi_image_free(img);

    // Same 86,400-byte disposable search arena lent by the camera firmware.
    static uint8_t workspace[2 * 240 * 180];
    Page page = {};
    const bool ok = page_find_with_workspace(camera, 240, 180, workspace, sizeof(workspace), &page);
    TEST_ASSERT_TRUE(ok);
    int found = 0, guessed = 0;
    for (int i = 0; i < page.n; i++) {
        if (page.words[i].guessed) guessed++;
        else found++;
    }
    printf("Haller 240x180 camera frame: %d boxes, %d guessed\n", found, guessed);
    TEST_ASSERT_EQUAL(12, found);
    TEST_ASSERT_EQUAL(0, guessed);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_detect_printed_seed_image);
    RUN_TEST(test_detect_printed_seed_camera_frame);
    return UNITY_END();
}
