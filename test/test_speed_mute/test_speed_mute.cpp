#include <unity.h>
#include <initializer_list>
#include <limits>

#include "../../src/modules/speed_mute/speed_mute_module.cpp"

void setUp() {}
void tearDown() {}

void test_invalid_speed_cannot_start_or_sustain_a_mute() {
    constexpr float infinity = std::numeric_limits<float>::infinity();
    for (float invalid : {-1.0f, 251.0f, -infinity, infinity, std::numeric_limits<float>::quiet_NaN()}) {
        SpeedMuteModule mute;
        mute.begin(true, 25, 3);
        TEST_ASSERT_FALSE(mute.update(invalid, true, 2000).shouldMute);
        TEST_ASSERT_TRUE(mute.update(0.0f, true, 2001).shouldMute);
        TEST_ASSERT_FALSE(mute.update(invalid, true, 2002).shouldMute);
        TEST_ASSERT_FALSE(mute.update(0.0f, true, 3501).shouldMute);
        TEST_ASSERT_TRUE(mute.update(0.0f, true, 3502).shouldMute);
    }
}

void test_startup_delay_and_immediate_release_on_disable() {
    SpeedMuteModule mute;
    mute.begin(true, 25, 0);
    TEST_ASSERT_FALSE(mute.update(0.0f, true, 1499).shouldMute);
    TEST_ASSERT_TRUE(mute.update(0.0f, true, 1500).shouldMute);
    mute.syncSettings(false, 25, 0);
    TEST_ASSERT_FALSE(mute.update(0.0f, true, 1501).shouldMute);
    mute.syncSettings(true, 25, 0);
    TEST_ASSERT_FALSE(mute.update(0.0f, true, 3000).shouldMute);
    TEST_ASSERT_TRUE(mute.update(0.0f, true, 3001).shouldMute);
    TEST_ASSERT_FALSE(mute.update(25.0f, true, 4501).shouldMute);
}

void test_lost_speed_releases_immediately_and_debounce_spans_rollover() {
    SpeedMuteModule mute;
    mute.begin(true, 25, 3);
    TEST_ASSERT_FALSE(mute.update(25.0f, true, UINT32_MAX - 502u).shouldMute);
    TEST_ASSERT_TRUE(mute.update(24.9f, true, UINT32_MAX - 501u).shouldMute);
    TEST_ASSERT_FALSE(mute.update(0.0f, false, UINT32_MAX - 500u).shouldMute);
    TEST_ASSERT_FALSE(mute.update(0.0f, true, 998u).shouldMute);
    TEST_ASSERT_TRUE(mute.update(0.0f, true, 999u).shouldMute);
    TEST_ASSERT_TRUE(mute.update(28.0f, true, 2498u).shouldMute);
    TEST_ASSERT_TRUE(mute.update(27.9f, true, 2499u).shouldMute);
    TEST_ASSERT_FALSE(mute.update(28.0f, true, 2500u).shouldMute);
}

void test_expired_debounce_does_not_rearm_after_a_full_clock_cycle() {
    SpeedMuteModule mute;
    mute.begin(true, 25, 3);
    TEST_ASSERT_TRUE(mute.update(0.0f, true, 2000).shouldMute);
    TEST_ASSERT_TRUE(mute.update(0.0f, true, 3500).shouldMute);
    TEST_ASSERT_TRUE(mute.update(0.0f, true, UINT32_MAX).shouldMute);
    TEST_ASSERT_FALSE(mute.update(28.0f, true, 2001).shouldMute);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_invalid_speed_cannot_start_or_sustain_a_mute);
    RUN_TEST(test_startup_delay_and_immediate_release_on_disable);
    RUN_TEST(test_lost_speed_releases_immediately_and_debounce_spans_rollover);
    RUN_TEST(test_expired_debounce_does_not_rearm_after_a_full_clock_cycle);
    return UNITY_END();
}
