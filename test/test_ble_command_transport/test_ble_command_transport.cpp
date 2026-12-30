#include <unity.h>

#include <cstdint>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "../mocks/Arduino.h"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

#define private public
#include "../../src/ble_client.h"
#undef private
#include "../../include/config.h"
#include "../../src/v1_settings_operation.cpp"
#include "../../src/packet_parser.cpp"
#include "../../src/packet_parser_alerts.cpp"
#include "../mocks/modules/power/power_module.h"
#include "../mocks/v1_profiles.h"
class DisplayPreviewModule { public: bool isRunning() const { return false; } void cancel() {} };
#include "../../src/modules/ble/ble_queue_module.cpp"

namespace {

std::function<void(const uint8_t*, size_t, uint16_t, uint32_t, uint32_t, uint32_t)> notificationSink;
bool bondRecoveryPending;
unsigned bondBackupRequests;
bool finishWorkerOnLinkCheck;

void captureNotification(const uint8_t* bytes, size_t length, uint16_t characteristic, uint32_t generation,
                         uint32_t now, uint32_t sequence) {
    if (notificationSink) notificationSink(bytes, length, characteristic, generation, now, sequence);
}

void completePendingTask() {
    const auto function = g_mock_task_create_state.lastTaskFunction;
    void* parameter = g_mock_task_create_state.lastTaskParameter;
    g_mock_task_create_state.lastTaskFunction = nullptr;
    if (function) function(parameter);
}

struct CommandFixture {
    V1BLEClient client;
    NimBLEClient link;
    V1BLEClient::ClientCallbacks callbacks;
    NimBLERemoteCharacteristic command{V1_COMMAND_WRITE_UUID};
    NimBLERemoteCharacteristic commandLong{V1_COMMAND_WRITE_LONG_UUID};
    NimBLERemoteCharacteristic display{V1_DISPLAY_DATA_UUID};
    CommandFixture() {
        client.pClient_ = &link;
        client.pCommandChar_ = &command;
        client.pCommandCharLong_ = &commandLong;
        client.bleState_ = BLEState::CONNECTED;
        client.connected_.store(true);
        client.sessionGeneration_.store(1);
        client.acceptClientCallbacks_.store(true);
        client.sessionPublicationGate_.open(1);
        client.dataCallback_ = captureNotification;
        client.onV1DisplayFlowControl(false);
        link.setConnected(true);
        link.setClientCallbacks(&callbacks);
        link.setDisconnectEntryHook([this]() { link.emitDisconnect(0); });
        client.activeConnectionHandle_.store(link.getConnHandle());
        command.setCanWrite(true);
        command.setCanWriteNoResponse(false);
        client.noteV1NotificationIngress();
    }
};

} // namespace

portMUX_TYPE pendingAddrMux = portMUX_INITIALIZER_UNLOCKED;

#include "../../src/modules/ble/ble_client_lifecycle.cpp"

void V1BLEClient::hardResetBLEClient() {
    connectInProgress_ = false;
    connectStartMs_ = 0;
    setBLEState(BLEState::DISCONNECTED);
}

void V1BLEClient::completeHardResetBLEClient() {}

void V1BLEClient::setProxyClientConnected(bool connectedState) {
    proxyClientConnected_ = connectedState;
    if (connectedState) {
        proxyClientConnectedOnceThisBoot_ = true;
        proxyFastAdvertisingUntilMs_ = 0;
    }
}

bool V1BLEClient::isConnected() {
    if (finishWorkerOnLinkCheck) {
        finishWorkerOnLinkCheck = false;
        completePendingTask();
    }
    return connected_.load() && pClient_ && pClient_->isConnected();
}
int V1BLEClient::enqueueCurrentBondBackupSnapshot() {
    ++bondBackupRequests;
    return NimBLEDevice::getNumBonds();
}
bool bleBondRecoveryPending() { return bondRecoveryPending; }
#include "../mocks/discovery_radio_host.h"
#include "../../src/modules/obd/obd_ble_client.h"
#include "../../src/modules/obd/obd_runtime_module.h"
#include "../../src/client_scan_grant.cpp"
#include "../../src/ble_proxy.cpp"
#include "../../src/ble_connection.cpp"
#ifndef BLE_COMMAND_SOURCE
#define BLE_COMMAND_SOURCE "../../src/ble_commands.cpp"
#endif
#include BLE_COMMAND_SOURCE
#include "../../src/ble_connected_followup.cpp"

#ifndef BLE_SUBSCRIPTION_SOURCE
#define BLE_SUBSCRIPTION_SOURCE "../../src/ble_subscription.cpp"
#endif
#include BLE_SUBSCRIPTION_SOURCE
#include "../mocks/settings.h"
#include "../../src/ble_runtime.cpp"
#include "../../src/modules/speed_mute/speed_mute_module.cpp"
#include "../../src/modules/volume_fade/volume_fade_module.cpp"
#include "../../src/modules/quiet/quiet_coordinator_module.cpp"
#include "../../src/modules/quiet/quiet_coordinator_templates.h"

bool V1BLEClient::isProxyClientConnected() { return proxyClientConnected_.load(); }

void setUp() {
    resetProxyHost();
    mockMillis = 100;
    mockMicros = 0;
    mock_reset_task_create_state();
    mock_reset_task_delete_state();
    mock_reset_nimble_state();
    mock_reset_semaphore_state();
    notificationSink = nullptr;
    bondRecoveryPending = false;
    bondBackupRequests = 0;
    finishWorkerOnLinkCheck = false;
}
void tearDown() {}

namespace {
class HeldCommand {
  public:
    explicit HeldCommand(NimBLERemoteCharacteristic& characteristic) {
        characteristic.setWriteEntryHook([this]() {
            std::unique_lock<std::mutex> lock(mutex_);
            entered_ = true;
            condition_.notify_all();
            expired_ = !condition_.wait_for(lock, std::chrono::seconds(2), [this]() { return released_; });
        });
    }

    bool start() {
        const auto function = g_mock_task_create_state.lastTaskFunction;
        void* parameter = g_mock_task_create_state.lastTaskParameter;
        g_mock_task_create_state.lastTaskFunction = nullptr;
        if (!function) return false;
        worker_ = std::thread([function, parameter]() { function(parameter); });
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, std::chrono::seconds(2), [this]() { return entered_; });
    }

    void release() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            released_ = true;
        }
        condition_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    bool expired() const { return expired_; } // Read only after join.
    ~HeldCommand() { release(); }

  private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool entered_ = false;
    bool released_ = false;
    bool expired_ = false;
    std::thread worker_;
};

const uint8_t muteOn[] = {0xAA, 0xDA, 0xE6, 0x34, 0x01, 0x9F, 0xAB};
const uint8_t muteOff[] = {0xAA, 0xDA, 0xE6, 0x35, 0x01, 0xA0, 0xAB};
SendResult sendMute(CommandFixture& f) {
    V1BLEClient::CommandScope scope(f.client, V1CommandOwner::TapGesture);
    return f.client.sendCommandWithResult(muteOn, sizeof(muteOn));
}
}

void test_delayed_ack_keeps_notifications_and_loop_work_responsive() {
    CommandFixture f;
    HeldCommand held(f.command);
    const auto begin = std::chrono::steady_clock::now();
    const auto admitted = sendMute(f);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    // An old inline writer is released by the bounded latch timeout. Release
    // subsequent calls immediately so regression-before runs cannot hang.
    if (elapsed >= std::chrono::milliseconds(100)) held.release();
    const bool started = held.start();
    PacketParser parser;
    BleQueueModule queue;
    const bool queueReady = queue.begin(&f.client, &parser, nullptr, nullptr);
    queue.openSession(1);
    // Real notification callback -> ingress queue -> production parser continues
    // while the actual command task is parked inside writeValue().
    f.client.notifyShortChar_.store(&f.display);
    f.client.notifyShortCharId_.store(0xB2CE);
    notificationSink = [&](const uint8_t* data, size_t length, uint16_t id, uint32_t generation,
                           uint32_t now, uint32_t ingress) {
        queue.onNotify(data, length, id, generation, now, ingress);
    };
    uint8_t version[] = {0xAA,0xD6,0xEA,0x02,0x08,'v','4','.','1','0','3','9',0,0xAB};
    for (size_t i=0;i<sizeof(version)-2;++i) version[sizeof(version)-2] += version[i];
    bool stayedPending = true;
    for (unsigned i=0;i<8;++i) {
        mockMillis += 10;
        V1BLEClient::notifyCallback(&f.display, version, sizeof(version), true);
        queue.process();
        f.client.serviceCommandWrite();
        stayedPending &= sendMute(f) == SendResult::IN_FLIGHT;
    }
    held.release();
    const auto completed = sendMute(f);
    notificationSink = nullptr;
    queue.end();
    TEST_ASSERT_TRUE(queueReady);
    const auto elapsedMicros = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
    printf("COMMAND_ADMISSION_US=%lld\n", static_cast<long long>(elapsedMicros));
    TEST_ASSERT_LESS_THAN_INT64(100000, elapsedMicros);
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_FALSE(held.expired());
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, admitted);
    TEST_ASSERT_TRUE(stayedPending);
    TEST_ASSERT_EQUAL_UINT32(8, f.client.latestV1NotificationIngressSequence()-1);
    TEST_ASSERT_TRUE(f.client.hasV1FirmwareVersion());
    TEST_ASSERT_EQUAL(SendResult::SENT, completed);
    TEST_ASSERT_TRUE(f.command.lastWriteResponse());
    TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());
    TEST_ASSERT_FALSE(f.client.commandInFlight(V1CommandOwner::TapGesture));
    TEST_ASSERT_EQUAL_UINT32(1, f.client.commandIngressBoundary(V1CommandOwner::TapGesture));
}

void test_profile_capture_boot_allows_reads_and_blocks_local_detector_mutation() {
    CommandFixture f;
    f.client.setLocalDetectorReadOnly(true);
    TEST_ASSERT_EQUAL(SendResult::FAILED, sendMute(f));
    TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.setVolumeResult(4, 1));
    TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.setModeResult(2));
    TEST_ASSERT_EQUAL_UINT32(0, f.command.writeValueCalls());
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.client.requestUserBytesResult());
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::SENT, f.client.requestUserBytesResult());
    TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());
}

void test_phone_handoff_prevents_an_unsent_local_volume_fade() {
    CommandFixture f;
    TEST_ASSERT_TRUE(f.client.allocateProxyQueues());
    f.client.proxyEnabled_ = true;
    V1BLEClient::ProxyServerCallbacks lifecycle(&f.client);
    NimBLEConnInfo phone;
    V1BLEClient::CommandScope owner(f.client, V1CommandOwner::VolumeFade);
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.client.setVolumeResult(1, 0));

    // The phone can attach between main-loop admission and the worker's ATT write.
    lifecycle.onConnect(nullptr, phone);
    TEST_ASSERT_TRUE(f.client.hasActiveProxyPhoneSession());
    f.client.drainProxyCallbackEvents();
    TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.setVolumeResult(2, 0));
    TEST_ASSERT_TRUE(f.client.isConnected());
    completePendingTask();
    f.client.serviceCommandWrite();
    TEST_ASSERT_EQUAL_UINT32(0, f.command.writeValueCalls());
    TEST_ASSERT_FALSE(f.client.commandInFlight(V1CommandOwner::VolumeFade));
    TEST_ASSERT_TRUE(f.client.isConnected());
    TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.setVolumeResult(1, 0));

    lifecycle.onDisconnect(nullptr, phone, 0);
    f.client.drainProxyCallbackEvents();
    mockMillis += 10;
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.client.setVolumeResult(6, 0));
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::SENT, f.client.setVolumeResult(6, 0));
    TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8(6, f.command.lastWriteValue()[5]);
}

void test_acknowledged_local_volume_is_harvested_once_after_phone_handoff() {
    CommandFixture f;
    TEST_ASSERT_TRUE(f.client.allocateProxyQueues());
    f.client.proxyEnabled_ = true;
    V1BLEClient::ProxyServerCallbacks lifecycle(&f.client);
    NimBLEConnInfo phone;
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.client.setVolumeResult(1, 0));
    completePendingTask();
    TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());

    lifecycle.onConnect(nullptr, phone);
    f.client.drainProxyCallbackEvents();
    TEST_ASSERT_EQUAL(SendResult::SENT, f.client.setVolumeResult(1, 0));
    TEST_ASSERT_FALSE(f.client.commandInFlight(V1CommandOwner::Legacy));
    TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.setVolumeResult(1, 0));
    TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());
}

void test_unsent_volume_from_before_a_brief_phone_session_cannot_resume_after_disconnect() {
    CommandFixture f;
    TEST_ASSERT_TRUE(f.client.allocateProxyQueues());
    f.client.proxyEnabled_ = true;
    V1BLEClient::ProxyServerCallbacks lifecycle(&f.client);
    NimBLEConnInfo phone;
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.client.setVolumeResult(1, 0));
    lifecycle.onConnect(nullptr, phone);
    lifecycle.onDisconnect(nullptr, phone, 0);
    completePendingTask();
    f.client.serviceCommandWrite();
    TEST_ASSERT_EQUAL_UINT32(0, f.command.writeValueCalls());
    TEST_ASSERT_TRUE(f.client.isConnected());
}

void test_connected_phone_blocks_automatic_mute_but_not_the_driver_tap() {
    CommandFixture f;
    TEST_ASSERT_TRUE(f.client.allocateProxyQueues());
    f.client.proxyEnabled_ = true;
    V1BLEClient::ProxyServerCallbacks lifecycle(&f.client);
    NimBLEConnInfo phone;
    lifecycle.onConnect(nullptr, phone);
    f.client.drainProxyCallbackEvents();
    TEST_ASSERT_TRUE(f.client.hasActiveProxyPhoneSession());
    {
        V1BLEClient::CommandScope scope(f.client, V1CommandOwner::WifiCommand);
        TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.setMuteResult(true));
    }
    TEST_ASSERT_EQUAL_UINT32(0, f.command.writeValueCalls());

    V1BLEClient::CommandScope scope(f.client, V1CommandOwner::TapGesture);
    TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.setVolumeResult(1, 0)); // Mute only.
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.client.setMuteResult(true));
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::SENT, f.client.setMuteResult(true));
    TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOn, f.command.lastWriteValue().data(), sizeof(muteOn));
    TEST_ASSERT_TRUE(f.client.isConnected());
}

void test_phone_callback_prevents_immediate_local_display_write_before_loop_drain() {
    CommandFixture f;
    TEST_ASSERT_TRUE(f.client.allocateProxyQueues());
    f.client.proxyEnabled_ = true;
    f.command.setCanWrite(false);
    f.command.setCanWriteNoResponse(true);
    V1BLEClient::ProxyServerCallbacks lifecycle(&f.client);
    NimBLEConnInfo phone;
    lifecycle.onConnect(nullptr, phone);
    TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.setDisplayOnResult(false));
    TEST_ASSERT_EQUAL_UINT32(0, f.command.writeValueCalls());

    // Local reads and the phone's own mutations still traverse the same link.
    TEST_ASSERT_EQUAL(SendResult::SENT, f.client.requestAllVolumeResult());
    f.client.drainProxyCallbackEvents();
    TEST_ASSERT_TRUE(f.client.enqueuePhoneCommand(muteOff, sizeof(muteOff), 0xB6D4));
    mockMillis += 10;
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.command.lastWriteValue().data(), sizeof(muteOff));
}

void test_immediate_worker_success_still_requires_one_owner_harvest() {
    CommandFixture f;
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, sendMute(f));
    completePendingTask();
    TEST_ASSERT_TRUE(f.client.commandInFlight(V1CommandOwner::TapGesture));
    { V1BLEClient::CommandScope scope(f.client, V1CommandOwner::AutoPush);
      TEST_ASSERT_EQUAL(SendResult::NOT_YET, f.client.sendCommandWithResult(muteOff,sizeof(muteOff))); }
    TEST_ASSERT_EQUAL(SendResult::SENT, sendMute(f));
    TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());
}

void test_worker_failure_during_link_check_cannot_publish_a_success_receipt() {
    CommandFixture f;
    f.command.setWriteValueResult(false);
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, sendMute(f));
    // Finish between the main loop's worker check and its receipt publication.
    finishWorkerOnLinkCheck = true;
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, sendMute(f));
    TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());
    TEST_ASSERT_EQUAL(SendResult::FAILED, sendMute(f));
    TEST_ASSERT_EQUAL(BLEState::QUIESCING, f.client.bleState_);
    TEST_ASSERT_EQUAL_UINT32(0, f.client.commandCompletedIngress_[static_cast<size_t>(V1CommandOwner::TapGesture)]);
}

void test_timeout_before_worker_start_never_writes_an_expired_command() {
    for (const uint32_t start : {100u, UINT32_MAX - 500u}) {
        CommandFixture f;
        mockMillis = start;
        TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, sendMute(f));
        // The worker wakes before the main loop has serviced the same deadline.
        mockMillis = start + V1BLEClient::COMMAND_WRITE_TIMEOUT_MS;
        completePendingTask();
        TEST_ASSERT_EQUAL_UINT32(0, f.command.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT32(0, f.client.commandIngressBoundary(V1CommandOwner::TapGesture));
        f.client.serviceCommandWrite();
        TEST_ASSERT_EQUAL(BLEState::QUIESCING, f.client.bleState_);
    }
}

void test_short_commands_are_paced_from_actual_write_after_worker_delay() {
    for (const uint32_t start : {100u, UINT32_MAX - 9u}) {
        CommandFixture f;
        mockMillis = start;
        TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, sendMute(f));
        mockMillis = start + 10u;
        completePendingTask();
        TEST_ASSERT_EQUAL(SendResult::SENT, sendMute(f));
        V1BLEClient::CommandScope scope(f.client, V1CommandOwner::TapGesture);
        for (uint32_t elapsed : {0u, 4u}) {
            mockMillis = start + 10u + elapsed;
            TEST_ASSERT_EQUAL(SendResult::NOT_YET, f.client.sendCommandWithResult(muteOff, sizeof(muteOff)));
            TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());
        }
        mockMillis = start + 15u;
        TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.client.sendCommandWithResult(muteOff, sizeof(muteOff)));
        completePendingTask();
        TEST_ASSERT_EQUAL(SendResult::SENT, f.client.sendCommandWithResult(muteOff, sizeof(muteOff)));
        TEST_ASSERT_EQUAL_UINT32(2, f.command.writeValueCalls());
    }
}

void test_timeout_pins_attributes_until_worker_exits_and_rejects_late_success() {
    CommandFixture f;
    HeldCommand held(f.command);
    const auto admitted = sendMute(f);
    const bool started = held.start();
    mockMillis += 1000;
    f.client.serviceCommandWrite();
    f.client.processClientQuiesce();
    const bool pinned = f.client.bleState_ == BLEState::QUIESCING && f.client.pCommandChar_ == &f.command;
    const auto retired = sendMute(f);
    held.release();
    f.client.processClientQuiesce();
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, admitted);
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_TRUE(pinned);
    TEST_ASSERT_EQUAL(SendResult::FAILED, retired);
    TEST_ASSERT_EQUAL(BLEState::DISCONNECTED, f.client.bleState_);
    TEST_ASSERT_NULL(f.client.pCommandChar_);
    TEST_ASSERT_FALSE(f.client.commandInFlight(V1CommandOwner::TapGesture));
    TEST_ASSERT_EQUAL_UINT32(0, f.client.commandIngressBoundary(V1CommandOwner::TapGesture));
    TEST_ASSERT_EQUAL_UINT32(1, f.command.writeValueCalls());
}

