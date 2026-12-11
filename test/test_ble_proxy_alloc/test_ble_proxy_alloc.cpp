#include <unity.h>
#include <atomic>
#include <type_traits>
#include <vector>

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
#define configASSERT(expr) do { if (!(expr)) { TEST_FAIL_MESSAGE("configASSERT failed"); } } while (0)
#endif

#define private public
#include "../../src/ble_client.h"
#undef private



portMUX_TYPE pendingAddrMux = portMUX_INITIALIZER_UNLOCKED;
V1BLEClient* instancePtr = nullptr;

namespace {

SendResult g_sendCommandResult = SendResult::SENT;
std::vector<uint8_t> g_lastSentCommand;
std::vector<uint8_t> g_sentCommandHistory;
uint32_t g_receivedIngressSequence = 0;
uint32_t g_receivedCallbackMillis = 0;
uint32_t g_receivedSessionGeneration = 0;
uint16_t g_receivedCharUuid = 0;
int g_dataCallbackCalls = 0;

void captureV1Data(const uint8_t*, size_t, uint16_t charUuid, uint32_t sessionGeneration,
                   uint32_t callbackMillis, uint32_t ingressSequence) {
    ++g_dataCallbackCalls;
    g_receivedCharUuid = charUuid;
    g_receivedSessionGeneration = sessionGeneration;
    g_receivedCallbackMillis = callbackMillis;
    g_receivedIngressSequence = ingressSequence;
}

void resetPhoneCommandSendState() {
    g_sendCommandResult = SendResult::SENT;
    g_lastSentCommand.clear();
    g_sentCommandHistory.clear();
    g_receivedIngressSequence = 0;
    g_receivedCallbackMillis = 0;
    g_receivedSessionGeneration = 0;
    g_receivedCharUuid = 0;
    g_dataCallbackCalls = 0;
}


SemaphoreHandle_t g_releaseNotifyMutex = nullptr;
V1BLEClient* g_releaseClient = nullptr;
uint32_t g_releaseEpoch = 0;
unsigned proxyCriticalDepth = 0;
bool g_observeProxyQueueFree = false;
bool g_releaseOwnershipValidDuringEveryFree = true;
uint32_t g_observedProxyQueueFreeCalls = 0;

void observeHeapCapsFree(void* ptr) {
    (void)ptr;
    if (g_observeProxyQueueFree) {
        ++g_observedProxyQueueFreeCalls;
        g_releaseOwnershipValidDuringEveryFree =
            g_releaseOwnershipValidDuringEveryFree &&
            mock_semaphore_is_held(g_releaseNotifyMutex) &&
            proxyCriticalDepth == 0 &&
            g_releaseClient->proxyQueue_ == nullptr &&
            g_releaseClient->phone2v1Queue_ == nullptr &&
            !g_releaseClient->proxyQueueLifetime_.accepts(g_releaseEpoch);
    }
}

void observeProxyQueueRelease(V1BLEClient& client) {
    g_releaseNotifyMutex = reinterpret_cast<SemaphoreHandle_t>(0xB1E0u);
    g_releaseClient = &client;
    g_releaseEpoch = client.proxyQueueLifetime_.currentEpoch();
    client.bleNotifyMutex_ = g_releaseNotifyMutex;
    g_observeProxyQueueFree = true;
    g_mock_heap_caps_free_observer = observeHeapCapsFree;
}

}  // namespace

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
    instancePtr = this;
}

V1BLEClient::~V1BLEClient() {
    releaseProxyQueues();
}

void V1BLEClient::setBLEState(BLEState newState) {
    bleState_ = newState;
    stateEnteredMs_ = static_cast<uint32_t>(millis());
    scanStopResultsCleared_ = false;
}

void V1BLEClient::disconnect() {
    connected_.store(false, std::memory_order_relaxed);
}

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

SendResult V1BLEClient::sendCommandWithResult(const uint8_t* data, size_t length) {
    if (data && length > 0) {
        g_lastSentCommand.assign(data, data + length);
        g_sentCommandHistory.push_back(data[0]);
    } else {
        g_lastSentCommand.clear();
    }
    return g_sendCommandResult;
}

SendResult V1BLEClient::sendCharacteristicCommand(NimBLERemoteCharacteristic* characteristic,
    const uint8_t* data, size_t length, bool response, uint32_t, uint8_t, const CommandFlowKey*, LocalAccess) {
    if (characteristic && characteristic == pCommandCharLong_)
        return characteristic->writeValue(data, length, response) ? SendResult::SENT : SendResult::NOT_YET;
    return sendCommandWithResult(data, length);
}
void V1BLEClient::cancelCommand(V1CommandOwner) {}


#include <functional>
static std::function<void()> proxyNotificationTakeHook;
static int takeWithProxyNotificationHook(SemaphoreHandle_t semaphore, TickType_t ticks) {
    const int result = xSemaphoreTake(semaphore, ticks);
    if (proxyNotificationTakeHook) {
        auto hook = std::move(proxyNotificationTakeHook);
        proxyNotificationTakeHook = nullptr;
        hook();
    }
    return result;
}
static void enterWithProxyNotificationHook(portMUX_TYPE* mux) {
    // The same admission-retirement tests cover both the original semaphore
    // boundary and its replacement bounded critical-section boundary.
    if (proxyNotificationTakeHook) {
        auto hook = std::move(proxyNotificationTakeHook);
        proxyNotificationTakeHook = nullptr;
        hook();
    }
    taskENTER_CRITICAL(mux);
    ++proxyCriticalDepth;
}
static void exitWithProxyNotificationHook(portMUX_TYPE* mux) {
    TEST_ASSERT_GREATER_THAN_UINT(0, proxyCriticalDepth);
    --proxyCriticalDepth;
    taskEXIT_CRITICAL(mux);
}
#define xSemaphoreTake takeWithProxyNotificationHook
#undef taskENTER_CRITICAL
#undef taskEXIT_CRITICAL
#define taskENTER_CRITICAL(mux) enterWithProxyNotificationHook(mux)
#define taskEXIT_CRITICAL(mux) exitWithProxyNotificationHook(mux)

#include "../mocks/discovery_radio_host.h"
#include "../../src/client_scan_grant.cpp"
#include "../../src/ble_proxy.cpp"
#undef xSemaphoreTake
#undef taskENTER_CRITICAL
#undef taskEXIT_CRITICAL
#define taskENTER_CRITICAL(mux) ((void)(mux))
#define taskEXIT_CRITICAL(mux) ((void)(mux))
#include "../../src/ble_connection.cpp"

void setUp() {
    resetProxyHost();
    proxyNotificationTakeHook = nullptr;
    proxyCriticalDepth = 0;
    mock_reset_heap_caps();
    mock_reset_semaphore_state();
    mock_reset_nimble_state();
    mockMillis = 0;
    mockMicros = 0;
    resetPhoneCommandSendState();
    g_releaseNotifyMutex = nullptr;
    g_releaseClient = nullptr;
    g_mock_heap_caps_free_observer = nullptr;
    g_observeProxyQueueFree = false;
    g_releaseOwnershipValidDuringEveryFree = true;
    g_observedProxyQueueFreeCalls = 0;
}

void tearDown() {}

namespace {

void connectProxyPhone(V1BLEClient& client) {
    V1BLEClient::ProxyServerCallbacks callbacks(&client);
    NimBLEConnInfo phone;
    callbacks.onConnect(nullptr, phone);
    client.drainProxyCallbackEvents();
}

void admitPhoneCommands(V1BLEClient& client) {
    connectProxyPhone(client);
    client.connected_.store(true, std::memory_order_release);
    client.sessionGeneration_.store(1, std::memory_order_release);
    client.sessionPublicationGate_.open(1);
    client.onV1DisplayFlowControl(false);
}

void openPhoneCommandSession(V1BLEClient& client, NimBLEClient& link) {
    client.pClient_ = &link;
    TEST_ASSERT_TRUE(client.connectToServer());
    link.setConnected(true);
    client.connected_.store(true, std::memory_order_release);
    client.activeConnectionHandle_.store(link.getConnHandle(), std::memory_order_release);
    client.bleState_ = BLEState::CONNECTED;
    connectProxyPhone(client);
    client.onV1DisplayFlowControl(false);
}

void closePhoneCommandSession(V1BLEClient& client, NimBLEClient& link) {
    V1BLEClient::ClientCallbacks callbacks;
    callbacks.onDisconnect(&link, 0);
    link.setConnected(false);
    client.beginClientQuiesce();
    client.processClientQuiesce();
    TEST_ASSERT_EQUAL(BLEState::DISCONNECTED, client.bleState_);
    client.disconnectProxyPhones();
    client.drainProxyCallbackEvents();
}

void preparePhoneCommandSession(V1BLEClient& client, NimBLEClient& link) {
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    client.bleMutex_ = xSemaphoreCreateMutex();
    openPhoneCommandSession(client, link);
}

void writePhoneMute(V1BLEClient& client, NimBLECharacteristic& characteristic) {
    const uint8_t muteOn[] = {0xAA, 0xDA, 0xE6, 0x34, 0x01, 0x9F, 0xAB};
    characteristic.setValue(muteOn, sizeof(muteOn));
    NimBLEConnInfo phone;
    V1BLEClient::ProxyWriteCallbacks callback(&client);
    callback.onWrite(&characteristic, phone);
}

template <size_t N>
void writePhoneCommand(V1BLEClient& client, NimBLECharacteristic& characteristic, const uint8_t (&bytes)[N]) {
    characteristic.setValue(bytes, N);
    NimBLEConnInfo phone;
    V1BLEClient::ProxyWriteCallbacks callback(&client);
    callback.onWrite(&characteristic, phone);
}

}  // namespace

void test_ble_timing_widths_match_short_retries_and_long_lived_proxy_windows() {
    V1BLEClient client;

    TEST_ASSERT_TRUE((std::is_same_v<decltype(client.lastScanStart_), uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<decltype(client.stateEnteredMs_), uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<decltype(client.scanStopRequestedMs_), uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<decltype(client.connectStartMs_), uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<decltype(client.nextConnectAllowedMs_), uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<decltype(client.proxyAdvertisingStartMs_), uint64_t>));
    TEST_ASSERT_TRUE((std::is_same_v<decltype(client.proxyFastAdvertisingUntilMs_), uint64_t>));

    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::SCAN_STOP_SETTLE_MS)>, uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::SCAN_STOP_SETTLE_FRESH_MS)>, uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::CONNECT_TIMEOUT_MS)>, uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::DISCOVERY_TIMEOUT_MS)>, uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::SUBSCRIBE_TIMEOUT_MS)>, uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::PROXY_STABILIZE_MS)>, uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::PROXY_FAST_START_WINDOW_MS)>, uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::PROXY_FAST_RECONNECT_WINDOW_MS)>, uint32_t>));
    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::PROXY_ADV_FAST_MIN_INTERVAL)>, uint16_t>));
    TEST_ASSERT_TRUE((std::is_same_v<std::remove_cv_t<decltype(V1BLEClient::PROXY_ADV_SLOW_MIN_INTERVAL)>, uint16_t>));
}

void test_allocateProxyQueues_prefers_psram_for_both_buffers() {
    V1BLEClient client;
    const uint32_t expectedCaps[] = {
        MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM,
        MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM,
    };

    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    TEST_ASSERT_NOT_NULL(client.proxyQueue_);
    TEST_ASSERT_NOT_NULL(client.phone2v1Queue_);
    TEST_ASSERT_TRUE(client.proxyQueuesInPsram_);
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_heap_caps_malloc_calls);
    TEST_ASSERT_EQUAL_UINT32_ARRAY(expectedCaps, g_mock_heap_caps_malloc_caps_history, 2);
    TEST_ASSERT_EQUAL_UINT32(BleProxyQueueLifetime::kMaxPhoneCommandSize, sizeof(client.phone2v1Queue_[0].data));
    TEST_ASSERT_EQUAL_UINT32(sizeof(*client.phone2v1Queue_) * client.PHONE_CMD_QUEUE_SIZE,
                             g_mock_heap_caps_last_malloc_size);
    TEST_ASSERT_EQUAL_UINT32(0, client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(0, client.phone2v1QueueCount_);
}

