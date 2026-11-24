#include "client_scan_grant.h"
// FreeRTOS transport task, request queues and BLE callbacks. Callbacks enqueue
// events; the main loop applies them. applyBleEvent fills bleBuf_ for the
// command parser to drain.

#include "obd_runtime_module.h"
#include "obd_elm327_parser.h"
#include "obd_scan_policy.h"
#include "obd_string_utils.h"
#include "obd_transport_control_dispatch.h"

#include <algorithm>
#include <cstring>

#ifndef UNIT_TEST
extern "C" {
#include "nimble/nimble/host/include/host/ble_att.h"
#include "nimble/nimble/host/include/host/ble_hs.h"
#include "nimble/nimble/include/nimble/ble.h"
}
#endif

#include "../../psram_freertos_alloc.h"

#ifndef UNIT_TEST
#include "ble_client.h"
#include "obd_ble_client.h"
#endif

// FILE-SCOPE HELPERS — copyString for transport code

using ObdStringUtils::copyString;

namespace {

// The production transport task is intentionally firmware-lifetime and bound
// to one OBD client/runtime pair. Repeated setup with the same dependencies is
// idempotent; silently accepting a different pair would leave the task calling
// the original objects while the caller believes the new binding is active.
bool obdTransportBindingAccepted(bool taskActive, const void* boundClient, const void* boundRuntime,
                                 const void* requestedClient, const void* requestedRuntime) {
    return !taskActive || (boundClient == requestedClient && boundRuntime == requestedRuntime);
}

} // namespace

#ifndef UNIT_TEST
constexpr UBaseType_t OBD_TRANSPORT_QUEUE_DEPTH = 1;
constexpr uint32_t OBD_TRANSPORT_STACK_SIZE = 8192;
constexpr UBaseType_t OBD_TRANSPORT_PRIORITY = 1;
constexpr TickType_t OBD_TRANSPORT_RECEIVE_TIMEOUT_TICKS = pdMS_TO_TICKS(20);
constexpr TickType_t OBD_TRANSPORT_CONTROL_RETRY_TICKS = pdMS_TO_TICKS(20);
constexpr size_t OBD_TRANSPORT_ADDR_BUF_LEN = 18;
constexpr size_t OBD_TRANSPORT_CMD_BUF_LEN = 16;

// TRANSPORT INFRASTRUCTURE — FreeRTOS task, queues, anonymous namespace state

struct ObdTransportRequest {
    ScanToken token{};
    ObdTransportOp op = ObdTransportOp::NONE;
    uint32_t requestId = 0;
    uint32_t timeoutMs = 0;
    uint32_t nowMs = 0;
    uint32_t dispatchEpoch = 0;
    uint8_t runtimeStateCode = 0;
    char address[OBD_TRANSPORT_ADDR_BUF_LEN] = {};
    uint8_t addrType = 0;
    bool preferCachedAttributes = false;
    char cmd[OBD_TRANSPORT_CMD_BUF_LEN] = {};
    bool withResponse = false;
    bool deleteBond = false;
};

struct ObdTransportContext {
    ObdBleClient* bleClient = nullptr;
    ObdRuntimeModule* runtime = nullptr;
};

struct ObdTransportRuntime {
    QueueHandle_t requestQueue = nullptr;
    QueueHandle_t controlQueue = nullptr;
    QueueHandle_t resultQueue = nullptr;
    TaskHandle_t task = nullptr;
    PsramQueueAllocation requestQueueAllocation = {};
    PsramQueueAllocation controlQueueAllocation = {};
    PsramQueueAllocation resultQueueAllocation = {};
    bool requestQueueInPsram = false;
    bool controlQueueInPsram = false;
    bool resultQueueInPsram = false;
    bool taskStackInPsram = false;
    ObdTransportRequestEpoch requestEpoch;
    ObdTransportControlDispatch<ObdTransportRequest> controlDispatch;
    ObdTransportContext context = {};
};

ObdTransportRuntime sObdTransport;

void publishObdTransportResult(const ObdTransportResult& result) {
    if (sObdTransport.resultQueue) {
        xQueueOverwrite(sObdTransport.resultQueue, &result);
    }
}