void test_cancel_before_worker_start_prevents_wire_write() {
    CommandFixture f;
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, sendMute(f));
    f.client.cancelCommand(V1CommandOwner::TapGesture);
    f.client.processClientQuiesce();
    TEST_ASSERT_NOT_NULL(f.client.pCommandChar_);
    completePendingTask();
    f.client.processClientQuiesce();
    TEST_ASSERT_EQUAL_UINT32(0, f.command.writeValueCalls());
    TEST_ASSERT_NULL(f.client.pCommandChar_);
}

void test_changed_same_owner_intent_retires_admitted_command() {
    CommandFixture f;
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, sendMute(f));
    { V1BLEClient::CommandScope scope(f.client, V1CommandOwner::TapGesture);
      TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.sendCommandWithResult(muteOff,sizeof(muteOff))); }
    completePendingTask();
    TEST_ASSERT_EQUAL_UINT32(0, f.command.writeValueCalls());
    TEST_ASSERT_EQUAL(BLEState::QUIESCING,f.client.bleState_);
}

void test_failure_retires_session_without_reissuing_ambiguous_command() {
    CommandFixture f;
    f.command.setWriteValueResult(false);
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, sendMute(f));
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::FAILED, sendMute(f));
    TEST_ASSERT_EQUAL(SendResult::FAILED, sendMute(f));
    TEST_ASSERT_EQUAL_UINT32(1,f.command.writeValueCalls());
    TEST_ASSERT_EQUAL(BLEState::QUIESCING,f.client.bleState_);
}

void test_task_launch_failure_does_not_pin_or_write() {
    CommandFixture f;
    g_mock_task_create_state.failCaps = true;
    TEST_ASSERT_EQUAL(SendResult::FAILED, sendMute(f));
    TEST_ASSERT_FALSE(f.client.discoveryTaskRunning_.load());
    TEST_ASSERT_FALSE(f.client.commandInFlight(V1CommandOwner::TapGesture));
    TEST_ASSERT_EQUAL_UINT32(0,f.command.writeValueCalls());
    TEST_ASSERT_TRUE(f.client.isConnected());
}

void test_dual_mode_preserves_ack_and_small_no_response_stays_immediate() {
    CommandFixture f;
    f.command.setCanWriteNoResponse(true);
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT,sendMute(f));
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::SENT,sendMute(f));
    TEST_ASSERT_TRUE(f.command.lastWriteResponse());
    f.command.setCanWrite(false);
    mockMillis += 5;
    TEST_ASSERT_EQUAL(SendResult::SENT,sendMute(f));
    TEST_ASSERT_FALSE(f.command.lastWriteResponse());
    TEST_ASSERT_EQUAL_UINT32(1,g_mock_task_create_state.capsCalls);
}

void test_oversize_no_response_uses_worker_at_negotiated_mtu_boundary() {
    CommandFixture f;
    f.command.setCanWrite(false);
    f.command.setCanWriteNoResponse(true);
    uint8_t bytes[21] = {};
    TEST_ASSERT_EQUAL(SendResult::SENT,f.client.sendCommandWithResult(bytes,20));
    mockMillis += 5;
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT,f.client.sendCommandWithResult(bytes,21));
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::SENT,f.client.sendCommandWithResult(bytes,21));
    TEST_ASSERT_FALSE(f.command.lastWriteResponse());
    mockMillis += 5;
    f.link.setMTU(24);
    TEST_ASSERT_EQUAL(SendResult::SENT,f.client.sendCommandWithResult(bytes,21));
    TEST_ASSERT_EQUAL_UINT32(1,g_mock_task_create_state.capsCalls);
}

void test_early_volume_rejection_survives_ack_receipt_publication() {
    CommandFixture f;
    HeldCommand held(f.command);
    V1BLEClient::CommandScope scope(f.client,V1CommandOwner::VolumeFade);
    const auto admitted=f.client.setVolumeResult(7,2);
    const bool started=held.start();
    f.client.onV1RequestNotProcessed(PACKET_ID_REQ_WRITE_VOLUME,f.client.noteV1NotificationIngress());
    const uint32_t before=f.client.volumeWriteRevision();
    held.release();
    const auto completed=f.client.setVolumeResult(7,2);
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT,admitted);
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_EQUAL_UINT32(0,before);
    TEST_ASSERT_EQUAL(SendResult::SENT,completed);
    TEST_ASSERT_TRUE(f.client.volumeWriteRejected(f.client.volumeWriteRevision()));
    TEST_ASSERT_EQUAL_UINT32(1,f.command.writeValueCalls());
}

void test_followup_accepts_early_reply_only_after_actual_worker_boundary() {
    CommandFixture f;
    f.client.connectedFollowupStep_=V1BLEClient::ConnectedFollowupStep::REQUEST_USER_BYTES;
    f.client.connectedFollowupSendDeadlineMs_=1600;
    HeldCommand held(f.command);
    f.client.processConnectedFollowup();
    const uint8_t bytes[]={1,2,3,4,5,6};
    const uint32_t stale=f.client.noteV1NotificationIngress();
    f.client.onUserBytesReceived(bytes,stale);
    const bool acceptedBeforeStart=f.client.hasSessionUserBytes_;
    const bool started=held.start();
    f.client.onUserBytesReceived(bytes,stale);
    const bool acceptedAtBoundary=f.client.hasSessionUserBytes_;
    f.client.onUserBytesReceived(bytes,f.client.noteV1NotificationIngress());
    f.client.processConnectedFollowup();
    held.release();
    f.client.processConnectedFollowup();
    TEST_ASSERT_FALSE(acceptedBeforeStart);
    TEST_ASSERT_FALSE(acceptedAtBoundary);
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_TRUE(f.client.hasSessionUserBytes_);
    TEST_ASSERT_EQUAL_UINT32(1,f.client.sessionUserBytesRevision_);
    TEST_ASSERT_EQUAL_UINT32(stale,f.client.sessionUserBytesIngressBoundary_);
    TEST_ASSERT_EQUAL(V1BLEClient::ConnectedFollowupStep::WAIT_SETTINGS_SNAPSHOT,f.client.connectedFollowupStep_);
    TEST_ASSERT_EQUAL_UINT32(1,f.command.writeValueCalls());
}


void test_completed_but_abandoned_command_has_bounded_ownership() {
    CommandFixture f;
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT,sendMute(f));
    completePendingTask();
    mockMillis+=1000;
    f.client.serviceCommandWrite();
    TEST_ASSERT_EQUAL(BLEState::QUIESCING,f.client.bleState_);
    TEST_ASSERT_EQUAL(SendResult::FAILED,sendMute(f));
    TEST_ASSERT_EQUAL_UINT32(1,f.command.writeValueCalls());
}

void test_stale_completed_volume_and_start_do_not_publish_new_session_receipts() {
    for(bool volume : {true,false}) {
        CommandFixture f;
        HeldCommand held(f.command);
        V1BLEClient::CommandScope scope(f.client,V1CommandOwner::AutoPush);
        const bool admitted=volume ? f.client.setVolumeResult(7,2)==SendResult::IN_FLIGHT : !f.client.requestAlertData();
        const bool started=held.start();
        f.client.beginClientQuiesce();
        const uint32_t retiredGeneration=f.client.sessionGeneration();
        held.release();
        const bool sent=volume ? f.client.setVolumeResult(7,2)==SendResult::SENT : f.client.requestAlertData();
        TEST_ASSERT_TRUE(admitted);
        TEST_ASSERT_TRUE(started);
        TEST_ASSERT_FALSE(sent);
        TEST_ASSERT_EQUAL_UINT32(0,f.client.volumeWriteRevision());
        TEST_ASSERT_FALSE(f.client.alertDataRequestGate_.hasSuccessfulSend(retiredGeneration));
        TEST_ASSERT_EQUAL_UINT32(1,f.command.writeValueCalls());
    }
}

void test_early_start_rejection_is_not_erased_by_late_ack() {
    CommandFixture f;
    HeldCommand held(f.command);
    V1BLEClient::CommandScope scope(f.client,V1CommandOwner::AlertStreamRecovery);
    const bool initial=f.client.requestAlertData();
    const bool started=held.start();
    f.client.onV1RequestNotProcessed(PACKET_ID_REQ_START_ALERT,f.client.noteV1NotificationIngress());
    held.release();
    const bool completed=f.client.requestAlertData();
    TEST_ASSERT_FALSE(initial);
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_TRUE(completed);
    TEST_ASSERT_FALSE(f.client.alertDataRequestGate_.hasSuccessfulSend(1));
    TEST_ASSERT_EQUAL_UINT32(1,f.command.writeValueCalls());
}

void test_sweep_capture_uses_worker_boundary_and_survives_ack_harvest() {
    CommandFixture f;
    V1BLEClient::CommandScope scope(f.client,V1CommandOwner::AutoPush);
    HeldCommand held(f.command);
    const auto result=f.client.requestSweepSectionsResult();
    f.client.beginSessionSweepSectionsCapture(f.client.latestV1NotificationIngressSequence());
    const uint32_t stale=f.client.noteV1NotificationIngress();
    const bool beforeStart=f.client.sessionSweepResponseEligible(0x23,stale);
    const bool started=held.start();
    const bool atBoundary=f.client.sessionSweepResponseEligible(0x23,stale);
    const uint32_t fresh=f.client.noteV1NotificationIngress();
    const bool beforeAck=f.client.sessionSweepResponseEligible(0x23,fresh);
    f.client.hasSessionSweepSections_=true;
    held.release();
    const auto sent=f.client.requestSweepSectionsResult();
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT,result);
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_FALSE(beforeStart);
    TEST_ASSERT_FALSE(atBoundary);
    TEST_ASSERT_TRUE(beforeAck);
    TEST_ASSERT_EQUAL(SendResult::SENT,sent);
    TEST_ASSERT_TRUE(f.client.hasSessionSweepSections_);
    TEST_ASSERT_EQUAL_UINT32(stale,f.client.sessionSweepIngressBoundary(0x23));
    TEST_ASSERT_FALSE(f.client.sessionSweepResponseEligible(0x23,stale));
    TEST_ASSERT_TRUE(f.client.sessionSweepResponseEligible(0x23,fresh));
}

namespace {
void preparePhone(CommandFixture& f) {
    TEST_ASSERT_TRUE(f.client.allocateProxyQueues());
    f.client.proxyPhoneSessionGeneration_.store(1);
}
std::vector<uint8_t> rawLongCommand() {
    std::vector<uint8_t> frame(21,0);
    frame[0]=0xAA; frame[1]=0xDA; frame[2]=0xE6; frame[3]=0x55; frame[4]=15;
    frame.back()=0xAB;
    for(size_t i=0;i<frame.size()-2;++i) frame[frame.size()-2]+=frame[i];
    return frame;
}
}

