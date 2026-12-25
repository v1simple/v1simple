/**
 * Behavioral characterization of the production OBD runtime/state machine.
 * Tests drive public callbacks, runtime updates, and transport-boundary outcomes;
 * they do not replace the state machine with a test model.
 */
#include <unity.h>

#include <cmath>
#include <cstring>
#include <string>

#include "../mocks/Arduino.h"
#include "../mocks/discovery_radio_host.h"
#include "../../src/client_scan_grant.cpp"
#include "../../src/modules/gps/gps_runtime_status.h"
#include "obd_runtime_fixture.h"
#include "../../src/modules/obd/obd_elm327_parser.cpp"
#include "../../src/modules/obd/obd_runtime_module.cpp"
#include "../../src/modules/obd/obd_runtime_state_machine.cpp"
#include "../../src/modules/obd/obd_runtime_commands.cpp"
#include "../../src/modules/obd/obd_runtime_transport.cpp"
#include "../../src/modules/system/connection_cycle_coordinator_module.cpp"

// Exercise the real OBD runtime against a fresh GPS fallback.
class GpsRuntimeModule {
  public:
    float mph = 55.0f;
    bool getFreshSpeed(uint32_t now, float& speed, uint32_t& timestamp) const {
        speed = mph;
        timestamp = now - 20u;
        return true;
    }
    GpsRuntimeStatus snapshot(uint32_t) const {
        GpsRuntimeStatus status;
        status.qualityFresh = status.stableHasFix = true;
        status.satellites = 8;
        status.hdop = 1.0f;
        return status;
    }
};

#include "../../src/modules/speed/speed_source_selector.cpp"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

namespace {

constexpr const char* kSavedAddress = "A4:C1:38:00:11:22";

struct Fixture {
    ObdRuntimeModule runtime;
    ObdBleContext context;
    uint32_t nowMs = 10;

    Fixture() {
        context.bootReady = true;
        context.v1Connected = true;
        context.bleScanIdle = true;
        context.obdScanAllowed = true;
        context.obdConnectAllowed = true;
        context.obdRetryAllowed = true;
    }

    void begin(bool enabled = true, const char* savedAddress = kSavedAddress, int8_t minRssi = -80) {
        runtime.begin(nullptr, enabled, savedAddress, 0, minRssi);
    }

    void update(uint32_t atMs) {
        nowMs = atMs;
        mockMillis = atMs;
        runtime.update(atMs, context);
    }

    void advance(uint32_t deltaMs = 1) { update(nowMs + deltaMs); }

    void foundDuringScan(const char* name, const char* address, int rssi, uint8_t type = 0) {
        const uint32_t attempt = runtime.getStartScanCallCountForTest();
        TEST_ASSERT_NOT_EQUAL(0, attempt);
        runtime.setScanAttempt(attempt);
        runtime.onDeviceFound(name, address, rssi, type, attempt, currentHostEpoch());
    }

    void connectThroughDiscovery() {
        TEST_ASSERT_EQUAL(ObdConnectionState::WAIT_BOOT, runtime.getState());
        update(nowMs);
        TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, runtime.getState());

        advance();
        TEST_ASSERT_EQUAL_UINT32(1, runtime.getConnectCallCountForTest());
        runtime.setTestBleConnected(true);
        advance();
        TEST_ASSERT_EQUAL(ObdConnectionState::DISCOVERING, runtime.getState());

        advance(obd::POST_CONNECT_SETTLE_MS);
        TEST_ASSERT_EQUAL_UINT32(1, runtime.getDiscoverCallCountForTest());
        advance();
        advance();
        TEST_ASSERT_EQUAL(ObdConnectionState::AT_INIT, runtime.getState());
    }

    void respondToActiveCommand(const char* response) {
        advance(); // consume the synchronous test transport's write result
        runtime.onBleData(reinterpret_cast<const uint8_t*>(response), strlen(response));
        advance();
    }

    void finishInit(const char* banner = "ELM327 v1.5\r>", bool warm = false) {
        size_t commands = 0;
        while (runtime.getState() == ObdConnectionState::AT_INIT && commands < 12) {
            advance(obd::POST_SUBSCRIBE_SETTLE_MS);
            const ObdRuntimeStatus status = runtime.snapshot(nowMs);
            if (status.commandInFlight == ObdCommandKind::NONE) {
                continue;
            }
            const char* const command = runtime.getLastCommandForTest();
            const auto* sequence = warm ? obd::WARM_INIT_COMMANDS : obd::COLD_INIT_COMMANDS;
            TEST_ASSERT_TRUE(commands < (warm ? obd::WARM_INIT_COMMAND_COUNT : obd::COLD_INIT_COMMAND_COUNT));
            TEST_ASSERT_EQUAL_STRING(sequence[commands], command);
            const bool resetCommand = strncmp(command, "ATZ", 3) == 0;
            respondToActiveCommand(resetCommand ? banner : "OK\r>");
            commands++;
        }
        TEST_ASSERT_EQUAL_UINT32(warm ? obd::WARM_INIT_COMMAND_COUNT : obd::COLD_INIT_COMMAND_COUNT, commands);
        TEST_ASSERT_EQUAL(ObdConnectionState::POLLING, runtime.getState());
    }

    void bootToPolling() {
        begin();
        connectThroughDiscovery();
        finishInit();
    }

    uint32_t startSpeedCommand(bool deferTransport = false) {
        if (deferTransport) {
            runtime.deferNextTransportResultForTest();
        }
        advance();
        TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, runtime.snapshot(nowMs).commandInFlight);
        TEST_ASSERT_EQUAL_STRING(obd::SPEED_POLL_CMD, runtime.getLastCommandForTest());
        const uint32_t issuedMs = nowMs;
        if (!deferTransport) {
            advance();
        }
        return issuedMs;
    }

    void sendResponse(const char* response, uint32_t deltaMs = 1) {
        runtime.onBleData(reinterpret_cast<const uint8_t*>(response), strlen(response));
        advance(deltaMs);
    }

    void sendNextSpeedResponse(const char* response) {
        if (runtime.getState() == ObdConnectionState::ERROR_BACKOFF) {
            advance(obd::ERROR_PAUSE_MS);
        }
        TEST_ASSERT_EQUAL(ObdConnectionState::POLLING, runtime.getState());
        advance(obd::POLL_INTERVAL_MS + 1);
        if (runtime.snapshot(nowMs).commandInFlight == ObdCommandKind::NONE) {
            startSpeedCommand();
        } else {
            advance(); // consume the current command's transport write result
        }
        TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, runtime.snapshot(nowMs).commandInFlight);
        sendResponse(response);
    }
};

} // namespace

void setUp() {
    mockMillis = 0;
    mockMicros = 0;
}
void tearDown() {}

void test_initial_connection_runs_discovery_init_and_acquires_speed() {
    Fixture fixture;
    fixture.bootToPolling();

    fixture.startSpeedCommand();
    fixture.sendResponse("41 0D 64\r>");

    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdConnectionState::POLLING, status.state);
    TEST_ASSERT_TRUE(status.connected);
    TEST_ASSERT_TRUE(status.speedValid);
    TEST_ASSERT_EQUAL_UINT32(1, status.connectSuccesses);
    TEST_ASSERT_EQUAL_UINT32(1, status.pollCount);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 62.1371f, status.speedMph);
}

void test_due_speed_poll_waits_for_rssi_without_write_errors() {
    // Run ordinary 1 ms updates with successful asynchronous transport. The
    // 1 ms RSSI control and 8 ms RSSI case use the same 20 ms speed responses;
    // natural polling phase drift eventually overlaps RSSI and a due poll.
    for (uint32_t rssiLatencyMs : {1u, 8u}) {
        Fixture fixture;
        fixture.bootToPolling();
        ObdTransportOp pending = ObdTransportOp::NONE;
        uint32_t issuedMs = 0;
        uint32_t responseAtMs = 0;
        uint32_t rssiReads = 0;
        for (uint32_t nowMs = fixture.nowMs + 1; nowMs < 120000; ++nowMs) {
            const uint32_t latency = pending == ObdTransportOp::RSSI_READ ? rssiLatencyMs : 1;
            if (pending != ObdTransportOp::NONE && nowMs - issuedMs >= latency) {
                fixture.runtime.completePendingTransportForTest(true);
                if (pending == ObdTransportOp::WRITE) responseAtMs = issuedMs + 20;
                pending = ObdTransportOp::NONE;
            }
            if (responseAtMs != 0 && nowMs == responseAtMs) {
                fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>("41 0D 50\r>"), 10);
                responseAtMs = 0;
            }
            fixture.runtime.deferNextTransportResultForTest();
            fixture.update(nowMs);
            const auto next = fixture.runtime.pendingTransportOpForTest();
            if (next != ObdTransportOp::NONE && pending == ObdTransportOp::NONE) {
                pending = next;
                issuedMs = nowMs;
                if (next == ObdTransportOp::RSSI_READ) ++rssiReads;
            }
            const auto status = fixture.runtime.snapshot(nowMs);
            TEST_ASSERT_EQUAL_UINT32(0, status.pollErrors);
            TEST_ASSERT_EQUAL(ObdConnectionState::POLLING, status.state);
        }
        const auto status = fixture.runtime.snapshot(fixture.nowMs);
        TEST_ASSERT_GREATER_THAN_UINT32(200, status.pollCount);
        TEST_ASSERT_GREATER_THAN_UINT32(50, rssiReads);
        TEST_ASSERT_EQUAL_UINT32(0, status.staleSpeedCount);
        TEST_ASSERT_TRUE(status.speedValid);
    }
}

