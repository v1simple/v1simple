#include "client_scan_grant.h"
#include "ble_client.h"
#include "ble_bond_backup_store.h"

#include <cstring>
#include <string>
#include <WiFi.h>
#include "settings.h"
#include "ble_log_rate_limit.h"
#include "config.h"
#include "ble_internals.h"

void V1BLEClient::process(SettingsManager& settings) {
    if (bleState_!=BLEState::SCAN_STOPPING && bleState_!=BLEState::CONNECTING && connectGrant_.attempt) {
        v1ClientGrant().abandon(connectGrant_);
        connectGrant_={};
    }
    v1ClientGrant().pump();
    scanCommands_.retryCancel();
    const auto scanResult=scanCommands_.take();
    if (bootScanWaiting_ && scanResult==ScanCommands::Result::Refused && vendorStartRefused_.load()) {
        bootScanWaiting_=false;
        delayedBootFailure_=true;
        return;
    }
    if (scanResult==ScanCommands::Result::Started && bleState_==BLEState::DISCONNECTED) {
        bootScanWaiting_=false;
        activeScanAttempt_.store(scanCommands_.attempt());
        setBLEState(BLEState::SCANNING);
    }
    discoveryHost().pumpFromLoop();
    const bool manualPairWaitingOnV1Scan =
        bleState_ == BLEState::SCANNING &&
        obdBleArbitrationRequest_ == ObdBleArbitrationRequest::PREEMPT_PROXY_FOR_MANUAL_SCAN;
    applyDeferredRuntimeEvents(settings);
    serviceCommandWrite();
    drainCommandAndFollowupWork();

    const uint64_t now = proxyUptimeMs();
    arbitrateProxyRuntime(now);
    // OBD runs later in this loop. Let it use an empty V1 scan's completion
    // before we retry. If OBD cannot start, V1 retries on the next pass.
    if (manualPairWaitingOnV1Scan && bleState_ == BLEState::DISCONNECTED) {
        return;
    }
    dispatchConnectionState(static_cast<uint32_t>(now));
}