bool serviceObdTransportControl(ObdTransportContext* context) {
    if (!context || !context->bleClient) {
        return false;
    }

    return sObdTransport.controlDispatch.service(sObdTransport.controlQueue, sObdTransport.requestQueue,
                                                 *context->bleClient,
                                                 [context](const ObdTransportRequest& control, bool bondDeleteAttempted,
                                                           bool bondDeleted, bool success, bool timedOut) {
                                                     ObdTransportResult result{};
                                                     result.ready = true;
                                                     result.op = ObdTransportOp::DISCONNECT;
                                                     result.requestId = control.requestId;
                                                     result.issuedMs = control.nowMs;
                                                     result.success = success;
                                                     result.timedOut = timedOut;
                                                     result.bondDeleteAttempted = bondDeleteAttempted;
                                                     result.bondDeleted = bondDeleted;
                                                     result.bleError = context->bleClient->getLastBleError();
                                                     publishObdTransportResult(result);
                                                 });
}

void obdTransportTaskEntry(void* param) {
    auto* context = static_cast<ObdTransportContext*>(param);
    if (!context || !context->bleClient || !context->runtime) {
        vTaskDeleteWithCaps(nullptr);
        return;
    }

    while (true) {
        context->bleClient->serviceDeferredLinkState();
        if (serviceObdTransportControl(context)) {
            vTaskDelay(OBD_TRANSPORT_CONTROL_RETRY_TICKS);
            continue;
        }

        ObdTransportRequest request{};
        if (!sObdTransport.requestQueue ||
            xQueueReceive(sObdTransport.requestQueue, &request, OBD_TRANSPORT_RECEIVE_TIMEOUT_TICKS) != pdTRUE) {
            context->bleClient->serviceDeferredLinkState();
            continue;
        }

        // A control request arriving while a data request was queued wins.
        // The local request is intentionally dropped with the old session.
        context->bleClient->serviceDeferredLinkState();
        if (serviceObdTransportControl(context)) {
            if (request.op==ObdTransportOp::CONNECT) obdClientGrant().abandon(request.token);
            vTaskDelay(OBD_TRANSPORT_CONTROL_RETRY_TICKS);
            continue;
        }

        ObdTransportResult result{};
        result.ready = true;
        result.op = request.op;
        result.requestId = request.requestId;
        result.issuedMs = request.nowMs;

        // This CAS is the operation's linearization point. A disconnect that
        // advanced the epoch first drops this stale request; a disconnect
        // that advances it afterward waits for this one in-flight call.
        if (!sObdTransport.requestEpoch.tryClaim(request.dispatchEpoch)) {
            if (request.op==ObdTransportOp::CONNECT) obdClientGrant().abandon(request.token);
            continue;
        }

        switch (request.op) {
        case ObdTransportOp::CONNECT:
            result.success = context->bleClient->connectWithGrant(request.token,request.address, request.addrType, request.timeoutMs,
                                                         request.preferCachedAttributes);
            result.bleError = context->bleClient->getLastBleError();
            break;
        case ObdTransportOp::DISCONNECT:
            // Production disconnects use the priority control path so their
            // result is callback-confirmed rather than command-accepted.
            result.success = false;
            result.bleError = context->bleClient->getLastBleError();
            break;
        case ObdTransportOp::DISCOVER:
            result.success = context->bleClient->discoverServices();
            result.bleError = context->bleClient->getLastBleError();
            break;
        case ObdTransportOp::SUBSCRIBE:
            result.success = context->bleClient->subscribeNotify([](const uint8_t* data, size_t len) {
                if (sObdTransport.context.runtime) {
                    sObdTransport.context.runtime->onBleData(data, len);
                }
            });
            result.bleError = context->bleClient->getLastBleError();
            break;
        case ObdTransportOp::WRITE:
            result.success = context->bleClient->writeCommand(request.cmd, request.withResponse);
            result.bleError = context->bleClient->getLastBleError();
            break;
        case ObdTransportOp::RSSI_READ:
            result.success = true;
            result.rssi = context->bleClient->getRssi(request.nowMs);
            result.bleError = context->bleClient->getLastBleError();
            break;
        case ObdTransportOp::NONE:
        default:
            result.success = false;
            break;
        }

        sObdTransport.requestEpoch.releaseClaim();
        context->bleClient->serviceDeferredLinkState();
        publishObdTransportResult(result);
        taskYIELD();
    }
}

