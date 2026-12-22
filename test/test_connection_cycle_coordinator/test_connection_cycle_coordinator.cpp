#include <unity.h>

#include "../mocks/Arduino.h"
#include "../../src/modules/system/connection_cycle_coordinator_module.cpp"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

namespace {

struct ProviderProbe final : ConnectionCycleLifecycle {
    uint32_t stopObdScanCalls = 0;
    uint32_t cancelObdConnectCalls = 0;
    uint32_t stopProxyAdvertisingCalls = 0;
    uint32_t disconnectProxyPhoneCalls = 0;
    bool obdScanStopped = true;
    bool obdConnectIdle = true;
    bool proxyFullyStopped = true;
    void stopObdScan() override { ++stopObdScanCalls; }
    void cancelObdConnect() override { ++cancelObdConnectCalls; }
    void stopProxyAdvertising() override { ++stopProxyAdvertisingCalls; }
    void disconnectProxyPhones() override { ++disconnectProxyPhoneCalls; }
    bool isObdScanStopped() const override { return obdScanStopped; }
    bool isObdConnectIdle() const override { return obdConnectIdle; }
    bool isProxyFullyStopped() const override { return proxyFullyStopped; }
};

CycleContext connectedContext(uint32_t nowMs) {
    CycleContext ctx;
    ctx.nowMs = nowMs;
    ctx.bootReady = true;
    ctx.v1GattConnected = true;
    ctx.v1LastEventMs = 100;
    ctx.obdScanWindowMs = 1000;
    ctx.obdRetryIntervalMs = 30000;
    ctx.proxyOpenWindowMs = 1000;
    ctx.v1SettleFallbackMs = 500;
    ctx.cycleTeardownAckTimeoutMs = 25;
    return ctx;
}

void enterPostV1Phase(ConnectionCycleCoordinatorModule& module, CycleContext& ctx) {
    ctx.nowMs = 100;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());
    ctx.nowMs = 600;
    module.update(ctx);
}

} // namespace

void setUp() {}
void tearDown() {}

void test_proxy_app_mode_keeps_advertising_without_a_phone_past_the_legacy_window() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0);
    ctx.proxyEnabled = true;
    enterPostV1Phase(module, ctx);

    ctx.nowMs += ctx.proxyOpenWindowMs;
    module.update(ctx);
    TEST_ASSERT_TRUE(module.proxyAdvertisingAllowed());
    ctx.nowMs += 600000;
    module.update(ctx);
    TEST_ASSERT_TRUE(module.proxyAdvertisingAllowed());
    TEST_ASSERT_EQUAL_UINT32(0, probe.stopProxyAdvertisingCalls);
}

void test_proxy_window_exits_directly_to_steady_without_wifi_dwell() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0);
    ctx.proxyEnabled = true;
    ctx.obdEnabled = true;

    enterPostV1Phase(module, ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, module.state());

    ctx.nowMs = 1600;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::PROXY_OPEN, module.state());

    ctx.nowMs = 2599;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::PROXY_OPEN, module.state());

    ctx.nowMs = 2600;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::STEADY, module.state());
    TEST_ASSERT_EQUAL_UINT32(1, probe.stopProxyAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT32(4, module.totalTransitionCount());
}

void test_obd_failure_reaches_steady_and_retry_keeps_original_attempt_anchor() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0);
    ctx.obdEnabled = true;
    ctx.obdSavedAddressValid = true;

    enterPostV1Phase(module, ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, module.state());

    ctx.nowMs = 601;
    ctx.obdState = ObdConnectionState::CONNECTING;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_CONNECT, module.state());

    ctx.nowMs = 602;
    ctx.obdState = ObdConnectionState::DISCONNECTED;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::STEADY, module.state());
    TEST_ASSERT_EQUAL_UINT32(1, probe.cancelObdConnectCalls);

    TEST_ASSERT_FALSE(module.obdRetryAllowed(30600));
    TEST_ASSERT_TRUE(module.obdRetryAllowed(30601));
}

void test_obd_attempt_at_millis_zero_still_enables_bounded_retry() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(UINT32_MAX - 500u);
    ctx.v1LastEventMs = UINT32_MAX - 500u;
    ctx.obdEnabled = true;
    ctx.obdSavedAddressValid = true;

    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.nowMs = 0u;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, module.state());

    ctx.nowMs = 1000u;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::STEADY, module.state());
    TEST_ASSERT_FALSE(module.obdRetryAllowed(29999u));
    TEST_ASSERT_TRUE(module.obdRetryAllowed(30000u));
}

