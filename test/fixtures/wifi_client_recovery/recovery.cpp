#include "owner.h"
#include <iostream>
#include <stdexcept>

SerialClass Serial;
WiFiClass WiFi;
unsigned long mockMillis = 0, mockMicros = 0;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void loseSavedConnection(WiFiManager& manager) {
    WiFi = WiFiClass{};
    manager.settings_.value.wifiStaSlots[0].ssid = "Saved";
    manager.station_.selectSessionMode(true);
    mockMillis = 500;
    manager.checkWifiClientStatus();
    manager.settings_.markCalls = 0;
    mockMillis = 1000;
    WiFi.lost();
    manager.runOwnerPass();
    require(manager.station_.retryAt() == 6000, "link loss must schedule the real retry");
}

void requireRecovered(const WiFiManager& manager) {
    require(manager.station_.clientState() == WIFI_CLIENT_CONNECTED, "app must be connected");
    require(manager.station_.connectedSlot() == 0, "saved slot must be reconciled");
    require(WiFi.physicalConnected && WiFi.radioMode == WIFI_AP_STA, "reconciliation removed the recovered STA");
    require(WiFi.apOnlyTransitions == 0 && WiFi.disconnects == 0, "reconciliation must not tear down STA");
    require(manager.station_.retryAt() == 0, "recovered link must not retain a retry");
    require(manager.settings_.markCalls == 1, "physical reconciliation must advance recency exactly once");
    require(manager.settings_.markedIndex == 0, "physical reconciliation advanced the wrong saved slot");
}

void reconnectAtScanBoundary(bool sharedUi, bool delayedStatus) {
    WiFiManager manager{};
    loseSavedConnection(manager);
    WiFi.publishStopImmediately = !delayedStatus;
    // GOT_IP arrives after the owner's DISCONNECTED snapshot but before scan
    // start. This is a supported background scan of an already connected STA.
    WiFi.beforeScan = []() {
        require(WiFi.status() == WL_DISCONNECTED, "event must follow the disconnected snapshot");
        WiFi.restored();
    };
    mockMillis = 6000;
    manager.runOwnerPass();
    require(WiFi.startedScanConnected && manager.wifiScanOwner_.isRunning(), "background scan must be active");
    if (sharedUi) {
        WifiScanResultOwner::Driver driver;
        driver.runningStatus = WIFI_SCAN_RUNNING;
        require(manager.wifiScanOwner_.request(WifiScanConsumer::UI, driver) ==
                    WifiScanResultOwner::RequestResult::JOINED, "UI must share the existing scan");
    }

    mockMillis = 6050;
    manager.runOwnerPass();
    require(WiFi.scanStatusReads == 2, "both real maintenance harvest passes must precede reconciliation");
    requireRecovered(manager);
    require(!manager.wifiScanOwner_.isPending(WifiScanConsumer::MAINTENANCE), "obsolete maintenance consumer retained");
    require(WiFi.scanAborts == (sharedUi ? 0 : 1), "only the last consumer may abort the scan");
    require(manager.wifiScanOwner_.isRunning() == sharedUi, "shared UI scan lifetime changed");

    if (sharedUi) WiFi.scanState = 1;
    mockMillis = 6100;
    manager.runOwnerPass();
    requireRecovered(manager);
    if (sharedUi) {
        require(manager.wifiScanOwner_.hasSnapshot(WifiScanConsumer::UI), "UI lost completed results");
        const auto snapshot = manager.wifiScanOwner_.copySnapshot(WifiScanConsumer::UI);
        require(snapshot.size() == 1 && snapshot[0].ssid == "Saved", "UI snapshot changed");
    }
}

void noActiveScan() {
    WiFiManager manager{};
    loseSavedConnection(manager);
    WiFi.restored();
    mockMillis = 5900;
    manager.runOwnerPass();
    mockMillis = 6050;
    manager.runOwnerPass();
    requireRecovered(manager);
    require(WiFi.scans == 0 && WiFi.scanAborts == 0, "early recovery must not start a scan");
}

void scanCompletedBeforeHarvest() {
    WiFiManager manager{};
    loseSavedConnection(manager);
    WiFi.beforeScan = []() { WiFi.restored(); };
    mockMillis = 6000;
    manager.runOwnerPass();
    WiFi.scanState = 1;
    mockMillis = 6050;
    manager.runOwnerPass();
    // This control reaches candidate queuing instead of reconciliation. It does
    // not claim anything about the subsequent explicit WiFi.begin() sequence.
    require(manager.station_.clientState() == WIFI_CLIENT_CONNECTING, "completed scan must queue its candidate");
    require(WiFi.physicalConnected && WiFi.apOnlyTransitions == 0, "completed scan control removed STA");
    require(WiFi.scanAborts == 0, "completed scan must not be aborted");
}

void startConnectingCandidate(WiFiManager& manager) {
    loseSavedConnection(manager);
    mockMillis = 6000;
    manager.runOwnerPass();
    WiFi.scanState = 1;
    mockMillis = 6050;
    manager.runOwnerPass();
    require(manager.station_.clientState() == WIFI_CLIENT_CONNECTING, "candidate must be connecting");
    mockMillis = 6060;
    manager.runOwnerPass();
    require(WiFi.begins == 1, "candidate must reach the real staged begin");
}