bool ensureObdTransportRuntime(ObdBleClient* bleClient, ObdRuntimeModule* runtime) {
    if (!bleClient || !runtime) {
        Serial.println("[OBD] ERROR: transport dependencies not provided");
        return false;
    }

    if (!obdTransportBindingAccepted(sObdTransport.task != nullptr, sObdTransport.context.bleClient,
                                     sObdTransport.context.runtime, bleClient, runtime)) {
        Serial.println("[OBD] ERROR: transport runtime cannot be rebound after task creation");
        return false;
    }

    if (!sObdTransport.requestQueue) {
        sObdTransport.requestQueue =
            createQueuePreferPsram(OBD_TRANSPORT_QUEUE_DEPTH, sizeof(ObdTransportRequest),
                                   sObdTransport.requestQueueAllocation, &sObdTransport.requestQueueInPsram);
        if (!sObdTransport.requestQueue) {
            Serial.println("[OBD] ERROR: failed to create transport request queue");
            return false;
        }
    }
    if (!sObdTransport.controlQueue) {
        sObdTransport.controlQueue =
            createQueuePreferPsram(OBD_TRANSPORT_QUEUE_DEPTH, sizeof(ObdTransportRequest),
                                   sObdTransport.controlQueueAllocation, &sObdTransport.controlQueueInPsram);
        if (!sObdTransport.controlQueue) {
            Serial.println("[OBD] ERROR: failed to create transport control queue");
            return false;
        }
    }
    if (!sObdTransport.resultQueue) {
        sObdTransport.resultQueue =
            createQueuePreferPsram(OBD_TRANSPORT_QUEUE_DEPTH, sizeof(ObdTransportResult),
                                   sObdTransport.resultQueueAllocation, &sObdTransport.resultQueueInPsram);
        if (!sObdTransport.resultQueue) {
            Serial.println("[OBD] ERROR: failed to create transport result queue");
            return false;
        }
    }
    if (!sObdTransport.task) {
        sObdTransport.context.bleClient = bleClient;
        sObdTransport.context.runtime = runtime;
        const BaseType_t rc =
            createTaskPinnedToCoreInternalStack(obdTransportTaskEntry, "ObdTransport", OBD_TRANSPORT_STACK_SIZE,
                                                &sObdTransport.context, OBD_TRANSPORT_PRIORITY, &sObdTransport.task, 0);
        if (rc != pdPASS) {
            Serial.println("[OBD] ERROR: failed to create transport task");
            return false;
        }
    }
    return true;
}

#endif

// BLE EVENT QUEUE — enqueue / drain / apply BLE events from callbacks

bool ObdRuntimeModule::enqueueBleEvent(const BleEvent& event) {
    ScanToken evicted{};
    taskENTER_CRITICAL(&bleEventQueueMux_);
    if (bleEventQueueCount_ >= BLE_EVENT_QUEUE_DEPTH) {
        const BleEvent& dropped = bleEventQueue_[bleEventQueueHead_];
        // A queued disconnect retires this session before later radio bytes.
        if (dropped.type == BleEventType::DISCONNECT) {
            taskEXIT_CRITICAL(&bleEventQueueMux_);
            return false;
        }
        if (dropped.type==BleEventType::DEVICE_FOUND) evicted={RadioOwner::Obd,dropped.epoch,dropped.attempt};
        if (dropped.type == BleEventType::DATA) {
            bleEventQueueLostData_ = true;
        }
        bleEventQueueHead_ = (bleEventQueueHead_ + 1) % BLE_EVENT_QUEUE_DEPTH;
        bleEventQueueCount_--;
    }

    const size_t tail = (bleEventQueueHead_ + bleEventQueueCount_) % BLE_EVENT_QUEUE_DEPTH;
    bleEventQueue_[tail] = event;
    bleEventQueueCount_++;
    taskEXIT_CRITICAL(&bleEventQueueMux_);
    if(evicted.attempt) obdClientGrant().abandon(evicted);
    return true;
}