void test_phone_raw_long_frame_waits_without_reorder_or_duplicate() {
    CommandFixture f;
    preparePhone(f);
    auto frame=rawLongCommand();
    TEST_ASSERT_TRUE(f.client.enqueuePhoneCommand(frame.data(),frame.size(),V1_SHORT_UUID_COMMAND_LONG));
    TEST_ASSERT_TRUE(f.client.enqueuePhoneCommand(muteOn,sizeof(muteOn),0xB6D4));
    HeldCommand held(f.commandLong);
    const int admitted=f.client.processPhoneCommandQueue();
    const bool started=held.start();
    for(int i=0;i<5;++i) f.client.processPhoneCommandQueue();
    const uint32_t shortWrites=f.command.writeValueCalls();
    held.release();
    const int longSent=f.client.processPhoneCommandQueue();
    mockMillis+=5;
    const int shortAdmitted=f.client.processPhoneCommandQueue();
    completePendingTask();
    const int shortSent=f.client.processPhoneCommandQueue();
    TEST_ASSERT_EQUAL_INT(0,admitted);
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_EQUAL_UINT32(0,shortWrites);
    TEST_ASSERT_EQUAL_INT(1,longSent);
    TEST_ASSERT_EQUAL_INT(0,shortAdmitted);
    TEST_ASSERT_EQUAL_INT(1,shortSent);
    TEST_ASSERT_EQUAL_UINT32(1,f.commandLong.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(1,f.command.writeValueCalls());
    TEST_ASSERT_FALSE(f.commandLong.lastWriteResponse());
    TEST_ASSERT_TRUE(f.command.lastWriteResponse());
}

void test_phone_epoch_retirement_prevents_pending_worker_write() {
    CommandFixture f;
    preparePhone(f);
    auto frame=rawLongCommand();
    TEST_ASSERT_TRUE(f.client.enqueuePhoneCommand(frame.data(),frame.size(),V1_SHORT_UUID_COMMAND_LONG));
    TEST_ASSERT_EQUAL_INT(0,f.client.processPhoneCommandQueue());
    f.client.proxyPhoneSessionGeneration_.store(2);
    f.client.serviceCommandWrite();
    completePendingTask();
    TEST_ASSERT_EQUAL_UINT32(0,f.commandLong.writeValueCalls());
    TEST_ASSERT_EQUAL(BLEState::QUIESCING,f.client.bleState_);
}

void test_released_phone_queue_still_cancels_in_flight_command() {
    CommandFixture f;
    preparePhone(f);
    auto frame = rawLongCommand();
    TEST_ASSERT_TRUE(f.client.enqueuePhoneCommand(frame.data(), frame.size(), V1_SHORT_UUID_COMMAND_LONG));
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    TEST_ASSERT_TRUE(f.client.commandInFlight(V1CommandOwner::PhoneProxy));

    f.client.releaseProxyQueues();
    TEST_ASSERT_NULL(f.client.phone2v1Queue_);
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL(BLEState::QUIESCING, f.client.bleState_);
    completePendingTask();
    TEST_ASSERT_EQUAL_UINT32(0, f.commandLong.writeValueCalls());
}

void test_indexed_phone_chunks_keep_exact_order_on_safe_no_response_path() {
    CommandFixture f;
    preparePhone(f);
    const uint8_t first[]={0x12,0xAA,0xDA,0xE6,0x34};
    const uint8_t second[]={0x22,0x01,0x9F,0xAB};
    TEST_ASSERT_TRUE(f.client.enqueuePhoneCommand(first,sizeof(first),V1_SHORT_UUID_COMMAND_LONG));
    TEST_ASSERT_TRUE(f.client.enqueuePhoneCommand(second,sizeof(second),V1_SHORT_UUID_COMMAND_LONG));
    TEST_ASSERT_EQUAL_INT(1,f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(first,f.commandLong.lastWriteValue().data(),sizeof(first));
    TEST_ASSERT_EQUAL_INT(1,f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(second,f.commandLong.lastWriteValue().data(),sizeof(second));
    TEST_ASSERT_EQUAL_UINT32(2,f.commandLong.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(0,g_mock_task_create_state.capsCalls);
}

static std::vector<uint8_t> allVolumeReply(uint8_t main, uint8_t muted, uint8_t savedMain, uint8_t savedMuted) {
    std::vector<uint8_t> packet{0xAA, 0xD6, 0xEA, 0x3D, 5, main, muted, savedMain, savedMuted, 0, 0xAB};
    for (size_t i = 0; i < packet.size() - 2; ++i) packet[9] += packet[i];
    return packet;
}

static void assertVolumeRead(const NimBLERemoteCharacteristic& wire, uint32_t calls) {
    const uint8_t read[] = {0xAA, 0xDA, 0xE6, 0x3C, 1, 0xA7, 0xAB};
    TEST_ASSERT_EQUAL_UINT32(calls, wire.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(sizeof(read), wire.lastWriteValue().size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(read, wire.lastWriteValue().data(), sizeof(read));
}

static void assertTemporaryVolume(const NimBLERemoteCharacteristic& wire, uint32_t calls,
                                  uint8_t main, uint8_t muted) {
    uint8_t write[] = {0xAA, 0xDA, 0xE6, 0x39, 4, main, muted, 0, 0, 0xAB};
    for (size_t i = 0; i < sizeof(write) - 2; ++i) write[8] += write[i];
    TEST_ASSERT_EQUAL_UINT32(calls, wire.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(sizeof(write), wire.lastWriteValue().size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(write, wire.lastWriteValue().data(), sizeof(write));
}

// Real speed/quiet/parser/command/quiesce owners. Only radio, worker scheduling,
// clocks and settings storage are modeled. A 20 -> 30 mph threshold crossing
// reads the saved pair before restoring it. Overlapping retries must be harvested.
struct SpeedTransport {
    CommandFixture transport;
    PacketParser parser;
    SettingsManager settings;
    SpeedMuteModule speed;
    VolumeFadeModule fade;
    QuietCoordinatorModule quiet;
    SpeedTransport() {
        transport.client.onV1FirmwareVersionReceived(41039);
        settings.settings.alertVolumeFadeEnabled = false;
        fade.begin(&settings);
        quiet.begin(&transport.client, &parser);
        quiet.beginDetectorVolumeSession("AA:BB:CC:DD:EE:01", &fade);
        speed.begin(true, 25, 3, 0, true);
    }
    void allVolume(uint8_t main, uint8_t muted, uint8_t savedMain, uint8_t savedMuted, uint32_t at) {
        mockMillis = at;
        auto packet = allVolumeReply(main, muted, savedMain, savedMuted);
        TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), at, transport.client.noteV1NotificationIngress()));
        transport.client.noteProcessedV1Input(transport.client.latestV1NotificationIngressSequence());
    }
    void volume(uint8_t main, uint8_t muted, uint32_t at) {
        allVolume(main, muted, main, muted, at);
    }
    void tick(uint32_t at, float mph) {
        mockMillis = at;
        transport.client.serviceCommandWrite();
        speed.update(mph,true,at);
        quiet.processSpeedVolume(at,speed,&fade);
    }
    void finishWorker(uint32_t at) {
        mockMillis = at;
        TEST_ASSERT_NOT_NULL(g_mock_task_create_state.lastTaskFunction);
        completePendingTask();
        TEST_ASSERT_TRUE(transport.client.commandWorkerResult_.load());
        TEST_ASSERT_FALSE(transport.client.discoveryTaskRunning_.load());
    }
    // Release early enough that the original test clock still measures from
    // the first restore write. Neither a cached pair nor a read ACK suffices.
    void releaseSpeed(uint32_t at, float mph, uint8_t savedMain, uint8_t muted, uint32_t priorCalls) {
        constexpr auto owner = V1CommandOwner::SpeedVolume;
        const bool worker = transport.command.canWrite();
        tick(at - 80, mph);
        TEST_ASSERT_EQUAL(worker, transport.client.commandInFlight(owner));
        if (worker) finishWorker(at - 79);
        assertVolumeRead(transport.command, priorCalls + 1);
        TEST_ASSERT_EQUAL_UINT32(transport.client.latestV1NotificationIngressSequence(),
                                 transport.client.commandIngressBoundary(owner));
        tick(at - 5, mph);
        TEST_ASSERT_FALSE(transport.client.commandInFlight(owner));
        assertVolumeRead(transport.command, priorCalls + 1);
        allVolume(0, muted, savedMain, muted, at - 1);
        tick(at, mph);
        TEST_ASSERT_EQUAL(worker, transport.client.commandInFlight(owner));
    }
    void initialRestore() {
        volume(6,2,10000);
        tick(10000,20);
        TEST_ASSERT_TRUE(transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
        finishWorker(10001);
        assertTemporaryVolume(transport.command, 1, 0, 2);
        allVolume(0, 2, 6, 2, 10050);
        tick(10075,20);
        TEST_ASSERT_FALSE(transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
        releaseSpeed(12000, 30, 6, 2, 1);
        TEST_ASSERT_TRUE(transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
        finishWorker(12001);
        tick(12075,30);
        TEST_ASSERT_FALSE(transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
        TEST_ASSERT_TRUE(transport.client.isConnected());
        assertTemporaryVolume(transport.command, 3, 6, 2);
    }
};

void test_unreadable_capture_boot_blocks_speed_volume_and_preserves_alert_and_phone_commands() {
    using Store = V1SettingsOperationStore;
    mock_preferences::reset();
    mock_nvs::reset();
    Store writer;
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, writer.begin());
    TEST_ASSERT_FALSE(writer.requiresReadOnlyDetectorBoot());
    TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started,
                          writer.startProfileCapture("AA:BB:CC:DD:EE:01").status);

    // An unreadable capture and a corrupt capture each leave the boot without a known operation kind.
    for (const int error : {ESP_FAIL, ESP_ERR_NVS_TYPE_MISMATCH}) {
        mock_preferences::set_scalar_read_fault(Store::namespaceForTest(), "capture", PT_BLOB, error, 1);
        Store boot;
        const auto expected = error == ESP_FAIL ? Store::LoadStatus::Unavailable : Store::LoadStatus::Corrupt;
        TEST_ASSERT_EQUAL_INT(expected, boot.begin());
        TEST_ASSERT_FALSE(boot.beginNormalBoot());
        SpeedTransport runtime;
        auto& link = runtime.transport;
        link.client.setLocalDetectorReadOnly(boot.requiresReadOnlyDetectorBoot());
        runtime.volume(6, 2, 10000);
        runtime.tick(10000, 20);
        completePendingTask();
        TEST_ASSERT_EQUAL_UINT32(0, link.command.writeValueCalls());

        TEST_ASSERT_FALSE(link.client.requestAlertData());
        completePendingTask();
        TEST_ASSERT_TRUE(link.client.requestAlertData());
        TEST_ASSERT_EQUAL_UINT32(1, link.command.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT8(PACKET_ID_REQ_START_ALERT, link.command.lastWriteValue()[3]);

        mockMillis += 5;  // Observe the short command channel pacing interval.
        preparePhone(link);
        TEST_ASSERT_TRUE(link.client.enqueuePhoneCommand(muteOn, sizeof(muteOn), 0xB6D4));
        TEST_ASSERT_EQUAL_INT(0, link.client.processPhoneCommandQueue());
        completePendingTask();
        TEST_ASSERT_EQUAL_INT(1, link.client.processPhoneCommandQueue());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOn, link.command.lastWriteValue().data(), sizeof(muteOn));
    }

    Store recovered;
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, recovered.begin());
    TEST_ASSERT_TRUE(recovered.beginNormalBoot());
    TEST_ASSERT_TRUE(recovered.requiresReadOnlyDetectorBoot());
    TEST_ASSERT_TRUE(recovered.finishProfileCapture(7, true));
    TEST_ASSERT_TRUE(recovered.requiresReadOnlyDetectorBoot());
    TEST_ASSERT_TRUE(recovered.acknowledgeReturnToMaintenance());
    TEST_ASSERT_FALSE(recovered.requiresReadOnlyDetectorBoot());
    TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started,
                          recovered.startProfileApply("Road", "AA:BB:CC:DD:EE:01", true, true).status);
    TEST_ASSERT_FALSE(recovered.requiresReadOnlyDetectorBoot());
}

void test_knob_before_drop_ack_keeps_connection_without_another_write() {
    SpeedTransport f;
    f.volume(4,0,10000);
    f.tick(10000,20);
    f.finishWorker(10001);
    f.allVolume(0, 0, 4, 0, 10010);
    f.tick(10010,20);
    f.volume(6,0,10040);
    f.tick(10040,20);
    f.tick(10075,20);
    f.tick(12000,30);
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
    TEST_ASSERT_EQUAL_UINT32(1,f.transport.command.writeValueCalls());
}

void test_speed_loss_collects_completed_drop_before_reading_saved_pair() {
    SpeedTransport f;
    auto& client = f.transport.client;
    auto& wire = f.transport.command;
    f.volume(6, 2, 10000);
    f.tick(10000, 20);
    f.finishWorker(10001);
    assertTemporaryVolume(wire, 1, 0, 2);
    // Speed can disappear before the next scheduled poll of the completed write.
    auto lost = [&](uint32_t now) {
        mockMillis = now;
        client.serviceCommandWrite();
        f.speed.update(0, false, now);
        f.quiet.processSpeedVolume(now, f.speed, &f.fade);
    };
    f.allVolume(0, 2, 6, 2, 10030);
    lost(10030);
    TEST_ASSERT_TRUE(client.isConnected());
    f.finishWorker(10031);
    assertVolumeRead(wire, 2);
    lost(10040);
    f.allVolume(0, 2, 6, 2, 10100);
    lost(10100);
    f.finishWorker(10101);
    assertTemporaryVolume(wire, 3, 6, 2);
    f.volume(6, 2, 10140);
    lost(10180);
    lost(10300);
    TEST_ASSERT_TRUE(client.isConnected());
    TEST_ASSERT_TRUE(f.quiet.canApplyAutoPushVolumeExactly());
    assertTemporaryVolume(wire, 3, 6, 2);
}

void test_drop_echo_before_ack_protects_driver_choice_on_low_speed_return() {
    SpeedTransport f;
    auto& client = f.transport.client;
    auto& wire = f.transport.command;
    f.volume(6, 2, 9990);
    f.tick(10000, 20);
    f.finishWorker(10001);
    assertTemporaryVolume(wire, 1, 0, 2);
    auto lost = [&](uint32_t now) {
        mockMillis = now;
        client.serviceCommandWrite();
        f.speed.update(0, false, now);
        f.quiet.processSpeedVolume(now, f.speed, &f.fade);
    };
    // The detector confirms zero before the loop collects the write.
    f.allVolume(0, 2, 6, 2, 10020);
    f.tick(10020, 20);
    lost(10030);
    f.finishWorker(10031);
    assertVolumeRead(wire, 2);
    lost(10040);
    // The driver changes both levels before the saved pair comes back.
    f.volume(4, 1, 10150);
    lost(10150);
    TEST_ASSERT_TRUE(f.quiet.hasDriverVolume());
    f.tick(12000, 20);
    TEST_ASSERT_TRUE(client.isConnected());
    TEST_ASSERT_FALSE(client.commandInFlight(V1CommandOwner::SpeedVolume));
    assertVolumeRead(wire, 2);
}

void test_deferred_speed_restore_uses_only_a_reply_after_the_worker_write() {
    SpeedTransport f;
    auto& client = f.transport.client;
    constexpr auto owner = V1CommandOwner::SpeedVolume;
    // The detector already has a temporary pair. Neither byte is a restore target.
    f.allVolume(7, 1, 6, 2, 10000);
    f.tick(10000, 20);
    f.finishWorker(10001);
    assertTemporaryVolume(f.transport.command, 1, 0, 1);
    f.allVolume(0, 1, 6, 2, 10050);
    f.tick(10075, 20);
    f.tick(11900, 30);
    TEST_ASSERT_TRUE(client.commandInFlight(owner));
    client.onV1DisplayFlowControl(true);
    completePendingTask();
    client.serviceCommandWrite();
    TEST_ASSERT_FALSE(client.commandInFlight(owner));
    f.allVolume(0, 1, 6, 2, 11910);
    f.tick(11910, 30);
    assertTemporaryVolume(f.transport.command, 1, 0, 1);

    client.onV1DisplayFlowControl(false);
    f.tick(12000, 30);
    TEST_ASSERT_TRUE(client.commandInFlight(owner));
    // This packet arrived after admission but was queued until after the write.
    const auto stale = client.noteV1NotificationIngress();
    f.finishWorker(12001);
    assertVolumeRead(f.transport.command, 2);
    TEST_ASSERT_EQUAL_UINT32(stale, client.commandIngressBoundary(owner));
    auto bytes = allVolumeReply(0, 1, 6, 2);
    TEST_ASSERT_TRUE(f.parser.parse(bytes.data(), bytes.size(), 12000, stale));
    client.noteProcessedV1Input(stale);
    f.tick(12075, 30);
    TEST_ASSERT_FALSE(client.commandInFlight(owner));
    assertVolumeRead(f.transport.command, 2);

    f.allVolume(0, 1, 6, 2, 12080);
    f.tick(12080, 30);
    TEST_ASSERT_TRUE(client.commandInFlight(owner));
    f.finishWorker(12081);
    assertTemporaryVolume(f.transport.command, 3, 6, 2);
    f.volume(6, 2, 12140);
    f.tick(12155, 30);
    f.tick(12156, 30);
    TEST_ASSERT_FALSE(client.commandInFlight(owner));
    TEST_ASSERT_TRUE(f.quiet.canApplyAutoPushVolumeExactly());
    TEST_ASSERT_TRUE(client.isConnected());
}

static void checkVolumeReplyAcrossRetry(bool worker, bool split) {
    SpeedTransport f;
    auto& client = f.transport.client;
    auto& wire = f.transport.command;
    wire.setCanWrite(worker);
    wire.setCanWriteNoResponse(!worker);
    BleQueueModule queue;
    TEST_ASSERT_TRUE(queue.begin(&client, &f.parser, nullptr, nullptr));
    queue.openSession(1);
    f.volume(6, 2, 9500);
    f.tick(10000, 10);
    if (worker) f.finishWorker(10001);
    assertTemporaryVolume(wire, 1, 0, 2);
    f.allVolume(0, 2, 6, 2, 10060);
    f.tick(10075, 10);
    f.tick(12000, 60);
    if (worker) f.finishWorker(12001);
    f.tick(12010, 60);
    assertVolumeRead(wire, 2);

    // A reply starts after the first read but completes or drains after the retry.
    const auto reply = allVolumeReply(0, 2, 6, 2);
    const auto count = split ? 6u : reply.size();
    const uint32_t retry = worker ? 12510 : 12500;
    mockMillis = retry - 1;
    const auto first = client.noteV1NotificationIngress();
    TEST_ASSERT_TRUE(queue.tryOnNotify(reply.data(), count, 0xB2CE, 1, retry - 1, first));
    if (split) queue.process();
    f.tick(retry, 60);
    if (worker) f.finishWorker(retry + 1);
    assertVolumeRead(wire, 3);
    if (split) {
        TEST_ASSERT_TRUE(queue.tryOnNotify(reply.data() + count, reply.size() - count, 0xB2CE, 1,
                                          retry + 5, client.noteV1NotificationIngress()));
    }
    mockMillis = retry + 10;
    queue.process();
    TEST_ASSERT_EQUAL_UINT32(first, f.parser.allVolumeObservation().ingressSequence);
    queue.end();
    f.tick(retry + 10, 60);
    if (worker && g_mock_task_create_state.lastTaskFunction) f.finishWorker(retry + 11);
    TEST_ASSERT_TRUE(client.isConnected());
    assertTemporaryVolume(wire, 4, 6, 2);
}

void test_queued_volume_reply_survives_an_immediate_read_retry() {
    checkVolumeReplyAcrossRetry(false, false);
}

void test_split_volume_reply_survives_a_worker_read_retry() {
    checkVolumeReplyAcrossRetry(true, true);
}

static void beginImmediateSpeedRestore(SpeedTransport& f) {
    f.transport.command.setCanWrite(false);
    f.transport.command.setCanWriteNoResponse(true);
    f.volume(4, 0, 9500);
    f.tick(10000, 10);
    assertTemporaryVolume(f.transport.command, 1, 0, 0);
    f.allVolume(0, 0, 4, 0, 10060);
    f.tick(10060, 10);
    f.releaseSpeed(12000, 34, 4, 0, 1);
    assertTemporaryVolume(f.transport.command, 3, 4, 0);
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
}

static void checkVolumeChoiceDuringRestore(bool split) {
    SpeedTransport f;
    auto& client = f.transport.client;
    auto& command = f.transport.command;
    command.setCanWrite(false);
    command.setCanWriteNoResponse(true);
    BleQueueModule queue;
    TEST_ASSERT_TRUE(queue.begin(&client, &f.parser, nullptr, nullptr));
    queue.openSession(1);
    f.volume(6, 2, 9500);
    f.tick(10000, 10);
    assertTemporaryVolume(command, 1, 0, 2);
    f.allVolume(0, 2, 6, 2, 10060);
    f.tick(10060, 10);
    f.tick(12000, 60);
    assertVolumeRead(command, 2);

    auto send = [&](const std::vector<uint8_t>& bytes, uint16_t channel) {
        TEST_ASSERT_TRUE(queue.tryOnNotify(bytes.data(), bytes.size(), channel, 1, 12025,
                                          client.noteV1NotificationIngress()));
    };
    auto reply = allVolumeReply(0, 2, 6, 2);
    std::vector<uint8_t> choice{0xAA, 0xD6, 0xEA, 0x38, 3, 3, 1, 0, 0xAB};
    for (size_t i = 0; i < choice.size() - 2; ++i) choice[7] += choice[i];
    if (split) {
        // The older reply completes after the driver's 3/1 pair arrives.
        std::vector<uint8_t> first{0x12}, last{0x22};
        first.insert(first.end(), reply.begin(), reply.begin() + 5);
        last.insert(last.end(), reply.begin() + 5, reply.end());
        send(first, 0xB4E0);
        send(choice, 0xB2CE);
        send(last, 0xB4E0);
    } else {
        // Two ordered packets in one 20-byte notification share an ingress.
        reply.insert(reply.end(), choice.begin(), choice.end());
        send(reply, 0xB2CE);
    }
    queue.process();
    f.tick(12025, 60);
    f.tick(12525, 60);
    assertVolumeRead(command, 2);
    TEST_ASSERT_TRUE(f.quiet.hasDriverVolume());
    TEST_ASSERT_EQUAL_UINT8(3, f.parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(1, f.parser.getDisplayState().muteVolume);
    queue.end();
}

void test_volume_choice_between_indexed_reply_chunks_wins() {
    checkVolumeChoiceDuringRestore(true);
}

void test_volume_choice_after_reply_in_one_notification_wins() {
    checkVolumeChoiceDuringRestore(false);
}

void test_immediate_zero_waits_for_feedback_but_retries_loss() {
    for (uint8_t reported : {0, 4, 6}) {
        setUp();
        SpeedTransport f;
        auto& command = f.transport.command;
        command.setCanWrite(false);
        command.setCanWriteNoResponse(true);
        f.volume(4, 0, 9500);
        f.tick(10000, 10);
        f.tick(10075, 10);
        f.allVolume(reported, 0, reported == 6 ? 6 : 4, 0, 10087);
        f.tick(10087, 10);
        f.tick(10099, 10);
        TEST_ASSERT_EQUAL_UINT32(1, command.writeValueCalls());
        f.tick(10100, 10);
        TEST_ASSERT_EQUAL_UINT32(reported == 4 ? 2 : 1, command.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT8(0, command.lastWriteValue()[5]);
        TEST_ASSERT_EQUAL(reported == 6, f.quiet.hasDriverVolume());
        if (reported == 4) {
            f.allVolume(0, 0, 4, 0, 10185);
            f.tick(10185, 10);
        }
        if (reported == 6) {
            f.tick(12000, 34);
            TEST_ASSERT_EQUAL_UINT32(1, command.writeValueCalls());
        } else {
            const uint32_t drops = reported == 4 ? 2 : 1;
            f.releaseSpeed(12000, 34, 4, 0, drops);
            assertTemporaryVolume(command, drops + 2, 4, 0);
        }
    }
}

void test_rejected_and_failed_zero_keep_original_retry_cadence() {
    SpeedTransport f;
    auto& client = f.transport.client;
    auto& command = f.transport.command;
    command.setCanWrite(false);
    command.setCanWriteNoResponse(true);
    f.volume(4, 0, 9500);
    f.tick(10000, 10);
    client.onV1RequestNotProcessed(PACKET_ID_REQ_WRITE_VOLUME, client.noteV1NotificationIngress());
    TEST_ASSERT_TRUE(client.volumeWriteRejected(client.volumeWriteRevision()));
    client.onV1DisplayFlowControl(false);
    command.setWriteValueResult(false);
    f.tick(10074, 10);
    TEST_ASSERT_EQUAL_UINT32(1, command.writeValueCalls());
    f.tick(10075, 10);
    TEST_ASSERT_EQUAL_UINT32(2, command.writeValueCalls());
    command.setWriteValueResult(true);
    f.tick(10150, 10);
    TEST_ASSERT_EQUAL_UINT32(3, command.writeValueCalls());
}

void test_phone_can_take_over_during_a_volume_read_without_link_loss() {
    for (bool completed : {false, true}) {
        setUp();
        SpeedTransport f;
        f.volume(6, 2, 10000);
        f.tick(10000, 20);
        f.finishWorker(10001);
        f.allVolume(0, 2, 6, 2, 10050);
        f.tick(10075, 20);
        f.tick(12000, 35);
        auto& client = f.transport.client;
        TEST_ASSERT_TRUE(client.commandInFlight(V1CommandOwner::SpeedVolume));
        if (completed) f.finishWorker(12001);
        client.setProxyClientConnected(true);
        f.tick(12010, 35);
        if (!completed) completePendingTask();
        f.allVolume(0, 2, 6, 2, 12020);
        f.tick(12020, 35);
        TEST_ASSERT_FALSE(client.commandInFlight(V1CommandOwner::SpeedVolume));
        TEST_ASSERT_TRUE(client.isConnected());
        TEST_ASSERT_EQUAL_UINT32(completed ? 2 : 1, f.transport.command.writeValueCalls());
    }
}

void test_reentry_collects_restore_worker_before_handling_late_panel() {
    SpeedTransport f;
    f.initialRestore();
    f.tick(13490, 30);
    f.finishWorker(13491);
    f.tick(13500, 10);
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
    f.allVolume(0, 2, 6, 2, 13510);
    f.tick(13510, 10);
    f.volume(6, 2, 13520);
    f.tick(13520, 10);
    TEST_ASSERT_TRUE(f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
    f.finishWorker(13521);
    f.allVolume(0, 2, 6, 2, 13540);
    f.tick(13600, 10);
    assertTemporaryVolume(f.transport.command, 5, 0, 2);
    f.releaseSpeed(15500, 30, 6, 2, 5);
    f.finishWorker(15501);
    f.tick(15575, 30);
    assertTemporaryVolume(f.transport.command, 7, 6, 2);
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
}

void test_immediate_speed_restore_waits_for_feedback_but_retries_loss() {
    for (uint8_t reported : {4, 6, 0}) {
        setUp();
        SpeedTransport f;
        beginImmediateSpeedRestore(f);
        f.tick(12075, 34);
        f.allVolume(reported, 0, reported == 6 ? 6 : 4, 0, 12087);
        f.tick(12087, 34);
        f.tick(12099, 34);
        assertTemporaryVolume(f.transport.command, 3, 4, 0);
        f.tick(12100, 34);
        assertTemporaryVolume(f.transport.command, reported == 0 ? 4 : 3, 4, 0);
        TEST_ASSERT_EQUAL(reported != 0, f.quiet.canApplyAutoPushVolumeExactly());
        TEST_ASSERT_EQUAL(reported == 6, f.quiet.hasDriverVolume());
        if (reported == 0) {
            f.volume(4, 0, 12140);
            f.tick(12140, 34);
        }
        f.tick(12300, 34);
        assertTemporaryVolume(f.transport.command, reported == 0 ? 4 : 3, 4, 0);
        TEST_ASSERT_TRUE(f.quiet.canApplyAutoPushVolumeExactly());
        TEST_ASSERT_TRUE(f.transport.client.isConnected());
    }
}

void test_immediate_restore_rejection_and_failed_retry_keep_original_cadence() {
    SpeedTransport f;
    beginImmediateSpeedRestore(f);
    auto& client = f.transport.client;
    client.onV1RequestNotProcessed(PACKET_ID_REQ_WRITE_VOLUME, client.noteV1NotificationIngress());
    TEST_ASSERT_TRUE(client.volumeWriteRejected(client.volumeWriteRevision()));
    client.onV1DisplayFlowControl(false); // A clean display lifts protocol holdoff.
    f.transport.command.setWriteValueResult(false);
    f.tick(12074, 34);
    assertTemporaryVolume(f.transport.command, 3, 4, 0);
    f.tick(12075, 34);
    assertTemporaryVolume(f.transport.command, 4, 4, 0);
    f.transport.command.setWriteValueResult(true);
    f.tick(12150, 34);
    assertTemporaryVolume(f.transport.command, 5, 4, 0);
}

void test_restore_echo_before_retry_keeps_connection() {
    SpeedTransport f;
    f.initialRestore();
    f.volume(6,2,12090);
    f.tick(12090,30);
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
    TEST_ASSERT_TRUE(f.quiet.canApplyAutoPushVolumeExactly());
}
void test_restore_echo_after_retry_harvest_keeps_connection() {
    SpeedTransport f;
    f.initialRestore();
    f.tick(12150,30);
    f.finishWorker(12151);
    f.tick(12225,30);
    f.volume(6,2,12240);
    f.tick(12240,30);
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
    TEST_ASSERT_TRUE(f.quiet.canApplyAutoPushVolumeExactly());
}
void test_first_restore_echo_before_ack_harvest_keeps_connection() {
    SpeedTransport f;
    f.volume(6,2,10000);
    f.tick(10000,20);
    f.finishWorker(10001);
    f.allVolume(0, 2, 6, 2, 10050);
    f.tick(10075,20);
    f.releaseSpeed(12000, 30, 6, 2, 1);
    f.finishWorker(12001);
    f.volume(6,2,12010);
    f.tick(12010,30);
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
    TEST_ASSERT_TRUE(f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
    f.tick(12075,30);
    f.tick(12076,30);
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
    TEST_ASSERT_TRUE(f.quiet.canApplyAutoPushVolumeExactly());
    assertTemporaryVolume(f.transport.command, 3, 6, 2);
}
enum class RetryState { Pending, Running, Completed };
void assertOverlappingEcho(RetryState state) {
    SpeedTransport f;
    f.initialRestore();
    HeldCommand held(f.transport.command);
    f.tick(12150,30);
    TEST_ASSERT_TRUE(f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
    bool started = true;
    if (state == RetryState::Running) started = held.start();
    if (state == RetryState::Completed) { held.release(); f.finishWorker(12151); }
    f.volume(6,2,12160);
    f.tick(12160,30);
    const bool connectedAtEcho = f.transport.client.isConnected();
    const uint32_t sessionAtEcho = f.transport.client.sessionGeneration();
    // Release before any assertion: Unity longjmp must never strand a worker.
    held.release();
    TEST_ASSERT_TRUE(started);
    printf("RETRY=%u CONNECTED=%d SESSION=%u BLE_STATE=%u WRITES=%u\n", (unsigned)state,
        connectedAtEcho,sessionAtEcho,(unsigned)f.transport.client.getBLEState(),
        (unsigned)f.transport.command.writeValueCalls());
    TEST_ASSERT_TRUE_MESSAGE(connectedAtEcho, "Canonical confirmation of successful same-target restoration disconnected detector");
    TEST_ASSERT_EQUAL_UINT32(1, sessionAtEcho);
    TEST_ASSERT_TRUE(f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
    TEST_ASSERT_FALSE(f.quiet.canApplyAutoPushVolumeExactly());
    if (state == RetryState::Pending) f.finishWorker(12161);
    f.tick(12225,30); // Harvest the exact admitted retry.
    f.tick(12226,30); // Then retire the confirmed restore obligation.
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
    TEST_ASSERT_TRUE(f.quiet.canApplyAutoPushVolumeExactly());
    assertTemporaryVolume(f.transport.command, 4, 6, 2);
    f.tick(12400,30);
    assertTemporaryVolume(f.transport.command, 4, 6, 2);
    V1BLEClient::CommandScope next(f.transport.client,V1CommandOwner::AutoPush);
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.transport.client.requestAllVolumeResult());
    f.finishWorker(12401);
    TEST_ASSERT_EQUAL(SendResult::SENT, f.transport.client.requestAllVolumeResult());
}
void test_target_echo_with_pending_identical_retry_keeps_connection() { assertOverlappingEcho(RetryState::Pending); }
void test_target_echo_with_running_identical_retry_keeps_connection() { assertOverlappingEcho(RetryState::Running); }
void test_target_echo_with_completed_identical_retry_keeps_connection() { assertOverlappingEcho(RetryState::Completed); }
void test_second_volume_reply_distinguishes_saved_zero_from_a_temporary_reduction() {
    for (bool ack : {false, true}) {
        for (bool savedZero : {false, true}) {
            setUp();
            SpeedTransport f;
            auto& wire = f.transport.command;
            wire.setCanWrite(ack);
            wire.setCanWriteNoResponse(!ack);
            f.volume(6, 2, 10000);
            f.tick(10000, 10);
            if (ack) f.finishWorker(10001);
            assertTemporaryVolume(wire, 1, 0, 2);
            f.allVolume(0, 2, 6, 2, 10055);
            f.tick(10100, 10);
            f.tick(12000, 60);
            if (ack) f.finishWorker(12001);
            f.tick(12010, 60);
            assertVolumeRead(wire, 2);
            f.tick(12510, 60);
            if (ack) f.finishWorker(12511);
            f.tick(12520, 60);
            assertVolumeRead(wire, 3);

            // Both requests can receive replies. The current pair stays at the
            // reduced level, but the second reply can report a new saved choice.
            f.allVolume(0, 2, 6, 2, 12530);
            f.tick(12530, 60);
            if (ack) f.finishWorker(12531);
            assertTemporaryVolume(wire, 4, 6, 2);
            f.allVolume(0, 2, savedZero ? 0 : 6, 2, 12560);
            f.tick(12560, 60);
            f.tick(12605, 60);
            f.tick(12680, 60);
            if (ack && !savedZero) f.finishWorker(12681);
            TEST_ASSERT_TRUE(f.transport.client.isConnected());
            TEST_ASSERT_EQUAL_UINT(savedZero ? 4 : 5, wire.writeValueCalls());
            TEST_ASSERT_EQUAL(savedZero, f.quiet.canApplyAutoPushVolumeExactly());
            TEST_ASSERT_EQUAL(ack && !savedZero, f.transport.client.commandInFlight(V1CommandOwner::SpeedVolume));
        }
    }
}

void test_new_manual_pair_still_cancels_pending_restore_retry() {
    SpeedTransport f;
    f.initialRestore();
    f.tick(12150,30);
    f.volume(3,4,12160);
    f.tick(12160,30);
    TEST_ASSERT_FALSE(f.transport.client.isConnected());
    TEST_ASSERT_EQUAL(BLEState::QUIESCING, f.transport.client.getBLEState());
    assertTemporaryVolume(f.transport.command, 3, 6, 2);
}
void test_same_target_confirmation_does_not_hide_blocked_retry_timeout() {
    SpeedTransport f;
    f.initialRestore();
    HeldCommand held(f.transport.command);
    f.tick(12150,30);
    const bool started=held.start();
    f.volume(6,2,12160);
    f.tick(12160,30);
    f.tick(13149,30);
    const bool connectedBeforeTimeout = f.transport.client.isConnected();
    f.tick(13150,30);
    const bool disconnected = !f.transport.client.isConnected();
    const auto state = f.transport.client.getBLEState();
    held.release();
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_TRUE(connectedBeforeTimeout);
    TEST_ASSERT_TRUE(disconnected);
    TEST_ASSERT_EQUAL(BLEState::QUIESCING, state);
}

// Exercise the other automatic audio owners against the same real transport.
// A receipt may precede a retry's start, arrive during its ACK wait, or arrive
// after its worker completed. In each case, the owner must still harvest it.
struct QuietPolicyTransport : SpeedTransport {
    void packet(uint8_t id, std::initializer_list<uint8_t> payload, uint32_t at) {
        mockMillis = at;
        std::vector<uint8_t> bytes{0xAA, 0xD8, 0xEA, id, static_cast<uint8_t>(payload.size() + 1)};
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        uint8_t sum = 0;
        for (uint8_t b : bytes) sum += b;
        bytes.push_back(sum);
        bytes.push_back(0xAB);
        TEST_ASSERT_TRUE(parser.parse(bytes.data(), bytes.size(), at, transport.client.noteV1NotificationIngress()));
        transport.client.noteProcessedV1Input(transport.client.latestV1NotificationIngressSequence());
    }
    void alert(bool live, uint32_t at, uint16_t frequency = 34700, uint8_t band = 0x22) {
        if (live) packet(0x43, {0x11, static_cast<uint8_t>(frequency >> 8), static_cast<uint8_t>(frequency),
                               0xAC, 0, band, 0x80}, at);
        else packet(0x43, {0, 0, 0, 0, 0, 0, 0}, at);
        TEST_ASSERT_EQUAL(live, parser.hasAlerts());
    }
    void displayMute(bool muted, uint32_t at, uint8_t bandImage = 0x04) {
        const uint8_t image = static_cast<uint8_t>(0x20 | bandImage);
        packet(0x31, {0x06, 0x06, 4, image, image, static_cast<uint8_t>(0x0C | (muted ? 1 : 0)), 1, 0x62}, at);
        TEST_ASSERT_EQUAL(muted, parser.getDisplayState().softMuted);
    }
    void fadeTick(uint32_t at) {
        mockMillis = at;
        transport.client.serviceCommandWrite();
        quiet.executeVolumeFade(at, &fade);
    }
    void boxTick(uint32_t at) {
        mockMillis = at;
        transport.client.serviceCommandWrite();
        quiet.processInTheBox(at);
    }
    void queueFade() {
        settings.settings.alertVolumeFadeEnabled = true;
        settings.settings.alertVolumeFadeDelaySec = 2;
        settings.settings.alertVolumeFadeVolume = 1;
        volume(6, 2, 10000);
        alert(true, 10000);
        fadeTick(10000);
        alert(true, 12000);
        fadeTick(12000);
        TEST_ASSERT_TRUE(transport.client.commandInFlight(V1CommandOwner::VolumeFade));
    }
    void beginFadeRestore(bool newThreat) {
        queueFade();
        finishWorker(12001);
        assertTemporaryVolume(transport.command, 1, 1, 2);
        allVolume(1, 2, 6, 2, 12050);
        fadeTick(12075);
        TEST_ASSERT_FALSE(transport.client.commandInFlight(V1CommandOwner::VolumeFade));
        alert(newThreat, 13920, 35500);
        fadeTick(13920);
        TEST_ASSERT_TRUE(transport.client.commandInFlight(V1CommandOwner::VolumeFade));
        finishWorker(13921);
        assertVolumeRead(transport.command, 2);
        fadeTick(13995);
        TEST_ASSERT_FALSE(transport.client.commandInFlight(V1CommandOwner::VolumeFade));
        assertVolumeRead(transport.command, 2);
        allVolume(1, 2, 6, 2, 13999);
        fadeTick(14000);
        TEST_ASSERT_TRUE(transport.client.commandInFlight(V1CommandOwner::VolumeFade));
        finishWorker(14001);
        fadeTick(14075);
        TEST_ASSERT_FALSE(transport.client.commandInFlight(V1CommandOwner::VolumeFade));
        TEST_ASSERT_TRUE(transport.client.isConnected());
        assertTemporaryVolume(transport.command, 3, 6, 2);
    }
    uint32_t beginBoxRetry(bool unmute) {
        V1InTheBoxSettings policy;
        policy.bands[2].muteOutside = true;
        quiet.setInTheBoxSettings(policy, 1);
        displayMute(false, 10000);
        alert(true, 10000, 24040, 0x24);
        boxTick(10000);
        finishWorker(10001);
        boxTick(10100);
        TEST_ASSERT_FALSE(transport.client.commandInFlight(V1CommandOwner::InTheBox));
        TEST_ASSERT_EQUAL_UINT8(0x34, transport.command.lastWriteValue()[3]);
        if (!unmute) return 10200;
        displayMute(true, 10110);
        boxTick(10110);
        alert(true, 10300, 24150, 0x24);
        boxTick(10300);
        finishWorker(10301);
        boxTick(10400);
        TEST_ASSERT_FALSE(transport.client.commandInFlight(V1CommandOwner::InTheBox));
        TEST_ASSERT_EQUAL_UINT8(0x35, transport.command.lastWriteValue()[3]);
        return 10500;
    }
    void assertNextOwnerCanSend(uint32_t at) {
        mockMillis = at;
        V1BLEClient::CommandScope scope(transport.client, V1CommandOwner::AutoPush);
        TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, transport.client.requestAllVolumeResult());
        finishWorker(at + 1);
        TEST_ASSERT_EQUAL(SendResult::SENT, transport.client.requestAllVolumeResult());
    }
};

void test_late_drop_confirmation_during_read_protects_driver_choice() {
    QuietPolicyTransport f;
    auto& client = f.transport.client;
    auto& wire = f.transport.command;
    f.volume(6, 2, 9990);
    f.tick(10000, 20);
    f.finishWorker(10001);
    assertTemporaryVolume(wire, 1, 0, 2);
    auto lost = [&](uint32_t now) {
        mockMillis = now;
        client.serviceCommandWrite();
        f.speed.update(0, false, now);
        f.quiet.processSpeedVolume(now, f.speed, &f.fade);
    };
    lost(10030);
    f.finishWorker(10031);
    assertVolumeRead(wire, 2);
    lost(10040);
    // The panel confirms the reduction after the read has started.
    f.packet(0x31, {6, 6, 4, 0x22, 0x22, 12, 4, 2}, 10090);
    lost(10090);
    assertVolumeRead(wire, 2);
    // A different saved and current level now supersedes that reduction.
    f.volume(4, 1, 10150);
    lost(10150);
    TEST_ASSERT_TRUE(f.quiet.hasDriverVolume());
    f.tick(12000, 20);
    TEST_ASSERT_TRUE(client.isConnected());
    TEST_ASSERT_FALSE(client.commandInFlight(V1CommandOwner::SpeedVolume));
    assertVolumeRead(wire, 2);
}

// The reduction can reach the detector before its result or volume echo
// reaches the owner. Changing intent must not close the detector session.
void checkSupersededFade(RetryState state, bool clear, bool laser = false) {
    QuietPolicyTransport f;
    f.queueFade();
    auto& client = f.transport.client;
    auto& wire = f.transport.command;
    HeldCommand held(wire);
    if (state == RetryState::Running) TEST_ASSERT_TRUE(held.start());
    else held.release();
    if (state == RetryState::Completed) f.finishWorker(12001);
    if (laser) f.packet(0x31, {0x49,0x49,7,0x21,0x21,0x0C,4,0x62}, 12075);
    else f.alert(!clear, 12075, 35500);
    f.fadeTick(12075);
    const bool stayedConnected = client.isConnected();
    held.release();
    if (state == RetryState::Pending) completePendingTask();
    TEST_ASSERT_TRUE(stayedConnected);
    TEST_ASSERT_FALSE(held.expired());
    const unsigned reductions = state == RetryState::Pending ? 0 : 1;
    TEST_ASSERT_EQUAL_UINT32(reductions, wire.writeValueCalls());
    if (reductions) assertTemporaryVolume(wire, 1, 1, 2);
    // Allow a worker already in writeValue to finish before restoring.
    if (state != RetryState::Completed) f.fadeTick(12150);
    TEST_ASSERT_TRUE(client.commandInFlight(V1CommandOwner::VolumeFade));
    f.finishWorker(12151);
    assertVolumeRead(wire, reductions + 1);
    // A withdrawn queued fade never lowered current. A sent fade did.
    f.allVolume(reductions ? 1 : 6, 2, 6, 2, 12155);
    f.fadeTick(12156);
    TEST_ASSERT_TRUE(client.commandInFlight(V1CommandOwner::VolumeFade));
    f.finishWorker(12157);
    assertTemporaryVolume(wire, reductions + 2, 6, 2);
    f.volume(6, 2, 12160);
    f.fadeTick(12231);
    f.fadeTick(12232);
    f.fadeTick(13250);
    assertTemporaryVolume(wire, reductions + 2, 6, 2);
    TEST_ASSERT_TRUE(client.isConnected());
    TEST_ASSERT_EQUAL_UINT32(1, client.sessionGeneration());
    TEST_ASSERT_FALSE(client.commandInFlight(V1CommandOwner::VolumeFade));
    f.assertNextOwnerCanSend(13260);
}
void test_new_priority_with_completed_fade() { checkSupersededFade(RetryState::Completed, false); }
void test_laser_with_running_fade() { checkSupersededFade(RetryState::Running, false, true); }
void test_clear_with_queued_fade() { checkSupersededFade(RetryState::Pending, true); }

void assertFadeConfirmationOverlap(bool newThreat, RetryState state) {
    QuietPolicyTransport f;
    f.beginFadeRestore(newThreat);
    HeldCommand held(f.transport.command);
    f.fadeTick(14150);
    TEST_ASSERT_TRUE(f.transport.client.commandInFlight(V1CommandOwner::VolumeFade));
    bool started = true;
    if (state == RetryState::Running) started = held.start();
    if (state == RetryState::Completed) { held.release(); f.finishWorker(14151); }
    f.volume(6, 2, 14160);
    f.fadeTick(14160);
    const bool connectedAtEcho = f.transport.client.isConnected();
    held.release();
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_TRUE_MESSAGE(connectedAtEcho, "Fade restore confirmation disconnected the detector");
    if (state == RetryState::Pending) f.finishWorker(14161);
    f.fadeTick(14225);
    f.fadeTick(14226);
    f.fadeTick(15150);
    TEST_ASSERT_TRUE_MESSAGE(f.transport.client.isConnected(), "Fade abandoned its identical retry until timeout");
    TEST_ASSERT_EQUAL_UINT32(1, f.transport.client.sessionGeneration());
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::VolumeFade));
    assertTemporaryVolume(f.transport.command, 4, 6, 2);
    f.assertNextOwnerCanSend(15160);
}
void test_fade_clear_confirmation_with_pending_retry() { assertFadeConfirmationOverlap(false, RetryState::Pending); }
void test_fade_clear_confirmation_with_running_retry() { assertFadeConfirmationOverlap(false, RetryState::Running); }
void test_fade_clear_confirmation_with_completed_retry() { assertFadeConfirmationOverlap(false, RetryState::Completed); }
void test_fade_new_threat_confirmation_with_pending_retry() { assertFadeConfirmationOverlap(true, RetryState::Pending); }
void test_fade_new_threat_confirmation_with_running_retry() { assertFadeConfirmationOverlap(true, RetryState::Running); }
void test_fade_new_threat_confirmation_with_completed_retry() { assertFadeConfirmationOverlap(true, RetryState::Completed); }
void test_fade_confirmation_without_overlap() {
    QuietPolicyTransport f;
    f.beginFadeRestore(false);
    f.volume(6, 2, 14090);
    f.fadeTick(14090);
    f.fadeTick(15150);
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::VolumeFade));
    assertTemporaryVolume(f.transport.command, 3, 6, 2);
    f.assertNextOwnerCanSend(15160);
}

void assertBoxConfirmationOverlap(bool unmute, RetryState state) {
    QuietPolicyTransport f;
    const uint32_t retryAt = f.beginBoxRetry(unmute);
    HeldCommand held(f.transport.command);
    f.boxTick(retryAt);
    TEST_ASSERT_TRUE(f.transport.client.commandInFlight(V1CommandOwner::InTheBox));
    bool started = true;
    if (state == RetryState::Running) started = held.start();
    if (state == RetryState::Completed) { held.release(); f.finishWorker(retryAt + 1); }
    f.displayMute(!unmute, retryAt + 10);
    f.boxTick(retryAt + 10);
    const bool connectedAtEcho = f.transport.client.isConnected();
    held.release();
    TEST_ASSERT_TRUE(started);
    TEST_ASSERT_TRUE_MESSAGE(connectedAtEcho, "Box confirmation disconnected the detector");
    if (state == RetryState::Pending) f.finishWorker(retryAt + 11);
    f.boxTick(retryAt + 100);
    // The normal display stream continues after the retry's actual wire boundary.
    f.displayMute(!unmute, retryAt + 110);
    f.boxTick(retryAt + 110);
    f.boxTick(retryAt + 1000);
    TEST_ASSERT_TRUE_MESSAGE(f.transport.client.isConnected(), "Box policy abandoned its identical retry until timeout");
    TEST_ASSERT_EQUAL_UINT32(1, f.transport.client.sessionGeneration());
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::InTheBox));
    TEST_ASSERT_EQUAL_UINT32(unmute ? 3 : 2, f.transport.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8(unmute ? 0x35 : 0x34, f.transport.command.lastWriteValue()[3]);
    f.assertNextOwnerCanSend(retryAt + 1010);
}
void test_box_mute_confirmation_with_pending_retry() { assertBoxConfirmationOverlap(false, RetryState::Pending); }
void test_box_mute_confirmation_with_running_retry() { assertBoxConfirmationOverlap(false, RetryState::Running); }
void test_box_mute_confirmation_with_completed_retry() { assertBoxConfirmationOverlap(false, RetryState::Completed); }
void test_box_unmute_confirmation_with_pending_retry() { assertBoxConfirmationOverlap(true, RetryState::Pending); }
void test_box_unmute_confirmation_with_running_retry() { assertBoxConfirmationOverlap(true, RetryState::Running); }
void test_box_unmute_confirmation_with_completed_retry() { assertBoxConfirmationOverlap(true, RetryState::Completed); }
void test_box_confirmation_without_overlap() {
    QuietPolicyTransport f;
    f.beginBoxRetry(false);
    f.displayMute(true, 10110);
    f.boxTick(10110);
    f.boxTick(11100);
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::InTheBox));
    TEST_ASSERT_EQUAL_UINT32(1, f.transport.command.writeValueCalls());
    f.assertNextOwnerCanSend(11110);
}

void test_contradicted_box_table_cannot_admit_mute_until_matching_detail() {
    QuietPolicyTransport f;
    V1InTheBoxSettings policy;
    policy.bands[2].muteOutside = true;
    f.quiet.setInTheBoxSettings(policy, 1);
    f.displayMute(false, 10000);
    f.alert(true, 10010, 24040, 0x24);
    f.displayMute(false, 10020, 0x02); // The Ka lamp excludes the earlier K row.
    TEST_ASSERT_FALSE(f.parser.canPresentRadarTable());
    f.boxTick(10020);
    TEST_ASSERT_FALSE(f.transport.client.commandInFlight(V1CommandOwner::InTheBox));
    TEST_ASSERT_EQUAL_UINT32(0, f.transport.command.writeValueCalls());

    f.displayMute(false, 10030);
    f.alert(true, 10040, 24040, 0x24);
    TEST_ASSERT_TRUE(f.parser.canPresentRadarTable());
    f.boxTick(10040);
    f.finishWorker(10041);
    TEST_ASSERT_EQUAL_UINT32(1, f.transport.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8(0x34, f.transport.command.lastWriteValue()[3]);
}

void test_contradicted_box_table_releases_confirmed_owned_mute() {
    QuietPolicyTransport f;
    f.beginBoxRetry(false);
    f.displayMute(true, 10110);
    f.boxTick(10110);
    TEST_ASSERT_TRUE(f.quiet.inTheBoxMuteActive());
    TEST_ASSERT_EQUAL_UINT32(1, f.transport.command.writeValueCalls());

    f.displayMute(true, 10120, 0x02);
    TEST_ASSERT_FALSE(f.parser.canPresentRadarTable());
    f.boxTick(10120);
    TEST_ASSERT_TRUE(f.transport.client.commandInFlight(V1CommandOwner::InTheBox));
    f.finishWorker(10121);
    TEST_ASSERT_EQUAL_UINT32(2, f.transport.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8(0x35, f.transport.command.lastWriteValue()[3]);

    f.boxTick(10220);
    f.displayMute(false, 10230, 0x02);
    f.boxTick(10230);
    TEST_ASSERT_FALSE(f.quiet.inTheBoxMuteActive());
    TEST_ASSERT_TRUE(f.transport.client.isConnected());
}

namespace {
// Real callback -> indexed/short queue -> parser -> quiet policy -> command
// worker. Only the clock, RTOS and NimBLE characteristic are substitutes.
std::vector<uint8_t> lossFrame(uint8_t id, std::initializer_list<uint8_t> payload) {
    std::vector<uint8_t> bytes{0xAA, 0xD8, 0xEA, id, static_cast<uint8_t>(payload.size() + 1)};
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    uint8_t sum = 0;
    for (auto byte : bytes) sum = static_cast<uint8_t>(sum + byte);
    bytes.push_back(sum);
    bytes.push_back(0xAB);
    return bytes;
}
static void adjustmentPanel(SpeedTransport& f, uint8_t glyph, uint8_t level, uint32_t at) {
    auto& client = f.transport.client;
    if (!f.parser.getDisplayState().hasV1Version) {
        uint8_t version[] = {0xAA, 0xD6, 0xEA, 2, 8, 'V', '4', '.', '1', '0', '3', '9', 0xF9, 0xAB};
        TEST_ASSERT_TRUE(f.parser.parse(version, sizeof(version), at, client.noteV1NotificationIngress()));
    }
    auto p = lossFrame(PACKET_ID_DISPLAY_DATA,
                       {glyph, glyph, 0, 0, 0, static_cast<uint8_t>(glyph == 0x18 ? 0x0C : 0x8C),
                        0xC8, static_cast<uint8_t>(level << 4)});
    TEST_ASSERT_TRUE(f.parser.parse(p.data(), p.size(), at, client.noteV1NotificationIngress()));
    client.noteProcessedV1Input(client.latestV1NotificationIngressSequence());
}

void test_speed_release_rechecks_saved_volume_when_button_overlaps_read() {
    for (unsigned timing = 0; timing < 4; ++timing) {
        const bool savedZero = timing & 1;
        setUp();
        SpeedTransport f;
        auto& wire = f.transport.command;
        wire.setCanWrite(false);
        wire.setCanWriteNoResponse(true);
        f.volume(1, 0, 9500);
        f.tick(10000, 10);
        adjustmentPanel(f, 0x18, 0, 10100);
        f.tick(10100, 10);
        if (timing >= 2) adjustmentPanel(f, 0x3F, 0, 11990);
        f.tick(12000, 60);
        assertVolumeRead(wire, 2);
        // A numeric zero is visible before the original read is processed.
        // Its volume field alone looks just like the temporary reduction.
        if (timing < 2) adjustmentPanel(f, 0x3F, 0, 12065);
        f.allVolume(0, 0, 1, 0, 12100);
        f.tick(12100, 60);
        assertVolumeRead(wire, 2);
        adjustmentPanel(f, 0x18, 0, 14200);
        f.tick(14200, 60);
        assertVolumeRead(wire, 3);
        f.allVolume(0, 0, savedZero ? 0 : 1, 0, 14300);
        f.tick(14300, 60);
        if (savedZero) {
            assertVolumeRead(wire, 3);
            TEST_ASSERT_TRUE(f.quiet.hasDriverVolume());
        } else {
            assertTemporaryVolume(wire, 4, 1, 0);
        }
    }
}


void test_button_during_speed_write_reconciles_only_confirmed_saved_zero() {
    for (unsigned scenario = 0; scenario < 6; ++scenario) {
        setUp();
        SpeedTransport f;
        beginImmediateSpeedRestore(f);
        auto& wire = f.transport.command;
        adjustmentPanel(f, 0x3F, 0, 12060);
        f.tick(12060, 60);
        adjustmentPanel(f, 0x66, 4, 12180);
        f.tick(12180, 60);
        f.tick(12500, 60);
        assertVolumeRead(wire, 4);
        // The write might have crossed a physical selection. Only undo our
        // exact temporary pair when the detector has actually saved zero.
        if (scenario == 0) f.allVolume(4, 0, 0, 0, 12560);
        if (scenario == 1) f.volume(4, 0, 12560);
        if (scenario == 2) f.volume(2, 0, 12560);
        if (scenario == 3) {
            f.allVolume(4, 0, 0, 0, 12560);
            adjustmentPanel(f, 0x5B, 2, 12565);
        }
        if (scenario == 4) {
            f.allVolume(4, 0, 0, 0, 12560);
            f.transport.client.setProxyClientConnected(true);
        }
        if (scenario == 5) f.allVolume(4, 0, 0, 2, 12560);
        f.tick(12570, 60);
        if (scenario == 0) {
            assertTemporaryVolume(wire, 5, 0, 0);
            f.volume(0, 0, 12620);
            f.tick(12620, 60);
            f.tick(13000, 60);
            assertTemporaryVolume(wire, 5, 0, 0);
        } else {
            assertVolumeRead(wire, 4);
        }
    }
}

void test_speed_restore_rechecks_a_reduced_panel_before_retrying() {
    for (unsigned scenario = 0; scenario < 5; ++scenario) {
        setUp();
        SpeedTransport f;
        beginImmediateSpeedRestore(f);
        auto& client = f.transport.client;
        auto& wire = f.transport.command;
        auto panel = [&](uint8_t main, uint32_t at) {
            auto p = lossFrame(PACKET_ID_DISPLAY_DATA,
                               {0x18, 0x18, 0, 0, 0, 0x0C, 0xC8, static_cast<uint8_t>(main << 4)});
            TEST_ASSERT_TRUE(f.parser.parse(p.data(), p.size(), at, client.noteV1NotificationIngress()));
            client.noteProcessedV1Input(client.latestV1NotificationIngressSequence());
        };
        panel(0, 12060);
        f.tick(12100, 34);
        assertTemporaryVolume(wire, 3, 4, 0);
        if (scenario == 0) {
            // Normal delayed confirmation, followed by a driver decrease.
            panel(4, 12180);
            f.tick(12180, 34);
            panel(0, 12240);
            f.tick(12240, 34);
            f.tick(12800, 34);
            assertTemporaryVolume(wire, 3, 4, 0);
            TEST_ASSERT_TRUE(f.quiet.hasDriverVolume());
            continue;
        }
        if (scenario == 1) {
            // Both updates arrive before a single policy pass.
            panel(4, 12180);
            panel(0, 12181);
        }
        f.tick(12299, 34);
        assertTemporaryVolume(wire, 3, 4, 0);
        f.tick(12300, 34);
        assertVolumeRead(wire, 4);
        if (scenario == 4) {
            f.tick(12800, 34);
            assertVolumeRead(wire, 5);
            continue;
        }
        if (scenario == 1) f.volume(0, 0, 12360);
        if (scenario == 2) f.volume(4, 0, 12360);
        if (scenario == 3) f.allVolume(0, 0, 4, 0, 12360);
        f.tick(12360, 34);
        if (scenario == 3) {
            // Only the still-temporary reduction permits a second write.
            assertTemporaryVolume(wire, 5, 4, 0);
            f.volume(4, 0, 12420);
            f.tick(12420, 34);
        } else {
            assertVolumeRead(wire, 4);
        }
        TEST_ASSERT_EQUAL(scenario == 1, f.quiet.hasDriverVolume());
        TEST_ASSERT_TRUE(f.quiet.canApplyAutoPushVolumeExactly());
        TEST_ASSERT_TRUE(client.isConnected());
    }
}

std::vector<uint8_t> lossDisplay() {
    return lossFrame(0x31, {0x06, 0x06, 1, 0x24, 0x24, 0x0C, 0x04, 0x53});
}
std::vector<uint8_t> lossAlert(uint16_t frequency, uint8_t row = 0x11) {
    return lossFrame(0x43, {row, static_cast<uint8_t>(frequency >> 8),
        static_cast<uint8_t>(frequency), 0x90, 0, 0x24, 0x80});
}
struct LossTransport {
    CommandFixture wire;
    NimBLERemoteCharacteristic indexed{V1_DISPLAY_DATA_LONG_UUID};
    PacketParser parser;
    BleQueueModule queue;
    QuietCoordinatorModule quiet;
    bool admitted = false;
    uint32_t policyAt = 0;
    LossTransport() {
        HealthCounters::reset();
        TEST_ASSERT_TRUE(queue.begin(&wire.client, &parser, nullptr, nullptr));
        queue.openSession(1);
        wire.client.notifyShortChar_.store(&wire.display);
        wire.client.notifyShortCharId_.store(0xB2CE);
        wire.client.notifyLongChar_.store(&indexed);
        wire.client.notifyLongCharId_.store(0xB4E0);
        notificationSink = [this](const uint8_t* bytes, size_t length, uint16_t characteristic,
                                  uint32_t generation, uint32_t at, uint32_t ingress) {
            admitted = queue.tryOnNotify(bytes, length, characteristic, generation, at, ingress);
        };
        quiet.begin(&wire.client, &parser);
        V1InTheBoxSettings settings;
        settings.bands[2].muteOutside = true;
        quiet.setInTheBoxSettings(settings, 1);
        notify(lossDisplay(), 100, false);
        queue.process();
        notify(lossAlert(24040), 130);
        queue.process();
        TEST_ASSERT_TRUE(parser.displayOnObservation().available);
        TEST_ASSERT_EQUAL_UINT32(1, parser.getAlertCount());
    }
    ~LossTransport() { notificationSink = nullptr; queue.end(); }
    void notify(std::vector<uint8_t> bytes, uint32_t at, bool longChannel = true) {
        mockMillis = at;
        if (longChannel) bytes.insert(bytes.begin(), 0x11);
        V1BLEClient::notifyCallback(longChannel ? &indexed : &wire.display, bytes.data(), bytes.size(), true);
    }
    void overflow(uint32_t cadence = 100) {
        for (unsigned i = 0; i < 12; ++i) {
            notify(lossDisplay(), 1000 + cadence * i, false);
            TEST_ASSERT_TRUE(admitted);
            notify(lossAlert(24040), 1000 + std::min(30u, cadence / 2) + cadence * i);
            TEST_ASSERT_TRUE(admitted);
        }
        policyAt = 1000 + cadence * 12 + 1;
        notify(lossAlert(24150), policyAt - 1);
        TEST_ASSERT_FALSE(admitted);
        TEST_ASSERT_EQUAL_UINT32(1, HealthCounters::inputDrops());
    }
    void drain(uint32_t at) {
        mockMillis = at;
        for (unsigned i = 0; i < 32; ++i) queue.process();
    }
    void tick(uint32_t at) {
        mockMillis = at;
        queue.process();
        quiet.processInTheBox(at);
        completePendingTask();
        if (queue.isBackpressured()) queue.process();
    }
};
}

void test_fade_restore_echo_waits_for_the_panel_or_knob() {
    for (uint32_t delay : {77u, 150u}) {
        for (uint8_t level : {6, 5, 1}) {
            setUp();
            LossTransport f;
            f.wire.client.onV1FirmwareVersionReceived(41039);
            auto& command = f.wire.command;
            command.setCanWrite(false);
            command.setCanWriteNoResponse(true);
            SettingsManager settings;
            settings.settings.alertVolumeFadeEnabled = true;
            settings.settings.alertVolumeFadeDelaySec = 1;
            settings.settings.alertVolumeFadeVolume = 1;
            VolumeFadeModule fade;
            fade.begin(&settings);
            const auto receive = [&](const std::vector<uint8_t>& bytes, uint32_t at) {
                f.notify(bytes, at, false);
                TEST_ASSERT_TRUE(f.admitted);
                f.queue.process();
                if (f.queue.consumeParsedFlag() || f.quiet.fadeNeedsServiceWithoutPacket(at, fade))
                    f.quiet.executeVolumeFade(at, &fade);
            };
            receive(allVolumeReply(6, 2, 6, 2), 140);
            receive(lossAlert(24040), 1140);
            assertTemporaryVolume(command, 1, 1, 2);
            receive(allVolumeReply(1, 2, 6, 2), 1200);
            receive(lossFrame(0x43, {0, 0, 0, 0, 0, 0, 0}), 1300);
            assertVolumeRead(command, 2);
            receive(allVolumeReply(1, 2, 6, 2), 1360);
            assertTemporaryVolume(command, 3, 6, 2);
            receive(lossFrame(0x31, {0x18, 0x18, 0, 0, 0, 0x8C, 0xC8, 0x12}), 1361);

            // The write echo and the panel arrive on separate loop iterations.
            receive(command.lastWriteValue(), 1360 + delay);
            assertTemporaryVolume(command, 3, 6, 2);
            TEST_ASSERT_FALSE(f.quiet.canApplyAutoPushVolumeExactly());
            receive(lossFrame(0x31, {0x18, 0x18, 0, 0, 0, 0x8C, 0xC8,
                                     static_cast<uint8_t>((level << 4) | 2)}), 1361 + delay);
            // Retry only if the panel still reports the reduced level.
            assertTemporaryVolume(command, level == 1 ? 4 : 3, 6, 2);
            TEST_ASSERT_EQUAL(level == 5, f.quiet.hasDriverVolume());
            TEST_ASSERT_EQUAL(level != 1, f.quiet.canApplyAutoPushVolumeExactly());
        }
    }
}

void test_fade_waits_for_notifications_received_since_the_last_queue_drain() {
    for (bool acknowledged : {false, true}) {
        for (bool clear : {false, true}) {
            setUp();
            LossTransport f;
            f.wire.client.onV1FirmwareVersionReceived(41039);
            f.wire.command.setCanWrite(acknowledged);
            f.wire.command.setCanWriteNoResponse(!acknowledged);
            SettingsManager settings;
            settings.settings.alertVolumeFadeEnabled = true;
            settings.settings.alertVolumeFadeDelaySec = 1;
            settings.settings.alertVolumeFadeVolume = 1;
            VolumeFadeModule fade;
            fade.begin(&settings);
            f.quiet.executeVolumeFade(130, &fade);
            f.notify(lossAlert(24040), 1130);
            f.queue.process();
            // The callback runs after the drain, before policy admits a write.
            f.notify(clear ? lossFrame(0x43, {0,0,0,0,0,0,0}) : lossAlert(24040), 1131);
            TEST_ASSERT_TRUE(f.admitted);
            f.quiet.executeVolumeFade(1131, &fade);
            completePendingTask();
            TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
            f.drain(1160);
            f.quiet.executeVolumeFade(1160, &fade);
            completePendingTask();
            if (clear) {
                assertVolumeRead(f.wire.command, 1);
                f.notify(allVolumeReply(5, 3, 5, 3), 1170, false);
                TEST_ASSERT_TRUE(f.admitted);
                f.drain(1170);
                f.quiet.executeVolumeFade(1170, &fade);
                completePendingTask();
            }
            // lossDisplay advertises main 5 and muted 3.
            assertTemporaryVolume(f.wire.command, clear ? 2 : 1, clear ? 5 : 1, 3);
            TEST_ASSERT_TRUE(f.wire.client.isConnected());
        }
    }
}

void test_queued_fade_rechecks_alert_input_before_the_write() {
    enum Change { Clear, Mute, Loss, Expired, Refresh };
    for (Change change : {Clear, Mute, Loss, Expired, Refresh}) {
        setUp();
        LossTransport f;
        f.wire.client.onV1FirmwareVersionReceived(41039);
        SettingsManager settings;
        settings.settings.alertVolumeFadeEnabled = true;
        settings.settings.alertVolumeFadeDelaySec = 1;
        settings.settings.alertVolumeFadeVolume = 1;
        VolumeFadeModule fade;
        fade.begin(&settings);
        f.quiet.executeVolumeFade(130, &fade);
        f.notify(change == Expired ? lossDisplay() : lossAlert(24040), 1130);
        f.queue.process();
        f.quiet.executeVolumeFade(1130, &fade);
        auto& client = f.wire.client;
        TEST_ASSERT_TRUE(client.commandInFlight(V1CommandOwner::VolumeFade));
        if (change == Clear) {
            f.notify(lossFrame(0x43, {0,0,0,0,0,0,0}), 1131);
        } else if (change == Mute) {
            f.notify(lossFrame(0x31, {6,6,1,0x24,0x24,0x0D,4,0x53}), 1131, false);
        } else if (change == Loss) {
            client.noteV1NotificationLoss(1, client.latestV1NotificationIngressSequence());
        } else if (change == Expired) {
            mockMillis = 1631; // Last table at 130, admitted at 1130, still inside the command timeout.
        } else {
            f.notify(lossAlert(24040), 1131);
        }
        completePendingTask(); // Before the next queue drain or policy pass.
        client.serviceCommandWrite();
        TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
        TEST_ASSERT_FALSE(client.commandInFlight(V1CommandOwner::VolumeFade));
        TEST_ASSERT_TRUE(client.isConnected());
        if (change == Refresh) {
            // An unchanged report permits a fresh attempt after parsing.
            f.drain(1160);
            f.quiet.executeVolumeFade(1160, &fade);
            completePendingTask();
            TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
            TEST_ASSERT_EQUAL_UINT8(1, f.wire.command.lastWriteValue()[5]);
        }
    }
}

void test_pending_ack_write_obeys_newly_parsed_flow_control() {
    uint32_t writes[2] = {};
    for (unsigned mode = 0; mode < 2; ++mode) {
        LossTransport f;
        V1BLEClient::CommandScope scope(f.wire.client, V1CommandOwner::VolumeFade);
        TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setVolumeResult(7, 2));
        TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());

        // The admitted task has not run yet. A newer canonical notification
        // reaches the real callback, queue and parser before its wire write.
        if (mode == 0) {
            f.notify(lossFrame(PACKET_ID_DISPLAY_DATA,
                {0x06, 0x06, 1, 0x24, 0x24, 0x0E, 0x04, 0x53}), 150, false);
        } else {
            f.notify(lossFrame(PACKET_ID_INF_V1_BUSY, {PACKET_ID_REQ_WRITE_VOLUME}), 150, false);
        }
        TEST_ASSERT_TRUE(f.admitted);
        f.queue.process();
        TEST_ASSERT_TRUE(f.wire.client.isV1RequestHeldOff(0xDA, PACKET_ID_REQ_WRITE_VOLUME));
        TEST_ASSERT_EQUAL(mode == 0, f.wire.client.isV1RequestHeldOff(0xDA, PACKET_ID_REQ_CURRENT_VOLUME));

        completePendingTask();
        writes[mode] = f.wire.command.writeValueCalls();
    }
    char detail[128];
    snprintf(detail, sizeof(detail),
        "Worker wrote after newer flow control: time-slice=%lu, Busy(0x39)=%lu",
        static_cast<unsigned long>(writes[0]), static_cast<unsigned long>(writes[1]));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(0, writes[0] + writes[1], detail);
}

void test_deferred_flow_control_releases_and_writes_once_without_unsent_receipt() {
    for (unsigned mode = 0; mode < 2; ++mode) {
        LossTransport f;
        V1BLEClient::CommandScope scope(f.wire.client, V1CommandOwner::VolumeFade);
        TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setVolumeResult(7, 2));
        if (mode == 0) {
            f.notify(lossFrame(PACKET_ID_DISPLAY_DATA,
                {0x06, 0x06, 1, 0x24, 0x24, 0x0E, 0x04, 0x53}), 150, false);
        } else {
            f.notify(lossFrame(PACKET_ID_INF_V1_BUSY, {PACKET_ID_REQ_WRITE_VOLUME}), 150, false);
        }
        f.queue.process();
        completePendingTask();
        f.wire.client.serviceCommandWrite();
        TEST_ASSERT_FALSE(f.wire.client.commandInFlight(V1CommandOwner::VolumeFade));
        TEST_ASSERT_TRUE(f.wire.client.isConnected());
        TEST_ASSERT_EQUAL_UINT32(0, f.wire.client.volumeWriteRevision());
        TEST_ASSERT_EQUAL_UINT32(0,
            f.wire.client.commandCompletedIngress_[static_cast<size_t>(V1CommandOwner::VolumeFade)]);
        TEST_ASSERT_EQUAL(SendResult::NOT_YET, f.wire.client.setVolumeResult(7, 2));
        TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());

        f.notify(lossDisplay(), 160, false);
        f.queue.process();
        if (mode == 1) {
            // Busy holds the listed ID through its first following display.
            TEST_ASSERT_EQUAL(SendResult::NOT_YET, f.wire.client.setVolumeResult(7, 2));
            f.notify(lossDisplay(), 170, false);
            f.queue.process();
        }
        TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setVolumeResult(7, 2));
        completePendingTask();
        TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT32(0, f.wire.client.volumeWriteRevision());
        TEST_ASSERT_EQUAL(SendResult::SENT, f.wire.client.setVolumeResult(7, 2));
        TEST_ASSERT_EQUAL_UINT32(1, f.wire.client.volumeWriteRevision());
        TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
        TEST_ASSERT_TRUE(f.wire.client.isConnected());
    }
}