void V1BLEClient::applyDeferredRuntimeEvents(SettingsManager& settings) {
    // Runtime proxy disable is non-blocking. Finish deferred queue teardown as
    // soon as the callbacks and transport have relinquished ownership.
    if (proxyQueueLifetime_.releasePending()) {
        tryFinalizeProxyQueueRelease();
    }

    if (pendingConnectStateUpdate_) {
        SemaphoreGuard lock(bleMutex_, 0);
        if (lock.locked()) {
            const uint32_t edgeGeneration = pendingConnectStateGeneration_.load(std::memory_order_relaxed);
            pendingConnectStateUpdate_.store(false, std::memory_order_relaxed);
            pendingConnectStateGeneration_.store(0, std::memory_order_relaxed);
            const bool edgeStillAccepted = edgeGeneration == sessionGeneration_.load(std::memory_order_acquire) &&
                                           acceptClientCallbacks_.load(std::memory_order_acquire) &&
                                           sessionPublicationGate_.accepts(edgeGeneration);
            if (edgeStillAccepted) {
                v1FirmwareVersion_.store(0, std::memory_order_release);
                versionRequestStartedMs_ = 0;
            }
            connected_.store(edgeStillAccepted, std::memory_order_release);
            if (edgeStillAccepted && sessionOpenedCallback_) {
                sessionOpenedCallback_(edgeGeneration);
            }
        }
    }
    if (pendingDisconnectCleanup_) {
        SemaphoreGuard lock(bleMutex_, 0);
        if (lock.locked()) {
            pendingDisconnectCleanup_ = false;
            const int disconnectReason = pendingDisconnectReason_.exchange(0, std::memory_order_relaxed);
            Serial.printf("[BLE] Applying V1 disconnect reason=%d eventMs=%lu\n", disconnectReason,
                          static_cast<unsigned long>(lastV1ConnectionEventMs_.load(std::memory_order_relaxed)));
            const bool disconnectWasExpected = bleState_ == BLEState::QUIESCING;
            connected_.store(false, std::memory_order_relaxed);
            connectInProgress_ = false;
            connectStartMs_ = 0;
            connectedFollowupStep_ = ConnectedFollowupStep::NONE;
            v1FirmwareVersion_.store(0, std::memory_order_release);
            versionRequestStartedMs_ = 0;
            connectCompletedAtMs_.store(0, std::memory_order_relaxed);
            firstRxAfterConnectMs_.store(0, std::memory_order_relaxed);
            connectBurstStableLoopCount_ = 0;
            proxyClientConnected_ = false;
            verifyPushMatchEdgePending_.store(false, std::memory_order_relaxed);
            // A spontaneous V1 power-off starts a fresh reconnect cycle. A
            // callback caused by our own failure teardown must retain the
            // failure count so the hard-reset threshold still works.
            if (!disconnectWasExpected) {
                consecutiveConnectFailures_ = 0;
            }
            nextConnectAllowedMs_ = 0;
            shouldConnect_ = false;
            beginClientQuiesce();
        }
    }
    // Defer bond deletion so the BLE callback performs no NVS writes.
    if (pendingDeleteBond_ && !bleBondRecoveryPending()) {
        // Copy the address under the writer's guard so a second disconnect on
        // the NimBLE host task can't rewrite it mid-read.
        portENTER_CRITICAL(&pendingAddrMux);
        pendingDeleteBond_ = false;
        const NimBLEAddress addrToDelete = pendingDeleteBondAddr_;
        portEXIT_CRITICAL(&pendingAddrMux);
        if (NimBLEDevice::isBonded(addrToDelete)) {
            if (NimBLEDevice::deleteBond(addrToDelete)) {
                // After deletion, refresh the authoritative SD bond snapshot even
                // if its count is unchanged. Snapshot here; SD I/O stays on Core 0.
                schedulePostDeleteBondBackup(static_cast<uint32_t>(millis()));
            }
        }
    }
    if (pendingScanEndUpdate_) {
        SemaphoreGuard lock(bleMutex_, 0);
        if (lock.locked()) {
            pendingScanEndUpdate_ = false;
            if (pendingEndEpoch_.load()==currentHostEpoch() && pendingEndAttempt_.load()==activeScanAttempt_.load() && bleState_ == BLEState::SCANNING && !pendingScanTargetUpdate_.load(std::memory_order_acquire)) {
                setBLEState(BLEState::DISCONNECTED);
            }
        }
    }

    drainProxyCallbackEvents();

    if (pendingScanTargetUpdate_) {
        SemaphoreGuard lock(bleMutex_, 0);
        if (lock.locked()) {
            char addrCopy[sizeof(pendingScanTargetAddress_)] = {0};
            ScanToken observed{};
            char observedName[33]{};
            uint8_t addrTypeCopy = BLE_ADDR_PUBLIC;
            bool havePending = false;
            portENTER_CRITICAL(&pendingAddrMux);
            if (pendingScanTargetUpdate_) {
                pendingScanTargetUpdate_ = false;
                memcpy(addrCopy, pendingScanTargetAddress_, sizeof(pendingScanTargetAddress_));
                addrCopy[sizeof(addrCopy) - 1] = '\0';
                observed=pendingScanToken_;
                memcpy(observedName,pendingScanName_,sizeof(observedName));
                addrTypeCopy = pendingScanTargetAddressType_;
                havePending = true;
            }
            portEXIT_CRITICAL(&pendingAddrMux);
            if (havePending && bleState_ == BLEState::SCANNING && observed.controller == currentHostEpoch() && observed.attempt==activeScanAttempt_.load()) {
                connectGrant_=observed;
                deferLastV1Address(addrCopy,observedName);
                targetAddress_ = NimBLEAddress(std::string(addrCopy), addrTypeCopy);
                shouldConnect_ = true;
                scanStopRequestedMs_ = static_cast<uint32_t>(millis());
                setBLEState(BLEState::SCAN_STOPPING);
            } else if(havePending) {
                v1ClientGrant().abandon(observed);
            }
        }
    }
    if (pendingLastV1AddressValid_) {
        char addrCopy[sizeof(pendingLastV1Address_)] = {0};
        char nameCopy[sizeof(pendingLastV1Name_)] = {0};
        bool shouldWrite = false;
        bool shouldAdoptName = false;
        portENTER_CRITICAL(&pendingAddrMux);
        if (pendingLastV1AddressValid_) {
            pendingLastV1AddressValid_ = false;
            memcpy(addrCopy, pendingLastV1Address_, sizeof(pendingLastV1Address_));
            addrCopy[sizeof(addrCopy) - 1] = '\0';
            shouldWrite = true;
        }
        if (pendingLastV1NameValid_) {
            pendingLastV1NameValid_ = false;
            memcpy(nameCopy, pendingLastV1Name_, sizeof(pendingLastV1Name_));
            nameCopy[sizeof(nameCopy) - 1] = '\0';
            shouldAdoptName = true;
        }
        portEXIT_CRITICAL(&pendingAddrMux);
        if (shouldWrite) {
            settings.setLastV1Address(addrCopy);
        }
        if (shouldAdoptName) {
            adoptV1AdvertisedNameForProxy(nameCopy);
        }
    }
}

