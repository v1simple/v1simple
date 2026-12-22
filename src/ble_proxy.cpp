#include "ble_client.h"
#include "ble_internals.h"
#include "config.h"
#include "utf8_prefix.h"
#include <esp_heap_caps.h>
#ifndef UNIT_TEST
#include <esp_timer.h>
#include "settings_sanitize.h"
static_assert(MYNEWT_VAL(BLE_SVC_GAP_DEVICE_NAME_MAX_LENGTH) >= MAX_PROXY_NAME_LEN);
#endif
#include <algorithm>
#include <cctype>
#include <cstring>

extern "C" uint32_t currentHostEpoch();
uint32_t advertisingGrant(uint32_t controller);
void requestAdvertisingBaseline(uint32_t controller);

bool hostAdvertisingQuiet() {
    return !instancePtr || instancePtr->isProxyRadioQuiet();
}

void HostAdvertising::allow(bool allowed) {
    if (allowed_ != allowed) {
        allowed_ = allowed;
        policy_.fetch_add(1, std::memory_order_release);
    }
}

void HostAdvertising::request(V1BLEClient& client, Action action, bool fast) {
    if (pending()) return;
    const uint32_t epoch = currentHostEpoch();
    const uint32_t grant = advertisingGrant(epoch);
    if (!epoch || (action != Action::Stop && !allowed_)) return;
    if (action != Action::Stop && !grant) {
        requestAdvertisingBaseline(epoch);
        return;
    }
    if (action == Action::Stop && !client.isProxyAdvertising()) return;
    auto* queue = nimble_port_get_dflt_eventq();
    if (!queue || !queue->q) return;
    command_ = {&client, action, fast, epoch, grant, policy_.load(std::memory_order_acquire), activeId_};
    ble_npl_event_init(&event_, dispatch, this);
    auto* entry = &event_;
    pending_.store(true, std::memory_order_release);
    event_.queued = true;
    if (xQueueSend(queue->q, &entry, 0) != pdTRUE) {
        event_.queued = false;
        pending_.store(false, std::memory_order_release);
    }
}

void HostAdvertising::dispatch(ble_npl_event* event) {
    auto* self = static_cast<HostAdvertising*>(ble_npl_event_get_arg(event));
    self->apply(self->command_);
    self->pending_.store(false, std::memory_order_release);
}

bool HostAdvertising::mayStart(const Command& c) const {
    return c.controller == currentHostEpoch() && c.grant && c.grant == advertisingGrant(c.controller) &&
           c.policy == policy_.load(std::memory_order_acquire) && !c.client->pServer_->getConnectedCount();
}

void HostAdvertising::apply(const Command& c) {
    if (c.controller != currentHostEpoch() || c.policy != policy_.load(std::memory_order_acquire)) return;
    if (c.action != Action::Start) {
        if (ownerEpoch_ != c.controller || !activeId_ || c.activeId != activeId_ ||
            !c.client->isProxyAdvertising()) return;
        if (c.action == Action::Retune && !mayStart(c)) return;
        const uint64_t now = c.client->proxyUptimeMs();
        if (now < retryStopAt_) return;
        if (!NimBLEDevice::stopAdvertising()) {
            retryStopAt_ = now + V1BLEClient::PROXY_STOP_RETRY_MS;
            return;
        }
        retryStopAt_ = 0;
        activeId_ = 0;
    }
    // A cadence stop can complete while its former grant is being retired.
    if (c.action == Action::Stop || !mayStart(c) || c.client->isProxyAdvertising()) return;
    c.client->applyProxyAdvertisingCadence(c.fast);
    if (NimBLEDevice::startAdvertising()) {
        ownerEpoch_ = c.controller;
        activeId_ = ++sequence_;
        if (!activeId_) activeId_ = ++sequence_;
        retryStopAt_ = 0;
    }
}

void V1BLEClient::ProxyServerCallbacks::onConnect(NimBLEServer* pServer_, NimBLEConnInfo& connInfo) {
    // NimBLE callback: enqueue state and return.
    if (!bleClient) {
        return;
    }

    ProxyCallbackEvent event{};
    event.type = ProxyCallbackEventType::APP_CONNECTED;
    event.connHandle = connInfo.getConnHandle();
    bleClient->enqueueProxyCallbackEvent(event);
}

void V1BLEClient::ProxyServerCallbacks::onDisconnect(NimBLEServer* pServer_, NimBLEConnInfo& connInfo, int reason) {
    // NimBLE callback: enqueue state and return.
    if (!bleClient) {
        return;
    }

    ProxyCallbackEvent event{};
    event.type = ProxyCallbackEventType::APP_DISCONNECTED;
    event.connHandle = connInfo.getConnHandle();
    event.reason = reason;
    bleClient->enqueueProxyCallbackEvent(event);
}

void V1BLEClient::deferLastV1Address(const char* addr, const char* advertisedName) {
    if (!addr || addr[0] == '\0') {
        return;
    }
    portENTER_CRITICAL(&pendingAddrMux);
    snprintf(pendingLastV1Address_, sizeof(pendingLastV1Address_), "%s", addr);
    pendingLastV1AddressValid_ = true;
    if (advertisedName && advertisedName[0] != '\0') {
        snprintf(pendingLastV1Name_, sizeof(pendingLastV1Name_), "%s", advertisedName);
        pendingLastV1NameValid_ = true;
    } else {
        pendingLastV1Name_[0] = '\0';
        pendingLastV1NameValid_ = false;
    }
    portEXIT_CRITICAL(&pendingAddrMux);
}

