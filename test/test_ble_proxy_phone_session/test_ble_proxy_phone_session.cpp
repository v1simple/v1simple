#include <unity.h>
#include <atomic>
#include <functional>
#include "../mocks/Arduino.h"
#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif
#include "../mocks/freertos/FreeRTOS.h"
#include "../mocks/freertos/task.h"
#include "../mocks/mock_heap_caps_state.h"
#include "../mocks/esp_heap_caps.h"
#ifndef configASSERT
#define configASSERT(expr) do { if (!(expr)) TEST_FAIL_MESSAGE("configASSERT failed"); } while (0)
#endif
#define private public
#include "../../src/ble_client.h"
#undef private
#include "../mocks/ble_connection_callback_stubs.h"

portMUX_TYPE pendingAddrMux = portMUX_INITIALIZER_UNLOCKED;

// Transport setup, connection observation, clock, locks and NimBLE are doubles.
// The phone callbacks, deferred consumer, flow control and final command send
// (including the newer local unmute) are the production owners.
V1BLEClient::V1BLEClient()
    : pClient_(nullptr)
    , pRemoteService_(nullptr)
    , pDisplayDataChar_(nullptr)
    , pCommandChar_(nullptr)
    , pCommandCharLong_(nullptr)
    , pServer_(nullptr)
    , pProxyService_(nullptr)
    , pProxyNotifyChar_(nullptr)
    , pProxyNotifyLongChar_(nullptr)
    , pProxyWriteChar_(nullptr)
    , proxyEnabled_(false)
    , proxyServerInitialized_(false)
    , proxyServerInitAttempted_(false)
    , proxyName_("V1-Proxy")
    , proxyQueue_(nullptr)
    , phone2v1Queue_(nullptr)
    , proxyQueuesInPsram_(false)
    , dataCallback_(nullptr)
    , connectImmediateCallback_(nullptr)
    , sessionOpenedCallback_(nullptr)
    , sessionClosedCallback_(nullptr)
    , connectStableCallback_(nullptr)
    , targetAddress_()
    , lastScanStart_(0)
    , pScanCallbacks_(nullptr)
    , pClientCallbacks_(nullptr)
    , pProxyServerCallbacks_(nullptr)
    , pProxyWriteCallbacks_(nullptr) {
}

V1BLEClient::~V1BLEClient() {
    releaseProxyQueues();
}

void V1BLEClient::setProxyClientConnected(bool connectedState) {
    proxyClientConnected_ = connectedState;
    if (connectedState) {
        proxyClientConnectedOnceThisBoot_ = true;
        proxyFastAdvertisingUntilMs_ = 0;
    }
}

bool V1BLEClient::isConnected() {
    return connected_.load(std::memory_order_acquire) && pClient_ && pClient_->isConnected();
}

// Schedule the other task's callback at a selected consumer queue access.
// A task cannot enter an owned critical section: arrival during the copy/scan
// is delivered at its exit, never inside a permissive no-op critical stub.
static portMUX_TYPE* watchedPhoneQueue = nullptr;
static unsigned phoneQueueAccessesUntilArrival = 0;
static std::function<void()> phoneQueueArrival;
static std::function<void()> deferredPhoneCallback;
static std::function<void()> beforePhoneQueueEntry;
static unsigned phoneQueueCriticalDepth = 0;
static unsigned phoneQueueArrivals = 0;
static void enterWithPhoneArrival(portMUX_TYPE* mux) {
    if (mux == watchedPhoneQueue) {
        if (beforePhoneQueueEntry) {
            auto callback = std::move(beforePhoneQueueEntry);
            beforePhoneQueueEntry = nullptr;
            callback();
        }
        TEST_ASSERT_EQUAL_UINT32(0, phoneQueueCriticalDepth);
        ++phoneQueueCriticalDepth;
        if (phoneQueueArrival && --phoneQueueAccessesUntilArrival == 0) {
            ++phoneQueueArrivals;
            deferredPhoneCallback = std::move(phoneQueueArrival);
            phoneQueueArrival = nullptr;
        }
    }
    taskENTER_CRITICAL(mux);
}
static void exitWithPhoneArrival(portMUX_TYPE* mux) {
    taskEXIT_CRITICAL(mux);
    if (mux == watchedPhoneQueue) {
        TEST_ASSERT_EQUAL_UINT32(1, phoneQueueCriticalDepth);
        --phoneQueueCriticalDepth;
        if (deferredPhoneCallback) {
            auto callback = std::move(deferredPhoneCallback);
            deferredPhoneCallback = nullptr;
            callback();
        }
    }
}
#undef taskENTER_CRITICAL
#undef taskEXIT_CRITICAL
#define taskENTER_CRITICAL(mux) enterWithPhoneArrival(mux)
#define taskEXIT_CRITICAL(mux) exitWithPhoneArrival(mux)
V1BLEClient* instancePtr = nullptr;
#include "../mocks/proxy_radio_host.h"
#include "../../src/ble_proxy.cpp"
#undef taskENTER_CRITICAL
#undef taskEXIT_CRITICAL
#define taskENTER_CRITICAL(mux) ((void)(mux))
#define taskEXIT_CRITICAL(mux) ((void)(mux))
void V1BLEClient::beginClientQuiesce(bool) { connected_.store(false); bleState_ = BLEState::QUIESCING; sessionPublicationGate_.close(); }