void test_abandoned_deferred_write_releases_without_timeout_or_retiring_new_intent() {
    LossTransport f;
    {
        V1BLEClient::CommandScope scope(f.wire.client, V1CommandOwner::VolumeFade);
        TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setVolumeResult(7, 2));
    }
    f.notify(lossFrame(PACKET_ID_INF_V1_BUSY, {PACKET_ID_REQ_WRITE_VOLUME}), 150, false);
    f.queue.process();
    completePendingTask();
    mockMillis += 2000;
    f.wire.client.serviceCommandWrite();
    TEST_ASSERT_FALSE(f.wire.client.commandInFlight(V1CommandOwner::VolumeFade));
    TEST_ASSERT_EQUAL(BLEState::CONNECTED, f.wire.client.bleState_);
    TEST_ASSERT_TRUE(f.wire.client.isConnected());
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.client.volumeWriteRevision());

    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, sendMute(f.wire));
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::SENT, sendMute(f.wire));
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOn, f.wire.command.lastWriteValue().data(), sizeof(muteOn));
    V1BLEClient::CommandScope oldOwner(f.wire.client, V1CommandOwner::VolumeFade);
    TEST_ASSERT_EQUAL(SendResult::NOT_YET, f.wire.client.setVolumeResult(7, 2));
}