void savedTestCommitsBeforeReplacingCandidate() {
    WiFiManager manager{};
    startConnectingCandidate(manager);
    manager.settings_.value.wifiStaSlots[1].ssid = "Other";
    using Status = WifiClientApiService::SlotActionStatus;
    manager.settings_.enabledWriteSucceeds = false;
    stationEffects.clear();
    require(manager.testSavedNetwork({1, "Other"}) == Status::Failed, "failed enable admitted a test");
    require(manager.station_.pendingSlot() == 0 && WiFi.disconnects == 0, "failed save displaced the candidate");
    require(stationEffects == std::vector<std::string>{"password:1", "enabled:1"}, "failed save touched the radio");

    manager.settings_.enabledWriteSucceeds = true;
    stationEffects.clear();
    require(manager.testSavedNetwork({1, "Other"}) == Status::Success, "saved slot test admission");
    require(stationEffects.size() > 1 && stationEffects[1] == "enabled:1" && WiFi.disconnects == 1, "enable must precede cancellation");
    require(manager.station_.pendingSlot() == 1, "saved test must replace the old attempt");
}

void cancelConnectingCandidate() {
    WiFiManager manager{};
    startConnectingCandidate(manager);
    manager.station_.cancelMaintenanceAutoConnect(manager.stationEnvironment(), "cancel");
    require(WiFi.disconnects == 1 && !WiFi.physicalConnected, "explicit cancellation must disconnect its candidate");
    require(manager.station_.clientState() == WIFI_CLIENT_DISCONNECTED, "cancelled candidate must not claim connected");
    require(manager.station_.pendingSlot() == -1, "cancelled candidate retained credentials");
    require(WiFi.radioMode == WIFI_AP, "unneeded STA must still be retired after explicit cancellation");
}

void explicitDisconnectUntilUserRequest(bool savedTest) {
    WiFiManager manager{};
    loseSavedConnection(manager);
    WiFi.restored();
    mockMillis = 5900;
    manager.runOwnerPass();
    manager.disconnectFromNetwork();
    WiFi.restored();
    mockMillis = 5950;
    manager.runOwnerPass();
    require(!WiFi.physicalConnected && WiFi.disconnects == 2, "explicit disconnect must reject late framework recovery");
    require(manager.station_.clientState() == WIFI_CLIENT_DISCONNECTED, "suppressed reconnect must remain disconnected");
    require(manager.station_.retryAt() == 0, "explicit disconnect must not schedule automatic retry");

    if (savedTest) {
        require(manager.testSavedNetwork({0, "Saved"}) == WifiClientApiService::SlotActionStatus::Success,
                "saved test after disconnect");
        for (int step = 0; step < 6 && !WiFi.begins; ++step) {
            mockMillis += 100;
            manager.station_.processWifiClientConnectPhase(manager.stationEnvironment());
        }
        require(WiFi.begins == 1, "saved test must start association");
    } else {
        require(manager.enableWifiClientFromSavedCredentials(), "enable after disconnect");
    }
    WiFi.restored();
    manager.checkWifiClientStatus();
    require(manager.station_.connectedSlot() == 0 && WiFi.physicalConnected, "user request must allow reconnect");
}

void successWithoutPendingSlotAdvancesResolvedSlotOnce(bool persistUnchangedCredentials) {
    WiFiManager manager{};
    WiFi = WiFiClass{};
    manager.settings_.value.wifiStaSlots[0].ssid = "Saved";
    manager.settings_.value.wifiStaSlots[0].label = "Saved";
    manager.settings_.value.wifiStaSlots[0].priority = 0;
    mockMillis = 1000;
    require(manager.connectToNetwork("Saved", "password", persistUnchangedCredentials), "direct attempt admission");
    manager.station_.processWifiClientConnectPhase(manager.stationEnvironment());
    mockMillis = 1010;
    manager.station_.processWifiClientConnectPhase(manager.stationEnvironment());
    WiFi.restored();

    manager.checkWifiClientStatus();

    require(manager.station_.connectedSlot() == 0, "direct success must resolve the configured slot by SSID");
    require(manager.settings_.markCalls == 1, "direct success must advance recency exactly once");
    require(manager.settings_.markedIndex == 0, "direct success advanced the wrong slot");
    require(manager.settings_.credentialWrites == 0, "recency resolution must not rewrite unchanged credentials");
    require(manager.station_.pendingSlot() == -1,
            "direct success must clear pending connection state");
}

void startSecondCandidate(WiFiManager& manager, wl_status_t firstFailure) {
    WiFi = WiFiClass{};
    WiFi.lost();
    WiFi.scanSsids = {"Missing", "Working"};
    manager.settings_.value.wifiStaSlots[0].ssid = "Missing";
    manager.settings_.value.wifiStaSlots[0].priority = 0;
    manager.settings_.value.wifiStaSlots[1].ssid = "Working";
    manager.settings_.value.wifiStaSlots[1].priority = 1;
    manager.station_.selectSessionMode(true);
    mockMillis = 1000;
    require(manager.station_.beginMaintenanceAutoConnectScan(manager.stationEnvironment(), false), "candidate scan must start");
    WiFi.scanState = 2;
    manager.runOwnerPass();
    mockMillis = 1010;
    manager.runOwnerPass();
    require(WiFi.lastBeginSsid == "Missing", "first candidate must start");

    mockMillis = 2000;
    WiFi.failure("Missing", firstFailure);
    manager.runOwnerPass();
    require(manager.station_.pendingSlot() == 1 && manager.station_.pendingSsid() == "Working",
            "fresh first failure must expose the second candidate as the pending network");
    mockMillis = 2010;
    manager.runOwnerPass();
    mockMillis = 2020;
    manager.runOwnerPass();
    require(WiFi.begins == 2 && WiFi.lastBeginSsid == "Working", "second candidate must start");
    require(WiFi.cachedStatus == firstFailure, "begin must retain the framework's cached prior failure");
}