void test_allocateProxyQueues_falls_back_to_internal_when_second_psram_allocation_misses() {
    V1BLEClient client;
    const uint32_t psramCaps = MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM;
    const uint32_t internalCaps = MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL;
    const uint32_t expectedCaps[] = {psramCaps, psramCaps, internalCaps};
    g_mock_heap_caps_fail_on_call = 2u;

    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    TEST_ASSERT_EQUAL_UINT32(3, g_mock_heap_caps_malloc_calls);
    TEST_ASSERT_EQUAL_UINT32_ARRAY(expectedCaps, g_mock_heap_caps_malloc_caps_history, 3);
    TEST_ASSERT_EQUAL_UINT32(BleProxyQueueLifetime::kMaxPhoneCommandSize, sizeof(client.phone2v1Queue_[0].data));
    TEST_ASSERT_EQUAL_UINT32(sizeof(*client.phone2v1Queue_) * client.PHONE_CMD_QUEUE_SIZE,
                             g_mock_heap_caps_last_malloc_size);
    TEST_ASSERT_NOT_NULL(client.proxyQueue_);
    TEST_ASSERT_NOT_NULL(client.phone2v1Queue_);
    TEST_ASSERT_FALSE(client.proxyQueuesInPsram_);
}

void test_releaseProxyQueues_defers_when_notify_mutex_is_busy() {
    V1BLEClient client;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    observeProxyQueueRelease(client);
    auto* const proxyQueue = client.proxyQueue_;
    auto* const phoneQueue = client.phone2v1Queue_;
    mock_queue_semaphore_take_result(pdFALSE);

    client.releaseProxyQueues();

    TEST_ASSERT_EQUAL_PTR(proxyQueue, client.proxyQueue_);
    TEST_ASSERT_EQUAL_PTR(phoneQueue, client.phone2v1Queue_);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_heap_caps_free_calls);
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_heap_caps_outstanding_allocations);
    TEST_ASSERT_TRUE(client.proxyQueueLifetime_.releasePending());
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_semaphore_state.takeCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_semaphore_state.giveCalls);
    TEST_ASSERT_EQUAL_PTR(g_releaseNotifyMutex, g_mock_semaphore_state.takeHandles[0]);
}

void test_releaseProxyQueues_defers_while_callback_owns_epoch() {
    V1BLEClient client;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    observeProxyQueueRelease(client);
    auto* const proxyQueue = client.proxyQueue_;
    auto* const phoneQueue = client.phone2v1Queue_;
    {
        BleProxyQueueLifetime::CallbackLease lease(client.proxyQueueLifetime_);
        client.releaseProxyQueues();
        TEST_ASSERT_EQUAL_PTR(proxyQueue, client.proxyQueue_);
        TEST_ASSERT_EQUAL_PTR(phoneQueue, client.phone2v1Queue_);
        TEST_ASSERT_EQUAL_UINT32(0, g_mock_heap_caps_free_calls);
        TEST_ASSERT_TRUE(client.proxyQueueLifetime_.releasePending());
        TEST_ASSERT_EQUAL_UINT32(0, g_mock_semaphore_state.takeCalls);
    }
    TEST_ASSERT_TRUE(client.tryFinalizeProxyQueueRelease());
    TEST_ASSERT_EQUAL_UINT32(2, g_observedProxyQueueFreeCalls);
    TEST_ASSERT_TRUE(g_releaseOwnershipValidDuringEveryFree);
}

void test_releaseProxyQueues_retry_frees_after_busy_mutex_clears() {
    V1BLEClient client;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    observeProxyQueueRelease(client);
    mock_queue_semaphore_take_result(pdFALSE);
    client.releaseProxyQueues();
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_heap_caps_free_calls);
    TEST_ASSERT_TRUE(client.proxyQueueLifetime_.releasePending());

    mock_queue_semaphore_take_result(pdTRUE);
    TEST_ASSERT_TRUE(client.tryFinalizeProxyQueueRelease());

    TEST_ASSERT_NULL(client.proxyQueue_);
    TEST_ASSERT_NULL(client.phone2v1Queue_);
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_heap_caps_free_calls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_heap_caps_outstanding_allocations);
    TEST_ASSERT_FALSE(client.proxyQueueLifetime_.releasePending());
    TEST_ASSERT_EQUAL_UINT32(2, g_observedProxyQueueFreeCalls);
    TEST_ASSERT_TRUE(g_releaseOwnershipValidDuringEveryFree);
    TEST_ASSERT_FALSE(mock_semaphore_is_held(g_releaseNotifyMutex));
}

void test_releaseProxyQueues_detaches_before_free_and_repeated_release_is_harmless() {
    V1BLEClient client;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    observeProxyQueueRelease(client);
    mock_queue_semaphore_take_result(pdTRUE);

    client.releaseProxyQueues();

    TEST_ASSERT_NULL(client.proxyQueue_);
    TEST_ASSERT_NULL(client.phone2v1Queue_);
    TEST_ASSERT_EQUAL_UINT32(2, g_observedProxyQueueFreeCalls);
    TEST_ASSERT_TRUE(g_releaseOwnershipValidDuringEveryFree);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_semaphore_state.takeCalls);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_semaphore_state.giveCalls);
    TEST_ASSERT_EQUAL_PTR(g_releaseNotifyMutex, g_mock_semaphore_state.takeHandles[0]);

    client.releaseProxyQueues();

    TEST_ASSERT_EQUAL_UINT32(2, g_mock_heap_caps_free_calls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_heap_caps_outstanding_allocations);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_semaphore_state.takeCalls);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_semaphore_state.giveCalls);
    TEST_ASSERT_EQUAL_UINT32(2, g_observedProxyQueueFreeCalls);
}

void test_pending_release_gates_queue_producers_and_consumers() {
    V1BLEClient client;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    observeProxyQueueRelease(client);
    client.proxyEnabled_ = true;
    client.proxyClientConnected_.store(true, std::memory_order_relaxed);
    admitPhoneCommands(client);
    const uint8_t notify[] = {0xAA, 0x55, 0x10};
    const uint8_t command[] = {0x11};
    TEST_ASSERT_TRUE(client.enqueuePhoneCommand(command, sizeof(command), 0xB2CE));
    client.forwardToProxy(notify, sizeof(notify), 0xB2CE);
    TEST_ASSERT_EQUAL_UINT32(1, client.phone2v1QueueCount_);
    TEST_ASSERT_EQUAL_UINT32(1, client.proxyQueueCount_);

    mock_queue_semaphore_take_result(pdFALSE);
    client.releaseProxyQueues();
    TEST_ASSERT_TRUE(client.proxyQueueLifetime_.releasePending());

    TEST_ASSERT_FALSE(client.enqueuePhoneCommand(command, sizeof(command), 0xB2CE));
    client.forwardToProxy(notify, sizeof(notify), 0xB2CE);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_INT(0, client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(1, client.phone2v1QueueCount_);
    TEST_ASSERT_EQUAL_UINT32(1, client.proxyQueueCount_);

    mock_queue_semaphore_take_result(pdTRUE);
    TEST_ASSERT_TRUE(client.tryFinalizeProxyQueueRelease());
}

void test_allocateProxyQueues_does_not_overwrite_a_pending_release() {
    V1BLEClient client;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    observeProxyQueueRelease(client);
    auto* const proxyQueue = client.proxyQueue_;
    auto* const phoneQueue = client.phone2v1Queue_;
    const uint32_t mallocCalls = g_mock_heap_caps_malloc_calls;

    mock_queue_semaphore_take_result(pdFALSE);
    client.releaseProxyQueues();
    mock_queue_semaphore_take_result(pdFALSE);

    TEST_ASSERT_FALSE(client.allocateProxyQueues());
    TEST_ASSERT_EQUAL_PTR(proxyQueue, client.proxyQueue_);
    TEST_ASSERT_EQUAL_PTR(phoneQueue, client.phone2v1Queue_);
    TEST_ASSERT_EQUAL_UINT32(mallocCalls, g_mock_heap_caps_malloc_calls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_heap_caps_free_calls);

    mock_queue_semaphore_take_result(pdTRUE);
    TEST_ASSERT_TRUE(client.tryFinalizeProxyQueueRelease());
}

void test_reallocated_queues_reject_callbacks_from_the_previous_epoch() {
    V1BLEClient client;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    observeProxyQueueRelease(client);
    client.proxyEnabled_ = true;
    client.proxyClientConnected_.store(true, std::memory_order_relaxed);
    admitPhoneCommands(client);
    const uint32_t staleEpoch = client.proxyQueueLifetime_.currentEpoch();
    const uint8_t packet[] = {0xAA, 0x55, 0x10};

    mock_queue_semaphore_take_result(pdTRUE);
    client.releaseProxyQueues();
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    TEST_ASSERT_NOT_EQUAL(staleEpoch, client.proxyQueueLifetime_.currentEpoch());

    TEST_ASSERT_FALSE(client.enqueuePhoneCommandForEpoch(packet, sizeof(packet), 0xB2CE, staleEpoch, 1, client.proxyPhoneSessionGeneration_.load()));
    client.forwardToProxyForEpoch(packet, sizeof(packet), 0xB2CE, staleEpoch, 1, client.proxyPhoneSessionGeneration_.load());
    TEST_ASSERT_EQUAL_UINT32(0, client.phone2v1QueueCount_);
    TEST_ASSERT_EQUAL_UINT32(0, client.proxyQueueCount_);

    TEST_ASSERT_TRUE(client.enqueuePhoneCommand(packet, sizeof(packet), 0xB2CE));
    client.forwardToProxy(packet, sizeof(packet), 0xB2CE);
    TEST_ASSERT_EQUAL_UINT32(1, client.phone2v1QueueCount_);
    TEST_ASSERT_EQUAL_UINT32(1, client.proxyQueueCount_);

}

void test_proxy_reallocation_skips_reserved_and_zero_epochs_at_wrap() {
    V1BLEClient client;
    client.proxyQueueLifetime_.lastEpoch_ = UINT32_MAX - 2;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    const uint32_t oldEpoch = client.proxyQueueLifetime_.currentEpoch();
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX - 1, oldEpoch);
    TEST_ASSERT_TRUE(client.proxyQueueLifetime_.accepts(oldEpoch));

    client.releaseProxyQueues();
    TEST_ASSERT_FALSE(client.proxyQueueLifetime_.accepts(oldEpoch));
    TEST_ASSERT_TRUE(client.allocateProxyQueues());

    TEST_ASSERT_EQUAL_UINT32(1, client.proxyQueueLifetime_.currentEpoch());
    TEST_ASSERT_TRUE(client.proxyQueueLifetime_.accepts(1));
    TEST_ASSERT_FALSE(client.proxyQueueLifetime_.accepts(0));
    TEST_ASSERT_FALSE(client.proxyQueueLifetime_.accepts(UINT32_MAX));
    TEST_ASSERT_FALSE(client.proxyQueueLifetime_.accepts(oldEpoch));
}

void test_missing_phone_queue_rejects_command() {
    V1BLEClient client;
    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    admitPhoneCommands(client);
    heap_caps_free(client.phone2v1Queue_);
    client.phone2v1Queue_ = nullptr;
    const uint32_t queueEpoch = client.proxyQueueLifetime_.currentEpoch();

    TEST_ASSERT_TRUE(client.proxyQueueLifetime_.accepts(queueEpoch));

    const uint8_t packet[] = {0x11};
    TEST_ASSERT_FALSE(client.enqueuePhoneCommandForEpoch(packet, sizeof(packet), 0xB2CE, queueEpoch, 1, client.proxyPhoneSessionGeneration_.load()));

}

void test_runtime_disable_closes_epoch_admission_before_queue_release() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = client.initProxyServer("Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    const uint32_t epoch = client.proxyQueueLifetime_.currentEpoch();
    TEST_ASSERT_TRUE(client.proxyQueueLifetime_.accepts(epoch));

    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(false));

    TEST_ASSERT_FALSE(client.proxyQueueLifetime_.accepts(epoch));
    TEST_ASSERT_FALSE(client.proxyEnabled_);
}