void V1BLEClient::drainCommandAndFollowupWork() {
    for (size_t i = 0; i < MAX_PHONE_CMDS_PER_LOOP; i++) {
        if (processPhoneCommandQueue() == 0) {
            break;
        }
    }
    if (connectedFollowupStep_ != ConnectedFollowupStep::NONE && isConnected()) {
        processConnectedFollowup();
    }
}

void V1BLEClient::arbitrateProxyRuntime(uint64_t now) {
    const bool holdProxyForAutoObd = obdBleArbitrationRequest_ == ObdBleArbitrationRequest::HOLD_PROXY_FOR_AUTO_OBD;
    const bool preemptProxyForManualScan =
        obdBleArbitrationRequest_ == ObdBleArbitrationRequest::PREEMPT_PROXY_FOR_MANUAL_SCAN;
    const bool suppressPassiveProxy = holdProxyForAutoObd || preemptProxyForManualScan;
    const bool proxyConnected = proxyRadioOccupied();
    const bool proxyAdvertisingActive = isProxyAdvertising();
    const bool drainOldName = proxyNameUpdatePending_ && (proxyAdvertisingActive || hostAdvertising_.pending());
    const bool proxyAdvertisingAllowed = proxyAdvertisingAllowed_ && isConnected() && proxyEnabled_ &&
                                         proxyServerInitialized_ && !suppressPassiveProxy && !drainOldName;
    hostAdvertising_.allow(proxyAdvertisingAllowed && !proxyConnected);
    const bool proxyKeepConnectionAllowed = proxyKeepConnectionAllowed_ && !preemptProxyForManualScan;

    // Re-enabling cannot revive a phone still attached after a refused
    // termination. Only retry that retired peer when new phones are allowed.
    const bool allowPhone = proxyKeepConnectionAllowed && proxyEnabled_;
    if (proxyConnected && (!allowPhone || !hasActiveProxyPhoneSession())) {
        serviceProxyDisconnects(now, allowPhone);
    } else {
        disconnectingPhones_ = {};
        nextProxyDisconnectCheckMs_ = 0;
    }

    if (!proxyAdvertisingAllowed) {
        clearProxyAdvertisingSchedule();
        if (proxyAdvertisingActive) {
            stopProxyRadioAdvertising(now);
        }
    } else if (!proxyConnected && !proxyAdvertisingActive && proxyAdvertisingStartMs_ == 0) {
        proxyAdvertisingStartMs_ = now + PROXY_STABILIZE_MS;
        Serial.printf("[BLE] Proxy advertising scheduled (%lums)\n",
                      static_cast<unsigned long>(PROXY_STABILIZE_MS));
    }

    if (proxyAdvertisingAllowed && !proxyConnected && proxyAdvertisingActive) {
        refreshProxyAdvertisingCadence(now);
    }

    if (proxyAdvertisingStartMs_ != 0) {
        if (now >= proxyAdvertisingStartMs_) {
            if (proxyAdvertisingAllowed && isConnected() && proxyEnabled_ && proxyServerInitialized_) {
                proxyAdvertisingStartMs_ = 0; // Clear pending flag
                startProxyAdvertising();
            } else {
                proxyAdvertisingStartMs_ = 0;
            }
        }
    }
}