void candidateRetry(wl_status_t firstFailure, bool associationBeforePoll, bool latePriorFailure) {
    WiFiManager manager{};
    startSecondCandidate(manager, firstFailure);
    if (latePriorFailure) WiFi.failure("Missing", firstFailure);
    if (associationBeforePoll) WiFi.cachedStatus = WL_IDLE_STATUS;
    mockMillis = 2050;
    manager.runOwnerPass();
    require(manager.station_.clientState() == WIFI_CLIENT_CONNECTING,
            "the prior candidate's cached status or late event must not fail the new attempt");
    require(WiFi.radioMode == WIFI_AP_STA && WiFi.apOnlyTransitions == 0 && WiFi.disconnects == 0,
            "candidate retry must preserve the AP and STA radio");
    mockMillis = 2100;
    WiFi.restored();
    manager.runOwnerPass();
    require(manager.station_.clientState() == WIFI_CLIENT_CONNECTED && manager.station_.connectedSlot() == 1,
            "second candidate must connect after its own GOT_IP");
    require(manager.settings_.markCalls == 1 && manager.settings_.markedIndex == 1,
            "only the successful candidate may advance recency");
}

void secondCandidateFailure(wl_status_t secondFailure, bool duringBegin) {
    WiFiManager manager{};
    if (duringBegin) {
        // Install once the second candidate is armed, before its first poll.
        startSecondCandidate(manager, secondFailure);
        // Retrying the same SSID must also clear evidence from the old attempt.
        require(manager.connectToNetwork("Working", "", false, 1, true), "retry must queue");
        WiFi.duringBegin = [secondFailure]() { WiFi.failure("Working", secondFailure); };
        mockMillis = 2030;
        manager.runOwnerPass();
        mockMillis = 2040;
        manager.runOwnerPass();
    } else {
        startSecondCandidate(manager, secondFailure);
        WiFi.failure("Working", secondFailure);
    }
    mockMillis = 2050;
    manager.runOwnerPass();
    require(manager.station_.retryAt() != 0,
            "fresh second-candidate failure must finish promptly even when cached status did not change");
    require(WiFi.radioMode == WIFI_AP && manager.settings_.markCalls == 0,
            "all failed candidates must release STA without marking any slot connected");
}

void synchronousStartFailure(bool beginFailure) {
    WiFiManager manager{};
    WiFi = WiFiClass{};
    WiFi.lost();
    WiFi.cachedStatus = WL_CONNECT_FAILED;
    WiFi.staBeginSucceeds = !beginFailure;
    WiFi.staConnectSucceeds = beginFailure;
    mockMillis = 1000;
    require(manager.connectToNetwork("Working", "", false), "manual candidate must queue");
    manager.runOwnerPass();
    mockMillis = 1010;
    manager.runOwnerPass();
    mockMillis = 1050;
    manager.runOwnerPass();
    require(manager.station_.clientState() == WIFI_CLIENT_FAILED,
            "synchronous driver rejection must fail promptly without an asynchronous event");
    require(manager.settings_.markCalls == 0, "start failure must not mark a connection");
}

void unreportedCandidateFailureTimesOut() {
    WiFiManager manager{};
    startSecondCandidate(manager, WL_NO_SSID_AVAIL);
    mockMillis = 17000;
    manager.runOwnerPass();
    require(manager.station_.clientState() == WIFI_CLIENT_CONNECTING, "old status must not shorten connection timeout");
    mockMillis = 17100;
    manager.runOwnerPass();
    require(manager.station_.retryAt() != 0,
            "missing events must still hit the bounded connection timeout");
    require(WiFi.radioMode == WIFI_AP && manager.settings_.markCalls == 0,
            "timed-out candidate must release STA without claiming success");
}

void transientCandidateDisconnect(wl_status_t firstFailure, uint8_t reason, bool preservesStatus) {
    WiFiManager manager{};
    startSecondCandidate(manager, firstFailure);
    if (!preservesStatus) WiFi.cachedStatus = WL_DISCONNECTED;
    WiFi.emitDisconnected("Working", reason);
    mockMillis = 2050;
    manager.runOwnerPass();
    require(manager.station_.clientState() == WIFI_CLIENT_CONNECTING,
            "a transient disconnect must not inherit the preceding candidate's terminal status");
    require(WiFi.radioMode == WIFI_AP_STA && manager.settings_.markCalls == 0,
            "transient retries must retain STA without marking a successful connection");
    mockMillis = 2100;
    WiFi.restored();
    manager.runOwnerPass();
    require(manager.station_.clientState() == WIFI_CLIENT_CONNECTED && manager.station_.connectedSlot() == 1,
            "candidate must remain eligible to connect after the framework retry");
    require(manager.settings_.markCalls == 1 && manager.settings_.markedIndex == 1,
            "the successful retry must advance only its own recency");
}