#include "../../src/ble_commands.cpp"

void setUp() {
    mock_reset_heap_caps();
    mock_reset_semaphore_state();
    mock_enforce_semaphore_ownership();
    watchedPhoneQueue = nullptr;
    phoneQueueArrival = nullptr;
    deferredPhoneCallback = nullptr;
    beforePhoneQueueEntry = nullptr;
    phoneQueueCriticalDepth = 0;
    phoneQueueAccessesUntilArrival = 0;
    phoneQueueArrivals = 0;
    mock_reset_nimble_state();
    static uint32_t testStartMs = 1000;
    testStartMs += 10000;
    mockMillis = testStartMs;
    mockMicros = 0;
}
void tearDown() {}

namespace {
const uint8_t muteOn[] = {0xAA, 0xDA, 0xE6, 0x34, 0x01, 0x9F, 0xAB};
const uint8_t muteOff[] = {0xAA, 0xDA, 0xE6, 0x35, 0x01, 0xA0, 0xAB};

struct PhoneFixture {
    V1BLEClient client;
    NimBLEClient link;
    NimBLEConnInfo phone;
    NimBLECharacteristic input{V1_COMMAND_WRITE_UUID};
    NimBLERemoteCharacteristic remote{V1_COMMAND_WRITE_UUID};
    V1BLEClient::ProxyServerCallbacks lifecycle{&client};
    V1BLEClient::ProxyWriteCallbacks writer{&client};

    PhoneFixture() {
        TEST_ASSERT_TRUE(client.allocateProxyQueues());
        watchedPhoneQueue = &client.phoneQueueMux_;
        client.bleMutex_ = xSemaphoreCreateMutex();
        link.setConnected(true);
        client.pClient_ = &link;
        client.pCommandChar_ = &remote;
        remote.setWriteEntryHook([]() { TEST_ASSERT_EQUAL_UINT32(0, phoneQueueCriticalDepth); });
        client.connected_.store(true, std::memory_order_release);
        client.sessionGeneration_.store(1, std::memory_order_release);
        client.sessionPublicationGate_.open(1);
        client.onV1DisplayFlowControl(false);
        lifecycle.onConnect(nullptr, phone);
        client.drainProxyCallbackEvents();
    }
    template <size_t N>
    void write(const uint8_t (&packet)[N]) {
        input.setValue(packet, N);
        writer.onWrite(&input, phone);
    }
    void holdMute() {
        const uint8_t request[] = {PACKET_ID_MUTE_ON};
        client.onV1Busy(request, sizeof(request));
    }
    void releaseHold() {
        client.onV1DisplayFlowControl(false);
        client.onV1DisplayFlowControl(false);
        mockMillis += 100;
    }
    void reconnect() {
        lifecycle.onDisconnect(nullptr, phone, 0);
        lifecycle.onConnect(nullptr, phone);
    }
};
}

void test_mutex_mock_distinguishes_resources_and_rejects_owned_mutex() {
    const auto first = xSemaphoreCreateMutex();
    const auto second = xSemaphoreCreateMutex();
    TEST_ASSERT_NOT_EQUAL(first, second);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(first, 0));
    TEST_ASSERT_EQUAL(pdFALSE, xSemaphoreTake(first, 0));
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(second, 0));
    xSemaphoreGive(first);
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(first, 0));
    xSemaphoreGive(first);
    xSemaphoreGive(second);
}

