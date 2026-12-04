// Host-side tests for the brew stop model. Run with `pio test -e native_autotune`.
#include "../../src/display/core/BrewStopModel.h"
#include <unity.h>

void setUp() {}
void tearDown() {}

static constexpr double DRIP = 2.5, LAG = 0.4, NORMAL = 1.3, TURBO = 4.0;
static double truth(double flow) { return DRIP + LAG * flow; }

static void test_mixed_shots_fit_both_flows() {
    BrewStopModel model;
    for (int i = 0; i < 12; i++) {
        const double flow = i % 3 == 0 ? TURBO : NORMAL;
        model.addShot(flow, truth(flow));
    }
    TEST_ASSERT_FLOAT_WITHIN(0.3, truth(NORMAL), model.fit().remaining(NORMAL));
    TEST_ASSERT_FLOAT_WITHIN(0.3, truth(TURBO), model.fit().remaining(TURBO));
}

static void test_normal_shots_do_not_break_turbo() {
    // The original bug: normal shots taught a lead time that stopped a turbo shot 8 g early.
    BrewStopModel model;
    for (int i = 0; i < 30; i++)
        model.addShot(NORMAL, truth(NORMAL));
    TEST_ASSERT_FLOAT_WITHIN(1.5, truth(TURBO), model.fit().remaining(TURBO));
}

static void test_one_shot_is_only_partly_believed() {
    BrewStopModel model;
    const double before = model.fit().remaining(NORMAL);
    model.addShot(NORMAL, before + 14.0);
    const double after = model.fit().remaining(NORMAL);
    TEST_ASSERT_TRUE(after > before);
    TEST_ASSERT_TRUE(after < before + 3.0);
}

static void test_survives_persisting() {
    BrewStopModel model({2.0, 0.5});
    for (int i = 0; i < 15; i++)
        model.addShot(1.0 + 0.2 * i, 3.0);
    const BrewStopModel loaded({2.0, 0.5}, model.serialize());
    TEST_ASSERT_FLOAT_WITHIN(0.02, model.fit().drip, loaded.fit().drip);
    TEST_ASSERT_FLOAT_WITHIN(0.02, model.fit().lag, loaded.fit().lag);
    TEST_ASSERT_EQUAL_STRING(model.serialize().c_str(), loaded.serialize().c_str());
    TEST_ASSERT_EQUAL_STRING("", BrewStopModel({}, "garbage").serialize().c_str());
}

static void test_no_drip_while_the_pump_keeps_running() {
    const BrewStopParams params{2.0, 0.5};
    TEST_ASSERT_FLOAT_WITHIN(1e-6, 0.5, params.remaining(1.0, false));
    TEST_ASSERT_FLOAT_WITHIN(1e-6, 2.5, params.remaining(1.0, true));
}

// Runs a 4 g/s shot that stops at 10 s with 38 g and gains 4 g, calling disturb(t, weight) on every reading.
template <typename F> static bool observe(F disturb, double &added) {
    ScaleGlitchDetector detector;
    BrewStopObserver observer;
    double flow;
    for (unsigned long t = 0; t <= 14200; t += 100) {
        double weight = t <= 10000 ? std::max(0.0, 38.0 - 0.004 * (10000 - t)) : 42.0 - 4.0 * std::exp(-(t - 10000.0) / 500.0);
        const bool reported = disturb(t, weight);
        if (reported && t <= 10000)
            detector.update(weight, t);
        if (reported)
            observer.updateWeight(weight, t);
        if (t == 10000)
            observer.begin(4.0, weight, detector, t);
        if (observer.poll(t, flow, added))
            return true;
    }
    return false;
}

static void test_observer() {
    double added;
    TEST_ASSERT_TRUE(observe([](unsigned long, double &) { return true; }, added));
    TEST_ASSERT_FLOAT_WITHIN(0.1, 4.0, added);
    // Bump before the stop, cup lifted afterwards, dropout while settling, scale gone for good.
    TEST_ASSERT_FALSE(observe(
        [](unsigned long t, double &w) {
            w += t == 8000 ? 20 : 0;
            return true;
        },
        added));
    TEST_ASSERT_FALSE(observe(
        [](unsigned long t, double &w) {
            w -= t > 12000 ? 200 : 0;
            return true;
        },
        added));
    TEST_ASSERT_FALSE(observe([](unsigned long t, double &) { return t < 10500 || t > 12000; }, added));
    TEST_ASSERT_FALSE(observe([](unsigned long t, double &) { return t < 11000; }, added));
    // A jump long before the stop (the tare at the start) does not matter.
    TEST_ASSERT_TRUE(observe(
        [](unsigned long t, double &w) {
            w += t < 500 ? 150 : 0;
            return true;
        },
        added));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_mixed_shots_fit_both_flows);
    RUN_TEST(test_normal_shots_do_not_break_turbo);
    RUN_TEST(test_one_shot_is_only_partly_believed);
    RUN_TEST(test_survives_persisting);
    RUN_TEST(test_no_drip_while_the_pump_keeps_running);
    RUN_TEST(test_observer);
    return UNITY_END();
}