void test_changed_intent_after_unsent_deferral_never_replays_old_bytes() {
    LossTransport f;
    V1BLEClient::CommandScope scope(f.wire.client, V1CommandOwner::VolumeFade);
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setVolumeResult(7, 2));
    f.notify(lossFrame(PACKET_ID_DISPLAY_DATA,
        {0x06, 0x06, 1, 0x24, 0x24, 0x0E, 0x04, 0x53}), 150, false);
    f.queue.process();
    completePendingTask();
    f.notify(lossDisplay(), 160, false);
    f.queue.process();
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setVolumeResult(8, 3));
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::SENT, f.wire.client.setVolumeResult(8, 3));
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8(8, f.wire.command.lastWriteValue()[5]);
    TEST_ASSERT_EQUAL_UINT8(3, f.wire.command.lastWriteValue()[6]);
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.client.volumeWriteRevision());
    TEST_ASSERT_TRUE(f.wire.client.isConnected());
}

void test_session_retirement_after_unsent_deferral_cannot_publish_or_write() {
    LossTransport f;
    V1BLEClient::CommandScope scope(f.wire.client, V1CommandOwner::VolumeFade);
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setVolumeResult(7, 2));
    f.notify(lossFrame(PACKET_ID_INF_V1_BUSY, {PACKET_ID_REQ_WRITE_VOLUME}), 150, false);
    f.queue.process();
    completePendingTask();
    f.wire.client.beginClientQuiesce();
    TEST_ASSERT_EQUAL(SendResult::FAILED, f.wire.client.setVolumeResult(7, 2));
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.client.volumeWriteRevision());
    TEST_ASSERT_EQUAL(BLEState::QUIESCING, f.wire.client.bleState_);
}