void test_manual_scan_times_out_to_idle_and_discards_candidate_session() {
    Fixture fixture;
    fixture.begin(true, "");
    TEST_ASSERT_TRUE(fixture.runtime.requestManualPairScan(fixture.nowMs));

    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::SCANNING, fixture.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getStartScanCallCountForTest());

    fixture.advance(obd::SCAN_DURATION_MS);
    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdConnectionState::IDLE, status.state);
    TEST_ASSERT_FALSE(status.manualScanPending);
    TEST_ASSERT_FALSE(status.savedAddressValid);
}

void test_previous_scan_or_controller_cannot_select_a_device() {
    Fixture fixture;
    fixture.begin(true, "");
    TEST_ASSERT_TRUE(fixture.runtime.requestManualPairScan(fixture.nowMs));
    fixture.advance();
    fixture.runtime.setScanAttempt(4);
    fixture.runtime.onDeviceFound(obd::DEVICE_NAME_CX, kSavedAddress, -50, 0, 3, currentHostEpoch());
    fixture.runtime.onDeviceFound(obd::DEVICE_NAME_CX, kSavedAddress, -50, 0, 4, currentHostEpoch() + 2);
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::SCANNING, fixture.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.getConnectCallCountForTest());
    fixture.runtime.onDeviceFound(obd::DEVICE_NAME_CX, kSavedAddress, -50, 0, 4, currentHostEpoch());
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
}

void test_manual_scan_honors_persisted_minus_100_dbm_threshold() {
    Fixture fixture;
    fixture.begin(true, "", -100);
    TEST_ASSERT_TRUE(fixture.runtime.requestManualPairScan(fixture.nowMs));

    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::SCANNING, fixture.runtime.getState());

    fixture.foundDuringScan(obd::DEVICE_NAME_CX, kSavedAddress, -95);
    fixture.advance();

    TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
}

static void startFdPlusDiscovery(Fixture& fixture) {
    fixture.begin();
    fixture.runtime.preferWriteWithResponse_ = true;
    TEST_ASSERT_TRUE(fixture.runtime.requestManualPairScan(fixture.nowMs));
    fixture.advance();
    fixture.foundDuringScan(nullptr, kSavedAddress, -50);
    fixture.foundDuringScan("vLinker FD-Android", kSavedAddress, -50);
    fixture.foundDuringScan("vLinker FD", kSavedAddress, -50);
    fixture.foundDuringScan("vLinker FD+ extra", kSavedAddress, -50);
    fixture.foundDuringScan("vLinker FD-IOS", kSavedAddress, -95);
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::SCANNING, fixture.runtime.getState());
    fixture.foundDuringScan("vLinker FD-IOS", "A4:C1:38:00:33:44", -50, 1);
    fixture.advance();
    TEST_ASSERT_EQUAL(obd::Adapter::FdPlus, fixture.runtime.manualCandidateAdapter_);
    TEST_ASSERT_FALSE(fixture.runtime.preferWriteWithResponse_);
    TEST_ASSERT_EQUAL_UINT8(1, fixture.runtime.connectAddrType_);
    fixture.advance();
    fixture.runtime.setTestBleConnected(true);
    fixture.advance();
    fixture.advance(obd::POST_CONNECT_SETTLE_MS);
    TEST_ASSERT_EQUAL(ObdTransportOp::DISCOVER, fixture.runtime.readyTransportResult_.op);
    TEST_ASSERT_EQUAL_STRING(kSavedAddress, fixture.runtime.getSavedAddress());
}

void test_fd_plus_manual_pair_preserves_random_address_and_saved_reconnect_uses_warm_init() {
    Fixture fixture;
    startFdPlusDiscovery(fixture);
    fixture.advance();
    fixture.advance();
    fixture.finishInit("ATZ\r\rELM327 v2.2\r\r>");
    TEST_ASSERT_EQUAL_STRING("A4:C1:38:00:33:44", fixture.runtime.getSavedAddress());
    TEST_ASSERT_EQUAL_UINT8(1, fixture.runtime.getSavedAddrType());
    TEST_ASSERT_EQUAL(obd::Adapter::Unknown, fixture.runtime.manualCandidateAdapter_);
    Fixture reboot;
    reboot.runtime.begin(nullptr, true, fixture.runtime.getSavedAddress(), fixture.runtime.getSavedAddrType(), -80);
    reboot.connectThroughDiscovery();
    TEST_ASSERT_EQUAL_UINT8(1, reboot.runtime.connectAddrType_);
    TEST_ASSERT_FALSE(reboot.runtime.connectTargetFromManualCandidate_);
    reboot.finishInit("ELM327 v2.2\r\r>");
    reboot.startSpeedCommand();
    reboot.sendResponse("410D69\r\r>");
    TEST_ASSERT_FLOAT_WITHIN(0.01f, kmhToMph(105), reboot.runtime.snapshot(reboot.nowMs).speedMph);
    reboot.runtime.setTestBleConnected(false);
    reboot.runtime.onBleDisconnect(19);
    reboot.advance();
    TEST_ASSERT_FALSE(reboot.runtime.snapshot(reboot.nowMs).speedValid);
    reboot.advance();
    reboot.advance();
    reboot.runtime.setTestBleConnected(true);
    reboot.advance();
    reboot.advance(obd::POST_CONNECT_SETTLE_MS);
    reboot.advance();
    reboot.advance();
    TEST_ASSERT_EQUAL_UINT32(2, reboot.runtime.getDiscoverCallCountForTest());
    reboot.finishInit(nullptr, true);
    reboot.startSpeedCommand();
    reboot.sendResponse("410D00\r\r>");
    TEST_ASSERT_TRUE(reboot.runtime.snapshot(reboot.nowMs).speedValid);
    TEST_ASSERT_EQUAL_FLOAT(0, reboot.runtime.snapshot(reboot.nowMs).speedMph);
}

void test_fd_plus_profile_mismatch_preserves_saved_cx_and_bond() {
    for (bool linkLost : {false, true}) {
        Fixture fixture;
        startFdPlusDiscovery(fixture);
        fixture.runtime.readyTransportResult_.success = false;
        fixture.runtime.readyTransportResult_.profileMismatch = true;
        if (linkLost) fixture.runtime.onBleDisconnect(19);
        fixture.advance();
        const auto status = fixture.runtime.snapshot(fixture.nowMs);
        TEST_ASSERT_EQUAL(ObdFailureReason::PROFILE_MISMATCH, status.lastFailure);
        TEST_ASSERT_EQUAL_UINT32(0, status.securityRepairs);
        TEST_ASSERT_EQUAL(ObdConnectionState::IDLE, status.state);
        TEST_ASSERT_EQUAL_STRING(kSavedAddress, fixture.runtime.getSavedAddress());
        TEST_ASSERT_EQUAL_UINT8(0, fixture.runtime.getSavedAddrType());
    }
}

void test_saved_profile_rejection_has_a_bounded_retry_budget() {
    for (const bool withTimeout : {false, true}) {
        Fixture fixture;
        fixture.begin();
        for (uint8_t attempt = 0; attempt < obd::MAX_DIRECT_CONNECT_FAILURES; ++attempt) {
            if (withTimeout && attempt + 1 == obd::MAX_DIRECT_CONNECT_FAILURES) {
                fixture.advance();
                TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
                fixture.runtime.deferNextTransportResultForTest();
                fixture.advance();
                fixture.advance(obd::CONNECT_TIMEOUT_MS);
                TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, fixture.runtime.getState());
                TEST_ASSERT_EQUAL(ObdFailureReason::CONNECT_TIMEOUT, fixture.runtime.snapshot(fixture.nowMs).lastFailure);
            }
            fixture.advance();
            TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
            fixture.advance();
            fixture.runtime.setTestBleConnected(true);
            fixture.advance();
            fixture.advance(obd::POST_CONNECT_SETTLE_MS);
            TEST_ASSERT_EQUAL(ObdTransportOp::DISCOVER, fixture.runtime.readyTransportResult_.op);
            fixture.runtime.readyTransportResult_.success = false;
            fixture.runtime.readyTransportResult_.profileMismatch = true;
            fixture.advance();
        }
        fixture.advance();
        const auto status = fixture.runtime.snapshot(fixture.nowMs);
        TEST_ASSERT_EQUAL(ObdConnectionState::IDLE, status.state);
        TEST_ASSERT_EQUAL_UINT32(obd::MAX_DIRECT_CONNECT_FAILURES + (withTimeout ? 1 : 0), status.connectFailures);
        TEST_ASSERT_EQUAL_UINT32(0, status.securityRepairs);
        TEST_ASSERT_EQUAL_STRING(kSavedAddress, fixture.runtime.getSavedAddress());
    }
}

