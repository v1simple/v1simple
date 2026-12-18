/**
 * Regression boundary: classify latch write/readback outcomes and choose the
 * matching rail-wait or fallback path.
 */
#include <unity.h>

#include "../../include/battery_latch_shutdown_policy.h"

namespace {

using battery_latch_shutdown_policy::Verification;

void assertDecision(const battery_latch_shutdown_policy::Input& input, Verification expectedVerification,
                    bool expectedWait, const char* expectedFallbackReason) {
    const auto decision = battery_latch_shutdown_policy::evaluate(input);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(expectedVerification), static_cast<int>(decision.verification));
    TEST_ASSERT_EQUAL(expectedWait, decision.waitForRailCollapse);
    TEST_ASSERT_EQUAL_STRING(expectedFallbackReason,
                             battery_latch_shutdown_policy::batteryFallbackReason(decision.verification));
}

} // namespace

void setUp() {}
void tearDown() {}

void test_write_failure_skips_rail_wait_and_reports_write_failure() {
    assertDecision({false, false, false}, Verification::WRITE_FAILED, false, "latch_write_failed");
}

void test_readback_failure_still_waits_for_a_possible_rail_collapse() {
    assertDecision({true, false, false}, Verification::READBACK_FAILED, true, "latch_readback_failed");
}

void test_verified_low_reports_success_but_falls_back_if_the_rail_stays_alive() {
    assertDecision({true, true, true}, Verification::LATCH_LOW, true, "rail_alive_after_latch");
}

void test_verified_high_reports_stuck_latch_and_specific_fallback() {
    assertDecision({true, true, false}, Verification::LATCH_HIGH, true, "latch_readback_high");
}

void test_failed_write_dominates_impossible_readback_values() {
    assertDecision({false, true, true}, Verification::WRITE_FAILED, false, "latch_write_failed");
}

void test_unknown_verification_fails_toward_readback_failure() {
    const auto unknown = static_cast<Verification>(255);
    TEST_ASSERT_EQUAL_STRING("latch_readback_failed", battery_latch_shutdown_policy::batteryFallbackReason(unknown));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_write_failure_skips_rail_wait_and_reports_write_failure);
    RUN_TEST(test_readback_failure_still_waits_for_a_possible_rail_collapse);
    RUN_TEST(test_verified_low_reports_success_but_falls_back_if_the_rail_stays_alive);
    RUN_TEST(test_verified_high_reports_stuck_latch_and_specific_fallback);
    RUN_TEST(test_failed_write_dominates_impossible_readback_values);
    RUN_TEST(test_unknown_verification_fails_toward_readback_failure);
    return UNITY_END();
}