bool ObdRuntimeModule::popBleEvent(BleEvent& event) {
    taskENTER_CRITICAL(&bleEventQueueMux_);
    if (bleEventQueueCount_ == 0) {
        taskEXIT_CRITICAL(&bleEventQueueMux_);
        return false;
    }

    event = bleEventQueue_[bleEventQueueHead_];
    // Mark the first surviving data, even if it already contains the prompt.
    // A marker on the newest entry can arrive after this command has finished.
    if (bleEventQueueLostData_ && event.type == BleEventType::DATA) {
        event.overflowed = true;
        bleEventQueueLostData_ = false;
    }
    bleEventQueueHead_ = (bleEventQueueHead_ + 1) % BLE_EVENT_QUEUE_DEPTH;
    bleEventQueueCount_--;
    taskEXIT_CRITICAL(&bleEventQueueMux_);
    return true;
}

void ObdRuntimeModule::applyBleEvent(const BleEvent& event) {
    switch (event.type) {
    case BleEventType::DEVICE_FOUND: {
        const ScanToken carried{RadioOwner::Obd,event.epoch,event.attempt};
        if (!event.epoch || !event.attempt || event.epoch!=currentHostEpoch() || event.attempt!=scanAttempt_.load()) {
            obdClientGrant().abandon(carried);
            return;
        }
        if (state_ != ObdConnectionState::SCANNING || event.address[0] == '\0' || event.rssi < minRssi_) {
            obdClientGrant().abandon(carried);
            return;
        }
        copyString(pendingAddress_, sizeof(pendingAddress_), event.address);
        pendingRssi_ = event.rssi;
        pendingAddrType_ = event.addrType;
        pendingDeviceFound_ = true;
        foundGrant_=carried;
        return;
    }

    case BleEventType::DISCONNECT:
        bleDisconnected_ = true;
        bleDisconnectReason_ = event.disconnectReason;
        return;

    case BleEventType::DATA:
        if (bleDataReady_ || (state_ != ObdConnectionState::AT_INIT && state_ != ObdConnectionState::POLLING)) {
            return;
        }
        {
            const size_t remaining = BLE_BUF_LEN - 1 - bleBufLen_;
            const size_t toCopy = std::min(event.dataLen, remaining);
            if (toCopy > 0) {
                memcpy(bleBuf_ + bleBufLen_, event.data, toCopy);
                bleBufLen_ += toCopy;
                bleBuf_[bleBufLen_] = '\0';
            }
            if (toCopy < event.dataLen || event.overflowed) {
                bleOverflowed_ = true;
            }
            if (event.dataReady) {
                bleResponseReceivedMs_ = event.receivedMs;
                bleDataReady_ = true;
            } else if (activeCommand_.kind == ObdCommandKind::SPEED && !bleSpeedPayloadTimed_ && !bleOverflowed_) {
                // The adapter can split a complete measurement and its prompt
                // across notifications. A delayed prompt cannot renew the speed.
                if (decodeSpeedKmh(parseElm327Response(bleBuf_, bleBufLen_)) >= 0.0f) {
                    bleSpeedPayloadMs_ = event.receivedMs;
                    bleSpeedPayloadTimed_ = true;
                }
            }
        }
        return;
    }
}

void ObdRuntimeModule::drainBleEventQueue() {
    BleEvent event;
    while (popBleEvent(event)) {
        applyBleEvent(event);
    }
}

void ObdRuntimeModule::clearBleResponseState() {
    bleBufLen_ = 0;
    bleBuf_[0] = '\0';
    bleDataReady_ = false;
    bleResponseReceivedMs_ = 0;
    bleSpeedPayloadTimed_ = false;
    bleOverflowed_ = false;
}

// BLE ABSTRACTION WRAPPERS — thin layer over bleClient_

bool ObdRuntimeModule::startBleScan() {
#ifndef UNIT_TEST
    if (bleClient_) bleClient_->startScan(this, minRssi_);
    return false; // Runtime consumes the host start receipt in update().
#else
    testStartScanCalls_++;
    return true;
#endif
}