void test_obd_scan_timeout_stops_scan_before_opening_proxy() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0);
    ctx.obdEnabled = true;
    ctx.obdSavedAddressValid = true;
    ctx.proxyEnabled = true;
    ctx.proxyClientConnectedOnceThisBoot = true;

    enterPostV1Phase(module, ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, module.state());

    ctx.nowMs = 1600;
    module.update(ctx);
    TEST_ASSERT_EQUAL_UINT32(1, probe.stopObdScanCalls);
    TEST_ASSERT_EQUAL(CycleState::PROXY_OPEN, module.state());
    TEST_ASSERT_TRUE(module.proxyAdvertisingAllowed());
}

void test_successful_obd_settle_is_not_reordered_behind_proxy() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0);
    ctx.obdEnabled = true;
    ctx.obdSavedAddressValid = true;
    ctx.proxyEnabled = true;

    enterPostV1Phase(module, ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, module.state());

    ctx.nowMs = 700;
    ctx.obdConnected = true;
    ctx.obdState = ObdConnectionState::POLLING;
    ctx.obdHasValidSpeedSample = true;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_SETTLED, module.state());

    ctx.nowMs = 701;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::STEADY, module.state());
    TEST_ASSERT_FALSE(module.proxyAdvertisingAllowed());
}

void test_v1_drop_teardown_returns_to_scan_before_any_new_obd_attempt() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0);

    enterPostV1Phase(module, ctx);
    TEST_ASSERT_EQUAL(CycleState::STEADY, module.state());

    ctx.nowMs = 700;
    ctx.v1GattConnected = false;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::TEARDOWN, module.state());
    TEST_ASSERT_EQUAL_UINT32(1, probe.stopObdScanCalls);
    TEST_ASSERT_EQUAL_UINT32(1, probe.cancelObdConnectCalls);

    ctx.nowMs = 701;
    module.update(ctx);
    TEST_ASSERT_EQUAL_UINT32(1, probe.stopProxyAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT32(1, probe.disconnectProxyPhoneCalls);

    ctx.nowMs = 702;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::SCAN_V1, module.state());
}

void test_v1_drop_with_polling_obd_waits_for_scan_and_phone_cleanup() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0);
    ctx.obdEnabled = true;
    ctx.obdSavedAddressValid = true;
    ctx.obdConnected = true;
    ctx.obdState = ObdConnectionState::POLLING;
    ctx.obdPollingLinkEstablished = true;
    enterPostV1Phase(module, ctx);
    ctx.v1GattConnected = false;
    probe.obdScanStopped = false;
    probe.obdConnectIdle = false;
    probe.proxyFullyStopped = false;
    module.update(ctx);
    TEST_ASSERT_EQUAL_UINT32(1, probe.stopObdScanCalls);
    TEST_ASSERT_EQUAL_UINT32(0, probe.cancelObdConnectCalls);
    module.update(ctx);
    TEST_ASSERT_EQUAL_UINT32(0, probe.disconnectProxyPhoneCalls);
    probe.obdScanStopped = true;
    module.update(ctx);
    TEST_ASSERT_EQUAL_UINT32(1, probe.stopProxyAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT32(1, probe.disconnectProxyPhoneCalls);
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::TEARDOWN, module.state());
    probe.proxyFullyStopped = true;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::SCAN_V1, module.state());

    ctx.v1GattConnected = true;
    module.update(ctx);
    ctx.proxyClientConnected = true;
    ctx.v1GattConnected = false;
    module.update(ctx);
    TEST_ASSERT_EQUAL_UINT32(1, probe.cancelObdConnectCalls);
}

void test_verify_push_quiet_window_waits_for_both_ordinary_anchors() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(100);
    ctx.autoPushEnabled = true;
    ctx.obdEnabled = true;
    ctx.v1SettleQuietMs = 100;

    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.nowMs = 110;
    ctx.v1VerifyPushMatchEdge = true;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.v1VerifyPushMatchEdge = false;
    ctx.nowMs = 209;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.nowMs = 210;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, module.state());
}

void test_verify_push_quiet_window_is_wrap_safe_when_match_is_newer() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0xFFFFFF00u);
    ctx.v1LastEventMs = 0xFFFFFF00u;
    ctx.autoPushEnabled = true;
    ctx.obdEnabled = true;
    ctx.v1SettleQuietMs = 100;

    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.nowMs = 0x00000010u;
    ctx.v1VerifyPushMatchEdge = true;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.v1VerifyPushMatchEdge = false;
    ctx.nowMs = 0x00000073u;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.nowMs = 0x00000074u;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, module.state());
}