void test_proxy_host_revalidates_grant_on_dispatch_and_preserves_new_controller() {
    V1BLEClient client;
    client.proxyServerInitialized_ = client.initProxyServer("Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    client.hostAdvertising_.allow(true);
    client.startProxyAdvertising();
    TEST_ASSERT_FALSE(client.isProxyRadioQuiet());
    TEST_ASSERT_FALSE(client.isProxyAdvertising());
    ++mockProxyGrant;
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyRadioQuiet());
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.startAdvertisingCalls);

    client.startProxyAdvertising();
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    client.stopProxyAdvertising();
    ++mockProxyController;
    // Controller reset and a successor advertiser before old work is dispatched.
    g_mock_nimble_state.advertising = true;
    drainProxyHost();
    TEST_ASSERT_TRUE(client.isProxyAdvertising());
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.stopAdvertisingCalls);
}

void test_registration_reuses_six_characteristics_without_an_advertising_pulse() {
    V1BLEClient client;
    TEST_ASSERT_FALSE(client.setProxyRuntimeEnabled(true));
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.createServerCalls);
    client.proxyServerInitialized_ = client.initProxyServer("Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    TEST_ASSERT_EQUAL_UINT32(6, g_mock_nimble_state.createCharacteristicCalls);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.registerServerCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.startAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.stopAdvertisingCalls);
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(false));
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true));
    TEST_ASSERT_TRUE(client.proxyEnabled_);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.registerServerCalls);
    client.hostAdvertising_.allow(true);
    client.startProxyAdvertising();
    drainProxyHost();
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.startAdvertisingCalls);
}

void test_failed_registration_releases_queues_and_defers_enable_until_fresh_boot() {
    V1BLEClient client;
    g_mock_nimble_state.registerServerResult = false;
    TEST_ASSERT_FALSE(client.initProxyServer("Proxy"));
    TEST_ASSERT_NULL(client.proxyQueue_);
    TEST_ASSERT_NULL(client.phone2v1Queue_);
    g_mock_nimble_state.registerServerResult = true;
    TEST_ASSERT_FALSE(client.initProxyServer("Proxy"));
    TEST_ASSERT_FALSE(client.setProxyRuntimeEnabled(true));
    TEST_ASSERT_FALSE(client.proxyEnabled_);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.registerServerCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.startAdvertisingCalls);
}

void test_initProxyServer_full_allocation_failure_disables_proxy_before_server_creation() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    g_mock_heap_caps_fail_call_mask = 0x0Fu;

    TEST_ASSERT_FALSE(client.initProxyServer("Proxy"));
    TEST_ASSERT_FALSE(client.proxyEnabled_);
    TEST_ASSERT_NULL(client.proxyQueue_);
    TEST_ASSERT_NULL(client.phone2v1Queue_);
    TEST_ASSERT_FALSE(client.proxyQueuesInPsram_);
    TEST_ASSERT_EQUAL_UINT32(4, g_mock_heap_caps_malloc_calls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.createServerCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.createServiceCalls);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.createCharacteristicCalls);
}

void test_initProxyServer_partial_failure_frees_partial_allocation_and_resets_state() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    g_mock_heap_caps_fail_call_mask = (1u << 1) | (1u << 2);

    TEST_ASSERT_FALSE(client.initProxyServer("Proxy"));
    TEST_ASSERT_FALSE(client.proxyEnabled_);
    TEST_ASSERT_NULL(client.proxyQueue_);
    TEST_ASSERT_NULL(client.phone2v1Queue_);
    TEST_ASSERT_FALSE(client.proxyQueuesInPsram_);
    TEST_ASSERT_EQUAL_UINT32(3, g_mock_heap_caps_malloc_calls);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_heap_caps_free_calls);
    TEST_ASSERT_EQUAL_UINT32(0, client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(0, client.phone2v1QueueCount_);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.createServerCalls);
}

void test_phone_command_checks_length_before_admission() {
    V1BLEClient client;

    TEST_ASSERT_FALSE(client.enqueuePhoneCommand(nullptr, 0, 0xB2CE));

    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    admitPhoneCommands(client);
    uint8_t data[BleProxyQueueLifetime::kMaxPhoneCommandSize + 1];
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = static_cast<uint8_t>(i + 1);
    TEST_ASSERT_FALSE(client.enqueuePhoneCommand(data, sizeof(data), 0xB2CE));
    TEST_ASSERT_EQUAL_UINT32(0, client.phone2v1QueueCount_);
    const size_t limit = BleProxyQueueLifetime::kMaxPhoneCommandSize;
    TEST_ASSERT_TRUE(client.enqueuePhoneCommand(data, limit, 0xB2CE));
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(limit, g_lastSentCommand.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(data, g_lastSentCommand.data(), limit);

}

void test_phone_command_overflow_drops_oldest_and_keeps_newest() {
    V1BLEClient client;

    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    admitPhoneCommands(client);

    for (uint8_t i = 1; i <= V1BLEClient::PHONE_CMD_QUEUE_SIZE + 1; ++i) {
        TEST_ASSERT_TRUE(client.enqueuePhoneCommand(&i, 1, 0xB2CE));
    }

    TEST_ASSERT_EQUAL_UINT32(V1BLEClient::PHONE_CMD_QUEUE_SIZE, client.phone2v1QueueCount_);

    while (client.processPhoneCommandQueue() == 1) {
        // Processing the next queued command is the loop condition.
    }

    TEST_ASSERT_EQUAL_UINT32(V1BLEClient::PHONE_CMD_QUEUE_SIZE, g_sentCommandHistory.size());
    TEST_ASSERT_EQUAL_UINT8(2, g_sentCommandHistory.front());
    TEST_ASSERT_EQUAL_UINT8(V1BLEClient::PHONE_CMD_QUEUE_SIZE + 1, g_sentCommandHistory.back());
}

void test_phone_command_reports_ble_failure() {
    V1BLEClient client;
    const uint8_t cmd[] = {0x22};

    TEST_ASSERT_TRUE(client.allocateProxyQueues());
    admitPhoneCommands(client);
    TEST_ASSERT_TRUE(client.enqueuePhoneCommand(cmd, sizeof(cmd), 0xB2CE));

    g_sendCommandResult = SendResult::FAILED;
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());

}

void test_proxy_app_connect_defers_conn_param_update_until_drained() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = client.initProxyServer("Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    TEST_ASSERT_NOT_NULL(client.pServer_);
    client.pServer_->setConnectedCount(1);

    V1BLEClient::ProxyServerCallbacks callbacks(&client);
    NimBLEConnInfo connInfo;
    callbacks.onConnect(client.pServer_, connInfo);

    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.updateConnParamsCalls);
    TEST_ASSERT_FALSE(client.proxyClientConnected_.load(std::memory_order_relaxed));

    client.drainProxyCallbackEvents();

    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.updateConnParamsCalls);
    TEST_ASSERT_TRUE(client.proxyClientConnected_.load(std::memory_order_relaxed));
    TEST_ASSERT_TRUE(client.proxyClientConnectedOnceThisBoot_);
    TEST_ASSERT_EQUAL_UINT32(0, client.proxyFastAdvertisingUntilMs_);
}

void test_proxy_app_disconnect_only_clears_state_when_drained() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = client.initProxyServer("Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    client.connected_.store(true, std::memory_order_relaxed);
    connectProxyPhone(client);
    client.pServer_->setConnectedCount(0);
    mockMillis = 1234;
    const uint32_t startAdvertisingCallsBefore = g_mock_nimble_state.startAdvertisingCalls;

    V1BLEClient::ProxyServerCallbacks callbacks(&client);
    NimBLEConnInfo connInfo;
    callbacks.onDisconnect(client.pServer_, connInfo, 19);

    TEST_ASSERT_TRUE(client.proxyClientConnected_.load(std::memory_order_relaxed));
    TEST_ASSERT_EQUAL_UINT32(startAdvertisingCallsBefore, g_mock_nimble_state.startAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT32(0, client.proxyAdvertisingStartMs_);

    client.drainProxyCallbackEvents();

    TEST_ASSERT_FALSE(client.proxyClientConnected_.load(std::memory_order_relaxed));
    TEST_ASSERT_EQUAL_UINT32(startAdvertisingCallsBefore, g_mock_nimble_state.startAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT32(0, client.proxyAdvertisingStartMs_);
    TEST_ASSERT_EQUAL_UINT32(mockMillis + V1BLEClient::PROXY_FAST_RECONNECT_WINDOW_MS,
                             client.proxyFastAdvertisingUntilMs_);
}

void test_proxy_advertising_downshifts_from_fast_to_slow_cadence() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = client.initProxyServer("Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    client.connected_.store(true, std::memory_order_relaxed);
    mockMillis = 1000;

    TEST_ASSERT_FALSE(g_mock_nimble_state.advertising);
    client.hostAdvertising_.allow(true);
    client.startProxyAdvertising();
    drainProxyHost();

    TEST_ASSERT_TRUE(g_mock_nimble_state.advertising);
    TEST_ASSERT_TRUE(client.proxyAdvertisingFastCadence_);
    TEST_ASSERT_EQUAL_UINT16(V1BLEClient::PROXY_ADV_FAST_MIN_INTERVAL,
                             g_mock_nimble_state.minInterval);
    TEST_ASSERT_EQUAL_UINT16(V1BLEClient::PROXY_ADV_FAST_MAX_INTERVAL,
                             g_mock_nimble_state.maxInterval);

    const uint32_t startsBeforeDownshift = g_mock_nimble_state.startAdvertisingCalls;
    const uint32_t stopsBeforeDownshift = g_mock_nimble_state.stopAdvertisingCalls;
    mockMillis = client.proxyFastAdvertisingUntilMs_ + 1;
    client.refreshProxyAdvertisingCadence(mockMillis);
    drainProxyHost();

    TEST_ASSERT_TRUE(g_mock_nimble_state.advertising);
    TEST_ASSERT_FALSE(client.proxyAdvertisingFastCadence_);
    TEST_ASSERT_EQUAL_UINT16(V1BLEClient::PROXY_ADV_SLOW_MIN_INTERVAL,
                             g_mock_nimble_state.minInterval);
    TEST_ASSERT_EQUAL_UINT16(V1BLEClient::PROXY_ADV_SLOW_MAX_INTERVAL,
                             g_mock_nimble_state.maxInterval);
    TEST_ASSERT_EQUAL_UINT32(startsBeforeDownshift + 1, g_mock_nimble_state.startAdvertisingCalls);
    TEST_ASSERT_EQUAL_UINT32(stopsBeforeDownshift + 1, g_mock_nimble_state.stopAdvertisingCalls);
}

void test_proxy_advertising_window_stays_expired_while_advertising_is_suppressed() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = client.initProxyServer("Proxy");
    client.connected_.store(true);
    // A deadline of exactly 2^32 used to look like an unarmed window.
    mockMillis = (1ULL << 32) - client.PROXY_FAST_START_WINDOW_MS;
    client.hostAdvertising_.allow(true);
    client.startProxyAdvertising();
    drainProxyHost();
    TEST_ASSERT_TRUE(client.proxyAdvertisingFastCadence_);
    client.stopProxyAdvertising();
    drainProxyHost();
    mockMillis += (1ULL << 32) * 3 + client.PROXY_FAST_START_WINDOW_MS + 1;
    client.hostAdvertising_.allow(true);
    client.startProxyAdvertising();
    drainProxyHost();
    TEST_ASSERT_FALSE(client.proxyAdvertisingFastCadence_);
    TEST_ASSERT_EQUAL_UINT16(client.PROXY_ADV_SLOW_MIN_INTERVAL, g_mock_nimble_state.minInterval);
    mockMillis += (1ULL << 31);
    client.refreshProxyAdvertisingCadence(mockMillis);
    drainProxyHost();
    TEST_ASSERT_FALSE(client.proxyAdvertisingFastCadence_);

    V1BLEClient::ProxyServerCallbacks callbacks(&client);
    NimBLEConnInfo phone;
    callbacks.onConnect(client.pServer_, phone);
    callbacks.onDisconnect(client.pServer_, phone, 0);
    client.drainProxyCallbackEvents();
    client.refreshProxyAdvertisingCadence(mockMillis);
    drainProxyHost();
    TEST_ASSERT_TRUE(client.proxyAdvertisingFastCadence_);
    TEST_ASSERT_EQUAL_UINT16(client.PROXY_ADV_FAST_MIN_INTERVAL, g_mock_nimble_state.minInterval);
    mockMillis += client.PROXY_FAST_RECONNECT_WINDOW_MS;
    client.refreshProxyAdvertisingCadence(mockMillis);
    drainProxyHost();
    TEST_ASSERT_FALSE(client.proxyAdvertisingFastCadence_);
}

void test_shortened_proxy_name_preserves_complete_utf8_characters() {
    V1BLEClient client;
    client.proxyServerInitialized_ = client.initProxyServer("V1-Proxy");
    // The last code point of the saved name straddles the 29-byte scan field.
    const std::string car = "\xF0\x9F\x9A\x97";
    const std::string prefix(27, 'a');
    const auto fullName = prefix + car;
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, fullName.c_str()));
    TEST_ASSERT_EQUAL_STRING(fullName.c_str(), g_mock_nimble_state.deviceName.c_str());
    TEST_ASSERT_EQUAL_STRING(prefix.c_str(), g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_FALSE(g_mock_nimble_state.scanResponseNameComplete);

    // A whole character ending exactly at 29 bytes fits as a complete name.
    const auto exactFit = std::string(25, 'a') + car;
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, exactFit.c_str()));
    TEST_ASSERT_EQUAL_STRING(exactFit.c_str(), g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_TRUE(g_mock_nimble_state.scanResponseNameComplete);
}