void recoverSettingsAfterApOnlyBoot(bool enabled, bool hasSlot, bool manualDisconnect,
                                   bool publishRevision = true) {
    WiFiManager manager{};
    WiFi = WiFiClass{};
    WiFi.lost();
    WiFi.radioMode = WIFI_OFF;
    manager.settings_.value.wifiClientEnabled = false;
    manager.settings_.value.wifiClientSSID = "";
    manager.settings_.pendingRecovery = true;
    mockMillis = 100;
    require(manager.startSetupMode(), "confirmed AP must remain available during station-only recovery");
    require(manager.station_.clientState() == WIFI_CLIENT_DISABLED, "provisional client must be disabled");
    if (manualDisconnect) manager.disconnectFromNetwork();
    manager.settings_.value.wifiClientEnabled = enabled;
    if (hasSlot) {
        manager.settings_.value.wifiStaSlots[0].ssid = "Saved";
        manager.settings_.value.wifiClientSSID = "Saved";
    }
    manager.settings_.pendingRecovery = false;
    if (publishRevision) ++manager.settings_.recoveredRevision;
    mockMillis = 1000;
    manager.runOwnerPass();
    mockMillis = 1050;
    manager.runOwnerPass();
    const bool shouldJoin = enabled && hasSlot && !manualDisconnect;
    require(WiFi.scans == (shouldJoin ? 1 : 0), "recovered autojoin eligibility mismatch");
    if (!shouldJoin) {
        for (mockMillis = 1100; mockMillis < 60000; mockMillis += 50) manager.runOwnerPass();
        require(WiFi.scans == 0 && WiFi.begins == 0, "ineligible recovery must not start STA later");
        return;
    }
    // A second recovered snapshot must not restart or cancel a live scan.
    ++manager.settings_.recoveredRevision;
    mockMillis = 1100;
    manager.runOwnerPass();
    require(WiFi.scans == 1 && WiFi.scanAborts == 0, "recovery restarted the active scan");
    WiFi.scanState = 1;
    mockMillis = 1150;
    manager.runOwnerPass();
    mockMillis = 1200;
    manager.runOwnerPass();
    require(WiFi.begins == 1, "recovered network must reach the actual staged connect");
    WiFi.restored();
    mockMillis = 1250;
    manager.runOwnerPass();
    require(manager.station_.clientState() == WIFI_CLIENT_CONNECTED && manager.station_.connectedSlot() == 0,
            "recovered network must connect without reboot or user action");
    ++manager.settings_.recoveredRevision;
    mockMillis = 1300;
    manager.runOwnerPass();
    require(WiFi.begins == 1 && WiFi.scans == 1 && WiFi.disconnects == 0,
            "later recovered snapshot must preserve the working connection");
}

void checkMaintenanceApAdmission() {
    WiFiManager manager{};
    WiFi = WiFiClass{};
    WiFi.radioMode = WIFI_OFF;
    WiFi.lost();
    manager.settings_.apSettingsReady = false;
    stationEffects.clear();
    for (int attempt = 0; attempt < 3; ++attempt)
        require(!manager.startSetupMode(), "unconfirmed settings started setup");
    require(stationEffects.empty() && WiFi.apConfigs == 0 && WiFi.apStarts == 0 &&
            manager.server_.starts == 0, "startup touched the radio or listener before settings recovered");

    auto& settings = manager.settings_.value;
    settings.apSSID = "Owner";
    settings.apPassword = "fixture-owner";
    manager.settings_.apSettingsReady = true;
    ++manager.settings_.recoveredRevision;
    require(manager.startSetupMode() && manager.server_.listening, "recovery did not start setup");
    require(WiFi.apStarts == 1 && manager.server_.starts == 1 &&
            !std::memcmp(WiFi.activeAp.ap.ssid, "Owner", 5) &&
            !std::strcmp(reinterpret_cast<const char*>(WiFi.activeAp.ap.password), "fixture-owner"),
            "recovery configured the wrong credentials");

    ++manager.settings_.recoveredRevision;
    require(manager.startSetupMode() && WiFi.apStarts == 1, "unchanged authority interrupted service");
    settings.apPassword = "recovered-owner";
    ++manager.settings_.recoveredRevision;
    manager.runOwnerPass();
    require(!manager.server_.listening && WiFi.radioMode == WIFI_OFF, "active listener retained replaced credentials");
    require(manager.startSetupMode() && WiFi.apStarts == 2 && manager.server_.starts == 2 &&
            !std::strcmp(reinterpret_cast<const char*>(WiFi.activeAp.ap.password), "recovered-owner"),
            "active setup did not adopt recovered credentials");

    manager.settings_.apSettingsReady = false;
    require(!manager.startSetupMode() && !manager.server_.listening && WiFi.radioMode == WIFI_OFF,
            "active service remained reachable after losing authority");
    manager.setupModeState_ = WiFiManager::SETUP_MODE_STOPPING;
    require(!manager.startSetupMode() && WiFi.apStarts == 2, "pending stop restarted without credentials");

    manager.setupModeState_ = WiFiManager::SETUP_MODE_AP_ON;
    manager.apInterfaceEnabled_ = false;
    manager.server_.listening = true;
    require(!manager.startSetupMode() && !manager.server_.listening && WiFi.apStarts == 2,
            "retired interface restarted without credentials");

    WiFiManager fresh{};
    WiFi = WiFiClass{};
    require(fresh.startSetupMode() && fresh.server_.starts == 1 && WiFi.apStarts == 1 &&
            !std::strcmp(reinterpret_cast<const char*>(WiFi.activeAp.ap.password), "setupv1simple"),
            "confirmed fresh installation lost setup");
    fresh.apInterfaceEnabled_ = false;
    WiFi.radioMode = WIFI_STA;
    stationEffects.clear();
    require(fresh.startSetupMode(), "authorized AP re-enable failed");
    const std::vector<std::string> expected{"http:stop", "mode:2", "ap:configure", "ap:resetStations", "http:begin"};
    require(stationEffects == expected, "listener must stay closed until previous AP associations are gone");

    fresh.apInterfaceEnabled_ = false;
    WiFi.resetApStationsSucceeds = false;
    require(!fresh.startSetupMode() && !fresh.server_.listening && WiFi.radioMode == WIFI_OFF,
            "failed AP session reset left a listener on the retired interface");
}