bool V1BLEClient::enqueueProxyCallbackEvent(const ProxyCallbackEvent& event) {
    taskENTER_CRITICAL(&proxyCallbackEventMux_);
    ProxyCallbackEvent queuedEvent = event;
    if (event.type == ProxyCallbackEventType::APP_CONNECTED) {
        if (++proxyPhoneGenerationCounter_ == 0) ++proxyPhoneGenerationCounter_;
        // A late connection can still occupy the radio during shutdown. Keep
        // its handle for teardown, but never grant it a forwarding session.
        const uint32_t epoch = proxyQueueLifetime_.currentEpoch();
        proxyPhoneAdmissionEpoch_.store(epoch, std::memory_order_release);
        proxyPhoneConnectionHandle_ = event.connHandle;
        queuedEvent.phoneSessionGeneration = epoch ? proxyConnectionEpoch() : 0;
        proxyPhoneSessionGeneration_.store(queuedEvent.phoneSessionGeneration, std::memory_order_release);
    } else if (event.type == ProxyCallbackEventType::APP_DISCONNECTED) {
        if (event.connHandle != proxyPhoneConnectionHandle_) {
            taskEXIT_CRITICAL(&proxyCallbackEventMux_);
            return false;
        }
        queuedEvent.phoneSessionGeneration = proxyPhoneSessionGeneration_.load(std::memory_order_acquire);
        proxyPhoneSessionGeneration_.store(0, std::memory_order_release);
        proxyPhoneAdmissionEpoch_.store(0, std::memory_order_release);
        proxyPhoneConnectionHandle_ = BLE_HS_CONN_HANDLE_NONE;
    }
    if (proxyCallbackEventQueueCount_ >= PROXY_CALLBACK_EVENT_QUEUE_DEPTH) {
        proxyCallbackEventQueueHead_ = (proxyCallbackEventQueueHead_ + 1) % PROXY_CALLBACK_EVENT_QUEUE_DEPTH;
        proxyCallbackEventQueueCount_--;
    }

    const size_t tail =
        (proxyCallbackEventQueueHead_ + proxyCallbackEventQueueCount_) % PROXY_CALLBACK_EVENT_QUEUE_DEPTH;
    proxyCallbackEventQueue_[tail] = queuedEvent;
    proxyCallbackEventQueueCount_++;
    taskEXIT_CRITICAL(&proxyCallbackEventMux_);
    return true;
}

uint32_t V1BLEClient::phoneSessionForConnection(uint16_t connHandle) {
    taskENTER_CRITICAL(&proxyCallbackEventMux_);
    const uint32_t generation = connHandle == proxyPhoneConnectionHandle_
        ? proxyPhoneSessionGeneration_.load(std::memory_order_acquire) : 0;
    taskEXIT_CRITICAL(&proxyCallbackEventMux_);
    return generation;
}

uint16_t V1BLEClient::phoneConnectionForSession(uint32_t generation) {
    taskENTER_CRITICAL(&proxyCallbackEventMux_);
    const uint16_t handle = acceptsPhoneSession(generation)
        ? proxyPhoneConnectionHandle_ : BLE_HS_CONN_HANDLE_NONE;
    taskEXIT_CRITICAL(&proxyCallbackEventMux_);
    return handle;
}

bool V1BLEClient::popProxyCallbackEvent(ProxyCallbackEvent& event) {
    taskENTER_CRITICAL(&proxyCallbackEventMux_);
    if (proxyCallbackEventQueueCount_ == 0) {
        taskEXIT_CRITICAL(&proxyCallbackEventMux_);
        return false;
    }

    event = proxyCallbackEventQueue_[proxyCallbackEventQueueHead_];
    proxyCallbackEventQueueHead_ = (proxyCallbackEventQueueHead_ + 1) % PROXY_CALLBACK_EVENT_QUEUE_DEPTH;
    proxyCallbackEventQueueCount_--;
    taskEXIT_CRITICAL(&proxyCallbackEventMux_);
    return true;
}

uint64_t V1BLEClient::proxyUptimeMs() {
    return static_cast<uint64_t>(esp_timer_get_time()) / 1000;
}

void V1BLEClient::clearProxyAdvertisingSchedule() {
    proxyAdvertisingStartMs_ = 0;
}

void V1BLEClient::armProxyFastAdvertisingWindow(const uint64_t nowMs, const uint32_t durationMs) {
    proxyFastAdvertisingUntilMs_ = nowMs + durationMs;
}

bool V1BLEClient::proxyFastAdvertisingActive(const uint64_t nowMs) const {
    return nowMs < proxyFastAdvertisingUntilMs_;
}

void V1BLEClient::applyProxyAdvertisingCadence(const bool fastCadence) {
    NimBLEAdvertising* pAdvertising = NimBLEDevice::getAdvertising();
    if (!pAdvertising) {
        return;
    }

    if (fastCadence) {
        pAdvertising->setMinInterval(PROXY_ADV_FAST_MIN_INTERVAL);
        pAdvertising->setMaxInterval(PROXY_ADV_FAST_MAX_INTERVAL);
    } else {
        pAdvertising->setMinInterval(PROXY_ADV_SLOW_MIN_INTERVAL);
        pAdvertising->setMaxInterval(PROXY_ADV_SLOW_MAX_INTERVAL);
    }
    proxyAdvertisingFastCadence_ = fastCadence;
}

void V1BLEClient::refreshProxyAdvertisingCadence(const uint64_t nowMs) {
    NimBLEAdvertising* pAdvertising = NimBLEDevice::getAdvertising();
    if (!pAdvertising || !pAdvertising->isAdvertising()) {
        return;
    }

    const bool fastCadence = proxyFastAdvertisingActive(nowMs);
    if (fastCadence == proxyAdvertisingFastCadence_) {
        return;
    }

    hostAdvertising_.request(*this, HostAdvertising::Action::Retune, fastCadence);
}

bool V1BLEClient::stopProxyRadioAdvertising(uint64_t) {
    hostAdvertising_.allow(false);
    hostAdvertising_.request(*this, HostAdvertising::Action::Stop);
    return isProxyRadioQuiet();
}

void V1BLEClient::stopProxyAdvertisingFromMainLoop() {
    clearProxyAdvertisingSchedule();
    stopProxyRadioAdvertising(proxyUptimeMs());
}

void V1BLEClient::stopProxyAdvertising() {
    stopProxyAdvertisingFromMainLoop();
}

bool V1BLEClient::setProxyRuntimeEnabled(bool enabled, const char* proxyName) {
    // Reapplying the default (automatic) setting keeps the name learned from V1.
    if (proxyName && proxyName[0] != '\0' &&
        !(proxyNameFromDetector_ && strcmp(proxyName, kAutomaticProxyName) == 0)) {
        proxyNameFromDetector_ = false;
        stageProxyName(proxyName);
    }

    if (enabled) {
        if (!proxyServerInitialized_) {
            // Registration resets the shared GATT database. Only startup owns
            // the idle host; a settings change cannot establish that boundary.
            Serial.println("[BLE] Proxy registration deferred until next boot");
            proxyEnabled_ = false;
            return false;
        }

        if (!allocateProxyQueues()) {
            proxyEnabled_ = false;
            return false;
        }
        proxyEnabled_ = true;
        applyPendingProxyName();
        return true;
    }

    // Linearize runtime disable before advertising or peer teardown so a
    // callback on the other core cannot enter during the main-loop sequence.
    taskENTER_CRITICAL(&proxyCallbackEventMux_);
    proxyQueueLifetime_.requestRelease();
    proxyPhoneSessionGeneration_.store(0, std::memory_order_release);
    proxyPhoneAdmissionEpoch_.store(0, std::memory_order_release);
    taskEXIT_CRITICAL(&proxyCallbackEventMux_);
    clearProxyAdvertisingSchedule();
    stopProxyAdvertisingFromMainLoop();
    disconnectProxyPhones();
    proxyClientConnected_ = false;
    proxyEnabled_ = false;
    proxyFastAdvertisingUntilMs_ = 0;
    proxyFastStartWindowArmed_ = false;
    proxyAdvertisingFastCadence_ = true;
    tryFinalizeProxyQueueRelease();
    return true;
}