bool ObdRuntimeModule::connectBle(uint32_t timeoutMs, bool preferCachedAttributes) {
    const char* const address = connectAddress_[0] != '\0' ? connectAddress_ : savedAddress_;
    const uint8_t addrType = connectAddress_[0] != '\0' ? connectAddrType_ : savedAddrType_;
#ifndef UNIT_TEST
    const bool connected = bleClient_->connectWithGrant(connectGrant_,address, addrType, timeoutMs, preferCachedAttributes);
    return connected;
#else
    (void)address;
    (void)addrType;
    (void)timeoutMs;
    (void)preferCachedAttributes;
    testConnectCalls_++;
    return true;
#endif
}

bool ObdRuntimeModule::isBleConnected() const {
#ifndef UNIT_TEST
    return bleClient_ && bleClient_->isConnected();
#else
    return testBleConnected_;
#endif
}

bool ObdRuntimeModule::isBleSecurityReady() const {
#ifndef UNIT_TEST
    return bleClient_->isSecurityReady();
#else
    return true;
#endif
}

bool ObdRuntimeModule::isBleEncrypted() const {
#ifndef UNIT_TEST
    return bleClient_->isEncrypted();
#else
    return true;
#endif
}

bool ObdRuntimeModule::isBleBonded() const {
#ifndef UNIT_TEST
    return bleClient_->isBonded();
#else
    return true;
#endif
}

bool ObdRuntimeModule::isBleAuthenticated() const {
#ifndef UNIT_TEST
    return bleClient_->isAuthenticated();
#else
    return true;
#endif
}

int ObdRuntimeModule::getBleLastError() const {
#ifndef UNIT_TEST
    return bleClient_->getLastBleError();
#else
    return 0;
#endif
}

int ObdRuntimeModule::getBleSecurityFailure() const {
#ifndef UNIT_TEST
    return bleClient_->getLastSecurityError();
#else
    return 0;
#endif
}

bool ObdRuntimeModule::discoverBleServices() {
#ifndef UNIT_TEST
    const bool discovered = bleClient_->discoverServices();
    return discovered;
#else
    testDiscoverCalls_++;
    return true;
#endif
}

bool ObdRuntimeModule::subscribeBleNotifications() {
    // Production subscribe is handled by the transport task in
    // obdTransportTaskEntry() which routes via sObdTransport.context.runtime
    // (proper DI).  This method is only called from the UNIT_TEST fallback
    // path in beginTransportRequest().
#ifdef UNIT_TEST
    return true;
#else
    // Should never be reached — production uses the transport queue.
    return false;
#endif
}

bool ObdRuntimeModule::writeBleCommand(const char* cmd, bool withResponse) {
#ifndef UNIT_TEST
    const bool wrote = bleClient_->writeCommand(cmd, withResponse);
    return wrote;
#else
    copyString(testLastCommand_, sizeof(testLastCommand_), cmd);
    testLastWriteWithResponse_ = withResponse;
    return true;
#endif
}

void ObdRuntimeModule::refreshBleBondBackup() {
#ifndef UNIT_TEST
    ::refreshBleBondBackup();
#else
#endif
}

bool ObdRuntimeModule::queuePendingTransportDisconnect() {
#ifndef UNIT_TEST
    if (!transportDisconnectPending_ || transportDisconnectQueued_) {
        return true;
    }
    if (!ensureObdTransportRuntime(bleClient_, this) || !sObdTransport.controlQueue) {
        Serial.println("[OBD] ERROR: failed to queue transport-owned disconnect");
        return false;
    }

    ObdTransportRequest request{};
    request.op = ObdTransportOp::DISCONNECT;
    request.requestId = pendingDisconnectRequestId_;
    request.nowMs = static_cast<uint32_t>(millis());
    request.deleteBond = pendingDisconnectDeleteBond_;
    request.addrType = pendingDisconnectAddrType_;
    copyString(request.address, sizeof(request.address), pendingDisconnectAddress_);
    if (xQueueOverwrite(sObdTransport.controlQueue, &request) != pdTRUE) {
        Serial.println("[OBD] ERROR: transport disconnect control queue rejected request");
        return false;
    }
    transportDisconnectQueued_ = true;
    return true;
#else
    return true;
#endif
}

