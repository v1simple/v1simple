#include <unity.h>

#include <string>

#include "../mocks/Arduino.h"
#include "../mocks/battery_manager.h"
#include "../mocks/display.h"
#include "../mocks/settings.h"
#include "../mocks/runtime_presentation_source.h"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

#include "../../include/battery_math.h"
#include "../../src/modules/power/power_module.cpp"

namespace {

BatteryManager battery;
V1Display display;
SettingsManager settings;
RuntimePresentationSource presentation{settings};
PowerModule power;

void setTime(unsigned long nowMs) {
    mockMillis = nowMs;
    mockMicros = nowMs * 1000UL;
}

void processAt(unsigned long nowMs) {
    setTime(nowMs);
    power.process();
}

struct ProbePowerLifecycle final : PowerLifecycle {
    int* preparationCalls = nullptr;
    int* abortCalls = nullptr;

    void prepareForShutdown() override {
        if (preparationCalls) {
            ++*preparationCalls;
        }
    }
    void resumeAfterAbortedShutdown() override {
        if (abortCalls) {
            ++*abortCalls;
        }
    }
};

} // namespace

void setUp() {
    setTime(0);
    battery.reset();
    battery.setOnBattery(true);
    battery.setHasBattery(true);
    battery.setBatteryPercent(60);
    display.reset();
    settings = SettingsManager{};
    settings.settings.autoPowerOffMinutes = 1;
    power = PowerModule{};
    power.begin(&battery, &display, &settings, presentation);
}

void tearDown() {}

void test_critical_protection_keeps_zero_invalid_but_accepts_deep_discharge() {
    TEST_ASSERT_TRUE(battery_math::criticalProtectionRequired(true, 3249));
    TEST_ASSERT_TRUE(battery_math::criticalProtectionRequired(true, 3200));
    TEST_ASSERT_TRUE(battery_math::criticalProtectionRequired(true, 3199));
    TEST_ASSERT_TRUE(battery_math::criticalProtectionRequired(true, 1));
    TEST_ASSERT_FALSE(battery_math::criticalProtectionRequired(true, 0));
    TEST_ASSERT_FALSE(battery_math::criticalProtectionRequired(false, 3199));
    TEST_ASSERT_FALSE(battery_math::criticalProtectionRequired(false, 1));
}

void test_critical_warning_does_not_depend_on_icon_presence_floor() {
    battery.setHasBattery(false);
    battery.setCritical(true);

    processAt(100);

    TEST_ASSERT_TRUE(power.ownsDisplayPresentation());
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, display.showLowBatteryCalls,
                                  "warning pixels wait for live-alert arbitration");
    power.restoreCriticalBatteryWarning();
    TEST_ASSERT_EQUAL(1, display.showLowBatteryCalls);
    TEST_ASSERT_FALSE(power.consumeDisplayRestoreRequest());
}

void test_live_alert_preemption_preserves_warning_lifecycle_and_restores_warning() {
    battery.setCritical(true);
    processAt(100);
    TEST_ASSERT_TRUE(power.ownsDisplayPresentation());
    TEST_ASSERT_FALSE(power.criticalBatteryWarningNeedsRestore());
    TEST_ASSERT_EQUAL(0, display.showLowBatteryCalls);

    power.noteCriticalBatteryWarningPreempted();
    TEST_ASSERT_TRUE_MESSAGE(power.ownsDisplayPresentation(),
                             "live-alert pixels must not cancel critical shutdown confirmation");
    TEST_ASSERT_TRUE(power.criticalBatteryWarningNeedsRestore());

    power.restoreCriticalBatteryWarning();
    TEST_ASSERT_TRUE(power.ownsDisplayPresentation());
    TEST_ASSERT_FALSE(power.criticalBatteryWarningNeedsRestore());
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, display.showLowBatteryCalls,
                                  "the safety warning must return after the live alert clears");
    power.restoreCriticalBatteryWarning();
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, display.showLowBatteryCalls,
                                  "an already-visible warning must not be repainted every loop");
}

void test_usb_transition_releases_warning_and_requests_one_authoritative_restore() {
    battery.setCritical(true);
    processAt(100);
    TEST_ASSERT_TRUE(power.ownsDisplayPresentation());

    battery.setOnBattery(false);
    processAt(200);

    TEST_ASSERT_FALSE(power.ownsDisplayPresentation());
    TEST_ASSERT_TRUE(power.consumeDisplayRestoreRequest());
    TEST_ASSERT_FALSE(power.consumeDisplayRestoreRequest());
}

void test_critical_shutdown_abort_releases_warning_for_authoritative_recovery() {
    int abortCalls = 0;
    ProbePowerLifecycle lifecycle;
    lifecycle.abortCalls = &abortCalls;
    power.setLifecycle(lifecycle);
    battery.setCritical(true);
    battery.powerOffResult = false;
    processAt(100);

    processAt(5101);

    TEST_ASSERT_EQUAL(1, battery.refreshVoltageCalls);
    TEST_ASSERT_EQUAL(1, battery.powerOffCalls);
    TEST_ASSERT_EQUAL(1, abortCalls);
    TEST_ASSERT_FALSE(power.ownsDisplayPresentation());
    TEST_ASSERT_TRUE(power.consumeDisplayRestoreRequest());
    TEST_ASSERT_TRUE(power.consumeDisplayBrightnessRestoreRequest());
    TEST_ASSERT_EQUAL(0, display.setBrightnessCalls);
}

