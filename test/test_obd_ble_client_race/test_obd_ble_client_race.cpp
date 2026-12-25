// Disconnect rejects new writes but must let in-flight handle users finish before cleanup.
#include <unity.h>

#include "../mocks/Arduino.h"
#include "../mocks/discovery_radio_host.h"
#include "../../src/client_scan_grant.cpp"
#ifndef V1_LINKED_TEST_OBD_BLE_CLIENT
#define V1_LINKED_TEST_OBD_BLE_CLIENT
#define V1_INLINE_TEST_OBD_BLE_CLIENT
#endif
#include "../../src/modules/obd/obd_ble_client.h"
#include "../../src/modules/obd/obd_runtime_module.h"
#include "../../src/modules/obd/obd_transport_control_dispatch.h"
#ifdef V1_INLINE_TEST_OBD_BLE_CLIENT
#include "../../src/modules/obd/obd_ble_client.cpp"
#endif

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

namespace { bool gBondRecoveryPending = false; }
bool bleBondRecoveryPending() { return gBondRecoveryPending; }

extern "C" int ble_hs_pvcy_set_resolve_enabled(int) {
    return 0;
}

void ObdRuntimeModule::onDeviceFound(const char*, const char*, int, uint8_t, uint32_t, uint32_t) {}
void ObdRuntimeModule::onBleDisconnect(int) {}

namespace {

struct Fixture {
    ObdBleClient client;
    NimBLERemoteDescriptor cccd{"2902"};
    NimBLERemoteCharacteristic tx;
    NimBLERemoteCharacteristic rx;
    NimBLERemoteService service;
    NimBLEClient* nimble = nullptr;
    obd::WriteModes modes = obd::WriteModes::Both;

    Fixture(const char* uuid = "FFF0", const char* notify = "FFF1", const char* write = "FFF2")
        : tx(notify), rx(write), service(uuid) {}

    bool begin(obd::Adapter expected = obd::Adapter::Unknown, bool hasCccd = true) {
        nimble = NimBLEDevice::createClient();
        nimble->reset();
        if (hasCccd) tx.addDescriptor(&cccd);
        service.addCharacteristic(&tx);
        service.addCharacteristic(&rx);
        nimble->setService(&service);
        client.init(nullptr);
        if (!client.connect("A4:C1:38:00:11:22", 0, 5000, false)) {
            return false;
        }
        return client.discoverServices(expected, modes) == ObdBleClient::Discovery::Ready;
    }
};

struct ControlRequest {
    uint32_t requestId = 0;
    uint32_t nowMs = 0;
    uint32_t dispatchEpoch = 0;
    bool deleteBond = false;
    char address[18] = {};
    uint8_t addrType = 0;
};

void completeControl(ObdTransportControlDispatch<ControlRequest>& dispatch, QueueHandle_t controlQueue,
                     QueueHandle_t requestQueue, Fixture& fixture, uint32_t& acknowledgements) {
    auto acknowledge = [&](const ControlRequest&, bool, bool, bool, bool) { acknowledgements++; };
    // Repeated transport passes cannot substitute for a BLE host turn.
    auto* host = nimble_port_get_dflt_eventq();
    host->q = xQueueCreate(1, sizeof(ble_npl_event*));
    ble_npl_event* placeholder = nullptr;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueSend(host->q, &placeholder, 0));
    fixture.nimble->emitDisconnect(534);
    TEST_ASSERT_TRUE(dispatch.service(controlQueue, requestQueue, fixture.client, acknowledge));
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(host->q, &placeholder, 0));
    TEST_ASSERT_TRUE(dispatch.service(controlQueue, requestQueue, fixture.client, acknowledge));
    TEST_ASSERT_TRUE(dispatch.service(controlQueue, requestQueue, fixture.client, acknowledge));
    TEST_ASSERT_EQUAL_UINT32(0, acknowledgements);

    ble_npl_event* returned = nullptr;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(host->q, &returned, 0));
    TEST_ASSERT_NOT_NULL(returned);
    returned->queued = false;
    returned->fn(returned);
    TEST_ASSERT_TRUE(dispatch.service(controlQueue, requestQueue, fixture.client, acknowledge));
    TEST_ASSERT_TRUE(dispatch.service(controlQueue, requestQueue, fixture.client, acknowledge));
    vQueueDelete(host->q);
    host->q = nullptr;
}

} // namespace