void test_single_write_mode_applies_to_init_poll_and_empty_retry() {
    for (auto mode : {obd::WriteModes::WithResponse, obd::WriteModes::WithoutResponse}) {
        Fixture fixture;
        startFdPlusDiscovery(fixture);
        fixture.runtime.readyTransportResult_.writeModes = mode;
        fixture.advance();
        fixture.advance();
        fixture.finishInit();
        const bool response = mode == obd::WriteModes::WithResponse;
        TEST_ASSERT_EQUAL(response, fixture.runtime.getLastWriteWithResponseForTest());
        const auto issuedMs = fixture.startSpeedCommand();
        TEST_ASSERT_EQUAL(response, fixture.runtime.getLastWriteWithResponseForTest());
        fixture.update(issuedMs + obd::POLL_TIMEOUT_MS);
        TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, fixture.runtime.snapshot(fixture.nowMs).commandInFlight);
        TEST_ASSERT_EQUAL(response, fixture.runtime.getLastWriteWithResponseForTest());
    }
}

void test_saved_boot_does_not_start_after_radio_deadline() {
    Fixture fixture;
    fixture.begin();
    fixture.update(10);
    fixture.advance(5000);
    TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.getConnectCallCountForTest());
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, fixture.runtime.getState());
    TEST_ASSERT_EQUAL(ObdFailureReason::CONNECT_START, fixture.runtime.snapshot(fixture.nowMs).lastFailure);
}

void test_saved_boot_accepts_late_link_without_another_attempt() {
    Fixture fixture;
    fixture.begin();
    const uint32_t start = UINT32_MAX - 3000;
    fixture.update(start);
    fixture.runtime.deferNextTransportResultForTest();
    fixture.advance();
    TEST_ASSERT_EQUAL_UINT32(11999, fixture.runtime.pendingTransportTimeoutMs_);
    fixture.runtime.completePendingTransportForTest(true, false);
    fixture.advance();
    fixture.update(start + 5000);
    TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
    fixture.runtime.setTestBleConnected(true);
    fixture.update(start + 11999);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCOVERING, fixture.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getConnectCallCountForTest());
    TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.snapshot(fixture.nowMs).connectFailures);
}

void test_saved_boot_timeout_is_bounded_and_does_not_extend_retry() {
    Fixture fixture;
    fixture.begin();
    fixture.update(10);
    fixture.advance();
    fixture.advance();
    fixture.update(10 + 11999);
    TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
    fixture.update(10 + 12000);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, fixture.runtime.getState());
    TEST_ASSERT_EQUAL(ObdFailureReason::CONNECT_TIMEOUT, fixture.runtime.snapshot(fixture.nowMs).lastFailure);
    fixture.context.obdRetryAllowed = false;
    fixture.advance(30000);
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getConnectCallCountForTest());
    fixture.context.obdRetryAllowed = true;
    fixture.advance();
    const uint32_t retry = fixture.nowMs;
    fixture.advance();
    fixture.advance();
    TEST_ASSERT_EQUAL_UINT32(2, fixture.runtime.getConnectCallCountForTest());
    fixture.update(retry + 5000);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, fixture.runtime.getState());
}

void test_manual_pair_and_reenable_keep_normal_connect_deadline() {
    for (bool manual : {true, false}) {
        Fixture fixture;
        fixture.begin();
        if (manual) {
            TEST_ASSERT_TRUE(fixture.runtime.requestManualPairScan(fixture.nowMs));
            fixture.advance();
            fixture.foundDuringScan(obd::DEVICE_NAME_CX, "A4:C1:38:00:33:44", -55);
        } else {
            fixture.runtime.setEnabled(false);
            fixture.runtime.setEnabled(true);
        }
        fixture.advance();
        const uint32_t start = fixture.nowMs;
        fixture.advance();
        fixture.advance();
        TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getConnectCallCountForTest());
        fixture.update(start + 5000);
        TEST_ASSERT_EQUAL(ObdFailureReason::CONNECT_TIMEOUT, fixture.runtime.snapshot(fixture.nowMs).lastFailure);
        TEST_ASSERT_EQUAL(manual ? ObdConnectionState::IDLE : ObdConnectionState::DISCONNECTED, fixture.runtime.getState());
    }
}

void test_proxy_takes_ownership_during_saved_boot_connection() {
    Fixture fixture;
    fixture.begin();
    fixture.update(10);
    fixture.advance();
    fixture.advance();
    fixture.update(10 + 5500);
    TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
    fixture.context.proxyClientConnected = true;
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::IDLE, fixture.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getDisconnectCallCountForTest());
    TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.snapshot(fixture.nowMs).connectFailures);
}

void test_connection_timeout_disconnects_and_enters_retry_state() {
    Fixture fixture;
    fixture.begin();
    fixture.update(fixture.nowMs);
    fixture.runtime.deferNextTransportResultForTest();
    fixture.advance();
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getConnectCallCountForTest());

    fixture.update(10 + obd::CONNECT_TIMEOUT_MS);
    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, status.state);
    TEST_ASSERT_EQUAL(ObdFailureReason::CONNECT_TIMEOUT, status.lastFailure);
    TEST_ASSERT_EQUAL_UINT32(1, status.connectFailures);
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getDisconnectCallCountForTest());
}

void test_discovery_transport_timeout_is_classified_as_discovery_failure() {
    Fixture fixture;
    fixture.begin();
    fixture.update(fixture.nowMs);
    fixture.advance();
    fixture.runtime.setTestBleConnected(true);
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCOVERING, fixture.runtime.getState());

    fixture.runtime.deferNextTransportResultForTest();
    fixture.advance(obd::POST_CONNECT_SETTLE_MS);
    fixture.runtime.completePendingTransportForTest(false, true);
    fixture.advance();

    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, status.state);
    TEST_ASSERT_EQUAL(ObdFailureReason::DISCOVERY, status.lastFailure);
    TEST_ASSERT_EQUAL_UINT32(1, status.connectFailures);
}

void test_speed_command_transport_timeout_is_not_misreported_as_parse_failure() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand(true);
    fixture.runtime.completePendingTransportForTest(false, true);
    fixture.advance();

    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdConnectionState::POLLING, status.state);
    TEST_ASSERT_EQUAL(ObdFailureReason::COMMAND_TIMEOUT, status.lastFailure);
    TEST_ASSERT_EQUAL_UINT32(1, status.pollErrors);
    TEST_ASSERT_FALSE(status.speedValid);
}

void test_empty_response_retries_alternate_write_mode_then_times_out() {
    Fixture fixture;
    fixture.bootToPolling();
    const uint32_t firstIssuedMs = fixture.startSpeedCommand();
    const bool firstWriteMode = fixture.runtime.getLastWriteWithResponseForTest();

    fixture.update(firstIssuedMs + obd::POLL_TIMEOUT_MS);
    TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, fixture.runtime.snapshot(fixture.nowMs).commandInFlight);
    TEST_ASSERT_NOT_EQUAL(firstWriteMode, fixture.runtime.getLastWriteWithResponseForTest());
    const uint32_t retryIssuedMs = fixture.nowMs;
    fixture.advance();
    fixture.update(retryIssuedMs + obd::POLL_TIMEOUT_MS);

    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdFailureReason::COMMAND_TIMEOUT, status.lastFailure);
    TEST_ASSERT_EQUAL_UINT32(1, status.pollErrors);
    TEST_ASSERT_EQUAL(ObdCommandKind::NONE, status.commandInFlight);
}

void test_write_completion_at_exact_rollover_enters_bounded_response_timeout() {
    // A successful write timestamp may legitimately be zero at millis rollover;
    // command phase, not the timestamp value, owns response-timeout admission.
    const auto verifyBoundedTimeout = [](uint32_t issuedMs) {
        ObdRuntimeModule runtime;
        runtime.begin(nullptr, true, kSavedAddress, 0, -80);
        runtime.state_ = ObdConnectionState::POLLING;

        TEST_ASSERT_TRUE(runtime.startCommand(
            ObdCommandKind::SPEED, "010D\r", obd::POLL_TIMEOUT_MS, 0, issuedMs));
        TEST_ASSERT_TRUE(runtime.activeCommand_.writeResultPending);

        runtime.updatePolling(issuedMs);
        TEST_ASSERT_FALSE(runtime.activeCommand_.writeResultPending);
        TEST_ASSERT_EQUAL_UINT32(issuedMs, runtime.activeCommand_.sentMs);
        TEST_ASSERT_EQUAL(ObdCommandKind::SPEED,
                          runtime.snapshot(issuedMs).commandInFlight);

        runtime.updatePolling(issuedMs + obd::POLL_TIMEOUT_MS - 1u);
        TEST_ASSERT_EQUAL_UINT32(0, runtime.snapshot(issuedMs).pollErrors);
        runtime.updatePolling(issuedMs + obd::POLL_TIMEOUT_MS);

        const ObdRuntimeStatus status = runtime.snapshot(
            issuedMs + obd::POLL_TIMEOUT_MS);
        TEST_ASSERT_EQUAL(ObdFailureReason::COMMAND_TIMEOUT, status.lastFailure);
        TEST_ASSERT_EQUAL_UINT32(1, status.pollErrors);
        TEST_ASSERT_EQUAL(ObdCommandKind::NONE, status.commandInFlight);
    };

    verifyBoundedTimeout(0u);
    verifyBoundedTimeout(1u);
}