void V1BLEClient::dispatchConnectionState(uint32_t now) {
    NimBLEScan* pScan = NimBLEDevice::getScan();

    // Boot readiness gate: keep state machine idle until setup opens the gate.
    if (!bootReadyFlag_) {
        return;
    }

    switch (bleState_) {
    case BLEState::DISCONNECTED: {
        if (discoveryTaskRunning_.load(std::memory_order_acquire)) {
            beginClientQuiesce();
            break;
        }

        if (!pScan->isScanning() && (now - lastScanStart_ >= RECONNECT_DELAY)) {
            // Results are cleared only by the next host acquisition.
            startV1Scan(*pScan, now);
        }
        break;
    }

    case BLEState::SCANNING: {
        bool wantConnect = false;
        {
            // HOT PATH: try-lock only, skip if busy
            SemaphoreGuard lock(bleMutex_, 0);
            if (lock.locked()) {
                wantConnect = shouldConnect_;
            }
        }

        if (wantConnect) {
            if (pScan->isScanning()) {
                requestV1ScanStop();
                scanStopRequestedMs_ = now;
                setBLEState(BLEState::SCAN_STOPPING);
            } else {
                scanStopRequestedMs_ = now;
                setBLEState(BLEState::SCAN_STOPPING);
            }
        }
        // Watchdog: if the scan ended but our onScanEnd never advanced the
        // state machine (missed or foreign scan-callback edge), force
        // recovery instead of wedging in SCANNING forever.
        if (!wantConnect && !pScan->isScanning() && !pendingScanTargetUpdate_.load(std::memory_order_acquire) &&
            (now - lastScanStart_) > (SCAN_DURATION + 5000u)) { // scan length + settle margin
            setBLEState(BLEState::DISCONNECTED);
        }
        break;
    }

    case BLEState::SCAN_STOPPING: {
        // Wait for scan to fully stop and radio to settle
        const uint32_t elapsed = now - scanStopRequestedMs_;

        if (pScan->isScanning()) {
            if (elapsed > 1000) { // Force stop if taking too long
                requestV1ScanStop();
            }
            return; // Wait more
        }

        if (!scanStopResultsCleared_ && elapsed > 100) { // Clear after brief delay
            // Results are cleared only by the next host acquisition.
            scanStopResultsCleared_ = true;
        }

        // Use longer settle on first scan after boot (radio is "cold")
        const uint32_t settleTime = firstScanAfterBoot_ ? SCAN_STOP_SETTLE_FRESH_MS : SCAN_STOP_SETTLE_MS;
        if (elapsed >= settleTime) {
            if (firstScanAfterBoot_) {
                Serial.println("[BLE] First scan settle complete (extended)");
                firstScanAfterBoot_ = false;
            }
            bool wantConnect = false;
            {
                // HOT PATH: try-lock only, skip if busy
                SemaphoreGuard lock(bleMutex_, 0);
                if (!lock.locked()) {
                    break; // The matched target is still waiting for this handoff.
                }
                wantConnect = shouldConnect_;
                shouldConnect_ = false;
            }

            if (wantConnect) {
                connectToServer(); // This will set state to CONNECTING
            } else {
                setBLEState(BLEState::DISCONNECTED);
            }
        }
        break;
    }

    case BLEState::CONNECTING: {
        if (nextConnectAllowedMs_ != 0 && static_cast<int32_t>(now - nextConnectAllowedMs_) < 0) {
            break;
        }

        // Initiate at most one async connect attempt per loop iteration.
        // startAsyncConnect() transitions to CONNECTING_WAIT on successful initiation.
        if (!asyncConnectPending_ && !asyncConnectSuccess_) {
            startAsyncConnect();
            if (bleState_ != BLEState::CONNECTING) {
                break;
            }
        }

        if (connectStartMs_ > 0 && (now - connectStartMs_) > 5000) {
            Serial.println("[BLE] Connect initiation stuck for 5s - resetting");
            connectInProgress_ = false;
            connectStartMs_ = 0;
            beginClientQuiesce();
        }
        break;
    }

    case BLEState::CONNECTING_WAIT: {
        processConnectingWait();
        break;
    }

    case BLEState::DISCOVERING: {
        processDiscovering();
        break;
    }

    case BLEState::SUBSCRIBING: {
        processSubscribing();
        break;
    }

    case BLEState::SUBSCRIBE_YIELD: {
        // Brief yield between subscribe steps to let loop() run
        processSubscribeYield();
        break;
    }

    case BLEState::CONNECTED: {
        if (!pClient_ || !pClient_->isConnected()) {
            connected_.store(false, std::memory_order_relaxed);
            connectInProgress_ = false;
            beginClientQuiesce();
        }
        break;
    }

    case BLEState::QUIESCING: {
        processClientQuiesce();
        break;
    }
    }
}