void test_critical_shutdown_is_cancelled_when_fresh_read_is_unavailable() {
    battery.setCritical(true);
    battery.setRefreshVoltageResult(false);
    processAt(100);

    processAt(5101);

    TEST_ASSERT_EQUAL(1, battery.refreshVoltageCalls);
    TEST_ASSERT_EQUAL(0, battery.powerOffCalls);
    TEST_ASSERT_FALSE(power.ownsDisplayPresentation());
    TEST_ASSERT_TRUE(power.consumeDisplayRestoreRequest());
}

void test_critical_shutdown_is_cancelled_when_fresh_read_recovers() {
    battery.setCritical(true);
    battery.setCriticalAfterRefresh(false);
    processAt(100);

    processAt(5101);

    TEST_ASSERT_EQUAL(1, battery.refreshVoltageCalls);
    TEST_ASSERT_EQUAL(0, battery.powerOffCalls);
    TEST_ASSERT_FALSE(power.ownsDisplayPresentation());
    TEST_ASSERT_TRUE(power.consumeDisplayRestoreRequest());
}

void test_critical_shutdown_reuses_successful_warning_window_read() {
    battery.setCritical(true);
    processAt(100);
    mockMillis = 200;
    battery.recordVoltageSample();

    processAt(5101);

    TEST_ASSERT_EQUAL(0, battery.refreshVoltageCalls);
    TEST_ASSERT_EQUAL(1, battery.powerOffCalls);
}

void test_critical_shutdown_does_not_accept_pre_warning_read() {
    battery.setCritical(true);
    mockMillis = 99;
    battery.recordVoltageSample();
    battery.setRefreshVoltageResult(false);
    processAt(100);

    processAt(5101);

    TEST_ASSERT_EQUAL(1, battery.refreshVoltageCalls);
    TEST_ASSERT_EQUAL(0, battery.powerOffCalls);
    TEST_ASSERT_FALSE(power.ownsDisplayPresentation());
}

void test_critical_shutdown_does_not_treat_trigger_sample_as_confirmation() {
    battery.setCritical(true);
    mockMillis = 100;
    battery.recordVoltageSample();
    battery.setRefreshVoltageResult(false);
    processAt(100);

    processAt(5101);

    TEST_ASSERT_EQUAL(1, battery.refreshVoltageCalls);
    TEST_ASSERT_EQUAL(0, battery.powerOffCalls);
}

void test_auto_power_abort_retries_only_after_a_full_interval() {
    power.onV1DataReceived();
    setTime(1000);
    power.onV1ConnectionChange(false);
    TEST_ASSERT_EQUAL_UINT32(1000, power.autoPowerOffTimerStartForTest());
    battery.powerOffResult = false;

    processAt(61000);
    TEST_ASSERT_EQUAL(1, battery.powerOffCalls);
    TEST_ASSERT_EQUAL_UINT32(61000, power.autoPowerOffTimerStartForTest());

    processAt(120999);
    TEST_ASSERT_EQUAL(1, battery.powerOffCalls);

    processAt(121000);
    TEST_ASSERT_EQUAL(2, battery.powerOffCalls);
    TEST_ASSERT_EQUAL_UINT32(121000, power.autoPowerOffTimerStartForTest());
}

void test_auto_power_timer_armed_at_rollover_waits_full_interval() {
    power.onV1DataReceived();
    setTime(0);
    power.onV1ConnectionChange(false);
    TEST_ASSERT_TRUE(power.autoPowerOffTimerRunningForTest());
    TEST_ASSERT_EQUAL_UINT32(0, power.autoPowerOffTimerStartForTest());

    processAt(0);
    TEST_ASSERT_EQUAL(0, battery.powerOffCalls);
    processAt(59999);
    TEST_ASSERT_EQUAL(0, battery.powerOffCalls);
    processAt(60000);
    TEST_ASSERT_EQUAL(1, battery.powerOffCalls);
}

void test_shutdown_preparation_cannot_veto_physical_poweroff() {
    int preparationCalls = 0;
    int abortCalls = 0;
    ProbePowerLifecycle lifecycle;
    lifecycle.preparationCalls = &preparationCalls;
    lifecycle.abortCalls = &abortCalls;
    power.setLifecycle(lifecycle);

    power.performShutdown();

    TEST_ASSERT_EQUAL(1, preparationCalls);
    TEST_ASSERT_EQUAL(0, abortCalls);
    TEST_ASSERT_EQUAL(1, display.showShutdownCalls);
    TEST_ASSERT_EQUAL(1, battery.powerOffCalls);
}