void test_partial_response_has_no_separate_parse_deadline_and_uses_response_timeout() {
    Fixture fixture;
    fixture.bootToPolling();
    const uint32_t issuedMs = fixture.startSpeedCommand();
    fixture.sendResponse("41 0D", 100);
    TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, fixture.runtime.snapshot(fixture.nowMs).commandInFlight);

    fixture.update(issuedMs + obd::POLL_TIMEOUT_MS);
    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdFailureReason::COMMAND_TIMEOUT, status.lastFailure);
    TEST_ASSERT_EQUAL_UINT32(1, status.pollErrors);
    TEST_ASSERT_EQUAL(ObdCommandKind::NONE, status.commandInFlight);
}

void test_disconnect_clears_speed_and_next_admitted_update_reconnects() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.sendResponse("41 0D 28\r>");
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.nowMs).speedValid);

    fixture.runtime.setTestBleConnected(false);
    fixture.runtime.onBleDisconnect(520);
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, fixture.runtime.getState());
    TEST_ASSERT_FALSE(fixture.runtime.snapshot(fixture.nowMs).speedValid);

    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
    fixture.advance();
    TEST_ASSERT_EQUAL_UINT32(2, fixture.runtime.getConnectCallCountForTest());
}

void test_saved_retry_waits_for_boot_and_detector_radio() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.runtime.setTestBleConnected(false);
    fixture.runtime.onBleDisconnect(520);
    fixture.advance();

    // Even a due retry must yield until the detector has the radio settled.
    auto expectBlocked = [&](bool& flag, bool blockedValue) {
        const bool original = flag;
        flag = blockedValue;
        fixture.advance();
        TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, fixture.runtime.getState());
        TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getConnectCallCountForTest());
        flag = original;
    };
    expectBlocked(fixture.context.bootReady, false);
    expectBlocked(fixture.context.v1Connected, false);
    expectBlocked(fixture.context.bleScanIdle, false);
    expectBlocked(fixture.context.v1ConnectInProgress, true);

    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
    fixture.advance();
    TEST_ASSERT_EQUAL_UINT32(2, fixture.runtime.getConnectCallCountForTest());
}

void test_old_session_response_queued_with_disconnect_cannot_seed_reconnect() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();

    fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>("41 0D 64\r>"), 10);
    fixture.runtime.onBleDisconnect(520);
    fixture.runtime.setTestBleConnected(false);
    fixture.advance();

    const ObdRuntimeStatus disconnected = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, disconnected.state);
    TEST_ASSERT_EQUAL_UINT32(0, disconnected.pollCount);
    TEST_ASSERT_FALSE(disconnected.speedValid);

    fixture.advance();
    fixture.advance();
    fixture.runtime.setTestBleConnected(true);
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCOVERING, fixture.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.snapshot(fixture.nowMs).pollCount);
}

void test_poll_due_at_millis_zero_waits_for_full_interval() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    const uint32_t completed = 0u - obd::POLL_INTERVAL_MS;
    mockMillis = completed - 1u;
    fixture.sendResponse("41 0D 00\r>", completed - fixture.nowMs);
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.nowMs).speedValid);
    TEST_ASSERT_EQUAL(ObdCommandKind::NONE, fixture.runtime.snapshot(fixture.nowMs).commandInFlight);
    fixture.update(UINT32_MAX);
    TEST_ASSERT_EQUAL(ObdCommandKind::NONE, fixture.runtime.snapshot(fixture.nowMs).commandInFlight);
    fixture.update(0);
    TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, fixture.runtime.snapshot(0).commandInFlight);
}

void test_obd_expiry_hands_off_to_valid_gps_only_and_reacquires_obd() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.sendResponse("41 0D 00\r>");
    GpsRuntimeModule gps;
    SpeedSourceSelector selector;
    selector.begin(&fixture.runtime, true, &gps, true);
    selector.update(fixture.nowMs);
    TEST_ASSERT_EQUAL(SpeedSource::OBD, selector.selectedSpeed().source);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, selector.selectedSpeed().speedMph);
    fixture.advance(obd::SPEED_MAX_AGE_MS + 1);
    selector.update(fixture.nowMs);
    TEST_ASSERT_EQUAL(SpeedSource::GPS, selector.selectedSpeed().source);
    TEST_ASSERT_EQUAL_UINT32(20, selector.selectedSpeed().ageMs);
    for (float bad : {-1.0f, -INFINITY, INFINITY, NAN, 251.0f}) {
        gps.mph = bad;
        selector.update(fixture.nowMs);
        TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
        TEST_ASSERT_FALSE(selector.snapshotAt(fixture.nowMs).gpsFresh);
    }
    gps.mph = 55.0f;
    fixture.advance();
    fixture.sendResponse("41 0D 50\r>");
    selector.update(fixture.nowMs);
    TEST_ASSERT_EQUAL(SpeedSource::OBD, selector.selectedSpeed().source);
}

void test_real_speed_sample_is_primary_then_expires_and_invalidates_selection() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.sendResponse("41 0D 50\r>");
    const uint32_t sampleMs = fixture.runtime.snapshot(fixture.nowMs).speedSampleTsMs;

    SpeedSourceSelector selector;
    selector.begin(&fixture.runtime, true, nullptr, false);
    selector.update(sampleMs);
    SpeedSelection selected = selector.selectedSpeed();
    TEST_ASSERT_TRUE(selected.valid);
    TEST_ASSERT_EQUAL(SpeedSource::OBD, selected.source);

    selector.update(sampleMs + obd::SPEED_MAX_AGE_MS);
    TEST_ASSERT_EQUAL(SpeedSource::OBD, selector.selectedSpeed().source);

    fixture.update(sampleMs + obd::SPEED_MAX_AGE_MS + 1);
    selector.update(fixture.nowMs);
    selected = selector.selectedSpeed();
    TEST_ASSERT_FALSE(selected.valid);
    TEST_ASSERT_EQUAL(SpeedSource::NONE, selected.source);
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.snapshot(fixture.nowMs).staleSpeedCount);
}

void test_disable_or_reset_retires_a_manual_pairing_gesture_waiting_for_phone() {
    for (bool reset : {false, true}) {
        Fixture fixture;
        fixture.begin(true, "");
        fixture.context.proxyClientConnected = true;
        TEST_ASSERT_TRUE(fixture.runtime.requestManualPairScan(fixture.nowMs));
        fixture.advance();
        TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.nowMs).manualScanPending);
        if (reset) {
            fixture.begin(true, "");
        } else {
            fixture.runtime.setEnabled(false);
            fixture.runtime.setEnabled(true);
        }
        fixture.context.proxyClientConnected = false;
        fixture.advance();
        TEST_ASSERT_FALSE(fixture.runtime.snapshot(fixture.nowMs).manualScanPending);
        TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.getStartScanCallCountForTest());
    }
}

void test_proxy_and_v1_contention_block_manual_scan_until_transport_is_available() {
    Fixture fixture;
    fixture.begin(true, "");
    TEST_ASSERT_TRUE(fixture.runtime.requestManualPairScan(fixture.nowMs));
    fixture.context.proxyAdvertising = true;
    fixture.context.v1ConnectInProgress = true;

    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::IDLE, fixture.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.getStartScanCallCountForTest());

    fixture.context.proxyAdvertising = false;
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::IDLE, fixture.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.getStartScanCallCountForTest());

    fixture.context.v1ConnectInProgress = false;
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::SCANNING, fixture.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getStartScanCallCountForTest());
}

void test_shutdown_disable_and_restart_clear_session_before_reconnect() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.sendResponse("41 0D 32\r>");
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.nowMs).speedValid);

    TEST_ASSERT_TRUE(fixture.runtime.disconnectForShutdown(100));
    fixture.runtime.setEnabled(false);
    ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdConnectionState::IDLE, status.state);
    TEST_ASSERT_FALSE(status.enabled);
    TEST_ASSERT_FALSE(status.speedValid);

    fixture.runtime.setEnabled(true);
    TEST_ASSERT_EQUAL(ObdConnectionState::WAIT_BOOT, fixture.runtime.getState());
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
}

void test_malformed_complete_response_is_rejected_without_speed_update() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.sendResponse("41 0C GG\r>");

    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdFailureReason::COMMAND_RESPONSE, status.lastFailure);
    TEST_ASSERT_EQUAL_UINT32(1, status.pollErrors);
    TEST_ASSERT_EQUAL_UINT32(0, status.pollCount);
    TEST_ASSERT_FALSE(status.speedValid);
}

void test_coalesced_speed_frames_cannot_supply_a_false_stop() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.sendResponse("410D00");
    fixture.sendResponse("410D67\r>");

    SpeedSourceSelector selector;
    selector.begin(&fixture.runtime, true, nullptr, false);
    selector.update(fixture.nowMs);
    TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
    TEST_ASSERT_EQUAL(ObdFailureReason::COMMAND_RESPONSE, fixture.runtime.snapshot(fixture.nowMs).lastFailure);
    fixture.sendNextSpeedResponse("410D67\r>");
    selector.update(fixture.nowMs);
    TEST_ASSERT_TRUE(selector.selectedSpeed().valid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, kmhToMph(103.0f), fixture.runtime.snapshot(fixture.nowMs).speedMph);
}