void loadedSettingsStartOnlyOneScan() {
    WiFiManager manager{};
    WiFi = WiFiClass{};
    WiFi.lost();
    WiFi.radioMode = WIFI_OFF;
    manager.settings_.value.wifiStaSlots[0].ssid = "Saved";
    manager.settings_.recoveredRevision = 1;
    mockMillis = 100;
    require(manager.startSetupMode(), "loaded startup failed");
    require(WiFi.scans == 1, "loaded startup must start a scan");
    mockMillis = 1000;
    manager.runOwnerPass();
    require(WiFi.scans == 1 && WiFi.scanAborts == 0, "revision must not duplicate startup autoconnect");
}

void switchFromExistingLink(bool automatic, bool sameSsid, int outcome) {
    WiFiManager manager{};
    WiFi = WiFiClass{};
    manager.settings_.value.wifiStaSlots[0].ssid = "Saved";
    manager.settings_.value.wifiStaSlots[1].ssid = "Working";
    manager.station_.selectSessionMode(true);
    mockMillis = 500;
    manager.checkWifiClientStatus();
    manager.settings_.markCalls = 0;
    const int targetSlot = sameSsid ? 0 : 1;
    const String target = sameSsid ? "Saved" : "Working";
    mockMillis = 1000;
    if (automatic) {
        // The old connection returns between a disconnected snapshot and
        // candidate admission. Exercise the actual scan/candidate owners.
        manager.station_.selectSessionMode(true);
        WiFi.scanSsids = {target};
        require(manager.station_.beginMaintenanceAutoConnectScan(manager.stationEnvironment(), false), "scan admission");
        WiFi.scanState = 1;
        manager.station_.processMaintenanceAutoConnect(manager.stationEnvironment());
    } else {
        require(manager.testSavedNetwork({static_cast<size_t>(targetSlot), target}) ==
                    WifiClientApiService::SlotActionStatus::Success,
                "saved-network test admission");
    }
    WiFi.staBeginSucceeds = outcome != 0;
    WiFi.staConnectSucceeds = outcome != 1;
    manager.station_.processWifiClientConnectPhase(manager.stationEnvironment());
    mockMillis = 1010;
    manager.station_.processWifiClientConnectPhase(manager.stationEnvironment());
    require(WiFi.begins == (outcome == 0 ? 0 : 1), "actual start owner must run");
    if (outcome == 2) {
        // A terminal attempt event is authoritative even if an old cached
        // connected value is published again before the owner polls.
        WiFi.failure(target, WL_CONNECT_FAILED);
        WiFi.physicalConnected = true;
        WiFi.cachedStatus = WL_CONNECTED;
    } else if (outcome == 3 && sameSsid) {
        // The driver accepted a reconnect but has not associated yet. The old
        // status alone must not pass even when testing the same network.
        WiFi.physicalConnected = false;
    } else if (outcome == 4) {
        WiFi.restored();
    }
    mockMillis = 1050;
    manager.checkWifiClientStatus();
    if (outcome < 3) {
        require(manager.station_.clientState() != WIFI_CLIENT_CONNECTED, "failed attempt accepted an old connection");
        require(manager.station_.connectedSlot() == -1 && manager.settings_.markCalls == 0,
                "failed attempt published target slot or recency");
        // Later physical reconciliation may legitimately publish the actual
        // old network, but must never claim a switch to the failed target.
        mockMillis = 1100;
        manager.checkWifiClientStatus();
        if (!sameSsid) require(manager.station_.connectedSlot() != 1, "later poll misattributed old connection");
    } else if (outcome == 3) {
        require(manager.station_.clientState() == WIFI_CLIENT_CONNECTING, "old status/SSID completed the pending attempt");
        require(manager.settings_.markCalls == 0, "old status advanced recency");
        mockMillis = 1100;
        WiFi.restored();
        manager.checkWifiClientStatus();
        require(manager.station_.clientState() == WIFI_CLIENT_CONNECTED && manager.station_.connectedSlot() == targetSlot,
                "fresh target association must finish the attempt");
        require(manager.settings_.markCalls == 1 && manager.settings_.markedIndex == static_cast<size_t>(targetSlot),
                "only fresh target association advances recency");
    } else {
        require(manager.station_.clientState() == WIFI_CLIENT_CONNECTED && manager.station_.connectedSlot() == targetSlot,
                "successful target switch rejected");
        require(manager.settings_.markCalls == 1 && manager.settings_.markedIndex == static_cast<size_t>(targetSlot),
                "successful target switch must advance its recency exactly once");
        manager.checkWifiClientStatus();
        require(manager.settings_.markCalls == 1, "connected poll duplicated recency");
    }
    require(manager.settings_.credentialWrites == 0, "saved-network test must not rewrite credentials");
}