void test_recovered_proxy_name_replaces_the_provisional_radio_name() {
    V1BLEClient client;
    client.proxyServerInitialized_ = client.initProxyServer("V1-Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    NimBLEDevice::setDeviceName("V1-Proxy");
    TEST_ASSERT_EQUAL_STRING("V1-Proxy", g_mock_nimble_state.advertisementName.c_str());
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, "Car-A"));
    TEST_ASSERT_EQUAL_STRING("Car-A", g_mock_nimble_state.advertisementName.c_str());
    TEST_ASSERT_EQUAL_STRING("Car-A", g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_EQUAL_STRING("Car-A", g_mock_nimble_state.deviceName.c_str());

    // The full name only fits in the scan response. Drop the old short name.
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, "WeekendCar01"));
    TEST_ASSERT_TRUE(g_mock_nimble_state.advertisementName.empty());
    TEST_ASSERT_EQUAL_STRING("WeekendCar01", g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_EQUAL_STRING("WeekendCar01", g_mock_nimble_state.deviceName.c_str());

    const std::string longest(32, 'a');
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, longest.c_str()));
    TEST_ASSERT_EQUAL_STRING(longest.c_str(), g_mock_nimble_state.deviceName.c_str());
    TEST_ASSERT_EQUAL_STRING(longest.substr(0, 29).c_str(), g_mock_nimble_state.scanResponseName.c_str());
}

void test_default_settings_sync_preserves_the_adopted_detector_name() {
    V1BLEClient client;
    client.proxyServerInitialized_ = client.initProxyServer("V1-Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    client.adoptV1AdvertisedNameForProxy("Detector");
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, "V1-Proxy"));
    TEST_ASSERT_EQUAL_STRING("Detector", client.proxyName_.c_str());
    TEST_ASSERT_EQUAL_STRING("Detector", g_mock_nimble_state.scanResponseName.c_str());

    // Explicitly saving the same text takes ownership of the name.
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, "Detector"));
    client.adoptV1AdvertisedNameForProxy("Next detector");
    TEST_ASSERT_EQUAL_STRING("Detector", g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_TRUE(client.setProxyRuntimeEnabled(true, "V1-Proxy"));
    TEST_ASSERT_EQUAL_STRING("V1-Proxy", g_mock_nimble_state.scanResponseName.c_str());
    client.adoptV1AdvertisedNameForProxy("Next detector");
    TEST_ASSERT_EQUAL_STRING("Next detector", g_mock_nimble_state.scanResponseName.c_str());
}

void test_proxy_default_name_adopts_v1_advertised_name() {
    V1BLEClient client;
    client.proxyName_ = "V1-Proxy";
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = client.initProxyServer("V1-Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);

    client.adoptV1AdvertisedNameForProxy("V1C-LE-Test");

    TEST_ASSERT_EQUAL_STRING("V1C-LE-Test", client.proxyName_.c_str());
    TEST_ASSERT_EQUAL_STRING("V1C-LE-Test", g_mock_nimble_state.deviceName.c_str());
    TEST_ASSERT_TRUE(g_mock_nimble_state.advertisementName.empty());
    TEST_ASSERT_EQUAL_STRING("V1C-LE-Test", g_mock_nimble_state.scanResponseName.c_str());
}

void test_proxy_custom_name_does_not_adopt_v1_advertised_name() {
    V1BLEClient client;
    client.proxyName_ = "Custom-App";
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = client.initProxyServer("Custom-App");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);

    client.adoptV1AdvertisedNameForProxy("V1C-LE-Test");

    TEST_ASSERT_EQUAL_STRING("Custom-App", client.proxyName_.c_str());
    TEST_ASSERT_TRUE(g_mock_nimble_state.advertisementName.empty());
    TEST_ASSERT_EQUAL_STRING("Custom-App", g_mock_nimble_state.scanResponseName.c_str());
}

void test_proxy_keeps_appearance_in_the_scan_response() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    TEST_ASSERT_TRUE(client.initProxyServer("V1G2P602"));

    TEST_ASSERT_EQUAL_STRING("V1G2P602", g_mock_nimble_state.advertisementName.c_str());
    TEST_ASSERT_EQUAL_UINT16(0, g_mock_nimble_state.advertisementAppearance);
    TEST_ASSERT_EQUAL_STRING("V1G2P602", g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_EQUAL_UINT16(0x0C80, g_mock_nimble_state.scanResponseAppearance);
}

void test_proxy_appearance_at_scan_response_name_limit() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    std::string name(25, 'x');
    TEST_ASSERT_TRUE(client.initProxyServer(name.c_str()));
    TEST_ASSERT_EQUAL_STRING(name.c_str(), g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_EQUAL_UINT16(0x0C80, g_mock_nimble_state.scanResponseAppearance);
    TEST_ASSERT_EQUAL_UINT16(0, g_mock_nimble_state.advertisementAppearance);

    name += 'x';
    client.configureProxyAdvertisingPayload(name.c_str());
    TEST_ASSERT_EQUAL_STRING(name.c_str(), g_mock_nimble_state.scanResponseName.c_str());
    TEST_ASSERT_EQUAL_UINT16(0, g_mock_nimble_state.scanResponseAppearance);
    TEST_ASSERT_EQUAL_UINT16(0x0C80, g_mock_nimble_state.advertisementAppearance);
}

void test_forward_to_proxy_immediate_queues_until_main_loop_send() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = client.initProxyServer("Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    client.proxyClientConnected_.store(true, std::memory_order_relaxed);
    client.bleNotifyMutex_ = xSemaphoreCreateMutex();
    admitPhoneCommands(client);
    const uint8_t data[] = {0xAA, 0x55, 0x10, 0x41, 0x00};

    client.forwardToProxy(data, sizeof(data), 0xB4E0);

    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.characteristicNotifyCalls);
    TEST_ASSERT_EQUAL_UINT32(1, client.proxyQueueCount_);

    TEST_ASSERT_EQUAL_INT(1, client.processProxyQueue());

    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.characteristicNotifyCalls);
    TEST_ASSERT_EQUAL_UINT32(0, client.proxyQueueCount_);
}

void test_proxy_write_callback_queues_command() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLECharacteristic writeCharacteristic(V1_COMMAND_WRITE_UUID);
    const uint8_t command[] = {0x11, 0x22};
    writeCharacteristic.setValue(command, sizeof(command));
    NimBLEConnInfo connInfo;
    V1BLEClient::ProxyWriteCallbacks callbacks(&client);

    callbacks.onWrite(&writeCharacteristic, connInfo);

    TEST_ASSERT_EQUAL_UINT32(1, client.phone2v1QueueCount_);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(command, g_lastSentCommand.data(), sizeof(command));
}

void test_indexed_phone_request_waits_for_busy_release() {
    // Run both long-write lock paths through the real phone callback and queue.
    for (bool notifyLock : {false, true}) {
        V1BLEClient client;
        NimBLEClient link;
        preparePhoneCommandSession(client, link);
        if (notifyLock) client.bleNotifyMutex_ = xSemaphoreCreateMutex();
        NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
        client.pCommandCharLong_ = &remote;
        NimBLECharacteristic input(V1_COMMAND_WRITE_LONG_UUID);
        NimBLEConnInfo phone;
        V1BLEClient::ProxyWriteCallbacks callback(&client);
        const uint8_t request[] = {0x11, 0xAA, 0xDA, 0xE6, 0x01, 0x01, 0x6C, 0xAB};
        const uint8_t busy[] = {0x01};
        client.onV1Busy(busy, sizeof(busy));
        input.setValue(request, sizeof(request));
        callback.onWrite(&input, phone);

        TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
        TEST_ASSERT_EQUAL_UINT32(0, remote.writeValueCalls());
        client.onV1DisplayFlowControl(false);
        TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
        TEST_ASSERT_EQUAL_UINT32(0, remote.writeValueCalls());
        client.onV1DisplayFlowControl(false);
        TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
        TEST_ASSERT_EQUAL_UINT32(1, remote.writeValueCalls());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(request, remote.lastWriteValue().data(), sizeof(request));
    }
}

void test_long_phone_framing_preserves_raw_and_destination_pacing() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
    client.pCommandCharLong_ = &remote;
    NimBLECharacteristic input(V1_COMMAND_WRITE_LONG_UUID);
    const uint8_t raw[] = {0xAA, 0xDA, 0xE6, 0x01, 0x01, 0x6C, 0xAB};
    const uint8_t indexed[] = {0x11, 0xAA, 0xDA, 0xE6, 0x01, 0x01, 0x6C, 0xAB};
    const uint8_t busy[] = {0x01};
    client.onV1Busy(busy, sizeof(busy));
    writePhoneCommand(client, input, raw);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(0, remote.writeValueCalls());
    client.onV1DisplayFlowControl(false);
    client.onV1DisplayFlowControl(true);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    client.onV1DisplayFlowControl(false);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(raw, remote.lastWriteValue().data(), sizeof(raw));

    // An unrelated request ID equal to the origin byte must not block reqVersion.
    const uint8_t unrelatedBusy[] = {0xE6};
    client.onV1Busy(unrelatedBusy, sizeof(unrelatedBusy));
    writePhoneCommand(client, input, indexed);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(indexed, remote.lastWriteValue().data(), sizeof(indexed));

    client.onV1Busy(busy, sizeof(busy));
    client.onV1DisplayFlowControl(true);
    // V1connection's version request (matching destination/origin IDs) is
    // independent of V1 time slices and request holds in either envelope.
    const uint8_t connectionRaw[] = {0xAA, 0xD6, 0xE6, 0x01, 0x01, 0x68, 0xAB};
    const uint8_t connectionIndexed[] = {0x11, 0xAA, 0xD6, 0xE6, 0x01, 0x01, 0x68, 0xAB};
    writePhoneCommand(client, input, connectionRaw);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    writePhoneCommand(client, input, connectionIndexed);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(connectionIndexed, remote.lastWriteValue().data(), sizeof(connectionIndexed));
}