void test_auto_power_reconciliation_does_not_arm_without_real_presence() {
    processAt(10000);
    TEST_ASSERT_FALSE(power.autoPowerOffArmedForTest());
    TEST_ASSERT_FALSE(power.autoPowerOffTimerRunningForTest());
    TEST_ASSERT_EQUAL_INT(0, battery.powerOffCalls);
}

void test_disabling_auto_power_cancels_without_shutdown_and_reenable_starts_fresh() {
    power.onV1DataReceived();
    setTime(1000);
    power.onV1ConnectionChange(false);
    TEST_ASSERT_TRUE(power.autoPowerOffTimerRunningForTest());
    settings.settings.autoPowerOffMinutes = 0;
    setTime(2000);
    processAt(mockMillis);
    TEST_ASSERT_FALSE(power.autoPowerOffTimerRunningForTest());
    TEST_ASSERT_EQUAL_INT(0, battery.powerOffCalls);
    settings.settings.autoPowerOffMinutes = 1;
    setTime(10000);
    processAt(mockMillis);
    TEST_ASSERT_EQUAL_UINT32(10000, power.autoPowerOffTimerStartForTest());
    setTime(69999);
    processAt(mockMillis);
    TEST_ASSERT_EQUAL_INT(0, battery.powerOffCalls);
    setTime(70000);
    processAt(mockMillis);
    TEST_ASSERT_EQUAL_INT(1, battery.powerOffCalls);
}

void test_delayed_confirmation_rejects_stale_low_after_sensor_loss() {
    const uint32_t start = UINT32_MAX - 2000u;
    battery.setCritical(true);
    processAt(start);
    battery.recordVoltageSample();
    processAt(start + 1000u);
    battery.setRefreshVoltageResult(false);

    // Simulate a blocked loop. The second low predates a full ADC polling period.
    processAt(start + 12000u);
    TEST_ASSERT_EQUAL(0, battery.powerOffCalls);
    TEST_ASSERT_EQUAL(1, battery.refreshVoltageCalls);
    TEST_ASSERT_FALSE(power.ownsDisplayPresentation());
    processAt(start + 12001u);
    TEST_ASSERT_FALSE(power.ownsDisplayPresentation());

    battery.recordVoltageSample();
    processAt(start + 13000u);
    TEST_ASSERT_TRUE(power.ownsDisplayPresentation());
    battery.setRefreshVoltageResult(true);
    processAt(start + 18001u);
    TEST_ASSERT_EQUAL(1, battery.powerOffCalls);
}

void test_begin_clears_previous_inactivity_timer_and_presence() {
    setTime(100);
    power.onAlpSignalChange(true);
    power.onAlpSignalChange(false);
    TEST_ASSERT_TRUE(power.autoPowerOffTimerRunningForTest());
    power.begin(&battery, &display, &settings, presentation);
    processAt(60100);
    TEST_ASSERT_EQUAL(0, battery.powerOffCalls);
    TEST_ASSERT_FALSE(power.autoPowerOffArmedForTest());
    TEST_ASSERT_FALSE(power.autoPowerOffTimerRunningForTest());

    power.onV1ConnectionChange(true);
    power.begin(&battery, &display, &settings, presentation);
    power.onAlpSignalChange(true);
    power.onAlpSignalChange(false);
    TEST_ASSERT_TRUE(power.autoPowerOffTimerRunningForTest());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_delayed_confirmation_rejects_stale_low_after_sensor_loss);
    RUN_TEST(test_begin_clears_previous_inactivity_timer_and_presence);
    RUN_TEST(test_auto_power_reconciliation_does_not_arm_without_real_presence);
    RUN_TEST(test_disabling_auto_power_cancels_without_shutdown_and_reenable_starts_fresh);
    RUN_TEST(test_critical_protection_keeps_zero_invalid_but_accepts_deep_discharge);
    RUN_TEST(test_critical_warning_does_not_depend_on_icon_presence_floor);
    RUN_TEST(test_live_alert_preemption_preserves_warning_lifecycle_and_restores_warning);
    RUN_TEST(test_usb_transition_releases_warning_and_requests_one_authoritative_restore);
    RUN_TEST(test_critical_shutdown_abort_releases_warning_for_authoritative_recovery);
    RUN_TEST(test_critical_shutdown_is_cancelled_when_fresh_read_is_unavailable);
    RUN_TEST(test_critical_shutdown_is_cancelled_when_fresh_read_recovers);
    RUN_TEST(test_critical_shutdown_reuses_successful_warning_window_read);
    RUN_TEST(test_critical_shutdown_does_not_accept_pre_warning_read);
    RUN_TEST(test_critical_shutdown_does_not_treat_trigger_sample_as_confirmation);
    RUN_TEST(test_auto_power_abort_retries_only_after_a_full_interval);
    RUN_TEST(test_auto_power_timer_armed_at_rollover_waits_full_interval);
    RUN_TEST(test_shutdown_preparation_cannot_veto_physical_poweroff);
    return UNITY_END();
}
