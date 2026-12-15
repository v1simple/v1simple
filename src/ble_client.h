#pragma once
#include "scan_commands.h"
#ifndef BLE_CLIENT_H
#define BLE_CLIENT_H

#include "ble_host_advertising.h"
#include <Arduino.h>
#include <NimBLEDevice.h>
#include <array>
#include <vector>
#include <atomic>
#include <memory>

#include "ble_alert_request_gate.h"
#include "config.h"
#include "ble_volume_write_receipt.h"
#include "v1_request_flow_control.h"
#include "ble_log_rate_limit.h"
#include "ble_quiesce_policy.h"
#include "modules/ble/ble_proxy_queue_lifetime.h"
#include "modules/obd/obd_ble_arbitration.h"

class V1BLEClient;
class SettingsManager;
class StorageManager;

// charUUID is the source characteristic's low 16 bits; sessionGeneration is
// captured at notification entry and remains immutable through delivery.
typedef void (*DataCallback)(const uint8_t* data, size_t length, uint16_t charUUID, uint32_t sessionGeneration,
                             uint32_t callbackMillis, uint32_t ingressSequence);

typedef void (*ConnectionCallback)();
typedef void (*SessionBoundaryCallback)(uint32_t sessionGeneration);

enum class BLEState {
    DISCONNECTED,
    SCANNING,
    SCAN_STOPPING,
    CONNECTING,
    CONNECTING_WAIT,
    DISCOVERING,
    SUBSCRIBING,
    SUBSCRIBE_YIELD,
    CONNECTED,
    QUIESCING
};

// Atomic linearization gate shared by main-loop connection publication and
// NimBLE callback teardown. A successful claim is ordered before a later close;
// a close that wins first makes publication fail for that session generation.
class BleSessionPublicationGate {
  public:
    void open(uint32_t generation) { token_.store(generation, std::memory_order_release); }

    void close() { token_.exchange(0, std::memory_order_acq_rel); }

    bool accepts(uint32_t generation) const {
        return generation != 0 && token_.load(std::memory_order_acquire) == generation;
    }

    bool claim(uint32_t generation) {
        if (generation == 0) {
            return false;
        }
        uint32_t expected = generation;
        return token_.compare_exchange_strong(expected, generation, std::memory_order_acq_rel,
                                              std::memory_order_acquire);
    }

  private:
    std::atomic<uint32_t> token_{0};
};

enum class SendResult {
    SENT,    // Transport completed, including the ACK where required
    NOT_YET, // Not admitted; caller may retry with a fresh observation boundary
    IN_FLIGHT, // Admitted; retain intent/baselines and poll until acknowledged
    FAILED   // Hard failure: drop and count
};

enum class V1CommandOwner : uint8_t {
    Legacy, ConnectedFollowup, AutoPush, SettingsRecapture, FactoryReset, PhoneProxy,
    AlertStreamRecovery, TapGesture, InTheBox, SpeedVolume, VolumeFade, QuietRestore, DisplayPolicy, WifiCommand, Count
};

class V1BLEClient {
  public:
    // Packet-building wrappers retain their API; this main-loop scope identifies
    // the intent allowed to harvest an asynchronous command's completion.
    class CommandScope {
      public:
        CommandScope(V1BLEClient& client, V1CommandOwner owner)
            : client_(client), previous_(client.commandOwner_) { client_.commandOwner_ = owner; }
        ~CommandScope() { client_.commandOwner_ = previous_; }
        CommandScope(const CommandScope&) = delete;
        CommandScope& operator=(const CommandScope&) = delete;
      private:
        V1BLEClient& client_;
        V1CommandOwner previous_;
    };
    bool commandInFlight(V1CommandOwner owner) const {
        return commandActive_ && commandTaskContext_.commandOwner == owner;
    }
    uint32_t commandIngressBoundary(V1CommandOwner owner) const {
        if (commandInFlight(owner)) return commandWorkerStarted_.load(std::memory_order_acquire)
            ? commandWorkerIngress_.load(std::memory_order_relaxed) : 0;
        return commandCompletedIngress_[static_cast<size_t>(owner)];
    }
    void cancelCommand(V1CommandOwner owner);

    V1BLEClient();
    ~V1BLEClient();

    bool initBLE(StorageManager& storage, bool enableProxy = false, const char* proxyName = "V1C-LE-S3");

    bool begin(StorageManager& storage, bool enableProxy = false, const char* proxyName = "V1C-LE-S3");

    bool isConnected();

    // Returns zero when the corresponding link is disconnected.
    int getConnectionRssi();
    int getProxyClientRssi();

    bool isProxyClientConnected();
    // Main-loop observation. A peer awaiting teardown may still occupy the radio.
    bool hasActiveProxyPhoneSession() const {
        return proxyEnabled_ && proxyQueueLifetime_.accepts(proxyPhoneAdmissionEpoch_.load(std::memory_order_acquire));
    }
    uint32_t proxyConnectionEpoch() const { return proxyPhoneGenerationCounter_.load(std::memory_order_acquire); }
    // Set before BLE starts. Companion writes use their own command path.
    void setLocalDetectorReadOnly(bool active) { localDetectorReadOnly_ = active; }
    bool hasProxyClientConnectedThisBoot() const { return proxyClientConnectedOnceThisBoot_; }
    bool isProxyEnabled() const { return proxyEnabled_; }
    bool setProxyRuntimeEnabled(bool enabled, const char* proxyName = nullptr);

    bool isProxyAdvertising() const;
    bool isProxyRadioQuiet() const { return !hostAdvertising_.pending() && !isProxyAdvertising(); }
    void stopProxyAdvertising();
    void disconnectProxyPhones();
    bool isProxyFullyStopped() const;
    void setConnectionCycleProxyPolicy(bool advertisingAllowed, bool keepConnectionAllowed);
    void setObdBleArbitrationRequest(ObdBleArbitrationRequest request);

    void setProxyClientConnected(bool connected_);

    void onDataReceived(DataCallback callback);

    void onV1ConnectImmediate(ConnectionCallback callback);

    // Register authoritative main-loop session boundaries. Open fires after a
    // connect callback is accepted and before characteristic subscription;
    // close fires when quiescence invalidates the outgoing generation.
    void onV1SessionOpened(SessionBoundaryCallback callback);
    void onV1SessionClosed(SessionBoundaryCallback callback);

    void onV1Connected(ConnectionCallback callback);

    bool isConnectBurstSettling() const;
    uint32_t lastV1ConnectionEventMs() const { return lastV1ConnectionEventMs_.load(std::memory_order_relaxed); }
    uint32_t sessionGeneration() const { return sessionGeneration_.load(std::memory_order_acquire); }
    bool consumeVerifyPushMatchEdge() {
        if (!verifyPushMatchEdgePending_.exchange(false, std::memory_order_acq_rel)) return false;
        return verifiedSettingsApplyGeneration_.load(std::memory_order_acquire) == sessionGeneration();
    }
    // Connection-cycle release is an operation-level signal: publish it only
    // after the complete settings Apply transaction has been verified.
    void publishVerifiedSettingsApplyEdge(uint32_t verifiedSessionGeneration);
    // Retire a pending operation-level release before another Apply owns it.
    void clearVerifiedSettingsApplyEdge();

