/**
 * Regression boundary: Wi-Fi idle decisions use client and UI activity,
 * respect configured limits, and stay suppressed during maintenance boot.
 */
#include <unity.h>

#include "../../src/modules/wifi/wifi_auto_timeout_module.cpp"

static WifiAutoTimeoutInput baseInput() {
    WifiAutoTimeoutInput input;
    input.timeoutMins = 1;
    input.setupModeActive = true;
    input.nowMs = 60000;
    input.setupModeStartMs = 0;
    input.lastClientSeenMs = 0;
    input.lastUiActivityMs = 0;
    input.staCount = 0;
    input.inactivityGraceMs = 60000;
    return input;
}

void test_disabled_timeout_never_stops() {
    WifiAutoTimeoutModule module;
    WifiAutoTimeoutInput input = baseInput();
    input.timeoutMins = 0;

    const WifiAutoTimeoutResult result = module.evaluate(input);
    TEST_ASSERT_FALSE(result.timeoutEnabled);
    TEST_ASSERT_FALSE(result.shouldStop);
}

void test_inactive_elapsed_no_clients_stops() {
    WifiAutoTimeoutModule module;
    WifiAutoTimeoutInput input = baseInput();

    const WifiAutoTimeoutResult result = module.evaluate(input);
    TEST_ASSERT_TRUE(result.timeoutEnabled);
    TEST_ASSERT_TRUE(result.timeoutElapsed);
    TEST_ASSERT_TRUE(result.inactiveEnough);
    TEST_ASSERT_TRUE(result.shouldStop);
}

void test_recent_ui_activity_blocks_stop() {
    WifiAutoTimeoutModule module;
    WifiAutoTimeoutInput input = baseInput();
    input.lastUiActivityMs = 55000;  // 5s ago

    const WifiAutoTimeoutResult result = module.evaluate(input);
    TEST_ASSERT_TRUE(result.timeoutElapsed);
    TEST_ASSERT_FALSE(result.inactiveEnough);
    TEST_ASSERT_FALSE(result.shouldStop);
}

void test_client_presence_blocks_stop() {
    WifiAutoTimeoutModule module;
    WifiAutoTimeoutInput input = baseInput();
    input.staCount = 1;

    const WifiAutoTimeoutResult result = module.evaluate(input);
    TEST_ASSERT_TRUE(result.timeoutElapsed);
    TEST_ASSERT_TRUE(result.inactiveEnough);
    TEST_ASSERT_FALSE(result.shouldStop);
}

void test_uses_newest_activity_between_ui_and_client() {
    WifiAutoTimeoutModule module;
    WifiAutoTimeoutInput input = baseInput();
    input.nowMs = 120000;
    input.lastUiActivityMs = 10000;
    input.lastClientSeenMs = 90000;
    input.inactivityGraceMs = 30000;

    const WifiAutoTimeoutResult result = module.evaluate(input);
    TEST_ASSERT_EQUAL_UINT32(90000u, result.lastActivityMs);
    TEST_ASSERT_TRUE(result.timeoutElapsed);
    TEST_ASSERT_TRUE(result.inactiveEnough);   // 30s since 90000
    TEST_ASSERT_TRUE(result.shouldStop);
}

void test_setup_mode_inactive_never_stops() {
    WifiAutoTimeoutModule module;
    WifiAutoTimeoutInput input = baseInput();
    input.setupModeActive = false;

    const WifiAutoTimeoutResult result = module.evaluate(input);
    TEST_ASSERT_FALSE(result.shouldStop);
}

// Regression (escaped-bug class, 2026-07): the idle auto-timeout must never
// stop WiFi underneath a deliberate maintenance session — a stopped AP there
// has no user-visible recovery besides waiting for the maintenance reboot.
void test_maintenance_boot_suppresses_stop() {
    WifiAutoTimeoutModule module;
    WifiAutoTimeoutInput input = baseInput();  // would stop otherwise
    input.maintenanceBootMode = true;

    const WifiAutoTimeoutResult result = module.evaluate(input);
    TEST_ASSERT_TRUE(result.timeoutEnabled);
    TEST_ASSERT_TRUE(result.maintenanceSuppressed);
    TEST_ASSERT_FALSE(result.shouldStop);
}

void test_non_maintenance_not_marked_suppressed() {
    WifiAutoTimeoutModule module;
    WifiAutoTimeoutInput input = baseInput();

    const WifiAutoTimeoutResult result = module.evaluate(input);
    TEST_ASSERT_FALSE(result.maintenanceSuppressed);
    TEST_ASSERT_TRUE(result.shouldStop);
}

static WifiNoClientTimeoutInput baseNoClientInput() {
    WifiNoClientTimeoutInput input;
    input.nowMs = 61000UL;
    input.lastAnyClientSeenMs = 1000UL;
    input.manualTimeoutMs = 60000UL;
    input.autoTimeoutMs = 30000UL;
    return input;
}