void setUp() {
    gBondRecoveryPending = false;
    mock_reset_nimble_state();
}
void tearDown() {}

void test_scan_accepts_only_supported_names_at_sufficient_rssi_and_keeps_address_type() {
    resetProxyHost();
    ObdRuntimeModule parent;
    ObdScanCallback scan;
    uint32_t attempt = 0;
    for (const char* name : {"OBDLink CX", "vLinker FD-IOS", "vLinker FD-iOS", "vLinker FD+"}) {
        ScanToken token{RadioOwner::Obd, currentHostEpoch(), ++attempt};
        TEST_ASSERT_TRUE(scan.bindOnHost(token, &parent, -80));
        const NimBLEAddress wrong("A4:C1:38:00:11:22", 0);
        NimBLEAdvertisedDevice weak(name, wrong, -81);
        NimBLEAdvertisedDevice android("vLinker FD-Android", wrong, -50);
        NimBLEAdvertisedDevice suffix(std::string(name) + '\0' + "extra", wrong, -50);
        scan.onResult(&weak);
        scan.onResult(&android);
        scan.onResult(&suffix);
        const char* address = "A4:C1:38:00:33:44";
        const uint8_t type = attempt == 1 ? 0 : 1;
        NimBLEAdvertisedDevice accepted(name, NimBLEAddress(address, type + 2), -80);
        scan.onResult(&accepted);
        drainProxyHost();
        TEST_ASSERT_EQUAL(ClientScanGrant::Ready::Yes,
                          obdClientGrant().prepare(token, RadioOwner::ObdDirect, address, type));
        obdClientGrant().abandon(token);
        obdClientGrant().pump();
        drainProxyHost();
    }
    auto* host = nimble_port_get_dflt_eventq();
    vQueueDelete(host->q);
    host->q = nullptr;
}

void test_fd_plus_manual_then_saved_discovery_uses_only_its_own_uart() {
    Fixture fixture("18F0", "2AF0", "2AF1");
    fixture.rx.setCanWrite(true);
    TEST_ASSERT_TRUE(fixture.begin(obd::Adapter::FdPlus));
    TEST_ASSERT_EQUAL(obd::WriteModes::Both, fixture.modes);
    NimBLERemoteService other("E781");
    fixture.nimble->addService(&other);
    TEST_ASSERT_EQUAL(ObdBleClient::Discovery::Ready,
                      fixture.client.discoverServices(obd::Adapter::Unknown, fixture.modes));
    TEST_ASSERT_EQUAL_UINT32(0, fixture.nimble->lookupCalls());
    static std::string received;
    received.clear();
    TEST_ASSERT_TRUE(fixture.client.subscribeNotify([](const uint8_t* data, size_t length) {
        received.append(reinterpret_cast<const char*>(data), length);
    }));
    TEST_ASSERT_TRUE(fixture.tx.subscribeNotifications());
    TEST_ASSERT_TRUE(fixture.tx.subscribeResponse());
    TEST_ASSERT_TRUE(fixture.client.writeCommand("010D\r", false));
    TEST_ASSERT_FALSE(fixture.rx.lastWriteResponse());
    TEST_ASSERT_EQUAL_UINT32(5, fixture.rx.lastWriteValue().size());
    TEST_ASSERT_EQUAL_MEMORY("010D\r", fixture.rx.lastWriteValue().data(), 5);
    uint8_t reply[] = "410D30\r\r>";
    fixture.tx.emit(reply, sizeof(reply) - 1);
    TEST_ASSERT_EQUAL_STRING("410D30\r\r>", received.c_str());
    TEST_ASSERT_TRUE(fixture.client.writeCommand("010D\r", true));
    TEST_ASSERT_TRUE(fixture.rx.lastWriteResponse());
}