    // Stamp at callback entry; sample immediately before a settings send.
    // Replies entering during send remain fresh; earlier queued frames do not.
    uint32_t noteV1NotificationIngress() {
        uint32_t current = v1NotificationIngressSequence_.load(std::memory_order_acquire);
        while (true) {
            uint32_t next = current + 1u;
            if (next == 0) next = 1; // zero is the unavailable-provenance sentinel
            if (v1NotificationIngressSequence_.compare_exchange_weak(
                    current, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return next;
            }
        }
    }
    uint32_t latestV1NotificationIngressSequence() const {
        return v1NotificationIngressSequence_.load(std::memory_order_acquire);
    }

    // Queue loss withdraws automatic-mute authority immediately, including
    // before the main loop reaches the missing notification. The short lock
    // binds callback loss, session replacement and command admission together.
    void resetV1AlertInput(uint32_t generation) {
        portENTER_CRITICAL(&alertInputMux_);
        alertInputSession_ = generation;
        alertInputLossIngress_ = 0;
        alertInputContinuous_ = generation != 0;
        ++alertInputRevision_;
        portEXIT_CRITICAL(&alertInputMux_);
    }
    void noteV1NotificationLoss(uint32_t generation, uint32_t ingress) {
        portENTER_CRITICAL(&alertInputMux_);
        if (generation != 0 && generation == alertInputSession_ && ingress != 0) {
            if (alertInputContinuous_ || alertInputLossIngress_ == 0 ||
                static_cast<int32_t>(ingress - alertInputLossIngress_) > 0)
                alertInputLossIngress_ = ingress;
            alertInputContinuous_ = false;
            ++alertInputRevision_;
        }
        portEXIT_CRITICAL(&alertInputMux_);
    }
    void qualifyV1AlertInput(uint32_t generation, uint32_t ingress) {
        portENTER_CRITICAL(&alertInputMux_);
        if (generation != 0 && generation == alertInputSession_ && !alertInputContinuous_ &&
            ingress != 0 && static_cast<int32_t>(ingress - alertInputLossIngress_) > 0)
            alertInputContinuous_ = true;
        portEXIT_CRITICAL(&alertInputMux_);
    }
    bool hasContinuousV1AlertInput(uint32_t* revision = nullptr) const {
        portENTER_CRITICAL(&alertInputMux_);
        const bool continuous = alertInputContinuous_;
        if (revision) *revision = alertInputRevision_;
        portEXIT_CRITICAL(&alertInputMux_);
        return continuous;
    }
    bool permitsInTheBoxMute(uint32_t revision) const {
        portENTER_CRITICAL(&alertInputMux_);
        const bool permitted = alertInputContinuous_ && revision == alertInputRevision_;
        portEXIT_CRITICAL(&alertInputMux_);
        return permitted;
    }

    bool sendCommand(const uint8_t* data, size_t length);

    SendResult sendCommandWithResult(const uint8_t* data, size_t length);

    // Canonical InfDisplayData owns the ESP time-slice permission. Valentine
    // requires every V1-bound writer to pause while this bit is asserted.
    void onV1DisplayFlowControl(bool timeSliceHoldoff) {
        v1RequestFlowControl_.onDisplay(timeSliceHoldoff);
    }
    void onV1Busy(const uint8_t* packetIds, size_t count) {
        v1RequestFlowControl_.onBusy(packetIds, count);
    }
    void onV1RequestNotProcessed(uint8_t packetId, uint32_t ingressSequence = 0) {
        v1RequestFlowControl_.onRequestNotProcessed(packetId);
        if (packetId == PACKET_ID_REQ_START_ALERT) {
            alertDataRequestGate_.invalidate(sessionGeneration(), ingressSequence);
        }
        const bool alertRequest = packetId == PACKET_ID_REQ_START_ALERT || packetId == PACKET_ID_REQ_STOP_ALERT;
        const bool directWrite = alertRequest && synchronousAlertRequestId_ == packetId &&
            BleAlertDataRequestGate::follows(ingressSequence, synchronousAlertIngress_);
        const bool workerWrite = commandActive_ &&
            (alertRequest ? commandTaskContext_.alertRequestId == packetId
                          : commandTaskContext_.length > 3 && commandTaskContext_.data[3] == packetId) &&
            commandWorkerStarted_.load(std::memory_order_acquire) &&
            BleAlertDataRequestGate::follows(ingressSequence, commandWorkerIngress_.load(std::memory_order_relaxed));
        if ((directWrite || workerWrite) && commandRejectionIngress_ == 0) {
            commandRejectionIngress_ = ingressSequence;
        } else if (packetId == PACKET_ID_REQ_STOP_ALERT) {
            alertDataRequestGate_.rejectStop(sessionGeneration(), ingressSequence);
        } else {
            volumeWriteReceipt_.reject(packetId, sessionGeneration(), ingressSequence);
        }
    }
    uint32_t volumeWriteRevision() const { return volumeWriteReceipt_.revision(); }
    bool volumeWriteRejected(uint32_t revision) const {
        return volumeWriteReceipt_.rejected(revision, sessionGeneration());
    }

    bool requestAlertData();
    bool alertDetailInterrupted() const { return alertDataRequestGate_.detailInterrupted(sessionGeneration()); }
    void onCompleteAlertTable(uint32_t ingress) { alertDataRequestGate_.noteCompleteTable(sessionGeneration(), ingress); }
    bool phoneOwnsStoppedAlertStream() const {
        return proxyClientConnected_.load(std::memory_order_acquire) &&
               alertDataRequestGate_.stoppedByPhone(
                   sessionGeneration(), proxyPhoneSessionGeneration_.load(std::memory_order_acquire));
    }
    bool receivedAfterPhoneAlertStop(uint32_t ingressSequence) const {
        return proxyClientConnected_.load(std::memory_order_acquire) &&
               alertDataRequestGate_.receivedAfterPhoneStop(
                   sessionGeneration(), proxyPhoneSessionGeneration_.load(std::memory_order_acquire),
                   ingressSequence);
    }
    bool needsAlertDataStartRecovery() const {
        return !phoneOwnsStoppedAlertStream() && bleState_ == BLEState::CONNECTED &&
               connectedFollowupStep_ == ConnectedFollowupStep::NONE &&
               !alertDataRequestGate_.hasSuccessfulSend(sessionGeneration());
    }

    // Session-scoped V1 firmware version, populated from RESP_VERSION.
    void onV1FirmwareVersionReceived(uint32_t version);
    uint32_t v1FirmwareVersion() const { return v1FirmwareVersion_.load(std::memory_order_acquire); }
    bool hasV1FirmwareVersion() const { return v1FirmwareVersion() != 0; }

    // Request the V1's authoritative volume settings
    // (RESPALLVOLUME 0x3D will be received with [main, muted, savedMain, savedMuted]).
    bool requestAllVolume();
    SendResult requestAllVolumeResult();

    // Request the current [main, muted] pair (0x37 -> 0x38). This focused
    // response is used to verify temporary-volume Apply transactions.
    bool requestCurrentVolume();

    // Turn V1 display on/off (dark mode)
    bool setDisplayOn(bool on);
    // On 4.1032+ an off request may independently keep the Bluetooth
    // indicator active. `on=true` never carries Aux0.
    bool setDisplayOn(bool on, bool keepBluetoothIndicatorOn);
    SendResult setDisplayOnResult(bool on, bool keepBluetoothIndicatorOn = false);

    bool setMute(bool muted);
    SendResult setMuteResult(bool muted);

    bool setMode(uint8_t mode);
    SendResult setModeResult(uint8_t mode);

    // Volume range is 0..9; 0xFF preserves the current value.
    bool setVolume(uint8_t mainVolume, uint8_t mutedVolume);
    SendResult setVolumeResult(uint8_t mainVolume, uint8_t mutedVolume);
    SendResult setVolumeResult(uint8_t mainVolume, uint8_t mutedVolume, uint8_t aux0);

    bool requestMaxSweepIndex();
    bool requestSweepSections();
    bool requestAllSweepDefinitions();
    SendResult requestMaxSweepIndexResult();
    SendResult requestSweepSectionsResult();
    SendResult requestAllSweepDefinitionsResult();
    SendResult writeSweepDefinition(uint8_t index, uint16_t lowerMHz, uint16_t upperMHz, bool commit);

    // reqFactoryDefault has no ACK. Keep it exclusive to the destructive
    // reset workflow with recapture; ordinary Apply/defaults cannot call it.
    SendResult factoryResetDetector();

    bool requestUserBytes();
    SendResult requestUserBytesResult();

    bool writeUserBytes(const uint8_t* bytes);

    // Write all six caller-prepared wire bytes without replacing unsupported
    // positions with defaults. The settings executor prepares this array by
    // overlaying supported masks onto a same-session live response.
    bool writeUserBytesExact(const uint8_t* bytes);
    SendResult writeUserBytesExactResult(const uint8_t* bytes);

    void onUserBytesReceived(const uint8_t* bytes, uint32_t ingressSequence = 0);
    void onAllVolumeReceived(uint32_t ingressSequence) {
        if (sessionAllVolumeCaptureArmed_ && ingressSequence != 0 &&
            commandResponseEligible(0x3C, ingressSequence, sessionAllVolumeIngressBoundary_)) {
            hasSessionAllVolume_ = true;
        }
    }
    void beginSessionUserBytesCapture(uint32_t ingressBoundary) {
        unsentCaptureRequests_ &= static_cast<uint8_t>(~commandCaptureBit(0x11));
        sessionUserBytesIngressBoundary_ = ingressBoundary;
        sessionUserBytesCaptureArmed_ = true;
        hasSessionUserBytes_ = false;
        sessionUserBytesIngressSequence_ = 0;
    }
    void beginSessionAllVolumeCapture(uint32_t ingressBoundary) {
        unsentCaptureRequests_ &= static_cast<uint8_t>(~commandCaptureBit(0x3C));
        sessionAllVolumeIngressBoundary_ = ingressBoundary;
        sessionAllVolumeCaptureArmed_ = true;
        hasSessionAllVolume_ = false;
    }
    void beginSessionSweepSectionsCapture(uint32_t ingressBoundary) {
        unsentCaptureRequests_ &= static_cast<uint8_t>(~commandCaptureBit(0x22));
        sessionSweepSectionsIngressBoundary_ = ingressBoundary;
        sessionSweepSectionsResetPending_ = true;
        expectsSessionSweeps_ = true;
        hasSessionSweepSections_ = false;
    }
    void beginSessionSweepMaxCapture(uint32_t ingressBoundary) {
        unsentCaptureRequests_ &= static_cast<uint8_t>(~commandCaptureBit(0x19));
        sessionSweepMaxIngressBoundary_ = ingressBoundary;
        sessionSweepMaxResetPending_ = true;
        hasSessionSweepMax_ = false;
    }
    void beginSessionSweepDefinitionsCapture(uint32_t ingressBoundary) {
        unsentCaptureRequests_ &= static_cast<uint8_t>(~commandCaptureBit(0x16));
        sessionSweepDefinitionsIngressBoundary_ = ingressBoundary;
        sessionSweepDefinitionsResetPending_ = true;
        hasSessionSweepDefinitions_ = false;
    }
    uint32_t sessionSweepIngressBoundary(uint8_t packetId) const {
        if (packetId == 0x23) return commandResponseBoundary(0x22, sessionSweepSectionsIngressBoundary_);
        if (packetId == 0x20) return commandResponseBoundary(0x19, sessionSweepMaxIngressBoundary_);
        if (packetId == 0x17) return commandResponseBoundary(0x16, sessionSweepDefinitionsIngressBoundary_);
        return 0;
    }
    bool sessionSweepResponseEligible(uint8_t packetId, uint32_t ingressSequence) const {
        if (!expectsSessionSweeps_ || ingressSequence == 0) return false;
        const uint8_t requestId = packetId == 0x23 ? 0x22 : packetId == 0x20 ? 0x19 : packetId == 0x17 ? 0x16 : 0;
        if (!requestId || !commandCaptureEligible(requestId)) return false;
        const uint32_t boundary = sessionSweepIngressBoundary(packetId);
        return boundary != 0 && static_cast<int32_t>(ingressSequence - boundary) > 0;
    }
    bool consumeSessionSweepParserReset(uint8_t packetId) {
        bool pending = false;
        if (packetId == 0x23) {
            pending = sessionSweepSectionsResetPending_;
            sessionSweepSectionsResetPending_ = false;
        } else if (packetId == 0x20) {
            pending = sessionSweepMaxResetPending_;
            sessionSweepMaxResetPending_ = false;
        } else if (packetId == 0x17) {
            pending = sessionSweepDefinitionsResetPending_;
            sessionSweepDefinitionsResetPending_ = false;
        }
        return pending;
    }
    void onSweepSectionsReceived(bool complete) { hasSessionSweepSections_ = complete; }
    void onSweepMaxReceived(bool complete = true) { hasSessionSweepMax_ = complete; }
    void onSweepDefinitionsReceived(bool complete) { hasSessionSweepDefinitions_ = complete; }
    bool hasSessionSweepMaxCapture() const { return hasSessionSweepMax_; }
    bool hasSessionSweepSectionsCapture() const { return hasSessionSweepSections_; }
    bool hasSessionSweepDefinitionsCapture() const { return hasSessionSweepDefinitions_; }
    uint32_t sessionSweepDefinitionsIngressBoundary() const { return sessionSweepIngressBoundary(0x17); }

    // Session-qualified readback used to persist a pre-Auto-Push detector
    // snapshot. This state is reset at each authoritative session boundary.
    void resetSessionSettingsCapture();
    bool hasSessionUserBytes() const { return hasSessionUserBytes_; }
    bool hasSessionAllVolume() const { return hasSessionAllVolume_; }
    bool copySessionUserBytes(uint8_t out[6]) const;
    uint32_t sessionUserBytesRevision() const { return sessionUserBytesRevision_; }
    uint32_t sessionUserBytesIngressSequence() const { return sessionUserBytesIngressSequence_; }
    bool settingsCaptureTimedOut() const { return settingsCaptureTimedOut_; }
    // Start a fresh, bounded full settings recapture on the current session.
    // The existing stable callback fires again when the attempt is complete.
    bool beginSettingsRecapture();

    void disconnect();

    void cleanupConnection();

    void hardResetBLEClient();

    void process(SettingsManager& settings);

    // Retry deferred bond backup work outside the ingest phase.
    void serviceDeferredBondBackup(uint32_t nowMs);

    void startScanning();
    bool bootScanAwaitingHost() const { return bootScanWaiting_; }
    bool bootScanFailed() const { return delayedBootFailure_; }
    void cancelOwnedScan(){requestV1ScanStop();}

    bool isScanning();

    BLEState getBLEState() const { return bleState_; }
    bool isConnectInProgress() const {
        // A V1 match owns the idle scanner while its target drains and settles.
        return connectInProgress_ || bleState_ == BLEState::SCAN_STOPPING ||
               (bleState_ == BLEState::SCANNING && pendingScanTargetUpdate_.load(std::memory_order_acquire));
    }
    NimBLEAddress getConnectedAddress() const;

    // Forward data to proxy clients (queues data for async send)
    // sourceCharUUID: last 16-bit of source characteristic UUID (0xB2CE, 0xB4E0, etc)
    void forwardToProxy(const uint8_t* data, size_t length, uint16_t sourceCharUUID);

    // Process pending proxy notifications (call from main loop after display update)
    // Returns number of packets sent
    int processProxyQueue();

    // Boot readiness gate - blocks BLE scan/connect state machine until setup is ready
    void setBootReady(bool ready);

  private:
    BleVolumeWriteReceipt volumeWriteReceipt_;
    V1CommandOwner commandOwner_ = V1CommandOwner::Legacy;
    struct CommandFlowKey {
        uint8_t destination = 0;
        uint8_t requestId = 0;
        bool hasRequestId = false;
        bool completesRequest = true;
    };
    enum class LocalAccess : uint8_t { Shared, Exclusive };
    bool localControlLostToPhone(LocalAccess access, uint32_t admittedPhoneEpoch) const;
    SendResult sendLocalCommand(const uint8_t* data, size_t length, LocalAccess access);
    struct CommandTaskContext {
        V1BLEClient* owner = nullptr;
        NimBLERemoteCharacteristic* characteristic = nullptr;
        uint32_t admittedMs = 0;
        uint32_t generation = 0;
        uint32_t phoneGeneration = 0;
        LocalAccess localAccess = LocalAccess::Shared;
        uint32_t admittedPhoneEpoch = 0;
        V1CommandOwner commandOwner = V1CommandOwner::Legacy;
        uint32_t alertInputRevision = 0;
        bool requiresContinuousAlertInput = false;
        uint8_t alertRequestId = 0;
        CommandFlowKey flowKey;
        uint8_t data[64] = {};
        size_t length = 0;
        bool response = true;
    } commandTaskContext_;
    bool commandActive_ = false; // Main-loop-owned, including completed-but-unharvested work.
    uint8_t unsentCaptureRequests_ = 0; // Main-loop-owned; no reply authority for deferred, unsent captures.
    uint32_t commandWorkerWriteMs_ = 0; // Read after the worker releases discoveryTaskRunning_.
    uint32_t commandLastSentMs_ = 0;
    bool hasCommandSendTime_ = false;
    uint32_t commandRejectionIngress_ = 0;
    uint32_t synchronousAlertIngress_ = 0;
    uint8_t synchronousAlertRequestId_ = 0;
    std::atomic<bool> commandWorkerStarted_{false};
    std::atomic<uint32_t> commandWorkerIngress_{0};
    std::atomic<bool> commandWorkerResult_{false};
    std::atomic<bool> commandWorkerDeferred_{false};
    std::array<uint32_t, static_cast<size_t>(V1CommandOwner::Count)> commandCompletedIngress_{};
    static constexpr uint32_t COMMAND_WRITE_TIMEOUT_MS = 1000;
    static void commandTaskFunc(void* param);
    bool serviceCommandWrite();
    SendResult sendCharacteristicCommand(NimBLERemoteCharacteristic* characteristic, const uint8_t* data,
                                         size_t length, bool response, uint32_t phoneGeneration = 0,
                                         uint8_t indexedAlertRequestId = 0,
                                         const CommandFlowKey* indexedFlowKey = nullptr,
                                         LocalAccess localAccess = LocalAccess::Shared);
    void publishCommandSuccess(const uint8_t* data, size_t length, uint32_t session, uint32_t ingress,
                               uint32_t rejectedIngress = 0);
    void promoteCommandCaptureBoundary(uint8_t requestId, uint32_t boundary);
    static uint8_t commandCaptureBit(uint8_t requestId) {
        switch (requestId) {
        case 0x11: return 1u << 0;
        case 0x3C: return 1u << 1;
        case 0x22: return 1u << 2;
        case 0x19: return 1u << 3;
        case 0x16: return 1u << 4;
        default: return 0;
        }
    }
    bool commandCapturesRequest(uint8_t requestId) const {
        const auto& key = commandTaskContext_.flowKey;
        return commandActive_ && key.hasRequestId && key.completesRequest &&
               (key.destination & 0x0F) == 0x0A && key.requestId == requestId;
    }
    bool commandCaptureEligible(uint8_t requestId) const {
        if (commandCapturesRequest(requestId)) return commandWorkerStarted_.load(std::memory_order_acquire);
        return (unsentCaptureRequests_ & commandCaptureBit(requestId)) == 0;
    }
    uint32_t commandResponseBoundary(uint8_t requestId, uint32_t fallback) const {
        if (commandCapturesRequest(requestId)) {
            return commandWorkerStarted_.load(std::memory_order_acquire)
                ? commandWorkerIngress_.load(std::memory_order_relaxed) : 0;
        }
        return fallback;
    }
    bool commandResponseEligible(uint8_t requestId, uint32_t ingress, uint32_t fallback) const {
        if (!commandCaptureEligible(requestId)) return false;
        return static_cast<int32_t>(ingress - commandResponseBoundary(requestId, fallback)) > 0;
    }
    void schedulePostDeleteBondBackup(uint32_t nowMs);

    bool isV1WriteHeldOff(const uint8_t* data, size_t length) const {
        if (!data || length < 2) {
            return false;
        }
        return isV1RequestHeldOff(data[1], length > 3 ? data[3] : 0, length > 3);
    }
    bool isV1RequestHeldOff(uint8_t destination, uint8_t requestId, bool hasRequestId = true) const {
        // ESP destination DAh is Valentine One. Time-slice holdoff does not
        // suppress traffic addressed to the V1connection itself.
        constexpr uint8_t kV1DeviceId = 0x0A;
        const bool v1Bound = (destination & 0x0F) == kV1DeviceId;
        if (!v1Bound) return false;
        return hasRequestId ? v1RequestFlowControl_.holds(requestId)
                            : v1RequestFlowControl_.timeSliceHeldOff();
    }
    class ClientCallbacks : public NimBLEClientCallbacks {
      public:
        void onConnect(NimBLEClient* pClient_) override;
        void onConnectFail(NimBLEClient* pClient_, int reason) override;
        void onDisconnect(NimBLEClient* pClient_, int reason) override;
        void onPhyUpdate(NimBLEClient* pClient_, uint8_t txPhy, uint8_t rxPhy) override;
    };

    class ScanCallbacks : public NimBLEScanCallbacks {
      public:
        ScanCallbacks(V1BLEClient* client) : bleClient(client) {}
        bool bindOnHost(ScanToken token);
        void publishOnHost(ScanToken token,const CopiedTarget* target);
        ScanToken scanToken_{};
        void onResult(const NimBLEAdvertisedDevice* advertisedDevice) override;
        void onScanEnd(const NimBLEScanResults& scanResults, int reason) override;

      private:
        V1BLEClient* bleClient;
    };

    class ProxyServerCallbacks : public NimBLEServerCallbacks {
      public:
        ProxyServerCallbacks(V1BLEClient* client) : bleClient(client) {}
        void onConnect(NimBLEServer* pServer_, NimBLEConnInfo& connInfo) override;
        void onDisconnect(NimBLEServer* pServer_, NimBLEConnInfo& connInfo, int reason) override;

      private:
        V1BLEClient* bleClient;
    };

    class ProxyWriteCallbacks : public NimBLECharacteristicCallbacks {
      public:
        ProxyWriteCallbacks(V1BLEClient* client) : bleClient(client) {}
        void onWrite(NimBLECharacteristic* pCharacteristic, NimBLEConnInfo& connInfo) override;

      private:
        V1BLEClient* bleClient;
    };

    enum class ProxyCallbackEventType : uint8_t {
        APP_CONNECTED = 0,
        APP_DISCONNECTED = 1,
        V1_DISCONNECTED = 2,
    };

    struct ProxyCallbackEvent {
        ProxyCallbackEventType type = ProxyCallbackEventType::APP_CONNECTED;
        uint16_t connHandle = 0;
        uint32_t phoneSessionGeneration = 0;
        int reason = 0;
    };

    // pClient_ and all remote attribute pointers are owned by the main loop.
    // BLE callbacks publish atomic events only; they never clear these handles.
    // Discovery and subscription workers borrow these handles. Reconnect and
    // cache retirement are forbidden until their shared running gate closes.
    NimBLEClient* pClient_;
    NimBLERemoteService* pRemoteService_;
    NimBLERemoteCharacteristic* pDisplayDataChar_;
    NimBLERemoteCharacteristic* pCommandChar_;
    NimBLERemoteCharacteristic* pCommandCharLong_; // B8D2 - for long commands like voltage request
    // Cached notify characteristic -> short UUID mapping for callback hot path.
    // Written during subscribe steps; read from notify callback without locking.
    std::atomic<NimBLERemoteCharacteristic*> notifyShortChar_{nullptr};
    std::atomic<uint16_t> notifyShortCharId_{0};
    std::atomic<NimBLERemoteCharacteristic*> notifyLongChar_{nullptr};
    std::atomic<uint16_t> notifyLongCharId_{0};

    NimBLEServer* pServer_;
    NimBLEService* pProxyService_;
    NimBLECharacteristic* pProxyNotifyChar_;     // B2CE proxy - short display data
    NimBLECharacteristic* pProxyNotifyLongChar_; // B4E0 proxy - long alert/response data
    NimBLECharacteristic* pProxyWriteChar_;
    bool proxyEnabled_;
    bool proxyServerInitialized_;
    bool proxyServerInitAttempted_;
    std::atomic<bool> proxyClientConnected_{false}; // Atomic for thread safety (set from BLE callbacks)
    String proxyName_;
    bool proxyNameFromDetector_ = false;
    bool proxyNameUpdatePending_ = false;

    SemaphoreHandle_t bleMutex_ = nullptr;
    // Main-loop transport/release ownership only; proxy callbacks never
    // wait for transport while admitting data to the short ring critical section.
    SemaphoreHandle_t bleNotifyMutex_ = nullptr;

    static constexpr size_t PROXY_QUEUE_SIZE = 8;   // Small queue, drop-oldest on overflow
    static constexpr size_t PROXY_PACKET_MAX = 512; // Max packet size for proxy (handles full V1 packets)
    // Local recovery budget from enqueue, not an external client's request deadline.
    static constexpr uint32_t PROXY_NOTIFY_RETRY_MAX_AGE_MS = 100;
    template <size_t Capacity>
    struct QueuePacket {
        uint8_t data[Capacity];
        size_t length;
        uint16_t charUUID;
        uint32_t tsMs;
        uint32_t sessionGeneration; // Both queue directions belong to one V1 connection.
        uint32_t phoneSessionGeneration; // And to one phone connection.
        bool notifyRetryPending;
    };
    using ProxyPacket = QueuePacket<PROXY_PACKET_MAX>;
    using PhoneCommand = QueuePacket<BleProxyQueueLifetime::kMaxPhoneCommandSize>;
    ProxyPacket* proxyQueue_ = nullptr;
    portMUX_TYPE proxyQueueMux_ = portMUX_INITIALIZER_UNLOCKED;
    // Distinguishes a copied head from a slot evicted/reused during notify().
    uint64_t proxyQueueTailRevision_ = 0; // Protected by proxyQueueMux_.

    static constexpr size_t PHONE_CMD_QUEUE_SIZE = 16; // Small burst-tolerant queue for phone commands
    static constexpr size_t MAX_PHONE_CMDS_PER_LOOP = 4;
    PhoneCommand* phone2v1Queue_ = nullptr;
    // Owns bounded ring copies/inspection and detach, never BLE transport.
    portMUX_TYPE phoneQueueMux_ = portMUX_INITIALIZER_UNLOCKED;
    bool proxyQueuesInPsram_ = false;
    BleProxyQueueLifetime proxyQueueLifetime_{};
    // The BLE callback retires phone authority before deferring UI/advertising
    // work. Counter and handle are protected by proxyCallbackEventMux_.
    std::atomic<uint32_t> proxyPhoneSessionGeneration_{0};
    // Queue lifetime at phone connect. Reopening the proxy cannot revive a retired link.
    std::atomic<uint32_t> proxyPhoneAdmissionEpoch_{0};
    std::atomic<uint32_t> proxyPhoneGenerationCounter_{0};
    uint16_t proxyPhoneConnectionHandle_ = BLE_HS_CONN_HANDLE_NONE;
    bool acceptsPhoneSession(uint32_t generation) const {
        return generation != 0 && proxyPhoneSessionGeneration_.load(std::memory_order_acquire) == generation;
    }
    bool acceptsProxySessions(uint32_t detectorGeneration, uint32_t phoneGeneration) const {
        return sessionPublicationGate_.accepts(detectorGeneration) && acceptsPhoneSession(phoneGeneration);
    }
    bool admitsProxyQueueCopy(uint32_t epoch, uint32_t detectorGeneration, uint32_t phoneGeneration) const {
        return proxyQueueLifetime_.accepts(epoch) && acceptsProxySessions(detectorGeneration, phoneGeneration);
    }
    uint32_t phoneSessionForConnection(uint16_t connHandle);
    uint16_t phoneConnectionForSession(uint32_t generation);
    std::atomic<size_t> phone2v1QueueHead_{0};
    std::atomic<size_t> phone2v1QueueTail_{0};
    std::atomic<size_t> phone2v1QueueCount_{0};
    // Main-loop-owned metadata for indexed B8D2 continuations. The payload
    // remains opaque and is forwarded unchanged, one queued chunk at a time.
    struct PhoneLongCommandOwner {
        uint32_t sessionGeneration = 0;
        uint32_t phoneSessionGeneration = 0;
        uint8_t destination = 0;
        uint8_t requestId = 0;
        uint8_t count = 0;
        uint16_t sentMask = 0;
        // START and STOP are seven bytes. Collect their parts in index order
        // to verify the complete request before granting stream authority.
        std::array<uint8_t, 7> alertBytes{};
        std::array<uint8_t, 7> alertPartSizes{};
        size_t alertSize = 0;
        bool malformedAlert = false;
        uint8_t collectAlertRequest(const PhoneCommand& packet, uint16_t chunkBit);
    } phoneLongCommandOwner_;
    std::atomic<size_t> proxyQueueHead_{0};  // Next write position
    std::atomic<size_t> proxyQueueTail_{0};  // Next read position
    std::atomic<size_t> proxyQueueCount_{0}; // Current items in queue

    DataCallback dataCallback_;
    ConnectionCallback connectImmediateCallback_;
    SessionBoundaryCallback sessionOpenedCallback_;
    SessionBoundaryCallback sessionClosedCallback_;
    ConnectionCallback connectStableCallback_;
    std::atomic<bool> connected_{false}; // Standalone connection flag; use atomic load/store for all direct accesses
    // Start fail-closed, matching Valentine's library: no V1-bound traffic is
    // emitted until a canonical display packet grants a time slice.
    V1RequestFlowControl v1RequestFlowControl_{true};
    std::atomic<bool> shouldConnect_{false};             // Atomic for thread safety (set from BLE callbacks)
    std::atomic<bool> pendingConnectStateUpdate_{false}; // Deferred update from BLE callbacks
    std::atomic<uint32_t> pendingConnectStateGeneration_{0};
    std::atomic<bool> pendingDisconnectCleanup_{false};  // Deferred cleanup from BLE callbacks
    std::atomic<int> pendingDisconnectReason_{0};        // NimBLE reason, logged from the main loop
    std::atomic<bool> pendingDeleteBond_{false};         // Deferred bond deletion from BLE callback
    NimBLEAddress pendingDeleteBondAddr_;                // Address to delete bond for
    std::atomic<bool> pendingLastV1AddressValid_{false}; // Deferred settings save from BLE scan callback
    char pendingLastV1Address_[18] = {0};                // "AA:BB:CC:DD:EE:FF" + null
    std::atomic<bool> pendingLastV1NameValid_{false};    // Deferred proxy auto-name from BLE scan callback
    char pendingLastV1Name_[33] = {0};                   // BLE advertising name, 32 bytes + null
    std::atomic<bool> pendingScanEndUpdate_{false};      // Deferred scan-end state update from BLE callback
    std::atomic<bool> pendingScanTargetUpdate_{false};   // Deferred target update from BLE scan callback
    static constexpr size_t PROXY_CALLBACK_EVENT_QUEUE_DEPTH = 8;
    std::array<ProxyCallbackEvent, PROXY_CALLBACK_EVENT_QUEUE_DEPTH> proxyCallbackEventQueue_{};
    size_t proxyCallbackEventQueueHead_ = 0;
    size_t proxyCallbackEventQueueCount_ = 0;
    portMUX_TYPE proxyCallbackEventMux_ = portMUX_INITIALIZER_UNLOCKED;

    // One generation-owned worker at a time performs discovery or a CCCD write.
    // Both can wait inside NimBLE; the same running gate pins the client/cache
    // through quiescence. Only the main loop changes handles or subscribeStep_.
    struct DiscoveryTaskContext {
        V1BLEClient* owner = nullptr;
        NimBLEClient* client = nullptr;
        uint32_t generation = 0;
    };
    struct SubscriptionTaskContext {
        V1BLEClient* owner = nullptr;
        NimBLERemoteCharacteristic* characteristic = nullptr;
        uint32_t generation = 0;
        bool notifications = true;
    };
    std::atomic<bool> discoveryTaskRunning_{false};
    std::atomic<bool> discoveryTaskDone_{false};
    std::atomic<bool> discoveryTaskResult_{false};
    std::atomic<uint32_t> discoveryCompletedGeneration_{0};
    DiscoveryTaskContext discoveryTaskContext_{};
    SubscriptionTaskContext subscriptionTaskContext_{};
    std::atomic<uint32_t> sessionGeneration_{0};
    BleAlertDataRequestGate alertDataRequestGate_;
    std::bitset<256> connectedFollowupRetryUsed_;
    uint32_t activeDiscoveryGeneration_ = 0;
    static void discoveryTaskFunc(void* param);
    static void subscriptionTaskFunc(void* param);

    // Client teardown is an explicit state. A new scan/connect cannot begin
    // until async connect cancellation and the attribute worker have quiesced, and
    // a requested link disconnect has delivered its callback.
    std::atomic<bool> acceptClientCallbacks_{false};
    BleSessionPublicationGate sessionPublicationGate_;
    std::atomic<bool> disconnectCallbackPending_{false};
    std::atomic<uint16_t> activeConnectionHandle_{0xFFFF};
    std::atomic<uint16_t> quiescingConnectionHandle_{0xFFFF};
    bool quiesceAwaitingConnectCancel_ = false;
    bool hardResetPending_ = false;
    uint32_t quiesceStartedMs_ = 0;
    uint32_t quiesceLastRetryMs_ = 0;
    static constexpr uint32_t QUIESCE_RETRY_MS = 250;
    static constexpr uint32_t QUIESCE_FATAL_TIMEOUT_MS = 15000;

    ScanToken pendingScanToken_{};
    std::atomic<uint32_t> activeScanAttempt_{0};
    std::atomic<uint32_t> pendingEndEpoch_{0},pendingEndAttempt_{0};
    char pendingScanName_[33]{};
    char pendingScanTargetAddress_[18] = {0}; // "AA:BB:CC:DD:EE:FF" + null
    uint8_t pendingScanTargetAddressType_ = BLE_ADDR_PUBLIC;
    NimBLEAddress targetAddress_;
    uint32_t lastScanStart_;

    BLEState bleState_ = BLEState::DISCONNECTED;
    uint32_t stateEnteredMs_ = 0;         // When current state was entered
    uint32_t scanStopRequestedMs_ = 0;    // When scan stop was requested
    bool scanStopResultsCleared_ = false; // One-shot clearResults gate for SCAN_STOPPING
    // ESP32-S3 BLE: radio needs time after scan to be ready for connect
    // Cold boot needs significantly more time for NimBLE stack to stabilize
    static constexpr uint32_t SCAN_STOP_SETTLE_MS = 100; // 100ms settle for reconnects
    static constexpr uint32_t SCAN_STOP_SETTLE_FRESH_MS =
        200;                         // 200ms on cold boot - tuned lower for faster first connect
    bool firstScanAfterBoot_ = true; // Use longer settle on first scan

    bool connectInProgress_ = false;
    uint32_t connectStartMs_ = 0; // When connect started (for stuck detection)

    std::atomic<bool> asyncConnectPending_{false};     // Async connect in progress
    std::atomic<bool> asyncConnectSuccess_{false};     // Result from onConnect callback
    uint8_t connectAttemptNumber_ = 0;                 // Current attempt (1-based)
    static constexpr uint8_t MAX_CONNECT_ATTEMPTS = 5; // 5 attempts - more retries
    static constexpr uint16_t NIMBLE_CONN_INTERVAL_MIN = 12;
    static constexpr uint16_t NIMBLE_CONN_INTERVAL_MAX = 24;
    static constexpr uint16_t NIMBLE_CONN_LATENCY = 0;
    static constexpr uint16_t NIMBLE_CONN_SUPERVISION_TIMEOUT = 400;
    static constexpr uint32_t CONNECT_TIMEOUT_MS = 3000; // 3s timeout - if it works, it's fast
    // NimBLE timeout API is milliseconds. Align client-level timeout with the state-machine budget.
    static constexpr uint32_t NIMBLE_CONNECT_TIMEOUT_INIT_MS = CONNECT_TIMEOUT_MS;
    static constexpr uint32_t NIMBLE_CONNECT_TIMEOUT_ACTIVE_MS = CONNECT_TIMEOUT_MS;
    static constexpr uint32_t DISCOVERY_TIMEOUT_MS = 5000; // 5s for discovery
    static constexpr uint32_t SUBSCRIBE_TIMEOUT_MS = 3000; // 3s for subscriptions

    // Tracks the bond-count snapshot that has already been persisted to SD.
    // 0xFF means unknown/uninitialized.
    uint8_t lastBondBackupCount_ = 0xFF;
    bool pendingBondBackup_ = false;
    uint8_t pendingBondBackupCount_ = 0xFF;
    uint32_t pendingBondBackupRetryAtMs_ = 0;
    static constexpr uint32_t DEFERRED_BOND_BACKUP_RETRY_MS = 1000;

    // Non-blocking subscribe step machine
    // Cache reads stay on the loop; CCCD writes run on the attribute worker.
    enum class SubscribeStep {
        GET_SERVICE = 0,       // Get V1 service reference
        GET_DISPLAY_CHAR = 1,  // Get B2CE display data characteristic
        GET_COMMAND_CHAR = 2,  // Get command write characteristic
        GET_COMMAND_LONG = 3,  // Get B8D2 long command characteristic
        SUBSCRIBE_DISPLAY = 4, // Subscribe to B2CE notifications
        // 5 reserved for the retired manual B2CE CCCD-write step.
        GET_DISPLAY_LONG = 6, // Get B4E0 characteristic
        SUBSCRIBE_LONG = 7,   // Subscribe to B4E0 notifications
        // 8 reserved for the retired manual B4E0 CCCD-write step.
        REQUEST_ALERT_DATA = 9, // Send alert data request
        REQUEST_VERSION = 10,   // Send version request
        COMPLETE = 11           // All steps done
    };
    enum class SubscribeStepResult {
        InProgress,
        Complete,
        Failed,
    };
    SubscribeStepResult processSubscriptionWrite(NimBLERemoteCharacteristic* characteristic, bool notifications);
    enum class ConnectedFollowupStep {
        NONE,
        REQUEST_ALERT_DATA,
        WAIT_CONNECT_BURST_SETTLE,
        REQUEST_VERSION,
        WAIT_VERSION,
        REQUEST_ALL_VOLUME,
        REQUEST_USER_BYTES,
        WAIT_SETTINGS_SNAPSHOT,
        REQUEST_SWEEP_SECTIONS,
        REQUEST_MAX_SWEEP_INDEX,
        REQUEST_ALL_SWEEP_DEFINITIONS,
        WAIT_SWEEP_SNAPSHOT,
        NOTIFY_STABLE_CALLBACK,
        BACKUP_BONDS,
    };
    SubscribeStep subscribeStep_ = SubscribeStep::GET_SERVICE;
    ConnectedFollowupStep connectedFollowupStep_ = ConnectedFollowupStep::NONE;
    uint32_t subscribeYieldUntilMs_ = 0;                        // When to resume from SUBSCRIBE_YIELD
    static constexpr uint32_t SUBSCRIBE_YIELD_MS = 5;           // 5ms yield between steps
    static constexpr uint8_t CONNECT_BURST_STABLE_CONSECUTIVE_LOOPS = 3;
    static constexpr uint32_t CONNECT_BURST_SETTLE_AFTER_FIRST_RX_MS = 1500;
    static constexpr uint32_t CONNECT_BURST_SETTLE_AFTER_CONNECTED_MS = 2500;
    static constexpr uint32_t CONNECTED_FOLLOWUP_RETRY_MS = 5;
    static constexpr uint32_t CONNECTED_FOLLOWUP_SEND_TIMEOUT_MS = 1500;
    static constexpr uint32_t VERSION_RESPONSE_TIMEOUT_MS = 1500;
    static constexpr uint32_t SETTINGS_SNAPSHOT_RESPONSE_TIMEOUT_MS = 1500;
    std::atomic<uint32_t> lastV1ConnectionEventMs_{0};
    std::atomic<uint32_t> connectCompletedAtMs_{0};
    std::atomic<uint32_t> firstRxAfterConnectMs_{0};
    std::atomic<uint32_t> v1FirmwareVersion_{0};
    uint32_t versionRequestStartedMs_ = 0;
    uint32_t settingsCaptureRequestStartedMs_ = 0;
    uint32_t connectedFollowupNextAttemptMs_ = 0;
    uint32_t connectedFollowupSendDeadlineMs_ = 0;
    uint8_t connectBurstStableLoopCount_ = 0;
    BleLogRateLimitState followupRequestAlertFailLog_;
    BleLogRateLimitState followupRequestVersionFailLog_;
    BleLogRateLimitState followupRequestAllVolumeFailLog_;
    BleLogRateLimitState followupRequestUserBytesFailLog_;

    bool startAsyncConnect();
    void processConnectingWait();
    void processDiscovering();
    void beginClientQuiesce(bool requestHardReset = false);
    void processClientQuiesce();
    void processSubscribing();
    void processSubscribeYield();
    void processConnectedFollowup();
    bool localDetectorReadOnly_ = false;
    void applyDeferredRuntimeEvents(SettingsManager& settings);
    void drainCommandAndFollowupWork();
    void arbitrateProxyRuntime(uint64_t now);
    static uint64_t proxyUptimeMs();
    void serviceProxyDisconnects(uint64_t nowMs, bool retiredOnly = false);
    void dispatchConnectionState(uint32_t now);
    ScanToken connectGrant_{}, quiescingGrant_{};
    ScanCommands scanCommands_;
    bool bootScanWaiting_{};
    bool delayedBootFailure_{};
    std::atomic<bool> vendorStartRefused_{false};
    bool startV1Scan(NimBLEScan& scan,uint32_t now,bool boot=false);
    bool startOnHost(ScanToken token);
    void requestV1ScanStop(){activeScanAttempt_.store(0); scanCommands_.cancel();}
    int enqueueCurrentBondBackupSnapshot(); // Non-blocking handoff to Core-0 writer
    SubscribeStepResult executeSubscribeStep();

    bool finishConnection();
    void completeHardResetBLEClient();

    bool enqueuePhoneCommand(const uint8_t* data, size_t length, uint16_t sourceCharUUID);
    bool enqueuePhoneCommandForEpoch(const uint8_t* data, size_t length, uint16_t sourceCharUUID, uint32_t queueEpoch,
                                    uint32_t sessionGeneration, uint32_t phoneSessionGeneration);
    int processPhoneCommandQueue();
    void logConnParams(const char* tag);

    void setBLEState(BLEState newState);

    void deferLastV1Address(const char* addr, const char* advertisedName = nullptr);

    // Consecutive V1 connection failure tracking.
    // nextConnectAllowedMs_ is only used for short intra-sequence retry pacing.
    uint8_t consecutiveConnectFailures_ = 0;
    uint32_t nextConnectAllowedMs_ = 0;

    // Deferred proxy advertising start (non-blocking - avoids stall)
    // Tuned lower to reduce post-connect latency while preserving radio settle margin
    uint64_t proxyAdvertisingStartMs_ = 0;        // When to start advertising (0 = not pending)
    static constexpr uint32_t PROXY_STABILIZE_MS = 100;
    // Fast advertising is only for app discovery. If no phone attaches, keep
    // proxy available but downshift to low-duty advertising for the rest of the
    // drive. A dropped app connection gets a shorter fast retry window.
    static constexpr uint32_t PROXY_FAST_START_WINDOW_MS = 120000;    // 2 minutes
    static constexpr uint32_t PROXY_FAST_RECONNECT_WINDOW_MS = 30000; // 30 seconds
    static constexpr uint16_t PROXY_ADV_FAST_MIN_INTERVAL = 0x50;     // ~50 ms
    static constexpr uint16_t PROXY_ADV_FAST_MAX_INTERVAL = 0xA0;     // ~100 ms
    static constexpr uint16_t PROXY_ADV_SLOW_MIN_INTERVAL = 0x0640;   // ~1 second
    static constexpr uint16_t PROXY_ADV_SLOW_MAX_INTERVAL = 0x0C80;   // ~2 seconds
    uint64_t proxyFastAdvertisingUntilMs_ = 0;
    bool proxyFastStartWindowArmed_ = false;
    friend class HostAdvertising;
    HostAdvertising hostAdvertising_;
    std::atomic<bool> proxyAdvertisingFastCadence_{true};
    bool proxyClientConnectedOnceThisBoot_ = false;
    struct DisconnectingPhone {
        uint16_t handle = BLE_HS_CONN_HANDLE_NONE;
        uint32_t generation = 0;
    };
    std::array<DisconnectingPhone, CONFIG_BT_NIMBLE_MAX_CONNECTIONS> disconnectingPhones_{};
    uint64_t nextProxyDisconnectCheckMs_ = 0;
    // A rejected controller stop leaves advertising active. Keep reporting it until stopped.

    static constexpr uint32_t PROXY_STOP_RETRY_MS = 1000;
    bool proxyAdvertisingAllowed_ = false;
    bool proxyKeepConnectionAllowed_ = false;
    ObdBleArbitrationRequest obdBleArbitrationRequest_ = ObdBleArbitrationRequest::NONE;

    std::atomic<bool> verifyPushMatchEdgePending_{false};
    std::atomic<uint32_t> verifiedSettingsApplyGeneration_{0};
    std::atomic<uint32_t> v1NotificationIngressSequence_{0};
    mutable portMUX_TYPE alertInputMux_ = portMUX_INITIALIZER_UNLOCKED;
    uint32_t alertInputSession_ = 0;
    uint32_t alertInputLossIngress_ = 0;
    uint32_t alertInputRevision_ = 0;
    bool alertInputContinuous_ = true;
    bool hasSessionUserBytes_ = false;
    uint8_t sessionUserBytes_[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint32_t sessionUserBytesRevision_ = 0;
    uint32_t sessionUserBytesIngressSequence_ = 0;
    uint32_t sessionUserBytesIngressBoundary_ = 0;
    bool sessionUserBytesCaptureArmed_ = false;
    bool expectsSessionAllVolume_ = false;
    bool hasSessionAllVolume_ = false;
    uint32_t sessionAllVolumeIngressBoundary_ = 0;
    bool sessionAllVolumeCaptureArmed_ = false;
    bool expectsSessionSweeps_ = false;
    bool hasSessionSweepSections_ = false;
    bool hasSessionSweepMax_ = false;
    bool hasSessionSweepDefinitions_ = false;
    bool sessionSweepSectionsResetPending_ = false;
    bool sessionSweepMaxResetPending_ = false;
    bool sessionSweepDefinitionsResetPending_ = false;
    uint32_t sessionSweepSectionsIngressBoundary_ = 0;
    uint32_t sessionSweepMaxIngressBoundary_ = 0;
    uint32_t sessionSweepDefinitionsIngressBoundary_ = 0;
    bool settingsCaptureTimedOut_ = false;

    // Callback handlers are RAII-owned to prevent manual delete mistakes.
    std::unique_ptr<ScanCallbacks> pScanCallbacks_;
    std::unique_ptr<ClientCallbacks> pClientCallbacks_;
    std::unique_ptr<ProxyServerCallbacks> pProxyServerCallbacks_;
    std::unique_ptr<ProxyWriteCallbacks> pProxyWriteCallbacks_;

    bool bootReadyFlag_ = false;

    bool initProxyServer(const char* deviceName);
    bool configureProxyAdvertisingPayload(const char* deviceName);
    void stageProxyName(const char* name);
    bool applyPendingProxyName();
    void adoptV1AdvertisedNameForProxy(const char* advertisedName);
    bool allocateProxyQueues();
    void releaseProxyQueues();
    bool tryFinalizeProxyQueueRelease();
    void forwardToProxyForEpoch(const uint8_t* data, size_t length, uint16_t sourceCharUUID, uint32_t queueEpoch,
                                uint32_t sessionGeneration, uint32_t phoneSessionGeneration);
    bool enqueueProxyCallbackEvent(const ProxyCallbackEvent& event);
    bool popProxyCallbackEvent(ProxyCallbackEvent& event);
    void drainProxyCallbackEvents();
    void handleProxyCallbackEvent(const ProxyCallbackEvent& event);
    bool proxyRadioOccupied() const {
        return proxyClientConnected_.load(std::memory_order_acquire) || (pServer_ && pServer_->getConnectedCount() > 0);
    }
    void clearProxyAdvertisingSchedule();
    bool stopProxyRadioAdvertising(uint64_t nowMs);
    void stopProxyAdvertisingFromMainLoop();
    void armProxyFastAdvertisingWindow(uint64_t nowMs, uint32_t durationMs);
    bool proxyFastAdvertisingActive(uint64_t nowMs) const;
    void applyProxyAdvertisingCadence(bool fastCadence);
    void refreshProxyAdvertisingCadence(uint64_t nowMs);

    void startProxyAdvertising();

    static void notifyCallback(NimBLERemoteCharacteristic* pChar, uint8_t* pData, size_t length, bool isNotify);

    bool connectToServer();
};

// Refresh the shared NimBLE bond backup snapshot after an external module
// adds or deletes bond records. This only snapshots/enqueues; SD I/O runs on
// the dedicated Core-0 writer.
int refreshBleBondBackup();
#endif // BLE_CLIENT_H