void test_binary_separator_cannot_hide_a_conflicting_speed() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    const char reply[] = "410D00\0" "410D67\r>";
    fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>(reply), sizeof(reply) - 1);
    fixture.advance();
    TEST_ASSERT_FALSE(fixture.runtime.snapshot(fixture.nowMs).speedValid);
}

void test_mixed_case_searching_gets_the_same_bounded_wait_as_uppercase() {
    Fixture fixture;
    fixture.bootToPolling();
    const uint32_t issuedMs = fixture.startSpeedCommand();
    fixture.sendResponse("Searching...\r", 100);
    fixture.update(issuedMs + obd::POLL_TIMEOUT_MS);
    TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, fixture.runtime.snapshot(fixture.nowMs).commandInFlight);
    fixture.update(issuedMs + obd::SEARCH_EXTENDED_TIMEOUT_MS);
    TEST_ASSERT_EQUAL(ObdFailureReason::COMMAND_TIMEOUT, fixture.runtime.snapshot(fixture.nowMs).lastFailure);
}

void test_partial_response_completed_before_timeout_is_accepted() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.sendResponse("41 0D", 100);
    TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, fixture.runtime.snapshot(fixture.nowMs).commandInFlight);
    fixture.sendResponse(" 3C\r>", 100);

    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_TRUE(status.speedValid);
    TEST_ASSERT_EQUAL_UINT32(1, status.pollCount);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 37.2823f, status.speedMph);
}

void test_fd_plus_single_byte_search_burst_keeps_speed_and_original_sample_time() {
    Fixture fixture;
    fixture.bootToPolling();
    const auto issued = fixture.startSpeedCommand();
    for (uint8_t byte : std::string("SEARCHING...\r")) {
        mockMillis += 3;
        fixture.runtime.onBleData(&byte, 1);
    }
    fixture.update(issued + obd::POLL_TIMEOUT_MS);
    TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, fixture.runtime.snapshot(fixture.nowMs).commandInFlight);
    mockMillis = issued + 4800;
    fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>("410D30\r"), 7);
    mockMillis = issued + 4995;
    fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>("\r>"), 2);
    fixture.update(issued + 5000);
    const auto status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL_UINT32(0, status.bufferOverflows);
    TEST_ASSERT_EQUAL_UINT32(0, status.pollErrors);
    TEST_ASSERT_EQUAL_UINT32(issued + 4800, status.speedSampleTsMs);
    SpeedSourceSelector selector;
    selector.begin(&fixture.runtime, true, nullptr, false);
    selector.update(fixture.nowMs);
    TEST_ASSERT_EQUAL(SpeedSource::OBD, selector.selectedSpeed().source);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, kmhToMph(48), selector.selectedSpeed().speedMph);
}

void test_searching_response_extends_wait_and_accepts_delayed_elm_reply() {
    Fixture fixture;
    fixture.bootToPolling();
    const uint32_t issuedMs = fixture.startSpeedCommand();
    fixture.sendResponse("SEARCHING...\r", 100);

    fixture.update(issuedMs + obd::POLL_TIMEOUT_MS);
    TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, fixture.runtime.snapshot(fixture.nowMs).commandInFlight);
    mockMillis = issuedMs + 9000; // The reply arrives after searching, before its queue is drained.
    fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>("41 0D 32\r>"), 10);
    fixture.update(issuedMs + 9000);

    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_TRUE(status.speedValid);
    TEST_ASSERT_EQUAL_UINT32(1, status.pollCount);
    TEST_ASSERT_EQUAL_UINT32(0, status.pollErrors);
}

void test_first_prompt_ends_poll_response_even_with_more_queued_data() {
    for (bool separateNotifications : {false, true}) {
        Fixture fixture;
        fixture.bootToPolling();
        fixture.startSpeedCommand();
        const char* first = "NO DATA\r>";
        const char* extra = "\r41 0D 00\r>";
        if (separateNotifications) {
            fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>(first), strlen(first));
            fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>(extra), strlen(extra));
        } else {
            const std::string combined = std::string(first) + extra;
            fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>(combined.data()), combined.size());
        }
        fixture.advance();
        const auto status = fixture.runtime.snapshot(fixture.nowMs);
        TEST_ASSERT_FALSE(status.speedValid);
        TEST_ASSERT_EQUAL_UINT32(0, status.pollCount);
    }
}

void test_first_complete_speed_survives_unrelated_trailing_reply() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.sendResponse("41 0D 50\r>\r41 0D 00\r>");
    const auto status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_TRUE(status.speedValid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, kmhToMph(80.0f), status.speedMph);
}

void test_delayed_prompt_does_not_rejuvenate_complete_speed_payload() {
    for (const uint32_t elapsed : {10U, obd::SPEED_MAX_AGE_MS, obd::SPEED_MAX_AGE_MS + 1U}) {
        Fixture fixture;
        fixture.bootToPolling();
        fixture.startSpeedCommand();
        const uint32_t dataMs = fixture.nowMs;
        fixture.sendResponse("SEARCHING...\r41 0D 00\r");
        fixture.update(dataMs + elapsed - 1);
        mockMillis = dataMs + elapsed;
        fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>(">"), 1);
        fixture.update(mockMillis);
        const auto status = fixture.runtime.snapshot(fixture.nowMs);
        TEST_ASSERT_EQUAL(elapsed <= obd::SPEED_MAX_AGE_MS, status.speedValid);
        if (status.speedValid) TEST_ASSERT_EQUAL_UINT32(dataMs, status.speedSampleTsMs);
    }
}

void test_speed_response_keeps_callback_time_when_the_queue_drains_later() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    const uint32_t receivedMs = fixture.nowMs;
    fixture.sendResponse("41 0D 00\r>", 250);
    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_TRUE(status.speedValid);
    TEST_ASSERT_EQUAL_UINT32(receivedMs, status.speedSampleTsMs);
    TEST_ASSERT_EQUAL_UINT32(250, status.speedAgeMs);
}

void test_speed_reply_after_loop_timestamp_waits_without_becoming_a_poll_error() {
    for (uint32_t loopStartMs : {uint32_t{10000}, UINT32_MAX}) {
        Fixture fixture;
        fixture.bootToPolling();
        fixture.startSpeedCommand();
        // The drive loop captures its clock before other work. A BLE callback
        // can then enqueue a reply before OBD drains the queue in that loop.
        const uint32_t receivedMs = loopStartMs + 1;
        mockMillis = receivedMs;
        fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>("41 0D 32\r>"), 10);
        fixture.runtime.update(loopStartMs, fixture.context);
        ObdRuntimeStatus status = fixture.runtime.snapshot(loopStartMs);
        TEST_ASSERT_EQUAL_UINT32(0, status.pollErrors);
        TEST_ASSERT_EQUAL(ObdCommandKind::SPEED, status.commandInFlight);

        fixture.update(receivedMs);
        status = fixture.runtime.snapshot(receivedMs);
        TEST_ASSERT_TRUE(status.speedValid);
        TEST_ASSERT_EQUAL_UINT32(1, status.pollCount);
        TEST_ASSERT_EQUAL_UINT32(0, status.pollErrors);
        TEST_ASSERT_EQUAL_UINT32(receivedMs, status.speedSampleTsMs);
        TEST_ASSERT_EQUAL_UINT32(0, status.speedAgeMs);
        SpeedSourceSelector selector;
        selector.begin(&fixture.runtime, true, nullptr, false);
        selector.update(receivedMs);
        TEST_ASSERT_TRUE(selector.selectedSpeed().valid);
        TEST_ASSERT_EQUAL_UINT32(receivedMs, selector.selectedSpeed().timestampMs);
        TEST_ASSERT_EQUAL_UINT32(0, selector.selectedSpeed().ageMs);

        fixture.update(receivedMs + obd::SPEED_MAX_AGE_MS + 1);
        selector.update(fixture.nowMs);
        TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
    }
}

void test_stale_queued_speed_cannot_authorize_speed_selection() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.sendResponse("41 0D 00\r>", obd::SPEED_MAX_AGE_MS + 3000);
    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_FALSE(status.speedValid);
    TEST_ASSERT_EQUAL_UINT32(0, status.pollCount);
    SpeedSourceSelector selector;
    selector.begin(&fixture.runtime, true, nullptr, false);
    selector.update(fixture.nowMs);
    TEST_ASSERT_FALSE(selector.selectedSpeed().valid);
}

void test_speed_response_freshness_uses_callback_time_across_uptime_wrap() {
    for (uint32_t receivedMs : {UINT32_MAX - 100, uint32_t{0}}) {
        Fixture fixture;
        fixture.bootToPolling();
        fixture.startSpeedCommand();
        mockMillis = receivedMs;
        fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>("41 0D 00\r>"), 10);
        fixture.update(receivedMs + 250);
        const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
        TEST_ASSERT_TRUE(status.speedValid);
        TEST_ASSERT_EQUAL_UINT32(receivedMs, status.speedSampleTsMs);
        TEST_ASSERT_EQUAL_UINT32(250, status.speedAgeMs);
        fixture.update(receivedMs + obd::SPEED_MAX_AGE_MS + 1);
        TEST_ASSERT_FALSE(fixture.runtime.snapshot(fixture.nowMs).speedValid);
    }
}