#include "contract_cases.h"

void unavailableSavedCredentialNeverStartsAssociation() {
    WiFiManager manager{};
    WiFi = WiFiClass{};
    manager.settings_.value.wifiStaSlots[0].ssid = "Saved";
    manager.settings_.passwordUnavailable = true;
    require(manager.testSavedNetwork({0, "Saved"}) == WifiClientApiService::SlotActionStatus::Failed,
            "manual Test must defer while password authority is unresolved");

    manager.station_.selectSessionMode(true);
    WiFi.scanSsids = {"Saved"};
    require(manager.station_.beginMaintenanceAutoConnectScan(manager.stationEnvironment(), false), "scan admission");
    WiFi.scanState = 1;
    manager.station_.processMaintenanceAutoConnect(manager.stationEnvironment());
    manager.station_.processWifiClientConnectPhase(manager.stationEnvironment());
    require(WiFi.begins == 0, "auto-connect must not try an unavailable password as an open network");
}

void lowDmaCooldownExpiresAcrossDormantUptime() {
    WiFiManager manager{};
    const int64_t millisWrap = 1LL << 32;
    const int64_t startUs = (millisWrap - 30000) * 1000;
    manager.fixtureUptimeUs = startUs;
    require(manager.canStartSetupMode(nullptr, nullptr), "healthy memory should admit setup before cooldown");
    require(manager.stopSetupModeImmediate(true), "emergency stop should succeed");
    require(manager.lowDmaCooldownRemainingMs() == 30000, "cooldown lost when its deadline crosses millis wrap");
    require(!manager.canStartSetupMode(nullptr, nullptr), "setup admitted before cooldown expiry");
    manager.fixtureUptimeUs += 29999999;
    require(manager.lowDmaCooldownRemainingMs() == 1, "final partial millisecond must retain cooldown");
    ++manager.fixtureUptimeUs;
    require(manager.canStartSetupMode(nullptr, nullptr), "setup should start at exact expiry");
    for (const int64_t dormantMs : {millisWrap / 2 + 1, millisWrap, 3 * millisWrap + 100}) {
        manager.fixtureUptimeUs = startUs + 30000000 + dormantMs * 1000;
        require(manager.lowDmaCooldownRemainingMs() == 0 && manager.canStartSetupMode(nullptr, nullptr),
                "a dormant expired cooldown blocked setup");
    }
    WiFi = WiFiClass{};
    manager.maintenanceBootMode_ = false;
    manager.apInterfaceEnabled_ = true;
    manager.setupModeState_ = WiFiManager::SETUP_MODE_AP_ON;
    const auto healthyFree = g_mock_heap_caps_free_size;
    const auto healthyBlock = g_mock_heap_caps_largest_block;
    g_mock_heap_caps_free_size = g_mock_heap_caps_largest_block = 4000;
    mockMillis = 100;
    manager.runHeapGuard();
    mockMillis += 1500;
    manager.runHeapGuard();
    g_mock_heap_caps_free_size = healthyFree;
    g_mock_heap_caps_largest_block = healthyBlock;
    require(WiFi.getMode() == WIFI_STA && !manager.apInterfaceEnabled_, "low memory must retire AP and keep station");
    require(!manager.canStartSetupMode(nullptr, nullptr) && manager.lowDmaCooldownRemainingMs() == 30000,
            "retiring only the AP must also rearm the full cooldown at long uptime");
    manager.fixtureUptimeUs = 0;
}

void sustainedFragmentation(uint32_t start, bool rejectDrop) {
    WiFi = WiFiClass{};
    WiFi.rejectApDrop = rejectDrop;
    WiFiManager manager{};
    manager.maintenanceBootMode_ = false;
    manager.apInterfaceEnabled_ = true;
    manager.setupModeState_ = WiFiManager::SETUP_MODE_AP_ON;
    manager.server_.listening = true;
    const auto healthy = g_mock_heap_caps_largest_block;
    // Recovered pressure must not count toward the next grace period.
    mockMillis = start - 2000u;
    g_mock_heap_caps_largest_block = 4000;
    manager.runHeapGuard();
    mockMillis = start - 1000u;
    g_mock_heap_caps_largest_block = healthy;
    manager.runHeapGuard();
    g_mock_heap_caps_largest_block = 4000;
    bool premature = false;
    for (uint32_t elapsed : {0u, 1u, 1499u, 1500u}) {
        mockMillis = static_cast<uint32_t>(start + elapsed);
        manager.runHeapGuard();
        if (elapsed < 1500 && WiFi.getMode() != WIFI_AP_STA) premature = true;
    }
    g_mock_heap_caps_largest_block = healthy;
    require(!premature, "premature low-memory stop");
    require(WiFi.getMode() == (rejectDrop ? WIFI_OFF : WIFI_STA),
            "sustained fragmentation left the AP powered after its deadline");
    require(!manager.apInterfaceEnabled_, "AP still advertised");
    require(manager.server_.listening == !rejectDrop, "listener does not match surviving radio");
    require(manager.lowDmaCooldownRemainingMs() == 30000, "missing low-memory cooldown");
    WiFi = WiFiClass{};
}