static void drainPhoneCommands(PhoneFixture& f) {
    for (unsigned n = 0; n < 8; ++n) {
        mockMillis += 100;
        f.client.processPhoneCommandQueue();
    }
}

// Feed complete ESP frames through the production phone callback, queues and
// command sender. Observe both mock GATT endpoints, including the phone handle.
struct ProxyExchange : PhoneFixture {
    NimBLECharacteristic notify{V1_DISPLAY_DATA_UUID};

    ProxyExchange() {
        client.proxyEnabled_ = true;
        client.pProxyNotifyChar_ = &notify;
        client.bleNotifyMutex_ = xSemaphoreCreateMutex();
    }

    static std::vector<uint8_t> frame(bool reply, uint8_t id, const std::vector<uint8_t>& payload) {
        std::vector<uint8_t> bytes{0xAA, static_cast<uint8_t>(reply ? 0xD6 : 0xDA),
                                  static_cast<uint8_t>(reply ? 0xEA : 0xE6), id,
                                  static_cast<uint8_t>(payload.size() + 1)};
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        uint8_t sum = 0;
        for (uint8_t byte : bytes) sum += byte;
        bytes.push_back(sum);
        bytes.push_back(0xAB);
        return bytes;
    }

    void command(uint8_t id, const std::vector<uint8_t>& payload = {}) {
        const auto bytes = frame(false, id, payload);
        const auto initial = remote.writeValueCalls();
        input.setValue(bytes.data(), bytes.size());
        writer.onWrite(&input, phone);
        drainPhoneCommands(*this);
        TEST_ASSERT_EQUAL_UINT32(initial + 1, remote.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT32(bytes.size(), remote.lastWriteValue().size());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(bytes.data(), remote.lastWriteValue().data(), bytes.size());
    }

    void reply(uint8_t id, const std::vector<uint8_t>& payload) {
        const auto bytes = frame(true, id, payload);
        client.forwardToProxy(bytes.data(), bytes.size(), 0xB2CE);
        TEST_ASSERT_EQUAL_INT(1, client.processProxyQueue());
        TEST_ASSERT_EQUAL_UINT16(phone.getConnHandle(), g_mock_nimble_state.lastNotifyConnHandle);
        TEST_ASSERT_EQUAL_STRING(V1_DISPLAY_DATA_UUID, g_mock_nimble_state.lastNotifyUuid.c_str());
        TEST_ASSERT_EQUAL_UINT32(bytes.size(), g_mock_nimble_state.lastNotifyData.size());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(bytes.data(), g_mock_nimble_state.lastNotifyData.data(), bytes.size());
        TEST_ASSERT_EQUAL_INT(0, client.processProxyQueue());
    }
};

void test_proxy_forwards_programming_bits_and_fresh_six_byte_replies() {
    ProxyExchange proxy;
    const std::vector<uint8_t> original{0x7F, 0xFF, 0xC3, 0x55, 0xAA, 0xF0};
    for (uint8_t mask : {0x01, 0x02, 0x08}) { // X, K, front laser
        for (bool change : {true, false}) {
            auto value = original;
            if (change) value.front() ^= mask;
            proxy.command(PACKET_ID_WRITE_USER_BYTES, value);
            proxy.command(PACKET_ID_REQ_USER_BYTES);
            proxy.reply(PACKET_ID_RESP_USER_BYTES, value);
        }
    }
}

void test_proxy_forwards_six_sweep_slots_final_commit_and_fresh_table() {
    ProxyExchange proxy;
    for (uint16_t kaUpper : {34300, 34200}) { // edit, then restore
        std::vector<std::vector<uint8_t>> table;
        const uint16_t edges[6][2] = {{24050, 24150}, {34100, kaUpper}, {}, {}, {}, {}};
        for (uint8_t slot = 0; slot < 6; ++slot) {
            const auto [lower, upper] = edges[slot];
            std::vector<uint8_t> row{static_cast<uint8_t>(0x80 | slot),
                                     static_cast<uint8_t>(upper >> 8), static_cast<uint8_t>(upper),
                                     static_cast<uint8_t>(lower >> 8), static_cast<uint8_t>(lower)};
            table.push_back(row);
            if (slot == 5) row[0] |= 0x40;
            proxy.command(PACKET_ID_WRITE_SWEEP_DEFINITION, row);
        }
        proxy.reply(PACKET_ID_RESP_SWEEP_WRITE_RESULT, {0});
        proxy.command(PACKET_ID_REQ_ALL_SWEEP_DEFINITIONS);
        for (const auto& row : table) proxy.reply(PACKET_ID_RESP_SWEEP_DEFINITION, row);
    }
}

void test_phone_write_before_consumer_preserves_fifo() {
    PhoneFixture f;
    f.write(muteOn);
    f.write(muteOff);
    TEST_ASSERT_EQUAL_UINT32(2, f.client.phone2v1QueueCount_);
    mockMillis += 100;
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOn, f.remote.lastWriteValue().data(), sizeof(muteOn));
    drainPhoneCommands(f);
    TEST_ASSERT_EQUAL_UINT32(2, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
    TEST_ASSERT_EQUAL_UINT32(0, f.client.phone2v1QueueCount_);
}

void test_phone_write_during_consumer_copy_is_not_lost() {
    PhoneFixture f;
    f.write(muteOn);
    phoneQueueAccessesUntilArrival = 1;
    phoneQueueArrival = [&]() { f.write(muteOff); };
    mockMillis += 100;
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOn, f.remote.lastWriteValue().data(), sizeof(muteOn));
    drainPhoneCommands(f);
    TEST_ASSERT_EQUAL_UINT32(1, phoneQueueArrivals);
    TEST_ASSERT_EQUAL_UINT32(2, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
    TEST_ASSERT_EQUAL_UINT32(0, f.client.phone2v1QueueCount_);
}

void test_phone_write_after_consumer_preserves_fifo() {
    PhoneFixture f;
    f.write(muteOn);
    mockMillis += 100;
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    f.write(muteOff);
    drainPhoneCommands(f);
    TEST_ASSERT_EQUAL_UINT32(2, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
    TEST_ASSERT_EQUAL_UINT32(0, f.client.phone2v1QueueCount_);
}

void test_phone_write_during_long_header_inspection_is_not_lost() {
    PhoneFixture f;
    NimBLECharacteristic input(V1_COMMAND_WRITE_LONG_UUID);
    NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
    f.client.pCommandCharLong_ = &remote;
    const uint8_t first[] = {0x12, 0xAA, 0xDA, 0xE6, 0x15, 0x06, 0xC0};
    const uint8_t last[] = {0x22, 0x5E, 0x56, 0x5D, 0xF2, 0x48, 0xAB};
    input.setValue(first, sizeof(first)); f.writer.onWrite(&input, f.phone);
    input.setValue(last, sizeof(last)); f.writer.onWrite(&input, f.phone);
    // First access dequeues; second inspects the queued long header.
    phoneQueueAccessesUntilArrival = 2;
    phoneQueueArrival = [&]() { f.write(muteOff); };
    drainPhoneCommands(f);
    TEST_ASSERT_EQUAL_UINT32(1, phoneQueueArrivals);
    TEST_ASSERT_EQUAL_UINT32(2, remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(last, remote.lastWriteValue().data(), sizeof(last));
    TEST_ASSERT_EQUAL_UINT32(1, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
    TEST_ASSERT_EQUAL_UINT32(0, f.client.phone2v1QueueCount_);
}

void test_phone_callback_during_release_rejects_write_and_pins_buffers() {
    PhoneFixture f;
    auto* const queue = f.client.phone2v1Queue_;
    f.input.setGetValueEntryHook([&]() {
        f.client.releaseProxyQueues();
        TEST_ASSERT_TRUE(f.client.proxyQueueLifetime_.releasePending());
        TEST_ASSERT_EQUAL_PTR(queue, f.client.phone2v1Queue_);
        TEST_ASSERT_EQUAL_UINT32(0, g_mock_heap_caps_free_calls);
    });
    f.write(muteOn);
    f.input.setGetValueEntryHook({});
    TEST_ASSERT_EQUAL_UINT32(0, f.client.phone2v1QueueCount_);
    TEST_ASSERT_TRUE(f.client.tryFinalizeProxyQueueRelease());
    TEST_ASSERT_NULL(f.client.phone2v1Queue_);
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_heap_caps_free_calls);
    TEST_ASSERT_TRUE(f.client.allocateProxyQueues());
    f.write(muteOff);
    drainPhoneCommands(f);
    TEST_ASSERT_EQUAL_UINT32(1, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
}

void test_phone_admission_rechecks_queue_detector_and_phone_retirement() {
    for (unsigned owner = 0; owner < 3; ++owner) {
        PhoneFixture f;
        f.write(muteOn);
        unsigned retired = 0;
        beforePhoneQueueEntry = [&]() {
            ++retired;
            if (owner == 0) f.client.releaseProxyQueues();
            else if (owner == 1) {
                f.client.sessionPublicationGate_.close();
                f.client.sessionGeneration_.store(2);
                f.client.sessionPublicationGate_.open(2);
            } else f.reconnect();
        };
        f.write(muteOn); // First gate passed; retirement happens before admission.
        TEST_ASSERT_EQUAL_UINT32(1, retired);
        TEST_ASSERT_EQUAL_UINT32(1, f.client.phone2v1QueueCount_);
        if (owner == 0) {
            TEST_ASSERT_TRUE(f.client.tryFinalizeProxyQueueRelease());
            TEST_ASSERT_TRUE(f.client.allocateProxyQueues());
        }
        drainPhoneCommands(f);
        TEST_ASSERT_EQUAL_UINT32(0, f.remote.writeValueCalls());
        f.write(muteOff);
        drainPhoneCommands(f);
        TEST_ASSERT_EQUAL_UINT32(1, f.remote.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
    }
}

void test_phone_writes_survive_transport_lock_deferral_in_order() {
    PhoneFixture f;
    f.client.bleNotifyMutex_ = xSemaphoreCreateMutex();
    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(f.client.bleNotifyMutex_, 0));
    f.write(muteOn);
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    f.write(muteOff);
    TEST_ASSERT_EQUAL_UINT32(1, f.client.phone2v1QueueCount_);
    TEST_ASSERT_EQUAL_UINT32(0, f.remote.writeValueCalls());
    xSemaphoreGive(f.client.bleNotifyMutex_);
    mockMillis += 100;
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOn, f.remote.lastWriteValue().data(), sizeof(muteOn));
    drainPhoneCommands(f);
    TEST_ASSERT_EQUAL_UINT32(2, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
}

void test_retired_queued_or_pending_phone_mute_cannot_override_new_local_unmute() {
    for (bool pending : {false, true}) {
        for (bool notifyLock : {false, true}) {
            PhoneFixture f;
            if (notifyLock) f.client.bleNotifyMutex_ = xSemaphoreCreateMutex();
            f.holdMute();
            f.write(muteOn);
            if (pending) TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
            TEST_ASSERT_EQUAL_UINT32(0, f.remote.writeValueCalls());
            f.lifecycle.onDisconnect(nullptr, f.phone, 0);
            f.client.drainProxyCallbackEvents();
            mockMillis += 100;
            TEST_ASSERT_EQUAL(SendResult::SENT, f.client.setMuteResult(false));
            f.releaseHold();
            TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
            TEST_ASSERT_EQUAL_UINT32(1, f.remote.writeValueCalls());
            TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
        }
    }
}

void test_same_phone_deferral_preserves_mute_and_rejects_local_unmute() {
    PhoneFixture f;
    f.holdMute();
    f.write(muteOn);
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL(SendResult::FAILED, f.client.setMuteResult(false));
    f.releaseHold();
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOn, f.remote.lastWriteValue().data(), sizeof(muteOn));
}

void test_quick_phone_reconnect_keeps_new_work_and_discards_retired_pending_and_queue() {
    PhoneFixture f;
    const uint32_t v1Generation = f.client.sessionGeneration();
    f.holdMute();
    f.write(muteOn);
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    f.write(muteOn);
    f.reconnect();
    f.write(muteOff);
    f.client.drainProxyCallbackEvents();
    TEST_ASSERT_TRUE(f.client.proxyClientConnected_.load());
    TEST_ASSERT_EQUAL_UINT32(v1Generation, f.client.sessionGeneration());
    f.releaseHold();
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
}

void test_disconnect_callback_retires_phone_work_before_main_loop_drains_event() {
    PhoneFixture f;
    f.write(muteOn);
    f.lifecycle.onDisconnect(nullptr, f.phone, 0);
    TEST_ASSERT_TRUE(f.client.proxyClientConnected_.load()); // UI state is still deferred.
    f.write(muteOn); // Callback after retirement cannot enqueue more old-phone work.
    TEST_ASSERT_EQUAL_UINT32(1, f.client.phone2v1QueueCount_);
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(0, f.remote.writeValueCalls());
}

void test_inflight_old_phone_write_cannot_join_reconnected_phone_session() {
    PhoneFixture f;
    NimBLECharacteristic newInput(V1_COMMAND_WRITE_UUID);
    f.input.setGetValueEntryHook([&]() {
        f.reconnect();
        newInput.setValue(muteOff, sizeof(muteOff));
        f.writer.onWrite(&newInput, f.phone);
    });
    f.write(muteOn); // Captures old generation, resumes enqueue after new write.
    f.input.setGetValueEntryHook({});
    f.client.drainProxyCallbackEvents();
    TEST_ASSERT_EQUAL_UINT32(1, f.client.phone2v1QueueCount_);
    mockMillis += 100;
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
}

void test_connect_while_disabled_cannot_forward_after_proxy_reopens() {
    PhoneFixture f;
    f.client.proxyServerInitialized_ = true;
    f.lifecycle.onDisconnect(nullptr, f.phone, 0);
    TEST_ASSERT_TRUE(f.client.setProxyRuntimeEnabled(false));
    // Delayed connection after advertising stopped, before the next enable.
    f.lifecycle.onConnect(nullptr, f.phone);
    TEST_ASSERT_TRUE(f.client.setProxyRuntimeEnabled(true));
    f.client.drainProxyCallbackEvents();
    TEST_ASSERT_FALSE(f.client.hasActiveProxyPhoneSession());
    f.write(muteOn);
    mockMillis += 100;
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(0, f.remote.writeValueCalls());
    TEST_ASSERT_FALSE(f.client.proxyClientConnected_.load());

    f.reconnect();
    f.client.drainProxyCallbackEvents();
    TEST_ASSERT_TRUE(f.client.hasActiveProxyPhoneSession());
    f.write(muteOff);
    mockMillis += 100;
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, f.remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
}

void test_display_session_requires_connection_in_the_enabled_proxy_lifetime() {
    V1BLEClient client;
    V1BLEClient::ProxyServerCallbacks lifecycle(&client);
    NimBLEServer server;
    NimBLEConnInfo phone;
    server.setPeerDevices({phone.getConnHandle()});
    server.disconnectHandler = [](uint16_t) { return true; }; // Termination accepted, still on air.
    client.pServer_ = &server;
    client.proxyServerInitialized_ = true;
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true));
    TEST_ASSERT_FALSE(client.isConnected());
    TEST_ASSERT_FALSE(client.hasActiveProxyPhoneSession());
    lifecycle.onConnect(&server, phone);
    TEST_ASSERT_TRUE(client.hasActiveProxyPhoneSession());
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(false));
    TEST_ASSERT_TRUE(client.proxyRadioOccupied());
    TEST_ASSERT_FALSE(client.hasActiveProxyPhoneSession());
    lifecycle.onConnect(&server, phone); // Callback delivered after retirement.
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true));
    client.drainProxyCallbackEvents();
    TEST_ASSERT_TRUE(client.proxyRadioOccupied());
    TEST_ASSERT_FALSE(client.hasActiveProxyPhoneSession());
    lifecycle.onDisconnect(&server, phone, 0);
    NimBLEConnInfo newPhone;
    newPhone.setConnHandle(2);
    lifecycle.onConnect(&server, newPhone);
    TEST_ASSERT_TRUE(client.hasActiveProxyPhoneSession());
    lifecycle.onDisconnect(&server, phone, 0); // Delayed disconnect from old handle.
    client.drainProxyCallbackEvents();
    TEST_ASSERT_TRUE(client.hasActiveProxyPhoneSession());
    lifecycle.onDisconnect(&server, newPhone, 0);
    TEST_ASSERT_TRUE(client.proxyRadioOccupied());
    TEST_ASSERT_FALSE(client.hasActiveProxyPhoneSession());
}