void test_indexed_phone_continuation_keeps_request_hold_and_queue_order() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
    client.pCommandCharLong_ = &remote;
    NimBLECharacteristic input(V1_COMMAND_WRITE_LONG_UUID);
    // A complete reqWriteSweepDefinition for index 0, 24050..24150 MHz,
    // commit set. Split this valid 12-byte request into two supported indexed
    // pieces to test continuation ownership; no vendor use of this split is
    // claimed. The complete ESP frame is AA DA E6 15 06 C0 5E 56 5D F2 48 AB.
    const uint8_t first[] = {0x12, 0xAA, 0xDA, 0xE6, 0x15, 0x06, 0xC0};
    const uint8_t last[] = {0x22, 0x5E, 0x56, 0x5D, 0xF2, 0x48, 0xAB};
    const uint8_t next[] = {0x11, 0xAA, 0xDA, 0xE6, 0x01, 0x01, 0x6C, 0xAB};
    writePhoneCommand(client, input, first);
    writePhoneCommand(client, input, last);
    writePhoneCommand(client, input, next);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    client.onV1DisplayFlowControl(true);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(1, client.phone2v1QueueCount_);
    client.onV1RequestNotProcessed(0x15);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    const uint8_t busy[] = {0x15};
    client.onV1Busy(busy, sizeof(busy));
    client.onV1DisplayFlowControl(false);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, remote.writeValueCalls());
    client.onV1DisplayFlowControl(false);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(last, remote.lastWriteValue().data(), sizeof(last));
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(next, remote.lastWriteValue().data(), sizeof(next));
    TEST_ASSERT_EQUAL_UINT32(3, remote.writeValueCalls());
}

void test_indexed_phone_transport_retries_do_not_advance_continuations() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
    client.pCommandCharLong_ = &remote;
    NimBLECharacteristic input(V1_COMMAND_WRITE_LONG_UUID);
    const uint8_t first[] = {0x12, 0xAA, 0xDA, 0xE6, 0x15, 0x06, 0xC0};
    const uint8_t last[] = {0x22, 0x5E, 0x56, 0x5D, 0xF2, 0x48, 0xAB};
    writePhoneCommand(client, input, first);
    writePhoneCommand(client, input, last);
    remote.setWriteValueResult(false);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(first, remote.lastWriteValue().data(), sizeof(first));
    remote.setWriteValueResult(true);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    remote.setWriteValueResult(false);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(last, remote.lastWriteValue().data(), sizeof(last));
    remote.setWriteValueResult(true);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(last, remote.lastWriteValue().data(), sizeof(last));
    TEST_ASSERT_EQUAL_UINT32(5, remote.writeValueCalls());
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
}

void test_indexed_phone_split_header_and_reordered_chunks_keep_their_owner() {
    // The same complete sweep request as the continuation test, fragmented at
    // every header byte. Test both ordered and tail-first callback delivery.
    for (bool tailFirst : {false, true}) {
        V1BLEClient client;
        NimBLEClient link;
        preparePhoneCommandSession(client, link);
        NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
        client.pCommandCharLong_ = &remote;
        NimBLECharacteristic input(V1_COMMAND_WRITE_LONG_UUID);
        const uint8_t first[] = {0x14, 0xAA};
        const uint8_t second[] = {0x24, 0xDA};
        const uint8_t third[] = {0x34, 0xE6};
        const uint8_t last[] = {0x44, 0x15, 0x06, 0xC0, 0x5E, 0x56, 0x5D, 0xF2, 0x48, 0xAB};
        if (tailFirst) writePhoneCommand(client, input, last);
        else writePhoneCommand(client, input, first);
        TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
        TEST_ASSERT_EQUAL_UINT32(0, remote.writeValueCalls());
        writePhoneCommand(client, input, second);
        writePhoneCommand(client, input, third);
        if (tailFirst) writePhoneCommand(client, input, first);
        else writePhoneCommand(client, input, last);
        const uint8_t busy[] = {0x15};
        client.onV1Busy(busy, sizeof(busy));
        TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
        client.onV1DisplayFlowControl(false);
        TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
        client.onV1DisplayFlowControl(false);
        TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
        TEST_ASSERT_EQUAL_UINT8(tailFirst ? 0x44 : 0x14, remote.lastWriteValue()[0]);
        TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(second, remote.lastWriteValue().data(), sizeof(second));
        TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(third, remote.lastWriteValue().data(), sizeof(third));
        TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
        TEST_ASSERT_EQUAL_UINT8(tailFirst ? 0x14 : 0x44, remote.lastWriteValue()[0]);
        TEST_ASSERT_EQUAL_UINT32(4, remote.writeValueCalls());
    }
}

void test_indexed_phone_tenth_chunk_is_not_a_raw_esp_header() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
    client.pCommandCharLong_ = &remote;
    NimBLECharacteristic input(V1_COMMAND_WRITE_LONG_UUID);
    const uint8_t frame[] = {0xAA, 0xDA, 0xE6, 0x15, 0x06, 0xC0, 0x5E, 0x56, 0x5D, 0xF2, 0x48, 0xAB};
    // Fragment the valid sweep request into ten pieces, each within the
    // indexed 1..19-byte payload bounds. The tenth prefix is also 0xAA.
    for (uint8_t part = 0; part < 9; ++part) {
        const uint8_t chunk[] = {static_cast<uint8_t>(((part + 1) << 4) | 10), frame[part]};
        writePhoneCommand(client, input, chunk);
    }
    const uint8_t last[] = {0xAA, 0xF2, 0x48, 0xAB};
    writePhoneCommand(client, input, last);
    for (int part = 0; part < 9; ++part) TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    client.onV1DisplayFlowControl(true);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(9, remote.writeValueCalls());
    client.onV1DisplayFlowControl(false);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(last, remote.lastWriteValue().data(), sizeof(last));
    TEST_ASSERT_EQUAL_UINT32(10, remote.writeValueCalls());
}

void test_incomplete_indexed_header_cannot_block_a_later_short_command() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
    client.pCommandCharLong_ = &remote;
    NimBLECharacteristic longInput(V1_COMMAND_WRITE_LONG_UUID);
    NimBLECharacteristic shortInput(V1_COMMAND_WRITE_UUID);
    const uint8_t orphan[] = {0x22, 0x5E, 0x56, 0x5D, 0xF2, 0x48, 0xAB};
    const uint8_t next[] = {0xAA, 0xDA, 0xE6, 0x01, 0x01, 0x6C, 0xAB};
    writePhoneCommand(client, longInput, orphan);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    writePhoneCommand(client, shortInput, next);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(next, g_lastSentCommand.data(), sizeof(next));
    TEST_ASSERT_EQUAL_UINT32(0, remote.writeValueCalls());
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
}

void test_indexed_phone_owner_and_pending_tail_do_not_cross_reconnect() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLERemoteCharacteristic remote(V1_COMMAND_WRITE_LONG_UUID);
    client.pCommandCharLong_ = &remote;
    NimBLECharacteristic input(V1_COMMAND_WRITE_LONG_UUID);
    const uint8_t first[] = {0x12, 0xAA, 0xDA, 0xE6, 0x15, 0x06, 0xC0};
    const uint8_t last[] = {0x22, 0x5E, 0x56, 0x5D, 0xF2, 0x48, 0xAB};
    writePhoneCommand(client, input, first);
    writePhoneCommand(client, input, last);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    client.onV1DisplayFlowControl(true);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    closePhoneCommandSession(client, link);
    openPhoneCommandSession(client, link);
    client.pCommandCharLong_ = &remote;
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    writePhoneCommand(client, input, last); // No header in this session.
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, remote.writeValueCalls());
    // A new complete command is a boundary for the unmatched current-session
    // tail, and must not borrow the previous session's request metadata.
    const uint8_t next[] = {0x11, 0xAA, 0xDA, 0xE6, 0x01, 0x01, 0x6C, 0xAB};
    writePhoneCommand(client, input, next);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(next, remote.lastWriteValue().data(), sizeof(next));
    TEST_ASSERT_EQUAL_UINT32(2, remote.writeValueCalls());
    TEST_ASSERT_EQUAL_UINT32(0, client.phone2v1QueueCount_);
}

void test_queued_phone_command_does_not_cross_reconnect() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLECharacteristic characteristic(V1_COMMAND_WRITE_UUID);
    writePhoneMute(client, characteristic);
    TEST_ASSERT_EQUAL_UINT32(1, client.phone2v1QueueCount_);

    closePhoneCommandSession(client, link);
    // The ordinary loop drains before its connection-state dispatch. An
    // extended disconnected interval must not let old commands survive.
    for (int i = 0; i < 100; ++i) {
        mockMillis += 50;
        TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    }
    openPhoneCommandSession(client, link);
    client.proxyClientConnected_.store(false, std::memory_order_release);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_TRUE(g_sentCommandHistory.empty());
    TEST_ASSERT_EQUAL_UINT32(0, client.phone2v1QueueCount_);
}

void test_pending_phone_command_does_not_cross_reconnect() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLECharacteristic characteristic(V1_COMMAND_WRITE_UUID);
    writePhoneMute(client, characteristic);
    g_sendCommandResult = SendResult::NOT_YET;
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(0, client.phone2v1QueueCount_);

    closePhoneCommandSession(client, link);
    openPhoneCommandSession(client, link);
    resetPhoneCommandSendState();
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_TRUE(g_sentCommandHistory.empty());
}

void test_phone_command_retry_and_new_reconnect_command_are_preserved() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLECharacteristic characteristic(V1_COMMAND_WRITE_UUID);
    writePhoneMute(client, characteristic);
    g_sendCommandResult = SendResult::NOT_YET;
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    g_sendCommandResult = SendResult::SENT;
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(2, g_sentCommandHistory.size());

    closePhoneCommandSession(client, link);
    openPhoneCommandSession(client, link);
    resetPhoneCommandSendState();
    writePhoneMute(client, characteristic);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, g_sentCommandHistory.size());
}

void test_new_phone_command_is_sent_behind_retired_queue_entries() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLECharacteristic characteristic(V1_COMMAND_WRITE_UUID);
    writePhoneMute(client, characteristic);
    writePhoneMute(client, characteristic);
    closePhoneCommandSession(client, link);
    openPhoneCommandSession(client, link);

    const uint8_t muteOff[] = {0xAA, 0xDA, 0xE6, 0x35, 0x01, 0xA0, 0xAB};
    characteristic.setValue(muteOff, sizeof(muteOff));
    NimBLEConnInfo phone;
    V1BLEClient::ProxyWriteCallbacks callback(&client);
    callback.onWrite(&characteristic, phone);

    // The first drain after reconnect must select the new command even when
    // retired commands are ahead of it; clearing the whole ring would lose it.
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(muteOff, g_lastSentCommand.data(), sizeof(muteOff));
    TEST_ASSERT_EQUAL_UINT32(1, g_sentCommandHistory.size());
    TEST_ASSERT_EQUAL_UINT32(0, client.phone2v1QueueCount_);
}

void test_phone_callback_cannot_join_a_later_v1_session() {
    V1BLEClient client;
    NimBLEClient link;
    preparePhoneCommandSession(client, link);
    NimBLECharacteristic characteristic(V1_COMMAND_WRITE_UUID);
    // Pause the real callback after entry but before its queue write. The
    // main-loop owner closes and opens a V1 session during that interval.
    characteristic.setGetValueEntryHook([&]() {
        closePhoneCommandSession(client, link);
        openPhoneCommandSession(client, link);
    });
    writePhoneMute(client, characteristic);
    TEST_ASSERT_EQUAL_UINT32(0, client.phone2v1QueueCount_);
    TEST_ASSERT_EQUAL_INT(0, client.processPhoneCommandQueue());
    TEST_ASSERT_TRUE(g_sentCommandHistory.empty());

    characteristic.setGetValueEntryHook(nullptr);
    writePhoneMute(client, characteristic);
    TEST_ASSERT_EQUAL_INT(1, client.processPhoneCommandQueue());
    TEST_ASSERT_EQUAL_UINT32(1, g_sentCommandHistory.size());
}

