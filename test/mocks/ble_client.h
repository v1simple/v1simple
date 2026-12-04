#pragma once
#ifndef BLE_CLIENT_H
#define BLE_CLIENT_H

#include <stdint.h>
#include <cstring>
#include <vector>
#include "../../src/ble_volume_write_receipt.h"
#include "../../src/v1_request_flow_control.h"

enum class SendResult { SENT, NOT_YET, IN_FLIGHT, FAILED };
enum class V1CommandOwner : uint8_t {
    Legacy, ConnectedFollowup, AutoPush, SettingsRecapture, FactoryReset, PhoneProxy,
    AlertStreamRecovery, TapGesture, InTheBox, SpeedVolume, VolumeFade, QuietRestore,
    DisplayPolicy, WifiCommand
};

/**
 * Mock V1BLEClient - tracks method calls for verification
 */
class V1BLEClient {
public:
    class CommandScope {
    public:
        CommandScope(V1BLEClient& client, V1CommandOwner owner)
            : client_(client), previous_(client.commandOwner) { client_.commandOwner = owner; }
        ~CommandScope() { client_.commandOwner = previous_; }
    private:
        V1BLEClient& client_;
        V1CommandOwner previous_;
    };
    V1CommandOwner commandOwner = V1CommandOwner::Legacy;
    V1CommandOwner lastCommandOwner = V1CommandOwner::Legacy;
    V1CommandOwner commandPendingOwner = V1CommandOwner::Legacy;
    V1CommandOwner lastCancelledCommandOwner = V1CommandOwner::Legacy;
    bool commandPending = false;
    uint32_t commandBoundaryValue = 0;
    int cancelCommandCalls = 0;
    void (*cancelCommandHook)() = nullptr;
    bool commandInFlight(V1CommandOwner owner) const {
        return commandPending && commandPendingOwner == owner;
    }
    uint32_t commandIngressBoundary(V1CommandOwner) const { return commandBoundaryValue; }
    void cancelCommand(V1CommandOwner owner) {
        ++cancelCommandCalls;
        lastCancelledCommandOwner = owner;
        if (commandInFlight(owner)) {
            commandPending = false;
            if (cancelCommandHook) cancelCommandHook();
        }
    }
    void beginMockCommand() {
        if (!commandInFlight(commandOwner)) commandBoundaryValue = latestV1NotificationIngressSequence();
    }
    SendResult recordCommandResult(SendResult result) {
        lastCommandOwner = commandOwner;
        if (result == SendResult::IN_FLIGHT && !commandPending) {
            commandPending = true;
            commandPendingOwner = commandOwner;
        } else if (result == SendResult::SENT && commandPendingOwner == commandOwner) {
            commandPending = false;
        }
        return result;
    }
    BleVolumeWriteReceipt volumeWriteReceipt_;
    V1RequestFlowControl volumeFlowControl_;
    bool enforceVolumeFlowControl = false;
    uint32_t volumeWriteRevision() const { return volumeWriteReceipt_.revision(); }
    bool volumeWriteRejected(uint32_t revision) const {
        return volumeWriteReceipt_.rejected(revision, sessionGeneration());
    }
    struct SweepWrite {
        uint8_t index;
        uint16_t lower;
        uint16_t upper;
        bool commit;
    };
    // Call tracking
    int setMuteCalls = 0;
    bool lastMuteValue = false;
    int setVolumeCalls = 0;
    uint8_t lastVolume = 0;
    uint8_t lastMuteVolume = 0;
    uint8_t lastVolumeAux = 0;
    int writeUserBytesCalls = 0;
    uint8_t lastUserBytes[6] = {0};
    int requestUserBytesCalls = 0;
    int requestCurrentVolumeCalls = 0;
    int requestAllVolumeCalls = 0;
    int setDisplayOnCalls = 0;
    bool lastDisplayOnValue = true;
    bool lastKeepBluetoothIndicatorOn = false;
    int setModeCalls = 0;
    uint8_t lastModeValue = 0;
    int requestAlertDataCalls = 0;
    bool alertDataRequestSent = true;
    bool requestAlertDataResult = true;
    SendResult nextAlertDataSendResult = SendResult::SENT;
    int processProxyQueueCalls = 0;
    int onUserBytesReceivedCalls = 0;
    int onAllVolumeReceivedCalls = 0;
    int onV1DisplayFlowControlCalls = 0;
    int onV1BusyCalls = 0;
    int onV1RequestNotProcessedCalls = 0;
    bool lastTimeSliceHoldoff = true;
    std::vector<uint8_t> lastBusyPacketIds;
    uint8_t lastNotProcessedPacketId = 0;
    bool hasSessionUserBytesFlag = false;
    bool hasSessionAllVolumeFlag = false;
    bool bootReadyFlag = true;  // Default true to preserve existing test behavior
    bool connectBurstSettling = false;
    uint32_t sessionGenerationValue = 1;
    uint32_t firmwareVersion = 0;
    int connectionRssi = -70;
    int proxyRssi = -80;
    bool writeUserBytesResult = true;
    int writeUserBytesFailuresRemaining = 0;
    bool setDisplayOnSuccess = true;
    int setDisplayOnFailuresRemaining = 0;
    bool setModeSuccess = true;
    int setModeFailuresRemaining = 0;
    bool setVolumeSuccess = true;
    int setVolumeFailuresRemaining = 0;
    SendResult nextMuteSendResult = SendResult::SENT;
    SendResult nextVolumeSendResult = SendResult::SENT;
    SendResult nextUserBytesWriteSendResult = SendResult::SENT;
    SendResult nextUserBytesReadSendResult = SendResult::SENT;
    SendResult nextDisplaySendResult = SendResult::SENT;
    SendResult nextModeSendResult = SendResult::SENT;
    SendResult nextAllVolumeReadSendResult = SendResult::SENT;
    unsigned resetCalls = 0;
    SendResult nextResetResult = SendResult::SENT;
    unsigned settingsRecaptureCalls = 0;
    bool settingsRecaptureResult = true;
    unsigned disconnectCalls = 0;
    bool requestUserBytesSuccess = true;
    bool requestCurrentVolumeResult = true;
    bool requestAllVolumeSuccess = true;
    int requestSweepSectionsCalls = 0;
    int requestMaxSweepIndexCalls = 0;
    int requestAllSweepDefinitionsCalls = 0;
    int writeSweepDefinitionCalls = 0;
    SendResult nextRequestAllSweepDefinitionsResult = SendResult::SENT;
    SendResult nextRequestSweepSectionsResult = SendResult::SENT;
    SendResult nextRequestMaxSweepIndexResult = SendResult::SENT;
    SendResult writeSweepDefinitionResult = SendResult::SENT;
    uint8_t lastSweepIndex = 0;
    uint16_t lastSweepLower = 0;
    uint16_t lastSweepUpper = 0;
    bool lastSweepCommit = false;
    std::vector<SweepWrite> sweepWriteHistory;
    std::vector<const char*> commandHistory;
    uint32_t sweepSectionsBoundary = 0;
    uint32_t sweepMaxBoundary = 0;
    uint32_t sweepDefinitionsBoundary = 0;
    bool sweepSectionsResetPending = false;
    bool sweepMaxResetPending = false;
    bool sweepDefinitionsResetPending = false;
    bool sessionSweepMaxCaptured = false;
    bool sessionSweepSectionsCaptured = false;
    bool sessionSweepDefinitionsCaptured = false;
    void (*requestUserBytesSendHook)() = nullptr;
    void (*requestCurrentVolumeSendHook)() = nullptr;
    void (*requestAllVolumeSendHook)() = nullptr;
    void (*requestAllSweepDefinitionsSendHook)() = nullptr;
    void (*requestSweepSectionsSendHook)() = nullptr;
    void (*requestMaxSweepIndexSendHook)() = nullptr;
    void (*writeSweepDefinitionSendHook)() = nullptr;
    void (*setDisplayOnSendHook)() = nullptr;
    void (*setModeSendHook)() = nullptr;
    void (*setVolumeSendHook)() = nullptr;
    uint8_t sessionUserBytes[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint32_t sessionUserBytesRevisionValue = 0;
    uint32_t sessionUserBytesIngressSequenceValue = 0;
    uint32_t userBytesBoundary = 0;
    uint32_t allVolumeBoundary = 0;
    bool userBytesCaptureArmed = false;
    bool allVolumeCaptureArmed = false;
    uint32_t v1NotificationIngressSequenceValue = 0;
    uint32_t verifiedSettingsApplyGenerationValue = 0;
    int clearVerifiedSettingsApplyEdgeCalls = 0;
    int publishVerifiedSettingsApplyEdgeCalls = 0;
    bool verifiedSettingsApplyEdgePending = false;
    mutable bool changeSessionOnNextUserBytesCopy = false;
    bool changeSessionDuringPublish = false;
    
    void reset() {
        commandOwner = lastCommandOwner = commandPendingOwner = lastCancelledCommandOwner = V1CommandOwner::Legacy;
        commandPending = false;
        commandBoundaryValue = 0;
        cancelCommandCalls = 0;
        cancelCommandHook = nullptr;
        volumeWriteReceipt_ = {};
        volumeFlowControl_.reset();
        enforceVolumeFlowControl = false;
        proxyConnected = false;
        proxyConnectionEpochForTest = 0;
        connected = true;
        setMuteCalls = 0;
        lastMuteValue = false;
        setVolumeCalls = 0;
        lastVolume = 0;
        lastMuteVolume = 0;
        lastVolumeAux = 0;
        writeUserBytesCalls = 0;
        std::memset(lastUserBytes, 0, sizeof(lastUserBytes));
        requestUserBytesCalls = 0;
        requestCurrentVolumeCalls = 0;
        requestAllVolumeCalls = 0;
        setDisplayOnCalls = 0;
        lastDisplayOnValue = true;
        lastKeepBluetoothIndicatorOn = false;
        setModeCalls = 0;
        lastModeValue = 0;
        requestAlertDataCalls = 0;
        alertDataRequestSent = true;
        requestAlertDataResult = true;
        nextAlertDataSendResult = SendResult::SENT;
        processProxyQueueCalls = 0;
        onUserBytesReceivedCalls = 0;
        onAllVolumeReceivedCalls = 0;
        onV1DisplayFlowControlCalls = 0;
        onV1BusyCalls = 0;
        onV1RequestNotProcessedCalls = 0;
        lastTimeSliceHoldoff = true;
        lastBusyPacketIds.clear();
        lastNotProcessedPacketId = 0;
        hasSessionUserBytesFlag = false;
        hasSessionAllVolumeFlag = false;
        bootReadyFlag = true;
        connectBurstSettling = false;
        sessionGenerationValue = 1;
        firmwareVersion = 0;
        connectionRssi = -70;
        proxyRssi = -80;
        writeUserBytesResult = true;
        writeUserBytesFailuresRemaining = 0;
        setDisplayOnSuccess = true;
        setDisplayOnFailuresRemaining = 0;
        setModeSuccess = true;
        setModeFailuresRemaining = 0;
        setVolumeSuccess = true;
        setVolumeFailuresRemaining = 0;
        nextMuteSendResult = SendResult::SENT;
        nextVolumeSendResult = SendResult::SENT;
        nextUserBytesWriteSendResult = SendResult::SENT;
        nextUserBytesReadSendResult = SendResult::SENT;
        nextDisplaySendResult = SendResult::SENT;
        nextModeSendResult = SendResult::SENT;
        nextAllVolumeReadSendResult = SendResult::SENT;
        resetCalls = 0;
        nextResetResult = SendResult::SENT;
        settingsRecaptureCalls = 0;
        settingsRecaptureResult = true;
        disconnectCalls = 0;
        requestUserBytesSuccess = true;
        requestCurrentVolumeResult = true;
        requestAllVolumeSuccess = true;
        requestSweepSectionsCalls = 0;
        requestMaxSweepIndexCalls = 0;
        requestAllSweepDefinitionsCalls = 0;
        writeSweepDefinitionCalls = 0;
        nextRequestAllSweepDefinitionsResult = SendResult::SENT;
        nextRequestSweepSectionsResult = SendResult::SENT;
        nextRequestMaxSweepIndexResult = SendResult::SENT;
        writeSweepDefinitionResult = SendResult::SENT;
        sweepWriteHistory.clear();
        commandHistory.clear();
        sweepSectionsBoundary = 0;
        sweepMaxBoundary = 0;
        sweepDefinitionsBoundary = 0;
        sweepSectionsResetPending = false;
        sweepMaxResetPending = false;
        sweepDefinitionsResetPending = false;
        sessionSweepMaxCaptured = false;
        sessionSweepSectionsCaptured = false;
        sessionSweepDefinitionsCaptured = false;
        requestUserBytesSendHook = nullptr;
        requestCurrentVolumeSendHook = nullptr;
        requestAllVolumeSendHook = nullptr;
        requestAllSweepDefinitionsSendHook = nullptr;
        requestSweepSectionsSendHook = nullptr;
        requestMaxSweepIndexSendHook = nullptr;
        writeSweepDefinitionSendHook = nullptr;
        setDisplayOnSendHook = nullptr;
        setModeSendHook = nullptr;
        setVolumeSendHook = nullptr;
        std::memset(sessionUserBytes, 0xFF, sizeof(sessionUserBytes));
        sessionUserBytesRevisionValue = 0;
        sessionUserBytesIngressSequenceValue = 0;
        v1NotificationIngressSequenceValue = 0;
        alertInputSession = 0;
        alertInputLossIngress = 0;
        alertInputContinuous = true;
        verifiedSettingsApplyGenerationValue = 0;
        clearVerifiedSettingsApplyEdgeCalls = 0;
        publishVerifiedSettingsApplyEdgeCalls = 0;
        verifiedSettingsApplyEdgePending = false;
        changeSessionOnNextUserBytesCopy = false;
        changeSessionDuringPublish = false;
    }
    
    // Connection state
    bool activeProxyPhoneSession = false;
    bool hasActiveProxyPhoneSession() const { return activeProxyPhoneSession; }
    bool isProxyClientConnected() const { return proxyConnected; }
    bool alertDetailInterrupted() const { return false; }
    void onCompleteAlertTable(uint32_t) {}
    bool phoneOwnsStoppedAlertStream() const { return false; }
    bool receivedAfterPhoneAlertStop(uint32_t) const { return false; }
    void setProxyConnected(bool v) { proxyConnected = v; }
    bool isConnected() const { return connected; }
    void onV1DisplayFlowControl(bool holdoff) {
        onV1DisplayFlowControlCalls++;
        lastTimeSliceHoldoff = holdoff;
        volumeFlowControl_.onDisplay();
    }
    void onV1Busy(const uint8_t* packetIds, size_t count) {
        onV1BusyCalls++;
        lastBusyPacketIds.assign(packetIds, packetIds + count);
        volumeFlowControl_.onBusy(packetIds, count);
    }
    void onV1RequestNotProcessed(uint8_t packetId, uint32_t ingress = 0) {
        onV1RequestNotProcessedCalls++;
        lastNotProcessedPacketId = packetId;
        volumeFlowControl_.onRequestNotProcessed(packetId);
        volumeWriteReceipt_.reject(packetId, sessionGeneration(), ingress);
    }
    void setConnected(bool v) { connected = v; }
    void disconnect() { ++disconnectCalls; connected = false; }
    uint32_t proxyConnectionEpoch() const { return proxyConnectionEpochForTest; }
    uint32_t proxyConnectionEpochForTest = 0;
    bool beginSettingsRecapture() { ++settingsRecaptureCalls; return settingsRecaptureResult; }
    SendResult factoryResetDetector() {
        ++resetCalls;
        beginMockCommand();
        const SendResult result = nextResetResult;
        nextResetResult = SendResult::SENT;
        return recordCommandResult(result);
    }
    uint32_t sessionGeneration() const { return sessionGenerationValue; }
    void setSessionGeneration(uint32_t generation) { sessionGenerationValue = generation; }
    bool isConnectBurstSettling() const { return connectBurstSettling; }
    void setConnectBurstSettling(bool v) { connectBurstSettling = v; }
    void setBootReady(bool ready) { bootReadyFlag = ready; }
    int getConnectionRssi() const { return connectionRssi; }
    int getProxyClientRssi() const { return proxyRssi; }
    void setConnectionRssi(int rssi) { connectionRssi = rssi; }
    void setProxyRssi(int rssi) { proxyRssi = rssi; }
    
    // BLE commands (tracked)
    SendResult setMuteResult(bool mute) {
        beginMockCommand();
        setMuteCalls++; 
        lastMuteValue = mute;
        const SendResult result = nextMuteSendResult;
        nextMuteSendResult = SendResult::SENT;
        return recordCommandResult(result);
    }
    bool setMute(bool mute) { return setMuteResult(mute) == SendResult::SENT; }
    
    SendResult setVolumeResult(uint8_t vol, uint8_t muteVol) {
        return setVolumeResult(vol, muteVol, 0);
    }
    SendResult setVolumeResult(uint8_t vol, uint8_t muteVol, uint8_t aux) {
        beginMockCommand();
        setVolumeCalls++;
        commandHistory.push_back("volume-write");
        lastVolume = vol;
        lastMuteVolume = muteVol;
        lastVolumeAux = aux;
        if (enforceVolumeFlowControl && (lastTimeSliceHoldoff || volumeFlowControl_.holds(0x39)))
            return SendResult::NOT_YET;
        if (nextVolumeSendResult != SendResult::SENT) {
            const SendResult result = nextVolumeSendResult;
            nextVolumeSendResult = SendResult::SENT;
            return recordCommandResult(result);
        }
        if (setVolumeFailuresRemaining > 0) {
            setVolumeFailuresRemaining--;
            return SendResult::FAILED;
        }
        const uint32_t ingress = latestV1NotificationIngressSequence();
        if (setVolumeSuccess && setVolumeSendHook) setVolumeSendHook();
        if (setVolumeSuccess) volumeWriteReceipt_.sent(sessionGeneration(), ingress);
        return recordCommandResult(setVolumeSuccess ? SendResult::SENT : SendResult::FAILED);
    }
    bool setVolume(uint8_t vol, uint8_t muteVol) { return setVolumeResult(vol, muteVol) == SendResult::SENT; }

    bool writeUserBytes(const uint8_t* bytes) {
        writeUserBytesCalls++;
        commandHistory.push_back("user-write");
        if (bytes) {
            std::memcpy(lastUserBytes, bytes, sizeof(lastUserBytes));
        }
        if (writeUserBytesFailuresRemaining > 0) {
            writeUserBytesFailuresRemaining--;
            return false;
        }
        return writeUserBytesResult;
    }

    bool writeUserBytesExact(const uint8_t* bytes) { return writeUserBytesExactResult(bytes) == SendResult::SENT; }
    SendResult writeUserBytesExactResult(const uint8_t* bytes) {
        beginMockCommand();
        if (nextUserBytesWriteSendResult != SendResult::SENT) {
            ++writeUserBytesCalls;
            const SendResult result = nextUserBytesWriteSendResult;
            nextUserBytesWriteSendResult = SendResult::SENT;
            return recordCommandResult(result);
        }
        return recordCommandResult(writeUserBytes(bytes) ? SendResult::SENT : SendResult::FAILED);
    }

    void onV1FirmwareVersionReceived(uint32_t version) { firmwareVersion = version; }
    uint32_t v1FirmwareVersion() const { return firmwareVersion; }
    bool hasV1FirmwareVersion() const { return firmwareVersion != 0; }

    bool requestUserBytes() { return requestUserBytesResult() == SendResult::SENT; }
    SendResult requestUserBytesResult() {
        beginMockCommand();
        ++requestUserBytesCalls;
        if (nextUserBytesReadSendResult != SendResult::SENT) {
            const SendResult result = nextUserBytesReadSendResult;
            nextUserBytesReadSendResult = SendResult::SENT;
            return recordCommandResult(result);
        }
        if (requestUserBytesSendHook) requestUserBytesSendHook();
        return recordCommandResult(requestUserBytesSuccess ? SendResult::SENT : SendResult::FAILED);
    }

    bool requestCurrentVolume() {
        requestCurrentVolumeCalls++;
        if (requestCurrentVolumeSendHook) requestCurrentVolumeSendHook();
        return requestCurrentVolumeResult;
    }
    bool requestAllVolume() { return requestAllVolumeResult() == SendResult::SENT; }
    SendResult requestAllVolumeResult() {
        beginMockCommand();
        ++requestAllVolumeCalls;
        commandHistory.push_back("volume-read");
        if (nextAllVolumeReadSendResult != SendResult::SENT) {
            const SendResult result = nextAllVolumeReadSendResult;
            nextAllVolumeReadSendResult = SendResult::SENT;
            return recordCommandResult(result);
        }
        if (requestAllVolumeSendHook) requestAllVolumeSendHook();
        return recordCommandResult(requestAllVolumeSuccess ? SendResult::SENT : SendResult::FAILED);
    }
    bool requestAllSweepDefinitions() {
        return requestAllSweepDefinitionsResult() == SendResult::SENT;
    }
    SendResult requestAllSweepDefinitionsResult() {
        beginMockCommand();
        ++requestAllSweepDefinitionsCalls;
        commandHistory.push_back("sweep-read");
        if (requestAllSweepDefinitionsSendHook) requestAllSweepDefinitionsSendHook();
        return recordCommandResult(nextRequestAllSweepDefinitionsResult);
    }
    bool requestSweepSections() {
        return requestSweepSectionsResult() == SendResult::SENT;
    }
    SendResult requestSweepSectionsResult() {
        beginMockCommand();
        ++requestSweepSectionsCalls;
        commandHistory.push_back("sweep-sections-read");
        if (requestSweepSectionsSendHook) requestSweepSectionsSendHook();
        return recordCommandResult(nextRequestSweepSectionsResult);
    }
    bool requestMaxSweepIndex() {
        return requestMaxSweepIndexResult() == SendResult::SENT;
    }
    SendResult requestMaxSweepIndexResult() {
        beginMockCommand();
        ++requestMaxSweepIndexCalls;
        commandHistory.push_back("sweep-max-read");
        if (requestMaxSweepIndexSendHook) requestMaxSweepIndexSendHook();
        return recordCommandResult(nextRequestMaxSweepIndexResult);
    }
    SendResult writeSweepDefinition(uint8_t index, uint16_t lower, uint16_t upper, bool commit) {
        beginMockCommand();
        ++writeSweepDefinitionCalls;
        lastSweepIndex = index;
        lastSweepLower = lower;
        lastSweepUpper = upper;
        lastSweepCommit = commit;
        sweepWriteHistory.push_back({index, lower, upper, commit});
        commandHistory.push_back(commit ? "sweep-commit" : "sweep-write");
        if (writeSweepDefinitionSendHook) writeSweepDefinitionSendHook();
        return recordCommandResult(writeSweepDefinitionResult);
    }

    void clearVerifiedSettingsApplyEdge() {
        clearVerifiedSettingsApplyEdgeCalls++;
        verifiedSettingsApplyEdgePending = false;
    }
    void publishVerifiedSettingsApplyEdge(uint32_t verifiedSessionGeneration) {
        ++publishVerifiedSettingsApplyEdgeCalls;
        verifiedSettingsApplyGenerationValue = verifiedSessionGeneration;
        if (changeSessionDuringPublish) {
            ++sessionGenerationValue;
            changeSessionDuringPublish = false;
        }
        verifiedSettingsApplyEdgePending = true;
    }
    bool consumeVerifyPushMatchEdge() {
        const bool pending = verifiedSettingsApplyEdgePending;
        verifiedSettingsApplyEdgePending = false;
        return pending && verifiedSettingsApplyGenerationValue == sessionGenerationValue;
    }
    uint32_t noteV1NotificationIngress() {
        ++v1NotificationIngressSequenceValue;
        if (v1NotificationIngressSequenceValue == 0) ++v1NotificationIngressSequenceValue;
        return v1NotificationIngressSequenceValue;
    }
    uint32_t latestV1NotificationIngressSequence() const { return v1NotificationIngressSequenceValue; }
    void resetV1AlertInput(uint32_t generation) {
        alertInputSession = generation;
        alertInputLossIngress = 0;
        alertInputContinuous = generation != 0;
    }
    void noteV1NotificationLoss(uint32_t generation, uint32_t ingress) {
        if (generation == alertInputSession && generation != 0 && ingress != 0) {
            if (alertInputContinuous || alertInputLossIngress == 0 ||
                static_cast<int32_t>(ingress - alertInputLossIngress) > 0)
                alertInputLossIngress = ingress;
            alertInputContinuous = false;
        }
    }
    void qualifyV1AlertInput(uint32_t generation, uint32_t ingress) {
        if (generation == alertInputSession && generation != 0 && ingress != 0 &&
            static_cast<int32_t>(ingress - alertInputLossIngress) > 0)
            alertInputContinuous = true;
    }
    bool hasContinuousV1AlertInput() const { return alertInputContinuous; }
    uint32_t alertInputSession = 0;
    uint32_t alertInputLossIngress = 0;
    bool alertInputContinuous = true;

    bool setDisplayOn(bool displayOn) {
        return setDisplayOn(displayOn, false);
    }
    bool setDisplayOn(bool displayOn, bool keepBluetoothIndicatorOn) {
        return setDisplayOnResult(displayOn, keepBluetoothIndicatorOn) == SendResult::SENT;
    }
    SendResult setDisplayOnResult(bool displayOn, bool keepBluetoothIndicatorOn = false) {
        beginMockCommand();
        setDisplayOnCalls++;
        commandHistory.push_back("display-write");
        lastDisplayOnValue = displayOn;
        lastKeepBluetoothIndicatorOn = keepBluetoothIndicatorOn;
        if (nextDisplaySendResult != SendResult::SENT) {
            const SendResult result = nextDisplaySendResult;
            nextDisplaySendResult = SendResult::SENT;
            return recordCommandResult(result);
        }
        if (setDisplayOnSendHook) setDisplayOnSendHook();
        if (setDisplayOnFailuresRemaining > 0) {
            setDisplayOnFailuresRemaining--;
            return SendResult::FAILED;
        }
        return recordCommandResult(setDisplayOnSuccess ? SendResult::SENT : SendResult::FAILED);
    }

    bool setMode(uint8_t mode) { return setModeResult(mode) == SendResult::SENT; }
    SendResult setModeResult(uint8_t mode) {
        beginMockCommand();
        setModeCalls++;
        commandHistory.push_back("mode-write");
        lastModeValue = mode;
        if (nextModeSendResult != SendResult::SENT) {
            const SendResult result = nextModeSendResult;
            nextModeSendResult = SendResult::SENT;
            return recordCommandResult(result);
        }
        if (setModeSendHook) setModeSendHook();
        if (setModeFailuresRemaining > 0) {
            setModeFailuresRemaining--;
            return SendResult::FAILED;
        }
        return recordCommandResult(setModeSuccess ? SendResult::SENT : SendResult::FAILED);
    }
    
    bool requestAlertData() {
        beginMockCommand();
        requestAlertDataCalls++;
        const SendResult result = requestAlertDataResult ? nextAlertDataSendResult : SendResult::FAILED;
        nextAlertDataSendResult = SendResult::SENT;
        const bool sent = recordCommandResult(result) == SendResult::SENT;
        if (sent) alertDataRequestSent = true;
        return sent;
    }
    bool needsAlertDataStartRecovery() const { return !alertDataRequestSent && !connectBurstSettling; }

    void processProxyQueue() {
        processProxyQueueCalls++;
    }

    void onUserBytesReceived(const uint8_t* bytes, uint32_t ingressSequence = 0) {
        onUserBytesReceivedCalls++;
        if (userBytesCaptureArmed && ingressSequence != 0 &&
            static_cast<int32_t>(ingressSequence - userBytesBoundary) > 0) {
            hasSessionUserBytesFlag = true;
            if (bytes) std::memcpy(sessionUserBytes, bytes, sizeof(sessionUserBytes));
            ++sessionUserBytesRevisionValue;
            sessionUserBytesIngressSequenceValue = ingressSequence;
        }
    }
    void onAllVolumeReceived(uint32_t ingressSequence) {
        onAllVolumeReceivedCalls++;
        if (allVolumeCaptureArmed && ingressSequence != 0 &&
            static_cast<int32_t>(ingressSequence - allVolumeBoundary) > 0) {
            hasSessionAllVolumeFlag = true;
        }
    }
    void beginSessionUserBytesCapture(uint32_t boundary) {
        userBytesBoundary = boundary;
        userBytesCaptureArmed = true;
        hasSessionUserBytesFlag = false;
        sessionUserBytesIngressSequenceValue = 0;
    }
    void beginSessionAllVolumeCapture(uint32_t boundary) {
        allVolumeBoundary = boundary;
        allVolumeCaptureArmed = true;
        hasSessionAllVolumeFlag = false;
    }
    void beginSessionSweepSectionsCapture(uint32_t boundary) {
        sweepSectionsBoundary = boundary;
        sweepSectionsResetPending = true;
        sessionSweepSectionsCaptured = false;
    }
    void beginSessionSweepMaxCapture(uint32_t boundary) {
        sweepMaxBoundary = boundary;
        sweepMaxResetPending = true;
        sessionSweepMaxCaptured = false;
    }
    void beginSessionSweepDefinitionsCapture(uint32_t boundary) {
        sweepDefinitionsBoundary = boundary;
        sweepDefinitionsResetPending = true;
        sessionSweepDefinitionsCaptured = false;
    }
    uint32_t sessionSweepIngressBoundary(uint8_t packetId) const {
        return packetId == 0x23 ? sweepSectionsBoundary :
               packetId == 0x20 ? sweepMaxBoundary :
               packetId == 0x17 ? sweepDefinitionsBoundary : 0;
    }
    bool sessionSweepResponseEligible(uint8_t packetId, uint32_t ingress) const {
        const uint32_t boundary = sessionSweepIngressBoundary(packetId);
        return boundary != 0 && static_cast<int32_t>(ingress - boundary) > 0;
    }
    bool consumeSessionSweepParserReset(uint8_t packetId) {
        bool* pending = packetId == 0x23 ? &sweepSectionsResetPending :
                        packetId == 0x20 ? &sweepMaxResetPending : &sweepDefinitionsResetPending;
        const bool value = *pending;
        *pending = false;
        return value;
    }
    void onSweepSectionsReceived(bool complete) { sessionSweepSectionsCaptured = complete; }
    void onSweepMaxReceived(bool complete = true) { sessionSweepMaxCaptured = complete; }
    void onSweepDefinitionsReceived(bool complete) { sessionSweepDefinitionsCaptured = complete; }
    bool hasSessionSweepMaxCapture() const { return sessionSweepMaxCaptured; }
    bool hasSessionSweepSectionsCapture() const { return sessionSweepSectionsCaptured; }
    bool hasSessionSweepDefinitionsCapture() const { return sessionSweepDefinitionsCaptured; }
    uint32_t sessionSweepDefinitionsIngressBoundary() const { return sweepDefinitionsBoundary; }

    void resetSessionSettingsCapture() {
        hasSessionUserBytesFlag = false;
        hasSessionAllVolumeFlag = false;
        sessionUserBytesRevisionValue = 0;
        sessionUserBytesIngressSequenceValue = 0;
        userBytesBoundary = 0;
        allVolumeBoundary = 0;
        userBytesCaptureArmed = false;
        allVolumeCaptureArmed = false;
        sessionSweepSectionsCaptured = false;
        sessionSweepMaxCaptured = false;
        sessionSweepDefinitionsCaptured = false;
    }
    bool hasSessionUserBytes() const { return hasSessionUserBytesFlag; }
    bool hasSessionAllVolume() const { return hasSessionAllVolumeFlag; }
    bool copySessionUserBytes(uint8_t out[6]) const {
        if (!out || !hasSessionUserBytesFlag) return false;
        std::memcpy(out, sessionUserBytes, sizeof(sessionUserBytes));
        if (changeSessionOnNextUserBytesCopy) {
            changeSessionOnNextUserBytesCopy = false;
            ++const_cast<V1BLEClient*>(this)->sessionGenerationValue;
        }
        return true;
    }
    uint32_t sessionUserBytesRevision() const { return sessionUserBytesRevisionValue; }
    uint32_t sessionUserBytesIngressSequence() const { return sessionUserBytesIngressSequenceValue; }
    bool settingsCaptureTimedOut() const { return false; }
    
private:
    bool proxyConnected = false;
    bool connected = true;
};

#endif  // BLE_CLIENT_H
