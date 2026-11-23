#include <unity.h>
#include "../mocks/Arduino.h"
#include "../mocks/settings.h"
#include "../mocks/storage_manager.h"
#include "../../src/ble_client.h"

#include "../mocks/discovery_radio_host.h"
#define V1_LINKED_TEST_OBD_BLE_CLIENT
#include "../../src/modules/obd/obd_ble_client.cpp"

extern "C" int ble_hs_pvcy_set_resolve_enabled(int) { return 0; }
void ObdRuntimeModule::onDeviceFound(const char*, const char*, int, uint8_t, uint32_t, uint32_t) {}
void ObdRuntimeModule::onBleDisconnect(int) {}

bool V1BLEClient::initBLE(StorageManager&, bool, const char*) {
    bleMutex_ = xSemaphoreCreateMutex();
    return true;
}

namespace {
struct ScanFixture {
    V1BLEClient v1;
    ObdBleClient obd;
    ObdRuntimeModule obdRuntime;
    ScanFixture() { mockTaskDelayHook = drainProxyHost; }
    ~ScanFixture() {
        v1.setBootReady(false);
        // Finish any active scan while its callback receiver still exists.
        if (v1Callbacks && NimBLEDevice::getScan()->isScanning()) {
            NimBLEDevice::getScan()->stop();
            v1Callbacks->onScanEnd(NimBLEScanResults{}, 0);
        }
        drainProxyHost();
        mockTaskDelayHook = nullptr;
    }
    void tick() {
        v1.process(settings);
        drainProxyHost();
        v1.process(settings);
    }
    SettingsManager settings;
    StorageManager storage;
    NimBLEScanCallbacks* v1Callbacks = nullptr;

    void assertV1Scan() {
        const MockScanSettings& scan = g_mock_nimble_state.scanAtStart;
        TEST_ASSERT_EQUAL(BLEState::SCANNING, v1.getBLEState());
        TEST_ASSERT_EQUAL_PTR(v1Callbacks, scan.callbacks);
        TEST_ASSERT_EQUAL_UINT16(160, scan.intervalMs);
        TEST_ASSERT_EQUAL_UINT16(120, scan.windowMs);
        TEST_ASSERT_FALSE(scan.filterDuplicates);
        TEST_ASSERT_TRUE(scan.active);
        TEST_ASSERT_EQUAL_UINT8(0, scan.maxResults);
    }

    void finishInitialScan() {
        TEST_ASSERT_TRUE(v1.begin(storage));
        v1.setBootReady(true);
        v1Callbacks = g_mock_nimble_state.scanAtStart.callbacks;
        TEST_ASSERT_NOT_NULL(v1Callbacks);
        assertV1Scan();
        NimBLEDevice::getScan()->stop();
        v1Callbacks->onScanEnd(NimBLEScanResults{}, 0);
        drainProxyHost();
        v1.process(settings);
        TEST_ASSERT_EQUAL(BLEState::DISCONNECTED, v1.getBLEState());
    }

    void runObdScan() {
        TEST_ASSERT_TRUE(obd.startScan(&obdRuntime, -80));
        drainProxyHost();
        TEST_ASSERT_EQUAL(ScanCommands::Result::Started, obd.scanOutcome());
        const MockScanSettings& scan = g_mock_nimble_state.scanAtStart;
        TEST_ASSERT_NOT_NULL(scan.callbacks);
        TEST_ASSERT_TRUE(scan.callbacks != v1Callbacks);
        TEST_ASSERT_EQUAL_UINT16(100, scan.intervalMs);
        TEST_ASSERT_EQUAL_UINT16(75, scan.windowMs);
        TEST_ASSERT_TRUE(scan.active);
        TEST_ASSERT_FALSE(scan.filterDuplicates);
        TEST_ASSERT_EQUAL_UINT8(0, scan.maxResults);
        mockMillis += RECONNECT_DELAY;
        v1.process(settings);
        v1.startScanning();
        TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.scanStartCalls);
        TEST_ASSERT_EQUAL_PTR(scan.callbacks, g_mock_nimble_state.scanSettings.callbacks);
        obd.stopScan();
        drainProxyHost();
        discoveryHost().pumpFromLoop();
        drainProxyHost();
    }
};
}

void test_v1_reapplies_its_scan_settings_on_timed_retry() {
    ScanFixture fixture;
    fixture.finishInitialScan();
    mockMillis += RECONNECT_DELAY;
    fixture.tick();
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.scanStartCalls);
    fixture.assertV1Scan();
}

void test_v1_reclaims_scanner_after_obd_on_timed_retry() {
    ScanFixture fixture;
    fixture.finishInitialScan();
    fixture.runObdScan();
    fixture.tick();
    TEST_ASSERT_EQUAL_UINT32(3, g_mock_nimble_state.scanStartCalls);
    fixture.assertV1Scan();
}

void test_v1_reclaims_scanner_after_obd_on_explicit_restart() {
    ScanFixture fixture;
    fixture.finishInitialScan();
    fixture.runObdScan();
    fixture.v1.startScanning();
    drainProxyHost();
    fixture.v1.process(fixture.settings);
    TEST_ASSERT_EQUAL_UINT32(3, g_mock_nimble_state.scanStartCalls);
    fixture.assertV1Scan();
}

void test_refused_scan_start_waits_for_next_retry() {
    ScanFixture fixture;
    fixture.finishInitialScan();
    g_mock_nimble_state.scanStartResult = false;
    mockMillis += RECONNECT_DELAY;
    fixture.tick();
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.scanStartCalls);
    TEST_ASSERT_EQUAL(BLEState::DISCONNECTED, fixture.v1.getBLEState());
    g_mock_nimble_state.scanStartResult = true;
    mockMillis += RECONNECT_DELAY - 1;
    fixture.tick();
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.scanStartCalls);
    ++mockMillis;
    fixture.tick();
    TEST_ASSERT_EQUAL_UINT32(3, g_mock_nimble_state.scanStartCalls);
    fixture.assertV1Scan();
}