static void overflowCallbackQueue(Fixture& fixture) {
    const uint8_t padding = '\r';
    const size_t count = fixture.runtime.bleEventQueueCount_;
    for (size_t i = count; i <= ObdRuntimeModule::BLE_EVENT_QUEUE_DEPTH; ++i) {
        fixture.runtime.onBleData(&padding, 1);
    }
}

// The last byte arrives after a complete prompt, before the main loop can
// drain a full callback queue. A missing earlier ECU reply invalidates the
// current command, and pressure must never erase an observed disconnect.
void test_callback_queue_overrun_cannot_publish_a_partial_speed_reply() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    for (const char* part : {"41 0D 50\r", "41", " ", "0D", " ", "00", "\r", ">", "\r\n"}) {
        fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>(part), strlen(part));
    }
    overflowCallbackQueue(fixture);
    fixture.advance();
    const auto failed = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_FALSE(failed.speedValid);
    TEST_ASSERT_EQUAL(ObdFailureReason::BUFFER_OVERFLOW, failed.lastFailure);
    TEST_ASSERT_EQUAL_UINT32(1, failed.bufferOverflows);
    fixture.sendNextSpeedResponse("41 0D 50\r>");
    const auto recovered = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_TRUE(recovered.speedValid);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, kmhToMph(80), recovered.speedMph);
}

void test_callback_queue_overrun_preserves_pending_disconnect() {
    Fixture fixture;
    fixture.bootToPolling();
    fixture.startSpeedCommand();
    fixture.runtime.onBleDisconnect(19);
    for (const char* part : {"41", " ", "0D", " ", "00", "\r", ">", "\r\n"}) {
        fixture.runtime.onBleData(reinterpret_cast<const uint8_t*>(part), strlen(part));
    }
    overflowCallbackQueue(fixture);
    fixture.advance();
    const auto state = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, state.state);
    TEST_ASSERT_FALSE(state.speedValid);
}

void test_current_overflow_is_classified_before_response_state_is_cleared() {
    Fixture fixture;
    fixture.bootToPolling();
    const std::string response = std::string(300, ' ') + "41 0D 32\r>";
    fixture.sendNextSpeedResponse(response.c_str());

    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdFailureReason::BUFFER_OVERFLOW, status.lastFailure);
    TEST_ASSERT_EQUAL_UINT32(1, status.bufferOverflows);
    TEST_ASSERT_EQUAL_UINT32(1, status.pollErrors);
    TEST_ASSERT_EQUAL_UINT32(0, status.pollCount);
    TEST_ASSERT_FALSE(status.speedValid);
    TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.getDisconnectCallCountForTest());
}

void test_historical_overflows_do_not_change_later_no_data_recovery() {
    // Both cases exercise discovery, initialization, response processing and
    // backoff through the owner. Historical counters must stay diagnostic.
    for (const bool priorOverflows : {false, true}) {
        Fixture fixture;
        fixture.bootToPolling();
        if (priorOverflows) {
            const std::string response = std::string(300, ' ') + "41 0D 32\r>";
            fixture.sendNextSpeedResponse(response.c_str());
            fixture.sendNextSpeedResponse(response.c_str());
            fixture.sendNextSpeedResponse("41 0D 32\r>");
            TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.nowMs).speedValid);
        }

        for (unsigned error = 0; error < 10; ++error) {
            fixture.sendNextSpeedResponse("NO DATA\r>");
        }
        fixture.advance(); // apply any requested disconnect through the owner
        const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
        TEST_ASSERT_EQUAL(ObdConnectionState::ERROR_BACKOFF, status.state);
        TEST_ASSERT_EQUAL(ObdFailureReason::COMMAND_RESPONSE, status.lastFailure);
        TEST_ASSERT_EQUAL_UINT32(priorOverflows ? 2 : 0, status.bufferOverflows);
        TEST_ASSERT_EQUAL_UINT32(priorOverflows ? 12 : 10, status.pollErrors);
        TEST_ASSERT_EQUAL_UINT32(0, fixture.runtime.getDisconnectCallCountForTest());
    }
}

void test_repeated_current_overflows_still_disconnect_the_transport() {
    Fixture fixture;
    fixture.bootToPolling();
    const std::string response = std::string(300, ' ') + "41 0D 32\r>";
    for (unsigned error = 0; error < obd::ERRORS_BEFORE_DISCONNECT; ++error) {
        fixture.sendNextSpeedResponse(response.c_str());
    }
    fixture.advance();

    const ObdRuntimeStatus status = fixture.runtime.snapshot(fixture.nowMs);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, status.state);
    TEST_ASSERT_EQUAL(ObdFailureReason::BUFFER_OVERFLOW, status.lastFailure);
    TEST_ASSERT_EQUAL_UINT32(obd::ERRORS_BEFORE_DISCONNECT, status.bufferOverflows);
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getDisconnectCallCountForTest());
}

void test_transport_binding_is_idempotent_but_rejects_rebinding() {
    int firstClient = 0;
    int firstRuntime = 0;
    int secondClient = 0;
    int secondRuntime = 0;

    TEST_ASSERT_TRUE(obdTransportBindingAccepted(false, nullptr, nullptr, &firstClient, &firstRuntime));
    TEST_ASSERT_TRUE(
        obdTransportBindingAccepted(true, &firstClient, &firstRuntime, &firstClient, &firstRuntime));
    TEST_ASSERT_FALSE(
        obdTransportBindingAccepted(true, &firstClient, &firstRuntime, &secondClient, &firstRuntime));
    TEST_ASSERT_FALSE(
        obdTransportBindingAccepted(true, &firstClient, &firstRuntime, &firstClient, &secondRuntime));
}

static void checkManualPairQualification(bool savedAdapter, bool discoveryDisconnect) {
    Fixture fixture;
    fixture.begin(true, savedAdapter ? kSavedAddress : "");
    const char* candidate = "A4:C1:38:00:33:44";
    TEST_ASSERT_TRUE(fixture.runtime.requestManualPairScan(fixture.nowMs));
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::SCANNING, fixture.runtime.getState());
    fixture.foundDuringScan("OBDLink CX", candidate, -55, 0);
    fixture.advance();
    TEST_ASSERT_EQUAL_STRING(candidate, fixture.runtime.connectAddress_);
    fixture.advance();
    fixture.runtime.setTestBleConnected(true);
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCOVERING, fixture.runtime.getState());
    if (discoveryDisconnect) {
        fixture.runtime.setTestBleConnected(false);
        fixture.runtime.onBleDisconnect(534);
        fixture.advance();
        TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, fixture.runtime.getState());
        TEST_ASSERT_TRUE(fixture.runtime.manualCandidateValid_);
        TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.snapshot(fixture.nowMs).securityRepairs);
        fixture.advance();
        TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
        TEST_ASSERT_EQUAL_STRING(candidate, fixture.runtime.connectAddress_);
        TEST_ASSERT_TRUE(fixture.runtime.connectTargetFromManualCandidate_);
        TEST_ASSERT_EQUAL_STRING(savedAdapter ? kSavedAddress : "", fixture.runtime.getSavedAddress());
        fixture.advance();
        fixture.runtime.setTestBleConnected(true);
        fixture.advance();
    }
    TEST_ASSERT_EQUAL_STRING(candidate, fixture.runtime.connectAddress_);
    fixture.advance(obd::POST_CONNECT_SETTLE_MS);
    fixture.advance();
    fixture.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::AT_INIT, fixture.runtime.getState());
    fixture.finishInit();
    TEST_ASSERT_EQUAL_STRING(candidate, fixture.runtime.getSavedAddress());
    TEST_ASSERT_FALSE(fixture.runtime.manualScanPending_);
}

void test_manual_replacement_retry_qualifies_candidate_not_saved_adapter() {
    checkManualPairQualification(true, true);
}

void test_first_manual_pair_retry_qualifies_candidate() {
    checkManualPairQualification(false, true);
}

void test_manual_replacement_without_failure_qualifies_candidate() {
    checkManualPairQualification(true, false);
}

void test_cancelled_pair_candidate_cannot_reconnect_or_qualify_after_late_completion() {
    for (bool savedAdapter : {false, true}) {
        Fixture fixture;
        fixture.begin(true, savedAdapter ? kSavedAddress : "");
        TEST_ASSERT_TRUE(fixture.runtime.requestManualPairScan(fixture.nowMs));
        fixture.advance();
        fixture.foundDuringScan("OBDLink CX", "A4:C1:38:00:33:44", -55, 0);
        fixture.advance();
        fixture.advance();
        TEST_ASSERT_EQUAL(ObdConnectionState::CONNECTING, fixture.runtime.getState());
        fixture.runtime.cancelPendingConnect();
        fixture.context.obdRetryAllowed = false;
        fixture.runtime.setTestBleConnected(true); // A cancelled transport finishes late.
        fixture.advance();
        TEST_ASSERT_FALSE(fixture.runtime.snapshot(fixture.nowMs).connected);
        TEST_ASSERT_FALSE(fixture.runtime.manualCandidateValid_);
        TEST_ASSERT_EQUAL_STRING(savedAdapter ? kSavedAddress : "", fixture.runtime.getSavedAddress());
        fixture.advance(150000);
        TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getConnectCallCountForTest());
        fixture.context.obdRetryAllowed = true;
        fixture.advance();
        TEST_ASSERT_EQUAL(savedAdapter ? ObdConnectionState::CONNECTING : ObdConnectionState::IDLE,
                          fixture.runtime.getState());
        if (savedAdapter) TEST_ASSERT_EQUAL_STRING(kSavedAddress, fixture.runtime.connectAddress_);
    }
}