void test_wrong_or_ambiguous_adapter_clears_previous_handles() {
    Fixture fixture;
    TEST_ASSERT_TRUE(fixture.begin(obd::Adapter::Cx));
    TEST_ASSERT_EQUAL(obd::WriteModes::WithoutResponse, fixture.modes);
    TEST_ASSERT_EQUAL(ObdBleClient::Discovery::ProfileMismatch,
                      fixture.client.discoverServices(obd::Adapter::FdPlus, fixture.modes));
    TEST_ASSERT_FALSE(fixture.client.hasCharacteristicHandlesForTest());
    TEST_ASSERT_FALSE(fixture.client.writeCommand("010D\r", false));
    NimBLERemoteService second("18F0");
    fixture.nimble->addService(&second);
    TEST_ASSERT_EQUAL(ObdBleClient::Discovery::ProfileMismatch,
                      fixture.client.discoverServices(obd::Adapter::Unknown, fixture.modes));
    TEST_ASSERT_FALSE(fixture.client.subscribeNotify(nullptr));
}

void test_saved_cx_can_use_fresh_handles_after_unrelated_discovery_failure() {
    Fixture fixture;
    TEST_ASSERT_TRUE(fixture.begin());
    NimBLERemoteService cx("FFF0");
    NimBLERemoteCharacteristic notify("FFF1"), write("FFF2");
    notify.addDescriptor(&fixture.cccd);
    cx.addCharacteristic(&notify);
    cx.addCharacteristic(&write);
    fixture.nimble->setService(&cx);
    fixture.nimble->setDiscoverResult(false);
    TEST_ASSERT_EQUAL(ObdBleClient::Discovery::Ready,
                      fixture.client.discoverServices(obd::Adapter::Unknown, fixture.modes));
    TEST_ASSERT_TRUE(fixture.client.subscribeNotify(nullptr));
    TEST_ASSERT_TRUE(fixture.client.writeCommand("010D\r", false));
    TEST_ASSERT_EQUAL_UINT32(1, notify.subscribeCalls());
    TEST_ASSERT_EQUAL_UINT32(1, write.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(0, fixture.tx.subscribeCalls());
    TEST_ASSERT_EQUAL_UINT32(0, fixture.rx.writeValueCalls());
}

void test_fd_plus_rejects_mixed_or_unusable_characteristics_and_failed_refresh() {
    Fixture mixed("18F0", "FFF1", "FFF2");
    TEST_ASSERT_FALSE(mixed.begin());
    Fixture fixture("18F0", "2AF0", "2AF1");
    TEST_ASSERT_FALSE(fixture.begin(obd::Adapter::FdPlus, false));
    fixture.tx.addDescriptor(&fixture.cccd);
    fixture.tx.setCanNotify(false);
    const auto discover = [&]() { return fixture.client.discoverServices(obd::Adapter::Unknown, fixture.modes); };
    TEST_ASSERT_EQUAL(ObdBleClient::Discovery::ProfileMismatch, discover());
    fixture.tx.setCanNotify(true);
    fixture.rx.setCanWriteNoResponse(false);
    TEST_ASSERT_EQUAL(ObdBleClient::Discovery::ProfileMismatch, discover());
    fixture.rx.setCanWrite(true);
    TEST_ASSERT_EQUAL(ObdBleClient::Discovery::Ready, discover());
    TEST_ASSERT_EQUAL(obd::WriteModes::WithResponse, fixture.modes);
    fixture.nimble->setDiscoverResult(false);
    TEST_ASSERT_EQUAL(ObdBleClient::Discovery::Failed, discover());
    TEST_ASSERT_FALSE(fixture.client.hasCharacteristicHandlesForTest());
}

void test_disconnect_during_write_defers_handle_cleanup_until_operation_returns() {
    Fixture fixture;
    TEST_ASSERT_TRUE(fixture.begin());
    TEST_ASSERT_TRUE(fixture.client.hasCharacteristicHandlesForTest());

    bool hookRan = false;
    bool handlesOwnedInHook = false;
    fixture.rx.setWriteEntryHook([&]() {
        hookRan = true;
        fixture.nimble->emitDisconnect(534);
        handlesOwnedInHook = fixture.client.hasCharacteristicHandlesForTest();
    });

    TEST_ASSERT_FALSE(fixture.client.writeCommand("010D\r", false));
    TEST_ASSERT_TRUE(hookRan);
    TEST_ASSERT_TRUE(handlesOwnedInHook);
    TEST_ASSERT_EQUAL_UINT32(1, fixture.rx.writeValueCalls());
    TEST_ASSERT_TRUE(fixture.client.hasCharacteristicHandlesForTest());
    TEST_ASSERT_EQUAL(534, fixture.client.getLastBleError());

    fixture.client.serviceDeferredLinkState();
    TEST_ASSERT_FALSE(fixture.client.hasCharacteristicHandlesForTest());
    TEST_ASSERT_FALSE(fixture.client.writeCommand("010D\r", false));
    TEST_ASSERT_EQUAL_UINT32(1, fixture.rx.writeValueCalls());
}

void test_disconnect_during_subscribe_defers_handle_cleanup_until_operation_returns() {
    Fixture fixture;
    TEST_ASSERT_TRUE(fixture.begin());
    TEST_ASSERT_TRUE(fixture.client.hasCharacteristicHandlesForTest());

    bool hookRan = false;
    bool handlesOwnedInHook = false;
    fixture.tx.setSubscribeEntryHook([&]() {
        hookRan = true;
        fixture.nimble->emitDisconnect(534);
        handlesOwnedInHook = fixture.client.hasCharacteristicHandlesForTest();
    });

    TEST_ASSERT_FALSE(fixture.client.subscribeNotify(nullptr));
    TEST_ASSERT_TRUE(hookRan);
    TEST_ASSERT_TRUE(handlesOwnedInHook);
    TEST_ASSERT_EQUAL_UINT32(1, fixture.tx.subscribeCalls());
    TEST_ASSERT_TRUE(fixture.client.hasCharacteristicHandlesForTest());
    TEST_ASSERT_EQUAL(534, fixture.client.getLastBleError());

    fixture.client.serviceDeferredLinkState();
    TEST_ASSERT_FALSE(fixture.client.hasCharacteristicHandlesForTest());
    TEST_ASSERT_FALSE(fixture.client.subscribeNotify(nullptr));
    TEST_ASSERT_EQUAL_UINT32(1, fixture.tx.subscribeCalls());
}

void test_control_disconnect_waits_for_claimed_real_write() {
    Fixture fixture;
    TEST_ASSERT_TRUE(fixture.begin());

    QueueHandle_t controlQueue = xQueueCreate(1, sizeof(ControlRequest));
    QueueHandle_t requestQueue = xQueueCreate(1, sizeof(ControlRequest));
    ObdTransportRequestEpoch epoch;
    ObdTransportControlDispatch<ControlRequest> dispatch;
    ControlRequest control{};
    control.requestId = 31;

    bool writeReturned = false;
    bool disconnectObservedAfterWrite = false;
    fixture.nimble->setDisconnectEntryHook([&]() { disconnectObservedAfterWrite = writeReturned; });
    fixture.rx.setWriteEntryHook([&]() {
        epoch.cancelQueuedWork();
        TEST_ASSERT_EQUAL(pdTRUE, xQueueSend(controlQueue, &control, 0));
        TEST_ASSERT_TRUE(fixture.client.hasCharacteristicHandlesForTest());
        TEST_ASSERT_EQUAL_UINT32(0, fixture.nimble->disconnectCalls());
    });

    const uint32_t requestEpoch = epoch.snapshot();
    TEST_ASSERT_TRUE(epoch.tryClaim(requestEpoch));
    TEST_ASSERT_TRUE(fixture.client.writeCommand("010D\r", false));
    writeReturned = true;
    epoch.releaseClaim();

    uint32_t acknowledgements = 0;
    auto acknowledge = [&](const ControlRequest&, bool, bool, bool, bool) { acknowledgements++; };
    TEST_ASSERT_TRUE(dispatch.service(controlQueue, requestQueue, fixture.client, acknowledge));
    TEST_ASSERT_TRUE(disconnectObservedAfterWrite);
    TEST_ASSERT_EQUAL_UINT32(1, fixture.rx.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(0, acknowledgements);

    completeControl(dispatch, controlQueue, requestQueue, fixture, acknowledgements);
    TEST_ASSERT_EQUAL_UINT32(1, acknowledgements);
    TEST_ASSERT_FALSE(fixture.client.hasCharacteristicHandlesForTest());

    vQueueDelete(controlQueue);
    vQueueDelete(requestQueue);
}

void test_control_disconnect_invalidates_real_write_before_claim() {
    Fixture fixture;
    TEST_ASSERT_TRUE(fixture.begin());

    QueueHandle_t controlQueue = xQueueCreate(1, sizeof(ControlRequest));
    QueueHandle_t requestQueue = xQueueCreate(1, sizeof(ControlRequest));
    ObdTransportRequestEpoch epoch;
    ObdTransportControlDispatch<ControlRequest> dispatch;
    ControlRequest control{};

    const uint32_t staleEpoch = epoch.snapshot();
    epoch.cancelQueuedWork();
    TEST_ASSERT_EQUAL(pdTRUE, xQueueSend(controlQueue, &control, 0));
    TEST_ASSERT_FALSE(epoch.tryClaim(staleEpoch));
    TEST_ASSERT_EQUAL_UINT32(0, fixture.rx.writeValueCalls());

    uint32_t acknowledgements = 0;
    auto acknowledge = [&](const ControlRequest&, bool, bool, bool, bool) { acknowledgements++; };
    TEST_ASSERT_TRUE(dispatch.service(controlQueue, requestQueue, fixture.client, acknowledge));
    TEST_ASSERT_EQUAL_UINT32(0, fixture.rx.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(1, fixture.nimble->disconnectCalls());

    completeControl(dispatch, controlQueue, requestQueue, fixture, acknowledgements);
    TEST_ASSERT_EQUAL_UINT32(1, acknowledgements);

    vQueueDelete(controlQueue);
    vQueueDelete(requestQueue);
}

void test_bond_deletion_waits_for_recovery_then_preserves_normal_delete_behavior() {
    ObdBleClient client;
    g_mock_nimble_state.bonded = true;
    gBondRecoveryPending = true;
    TEST_ASSERT_FALSE(client.deleteBond("A4:C1:38:00:11:22", 0));
    TEST_ASSERT_TRUE(g_mock_nimble_state.bonded);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.deleteBondCalls);
    gBondRecoveryPending = false;
    TEST_ASSERT_TRUE(client.deleteBond("A4:C1:38:00:11:22", 0));
    TEST_ASSERT_FALSE(g_mock_nimble_state.bonded);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.deleteBondCalls);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_scan_accepts_only_supported_names_at_sufficient_rssi_and_keeps_address_type);
    RUN_TEST(test_fd_plus_manual_then_saved_discovery_uses_only_its_own_uart);
    RUN_TEST(test_wrong_or_ambiguous_adapter_clears_previous_handles);
    RUN_TEST(test_saved_cx_can_use_fresh_handles_after_unrelated_discovery_failure);
    RUN_TEST(test_fd_plus_rejects_mixed_or_unusable_characteristics_and_failed_refresh);
    RUN_TEST(test_bond_deletion_waits_for_recovery_then_preserves_normal_delete_behavior);
    RUN_TEST(test_disconnect_during_write_defers_handle_cleanup_until_operation_returns);
    RUN_TEST(test_disconnect_during_subscribe_defers_handle_cleanup_until_operation_returns);
    RUN_TEST(test_control_disconnect_waits_for_claimed_real_write);
    RUN_TEST(test_control_disconnect_invalidates_real_write_before_claim);
    return UNITY_END();
}