bool ObdRuntimeModule::disconnectBle(bool deleteBond) {
    clearTransportRequest();
    readyTransportResult_ = {};
#ifndef UNIT_TEST
    const char* const address = connectAddress_[0] != '\0' ? connectAddress_ : savedAddress_;
    const uint8_t addrType = connectAddress_[0] != '\0' ? connectAddrType_ : savedAddrType_;

    if (transportDisconnectPending_) {
        if (deleteBond && !pendingDisconnectDeleteBond_) {
            copyString(pendingDisconnectAddress_, sizeof(pendingDisconnectAddress_), address);
            pendingDisconnectAddrType_ = addrType;
            if (transportDisconnectQueued_) {
                pendingDisconnectFollowupDeleteBond_ = true;
            } else {
                pendingDisconnectDeleteBond_ = true;
            }
        }
        return queuePendingTransportDisconnect();
    }

    disconnectGrant_=obdClientGrant().holdControl();
    sObdTransport.requestEpoch.cancelQueuedWork();
    transportDisconnectPending_ = true;
    transportDisconnectQueued_ = false;
    pendingDisconnectDeleteBond_ = deleteBond;
    pendingDisconnectFollowupDeleteBond_ = false;
    lastDisconnectSucceeded_ = false;
    pendingDisconnectRequestId_ = ++nextTransportRequestId_;
    copyString(pendingDisconnectAddress_, sizeof(pendingDisconnectAddress_), address);
    pendingDisconnectAddrType_ = addrType;
    return queuePendingTransportDisconnect();
#else
    testDisconnectCalls_++;
    (void)deleteBond;
    testBleConnected_ = false;
    return true;
#endif
}

bool ObdRuntimeModule::disconnectForShutdown(uint32_t timeoutMs) {
    const bool queued = disconnectBle();
#ifndef UNIT_TEST
    if (!queued) {
        return false;
    }
    const uint32_t startedMs = static_cast<uint32_t>(millis());
    while (transportDisconnectPending_ &&
           static_cast<int32_t>(static_cast<uint32_t>(millis()) - startedMs) < static_cast<int32_t>(timeoutMs)) {
        pumpTransportResults();
        delay(1);
    }
    pumpTransportResults();
    return queued && !transportDisconnectPending_ && lastDisconnectSucceeded_;
#else
    (void)queued;
    (void)timeoutMs;
    return true;
#endif
}

void ObdRuntimeModule::stopBleScan() {
#if !defined(UNIT_TEST) || defined(V1_LINKED_TEST_OBD_BLE_CLIENT)
    setScanAttempt(0);
    if (bleClient_) bleClient_->stopScan();
#endif
}

int8_t ObdRuntimeModule::readBleRssi(uint32_t nowMs) {
#ifndef UNIT_TEST
    const int8_t rssi = bleClient_->getRssi(nowMs);
    return rssi;
#else
    (void)nowMs;
    return 0;
#endif
}

void ObdRuntimeModule::clearTransportRequest() {
    transportRequestActive_ = false;
    pendingTransportOp_ = ObdTransportOp::NONE;
    pendingTransportRequestId_ = 0;
    pendingTransportIssuedMs_ = 0;
    pendingTransportTimeoutMs_ = 0;
    pendingTransportTimedOut_ = false;
}

// ASYNC TRANSPORT REQUEST API — queueing and result polling