void test_phone_long_deferred_write_retains_order_until_release() {
    LossTransport f;
    preparePhone(f.wire);
    auto frame = rawLongCommand();
    TEST_ASSERT_TRUE(f.wire.client.enqueuePhoneCommand(frame.data(), frame.size(), V1_SHORT_UUID_COMMAND_LONG));
    TEST_ASSERT_TRUE(f.wire.client.enqueuePhoneCommand(muteOn, sizeof(muteOn), 0xB6D4));
    TEST_ASSERT_EQUAL_INT(0, f.wire.client.processPhoneCommandQueue());
    f.notify(lossFrame(PACKET_ID_INF_V1_BUSY, {0x55}), 150, false);
    f.queue.process();
    completePendingTask();
    TEST_ASSERT_EQUAL_INT(0, f.wire.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.commandLong.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
    f.notify(lossDisplay(), 160, false);
    f.queue.process();
    TEST_ASSERT_EQUAL_INT(0, f.wire.client.processPhoneCommandQueue());
    f.notify(lossDisplay(), 170, false);
    f.queue.process();
    TEST_ASSERT_EQUAL_INT(0, f.wire.client.processPhoneCommandQueue());
    completePendingTask();
    TEST_ASSERT_EQUAL_INT(1, f.wire.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(frame.data(), f.wire.commandLong.lastWriteValue().data(), frame.size());
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.commandLong.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
    mockMillis += 5;
    TEST_ASSERT_EQUAL_INT(0, f.wire.client.processPhoneCommandQueue());
    completePendingTask();
    TEST_ASSERT_EQUAL_INT(1, f.wire.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOn, f.wire.command.lastWriteValue().data(), sizeof(muteOn));
    TEST_ASSERT_TRUE(f.wire.client.isConnected());
}

void test_indexed_phone_non_detector_destination_keeps_its_original_flow_key() {
    LossTransport f;
    preparePhone(f.wire);
    // The fragment's first ESP byte is AA, whose low nibble is also the V1 ID.
    // Gate the decoded destination D6, never that fragment byte or its index.
    const uint8_t first[] = {0x12, 0xAA, 0xD6, 0xE6, 0x01};
    const uint8_t second[] = {0x22, 0x01, 0x68, 0xAB};
    TEST_ASSERT_TRUE(f.wire.client.enqueuePhoneCommand(first, sizeof(first), V1_SHORT_UUID_COMMAND_LONG));
    TEST_ASSERT_TRUE(f.wire.client.enqueuePhoneCommand(second, sizeof(second), V1_SHORT_UUID_COMMAND_LONG));
    f.notify(lossFrame(PACKET_ID_DISPLAY_DATA,
        {0x06, 0x06, 1, 0x24, 0x24, 0x0E, 0x04, 0x53}), 150, false);
    f.queue.process();
    TEST_ASSERT_TRUE(f.wire.client.isV1RequestHeldOff(0xDA, PACKET_ID_VERSION));
    TEST_ASSERT_FALSE(f.wire.client.isV1RequestHeldOff(0xD6, PACKET_ID_VERSION));
    TEST_ASSERT_EQUAL_INT(1, f.wire.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(first, f.wire.commandLong.lastWriteValue().data(), sizeof(first));
    TEST_ASSERT_EQUAL_INT(1, f.wire.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(second, f.wire.commandLong.lastWriteValue().data(), sizeof(second));
    TEST_ASSERT_EQUAL_UINT32(2, f.wire.commandLong.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_task_create_state.capsCalls);
}

void test_busy_to_time_slice_handoff_stays_blocked_until_clean_release() {
    LossTransport f;
    V1BLEClient::CommandScope scope(f.wire.client, V1CommandOwner::VolumeFade);
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setVolumeResult(7, 2));
    f.notify(lossFrame(PACKET_ID_INF_V1_BUSY, {PACKET_ID_REQ_WRITE_VOLUME}), 150, false);
    f.queue.process();
    TEST_ASSERT_TRUE(f.wire.client.isV1RequestHeldOff(0xDA, PACKET_ID_REQ_WRITE_VOLUME));
    TEST_ASSERT_FALSE(f.wire.client.isV1RequestHeldOff(0xDA, PACKET_ID_REQ_CURRENT_VOLUME));
    for (uint32_t at : {160u, 170u}) {
        f.notify(lossFrame(PACKET_ID_DISPLAY_DATA,
            {0x06, 0x06, 1, 0x24, 0x24, 0x0E, 0x04, 0x53}), at, false);
        f.queue.process();
        TEST_ASSERT_TRUE(f.wire.client.isV1RequestHeldOff(0xDA, PACKET_ID_REQ_WRITE_VOLUME));
        TEST_ASSERT_TRUE(f.wire.client.isV1RequestHeldOff(0xDA, PACKET_ID_REQ_CURRENT_VOLUME));
        TEST_ASSERT_TRUE(f.wire.client.isV1RequestHeldOff(0xDA, 0, false));
    }
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::NOT_YET, f.wire.client.setVolumeResult(7, 2));
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
    f.notify(lossDisplay(), 180, false);
    f.queue.process();
    TEST_ASSERT_FALSE(f.wire.client.isV1RequestHeldOff(0xDA, 0, false));
    TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setVolumeResult(7, 2));
    completePendingTask();
    TEST_ASSERT_EQUAL(SendResult::SENT, f.wire.client.setVolumeResult(7, 2));
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
}

void test_unsent_followup_capture_rejects_reply_until_an_actual_retry() {
    for (bool userBytes : {false, true}) {
        LossTransport f;
        const auto targeted = [](uint8_t id, std::initializer_list<uint8_t> payload) {
            auto bytes = lossFrame(id, payload);
            bytes[1] = 0xD6;
            bytes[bytes.size() - 2] = 0;
            for (size_t i = 0; i < bytes.size() - 2; ++i) bytes[bytes.size() - 2] += bytes[i];
            return bytes;
        };
        const auto userReply = targeted(PACKET_ID_RESP_USER_BYTES, {1, 2, 3, 4, 5, 6});
        const auto volumeReply = targeted(PACKET_ID_RESP_ALL_VOLUME, {7, 2, 7, 2});
        const uint32_t earlier = f.wire.client.latestV1NotificationIngressSequence();
        if (userBytes) f.wire.client.beginSessionAllVolumeCapture(earlier);
        else f.wire.client.beginSessionUserBytesCapture(earlier);
        f.notify(userBytes ? volumeReply : userReply, 140, false);
        f.queue.process();
        TEST_ASSERT_TRUE(userBytes ? f.wire.client.hasSessionAllVolume() : f.wire.client.hasSessionUserBytes());

        f.wire.client.connectedFollowupStep_ = userBytes
            ? V1BLEClient::ConnectedFollowupStep::REQUEST_USER_BYTES
            : V1BLEClient::ConnectedFollowupStep::REQUEST_ALL_VOLUME;
        f.wire.client.connectedFollowupSendDeadlineMs_ = 1600;
        f.wire.client.processConnectedFollowup();
        TEST_ASSERT_TRUE(f.wire.client.commandInFlight(V1CommandOwner::ConnectedFollowup));
        f.notify(lossFrame(PACKET_ID_INF_V1_BUSY,
            {static_cast<uint8_t>(userBytes ? PACKET_ID_REQ_USER_BYTES : PACKET_ID_REQ_ALL_VOLUME)}), 150, false);
        f.queue.process();
        completePendingTask();
        f.wire.client.serviceCommandWrite();
        TEST_ASSERT_FALSE(f.wire.client.commandInFlight(V1CommandOwner::ConnectedFollowup));
        f.notify(userBytes ? userReply : volumeReply, 160, false);
        f.queue.process();
        TEST_ASSERT_FALSE(userBytes ? f.wire.client.hasSessionUserBytes() : f.wire.client.hasSessionAllVolume());
        TEST_ASSERT_TRUE(userBytes ? f.wire.client.hasSessionAllVolume() : f.wire.client.hasSessionUserBytes());
        TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());

        for (uint32_t at : {170u, 180u}) {
            f.notify(lossDisplay(), at, false);
            f.queue.process();
        }
        f.wire.client.processConnectedFollowup();
        completePendingTask();
        TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
        f.notify(userBytes ? userReply : volumeReply, 190, false);
        f.queue.process();
        TEST_ASSERT_TRUE(userBytes ? f.wire.client.hasSessionUserBytes() : f.wire.client.hasSessionAllVolume());
        f.wire.client.processConnectedFollowup();
        TEST_ASSERT_TRUE(f.wire.client.isConnected());
        TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
    }
}

void test_indexed_phone_capture_requires_sent_completion_on_sync_and_ack_fallback() {
    for (bool acknowledgedFallback : {false, true}) {
        LossTransport f;
        const uint32_t initialBoundary = f.wire.client.latestV1NotificationIngressSequence();
        f.wire.client.beginSessionUserBytesCapture(initialBoundary);
        {
            V1BLEClient::CommandScope scope(f.wire.client, V1CommandOwner::ConnectedFollowup);
            TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.requestUserBytesResult());
        }
        f.notify(lossFrame(PACKET_ID_INF_V1_BUSY, {PACKET_ID_REQ_USER_BYTES}), 150, false);
        f.queue.process();
        completePendingTask();
        f.wire.client.serviceCommandWrite();
        TEST_ASSERT_FALSE(f.wire.client.commandInFlight(V1CommandOwner::ConnectedFollowup));
        preparePhone(f.wire);
        if (acknowledgedFallback) f.wire.client.pCommandCharLong_ = nullptr;
        for (uint32_t at : {160u, 170u}) {
            f.notify(lossDisplay(), at, false);
            f.queue.process();
        }
        const uint8_t first[] = {0x12, 0xAA, 0xDA, 0xE6, 0x11};
        const uint8_t second[] = {0x22, 0x01, 0x7C, 0xAB};
        TEST_ASSERT_TRUE(f.wire.client.enqueuePhoneCommand(first, sizeof(first), V1_SHORT_UUID_COMMAND_LONG));
        TEST_ASSERT_TRUE(f.wire.client.enqueuePhoneCommand(second, sizeof(second), V1_SHORT_UUID_COMMAND_LONG));
        if (acknowledgedFallback) {
            TEST_ASSERT_EQUAL_INT(0, f.wire.client.processPhoneCommandQueue());
            completePendingTask();
        }
        TEST_ASSERT_EQUAL_INT(1, f.wire.client.processPhoneCommandQueue());
        auto reply = lossFrame(PACKET_ID_RESP_USER_BYTES, {1, 2, 3, 4, 5, 6});
        reply[1] = 0xD6;
        reply[reply.size() - 2] = 0;
        for (size_t i = 0; i < reply.size() - 2; ++i) reply[reply.size() - 2] += reply[i];
        f.notify(reply, 180, false);
        f.queue.process();
        TEST_ASSERT_FALSE(f.wire.client.hasSessionUserBytes());
        TEST_ASSERT_EQUAL_UINT32(0, f.wire.client.sessionUserBytesRevision());
        if (acknowledgedFallback) {
            TEST_ASSERT_EQUAL_INT(0, f.wire.client.processPhoneCommandQueue());
            completePendingTask();
            // A reply after the final actual write may precede its owner's harvest.
            f.notify(reply, 190, false);
            f.queue.process();
            TEST_ASSERT_TRUE(f.wire.client.hasSessionUserBytes());
            TEST_ASSERT_EQUAL_UINT32(1, f.wire.client.sessionUserBytesRevision());
        }
        TEST_ASSERT_EQUAL_INT(1, f.wire.client.processPhoneCommandQueue());
        const uint32_t revision = f.wire.client.sessionUserBytesRevision();
        f.notify(reply, 200, false);
        f.queue.process();
        TEST_ASSERT_TRUE(f.wire.client.hasSessionUserBytes());
        TEST_ASSERT_EQUAL_UINT32(revision + 1, f.wire.client.sessionUserBytesRevision());
        TEST_ASSERT_EQUAL_UINT32(acknowledgedFallback ? 2 : 0, f.wire.command.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT32(acknowledgedFallback ? 0 : 2, f.wire.commandLong.writeValueCalls());
        TEST_ASSERT_TRUE(f.wire.client.isConnected());
    }
}