void V1BLEClient::disconnectProxyPhones() {
    clearProxyAdvertisingSchedule();

    if (!pServer_) {
        proxyClientConnected_ = false;
        return;
    }

    serviceProxyDisconnects(proxyUptimeMs());
}

void V1BLEClient::serviceProxyDisconnects(uint64_t nowMs, bool retiredOnly) {
    if (!pServer_ || nowMs < nextProxyDisconnectCheckMs_) return;
    nextProxyDisconnectCheckMs_ = nowMs + PROXY_STOP_RETRY_MS;
    // NimBLE accepts a termination before the disconnect callback. Retry a
    // refusal only for a still-attached peer, and never replay an accepted
    // termination onto a new session reusing its handle.
    decltype(disconnectingPhones_) accepted{};
    size_t count = 0;
    for (uint16_t handle : pServer_->getPeerDevices()) {
        taskENTER_CRITICAL(&proxyCallbackEventMux_);
        const bool known = handle == proxyPhoneConnectionHandle_;
        const uint32_t generation = known ? proxyConnectionEpoch() : 0;
        const bool retired = known && !proxyPhoneSessionGeneration_.load(std::memory_order_acquire);
        taskEXIT_CRITICAL(&proxyCallbackEventMux_);
        if (retiredOnly && !retired) continue;
        const bool submitted = std::any_of(disconnectingPhones_.begin(), disconnectingPhones_.end(),
                                           [handle, generation](const DisconnectingPhone& peer) {
                                               return peer.handle == handle && peer.generation == generation;
                                           });
        if ((submitted || pServer_->disconnect(handle)) && count < accepted.size()) {
            accepted[count++] = {handle, generation};
        }
    }
    disconnectingPhones_ = accepted;
}

bool V1BLEClient::isProxyFullyStopped() const {
    return isProxyRadioQuiet() && !proxyRadioOccupied() && proxyAdvertisingStartMs_ == 0;
}

void V1BLEClient::stageProxyName(const char* name) {
    if (proxyName_ == name) return;
    proxyName_ = name;
    proxyNameUpdatePending_ = true;
    // Invalidate a start queued with the previous identity.
    hostAdvertising_.allow(false);
}

bool V1BLEClient::applyPendingProxyName() {
    if (!proxyNameUpdatePending_) return true;
    if (!proxyServerInitialized_ || !isProxyRadioQuiet()) return false;
    if (!NimBLEDevice::setDeviceName(proxyName_.c_str()) ||
        !configureProxyAdvertisingPayload(proxyName_.c_str())) return false;
    proxyNameUpdatePending_ = false;
    return true;
}

bool V1BLEClient::configureProxyAdvertisingPayload(const char* deviceName) {
    if (!deviceName || deviceName[0] == '\0' || !pProxyService_) {
        return false;
    }

    NimBLEAdvertising* pAdvertising = NimBLEDevice::getAdvertising();
    if (!pAdvertising) {
        return false;
    }

    NimBLEAdvertisementData advData;
    NimBLEAdvertisementData scanRespData;

    // Advertise as BLE-only to avoid Android attempting BR/EDR pairing.
    if (!advData.setFlags(0x06) || !advData.setCompleteServices(pProxyService_->getUUID())) return false;
    // Keep short names in the primary packet so scanners can identify the proxy.
    advData.setName(deviceName);
    // NimBLE's byte-wise truncation can split a code point in a saved phone-visible name.
    const size_t nameBytes = strlen(deviceName);
    const size_t scanNameBytes = utf8PrefixLength(deviceName, nameBytes, BLE_HS_ADV_MAX_FIELD_SZ);
    if (!scanRespData.setName(std::string(deviceName, scanNameBytes), scanNameBytes == nameBytes)) return false;
    if (!scanRespData.setAppearance(0x0C80)) {
        // A long name can fill the scan response and only fits there.
        if (!advData.setAppearance(0x0C80)) return false;
    }

    return pAdvertising->setAdvertisementData(advData) && pAdvertising->setScanResponseData(scanRespData);
}

void V1BLEClient::adoptV1AdvertisedNameForProxy(const char* advertisedName) {
    if (!advertisedName || advertisedName[0] == '\0') {
        return;
    }

    // An automatic name follows the selected detector until the user saves a custom name.
    if (!proxyNameFromDetector_ && proxyName_ != kAutomaticProxyName) {
        return;
    }

    const char* begin = advertisedName;
    while (*begin != '\0' && isspace(static_cast<unsigned char>(*begin))) {
        ++begin;
    }
    const char* end = begin + strlen(begin);
    while (end > begin && isspace(static_cast<unsigned char>(*(end - 1)))) {
        --end;
    }

    const size_t trimmedLen = static_cast<size_t>(end - begin);
    if (trimmedLen == 0) {
        return;
    }
    char safeName[33] = {0};
    const size_t copyLen = std::min(trimmedLen, sizeof(safeName) - 1);
    memcpy(safeName, begin, copyLen);

    if (proxyName_ == safeName) {
        return;
    }

    proxyNameFromDetector_ = true;
    stageProxyName(safeName);
    applyPendingProxyName();
    Serial.println("[BLE] Proxy advertising name auto-set from V1");
}