bool ObdRuntimeModule::beginTransportRequest(ObdTransportOp op, uint32_t nowMs, uint32_t timeoutMs, const char* cmd,
                                             bool withResponse, bool preferCachedAttributes) {
#ifndef UNIT_TEST
    pumpTransportResults();
#endif
    if (transportRequestActive_ || transportDisconnectPending_) {
        return false;
    }
    readyTransportResult_ = {};

#ifndef UNIT_TEST
    if (!ensureObdTransportRuntime(bleClient_, this) || !sObdTransport.requestQueue) {
        return false;
    }

    ObdTransportRequest request{};
    request.op = op;
    if(op==ObdTransportOp::CONNECT) request.token=connectGrant_;
    request.requestId = ++nextTransportRequestId_;
    request.timeoutMs = timeoutMs;
    request.nowMs = nowMs;
    request.dispatchEpoch = sObdTransport.requestEpoch.snapshot();
    request.runtimeStateCode = static_cast<uint8_t>(state_);
    const char* const address = connectAddress_[0] != '\0' ? connectAddress_ : savedAddress_;
    const uint8_t addrType = connectAddress_[0] != '\0' ? connectAddrType_ : savedAddrType_;
    request.addrType = addrType;
    request.preferCachedAttributes = preferCachedAttributes;
    request.withResponse = withResponse;
    copyString(request.address, sizeof(request.address), address);
    copyString(request.cmd, sizeof(request.cmd), cmd);

    if (xQueueSend(sObdTransport.requestQueue, &request, 0) != pdTRUE) {
        return false;
    }

    transportRequestActive_ = true;
    pendingTransportOp_ = op;
    pendingTransportRequestId_ = request.requestId;
    pendingTransportIssuedMs_ = nowMs;
    pendingTransportTimeoutMs_ = timeoutMs;
    pendingTransportTimedOut_ = false;
    return true;
#else
    ObdTransportResult result{};
    result.ready = true;
    result.op = op;
    result.requestId = ++nextTransportRequestId_;
    result.issuedMs = nowMs;
    switch (op) {
    case ObdTransportOp::CONNECT:
        result.success = connectBle(timeoutMs, preferCachedAttributes);
        result.bleError = getBleLastError();
        break;
    case ObdTransportOp::DISCONNECT:
        disconnectBle();
        result.success = true;
        result.bleError = getBleLastError();
        break;
    case ObdTransportOp::DISCOVER:
        result.success = discoverBleServices();
        result.bleError = getBleLastError();
        break;
    case ObdTransportOp::SUBSCRIBE:
        result.success = subscribeBleNotifications();
        result.bleError = getBleLastError();
        break;
    case ObdTransportOp::WRITE:
        result.success = writeBleCommand(cmd, withResponse);
        result.bleError = getBleLastError();
        break;
    case ObdTransportOp::RSSI_READ:
        result.success = true;
        result.rssi = readBleRssi(nowMs);
        result.bleError = getBleLastError();
        break;
    case ObdTransportOp::NONE:
    default:
        result.success = false;
        break;
    }
    if (testDeferNextTransportResult_) {
        testDeferNextTransportResult_ = false;
        transportRequestActive_ = true;
        pendingTransportOp_ = op;
        pendingTransportRequestId_ = result.requestId;
        pendingTransportIssuedMs_ = nowMs;
        pendingTransportTimeoutMs_ = timeoutMs;
        pendingTransportTimedOut_ = false;
        return true;
    }
    readyTransportResult_ = result;
    return true;
#endif
}

#ifdef UNIT_TEST
void ObdRuntimeModule::completePendingTransportForTest(bool success, bool timedOut, int bleError) {
    if (!transportRequestActive_) {
        return;
    }
    ObdTransportResult result{};
    result.ready = true;
    result.op = pendingTransportOp_;
    result.requestId = pendingTransportRequestId_;
    result.issuedMs = pendingTransportIssuedMs_;
    result.success = success;
    result.timedOut = timedOut || pendingTransportTimedOut_;
    result.bleError = bleError;
    clearTransportRequest();
    readyTransportResult_ = result;
}
#endif

void ObdRuntimeModule::pumpTransportResults() {
#ifndef UNIT_TEST
    if (transportDisconnectPending_ && !transportDisconnectQueued_) {
        (void)queuePendingTransportDisconnect();
    }
    if (!sObdTransport.resultQueue) {
        return;
    }

    ObdTransportResult result{};
    while (xQueueReceive(sObdTransport.resultQueue, &result, 0) == pdTRUE) {
        if (result.op == ObdTransportOp::DISCONNECT) {
            if (transportDisconnectPending_ && result.requestId == pendingDisconnectRequestId_) {
                transportDisconnectQueued_ = false;
                if (result.bondDeleteAttempted && !result.bondDeleted) {
                    Serial.println("[OBD] WARN: transport-owned bond delete failed");
                } else if (result.bondDeleteAttempted) {
                    // Refresh only after transport-owned deletion completes;
                    // doing this when the control was merely queued would
                    // persist the bond that is about to be removed.
                    refreshBleBondBackup();
                }

                lastDisconnectSucceeded_ = result.success && !result.timedOut;
                if (!lastDisconnectSucceeded_) {
                    // Keep the runtime fence closed. The next main-loop pump
                    // requeues at a bounded cadence after the dispatcher has
                    // reported its capped command/confirmation failure.
                    continue;
                }

                if (pendingDisconnectFollowupDeleteBond_) {
                    pendingDisconnectFollowupDeleteBond_ = false;
                    pendingDisconnectDeleteBond_ = true;
                    pendingDisconnectRequestId_ = ++nextTransportRequestId_;
                    lastDisconnectSucceeded_ = false;
                    (void)queuePendingTransportDisconnect();
                    continue;
                }

                obdClientGrant().controlConfirmed(disconnectGrant_);
                disconnectGrant_={};
                transportDisconnectPending_ = false;
                pendingDisconnectDeleteBond_ = false;
                pendingDisconnectRequestId_ = 0;
                pendingDisconnectAddress_[0] = '\0';
                pendingDisconnectAddrType_ = 0;
            }
            continue;
        }
        if (!transportRequestActive_ || result.requestId != pendingTransportRequestId_) {
            continue;
        }
        result.timedOut = pendingTransportTimedOut_;
        readyTransportResult_ = result;
        clearTransportRequest();
    }
#endif
}