void test_verify_push_quiet_window_is_wrap_safe_when_v1_event_is_newer() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0xFFFFFF00u);
    ctx.v1LastEventMs = 0xFFFFFF00u;
    ctx.autoPushEnabled = true;
    ctx.obdEnabled = true;
    ctx.v1SettleQuietMs = 100;

    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.nowMs = 0xFFFFFF10u;
    ctx.v1VerifyPushMatchEdge = true;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.v1VerifyPushMatchEdge = false;
    ctx.v1LastEventMs = 0x00000020u;
    ctx.nowMs = 0x00000083u;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());

    ctx.nowMs = 0x00000084u;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, module.state());
}

void test_recovered_admission_accepts_same_tick_verify_edge_without_resetting_counters() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(0);
    ctx.proxyEnabled = true;
    enterPostV1Phase(module, ctx);
    TEST_ASSERT_EQUAL(CycleState::PROXY_OPEN, module.state());
    const uint32_t transitions = module.totalTransitionCount();

    module.requestRecoveredSettingsAdmission();
    ctx.nowMs = 700;
    ctx.autoPushEnabled = true;
    ctx.obdEnabled = true;
    ctx.obdSavedAddressValid = true;
    ctx.obdState = ObdConnectionState::WAIT_BOOT;
    ctx.proxyEnabled = false;
    ctx.v1SettleQuietMs = 100;
    ctx.v1VerifyPushMatchEdge = true;
    module.update(ctx);
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, module.state());
    TEST_ASSERT_EQUAL_UINT32(transitions + 1, module.totalTransitionCount());

    ctx.v1VerifyPushMatchEdge = false;
    ctx.nowMs = 799;
    module.update(ctx);
    TEST_ASSERT_FALSE(module.obdConnectAllowed());
    ctx.nowMs = 800;
    module.update(ctx);
    TEST_ASSERT_TRUE(module.obdConnectAllowed());
    TEST_ASSERT_EQUAL_UINT32(0, probe.cancelObdConnectCalls);
    TEST_ASSERT_EQUAL_UINT32(0, probe.disconnectProxyPhoneCalls);
}

void test_early_recovery_preserves_existing_verify_quiet_anchor() {
    ProviderProbe probe;
    ConnectionCycleCoordinatorModule module;
    module.begin(probe);
    CycleContext ctx = connectedContext(100);
    ctx.autoPushEnabled = true;
    ctx.obdEnabled = true;
    ctx.obdSavedAddressValid = true;
    ctx.obdState = ObdConnectionState::WAIT_BOOT;
    ctx.v1SettleQuietMs = 100;
    module.update(ctx);
    ctx.nowMs = 110;
    ctx.v1VerifyPushMatchEdge = true;
    module.update(ctx);

    module.requestRecoveredSettingsAdmission();
    ctx.nowMs = 209;
    ctx.v1VerifyPushMatchEdge = false;
    module.update(ctx);
    TEST_ASSERT_FALSE(module.obdConnectAllowed());
    ctx.nowMs = 210;
    module.update(ctx);
    TEST_ASSERT_TRUE(module.obdConnectAllowed());
}


void test_v1_return_respects_only_remaining_failed_attempt_delay() {
    for (uint32_t backAt : {10000u, 30000u, 60000u}) {
        ProviderProbe probe;
        ConnectionCycleCoordinatorModule module;
        module.begin(probe);
        CycleContext ctx = connectedContext(0);
        ctx.obdEnabled = ctx.obdSavedAddressValid = true;
        enterPostV1Phase(module, ctx);
        ctx.obdState = ObdConnectionState::CONNECTING;
        ctx.nowMs = 601;
        module.update(ctx);
        ctx.obdState = ObdConnectionState::DISCONNECTED;
        ctx.nowMs = 5601;
        module.update(ctx);
        ctx.v1GattConnected = false;
        for (ctx.nowMs = 5700; ctx.nowMs < 5705; ++ctx.nowMs) module.update(ctx);
        ctx.v1GattConnected = true;
        ctx.v1LastEventMs = ctx.nowMs = backAt;
        module.update(ctx);
        ctx.nowMs += 500;
        module.update(ctx);
        TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, module.state());
        if (ctx.nowMs < 30601) {
            TEST_ASSERT_FALSE(module.obdRetryAllowed(ctx.nowMs));
            ctx.nowMs = 30600;
            module.update(ctx);
            TEST_ASSERT_FALSE(module.obdRetryAllowed(ctx.nowMs));
            ctx.nowMs++;
            module.update(ctx);
        }
        TEST_ASSERT_TRUE(module.obdRetryAllowed(ctx.nowMs));
        module.recordObdRetryAttempt(ctx.nowMs);
        TEST_ASSERT_FALSE(module.obdRetryAllowed(ctx.nowMs + 1));
    }
}