// Couple the two production owners. Only the peripheral responses and transport
// connection completion are scripted; coordinator cancellation calls the real
// runtime and retry admission follows the actual drive-loop order.
struct CycleFixture : ConnectionCycleLifecycle {
    ObdRuntimeModule runtime;
    ConnectionCycleCoordinatorModule coordinator;
    uint32_t now = 10;
    uint32_t cancellationCount = 0;
    bool adapterPresent = true;
    bool validSpeed = false;
    bool v1Connected = true;

    CycleFixture() {
        runtime.begin(nullptr, true, kSavedAddress, 0, -80);
        coordinator.begin(*this);
    }

    void stopObdScan() override { runtime.stopActiveScan(); }
    void cancelObdConnect() override {
        ++cancellationCount;
        runtime.cancelPendingConnect();
    }
    void stopProxyAdvertising() override {}
    void disconnectProxyPhones() override {}
    bool isObdScanStopped() const override { return runtime.isScanStopped(); }
    bool isObdConnectIdle() const override { return runtime.isConnectIdle(); }
    bool isProxyFullyStopped() const override { return true; }

    void step() {
        mockMillis = ++now;
        if (adapterPresent && runtime.getState() == ObdConnectionState::CONNECTING &&
            runtime.getConnectCallCountForTest() > runtime.snapshot(now).connectSuccesses) {
            runtime.setTestBleConnected(true);
        }
        if (runtime.activeCommand_.active && !runtime.activeCommand_.writeResultPending &&
            !runtime.bleDataReady_ && !runtime.bleEventQueueCount_) {
            const char* reply = runtime.activeCommand_.kind == ObdCommandKind::SPEED
                ? (validSpeed ? "41 0D 32\r>" : "NO DATA\r>")
                : (strncmp(runtime.getLastCommandForTest(), "ATZ", 3) == 0 ? "ELM327 v1.5\r>" : "OK\r>");
            runtime.onBleData(reinterpret_cast<const uint8_t*>(reply), strlen(reply));
        }
        const auto status = runtime.snapshot(now);
        CycleContext cycle{};
        cycle.nowMs = now;
        cycle.bootReady = true;
        cycle.v1GattConnected = v1Connected;
        cycle.v1LastEventMs = 10;
        cycle.obdEnabled = status.enabled;
        cycle.obdSavedAddressValid = status.savedAddressValid;
        cycle.obdConnected = status.connected;
        cycle.obdState = status.state;
        cycle.obdHasValidSpeedSample = status.speedValid;
        cycle.obdPollingLinkEstablished = status.pollingLinkEstablished;
        coordinator.update(cycle);

        const auto before = runtime.getState();
        const bool retry = coordinator.obdRetryAllowed(now);
        ObdBleContext ctx{};
        ctx.bootReady = true;
        ctx.v1Connected = v1Connected;
        ctx.bleScanIdle = true;
        ctx.obdScanAllowed = coordinator.obdScanAllowed();
        ctx.obdConnectAllowed = coordinator.obdConnectAllowed();
        ctx.obdRetryAllowed = retry;
        runtime.update(now, ctx);
        if (retry && (before == ObdConnectionState::DISCONNECTED || before == ObdConnectionState::ECU_IDLE) &&
            runtime.getState() == ObdConnectionState::CONNECTING) {
            coordinator.recordObdRetryAttempt(now);
        }
    }

    void runTo(uint32_t end) {
        while (now < end) step();
    }
};

void test_saved_adapter_can_return_after_three_connection_timeouts() {
    CycleFixture fixture;
    fixture.adapterPresent = false;
    fixture.runTo(270000);
    const auto absent = fixture.runtime.snapshot(fixture.now);
    TEST_ASSERT_EQUAL_UINT32(3, absent.connectFailures);
    TEST_ASSERT_EQUAL(ObdFailureReason::CONNECT_TIMEOUT, absent.lastFailure);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, absent.state);
    TEST_ASSERT_FALSE(absent.speedValid);

    fixture.adapterPresent = true;
    fixture.validSpeed = true;
    fixture.runTo(330000);
    TEST_ASSERT_EQUAL_UINT32(3, fixture.runtime.getConnectCallCountForTest());
    TEST_ASSERT_FALSE(fixture.runtime.snapshot(fixture.now).speedValid);
    fixture.runTo(380000);
    TEST_ASSERT_EQUAL_UINT32(4, fixture.runtime.getConnectCallCountForTest());
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.now).speedValid);
    TEST_ASSERT_EQUAL_STRING(kSavedAddress, fixture.runtime.getSavedAddress());
}

void test_initial_no_data_recovers_without_cancelling_established_obd() {
    CycleFixture fixture;
    fixture.runTo(20000);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(5, fixture.runtime.snapshot(fixture.now).pollErrors);
    TEST_ASSERT_EQUAL_UINT32(0, fixture.cancellationCount);
    fixture.validSpeed = true;
    fixture.runTo(40000);
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.now).speedValid);
    TEST_ASSERT_EQUAL_UINT32(1, fixture.runtime.getConnectCallCountForTest());
}

void test_initial_no_data_recovers_after_ecu_idle_under_cycle_retry_policy() {
    CycleFixture fixture;
    fixture.runTo(90000);
    TEST_ASSERT_EQUAL_UINT32(0, fixture.cancellationCount);
    fixture.validSpeed = true;
    fixture.runTo(150000);
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.now).speedValid);
    TEST_ASSERT_GREATER_THAN_UINT32(1, fixture.runtime.getConnectCallCountForTest());
}

void test_obd_link_loss_during_backoff_immediately_retires_speed_and_allows_retry() {
    CycleFixture fixture;
    fixture.validSpeed = true;
    fixture.runTo(10000);
    fixture.validSpeed = false;
    while (fixture.now < 20000 && fixture.runtime.getState() != ObdConnectionState::ERROR_BACKOFF) {
        fixture.step();
    }
    TEST_ASSERT_EQUAL(ObdConnectionState::ERROR_BACKOFF, fixture.runtime.getState());
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.now).speedValid);
    fixture.runtime.setTestBleConnected(false);
    fixture.runtime.onBleDisconnect(520);
    fixture.step();
    const auto lost = fixture.runtime.snapshot(fixture.now);
    TEST_ASSERT_FALSE(lost.speedValid);
    TEST_ASSERT_FALSE(lost.connected);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, lost.state);
    fixture.validSpeed = true;
    fixture.runTo(150000);
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.now).speedValid);
    TEST_ASSERT_GREATER_THAN_UINT32(1, fixture.runtime.getConnectCallCountForTest());
}

void test_v1_drop_disconnects_obd_in_error_backoff_but_allows_later_recovery() {
    CycleFixture fixture;
    fixture.validSpeed = true;
    fixture.runTo(10000);
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.now).speedValid);
    fixture.validSpeed = false;
    while (fixture.now < 20000 && fixture.runtime.getState() != ObdConnectionState::ERROR_BACKOFF) {
        fixture.step();
    }
    TEST_ASSERT_EQUAL(ObdConnectionState::ERROR_BACKOFF, fixture.runtime.getState());
    const uint32_t connections = fixture.runtime.getConnectCallCountForTest();
    fixture.v1Connected = false;
    fixture.step();
    TEST_ASSERT_EQUAL_UINT32(1, fixture.cancellationCount);
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, fixture.runtime.getState());
    TEST_ASSERT_FALSE(fixture.runtime.snapshot(fixture.now).connected);
    TEST_ASSERT_FALSE(fixture.runtime.snapshot(fixture.now).speedValid);
    fixture.runTo(20000);
    TEST_ASSERT_EQUAL_UINT32(connections, fixture.runtime.getConnectCallCountForTest());
    fixture.v1Connected = true;
    fixture.validSpeed = true;
    fixture.runTo(150000);
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.now).speedValid);
    TEST_ASSERT_GREATER_THAN_UINT32(connections, fixture.runtime.getConnectCallCountForTest());
}

void test_v1_drop_does_not_retain_a_lost_or_disconnecting_obd_link() {
    for (bool disconnectPending : {false, true}) {
        CycleFixture fixture;
        fixture.validSpeed = true;
        fixture.runTo(10000);
        TEST_ASSERT_EQUAL(ObdConnectionState::POLLING, fixture.runtime.getState());
        if (disconnectPending) {
            fixture.runtime.transportDisconnectPending_ = true;
        } else {
            fixture.runtime.setTestBleConnected(false);
        }
        fixture.v1Connected = false;
        fixture.step();
        TEST_ASSERT_EQUAL_UINT32(1, fixture.cancellationCount);
    }
}

void test_cycle_valid_speed_and_later_no_data_recovery_controls() {
    CycleFixture fixture;
    fixture.validSpeed = true;
    fixture.runTo(10000);
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.now).speedValid);
    fixture.validSpeed = false;
    fixture.runTo(20000);
    TEST_ASSERT_EQUAL_UINT32(0, fixture.cancellationCount);
    fixture.validSpeed = true;
    fixture.runTo(40000);
    TEST_ASSERT_TRUE(fixture.runtime.snapshot(fixture.now).speedValid);
}