bool V1BLEClient::begin(StorageManager& storage, bool enableProxy, const char* proxyName) {
    bootScanWaiting_=false;
    delayedBootFailure_=false;
    if (!initBLE(storage, enableProxy, proxyName)) {
        return false;
    }
    pScanCallbacks_.reset(new ScanCallbacks(this));
    return startV1Scan(*NimBLEDevice::getScan(), static_cast<uint32_t>(millis()),true);
}

bool V1BLEClient::startV1Scan(NimBLEScan&,uint32_t now,bool boot) {
    lastScanStart_=now;
    if (!pScanCallbacks_) return false;
    if (!scanCommands_.submit(RadioOwner::V1,this,
        [](void* c,ScanToken token,void*,int){return static_cast<V1BLEClient*>(c)->startOnHost(token);})) {
        if (boot) bootScanWaiting_=true;
        return false;
    }
    if (!boot) return false; // Foreground process consumes the real outcome.
    for (unsigned ticks=0; ticks<=pdMS_TO_TICKS(250); ++ticks) {
        const auto result=scanCommands_.take();
        if (result==ScanCommands::Result::Started) {activeScanAttempt_.store(scanCommands_.attempt()); setBLEState(BLEState::SCANNING);return true;}
        if (result!=ScanCommands::Result::Pending) {
            bootScanWaiting_=!vendorStartRefused_.load();
            return false;
        }
        if (ticks!=pdMS_TO_TICKS(250)) vTaskDelay(1);
    }
    // The host can acknowledge this same request in process(). A backed-up
    // queue alone does not indicate a rejected controller scan.
    bootScanWaiting_=true;
    return false;
}
bool V1BLEClient::startOnHost(ScanToken token) {
    vendorStartRefused_.store(false);
    auto& scan=*NimBLEDevice::getScan();
    if (scan.isScanning() || !pScanCallbacks_->bindOnHost(token)) {
        return false;
    }
    scan.clearResults();
    // OBD shares this scanner. Restore the V1 profile before each attempt.
    // Request repeated reports so a later name or service can identify the peer.
    scan.setScanCallbacks(pScanCallbacks_.get(), /*wantDuplicates=*/true);
    scan.setActiveScan(true);
    scan.setInterval(160); // ms
    scan.setWindow(120);   // ms, 75% duty cycle
    scan.setMaxResults(0); // Deliver through callbacks without retaining results.
    if (!scan.start(SCAN_DURATION, false, false)) {
        vendorStartRefused_.store(true);
        discoveryHost().ended(token,false);
        return false;
    }
    return true;
}

void V1BLEClient::startScanning() {
    if (!isConnected() && bleState_ == BLEState::DISCONNECTED &&
        !discoveryTaskRunning_.load(std::memory_order_acquire)) {
        NimBLEScan* pScan = NimBLEDevice::getScan();
        if (!pScan->isScanning()) {
            // Results are cleared only by the next host acquisition.
            startV1Scan(*pScan, static_cast<uint32_t>(millis()));
        }
    }
}

bool V1BLEClient::isScanning() {
    NimBLEScan* pScan = NimBLEDevice::getScan();
    return pScan && pScan->isScanning();
}

NimBLEAddress V1BLEClient::getConnectedAddress() const {
    if (pClient_ && pClient_->isConnected()) {
        return pClient_->getPeerAddress();
    }
    return NimBLEAddress(); // Default constructor for empty address
}

void V1BLEClient::disconnect() {
    beginClientQuiesce();
}

void V1BLEClient::setBootReady(bool ready) {
    bootReadyFlag_ = ready;
}