void test_notify_callback_preserves_source_characteristic_for_proxy_forwarding() {
    V1BLEClient client;
    client.proxyEnabled_ = true;
    client.proxyServerInitialized_ = client.initProxyServer("Proxy");
    TEST_ASSERT_TRUE(client.proxyServerInitialized_);
    client.proxyClientConnected_.store(true, std::memory_order_relaxed);
    client.bleNotifyMutex_ = xSemaphoreCreateMutex();
    client.acceptClientCallbacks_.store(true, std::memory_order_release);
    client.sessionGeneration_.store(1, std::memory_order_release);
    client.sessionPublicationGate_.open(1);
    connectProxyPhone(client);

    NimBLERemoteCharacteristic shortRemote(V1_DISPLAY_DATA_UUID);
    NimBLERemoteCharacteristic longRemote(V1_DISPLAY_DATA_LONG_UUID);
    client.notifyShortChar_.store(&shortRemote, std::memory_order_release);
    client.notifyShortCharId_.store(0xB2CE, std::memory_order_release);
    client.notifyLongChar_.store(&longRemote, std::memory_order_release);
    client.notifyLongCharId_.store(V1_SHORT_UUID_DISPLAY_LONG, std::memory_order_release);

    g_mock_nimble_state.characteristicNotifyCalls = 0;
    g_mock_nimble_state.lastNotifyUuid.clear();
    g_mock_nimble_state.lastNotifyData.clear();

    uint8_t shortData[] = {0xAA, 0x55, 0x10, 0x41, 0x00};
    V1BLEClient::notifyCallback(&shortRemote, shortData, sizeof(shortData), true);

    TEST_ASSERT_EQUAL_UINT32(1, client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT16(0xB2CE, client.proxyQueue_[client.proxyQueueTail_].charUUID);
    TEST_ASSERT_EQUAL_INT(1, client.processProxyQueue());
    TEST_ASSERT_EQUAL_STRING(V1_DISPLAY_DATA_UUID, g_mock_nimble_state.lastNotifyUuid.c_str());
    TEST_ASSERT_EQUAL_UINT32(sizeof(shortData), g_mock_nimble_state.lastNotifyData.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(shortData, g_mock_nimble_state.lastNotifyData.data(), sizeof(shortData));

    uint8_t longData[] = {0xAA, 0x55, 0x10, 0x43, 0x01, 0x02};
    V1BLEClient::notifyCallback(&longRemote, longData, sizeof(longData), true);

    TEST_ASSERT_EQUAL_UINT32(1, client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT16(V1_SHORT_UUID_DISPLAY_LONG,
                             client.proxyQueue_[client.proxyQueueTail_].charUUID);
    TEST_ASSERT_EQUAL_INT(1, client.processProxyQueue());
    TEST_ASSERT_EQUAL_STRING(V1_DISPLAY_DATA_LONG_UUID, g_mock_nimble_state.lastNotifyUuid.c_str());
    TEST_ASSERT_EQUAL_UINT32(sizeof(longData), g_mock_nimble_state.lastNotifyData.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(longData, g_mock_nimble_state.lastNotifyData.data(), sizeof(longData));

}

void test_raw_notify_callback_stamps_and_propagates_ingress_before_downstream_delivery() {
    V1BLEClient client;
    client.acceptClientCallbacks_.store(true, std::memory_order_release);
    client.sessionGeneration_.store(9, std::memory_order_release);
    client.sessionPublicationGate_.open(9);
    client.dataCallback_ = captureV1Data;

    NimBLERemoteCharacteristic shortRemote(V1_DISPLAY_DATA_UUID);
    client.notifyShortChar_.store(&shortRemote, std::memory_order_release);
    client.notifyShortCharId_.store(0xB2CE, std::memory_order_release);
    const uint32_t before = client.latestV1NotificationIngressSequence();
    mockMillis = 912;
    uint8_t data[] = {0xAA, 0xD8, 0xEA, 0x31, 0x00, 0xAB};

    V1BLEClient::notifyCallback(&shortRemote, data, sizeof(data), true);

    TEST_ASSERT_EQUAL_INT(1, g_dataCallbackCalls);
    TEST_ASSERT_EQUAL_UINT16(0xB2CE, g_receivedCharUuid);
    TEST_ASSERT_EQUAL_UINT32(9, g_receivedSessionGeneration);
    TEST_ASSERT_EQUAL_UINT32(912, g_receivedCallbackMillis);
    TEST_ASSERT_NOT_EQUAL(0, g_receivedIngressSequence);
    TEST_ASSERT_TRUE(static_cast<int32_t>(g_receivedIngressSequence - before) > 0);
    TEST_ASSERT_EQUAL_UINT32(client.latestV1NotificationIngressSequence(),
                             g_receivedIngressSequence);
}

// These tests execute production notification ingress, queue and phone/session
// callbacks. NimBLE transport, locks and scheduling are controlled substitutes.
struct NotificationSessionFixture {
    V1BLEClient client;
    NimBLEClient detector;
    NimBLERemoteCharacteristic shortInput{V1_DISPLAY_DATA_UUID};
    NimBLERemoteCharacteristic longInput{V1_DISPLAY_DATA_LONG_UUID};
    V1BLEClient::ProxyServerCallbacks phoneCallbacks{&client};
    NimBLEConnInfo phone;

    NotificationSessionFixture() {
        preparePhoneCommandSession(client, detector);
        client.proxyEnabled_ = true;
        client.proxyServerInitialized_ = client.initProxyServer("Proxy");
        client.bleNotifyMutex_ = xSemaphoreCreateMutex();
        bindInputs();
    }
    void bindInputs() {
        client.notifyShortChar_.store(&shortInput);
        client.notifyShortCharId_.store(0xB2CE);
        client.notifyLongChar_.store(&longInput);
        client.notifyLongCharId_.store(V1_SHORT_UUID_DISPLAY_LONG);
    }
    void reconnectPhone() {
        phoneCallbacks.onDisconnect(client.pServer_, phone, 19);
        client.drainProxyCallbackEvents();
        mockMillis += 60000; // Queued data must not survive an arbitrary outage.
        phoneCallbacks.onConnect(client.pServer_, phone);
        client.drainProxyCallbackEvents();
    }
    void reconnectDetector() {
        closePhoneCommandSession(client, detector);
        mockMillis += 60000;
        openPhoneCommandSession(client, detector);
        bindInputs();
    }
    std::vector<uint8_t> enqueue(bool longChannel, bool newer = false) {
        std::vector<uint8_t> packet = longChannel
            ? std::vector<uint8_t>{0xAA,0xD8,0xEA,0x43,0x08,0x11,0x87,0x8C,0x9A,0x00,0x22,0x80,0x17,0xAB}
            : std::vector<uint8_t>{0xAA,0xD8,0xEA,0x31,0x09,0x06,0x06,0x07,0x22,0x22,0x0C,0x0C,0x40,0x85,0xAB};
        if (newer) ++packet[8];
        uint8_t checksum = 0;
        for (size_t i = 0; i < packet.size() - 2; ++i) checksum += packet[i];
        packet[packet.size()-2] = checksum;
        V1BLEClient::notifyCallback(longChannel ? &longInput : &shortInput, packet.data(), packet.size(), true);
        return packet;
    }
};

static void notificationSameSession(bool longChannel) {
    NotificationSessionFixture fixture;
    const auto packet = fixture.enqueue(longChannel);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.characteristicNotifyCalls);
    TEST_ASSERT_EQUAL_INT(1, fixture.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(packet.data(), g_mock_nimble_state.lastNotifyData.data(), packet.size());
    TEST_ASSERT_EQUAL_STRING(longChannel ? V1_DISPLAY_DATA_LONG_UUID : V1_DISPLAY_DATA_UUID,
                             g_mock_nimble_state.lastNotifyUuid.c_str());
    TEST_ASSERT_EQUAL_INT(0, fixture.client.processProxyQueue());
}
static void notificationRetiredQueue(bool longChannel, bool detectorReconnect) {
    NotificationSessionFixture fixture;
    fixture.enqueue(longChannel);
    if (detectorReconnect) fixture.reconnectDetector();
    else fixture.reconnectPhone();
    const auto current = fixture.enqueue(longChannel, true);
    TEST_ASSERT_EQUAL_INT(1, fixture.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.characteristicNotifyCalls);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(current.data(), g_mock_nimble_state.lastNotifyData.data(), current.size());
    TEST_ASSERT_EQUAL_UINT32(0, fixture.client.proxyQueueCount_);
}
static void notificationRetiredDuringAdmission(bool longChannel, bool detectorReconnect) {
    NotificationSessionFixture fixture;
    proxyNotificationTakeHook = [&] {
        if (detectorReconnect) fixture.reconnectDetector();
        else fixture.reconnectPhone();
    };
    fixture.enqueue(longChannel);
    TEST_ASSERT_EQUAL_UINT32(0, fixture.client.proxyQueueCount_);
    const auto current = fixture.enqueue(longChannel, true);
    TEST_ASSERT_EQUAL_INT(1, fixture.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.characteristicNotifyCalls);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(current.data(), g_mock_nimble_state.lastNotifyData.data(), current.size());
}
void test_proxy_short_same_session_delivery() { notificationSameSession(false); }
void test_proxy_long_same_session_delivery() { notificationSameSession(true); }
void test_proxy_short_queue_retires_with_phone() { notificationRetiredQueue(false, false); }
void test_proxy_long_queue_retires_with_phone() { notificationRetiredQueue(true, false); }
void test_proxy_short_queue_retires_with_detector() { notificationRetiredQueue(false, true); }
void test_proxy_long_queue_retires_with_detector() { notificationRetiredQueue(true, true); }
void test_proxy_short_admission_retires_with_phone() { notificationRetiredDuringAdmission(false, false); }
void test_proxy_long_admission_retires_with_phone() { notificationRetiredDuringAdmission(true, false); }
void test_proxy_short_admission_retires_with_detector() { notificationRetiredDuringAdmission(false, true); }
void test_proxy_long_admission_retires_with_detector() { notificationRetiredDuringAdmission(true, true); }

static void retireDetectorWithoutPhoneEvent(NotificationSessionFixture& fixture, bool reopen) {
    const uint32_t phoneGeneration = fixture.client.proxyPhoneSessionGeneration_.load();
    const uint32_t detectorGeneration = fixture.client.sessionGeneration_.load();
    V1BLEClient::ClientCallbacks callback;
    callback.onDisconnect(&fixture.detector, 0);
    TEST_ASSERT_FALSE(fixture.client.sessionPublicationGate_.accepts(detectorGeneration));
    // Observe immediate callback-side retirement. The main loop has not yet
    // drained its V1_DISCONNECTED event or changed phone presentation state.
    TEST_ASSERT_EQUAL_UINT32(phoneGeneration, fixture.client.proxyPhoneSessionGeneration_.load());
    TEST_ASSERT_TRUE(fixture.client.proxyClientConnected_.load());
    if (reopen) {
        fixture.detector.setConnected(false);
        fixture.client.beginClientQuiesce();
        fixture.client.processClientQuiesce();
        TEST_ASSERT_EQUAL(BLEState::DISCONNECTED, fixture.client.bleState_);
        TEST_ASSERT_TRUE(fixture.client.connectToServer());
        fixture.detector.setConnected(true);
        fixture.client.connected_.store(true);
        fixture.client.activeConnectionHandle_.store(fixture.detector.getConnHandle());
        fixture.client.bleState_ = BLEState::CONNECTED;
        fixture.bindInputs();
        TEST_ASSERT_NOT_EQUAL(detectorGeneration, fixture.client.sessionGeneration_.load());
        TEST_ASSERT_EQUAL_UINT32(phoneGeneration, fixture.client.proxyPhoneSessionGeneration_.load());
    }
}
static void notificationDetectorOnlyBoundary(bool longChannel, bool duringAdmission, bool reopen) {
    NotificationSessionFixture fixture;
    if (duringAdmission) {
        proxyNotificationTakeHook = [&] { retireDetectorWithoutPhoneEvent(fixture, reopen); };
        fixture.enqueue(longChannel);
        TEST_ASSERT_EQUAL_UINT32(0, fixture.client.proxyQueueCount_);
    } else {
        fixture.enqueue(longChannel);
        retireDetectorWithoutPhoneEvent(fixture, reopen);
        TEST_ASSERT_EQUAL_INT(0, fixture.client.processProxyQueue());
        TEST_ASSERT_EQUAL_UINT32(0, fixture.client.proxyQueueCount_);
    }
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_nimble_state.characteristicNotifyCalls);
    if (reopen) {
        const auto current = fixture.enqueue(longChannel, true);
        TEST_ASSERT_EQUAL_INT(1, fixture.client.processProxyQueue());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(current.data(), g_mock_nimble_state.lastNotifyData.data(), current.size());
    }
}
void test_proxy_short_queue_retires_at_detector_disconnect_callback() { notificationDetectorOnlyBoundary(false, false, false); }
void test_proxy_long_queue_retires_at_detector_disconnect_callback() { notificationDetectorOnlyBoundary(true, false, false); }
void test_proxy_short_admission_retires_at_detector_disconnect_callback() { notificationDetectorOnlyBoundary(false, true, false); }
void test_proxy_long_admission_retires_at_detector_disconnect_callback() { notificationDetectorOnlyBoundary(true, true, false); }
void test_proxy_short_queue_retires_with_new_detector_generation_only() { notificationDetectorOnlyBoundary(false, false, true); }
void test_proxy_long_queue_retires_with_new_detector_generation_only() { notificationDetectorOnlyBoundary(true, false, true); }
void test_proxy_short_admission_retires_with_new_detector_generation_only() { notificationDetectorOnlyBoundary(false, true, true); }
void test_proxy_long_admission_retires_with_new_detector_generation_only() { notificationDetectorOnlyBoundary(true, true, true); }

// Notification refusal is injected before acceptance by the NimBLE double.
// The production queue and session owners must retain order, target one phone,
// and stop retrying within the local 100 ms recovery budget.
struct NotificationRetryFixture : NotificationSessionFixture {
    static constexpr uint16_t PHONE_HANDLE = 17;

    NotificationRetryFixture() {
        phoneCallbacks.onDisconnect(client.pServer_, phone, 19);
        client.drainProxyCallbackEvents();
        phone.setConnHandle(PHONE_HANDLE);
        phoneCallbacks.onConnect(client.pServer_, phone);
        client.drainProxyCallbackEvents();
        g_mock_nimble_state.notifyAttempts.clear();
        g_mock_nimble_state.characteristicNotifyCalls = 0;
    }

    void enqueueBytes(const std::vector<uint8_t>& bytes, bool longChannel = false) {
        V1BLEClient::notifyCallback(longChannel ? &longInput : &shortInput,
                                   const_cast<uint8_t*>(bytes.data()), bytes.size(), true);
    }
};

static std::vector<uint8_t> notificationSettingsReply(uint8_t firstByte = 0xFF) {
    std::vector<uint8_t> packet{0xAA, 0xD6, 0xEA, 0x12, 0x07,
                                firstByte, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0xAB};
    uint8_t sum = 0;
    for (size_t i = 0; i < packet.size() - 2; ++i) sum += packet[i];
    packet[packet.size() - 2] = sum;
    return packet;
}

static void assertNotificationAttempt(size_t index, const std::vector<uint8_t>& bytes,
                                      bool accepted, bool longChannel = false,
                                      uint16_t handle = NotificationRetryFixture::PHONE_HANDLE) {
    TEST_ASSERT_TRUE(index < g_mock_nimble_state.notifyAttempts.size());
    const auto& attempt = g_mock_nimble_state.notifyAttempts[index];
    TEST_ASSERT_EQUAL_STRING(longChannel ? V1_DISPLAY_DATA_LONG_UUID : V1_DISPLAY_DATA_UUID,
                             attempt.uuid.c_str());
    TEST_ASSERT_EQUAL_UINT16(handle, attempt.connHandle);
    TEST_ASSERT_EQUAL(accepted, attempt.accepted);
    TEST_ASSERT_EQUAL_UINT32(bytes.size(), attempt.data.size());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(bytes.data(), attempt.data.data(), bytes.size());
}

static void enforceNotificationInterleaving(NotificationRetryFixture& fixture) {
    fixture.client.bleNotifyMutex_ = reinterpret_cast<SemaphoreHandle_t>(0xB1E0u);
    mock_enforce_semaphore_ownership();
}

void test_proxy_settings_reply_arriving_during_notify_reaches_phone() {
    NotificationRetryFixture f;
    enforceNotificationInterleaving(f);
    f.client.dataCallback_ = captureV1Data;
    const auto display = f.enqueue(false);
    const auto reply = notificationSettingsReply();
    bool injected = false;
    f.client.pProxyNotifyChar_->setNotifyHook([&] {
        TEST_ASSERT_TRUE(mock_semaphore_is_held(f.client.bleNotifyMutex_));
        TEST_ASSERT_EQUAL_UINT(0, proxyCriticalDepth);
        if (!injected) {
            injected = true;
            f.enqueueBytes(reply);
        }
    });

    TEST_ASSERT_EQUAL_INT(2, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_INT(2, g_dataCallbackCalls);
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(0, display, true);
    assertNotificationAttempt(1, reply, true);
    TEST_ASSERT_EQUAL_UINT32(0, f.client.proxyQueueCount_);
}

void test_proxy_callback_during_refusal_keeps_fifo_and_original_retry_age() {
    NotificationRetryFixture f;
    enforceNotificationInterleaving(f);
    const auto oldReply = notificationSettingsReply(0xFE);
    const auto newReply = notificationSettingsReply(0xFD);
    mockMillis = 1000;
    f.enqueueBytes(oldReply);
    f.client.pProxyNotifyChar_->setNotifyResult(false);
    bool injected = false;
    f.client.pProxyNotifyChar_->setNotifyHook([&] {
        if (!injected) {
            injected = true;
            mockMillis = 1099;
            f.enqueueBytes(newReply);
        }
    });
    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(2, f.client.proxyQueueCount_);
    assertNotificationAttempt(0, oldReply, false);

    // The new arrival cannot renew the failed head's original age. At 100 ms
    // the old reply expires; only the newer reply can be sent.
    mockMillis = 1100;
    f.client.pProxyNotifyChar_->setNotifyResult(true);
    TEST_ASSERT_EQUAL_INT(1, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(1, newReply, true);
    TEST_ASSERT_EQUAL_UINT32(0, f.client.proxyQueueCount_);
}

static void notificationOverflowDuringNotify(bool accepted) {
    NotificationRetryFixture f;
    enforceNotificationInterleaving(f);
    const auto original = notificationSettingsReply(0xF0);
    f.enqueueBytes(original);
    f.client.pProxyNotifyChar_->setNotifyResult(accepted);
    bool injected = false;
    f.client.pProxyNotifyChar_->setNotifyHook([&] {
        TEST_ASSERT_EQUAL_UINT(0, proxyCriticalDepth);
        if (injected) return;
        injected = true;
        // Eight evictions wrap the tail back to its original slot. An index
        // alone cannot distinguish the original packet from its replacement.
        for (uint8_t i = 0; i < 15; ++i) f.enqueueBytes(notificationSettingsReply(i));
        TEST_ASSERT_EQUAL_UINT32(8, f.client.proxyQueueCount_);
        TEST_ASSERT_EQUAL_UINT32(0, f.client.proxyQueueTail_);
    });

    TEST_ASSERT_EQUAL_INT(accepted ? 8 : 0, f.client.processProxyQueue());
    assertNotificationAttempt(0, original, accepted);
    TEST_ASSERT_EQUAL_UINT32(accepted ? 1 : 8, f.client.proxyQueueCount_);
    TEST_ASSERT_FALSE(f.client.proxyQueue_[f.client.proxyQueueTail_].notifyRetryPending);
    if (accepted) {
        for (uint8_t i = 7; i < 14; ++i) assertNotificationAttempt(i - 6, notificationSettingsReply(i), true);
    }
    f.client.pProxyNotifyChar_->setNotifyResult(true);
    TEST_ASSERT_EQUAL_INT(accepted ? 1 : 8, f.client.processProxyQueue());
    for (uint8_t i = 7; i < 15; ++i) assertNotificationAttempt(i - 6, notificationSettingsReply(i), true);
    TEST_ASSERT_EQUAL_UINT32(9, g_mock_nimble_state.notifyAttempts.size());
    TEST_ASSERT_EQUAL_UINT32(0, f.client.proxyQueueCount_);
}
void test_proxy_successful_notify_does_not_pop_reused_head() { notificationOverflowDuringNotify(true); }
void test_proxy_refused_notify_does_not_mark_reused_head() { notificationOverflowDuringNotify(false); }

void test_proxy_release_during_notify_defers_free_and_stops_drain() {
    NotificationRetryFixture f;
    enforceNotificationInterleaving(f);
    const auto first = notificationSettingsReply(0xFE);
    const auto second = notificationSettingsReply(0xFD);
    f.enqueueBytes(first);
    f.enqueueBytes(second);
    f.client.pProxyNotifyChar_->setNotifyHook([&] {
        TEST_ASSERT_TRUE(mock_semaphore_is_held(f.client.bleNotifyMutex_));
        f.client.releaseProxyQueues();
        TEST_ASSERT_TRUE(f.client.proxyQueueLifetime_.releasePending());
        TEST_ASSERT_NOT_NULL(f.client.proxyQueue_);
    });
    TEST_ASSERT_EQUAL_INT(1, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(0, first, true);
    TEST_ASSERT_TRUE(f.client.tryFinalizeProxyQueueRelease());
    TEST_ASSERT_NULL(f.client.proxyQueue_);
    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
}

void test_proxy_continuous_callback_refill_keeps_drain_bounded() {
    NotificationRetryFixture f;
    enforceNotificationInterleaving(f);
    f.enqueueBytes(notificationSettingsReply(0));
    uint8_t next = 1;
    f.client.pProxyNotifyChar_->setNotifyHook([&] { f.enqueueBytes(notificationSettingsReply(next++)); });
    TEST_ASSERT_EQUAL_INT(8, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(8, g_mock_nimble_state.notifyAttempts.size());
    TEST_ASSERT_EQUAL_UINT32(1, f.client.proxyQueueCount_);
    for (uint8_t i = 0; i < 8; ++i) assertNotificationAttempt(i, notificationSettingsReply(i), true);
    f.client.pProxyNotifyChar_->setNotifyHook(nullptr);
    TEST_ASSERT_EQUAL_INT(1, f.client.processProxyQueue());
    assertNotificationAttempt(8, notificationSettingsReply(8), true);
}

void test_proxy_refused_settings_reply_recovers_once_for_its_phone() {
    NotificationRetryFixture f;
    mockMillis = 1000;
    const auto reply = notificationSettingsReply();
    f.enqueueBytes(reply);
    f.client.pProxyNotifyChar_->setNotifyResult(false);

    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(1, f.client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(0, reply, false);

    mockMillis = 1010;
    f.client.pProxyNotifyChar_->setNotifyResult(true);
    TEST_ASSERT_EQUAL_INT(1, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(0, f.client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(1, reply, true);
    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.notifyAttempts.size());
}

void test_proxy_failed_head_preserves_short_and_long_notification_order() {
    NotificationRetryFixture f;
    const auto reply = notificationSettingsReply();
    // Opaque indexed pieces are forwarded without modifying their framing.
    const std::vector<uint8_t> first{0x12, 0xAA, 0xD6, 0xEA, 0x23};
    const std::vector<uint8_t> last{0x22, 0x01, 0xBE, 0xAB};
    f.enqueueBytes(reply);
    f.enqueueBytes(first, true);
    f.enqueueBytes(last, true);
    f.client.pProxyNotifyChar_->setNotifyResult(false);

    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(3, f.client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(0, reply, false);

    f.client.pProxyNotifyChar_->setNotifyResult(true);
    f.client.pProxyNotifyLongChar_->setNotifyResult(false);
    TEST_ASSERT_EQUAL_INT(1, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(2, f.client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(3, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(1, reply, true);
    assertNotificationAttempt(2, first, false, true);

    f.client.pProxyNotifyLongChar_->setNotifyResult(true);
    TEST_ASSERT_EQUAL_INT(2, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(5, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(3, first, true, true);
    assertNotificationAttempt(4, last, true, true);
    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(5, g_mock_nimble_state.notifyAttempts.size());
}

static void notificationRetryBudget(uint32_t start, bool recoverBeforeBoundary) {
    NotificationRetryFixture f;
    const auto oldReply = notificationSettingsReply();
    mockMillis = start;
    f.enqueueBytes(oldReply);
    // A late first failure must not restart the budget from the failed attempt.
    mockMillis = static_cast<uint32_t>(start + 80);
    f.client.pProxyNotifyChar_->setNotifyResult(false);
    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(1, f.client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.notifyAttempts.size());

    mockMillis = static_cast<uint32_t>(start + 99);
    f.client.pProxyNotifyChar_->setNotifyResult(recoverBeforeBoundary);
    TEST_ASSERT_EQUAL_INT(recoverBeforeBoundary ? 1 : 0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(1, oldReply, recoverBeforeBoundary);

    mockMillis = static_cast<uint32_t>(start + 100);
    f.client.pProxyNotifyChar_->setNotifyResult(true);
    // Expired work must not block a fresh response already queued behind it.
    const auto freshReply = notificationSettingsReply(0xFE);
    f.enqueueBytes(freshReply);
    TEST_ASSERT_EQUAL_INT(1, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(0, f.client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(3, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(2, freshReply, true);
    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(3, g_mock_nimble_state.notifyAttempts.size());
}

void test_proxy_notification_retry_recovers_before_original_age_deadline() {
    notificationRetryBudget(1000, true);
}
void test_proxy_notification_retry_expires_at_original_age_deadline() {
    notificationRetryBudget(1000, false);
}
void test_proxy_notification_retry_recovers_across_clock_wrap() {
    notificationRetryBudget(UINT32_MAX - 50, true);
}
void test_proxy_notification_retry_expires_across_clock_wrap() {
    notificationRetryBudget(UINT32_MAX - 50, false);
}

void test_proxy_notification_initial_delivery_keeps_existing_age_behavior() {
    NotificationRetryFixture f;
    const auto reply = notificationSettingsReply();
    mockMillis = 1000;
    f.enqueueBytes(reply);
    mockMillis = 1200;
    TEST_ASSERT_EQUAL_INT(1, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(0, reply, true);
}

void test_proxy_old_initial_notification_failure_drops_then_yields() {
    NotificationRetryFixture f;
    const auto oldReply = notificationSettingsReply();
    mockMillis = 1000;
    f.enqueueBytes(oldReply);
    mockMillis = 1100;
    const auto freshReply = notificationSettingsReply(0xFE);
    f.enqueueBytes(freshReply);
    f.client.pProxyNotifyChar_->setNotifyResult(false);

    // The first attempt is preserved, but its old age leaves no retry budget.
    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(1, f.client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(0, oldReply, false);
    f.client.pProxyNotifyChar_->setNotifyResult(true);
    TEST_ASSERT_EQUAL_INT(1, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.notifyAttempts.size());
    assertNotificationAttempt(1, freshReply, true);
}

static void notificationRefusalRetiresWithOwner(unsigned boundary) {
    NotificationRetryFixture f;
    const auto oldReply = notificationSettingsReply();
    f.enqueueBytes(oldReply);
    f.client.pProxyNotifyChar_->setNotifyResult(false);
    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(1, f.client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.notifyAttempts.size());

    if (boundary == 0) {
        // Exercise immediate callback retirement before deferred state cleanup.
        f.phoneCallbacks.onDisconnect(f.client.pServer_, f.phone, 19);
    } else if (boundary == 1) {
        retireDetectorWithoutPhoneEvent(f, false);
    } else {
        TEST_ASSERT_TRUE(f.client.setProxyRuntimeEnabled(false));
    }
    f.client.pProxyNotifyChar_->setNotifyResult(true);
    TEST_ASSERT_EQUAL_INT(0, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(0, f.client.proxyQueueCount_);
    TEST_ASSERT_EQUAL_UINT32(1, g_mock_nimble_state.notifyAttempts.size());

    if (boundary == 1) {
        f.reconnectDetector();
    } else {
        if (boundary == 2) TEST_ASSERT_TRUE(f.client.setProxyRuntimeEnabled(true));
        f.phone.setConnHandle(23);
        f.phoneCallbacks.onConnect(f.client.pServer_, f.phone);
        f.client.drainProxyCallbackEvents();
    }
    const auto freshReply = notificationSettingsReply(0xFE);
    f.enqueueBytes(freshReply);
    TEST_ASSERT_EQUAL_INT(1, f.client.processProxyQueue());
    TEST_ASSERT_EQUAL_UINT32(2, g_mock_nimble_state.notifyAttempts.size());
    // Detector reconnect helper opens the fixture's default phone connection.
    assertNotificationAttempt(1, freshReply, true, false,
                              boundary == 1 ? NimBLEConnInfo().getConnHandle() : 23);
}

void test_proxy_refused_notification_retires_on_phone_disconnect() {
    notificationRefusalRetiresWithOwner(0);
}
void test_proxy_refused_notification_retires_on_detector_disconnect() {
    notificationRefusalRetiresWithOwner(1);
}
void test_proxy_refused_notification_retires_on_disable() {
    notificationRefusalRetiresWithOwner(2);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_proxy_settings_reply_arriving_during_notify_reaches_phone);
    RUN_TEST(test_proxy_callback_during_refusal_keeps_fifo_and_original_retry_age);
    RUN_TEST(test_proxy_successful_notify_does_not_pop_reused_head);
    RUN_TEST(test_proxy_refused_notify_does_not_mark_reused_head);
    RUN_TEST(test_proxy_release_during_notify_defers_free_and_stops_drain);
    RUN_TEST(test_proxy_continuous_callback_refill_keeps_drain_bounded);
    RUN_TEST(test_proxy_refused_settings_reply_recovers_once_for_its_phone);
    RUN_TEST(test_proxy_failed_head_preserves_short_and_long_notification_order);
    RUN_TEST(test_proxy_notification_retry_recovers_before_original_age_deadline);
    RUN_TEST(test_proxy_notification_retry_expires_at_original_age_deadline);
    RUN_TEST(test_proxy_notification_retry_recovers_across_clock_wrap);
    RUN_TEST(test_proxy_notification_retry_expires_across_clock_wrap);
    RUN_TEST(test_proxy_notification_initial_delivery_keeps_existing_age_behavior);
    RUN_TEST(test_proxy_old_initial_notification_failure_drops_then_yields);
    RUN_TEST(test_proxy_refused_notification_retires_on_phone_disconnect);
    RUN_TEST(test_proxy_refused_notification_retires_on_detector_disconnect);
    RUN_TEST(test_proxy_refused_notification_retires_on_disable);
    RUN_TEST(test_proxy_short_same_session_delivery);
    RUN_TEST(test_proxy_long_same_session_delivery);
    RUN_TEST(test_proxy_short_queue_retires_with_phone);
    RUN_TEST(test_proxy_long_queue_retires_with_phone);
    RUN_TEST(test_proxy_short_queue_retires_with_detector);
    RUN_TEST(test_proxy_long_queue_retires_with_detector);
    RUN_TEST(test_proxy_short_admission_retires_with_phone);
    RUN_TEST(test_proxy_long_admission_retires_with_phone);
    RUN_TEST(test_proxy_short_admission_retires_with_detector);
    RUN_TEST(test_proxy_long_admission_retires_with_detector);
    RUN_TEST(test_proxy_short_queue_retires_at_detector_disconnect_callback);
    RUN_TEST(test_proxy_long_queue_retires_at_detector_disconnect_callback);
    RUN_TEST(test_proxy_short_admission_retires_at_detector_disconnect_callback);
    RUN_TEST(test_proxy_long_admission_retires_at_detector_disconnect_callback);
    RUN_TEST(test_proxy_short_queue_retires_with_new_detector_generation_only);
    RUN_TEST(test_proxy_long_queue_retires_with_new_detector_generation_only);
    RUN_TEST(test_proxy_short_admission_retires_with_new_detector_generation_only);
    RUN_TEST(test_proxy_long_admission_retires_with_new_detector_generation_only);


    RUN_TEST(test_ble_timing_widths_match_short_retries_and_long_lived_proxy_windows);
    RUN_TEST(test_allocateProxyQueues_prefers_psram_for_both_buffers);
    RUN_TEST(test_allocateProxyQueues_falls_back_to_internal_when_second_psram_allocation_misses);
    RUN_TEST(test_releaseProxyQueues_defers_when_notify_mutex_is_busy);
    RUN_TEST(test_releaseProxyQueues_defers_while_callback_owns_epoch);
    RUN_TEST(test_releaseProxyQueues_retry_frees_after_busy_mutex_clears);
    RUN_TEST(test_releaseProxyQueues_detaches_before_free_and_repeated_release_is_harmless);
    RUN_TEST(test_pending_release_gates_queue_producers_and_consumers);
    RUN_TEST(test_allocateProxyQueues_does_not_overwrite_a_pending_release);
    RUN_TEST(test_reallocated_queues_reject_callbacks_from_the_previous_epoch);
    RUN_TEST(test_proxy_reallocation_skips_reserved_and_zero_epochs_at_wrap);
    RUN_TEST(test_missing_phone_queue_rejects_command);
    RUN_TEST(test_runtime_disable_closes_epoch_admission_before_queue_release);
    RUN_TEST(test_proxy_host_revalidates_grant_on_dispatch_and_preserves_new_controller);
    RUN_TEST(test_registration_reuses_six_characteristics_without_an_advertising_pulse);
    RUN_TEST(test_failed_registration_releases_queues_and_defers_enable_until_fresh_boot);
    RUN_TEST(test_initProxyServer_full_allocation_failure_disables_proxy_before_server_creation);
    RUN_TEST(test_initProxyServer_partial_failure_frees_partial_allocation_and_resets_state);
    RUN_TEST(test_phone_command_checks_length_before_admission);
    RUN_TEST(test_phone_command_overflow_drops_oldest_and_keeps_newest);
    RUN_TEST(test_phone_command_reports_ble_failure);
    RUN_TEST(test_proxy_app_connect_defers_conn_param_update_until_drained);
    RUN_TEST(test_proxy_app_disconnect_only_clears_state_when_drained);
    RUN_TEST(test_proxy_advertising_downshifts_from_fast_to_slow_cadence);
    RUN_TEST(test_proxy_advertising_window_stays_expired_while_advertising_is_suppressed);
    RUN_TEST(test_shortened_proxy_name_preserves_complete_utf8_characters);
    RUN_TEST(test_recovered_proxy_name_replaces_the_provisional_radio_name);
    RUN_TEST(test_default_settings_sync_preserves_the_adopted_detector_name);
    RUN_TEST(test_proxy_default_name_adopts_v1_advertised_name);
    RUN_TEST(test_proxy_custom_name_does_not_adopt_v1_advertised_name);
    RUN_TEST(test_proxy_keeps_appearance_in_the_scan_response);
    RUN_TEST(test_proxy_appearance_at_scan_response_name_limit);
    RUN_TEST(test_forward_to_proxy_immediate_queues_until_main_loop_send);
    RUN_TEST(test_proxy_write_callback_queues_command);
    RUN_TEST(test_indexed_phone_request_waits_for_busy_release);
    RUN_TEST(test_long_phone_framing_preserves_raw_and_destination_pacing);
    RUN_TEST(test_indexed_phone_continuation_keeps_request_hold_and_queue_order);
    RUN_TEST(test_indexed_phone_transport_retries_do_not_advance_continuations);
    RUN_TEST(test_indexed_phone_split_header_and_reordered_chunks_keep_their_owner);
    RUN_TEST(test_indexed_phone_tenth_chunk_is_not_a_raw_esp_header);
    RUN_TEST(test_incomplete_indexed_header_cannot_block_a_later_short_command);
    RUN_TEST(test_indexed_phone_owner_and_pending_tail_do_not_cross_reconnect);
    RUN_TEST(test_queued_phone_command_does_not_cross_reconnect);
    RUN_TEST(test_pending_phone_command_does_not_cross_reconnect);
    RUN_TEST(test_phone_command_retry_and_new_reconnect_command_are_preserved);
    RUN_TEST(test_new_phone_command_is_sent_behind_retired_queue_entries);
    RUN_TEST(test_phone_callback_cannot_join_a_later_v1_session);
    RUN_TEST(test_notify_callback_preserves_source_characteristic_for_proxy_forwarding);
    RUN_TEST(test_raw_notify_callback_stamps_and_propagates_ingress_before_downstream_delivery);

    return UNITY_END();
}