void test_delayed_old_disconnect_event_cannot_clear_new_phone() {
    PhoneFixture f;
    f.lifecycle.onDisconnect(nullptr, f.phone, 0);
    V1BLEClient::ProxyCallbackEvent oldDisconnect{};
    TEST_ASSERT_TRUE(f.client.popProxyCallbackEvent(oldDisconnect));
    f.lifecycle.onConnect(nullptr, f.phone);
    f.client.drainProxyCallbackEvents();
    const uint32_t generation = f.client.proxyPhoneSessionGeneration_.load();
    f.client.handleProxyCallbackEvent(oldDisconnect);
    TEST_ASSERT_TRUE(f.client.proxyClientConnected_.load());
    TEST_ASSERT_EQUAL_UINT32(generation, f.client.proxyPhoneSessionGeneration_.load());
    f.write(muteOff);
    mockMillis += 100;
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
}

void test_other_peer_callback_cannot_retire_or_submit_new_phone_work() {
    PhoneFixture f;
    NimBLEConnInfo oldPhone = f.phone;
    f.lifecycle.onDisconnect(nullptr, oldPhone, 0);
    f.phone.setConnHandle(2);
    f.lifecycle.onConnect(nullptr, f.phone);
    f.client.drainProxyCallbackEvents();
    f.lifecycle.onDisconnect(nullptr, oldPhone, 0);
    f.input.setValue(muteOn, sizeof(muteOn));
    f.writer.onWrite(&f.input, oldPhone);
    f.client.drainProxyCallbackEvents();
    TEST_ASSERT_TRUE(f.client.proxyClientConnected_.load());
    TEST_ASSERT_EQUAL_UINT32(0, f.client.phone2v1QueueCount_);
    f.write(muteOff);
    mockMillis += 100;
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, f.remote.lastWriteValue().data(), sizeof(muteOff));
}