int main() {
    int failures = 0;
    const auto run = [&failures](const char* name, void (*test)()) {
        try {
            test();
            std::cout << name << ": PASS\n";
        } catch (const std::exception& error) {
            ++failures;
            std::cout << name << ": FAIL: " << error.what() << '\n';
        }
    };
    run("pending_station_test_survives_label_edit", pendingTestSurvivesNetworkLabelEdit);
    run("active_station_survives_label_only_edit", []{ metadataEditKeepsStation(true, false); });
    run("active_station_survives_priority_only_edit", []{ metadataEditKeepsStation(false, true); });
    run("active_station_survives_unchanged_save", []{ metadataEditKeepsStation(false, false); });
    run("unavailable_saved_credential_defers_manual_and_auto_connect", unavailableSavedCredentialNeverStartsAssociation);
    run("heap_pressure_start_zero", [] { sustainedFragmentation(0, false); });
    run("heap_pressure_wrap", [] { sustainedFragmentation(UINT32_MAX - 500, false); });
    run("heap_pressure_radio_refusal", [] { sustainedFragmentation(100, true); });
    run("low_dma_cooldown_expires_across_dormant_uptime", lowDmaCooldownExpiresAcrossDormantUptime);
    run("sole_scan_consumer", []() { reconnectAtScanBoundary(false, false); });
    run("sole_scan_delayed_framework_status", []() { reconnectAtScanBoundary(false, true); });
    run("shared_ui_scan", []() { reconnectAtScanBoundary(true, false); });
    run("shared_ui_delayed_framework_status", []() { reconnectAtScanBoundary(true, true); });
    run("no_active_scan", noActiveScan);
    run("completed_scan_before_harvest", scanCompletedBeforeHarvest);
    run("explicit_connecting_candidate_cancel", cancelConnectingCandidate);
    run("explicit_disconnect_then_enable", [] { explicitDisconnectUntilUserRequest(false); });
    run("explicit_disconnect_then_test", [] { explicitDisconnectUntilUserRequest(true); });
    run("saved_test_commit_order", savedTestCommitsBeforeReplacingCandidate);
    run("direct_success_without_pending_slot", []() { successWithoutPendingSlotAdvancesResolvedSlotOnce(true); });
    run("reconnect_success_without_pending_slot", []() { successWithoutPendingSlotAdvancesResolvedSlotOnce(false); });
    run("prior_no_ssid_delayed_association", []() { candidateRetry(WL_NO_SSID_AVAIL, false, false); });
    run("prior_connect_failed_delayed_association", []() { candidateRetry(WL_CONNECT_FAILED, false, false); });
    run("prior_no_ssid_fast_association", []() { candidateRetry(WL_NO_SSID_AVAIL, true, false); });
    run("prior_connect_failed_fast_association", []() { candidateRetry(WL_CONNECT_FAILED, true, false); });
    run("prior_no_ssid_late_event", []() { candidateRetry(WL_NO_SSID_AVAIL, false, true); });
    run("prior_connect_failed_late_event", []() { candidateRetry(WL_CONNECT_FAILED, false, true); });
    run("fresh_same_no_ssid_failure", []() { secondCandidateFailure(WL_NO_SSID_AVAIL, false); });
    run("fresh_same_connect_failure", []() { secondCandidateFailure(WL_CONNECT_FAILED, false); });
    run("immediate_async_no_ssid_failure", []() { secondCandidateFailure(WL_NO_SSID_AVAIL, true); });
    run("immediate_async_connect_failure", []() { secondCandidateFailure(WL_CONNECT_FAILED, true); });
    run("synchronous_sta_start_failure", []() { synchronousStartFailure(true); });
    run("synchronous_sta_connect_failure", []() { synchronousStartFailure(false); });
    run("unreported_failure_timeout", unreportedCandidateFailureTimesOut);
    run("auth_expire_after_no_ssid", []() { transientCandidateDisconnect(WL_NO_SSID_AVAIL, WIFI_REASON_AUTH_EXPIRE, true); });
    run("auth_expire_after_connect_failed", []() { transientCandidateDisconnect(WL_CONNECT_FAILED, WIFI_REASON_AUTH_EXPIRE, true); });
    run("initial_auth_retry", []() { transientCandidateDisconnect(WL_NO_SSID_AVAIL, WIFI_REASON_AUTH_FAIL, false); });
    run("association_retry", []() { transientCandidateDisconnect(WL_CONNECT_FAILED, WIFI_REASON_ASSOC_FAIL, false); });
    run("voluntary_disconnect_event", []() { transientCandidateDisconnect(WL_CONNECT_FAILED, WIFI_REASON_ASSOC_LEAVE, false); });
    run("recovered_saved_network_autojoins", []() { recoverSettingsAfterApOnlyBoot(true, true, false); });
    run("recovered_disabled_client", []() { recoverSettingsAfterApOnlyBoot(false, true, false); });
    run("recovered_empty_networks", []() { recoverSettingsAfterApOnlyBoot(true, false, false); });
    run("recovered_manual_disconnect", []() { recoverSettingsAfterApOnlyBoot(true, true, true); });
    run("sd_only_healed_network_autojoins", []() { recoverSettingsAfterApOnlyBoot(true, true, false, false); });
    run("maintenance_ap_admission_and_recovery", checkMaintenanceApAdmission);
    run("loaded_settings_start_once", loadedSettingsStartOnlyOneScan);
    run("manual_old_link_sta_start_failure", []() { switchFromExistingLink(false, false, 0); });
    run("manual_old_link_connect_failure", []() { switchFromExistingLink(false, false, 1); });
    run("auto_old_link_connect_failure", []() { switchFromExistingLink(true, false, 1); });
    run("manual_same_ssid_connect_failure", []() { switchFromExistingLink(false, true, 1); });
    run("auto_same_ssid_connect_failure", []() { switchFromExistingLink(true, true, 1); });
    run("manual_old_link_terminal_event", []() { switchFromExistingLink(false, false, 2); });
    run("manual_old_link_pending", []() { switchFromExistingLink(false, false, 3); });
    run("auto_old_link_pending", []() { switchFromExistingLink(true, false, 3); });
    run("manual_same_ssid_cached_connected", []() { switchFromExistingLink(false, true, 3); });
    run("manual_successful_switch", []() { switchFromExistingLink(false, false, 4); });
    run("auto_successful_switch", []() { switchFromExistingLink(true, false, 4); });
    run("manual_successful_same_ssid", []() { switchFromExistingLink(false, true, 4); });
    run("enable_empty_saved_list", enableWithNoSavedSlot);
    run("enable_admitted_noop", enabledAdmittedConnectionIsNoop);
    run("enable_rollback_pending", []() { enableRollbackPreservesPending(false); });
    run("enable_rollback_shared_ui", []() { enableRollbackPreservesPending(true); });
    run("enable_rollback_sole_scan", enableRollbackCancelsOnlyItsScan);
    run("upsert_failed_commit_keeps_link", []() { mutationCommitsBeforeRadio(false, true); });
    run("upsert_commits_before_disconnect", []() { mutationCommitsBeforeRadio(false, false); });
    run("delete_failed_commit_keeps_link", []() { mutationCommitsBeforeRadio(true, true); });
    run("delete_commits_before_disconnect", []() { mutationCommitsBeforeRadio(true, false); });
    run("disable_failed_commit_keeps_link", []() { disableAndForgetCommitOrdering(false, true); });
    run("disable_commits_before_disconnect", []() { disableAndForgetCommitOrdering(false, false); });
    run("forget_failed_commit_keeps_link", []() { disableAndForgetCommitOrdering(true, true); });
    run("forget_commits_before_disconnect", []() { disableAndForgetCommitOrdering(true, false); });
    run("connected_effect_before_recency", connectedEffectPrecedesRecency);
    run("connect_timeout_exact_boundary", connectTimeoutBoundary);
    run("normal_boot_grace_exact_boundary", normalBootDeferralBoundary);
    run("connect_nonblocking_settle_boundaries", nonblockingSettleBoundaries);
    run("scan_timeout_sole_consumer", []() { scanTimeoutKeepsUiConsumer(false); });
    run("scan_timeout_shared_ui", []() { scanTimeoutKeepsUiConsumer(true); });
    run("collision_candidate_and_mask", collisionAdvancesCandidateAndRetainsMask);
    run("normal_retry_interval_and_give_up", []() { normalRetryIntervalAndGiveUp(1000u); });
    run("normal_retry_uint32_wrap", []() { normalRetryIntervalAndGiveUp(0xffffff00u); });
    run("restored_slot_cancels_staged_test", []() { restoreDuringSavedAttempt(false, false, false); });
    run("restored_slot_preserves_unrelated_link_before_test", []() { restoreDuringSavedAttempt(false, true, false); });
    run("restored_slot_rejects_late_test_collision", []() { restoreDuringSavedAttempt(true, false, false); });
    run("restored_slot_cancels_automatic_candidate", []() { restoreDuringSavedAttempt(false, false, true); });
    run("restored_slot_rebinds_moved_connected_network", []() { restoreChangesConnectedNetwork(true); });
    run("restored_slot_retires_removed_connected_network", []() { restoreChangesConnectedNetwork(false); });
    run("restored_disabled_client_cancels_test", []() { restoreDisablesSavedConnection(true); });
    run("restored_disabled_client_retires_active_link", []() { restoreDisablesSavedConnection(false); });
    run("restored_disabled_client_retires_colliding_link", []() { restoreDisablesSavedConnection(false, true); });
    return failures == 0 ? 0 : 1;
}