void test_maintenance_boot_suppresses_no_client_stop() {
    WifiAutoTimeoutModule module;
    WifiNoClientTimeoutInput input = baseNoClientInput();
    input.maintenanceBootMode = true;

    const WifiNoClientTimeoutResult result = module.evaluateNoClient(input);
    TEST_ASSERT_TRUE(result.maintenanceSuppressed);
    TEST_ASSERT_TRUE(result.refreshLastSeen);
    TEST_ASSERT_FALSE(result.shouldStop);
}

void test_no_client_timeout_uses_manual_and_auto_limits() {
    WifiAutoTimeoutModule module;
    WifiNoClientTimeoutInput input = baseNoClientInput();

    WifiNoClientTimeoutResult result = module.evaluateNoClient(input);
    TEST_ASSERT_EQUAL_UINT64(60000UL, result.timeoutMs);
    TEST_ASSERT_TRUE(result.shouldStop);

    input.autoStarted = true;
    input.nowMs = 31000UL;
    result = module.evaluateNoClient(input);
    TEST_ASSERT_EQUAL_UINT64(30000UL, result.timeoutMs);
    TEST_ASSERT_TRUE(result.shouldStop);
}

void test_client_or_pending_sta_connect_refreshes_no_client_baseline() {
    WifiAutoTimeoutModule module;
    WifiNoClientTimeoutInput input = baseNoClientInput();
    input.clientPresent = true;
    TEST_ASSERT_TRUE(module.evaluateNoClient(input).refreshLastSeen);

    input.clientPresent = false;
    input.staConnectInProgress = true;
    const WifiNoClientTimeoutResult connecting = module.evaluateNoClient(input);
    TEST_ASSERT_TRUE(connecting.refreshLastSeen);
    TEST_ASSERT_FALSE(connecting.shouldStop);
}

void test_recent_activity_survives_millis_rollover_in_both_orders() {
    WifiAutoTimeoutModule module;
    auto input = baseInput();
    input.nowMs = 5000;
    input.setupModeStartMs = UINT32_MAX - 120000;
    for (int uiNewest = 0; uiNewest < 2; ++uiNewest) {
        input.lastClientSeenMs = uiNewest ? UINT32_MAX - 70000 : 4000;
        input.lastUiActivityMs = uiNewest ? 4000 : UINT32_MAX - 70000;
        const auto result = module.evaluate(input);
        TEST_ASSERT_EQUAL_UINT32(4000, result.lastActivityMs);
        TEST_ASSERT_TRUE(result.timeoutElapsed);
        TEST_ASSERT_FALSE(result.shouldStop);
    }
}

void test_elapsed_windows_use_the_device_clock_across_wrap() {
    WifiAutoTimeoutModule module;
    auto input = baseInput();
    input.nowMs = 5000;
    input.setupModeStartMs = UINT32_MAX - 10000;
    TEST_ASSERT_FALSE(module.evaluate(input).timeoutElapsed);
    input.setupModeStartMs = UINT32_MAX - 120000;
    input.lastClientSeenMs = UINT32_MAX - 54998;
    TEST_ASSERT_FALSE(module.evaluate(input).shouldStop);
    ++input.nowMs;
    TEST_ASSERT_TRUE(module.evaluate(input).shouldStop);

    auto noClient = baseNoClientInput();
    noClient.lastAnyClientSeenMs = UINT32_MAX - 54998;
    noClient.nowMs = 5000;
    TEST_ASSERT_FALSE(module.evaluateNoClient(noClient).shouldStop);
    ++noClient.nowMs;
    TEST_ASSERT_TRUE(module.evaluateNoClient(noClient).shouldStop);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_recent_activity_survives_millis_rollover_in_both_orders);
    RUN_TEST(test_elapsed_windows_use_the_device_clock_across_wrap);
    RUN_TEST(test_disabled_timeout_never_stops);
    RUN_TEST(test_inactive_elapsed_no_clients_stops);
    RUN_TEST(test_recent_ui_activity_blocks_stop);
    RUN_TEST(test_client_presence_blocks_stop);
    RUN_TEST(test_uses_newest_activity_between_ui_and_client);
    RUN_TEST(test_setup_mode_inactive_never_stops);
    RUN_TEST(test_maintenance_boot_suppresses_stop);
    RUN_TEST(test_non_maintenance_not_marked_suppressed);
    RUN_TEST(test_maintenance_boot_suppresses_no_client_stop);
    RUN_TEST(test_no_client_timeout_uses_manual_and_auto_limits);
    RUN_TEST(test_client_or_pending_sta_connect_refreshes_no_client_baseline);
    return UNITY_END();
}