void test_only_interrupted_polling_retry_gets_one_fresh_window() {
    for (bool timedOut : {false, true}) {
        ProviderProbe probe;
        ConnectionCycleCoordinatorModule m;
        m.begin(probe);
        auto c = connectedContext(0);
        c.obdEnabled = c.obdSavedAddressValid = true;
        enterPostV1Phase(m, c);
        c.obdState = ObdConnectionState::POLLING;
        c.obdConnected = c.obdPollingLinkEstablished = c.obdHasValidSpeedSample = true;
        for (c.nowMs = 601; c.nowMs <= 602; ++c.nowMs) m.update(c);
        c.obdConnected = c.obdPollingLinkEstablished = c.obdHasValidSpeedSample = false;
        c.obdState = ObdConnectionState::DISCONNECTED;
        c.nowMs = 180000;
        m.update(c);
        TEST_ASSERT_TRUE(m.obdRetryAllowed(c.nowMs));
        m.recordObdRetryAttempt(c.nowMs);
        c.obdState = ObdConnectionState::CONNECTING;
        m.update(c);
        if (timedOut) {
            c.nowMs += 5001;
            c.obdState = ObdConnectionState::DISCONNECTED;
            m.update(c);
        }

        auto stopAndReturn = [&]() {
            c.v1GattConnected = false;
            c.nowMs += 100;
            m.update(c);
            c.obdState = ObdConnectionState::DISCONNECTED;
            for (int tick = 0; tick < 4; ++tick) {
                ++c.nowMs;
                m.update(c);
                TEST_ASSERT_FALSE(m.obdRetryAllowed(c.nowMs));
            }
            c.v1GattConnected = true;
            c.nowMs += 13000;
            c.v1LastEventMs = c.nowMs;
            m.update(c);
            TEST_ASSERT_FALSE(m.obdRetryAllowed(c.nowMs));
            c.nowMs += 500;
            m.update(c);
            TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, m.state());
        };
        stopAndReturn();
        TEST_ASSERT_EQUAL(!timedOut, m.obdRetryAllowed(c.nowMs));
        if (!timedOut) {
            m.recordObdRetryAttempt(c.nowMs);
            c.obdState = ObdConnectionState::CONNECTING;
            ++c.nowMs;
            m.update(c);
            stopAndReturn();
            TEST_ASSERT_FALSE(m.obdRetryAllowed(c.nowMs));
        }
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_only_interrupted_polling_retry_gets_one_fresh_window);
    RUN_TEST(test_v1_return_respects_only_remaining_failed_attempt_delay);
    RUN_TEST(test_proxy_app_mode_keeps_advertising_without_a_phone_past_the_legacy_window);
    RUN_TEST(test_proxy_window_exits_directly_to_steady_without_wifi_dwell);
    RUN_TEST(test_obd_failure_reaches_steady_and_retry_keeps_original_attempt_anchor);
    RUN_TEST(test_obd_attempt_at_millis_zero_still_enables_bounded_retry);
    RUN_TEST(test_obd_scan_timeout_stops_scan_before_opening_proxy);
    RUN_TEST(test_successful_obd_settle_is_not_reordered_behind_proxy);
    RUN_TEST(test_v1_drop_teardown_returns_to_scan_before_any_new_obd_attempt);
    RUN_TEST(test_v1_drop_with_polling_obd_waits_for_scan_and_phone_cleanup);
    RUN_TEST(test_verify_push_quiet_window_waits_for_both_ordinary_anchors);
    RUN_TEST(test_verify_push_quiet_window_is_wrap_safe_when_match_is_newer);
    RUN_TEST(test_verify_push_quiet_window_is_wrap_safe_when_v1_event_is_newer);
    RUN_TEST(test_recovered_admission_accepts_same_tick_verify_edge_without_resetting_counters);
    RUN_TEST(test_early_recovery_preserves_existing_verify_quiet_anchor);
    return UNITY_END();
}