void test_known_indexed_tail_loss_blocks_mute_before_and_during_drain() {
    for (uint32_t cadence : {100u, 333u}) {
        LossTransport f;
        f.overflow(cadence);
        // Callback loss must act even before another queue/policy drain.
        f.quiet.processInTheBox(f.policyAt);
        completePendingTask();
        for (unsigned i = 0; i < 16; ++i) f.tick(f.policyAt + i);
        TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT32(1, f.parser.getAlertCount());
        TEST_ASSERT_EQUAL_UINT16(24040, f.parser.getPriorityAlert().frequency);
        TEST_ASSERT_TRUE(f.wire.client.isConnected());
    }
}

void test_post_loss_partial_table_waits_for_complete_recovery() {
    LossTransport f;
    f.overflow();
    f.drain(f.policyAt);
    // The first post-loss row clears pre-loss candidates; it is insufficient
    // to recover a two-row table, including across separate queue passes.
    f.notify(lossAlert(24040, 0x12), f.policyAt + 30);
    f.tick(f.policyAt + 31);
    TEST_ASSERT_FALSE(f.wire.client.hasContinuousV1AlertInput());
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
    f.notify(lossAlert(24030, 0x22), f.policyAt + 60);
    f.tick(f.policyAt + 61);
    TEST_ASSERT_TRUE(f.wire.client.hasContinuousV1AlertInput());
    TEST_ASSERT_EQUAL_UINT32(2, f.parser.getAlertCount());
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOn, f.wire.command.lastWriteValue().data(), sizeof(muteOn));
}

void test_partial_short_frame_spanning_loss_cannot_rearm_mute() {
    LossTransport f;
    auto row = lossAlert(24040);
    f.notify(std::vector<uint8_t>(row.begin(), row.begin() + 6), 200, false);
    f.queue.process();
    // Model the rejected notification using the same gate called by queue
    // admission, then deliver a tail with the genuine skipped ingress.
    const uint32_t lost = f.wire.client.noteV1NotificationIngress();
    f.wire.client.noteV1NotificationLoss(1, lost);
    f.notify(std::vector<uint8_t>(row.begin() + 6, row.end()), 210, false);
    f.tick(211);
    TEST_ASSERT_FALSE(f.wire.client.hasContinuousV1AlertInput());
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
    f.notify(lossAlert(24040), 230);
    f.tick(231);
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
}

void test_pre_loss_partial_table_cannot_complete_from_post_loss_tail() {
    LossTransport f;
    f.notify(lossAlert(24040, 0x12), 200);
    f.queue.process();
    const uint32_t lost = f.wire.client.noteV1NotificationIngress();
    f.wire.client.noteV1NotificationLoss(1, lost);
    f.notify(lossAlert(24030, 0x22), 210);
    f.tick(211);
    TEST_ASSERT_FALSE(f.wire.client.hasContinuousV1AlertInput());
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
    f.notify(lossAlert(24040, 0x12), 230);
    f.tick(231);
    TEST_ASSERT_FALSE(f.wire.client.hasContinuousV1AlertInput());
    f.notify(lossAlert(24030, 0x22), 240);
    f.tick(241);
    TEST_ASSERT_TRUE(f.wire.client.hasContinuousV1AlertInput());
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
}

void test_loss_after_mute_admission_blocks_worker_even_after_recovery() {
    for (bool recover : {false, true}) {
        LossTransport f;
        mockMillis = 200;
        f.quiet.processInTheBox(200);
        TEST_ASSERT_TRUE(f.wire.client.commandInFlight(V1CommandOwner::InTheBox));
        f.overflow(1);
        if (recover) {
            f.drain(f.policyAt);
            f.notify(lossAlert(24040), f.policyAt + 30);
            f.drain(f.policyAt + 31);
            TEST_ASSERT_TRUE(f.wire.client.hasContinuousV1AlertInput());
        }
        completePendingTask();
        TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
        // A veto follows the existing failed-worker retirement path.
        f.wire.client.serviceCommandWrite();
        TEST_ASSERT_FALSE(f.wire.client.isConnected());
    }
}

void test_loss_preserves_manual_mute_and_owned_unmute_transport() {
    for (bool manualMute : {false, true}) {
        LossTransport f;
        f.overflow();
        V1BLEClient::CommandScope scope(f.wire.client,
            manualMute ? V1CommandOwner::TapGesture : V1CommandOwner::InTheBox);
        TEST_ASSERT_EQUAL(SendResult::IN_FLIGHT, f.wire.client.setMuteResult(manualMute));
        completePendingTask();
        TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT8(manualMute ? 0x34 : 0x35, f.wire.command.lastWriteValue()[3]);
    }
}

void test_no_response_automatic_mute_checks_loss_and_recovers() {
    LossTransport f;
    f.wire.command.setCanWrite(false);
    f.wire.command.setCanWriteNoResponse(true);
    f.overflow();
    V1BLEClient::CommandScope scope(f.wire.client, V1CommandOwner::InTheBox);
    TEST_ASSERT_EQUAL(SendResult::NOT_YET, f.wire.client.setMuteResult(true));
    TEST_ASSERT_EQUAL_UINT32(0, f.wire.command.writeValueCalls());
    f.drain(f.policyAt);
    f.notify(lossAlert(24040), f.policyAt + 30);
    f.drain(f.policyAt + 31);
    TEST_ASSERT_EQUAL(SendResult::SENT, f.wire.client.setMuteResult(true));
    TEST_ASSERT_EQUAL_UINT32(1, f.wire.command.writeValueCalls());
}

void test_loss_gate_retires_old_session_and_orders_wrap() {
    LossTransport f;
    f.wire.client.noteV1NotificationLoss(1, UINT32_MAX - 1);
    f.wire.client.noteV1NotificationLoss(1, UINT32_MAX - 2); // late older loss
    f.wire.client.qualifyV1AlertInput(1, UINT32_MAX - 1);
    TEST_ASSERT_FALSE(f.wire.client.hasContinuousV1AlertInput());
    f.wire.client.qualifyV1AlertInput(1, 1);
    TEST_ASSERT_TRUE(f.wire.client.hasContinuousV1AlertInput());
    // Once recovered, an old boundary must not fail at the half-range.
    f.wire.client.qualifyV1AlertInput(1, 0x80000000u);
    TEST_ASSERT_TRUE(f.wire.client.hasContinuousV1AlertInput());
    f.queue.closeSession();
    f.queue.openSession(2);
    f.wire.client.noteV1NotificationLoss(1, 100); // outgoing callback completes late
    TEST_ASSERT_TRUE(f.wire.client.hasContinuousV1AlertInput());
    f.wire.client.noteV1NotificationLoss(2, 110);
    f.wire.client.qualifyV1AlertInput(1, 120); // old publication cannot release it
    TEST_ASSERT_FALSE(f.wire.client.hasContinuousV1AlertInput());
    f.wire.client.qualifyV1AlertInput(2, 111);
    TEST_ASSERT_TRUE(f.wire.client.hasContinuousV1AlertInput());
}

namespace {

// Drive the real callback, deferred runtime and backup scheduler. The NimBLE
// model records the requested deletion and the backup queue counts admissions.
void checkDisconnectBond(int reason, bool shouldDelete, bool recoveryPending = false) {
    CommandFixture f;
    SettingsManager settings;
    constexpr char peerAddress[] = "AA:BB:CC:DD:EE:FF";
    f.link.setPeerAddress(NimBLEAddress(peerAddress));
    f.client.bleMutex_ = xSemaphoreCreateMutex();
    f.client.lastBondBackupCount_ = 1;
    g_mock_nimble_state.bonded = true;
    g_mock_nimble_state.bondCount = 1;
    bondRecoveryPending = recoveryPending;

    if (reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL)) {
        f.link.setDisconnectEntryHook([&] { f.link.emitDisconnect(reason); });
        f.client.disconnect();
        TEST_ASSERT_EQUAL_UINT32(1, f.link.disconnectCalls());
    } else {
        f.link.emitDisconnect(reason);
    }
    TEST_ASSERT_FALSE(f.client.sessionPublicationGate_.accepts(1));
    TEST_ASSERT_TRUE(f.client.pendingDisconnectCleanup_);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.deleteBondCalls);

    f.client.applyDeferredRuntimeEvents(settings);
    TEST_ASSERT_FALSE(f.client.pendingDisconnectCleanup_);
    TEST_ASSERT_EQUAL(BLEState::QUIESCING, f.client.bleState_);
    if (recoveryPending) {
        TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.deleteBondCalls);
        TEST_ASSERT_EQUAL_UINT32(0, bondBackupRequests);
        TEST_ASSERT_TRUE(f.client.pendingDeleteBond_);
        bondRecoveryPending = false;
        f.client.applyDeferredRuntimeEvents(settings);
    }
    TEST_ASSERT_EQUAL_UINT32(shouldDelete ? 1 : 0, g_mock_nimble_state.deleteBondCalls);
    TEST_ASSERT_EQUAL_UINT32(shouldDelete ? 1 : 0, bondBackupRequests);
    TEST_ASSERT_EQUAL(!shouldDelete, g_mock_nimble_state.bonded);
    TEST_ASSERT_EQUAL_UINT8(shouldDelete ? 0 : 1, f.client.lastBondBackupCount_);
    if (shouldDelete) {
        TEST_ASSERT_EQUAL_STRING(peerAddress, g_mock_nimble_state.lastDeletedBondAddress.c_str());
    }

    f.client.processClientQuiesce();
    TEST_ASSERT_EQUAL(BLEState::DISCONNECTED, f.client.bleState_);
    TEST_ASSERT_TRUE(f.client.connectToServer());
    f.link.setConnected(true);
    f.callbacks.onConnect(&f.link);
    f.client.applyDeferredRuntimeEvents(settings);
    TEST_ASSERT_TRUE(f.client.isConnected());
    TEST_ASSERT_TRUE(f.client.sessionPublicationGate_.accepts(f.client.sessionGeneration()));
    TEST_ASSERT_FALSE(f.client.sessionPublicationGate_.accepts(1));
    TEST_ASSERT_EQUAL_UINT32(shouldDelete ? 1 : 0, g_mock_nimble_state.deleteBondCalls);
    TEST_ASSERT_EQUAL_UINT32(shouldDelete ? 1 : 0, bondBackupRequests);
}

} // namespace

void test_v1_bond_survives_supervision_timeout() {
    checkDisconnectBond(BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO), false);
}

void test_v1_bond_survives_peer_termination() {
    checkDisconnectBond(BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM), false);
}

void test_v1_bond_survives_local_termination() {
    checkDisconnectBond(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL), false);
}

void test_v1_bond_survives_generic_auth_failure() {
    checkDisconnectBond(BLE_HS_HCI_ERR(BLE_ERR_AUTH_FAIL), false);
}

void test_v1_missing_key_removes_bond_and_requests_backup() {
    checkDisconnectBond(BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING), true);
}

void test_v1_missing_key_deletion_waits_for_bond_recovery() {
    checkDisconnectBond(BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING), true, true);
}

void test_manual_obd_gets_one_turn_after_an_empty_v1_scan() {
    V1BLEClient client;
    SettingsManager settings;
    client.bleMutex_ = xSemaphoreCreateMutex();
    client.setBootReady(true);
    client.pScanCallbacks_.reset(new V1BLEClient::ScanCallbacks(&client));
    auto* scan = NimBLEDevice::getScan();
    auto runV1 = [&] {
        client.process(settings);
        drainProxyHost();
        client.process(settings);
        TEST_ASSERT_EQUAL(BLEState::SCANNING, client.getBLEState());
        TEST_ASSERT_EQUAL_PTR(client.pScanCallbacks_.get(), g_mock_nimble_state.scanAtStart.callbacks);
    };
    auto endV1 = [&] {
        mockMillis += SCAN_DURATION;
        scan->stop();
        client.pScanCallbacks_->onScanEnd({}, 0);
        drainProxyHost();
    };

    runV1();
    endV1();
    runV1(); // Ordinary V1 retries on the pass consuming the empty end.

    client.obdBleArbitrationRequest_ = ObdBleArbitrationRequest::PREEMPT_PROXY_FOR_MANUAL_SCAN;
    endV1();
    client.process(settings);
    drainProxyHost();
    TEST_ASSERT_FALSE(scan->isScanning());
    runV1(); // OBD could not start on the preceding turn.

    endV1();
    client.process(settings);
    ObdBleClient obd;
    ObdRuntimeModule runtime;
    TEST_ASSERT_TRUE(obd.startScan(&runtime, -80));
    drainProxyHost();
    TEST_ASSERT_EQUAL(ScanCommands::Result::Started, obd.scanOutcome());
    auto* obdCallbacks = g_mock_nimble_state.scanAtStart.callbacks;
    TEST_ASSERT_NOT_EQUAL(client.pScanCallbacks_.get(), obdCallbacks);
    client.process(settings);
    drainProxyHost();
    TEST_ASSERT_EQUAL_PTR(obdCallbacks, g_mock_nimble_state.scanSettings.callbacks);
    obd.stopScan();
    drainProxyHost();
    discoveryHost().pumpFromLoop();
    drainProxyHost();
    runV1();
    endV1();
    vSemaphoreDelete(client.bleMutex_);
}

void test_manual_obd_waits_for_an_already_matched_v1_target() {
    V1BLEClient client;
    SettingsManager settings;
    mock_enforce_semaphore_ownership();
    client.bleMutex_ = xSemaphoreCreateMutex();
    client.setBootReady(true);
    client.pScanCallbacks_.reset(new V1BLEClient::ScanCallbacks(&client));
    client.obdBleArbitrationRequest_ = ObdBleArbitrationRequest::PREEMPT_PROXY_FOR_MANUAL_SCAN;
    client.process(settings);
    TEST_ASSERT_FALSE(client.isConnectInProgress());

    drainProxyHost();
    client.process(settings);
    discoveryHost().offer(client.pScanCallbacks_->scanToken_, "AA:BB:CC:DD:EE:FF", BLE_ADDR_PUBLIC, "V1G2", -55);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isConnectInProgress());
    // A delayed foreground pass can reach the scan watchdog before it can
    // acquire the mutex to drain the target.
    mockMillis += SCAN_DURATION + 5001;
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(client.bleMutex_, 0));
    client.process(settings);
    TEST_ASSERT_EQUAL(BLEState::SCANNING, client.getBLEState());
    TEST_ASSERT_TRUE(client.isConnectInProgress());
    xSemaphoreGive(client.bleMutex_);
    client.process(settings);
    TEST_ASSERT_EQUAL(BLEState::SCAN_STOPPING, client.getBLEState());
    TEST_ASSERT_TRUE(client.isConnectInProgress());
    mockMillis += client.SCAN_STOP_SETTLE_FRESH_MS;
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(client.bleMutex_, 0));
    client.process(settings);
    TEST_ASSERT_EQUAL(BLEState::SCAN_STOPPING, client.getBLEState());
    TEST_ASSERT_TRUE(client.isConnectInProgress());
    xSemaphoreGive(client.bleMutex_);
    client.process(settings);
    TEST_ASSERT_EQUAL(BLEState::CONNECTING, client.getBLEState());
    TEST_ASSERT_TRUE(client.isConnectInProgress());
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.scanStartCalls);
    v1ClientGrant().abandon(client.connectGrant_);
    v1ClientGrant().pump();
    drainProxyHost();
    vSemaphoreDelete(client.bleMutex_);
}

void test_automatic_proxy_name_follows_the_next_detector_before_advertising() {
    CommandFixture fixture;
    auto& client = fixture.client;
    SettingsManager settings;
    client.proxyServerInitialized_ = client.initProxyServer("V1-Proxy");
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, "V1-Proxy"));
    client.proxyAdvertisingAllowed_ = true;

    // The scanner defers each selected detector's real advertisement name to
    // the main loop. Exercise both selections in one running firmware instance.
    client.deferLastV1Address("00:11:22:33:44:55", "V1G2-A");
    client.applyDeferredRuntimeEvents(settings);
    client.arbitrateProxyRuntime(1);
    client.arbitrateProxyRuntime(1 + client.PROXY_STABILIZE_MS);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    TEST_ASSERT_EQUAL_STRING("V1G2-A", g_mock_nimble_state.scanResponseName.c_str());

    fixture.link.setConnected(false);
    client.arbitrateProxyRuntime(2 + client.PROXY_STABILIZE_MS);
    drainProxyHost();
    TEST_ASSERT_FALSE(client.isProxyAdvertising());

    client.deferLastV1Address("00:11:22:33:44:66", "V1G2-B");
    client.applyDeferredRuntimeEvents(settings);
    fixture.link.setConnected(true);
    client.arbitrateProxyRuntime(3 + client.PROXY_STABILIZE_MS);
    client.arbitrateProxyRuntime(3 + 2 * client.PROXY_STABILIZE_MS);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    TEST_ASSERT_EQUAL_STRING("V1G2-B", g_mock_nimble_state.advertisementName.c_str());
    TEST_ASSERT_EQUAL_STRING("V1G2-B", g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_EQUAL_STRING("V1G2-B", g_mock_nimble_state.deviceName.c_str());
}

void test_proxy_rename_retries_both_packets_before_advertising_again() {
    CommandFixture fixture;
    auto& client = fixture.client;
    client.proxyServerInitialized_ = client.initProxyServer("V1-Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    client.proxyAdvertisingAllowed_ = true;
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, "V1-Proxy"));
    client.hostAdvertising_.allow(true);
    client.startProxyAdvertising();
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());

    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, "Car-A"));
    client.arbitrateProxyRuntime(1);
    client.arbitrateProxyRuntime(2); // The queued stop must survive another main-loop tick.
    drainProxyHost();
    TEST_ASSERT_FALSE(client.isProxyAdvertising());

    g_mock_nimble_state.refuseScanResponseData = true;
    client.arbitrateProxyRuntime(3);
    client.arbitrateProxyRuntime(3 + client.PROXY_STABILIZE_MS);
    drainProxyHost();
    TEST_ASSERT_FALSE(client.isProxyAdvertising());
    TEST_ASSERT_EQUAL_STRING("V1-Proxy", g_mock_nimble_state.scanResponseName.c_str());
    g_mock_nimble_state.refuseScanResponseData = false;
    client.arbitrateProxyRuntime(4 + client.PROXY_STABILIZE_MS);
    client.arbitrateProxyRuntime(4 + 2 * client.PROXY_STABILIZE_MS);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    TEST_ASSERT_EQUAL_STRING("Car-A", g_mock_nimble_state.advertisementName.c_str());
    TEST_ASSERT_EQUAL_STRING("Car-A", g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_TRUE(client.isConnected());
}

