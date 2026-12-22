// Test firmware, not the signer: self test of the Haller-2 lite int8 networks on the board (haller/selftest).
// Runs the board picture size (288 x 224) and the engine's default size (480 x 384) on one core, then on both cores,
// and prints over USB serial the hash lines of haller/selftest/expected.txt, the work size and the time of each step.
// Weights: the board blob of haller/weights.py, in flash, read in place; hot kernels in SRAM (HW8_HOT).
#include <Arduino.h>
#include <hardware/sync.h>

#include "selftest.h"

extern "C" const uint8_t hw8_weights[], hw8_weights_end[];

static uint32_t work[120 * 1024 / 4];
static hw8_detector det;
static hw8_reader rdr;

// second core: one job at a time, handed over through a shared slot (the multicore FIFO is left to the core library)
static void (*volatile job_fn)(void *);
static void *volatile job_arg;

void setup1() {}

void loop1()
{
    void (*f)(void *) = job_fn;
    if (f) {
        __dmb();
        f(job_arg);
        __dmb();
        job_fn = nullptr;
    }
}

static void two_cores(void *, void (*job)(void *), void *arg0, void *arg1)
{
    job_arg = arg1;
    __dmb();
    job_fn = job;
    job(arg0);
    while (job_fn)
        tight_loop_contents();
    __dmb();
}

static int64_t now_us() { return (int64_t)time_us_64(); }

static bool run(const char *label)
{
    static const int sizes[2][2] = {{224, 288}, {384, 480}};
    Serial.println(label);
    for (const auto &hw : sizes) {
        haller_selftest_result r;
        const int e = haller_selftest(&det, &rdr, hw[0], hw[1], work, sizeof work, now_us, &r);
        if (e) {
            Serial.printf("self test failed (%d)\n", e);
            return false;
        }
        Serial.printf("work %dx%d %u bytes\n", hw[1], hw[0], (unsigned)r.detector_work);
        Serial.printf("detector %dx%d hash %016llx\n", hw[1], hw[0], (unsigned long long)r.detector_hash);
        Serial.printf("detector+reader hash %016llx\n", (unsigned long long)r.hash);
        Serial.printf("time detector %lld ms, reader %lld ms (20 strips)\n", (long long)(r.detector_us / 1000),
                      (long long)(r.reader_us / 1000));
    }
    return true;
}

void setup()
{
    Serial.begin(115200);
    while (!Serial)
        delay(10);
    if (hw8_open(hw8_weights, (size_t)(hw8_weights_end - hw8_weights), &det, &rdr)) {
        Serial.println("weights: invalid blob");
        return;
    }
    hw8_set_parallel(nullptr, nullptr);
    if (!run("one core"))
        return;
    hw8_set_parallel(two_cores, nullptr);
    run("two cores");
    Serial.println("done");
}

void loop() { delay(1000); }