void test_indexed_long_owner_and_pending_tail_retire_with_phone_only_disconnect() {
    PhoneFixture f;
    NimBLECharacteristic input(V1_COMMAND_WRITE_LONG_UUID);
    NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
    f.client.pCommandCharLong_ = &remote;
    const uint8_t first[] = {0x12, 0xAA, 0xDA, 0xE6, 0x15, 0x06, 0xC0};
    const uint8_t last[] = {0x22, 0x5E, 0x56, 0x5D, 0xF2, 0x48, 0xAB};
    const uint8_t next[] = {0x11, 0xAA, 0xDA, 0xE6, 0x01, 0x01, 0x6C, 0xAB};
    input.setValue(first, sizeof(first)); f.writer.onWrite(&input, f.phone);
    input.setValue(last, sizeof(last)); f.writer.onWrite(&input, f.phone);
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    f.client.onV1DisplayFlowControl(true);
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    f.reconnect();
    input.setValue(last, sizeof(last)); f.writer.onWrite(&input, f.phone);
    f.client.drainProxyCallbackEvents();
    f.releaseHold();
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, remote.writeValueCalls());
    input.setValue(next, sizeof(next)); f.writer.onWrite(&input, f.phone);
    TEST_ASSERT_EQUAL_INT(0, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_INT(1, f.client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(2, remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(next, remote.lastWriteValue().data(), sizeof(next));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_connect_while_disabled_cannot_forward_after_proxy_reopens);
    RUN_TEST(test_display_session_requires_connection_in_the_enabled_proxy_lifetime);
    RUN_TEST(test_mutex_mock_distinguishes_resources_and_rejects_owned_mutex);
    RUN_TEST(test_proxy_forwards_programming_bits_and_fresh_six_byte_replies);
    RUN_TEST(test_proxy_forwards_six_sweep_slots_final_commit_and_fresh_table);
    RUN_TEST(test_phone_write_before_consumer_preserves_fifo);
    RUN_TEST(test_phone_write_during_consumer_copy_is_not_lost);
    RUN_TEST(test_phone_write_after_consumer_preserves_fifo);
    RUN_TEST(test_phone_write_during_long_header_inspection_is_not_lost);
    RUN_TEST(test_phone_callback_during_release_rejects_write_and_pins_buffers);
    RUN_TEST(test_phone_admission_rechecks_queue_detector_and_phone_retirement);
    RUN_TEST(test_phone_writes_survive_transport_lock_deferral_in_order);
    RUN_TEST(test_retired_queued_or_pending_phone_mute_cannot_override_new_local_unmute);
    RUN_TEST(test_same_phone_deferral_preserves_mute_and_rejects_local_unmute);
    RUN_TEST(test_quick_phone_reconnect_keeps_new_work_and_discards_retired_pending_and_queue);
    RUN_TEST(test_disconnect_callback_retires_phone_work_before_main_loop_drains_event);
    RUN_TEST(test_inflight_old_phone_write_cannot_join_reconnected_phone_session);
    RUN_TEST(test_delayed_old_disconnect_event_cannot_clear_new_phone);
    RUN_TEST(test_other_peer_callback_cannot_retire_or_submit_new_phone_work);
    RUN_TEST(test_indexed_long_owner_and_pending_tail_retire_with_phone_only_disconnect);
    return UNITY_END();
}