void test_reopening_proxy_retries_retired_phone_without_terminating_replacement() {
    CommandFixture fixture;
    auto& client = fixture.client;
    NimBLEServer server;
    client.pServer_ = &server;
    client.proxyServerInitialized_ = true;
    client.proxyKeepConnectionAllowed_ = true;
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true));
    V1BLEClient::ProxyServerCallbacks callbacks(&client);
    NimBLEConnInfo phone;
    phone.setConnHandle(12);
    callbacks.onConnect(&server, phone);
    client.drainProxyCallbackEvents();
    server.setPeerDevices({12});
    unsigned attempts = 0;
    server.disconnectHandler = [&](uint16_t) { return ++attempts > 1; };
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(false));
    TEST_ASSERT_EQUAL_UINT(1, attempts);
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true));
    const uint64_t retry = client.proxyUptimeMs() + client.PROXY_STOP_RETRY_MS;
    client.arbitrateProxyRuntime(retry - 1);
    TEST_ASSERT_EQUAL_UINT(1, attempts);
    client.arbitrateProxyRuntime(retry);
    TEST_ASSERT_EQUAL_UINT(2, attempts);
    client.arbitrateProxyRuntime(retry + client.PROXY_STOP_RETRY_MS);
    TEST_ASSERT_EQUAL_UINT(2, attempts);
    callbacks.onDisconnect(&server, phone, 0);
    // A replacement may occupy the same radio handle before onConnect.
    client.arbitrateProxyRuntime(retry + 2 * client.PROXY_STOP_RETRY_MS);
    callbacks.onConnect(&server, phone);
    client.drainProxyCallbackEvents();
    client.arbitrateProxyRuntime(retry + 3 * client.PROXY_STOP_RETRY_MS);
    TEST_ASSERT_TRUE(client.hasActiveProxyPhoneSession());
    TEST_ASSERT_EQUAL_UINT(2, attempts);
}

void test_proxy_disconnect_retries_only_rejected_current_peers() {
    CommandFixture fixture;
    auto& client = fixture.client;
    NimBLEServer server;
    client.pServer_ = &server;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    client.proxyEnabled_ = true;
    client.proxyKeepConnectionAllowed_ = true;
    client.obdBleArbitrationRequest_ = ObdBleArbitrationRequest::PREEMPT_PROXY_FOR_MANUAL_SCAN;
    V1BLEClient::ProxyServerCallbacks callbacks(&client);
    NimBLEConnInfo phone;
    phone.setConnHandle(12);
    callbacks.onConnect(&server, phone);
    client.drainProxyCallbackEvents();
    server.setPeerDevices({12, 22});
    TEST_ASSERT_TRUE(client.proxyRadioOccupied());

    std::vector<uint16_t> attempts;
    bool refuse = true;
    server.disconnectHandler = [&](uint16_t handle) {
        attempts.push_back(handle);
        return handle == 22 || !refuse;
    };
    const uint64_t first = UINT32_MAX - 50;
    client.arbitrateProxyRuntime(first);
    for (uint64_t now = first + 1; now < first + client.PROXY_STOP_RETRY_MS; ++now) {
        client.arbitrateProxyRuntime(now);
    }
    TEST_ASSERT_TRUE((attempts == std::vector<uint16_t>{12, 22}));
    client.arbitrateProxyRuntime(first + client.PROXY_STOP_RETRY_MS);
    client.arbitrateProxyRuntime(first + 2 * client.PROXY_STOP_RETRY_MS);
    TEST_ASSERT_TRUE((attempts == std::vector<uint16_t>{12, 22, 12, 12}));
    refuse = false;
    client.arbitrateProxyRuntime(first + 3 * client.PROXY_STOP_RETRY_MS);
    client.arbitrateProxyRuntime(first + 4 * client.PROXY_STOP_RETRY_MS);
    TEST_ASSERT_TRUE((attempts == std::vector<uint16_t>{12, 22, 12, 12, 12}));

    // Disconnect completion can be followed by a different phone on the same
    // handle before either callback drains. It owns a new termination decision.
    callbacks.onDisconnect(&server, phone, 0);
    callbacks.onConnect(&server, phone);
    client.drainProxyCallbackEvents();
    refuse = true;
    client.arbitrateProxyRuntime(first + 4 * client.PROXY_STOP_RETRY_MS + 1);
    TEST_ASSERT_TRUE((attempts == std::vector<uint16_t>{12, 22, 12, 12, 12, 12}));
    client.obdBleArbitrationRequest_ = ObdBleArbitrationRequest::NONE;
    client.arbitrateProxyRuntime(first + 5 * client.PROXY_STOP_RETRY_MS + 1);
    TEST_ASSERT_EQUAL_UINT(6, attempts.size());
    server.setPeerDevices({});
    callbacks.onDisconnect(&server, phone, 0);
    client.drainProxyCallbackEvents();
    client.arbitrateProxyRuntime(first + 6 * client.PROXY_STOP_RETRY_MS);
    TEST_ASSERT_TRUE(client.isProxyFullyStopped());
    TEST_ASSERT_EQUAL_UINT(6, attempts.size());
    // A new physically attached phone can precede deferred presentation.
    server.setPeerDevices({23});
    TEST_ASSERT_FALSE(client.proxyClientConnected_.load());
    TEST_ASSERT_TRUE(client.proxyRadioOccupied());
}

void test_proxy_disable_tracks_real_advertising_until_a_refused_stop_recovers() {
    CommandFixture fixture;
    auto& client = fixture.client;
    NimBLEServer server;
    client.pServer_ = &server;
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = true;
    const uint64_t start = client.proxyUptimeMs();
    client.hostAdvertising_.allow(true);
    client.hostAdvertising_.request(client, HostAdvertising::Action::Start, true);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    g_mock_nimble_state.startAdvertisingCalls = 0;
    g_mock_nimble_state.refuseAdvertisingStop = true;
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(false));
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    TEST_ASSERT_FALSE(client.isProxyFullyStopped());
    for (uint32_t elapsed = 1; elapsed <= 2100; ++elapsed) {
        mockMillis = start + elapsed;
        client.arbitrateProxyRuntime(mockMillis);
        drainProxyHost();
    }
    TEST_ASSERT_EQUAL_UINT(3, g_mock_nimble_state.stopAdvertisingCalls);
    g_mock_nimble_state.refuseAdvertisingStop = false;
    mockMillis = start + 3000;
    client.arbitrateProxyRuntime(mockMillis);
    drainProxyHost();
    TEST_ASSERT_FALSE(g_mock_nimble_state.advertising);
    TEST_ASSERT_TRUE(client.isProxyFullyStopped());
    mockMillis = start + 4000;
    client.arbitrateProxyRuntime(mockMillis);
    drainProxyHost();
    TEST_ASSERT_EQUAL_UINT(4, g_mock_nimble_state.stopAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_nimble_state.startAdvertisingCalls);
}

void test_withdrawn_obd_hold_does_not_stop_reauthorized_advertising() {
    CommandFixture fixture;
    auto& client = fixture.client;
    NimBLEServer server;
    client.pServer_ = &server;
    client.proxyServerInitialized_ = true;
    client.proxyEnabled_ = true;
    client.proxyAdvertisingAllowed_ = true;
    client.armProxyFastAdvertisingWindow(100, 30000);
    client.applyProxyAdvertisingCadence(true);
    client.hostAdvertising_.allow(true);
    client.hostAdvertising_.request(client, HostAdvertising::Action::Start, true);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    g_mock_nimble_state.startAdvertisingCalls = 0;
    g_mock_nimble_state.refuseAdvertisingStop = true;
    client.obdBleArbitrationRequest_ = ObdBleArbitrationRequest::HOLD_PROXY_FOR_AUTO_OBD;
    mockMillis = 100;
    client.arbitrateProxyRuntime(mockMillis);
    drainProxyHost();
    g_mock_nimble_state.refuseAdvertisingStop = false;
    client.obdBleArbitrationRequest_ = ObdBleArbitrationRequest::NONE;
    mockMillis = 1100;
    client.arbitrateProxyRuntime(mockMillis);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    TEST_ASSERT_EQUAL_UINT(1, g_mock_nimble_state.stopAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_nimble_state.startAdvertisingCalls);
}

void test_proxy_cadence_does_not_publish_new_intervals_until_radio_stop_succeeds() {
    CommandFixture fixture;
    auto& client = fixture.client;
    NimBLEServer server;
    client.pServer_ = &server;
    client.proxyServerInitialized_ = true;
    client.armProxyFastAdvertisingWindow(100, 100);
    client.applyProxyAdvertisingCadence(true);
    client.hostAdvertising_.allow(true);
    client.hostAdvertising_.request(client, HostAdvertising::Action::Start, true);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    g_mock_nimble_state.startAdvertisingCalls = 0;
    g_mock_nimble_state.refuseAdvertisingStop = true;
    mockMillis = 200;
    client.refreshProxyAdvertisingCadence(mockMillis);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.proxyAdvertisingFastCadence_);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_nimble_state.startAdvertisingCalls);
    g_mock_nimble_state.refuseAdvertisingStop = false;
    mockMillis = 201;
    client.refreshProxyAdvertisingCadence(mockMillis);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.proxyAdvertisingFastCadence_);
    mockMillis = 1200;
    client.refreshProxyAdvertisingCadence(mockMillis);
    drainProxyHost();
    TEST_ASSERT_FALSE(client.proxyAdvertisingFastCadence_);
    TEST_ASSERT_TRUE(g_mock_nimble_state.advertising);
    TEST_ASSERT_EQUAL_UINT(2, g_mock_nimble_state.stopAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT(1, g_mock_nimble_state.startAdvertisingCalls);
}

void test_v1_reapplies_its_scan_settings_on_timed_retry();
void test_v1_reclaims_scanner_after_obd_on_timed_retry();
void test_v1_reclaims_scanner_after_obd_on_explicit_restart();
void test_refused_scan_start_waits_for_next_retry();

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_late_drop_confirmation_during_read_protects_driver_choice);
    RUN_TEST(test_new_priority_with_completed_fade);
    RUN_TEST(test_laser_with_running_fade);
    RUN_TEST(test_clear_with_queued_fade);
    RUN_TEST(test_fade_restore_echo_waits_for_the_panel_or_knob);
    RUN_TEST(test_fade_waits_for_notifications_received_since_the_last_queue_drain);
    RUN_TEST(test_queued_fade_rechecks_alert_input_before_the_write);
    RUN_TEST(test_profile_capture_boot_allows_reads_and_blocks_local_detector_mutation);
    RUN_TEST(test_unreadable_capture_boot_blocks_speed_volume_and_preserves_alert_and_phone_commands);
    RUN_TEST(test_manual_obd_gets_one_turn_after_an_empty_v1_scan);
    RUN_TEST(test_manual_obd_waits_for_an_already_matched_v1_target);
    RUN_TEST(test_refused_scan_start_waits_for_next_retry);
    RUN_TEST(test_v1_reapplies_its_scan_settings_on_timed_retry);
    RUN_TEST(test_v1_reclaims_scanner_after_obd_on_timed_retry);
    RUN_TEST(test_v1_reclaims_scanner_after_obd_on_explicit_restart);
    RUN_TEST(test_reopening_proxy_retries_retired_phone_without_terminating_replacement);
    RUN_TEST(test_proxy_disconnect_retries_only_rejected_current_peers);
    RUN_TEST(test_automatic_proxy_name_follows_the_next_detector_before_advertising);
    RUN_TEST(test_proxy_rename_retries_both_packets_before_advertising_again);
    RUN_TEST(test_proxy_disable_tracks_real_advertising_until_a_refused_stop_recovers);
    RUN_TEST(test_withdrawn_obd_hold_does_not_stop_reauthorized_advertising);
    RUN_TEST(test_proxy_cadence_does_not_publish_new_intervals_until_radio_stop_succeeds);
    RUN_TEST(test_delayed_ack_keeps_notifications_and_loop_work_responsive);
#ifdef BLE_COMMAND_LATENCY_ONLY
    return UNITY_END();
#endif
    RUN_TEST(test_known_indexed_tail_loss_blocks_mute_before_and_during_drain);
    RUN_TEST(test_post_loss_partial_table_waits_for_complete_recovery);
    RUN_TEST(test_partial_short_frame_spanning_loss_cannot_rearm_mute);
    RUN_TEST(test_pre_loss_partial_table_cannot_complete_from_post_loss_tail);
    RUN_TEST(test_loss_after_mute_admission_blocks_worker_even_after_recovery);
    RUN_TEST(test_loss_preserves_manual_mute_and_owned_unmute_transport);
    RUN_TEST(test_no_response_automatic_mute_checks_loss_and_recovers);
    RUN_TEST(test_loss_gate_retires_old_session_and_orders_wrap);
    RUN_TEST(test_v1_bond_survives_supervision_timeout);
    RUN_TEST(test_v1_bond_survives_peer_termination);
    RUN_TEST(test_v1_bond_survives_local_termination);
    RUN_TEST(test_v1_bond_survives_generic_auth_failure);
    RUN_TEST(test_v1_missing_key_removes_bond_and_requests_backup);
    RUN_TEST(test_v1_missing_key_deletion_waits_for_bond_recovery);
    RUN_TEST(test_first_restore_echo_before_ack_harvest_keeps_connection);
    RUN_TEST(test_knob_before_drop_ack_keeps_connection_without_another_write);
    RUN_TEST(test_speed_loss_collects_completed_drop_before_reading_saved_pair);
    RUN_TEST(test_drop_echo_before_ack_protects_driver_choice_on_low_speed_return);
    RUN_TEST(test_deferred_speed_restore_uses_only_a_reply_after_the_worker_write);
    RUN_TEST(test_queued_volume_reply_survives_an_immediate_read_retry);
    RUN_TEST(test_split_volume_reply_survives_a_worker_read_retry);
    RUN_TEST(test_volume_choice_between_indexed_reply_chunks_wins);
    RUN_TEST(test_volume_choice_after_reply_in_one_notification_wins);
    RUN_TEST(test_immediate_zero_waits_for_feedback_but_retries_loss);
    RUN_TEST(test_rejected_and_failed_zero_keep_original_retry_cadence);
    RUN_TEST(test_phone_can_take_over_during_a_volume_read_without_link_loss);
    RUN_TEST(test_reentry_collects_restore_worker_before_handling_late_panel);
    RUN_TEST(test_immediate_speed_restore_waits_for_feedback_but_retries_loss);
    RUN_TEST(test_speed_release_rechecks_saved_volume_when_button_overlaps_read);
    RUN_TEST(test_button_during_speed_write_reconciles_only_confirmed_saved_zero);
    RUN_TEST(test_speed_restore_rechecks_a_reduced_panel_before_retrying);
    RUN_TEST(test_immediate_restore_rejection_and_failed_retry_keep_original_cadence);
    RUN_TEST(test_restore_echo_before_retry_keeps_connection);
    RUN_TEST(test_restore_echo_after_retry_harvest_keeps_connection);
    RUN_TEST(test_target_echo_with_pending_identical_retry_keeps_connection);
    RUN_TEST(test_target_echo_with_running_identical_retry_keeps_connection);
    RUN_TEST(test_target_echo_with_completed_identical_retry_keeps_connection);
    RUN_TEST(test_second_volume_reply_distinguishes_saved_zero_from_a_temporary_reduction);
    RUN_TEST(test_new_manual_pair_still_cancels_pending_restore_retry);
    RUN_TEST(test_same_target_confirmation_does_not_hide_blocked_retry_timeout);
    RUN_TEST(test_fade_clear_confirmation_with_pending_retry);
    RUN_TEST(test_fade_clear_confirmation_with_running_retry);
    RUN_TEST(test_fade_clear_confirmation_with_completed_retry);
    RUN_TEST(test_fade_new_threat_confirmation_with_pending_retry);
    RUN_TEST(test_fade_new_threat_confirmation_with_running_retry);
    RUN_TEST(test_fade_new_threat_confirmation_with_completed_retry);
    RUN_TEST(test_fade_confirmation_without_overlap);
    RUN_TEST(test_box_mute_confirmation_with_pending_retry);
    RUN_TEST(test_box_mute_confirmation_with_running_retry);
    RUN_TEST(test_box_mute_confirmation_with_completed_retry);
    RUN_TEST(test_box_unmute_confirmation_with_pending_retry);
    RUN_TEST(test_box_unmute_confirmation_with_running_retry);
    RUN_TEST(test_box_unmute_confirmation_with_completed_retry);
    RUN_TEST(test_box_confirmation_without_overlap);
    RUN_TEST(test_contradicted_box_table_cannot_admit_mute_until_matching_detail);
    RUN_TEST(test_contradicted_box_table_releases_confirmed_owned_mute);
    RUN_TEST(test_phone_handoff_prevents_an_unsent_local_volume_fade);
    RUN_TEST(test_acknowledged_local_volume_is_harvested_once_after_phone_handoff);
    RUN_TEST(test_unsent_volume_from_before_a_brief_phone_session_cannot_resume_after_disconnect);
    RUN_TEST(test_connected_phone_blocks_automatic_mute_but_not_the_driver_tap);
    RUN_TEST(test_phone_callback_prevents_immediate_local_display_write_before_loop_drain);
    RUN_TEST(test_immediate_worker_success_still_requires_one_owner_harvest);
    RUN_TEST(test_worker_failure_during_link_check_cannot_publish_a_success_receipt);
    RUN_TEST(test_timeout_before_worker_start_never_writes_an_expired_command);
    RUN_TEST(test_short_commands_are_paced_from_actual_write_after_worker_delay);
    RUN_TEST(test_timeout_pins_attributes_until_worker_exits_and_rejects_late_success);
    RUN_TEST(test_cancel_before_worker_start_prevents_wire_write);
    RUN_TEST(test_changed_same_owner_intent_retires_admitted_command);
    RUN_TEST(test_failure_retires_session_without_reissuing_ambiguous_command);
    RUN_TEST(test_task_launch_failure_does_not_pin_or_write);
    RUN_TEST(test_dual_mode_preserves_ack_and_small_no_response_stays_immediate);
    RUN_TEST(test_oversize_no_response_uses_worker_at_negotiated_mtu_boundary);
    RUN_TEST(test_pending_ack_write_obeys_newly_parsed_flow_control);
    RUN_TEST(test_deferred_flow_control_releases_and_writes_once_without_unsent_receipt);
    RUN_TEST(test_abandoned_deferred_write_releases_without_timeout_or_retiring_new_intent);
    RUN_TEST(test_changed_intent_after_unsent_deferral_never_replays_old_bytes);
    RUN_TEST(test_session_retirement_after_unsent_deferral_cannot_publish_or_write);
    RUN_TEST(test_phone_long_deferred_write_retains_order_until_release);
    RUN_TEST(test_indexed_phone_non_detector_destination_keeps_its_original_flow_key);
    RUN_TEST(test_busy_to_time_slice_handoff_stays_blocked_until_clean_release);
    RUN_TEST(test_unsent_followup_capture_rejects_reply_until_an_actual_retry);
    RUN_TEST(test_indexed_phone_capture_requires_sent_completion_on_sync_and_ack_fallback);
    RUN_TEST(test_early_volume_rejection_survives_ack_receipt_publication);
    RUN_TEST(test_followup_accepts_early_reply_only_after_actual_worker_boundary);
    RUN_TEST(test_completed_but_abandoned_command_has_bounded_ownership);
    RUN_TEST(test_stale_completed_volume_and_start_do_not_publish_new_session_receipts);
    RUN_TEST(test_early_start_rejection_is_not_erased_by_late_ack);
    RUN_TEST(test_sweep_capture_uses_worker_boundary_and_survives_ack_harvest);
    RUN_TEST(test_phone_raw_long_frame_waits_without_reorder_or_duplicate);
    RUN_TEST(test_phone_epoch_retirement_prevents_pending_worker_write);
    RUN_TEST(test_released_phone_queue_still_cancels_in_flight_command);
    RUN_TEST(test_indexed_phone_chunks_keep_exact_order_on_safe_no_response_path);
    return UNITY_END();
}