void V1BLEClient::handleProxyCallbackEvent(const ProxyCallbackEvent& event) {
    switch (event.type) {
    case ProxyCallbackEventType::APP_CONNECTED:
        taskENTER_CRITICAL(&proxyCallbackEventMux_);
        if (!acceptsPhoneSession(event.phoneSessionGeneration)) {
            taskEXIT_CRITICAL(&proxyCallbackEventMux_);
            return;
        }
        setProxyClientConnected(true);
        proxyFastAdvertisingUntilMs_ = 0;
        nextProxyDisconnectCheckMs_ = 0;
        taskEXIT_CRITICAL(&proxyCallbackEventMux_);
        if (pServer_ && pServer_->getConnectedCount() > 0) {
            // Request Android-compatible connection parameters from the main loop.
            pServer_->updateConnParams(event.connHandle, 12, 36, 0, 400);
        }
        return;

    case ProxyCallbackEventType::APP_DISCONNECTED:
        taskENTER_CRITICAL(&proxyCallbackEventMux_);
        // A reconnect can arrive before this event is drained. It owns both
        // its new commands and its connection state; an old event cannot clear it.
        if (proxyPhoneSessionGeneration_.load(std::memory_order_acquire) != 0) {
            taskEXIT_CRITICAL(&proxyCallbackEventMux_);
            return;
        }
        proxyClientConnected_ = false;
        nextProxyDisconnectCheckMs_ = 0;
        clearProxyAdvertisingSchedule();
        armProxyFastAdvertisingWindow(proxyUptimeMs(), PROXY_FAST_RECONNECT_WINDOW_MS);
        taskEXIT_CRITICAL(&proxyCallbackEventMux_);
        return;

    case ProxyCallbackEventType::V1_DISCONNECTED:
        proxyClientConnected_ = false;
        nextProxyDisconnectCheckMs_ = 0;
        stopProxyAdvertisingFromMainLoop();
        return;
    }
}

void V1BLEClient::drainProxyCallbackEvents() {
    ProxyCallbackEvent event{};
    while (popProxyCallbackEvent(event)) {
        handleProxyCallbackEvent(event);
    }
}

void V1BLEClient::ProxyWriteCallbacks::onWrite(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) {
    // NimBLE callback: validate and enqueue the app command without blocking.
    if (!pCharacteristic || !bleClient) {
        return;
    }
    const uint32_t phoneSessionGeneration = bleClient->phoneSessionForConnection(connInfo.getConnHandle());
    if (!phoneSessionGeneration) return;
    const uint32_t sessionGeneration = bleClient->sessionGeneration_.load(std::memory_order_acquire);
    const uint32_t queueEpoch = bleClient->proxyQueueLifetime_.currentEpoch();
    BleProxyQueueLifetime::CallbackLease callbackLease(bleClient->proxyQueueLifetime_);

    if (!bleClient->connected_.load(std::memory_order_acquire) ||
        !bleClient->sessionPublicationGate_.accepts(sessionGeneration)) {
        return;
    }

    NimBLEAttValue attrValue = pCharacteristic->getValue();
    const uint8_t* rawData = attrValue.data();
    size_t rawLen = attrValue.size();

    if (rawLen == 0 || !rawData || rawLen > BleProxyQueueLifetime::kMaxPhoneCommandSize) {
        return;
    }

    uint16_t sourceChar = shortUuid(pCharacteristic->getUUID());
    uint8_t cmdBuf[BleProxyQueueLifetime::kMaxPhoneCommandSize];
    memcpy(cmdBuf, rawData, rawLen);

    bleClient->enqueuePhoneCommandForEpoch(cmdBuf, rawLen, sourceChar, queueEpoch, sessionGeneration,
                                          phoneSessionGeneration);
}