bool ObdRuntimeModule::pendingTransportTimedOut(uint32_t nowMs) const {
    return transportRequestActive_ && pendingTransportTimeoutMs_ > 0 &&
           static_cast<int32_t>(nowMs - pendingTransportIssuedMs_) >= static_cast<int32_t>(pendingTransportTimeoutMs_);
}

bool ObdRuntimeModule::takeTransportResult(ObdTransportOp op, ObdTransportResult& result) {
    if (!readyTransportResult_.ready || readyTransportResult_.op != op) {
        return false;
    }
    result = readyTransportResult_;
    readyTransportResult_ = {};
    return true;
}

// BLE CALLBACKS FROM CLIENT — device discovery, disconnect, notify

void ObdRuntimeModule::onDeviceFound(const char* name, const char* address, int rssi, uint8_t addrType,uint32_t attempt,uint32_t epoch) {
    if (!address || address[0] == '\0') {
        return;
    }
    if (name && strcmp(name, obd::DEVICE_NAME_CX) != 0) {
        return;
    }

    BleEvent event{};
    event.type = BleEventType::DEVICE_FOUND;
    event.attempt=attempt; event.epoch=epoch;
    event.rssi = static_cast<int8_t>(rssi);
    event.addrType = addrType;
    copyString(event.address, sizeof(event.address), address);
    if (!enqueueBleEvent(event)) obdClientGrant().abandon({RadioOwner::Obd,epoch,attempt});
}

void ObdRuntimeModule::onBleDisconnect(int reason) {
    BleEvent event{};
    event.type = BleEventType::DISCONNECT;
    event.disconnectReason = reason;
    enqueueBleEvent(event);
}

void ObdRuntimeModule::onBleData(const uint8_t* data, size_t len) {
    if (!data || len == 0)
        return;

    BleEvent event{};
    event.type = BleEventType::DATA;
    event.receivedMs = static_cast<uint32_t>(millis());
    // Only one command is in flight. Bytes after its first prompt cannot
    // belong to that reply, including when several notifications await a tick.
    const auto* prompt = static_cast<const uint8_t*>(memchr(data, '>', len));
    const size_t responseBytes = prompt ? static_cast<size_t>(prompt - data) + 1U : len;
    event.dataLen = std::min(responseBytes, BLE_BUF_LEN - 1);
    if (event.dataLen > 0) {
        memcpy(event.data, data, event.dataLen);
    }
    event.overflowed = event.dataLen < responseBytes;
    event.dataReady = prompt != nullptr;
    enqueueBleEvent(event);
}

const char* ObdRuntimeModule::bleReasonName(int reason) {
    switch (reason) {
    case 0:
        return "none";
    case 13:
        return "unacceptable_conn_interval";
    case 520:
        return "supervision_timeout";
    case 534:
        return "local_host_terminated";
#ifndef UNIT_TEST
    case BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING):
        return "pinkey_missing";
    case BLE_HS_HCI_ERR(BLE_ERR_AUTH_FAIL):
        return "auth_fail";
    case BLE_HS_HCI_ERR(BLE_ERR_NO_PAIRING):
        return "no_pairing";
#endif
    default:
        return "unknown";
    }
}