void test_saved_obd_returns_in_first_settled_window_after_both_links_drop() {
    for (int order : {0, 1, 2}) {
        CycleFixture f;
        f.validSpeed = true;
        f.runTo(10000);
        TEST_ASSERT_TRUE(f.runtime.snapshot(f.now).speedValid);
        if (order != 1) f.v1Connected = false;
        if (order == 0) f.runTo(10100);
        f.runtime.setTestBleConnected(false);
        f.runtime.onBleDisconnect(520);
        if (order == 1) f.runTo(10100);
        f.v1Connected = false;
        f.runTo(20000);
        TEST_ASSERT_EQUAL_UINT32(1, f.runtime.getConnectCallCountForTest());
        f.v1Connected = true;
        f.step();
        TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, f.coordinator.state());
        TEST_ASSERT_EQUAL_UINT32(1, f.runtime.getConnectCallCountForTest());
        f.runTo(24000);
        TEST_ASSERT_TRUE(f.runtime.snapshot(f.now).speedValid);
        TEST_ASSERT_EQUAL_UINT32(2, f.runtime.getConnectCallCountForTest());
        TEST_ASSERT_EQUAL_UINT32(0, f.runtime.getStartScanCallCountForTest());
    }
}

void test_disconnect_event_is_retired_only_before_new_dispatch() {
    Fixture f;
    f.bootToPolling();
    f.runtime.cancelPendingConnect();
    f.runtime.transportDisconnectPending_ = true;
    f.runtime.onBleDisconnect(534);
    f.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, f.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(1, f.runtime.getConnectCallCountForTest());
    f.runtime.transportDisconnectPending_ = false;
    f.advance();
    f.advance();
    TEST_ASSERT_EQUAL_UINT32(2, f.runtime.getConnectCallCountForTest());
    TEST_ASSERT_EQUAL_UINT32(0, f.runtime.snapshot(f.nowMs).connectFailures);
    f.runtime.onBleDisconnect(520);
    f.advance();
    TEST_ASSERT_EQUAL(ObdConnectionState::DISCONNECTED, f.runtime.getState());
    TEST_ASSERT_EQUAL_UINT32(1, f.runtime.snapshot(f.nowMs).connectFailures);
}

void test_link_lost_on_settling_boundary_still_gets_one_saved_attempt() {
    CycleFixture f;
    f.validSpeed = true;
    f.runTo(10000);
    f.v1Connected = false;
    f.runTo(20000);
    f.v1Connected = true;
    f.step();
    TEST_ASSERT_EQUAL(CycleState::V1_SETTLING, f.coordinator.state());
    // The coordinator snapshots POLLING before the runtime drains the loss.
    f.runtime.setTestBleConnected(false);
    f.runtime.onBleDisconnect(520);
    f.step();
    TEST_ASSERT_EQUAL(CycleState::OBD_SCAN, f.coordinator.state());
    TEST_ASSERT_FALSE(f.runtime.snapshot(f.now).speedValid);
    f.runTo(23000);
    TEST_ASSERT_EQUAL_UINT32(2, f.runtime.getConnectCallCountForTest());
    TEST_ASSERT_TRUE(f.runtime.snapshot(f.now).speedValid);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_saved_adapter_can_return_after_three_connection_timeouts);
    RUN_TEST(test_saved_obd_returns_in_first_settled_window_after_both_links_drop);
    RUN_TEST(test_disconnect_event_is_retired_only_before_new_dispatch);
    RUN_TEST(test_link_lost_on_settling_boundary_still_gets_one_saved_attempt);
    RUN_TEST(test_cancelled_pair_candidate_cannot_reconnect_or_qualify_after_late_completion);
    RUN_TEST(test_initial_no_data_recovers_without_cancelling_established_obd);
    RUN_TEST(test_initial_no_data_recovers_after_ecu_idle_under_cycle_retry_policy);
    RUN_TEST(test_obd_link_loss_during_backoff_immediately_retires_speed_and_allows_retry);
    RUN_TEST(test_v1_drop_disconnects_obd_in_error_backoff_but_allows_later_recovery);
    RUN_TEST(test_v1_drop_does_not_retain_a_lost_or_disconnecting_obd_link);
    RUN_TEST(test_cycle_valid_speed_and_later_no_data_recovery_controls);
    RUN_TEST(test_initial_connection_runs_discovery_init_and_acquires_speed);
    RUN_TEST(test_manual_replacement_retry_qualifies_candidate_not_saved_adapter);
    RUN_TEST(test_first_manual_pair_retry_qualifies_candidate);
    RUN_TEST(test_manual_replacement_without_failure_qualifies_candidate);
    RUN_TEST(test_due_speed_poll_waits_for_rssi_without_write_errors);
    RUN_TEST(test_manual_scan_times_out_to_idle_and_discards_candidate_session);
    RUN_TEST(test_previous_scan_or_controller_cannot_select_a_device);
    RUN_TEST(test_manual_scan_honors_persisted_minus_100_dbm_threshold);
    RUN_TEST(test_fd_plus_manual_pair_preserves_random_address_and_saved_reconnect_uses_warm_init);
    RUN_TEST(test_fd_plus_profile_mismatch_preserves_saved_cx_and_bond);
    RUN_TEST(test_saved_profile_rejection_has_a_bounded_retry_budget);
    RUN_TEST(test_single_write_mode_applies_to_init_poll_and_empty_retry);
    RUN_TEST(test_fd_plus_single_byte_search_burst_keeps_speed_and_original_sample_time);
    RUN_TEST(test_connection_timeout_disconnects_and_enters_retry_state);
    RUN_TEST(test_saved_boot_does_not_start_after_radio_deadline);
    RUN_TEST(test_saved_boot_accepts_late_link_without_another_attempt);
    RUN_TEST(test_saved_boot_timeout_is_bounded_and_does_not_extend_retry);
    RUN_TEST(test_manual_pair_and_reenable_keep_normal_connect_deadline);
    RUN_TEST(test_proxy_takes_ownership_during_saved_boot_connection);
    RUN_TEST(test_discovery_transport_timeout_is_classified_as_discovery_failure);
    RUN_TEST(test_speed_command_transport_timeout_is_not_misreported_as_parse_failure);
    RUN_TEST(test_empty_response_retries_alternate_write_mode_then_times_out);
    RUN_TEST(test_write_completion_at_exact_rollover_enters_bounded_response_timeout);
    RUN_TEST(test_partial_response_has_no_separate_parse_deadline_and_uses_response_timeout);
    RUN_TEST(test_disconnect_clears_speed_and_next_admitted_update_reconnects);
    RUN_TEST(test_saved_retry_waits_for_boot_and_detector_radio);
    RUN_TEST(test_old_session_response_queued_with_disconnect_cannot_seed_reconnect);
    RUN_TEST(test_poll_due_at_millis_zero_waits_for_full_interval);
    RUN_TEST(test_obd_expiry_hands_off_to_valid_gps_only_and_reacquires_obd);
    RUN_TEST(test_real_speed_sample_is_primary_then_expires_and_invalidates_selection);
    RUN_TEST(test_disable_or_reset_retires_a_manual_pairing_gesture_waiting_for_phone);
    RUN_TEST(test_proxy_and_v1_contention_block_manual_scan_until_transport_is_available);
    RUN_TEST(test_shutdown_disable_and_restart_clear_session_before_reconnect);
    RUN_TEST(test_malformed_complete_response_is_rejected_without_speed_update);
    RUN_TEST(test_coalesced_speed_frames_cannot_supply_a_false_stop);
    RUN_TEST(test_binary_separator_cannot_hide_a_conflicting_speed);
    RUN_TEST(test_mixed_case_searching_gets_the_same_bounded_wait_as_uppercase);
    RUN_TEST(test_partial_response_completed_before_timeout_is_accepted);
    RUN_TEST(test_searching_response_extends_wait_and_accepts_delayed_elm_reply);
    RUN_TEST(test_first_prompt_ends_poll_response_even_with_more_queued_data);
    RUN_TEST(test_first_complete_speed_survives_unrelated_trailing_reply);
    RUN_TEST(test_delayed_prompt_does_not_rejuvenate_complete_speed_payload);
    RUN_TEST(test_speed_response_keeps_callback_time_when_the_queue_drains_later);
    RUN_TEST(test_speed_reply_after_loop_timestamp_waits_without_becoming_a_poll_error);
    RUN_TEST(test_stale_queued_speed_cannot_authorize_speed_selection);
    RUN_TEST(test_speed_response_freshness_uses_callback_time_across_uptime_wrap);
    RUN_TEST(test_callback_queue_overrun_cannot_publish_a_partial_speed_reply);
    RUN_TEST(test_callback_queue_overrun_preserves_pending_disconnect);
    RUN_TEST(test_current_overflow_is_classified_before_response_state_is_cleared);
    RUN_TEST(test_historical_overflows_do_not_change_later_no_data_recovery);
    RUN_TEST(test_repeated_current_overflows_still_disconnect_the_transport);
    RUN_TEST(test_transport_binding_is_idempotent_but_rejects_rebinding);
    return UNITY_END();
}