bool V1BLEClient::allocateProxyQueues() {
    if (!tryFinalizeProxyQueueRelease()) {
        return false;
    }

    if (proxyQueue_ && phone2v1Queue_) {
        return true;
    }

    releaseProxyQueues();
    if (proxyQueueLifetime_.releasePending()) {
        return false;
    }

    bool proxyQueueAllocatedInPsram = false;
    bool phoneQueueAllocatedInPsram = false;

    auto allocateBuffer = [&](size_t bytes, const char* label, bool& allocatedInPsram) -> void* {
        allocatedInPsram = false;

        void* buffer = heap_caps_malloc(bytes, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
        if (buffer) {
            allocatedInPsram = true;
            memset(buffer, 0, bytes);
            return buffer;
        }

        Serial.printf("[BLE] WARN: %s PSRAM allocation failed (%lu bytes), falling back to internal SRAM\n", label,
                      static_cast<unsigned long>(bytes));
        buffer = heap_caps_malloc(bytes, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        if (buffer) {
            memset(buffer, 0, bytes);
        }
        return buffer;
    };

    proxyQueue_ = static_cast<ProxyPacket*>(
        allocateBuffer(sizeof(*proxyQueue_) * PROXY_QUEUE_SIZE, "proxyQueue_", proxyQueueAllocatedInPsram));
    phone2v1Queue_ = static_cast<PhoneCommand*>(
        allocateBuffer(sizeof(*phone2v1Queue_) * PHONE_CMD_QUEUE_SIZE, "phone2v1Queue_", phoneQueueAllocatedInPsram));

    if (!proxyQueue_ || !phone2v1Queue_) {
        Serial.println("[BLE] ERROR: Proxy queue allocation failed; disabling proxy");
        releaseProxyQueues();
        proxyEnabled_ = false;
        return false;
    }

    proxyQueuesInPsram_ = proxyQueueAllocatedInPsram && phoneQueueAllocatedInPsram;
    proxyQueueHead_ = 0;
    proxyQueueTail_ = 0;
    proxyQueueCount_ = 0;
    phone2v1QueueHead_ = 0;
    phone2v1QueueTail_ = 0;
    phone2v1QueueCount_ = 0;
    proxyQueueLifetime_.open();

    Serial.printf("[BLE] Proxy queues allocated (proxy=%s phone=%s)\n",
                  proxyQueueAllocatedInPsram ? "PSRAM" : "INTERNAL", phoneQueueAllocatedInPsram ? "PSRAM" : "INTERNAL");
    return true;
}

void V1BLEClient::releaseProxyQueues() {
    // Close admission before acquiring queue ownership. A callback that already
    // passed its first gate rechecks this state after acquiring its queue lock.
    proxyQueueLifetime_.requestRelease();
    tryFinalizeProxyQueueRelease();
}

bool V1BLEClient::tryFinalizeProxyQueueRelease() {
    if (!proxyQueueLifetime_.releasePending()) {
        return true;
    }
    if (proxyQueueLifetime_.hasActiveCallbacks()) {
        return false;
    }

    // Repeated teardown after a completed release is intentionally lock-free.
    if (!proxyQueue_ && !phone2v1Queue_) {
        proxyQueuesInPsram_ = false;
        proxyQueueHead_ = 0;
        proxyQueueTail_ = 0;
        proxyQueueCount_ = 0;
        phone2v1QueueHead_ = 0;
        phone2v1QueueTail_ = 0;
        phone2v1QueueCount_ = 0;
        proxyQueueLifetime_.finishRelease();
        return true;
    }

    // Pin main-loop transport after closing callback admission. Detach the
    // phone ring under its copy lock; free storage only after leaving it.
    // A failed transport take leaves both buffers untouched for a loop retry.
    bool notifyLocked = false;
    if (bleNotifyMutex_) {
        if (xSemaphoreTake(bleNotifyMutex_, 0) != pdTRUE) {
            return false;
        }
        notifyLocked = true;
    }
    ProxyPacket* const proxyQueue = proxyQueue_;
    proxyQueue_ = nullptr;
    proxyQueuesInPsram_ = false;
    proxyQueueHead_ = 0;
    proxyQueueTail_ = 0;
    proxyQueueCount_ = 0;
    taskENTER_CRITICAL(&phoneQueueMux_);
    PhoneCommand* const phoneQueue = phone2v1Queue_;
    phone2v1Queue_ = nullptr;
    phone2v1QueueHead_ = 0;
    phone2v1QueueTail_ = 0;
    phone2v1QueueCount_ = 0;
    taskEXIT_CRITICAL(&phoneQueueMux_);

    if (proxyQueue) {
        heap_caps_free(proxyQueue);
    }
    if (phoneQueue) {
        heap_caps_free(phoneQueue);
    }
    proxyQueueLifetime_.finishRelease();

    if (notifyLocked) {
        xSemaphoreGive(bleNotifyMutex_);
    }
    return true;
}

bool V1BLEClient::initProxyServer(const char* deviceName) {
    if (proxyServerInitAttempted_) {
        return proxyServerInitialized_ && (!proxyEnabled_ || allocateProxyQueues());
    }
    if (!allocateProxyQueues()) {
        return false;
    }

    proxyServerInitAttempted_ = true;
    pServer_ = NimBLEDevice::createServer();

    pProxyService_ = pServer_->createService(V1_SERVICE_UUID);

    // Companion apps expect all six V1 characteristics.
    // Characteristic UUIDs from V1:
    // 92A0B2CE - Display data SHORT (notify) - primary alert data
    // 92A0B4E0 - V1 out LONG (notify)
    // 92A0B6D4 - Client write SHORT (writeNR)
    // 92A0B8D2 - Client write LONG (writeNR)
    // 92A0BCE0 - Notify characteristic
    // 92A0BAD4 - Write with response

    // Primary notify characteristic - display/alert data
    pProxyNotifyChar_ = pProxyService_->createCharacteristic("92A0B2CE-9E05-11E2-AA59-F23C91AEC05E",
                                                             NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);

    // V1 out LONG - notify (stores responses like voltage)
    pProxyNotifyLongChar_ = pProxyService_->createCharacteristic("92A0B4E0-9E05-11E2-AA59-F23C91AEC05E",
                                                                 NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);

    // Client write SHORT - primary command input
    pProxyWriteChar_ =
        pProxyService_->createCharacteristic("92A0B6D4-9E05-11E2-AA59-F23C91AEC05E", NIMBLE_PROPERTY::WRITE_NR);

    // Client write LONG
    NimBLECharacteristic* pWriteLong =
        pProxyService_->createCharacteristic("92A0B8D2-9E05-11E2-AA59-F23C91AEC05E", NIMBLE_PROPERTY::WRITE_NR);

    // Compatibility-only notify UUID: companion apps require its presence,
    // although the proxy never sends notifications on it.
    pProxyService_->createCharacteristic(V1_NOTIFY_ALT_UUID, NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);

    // Alternate write with response
    NimBLECharacteristic* pWriteAlt = pProxyService_->createCharacteristic(
        "92A0BAD4-9E05-11E2-AA59-F23C91AEC05E", NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);

    pProxyWriteCallbacks_.reset(new ProxyWriteCallbacks(this));
    pProxyWriteChar_->setCallbacks(pProxyWriteCallbacks_.get());
    pWriteLong->setCallbacks(pProxyWriteCallbacks_.get());
    pWriteAlt->setCallbacks(pProxyWriteCallbacks_.get());

    // Install server callbacks only after all characteristics exist.
    pProxyServerCallbacks_.reset(new ProxyServerCallbacks(this));
    pServer_->setCallbacks(pProxyServerCallbacks_.get());

    // Server::start resets GATT and stops any active advertiser. Register
    // during idle boot before either client can own the controller.
    if (!pServer_->start()) {
        releaseProxyQueues();
        return false;
    }
    proxyNameUpdatePending_ = !configureProxyAdvertisingPayload(deviceName);
    applyProxyAdvertisingCadence(true);
    return true;
}

bool V1BLEClient::isProxyAdvertising() const {
    return proxyServerInitialized_ && NimBLEDevice::getAdvertising()->isAdvertising();
}

void V1BLEClient::startProxyAdvertising() {
    if (!proxyServerInitialized_ || !pServer_) {
        Serial.println("Cannot start advertising - proxy server not initialized");
        return;
    }
    if (!applyPendingProxyName()) return;

    const uint64_t nowMs = proxyUptimeMs();
    if (!proxyFastStartWindowArmed_) {
        proxyFastStartWindowArmed_ = true;
        armProxyFastAdvertisingWindow(nowMs, PROXY_FAST_START_WINDOW_MS);
    }
    hostAdvertising_.request(*this, HostAdvertising::Action::Start, proxyFastAdvertisingActive(nowMs));
}

void V1BLEClient::forwardToProxy(const uint8_t* data, size_t length, uint16_t sourceCharUUID) {
    forwardToProxyForEpoch(data, length, sourceCharUUID, proxyQueueLifetime_.currentEpoch(),
                           sessionGeneration_.load(std::memory_order_acquire),
                           proxyPhoneSessionGeneration_.load(std::memory_order_acquire));
}

void V1BLEClient::forwardToProxyForEpoch(const uint8_t* data, size_t length, uint16_t sourceCharUUID,
                                         uint32_t queueEpoch, uint32_t sessionGeneration, uint32_t phoneSessionGeneration) {
    if (!proxyClientConnected_ || !admitsProxyQueueCopy(queueEpoch, sessionGeneration, phoneSessionGeneration)) {
        return;
    }

    if (length == 0 || length > PROXY_PACKET_MAX) {
        return;
    }

    // Only bounded queue copies/indices share this critical section. Transport
    // can wait on the BLE host, so callback admission must never share its mutex.
    const uint32_t receivedMs = static_cast<uint32_t>(millis());
    taskENTER_CRITICAL(&proxyQueueMux_);
    if (!admitsProxyQueueCopy(queueEpoch, sessionGeneration, phoneSessionGeneration) || !proxyQueue_) {
        taskEXIT_CRITICAL(&proxyQueueMux_);
        return;
    }

    // Drop the oldest packet when the ring is full.
    if (proxyQueueCount_ >= PROXY_QUEUE_SIZE) {
        proxyQueueTail_ = (proxyQueueTail_ + 1) % PROXY_QUEUE_SIZE;
        proxyQueueCount_--;
        ++proxyQueueTailRevision_;
    }

    ProxyPacket& pkt = proxyQueue_[proxyQueueHead_];
    memcpy(pkt.data, data, length);
    pkt.length = length;
    pkt.charUUID = sourceCharUUID;
    pkt.tsMs = receivedMs;
    pkt.sessionGeneration = sessionGeneration;
    pkt.phoneSessionGeneration = phoneSessionGeneration;
    pkt.notifyRetryPending = false;
    proxyQueueHead_ = (proxyQueueHead_ + 1) % PROXY_QUEUE_SIZE;
    proxyQueueCount_++;
    taskEXIT_CRITICAL(&proxyQueueMux_);
}

int V1BLEClient::processProxyQueue() {
    if (!proxyQueueLifetime_.isOpen() || !proxyEnabled_ || !proxyClientConnected_ ||
        proxyQueueCount_ == 0) {
        return 0;
    }

    // Pin storage and exclude another consumer while transport runs. The BLE
    // callback uses only proxyQueueMux_, never this transport/lifetime mutex.
    SemaphoreGuard lock(bleNotifyMutex_, 0);
    if (!lock.locked()) {
        return 0; // Skip this cycle, try again next loop (counter incremented in SemaphoreGuard)
    }
    if (!proxyQueueLifetime_.isOpen() || !proxyQueue_) {
        return 0;
    }

    int sent = 0;

    // Callbacks can replenish the ring during notify; keep each loop bounded.
    for (size_t visited = 0; visited < PROXY_QUEUE_SIZE; ++visited) {
        ProxyPacket pkt;
        uint64_t tailRevision = 0;
        taskENTER_CRITICAL(&proxyQueueMux_);
        if (!proxyQueueLifetime_.isOpen() || proxyQueueCount_ == 0) {
            taskEXIT_CRITICAL(&proxyQueueMux_);
            break;
        }
        pkt = proxyQueue_[proxyQueueTail_];
        tailRevision = proxyQueueTailRevision_;
        taskEXIT_CRITICAL(&proxyQueueMux_);
        NimBLECharacteristic* targetChar = nullptr;
        if (pkt.charUUID == V1_SHORT_UUID_DISPLAY_LONG && pProxyNotifyLongChar_) {
            targetChar = pProxyNotifyLongChar_;
        } else if (pProxyNotifyChar_) {
            targetChar = pProxyNotifyChar_;
        }

        // A retained response belongs to the detector and phone present at
        // ingress. Reconnect must not replay it to a later session.
        const uint16_t phoneHandle = phoneConnectionForSession(pkt.phoneSessionGeneration);
        const bool retryExpired = pkt.notifyRetryPending &&
            static_cast<uint32_t>(millis() - pkt.tsMs) >= PROXY_NOTIFY_RETRY_MAX_AGE_MS;
        bool notifyFailed = false;
        bool retainHead = false;
        if (targetChar && !retryExpired && phoneHandle != BLE_HS_CONN_HANDLE_NONE &&
            acceptsProxySessions(pkt.sessionGeneration, pkt.phoneSessionGeneration)) {
            // Target the owning phone: a failed broadcast can follow a successful
            // send to another peer, making a broadcast retry unsafe.
            if (targetChar->notify(pkt.data, pkt.length, phoneHandle)) {
                sent++;
            } else {
                notifyFailed = true;
                if (static_cast<uint32_t>(millis() - pkt.tsMs) < PROXY_NOTIFY_RETRY_MAX_AGE_MS) {
                    // Yield to the main loop without losing or reordering this
                    // notification. Keep its original age so recovery stays bounded.
                    retainHead = true;
                }
            }
        }

        taskENTER_CRITICAL(&proxyQueueMux_);
        // The producer may have evicted this head, even wrapped to the same
        // slot. Never pop or mark a newer notification on its behalf.
        if (proxyQueueCount_ > 0 && proxyQueueTailRevision_ == tailRevision) {
            if (retainHead) {
                proxyQueue_[proxyQueueTail_].notifyRetryPending = true;
            } else {
                proxyQueueTail_ = (proxyQueueTail_ + 1) % PROXY_QUEUE_SIZE;
                proxyQueueCount_--;
                ++proxyQueueTailRevision_;
            }
        }
        taskEXIT_CRITICAL(&proxyQueueMux_);
        if (notifyFailed) {
            break;
        }
    }

    return sent;
}

bool V1BLEClient::enqueuePhoneCommand(const uint8_t* data, size_t length, uint16_t sourceCharUUID) {
    const uint32_t sessionGeneration = sessionGeneration_.load(std::memory_order_acquire);
    return enqueuePhoneCommandForEpoch(data, length, sourceCharUUID, proxyQueueLifetime_.currentEpoch(),
                                      sessionGeneration, proxyPhoneSessionGeneration_.load(std::memory_order_acquire));
}

bool V1BLEClient::enqueuePhoneCommandForEpoch(const uint8_t* data, size_t length, uint16_t sourceCharUUID,
                                             uint32_t queueEpoch, uint32_t sessionGeneration, uint32_t phoneSessionGeneration) {
    if (!data || length == 0 || length > BleProxyQueueLifetime::kMaxPhoneCommandSize) {
        return false;
    }
    if (!connected_.load(std::memory_order_acquire) ||
        !admitsProxyQueueCopy(queueEpoch, sessionGeneration, phoneSessionGeneration)) {
        return false;
    }

    // The void callback cannot report backpressure to the peer. Serialize
    // only the bounded ring work, rather than dropping on a
    // consumer's zero-wait mutex. No transport or allocation occurs here.
    taskENTER_CRITICAL(&phoneQueueMux_);
    if (!connected_.load(std::memory_order_acquire) ||
        !admitsProxyQueueCopy(queueEpoch, sessionGeneration, phoneSessionGeneration) || !phone2v1Queue_) {
        taskEXIT_CRITICAL(&phoneQueueMux_);
        return false;
    }

    if (phone2v1QueueCount_ >= PHONE_CMD_QUEUE_SIZE) {
        // Preserve the established queue policy: evict oldest, keep newest.
        phone2v1QueueTail_ = (phone2v1QueueTail_ + 1) % PHONE_CMD_QUEUE_SIZE;
        phone2v1QueueCount_--;
    }

    PhoneCommand& pkt = phone2v1Queue_[phone2v1QueueHead_];
    memcpy(pkt.data, data, length);
    pkt.length = length;
    pkt.charUUID = sourceCharUUID;
    pkt.sessionGeneration = sessionGeneration;
    pkt.phoneSessionGeneration = phoneSessionGeneration;
    pkt.notifyRetryPending = false;
    phone2v1QueueHead_ = (phone2v1QueueHead_ + 1) % PHONE_CMD_QUEUE_SIZE;
    phone2v1QueueCount_++;
    taskEXIT_CRITICAL(&phoneQueueMux_);
    return true;
}

uint8_t V1BLEClient::PhoneLongCommandOwner::collectAlertRequest(const PhoneCommand& packet, uint16_t chunkBit) {
    if (malformedAlert || destination != 0xDA ||
        (requestId != PACKET_ID_REQ_START_ALERT && requestId != PACKET_ID_REQ_STOP_ALERT)) return 0;
    const size_t size = packet.length - 1;
    if (count > alertPartSizes.size() || size > alertBytes.size() - alertSize) {
        malformedAlert = true;
        return 0;
    }

    const size_t index = (packet.data[0] >> 4) - 1;
    size_t offset = 0;
    for (size_t part = 0; part < index; ++part) offset += alertPartSizes[part];
    memmove(alertBytes.data() + offset + size, alertBytes.data() + offset, alertSize - offset);
    memcpy(alertBytes.data() + offset, packet.data + 1, size);
    alertPartSizes[index] = size;
    alertSize += size;
    if ((sentMask | chunkBit) != ((uint16_t{1} << count) - 1)) return 0;
    return v1AlertRequestId(alertBytes.data(), alertSize);
}

int V1BLEClient::processPhoneCommandQueue() {
    CommandScope commandScope(*this, V1CommandOwner::PhoneProxy);
    if (proxyQueueLifetime_.releasePending() || !connected_.load(std::memory_order_relaxed)) {
        return 0;
    }

    // Queue allocation and V1 connection lifetimes are separate. Preserve the
    // callback's V1 generation through retries so neither can cross reconnect.
    auto& pending = proxyQueueLifetime_.pendingPhoneCommand();
    if (proxyQueueLifetime_.takePhoneCommandReset() ||
        (pending.length != 0 && !acceptsProxySessions(pending.detectorGeneration, pending.phoneGeneration))) {
        cancelCommand(V1CommandOwner::PhoneProxy);
        pending.length = 0;
        phoneLongCommandOwner_ = {};
    }
    if (!acceptsProxySessions(phoneLongCommandOwner_.sessionGeneration, phoneLongCommandOwner_.phoneSessionGeneration)) {
        phoneLongCommandOwner_ = {};
    }
    // A completed release can still leave a command reset for the main loop.
    if (!proxyQueueLifetime_.isOpen()) {
        return 0;
    }

    PhoneCommand pktCopy;
    uint16_t charUUID = 0;
    bool hasPacket = false;

    if (pending.length != 0) {
        configASSERT(pending.length <= sizeof(pending.data));
        memcpy(pktCopy.data, pending.data, pending.length);
        pktCopy.length = pending.length;
        pktCopy.sessionGeneration = pending.detectorGeneration;
        pktCopy.phoneSessionGeneration = pending.phoneGeneration;
        charUUID = pending.charUUID;
        hasPacket = true;
    } else {
        taskENTER_CRITICAL(&phoneQueueMux_);
        // Discard retired sessions under the queue lock before selecting the
        // next command. At most PHONE_CMD_QUEUE_SIZE entries can be visited.
        while (phone2v1Queue_ && phone2v1QueueCount_ > 0) {
            PhoneCommand& pkt = phone2v1Queue_[phone2v1QueueTail_];
            phone2v1QueueTail_ = (phone2v1QueueTail_ + 1) % PHONE_CMD_QUEUE_SIZE;
            phone2v1QueueCount_--;
            if (!acceptsProxySessions(pkt.sessionGeneration, pkt.phoneSessionGeneration)) {
                continue;
            }
            configASSERT(pkt.length <= BleProxyQueueLifetime::kMaxPhoneCommandSize);
            memcpy(pktCopy.data, pkt.data, pkt.length);
            pktCopy.length = pkt.length;
            pktCopy.sessionGeneration = pkt.sessionGeneration;
            pktCopy.phoneSessionGeneration = pkt.phoneSessionGeneration;
            charUUID = pkt.charUUID;
            hasPacket = true;
            break;
        }
        taskEXIT_CRITICAL(&phoneQueueMux_);
    }

    if (!hasPacket) {
        return 0;
    }
    if (!proxyQueueLifetime_.isOpen() || !acceptsProxySessions(pktCopy.sessionGeneration, pktCopy.phoneSessionGeneration)) {
        pending.length = 0;
        return 0;
    }

    // Decode only the four ESP header bytes used for pacing; leave every
    // queued payload and its order intact. An indexed header may itself span
    // chunks, and BLE can deliver the chunks out of order.
    PhoneLongCommandOwner longOwner = phoneLongCommandOwner_;
    bool indexed = false;
    bool hasHeader = true;
    uint16_t chunkBit = 0;
    if (charUUID == V1_SHORT_UUID_COMMAND_LONG) {
        const auto isRawFrame = [](const PhoneCommand& packet) {
            // 0xAA is also index 10/count 10. A complete raw ESP envelope
            // distinguishes the compatibility path from that continuation.
            return packet.length >= 6 && packet.data[0] == ESP_PACKET_START &&
                   (packet.data[1] & 0xF0) == 0xD0 && (packet.data[2] & 0xF0) == 0xE0 &&
                   packet.length == 6u + packet.data[4] && packet.data[packet.length - 1] == ESP_PACKET_END;
        };
        if (isRawFrame(pktCopy)) {
            phoneLongCommandOwner_ = {};
        } else {
            indexed = true;
            const uint8_t index = pktCopy.data[0] >> 4;
            const uint8_t count = pktCopy.data[0] & 0x0F;
            bool valid = pktCopy.length >= 2 && pktCopy.length <= 20 && index != 0 && index <= count;
            if (valid) chunkBit = uint16_t{1} << (index - 1);
            if (valid && (longOwner.sessionGeneration != pktCopy.sessionGeneration ||
                          longOwner.phoneSessionGeneration != pktCopy.phoneSessionGeneration ||
                          longOwner.count != count || (longOwner.sentMask & chunkBit) != 0)) {
                longOwner = {};
                hasHeader = false;
                uint8_t starts[4][4] = {};
                uint8_t lengths[4] = {};
                uint16_t seen = 0;
                bool boundary = false;
                bool otherCommandQueued = false;
                const auto inspect = [&](const PhoneCommand& chunk) {
                    const uint8_t part = chunk.data[0] >> 4;
                    const uint16_t bit = part ? uint16_t{1} << (part - 1) : 0;
                    if (chunk.length < 2 || chunk.length > 20 || part == 0 || part > count ||
                        (chunk.data[0] & 0x0F) != count || (seen & bit) != 0 || isRawFrame(chunk)) {
                        boundary = true;
                        return;
                    }
                    seen |= bit;
                    if (part <= 4) {
                        lengths[part - 1] = std::min<size_t>(4, chunk.length - 1);
                        memcpy(starts[part - 1], chunk.data + 1, lengths[part - 1]);
                    }
                };
                inspect(pktCopy);
                taskENTER_CRITICAL(&phoneQueueMux_);
                for (size_t n = 0; phone2v1Queue_ && n < phone2v1QueueCount_ && !boundary; ++n) {
                    const PhoneCommand& queued = phone2v1Queue_[(phone2v1QueueTail_ + n) % PHONE_CMD_QUEUE_SIZE];
                    if (queued.sessionGeneration != pktCopy.sessionGeneration ||
                        queued.phoneSessionGeneration != pktCopy.phoneSessionGeneration) continue;
                    if (queued.charUUID == V1_SHORT_UUID_COMMAND_LONG) inspect(queued);
                    else otherCommandQueued = true;
                }
                taskEXIT_CRITICAL(&phoneQueueMux_);
                uint8_t header[4] = {};
                size_t used = 0;
                for (size_t part = 0; part < 4 && lengths[part] != 0 && used < sizeof(header); ++part) {
                    const size_t copy = std::min<size_t>(lengths[part], sizeof(header) - used);
                    memcpy(header + used, starts[part], copy);
                    used += copy;
                }
                hasHeader = used == sizeof(header);
                valid = hasHeader ? header[0] == ESP_PACKET_START
                                  : !boundary && !otherCommandQueued && seen != ((uint16_t{1} << count) - 1);
                if (valid && hasHeader) {
                    longOwner = {pktCopy.sessionGeneration, pktCopy.phoneSessionGeneration, header[1], header[3], count, 0};
                }
            }
            if (!valid) {
                // A malformed/incomplete candidate must not borrow the next
                // command's destination or request ID.
                phoneLongCommandOwner_ = {};
                pending.length = 0;
                return 0;
            }
        }
    }
    const bool heldOff = indexed
        ? !hasHeader || isV1RequestHeldOff(longOwner.destination, longOwner.requestId)
        : isV1WriteHeldOff(pktCopy.data, pktCopy.length);
    const uint8_t indexedAlertRequestId = indexed && hasHeader ? longOwner.collectAlertRequest(pktCopy, chunkBit) : 0;
    const CommandFlowKey indexedFlowKey{longOwner.destination, longOwner.requestId, true,
        !indexed || (longOwner.sentMask | chunkBit) == ((uint16_t{1} << longOwner.count) - 1)};

    // Send outside queue lock - BLE write can take time
    // HOT PATH: try-lock only, skip if busy
    SendResult result = SendResult::FAILED;
    if (heldOff && !commandInFlight(V1CommandOwner::PhoneProxy)) {
        result = SendResult::NOT_YET;
    } else if (bleNotifyMutex_) {
        SemaphoreGuard lock(bleNotifyMutex_, 0);
        if (!lock.locked()) {
            // Retry the pending command next loop; preserve NOT_YET semantics.
            pending.retain(pktCopy.data, pktCopy.length, charUUID, pktCopy.sessionGeneration, pktCopy.phoneSessionGeneration);
            return 0;
        }
        if (!acceptsProxySessions(pktCopy.sessionGeneration, pktCopy.phoneSessionGeneration)) {
            pending.length = 0;
            return 0;
        }
        NimBLERemoteCharacteristic* characteristic =
            charUUID == V1_SHORT_UUID_COMMAND_LONG && pCommandCharLong_ ? pCommandCharLong_ : pCommandChar_;
        const bool response = characteristic && characteristic == pCommandChar_ && characteristic->canWrite();
        result = sendCharacteristicCommand(characteristic, pktCopy.data, pktCopy.length, response,
                                           pktCopy.phoneSessionGeneration, indexedAlertRequestId,
                                           indexed ? &indexedFlowKey : nullptr);
    } else {
        // Handles are main-loop-owned. The shared worker gate pins them until
        // completion, including raw B8D2 frames larger than MTU - 3.
        NimBLERemoteCharacteristic* characteristic =
            charUUID == V1_SHORT_UUID_COMMAND_LONG && pCommandCharLong_ ? pCommandCharLong_ : pCommandChar_;
        const bool response = characteristic && characteristic == pCommandChar_ && characteristic->canWrite();
        result = sendCharacteristicCommand(characteristic, pktCopy.data, pktCopy.length, response,
                                           pktCopy.phoneSessionGeneration, indexedAlertRequestId,
                                           indexed ? &indexedFlowKey : nullptr);
    }

    switch (result) {
    case SendResult::SENT: {
        if (indexed) {
            longOwner.sentMask |= chunkBit;
            const bool complete = longOwner.sentMask == ((uint16_t{1} << longOwner.count) - 1);
            phoneLongCommandOwner_ = complete ? PhoneLongCommandOwner{} : longOwner;
        }
        pending.length = 0;
        return 1;
    }
    case SendResult::IN_FLIGHT:
    case SendResult::NOT_YET:
        pending.retain(pktCopy.data, pktCopy.length, charUUID, pktCopy.sessionGeneration, pktCopy.phoneSessionGeneration);
        return 0;
    case SendResult::FAILED:
    default:
        if (indexed) phoneLongCommandOwner_ = {};
        pending.length = 0;
        return 0;
    }
}
