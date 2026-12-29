#include <utility>

// The public painter fixture supplies the real ALP/runtime owner chain. Here
// input goes through DriveLoopCoordinator and the extracted production adapters,
// never the helper's unconditional parsed-presentation shortcut.
#define ALP_DISPLAY_REAL_STATUS 1
#include "test/fixtures/alp_display_runtime.h"
#include "src/modules/voice/voice_module.cpp"
#include "src/modules/voice/voice_playback_coordinator.cpp"
#include "src/modules/voice/runtime_voice_observation.h"
AudioPlaybackResult try_play_frequency_voice(AlertBand, uint16_t, AlertDirection, VoiceAlertMode, bool, uint8_t, AudioPlaybackReceipt*) {
    TEST_FAIL_MESSAGE("unexpected voice in display scheduler scenario"); return AudioPlaybackResult::Unavailable;
}
AudioPlaybackResult try_play_direction_only(AlertDirection, uint8_t, AudioPlaybackReceipt*) {
    TEST_FAIL_MESSAGE("unexpected voice in display scheduler scenario"); return AudioPlaybackResult::Unavailable;
}
AudioPlaybackResult try_play_threat_escalation(AlertBand, uint16_t, AlertDirection, uint8_t, uint8_t, uint8_t, uint8_t, VoiceAlertMode, bool, bool, AudioPlaybackReceipt*) {
    TEST_FAIL_MESSAGE("unexpected voice in display scheduler scenario"); return AudioPlaybackResult::Unavailable;
}
#include "src/modules/display/display_status_bar.cpp"
#include "include/display_ble_freshness.h"
#include "src/runtime_coordinator.h"
#include "src/modules/ble/connection_runtime_module.h"
#include "src/modules/display/display_orchestration_module.h"
#include "test/mocks/modules/power/power_module.h"
#include "test/mocks/modules/ble/ble_queue_module.h"
#include "src/modules/ble/connection_state_module.cpp"
#include "src/modules/ble/connection_state_dispatch_module.cpp"

// Preview ownership is scripted; its rendering is outside this boundary.
class DisplayPreviewModule {
  public:
    bool running = false;
    bool isRunning() const { return running; }
    bool ownsPresentation() const { return running; }
    void update() {}
    bool consumeEnded() { return false; }
};
bool DisplayOrchestrationModule::processSpeedVolume(uint32_t) { return false; }
void DisplayOrchestrationModule::executeVolumeFade(uint32_t, bool) {}
void QuietCoordinatorModule::processInTheBox(uint32_t) { TEST_FAIL_MESSAGE("unexpected quiet owner"); }
bool QuietCoordinatorModule::speedRestoreDueWithoutPacket(uint32_t, bool) {
    TEST_FAIL_MESSAGE("unexpected speed restore owner");
    return false;
}
#include "orchestration.inc"
#include "src/touch_handler.cpp"
#include "src/v1_settings_operation.h"
#include "src/modules/touch/tap_gesture_module.cpp"
class AutoPushModule {
  public: bool active = false; bool isActive() const { return active; }
};
SendResult QuietCoordinatorModule::sendMuteResult(QuietOwner, bool) {
    TEST_FAIL_MESSAGE("unexpected mute command"); return SendResult::FAILED;
}
struct SettingsOperationAdapter {
    bool busy = false;
    bool requiresExclusiveDetectorAdmission() const { return busy; }
};
// This boundary observes delivery from actual touch/runtime code. Admission
// policy executes in the real coordinator's separate lifecycle fixture.
struct SettingsOperationAdmission {
    unsigned starts = 0;
    bool beginSlotApply(int) { ++starts; return true; }
};

class DriveRuntime : public Runtime {
  public:
    SystemEventBus systemEvents_;
    DisplayPreviewModule preview_;
    DisplayOrchestrationModule displayOrchestration_;
    BleQueueModule bleQueue_;
    ConnectionStateModule connection_;
    ConnectionStateDispatchModule connectionDispatch_;
    // References let the extracted production methods use their real names.
    V1BLEClient& ble_ = ble;
    PacketParser& parser_ = parser;
    VoiceModule voice_;
    VoicePlaybackCoordinator voicePlayback_{voice_, parser_, ble_};
    DisplayPipelineModule& displayPipeline_ = pipeline;
    struct { bool bootSplashHoldActive = false; uint32_t activeScanScreenDwellMs = 0; } state_;
    struct { void setInTheBoxSuspended(bool) {} } quiet_;
    AutoPushModule autoPush_;
    SettingsOperationAdapter settingsOperations_;
    SettingsOperationAdmission settingsOperationCoordinator_;
    SettingsManager& settings_ = settings;
    V1Display& display_ = display;
    RuntimePresentationSource& presentation_ = presentation;
    bool parkedDetectorBoot_ = false;
    bool maintenanceRestartPending_ = false;
    void presentProfileIndicator(int slot);
    AlertPersistenceModule& alertPersistence_ = persistence;
    DisplayMode& displayMode_ = mode;
    AlpRuntimeModule& alp_ = alp;
    TouchHandler touch_;
    TapGestureModule tapGesture_;
    bool beginTripleTapProfileCycle(int newSlot);
    bool connectedV1Address(String& address) {
        address = "AA:BB:CC:DD:EE:FF";
        return ble.isConnected();
    }
    bool overloaded = false;
    bool inSettings = false;

    explicit DriveRuntime(bool connected = false, uint8_t persistSec = 0) : Runtime(connected, persistSec) {
        settings.mutableSettings().voiceAlertMode = VOICE_MODE_DISABLED;
        voice_.begin(&settings);
        voicePlayback_.begin(parser.alertLifetime());
        alp.setEventBus(&systemEvents_);
        displayOrchestration_.begin(&display, &ble, &preview_, &displayPipeline_, &parser, nullptr, nullptr, nullptr, presentation);
        connection_.begin(&ble, &parser, &display, nullptr, &bleQueue_, &persistence, presentation);
        connection_.setDisplayOwnerRestoreCallback([](void* context, uint32_t now) {
            return static_cast<DriveRuntime*>(context)->pipeline.restoreCurrentOwner(now);
        }, this);
        connectionDispatch_.begin(connection_);
        settings.mutableSettings().showBatteryPercent = true;
        battery.setHasBattery(true);
        battery.setVoltage(3.9f);
        battery.setBatteryPercent(80);
        display.showScanning(presentation.captureForPaint().context());
        Wire.resetMock();
        TEST_ASSERT_TRUE(touch_.begin());
        TapGestureModule::Callbacks callbacks{};
        callbacks.beginProfileCycle = [](int slot, void* context) {
            return static_cast<DriveRuntime*>(context)->beginTripleTapProfileCycle(slot);
        };
        callbacks.beginProfileCycleContext = this;
        callbacks.presentProfile = [](int slot, void* context) {
            static_cast<DriveRuntime*>(context)->presentProfileIndicator(slot);
        };
        callbacks.presentProfileContext = this;
        tapGesture_.begin(&touch_, &settings, &ble, &parser, &autoPush_,
                          &persistence, &mode, nullptr, callbacks);
    }

    struct DisplayEdges { uint32_t nowMs = 0; bool parsedReady = false; };
    DisplayEdges consumeDisplayEdges();
    void admitPreparedVoice(const RenderFrame&, uint32_t);
    bool presentParsedDisplay(uint32_t);
    void presentDisplay(const DisplayEdges&, bool overloadThisLoop);
    void presentConnectionState(const ConnectionRuntimeSnapshot&);
    DriveLoopDispatch processConnectionDispatch(bool powerPresentationOwned);

    bool active() const { return true; }
    DriveLoopTiming beginDriveLoop() { return {0, static_cast<uint32_t>(mockMillis)}; }
    ConnectionRuntimeSnapshot processConnectionRuntime(uint32_t) {
        ConnectionRuntimeSnapshot snapshot;
        snapshot.connected = ble.isConnected();
        snapshot.overloaded = overloaded;
        return snapshot;
    }
    void acceptConnectionSnapshot(const ConnectionRuntimeSnapshot&) {}
    void markInitialScanningScreenHandled() {}
    void showInitialScanningScreen() { display.showScanning(presentation.captureForPaint().context()); }
    bool powerOwnsPresentation() const { return false; }
    void processPower(uint32_t) {}
    bool processTouch(uint32_t) { return inSettings; }
    void servicePowerDisplayOwnership(uint32_t) {}
    void processAlp(uint32_t now) { alp.process(now); }
    bool preemptSettingsForLiveAlert() {
        if (!alp.currentEvent().active) return false;
        inSettings = false;
        return true;
    }
    void openBootReadyGate(uint32_t) {}
    void processBleRuntime() {}
    void processBleQueue() {}
    bool bleQueueBackpressured() { return false; }
    void processConnectionCycle(uint32_t, bool) {}
    void processObd(uint32_t, bool) {}
    void observeAlpProductState(uint32_t) {}
    void processAlpPresentationAndPower(uint32_t) {}
    bool processParsedPolicies(const DisplayEdges&);
    void processGps(uint32_t) {}
    void processSpeed(uint32_t) {}
    void processSpeedAlert(uint32_t) {}
    bool hasLiveAlertPresentation() const { return alp.currentEvent().active; }
    void servicePowerAlertPresentation(uint32_t, bool) {}
    bool powerAlertPresentationNeedsRestore() const { return false; }
    void processTapGesture(uint32_t nowMs);
    void processPeriodicMaintenance(uint32_t, bool, bool, bool, bool) {}
    void finishDriveLoop(bool, uint32_t, bool) {}

    void loop(uint32_t now) { mockMillis = now; DriveLoopCoordinator::tick(*this); }
    void queueTouchReport(uint16_t x, uint16_t y) {
        std::vector<uint8_t> frame(32, 0);
        frame[1] = 1;
        frame[2] = x >> 8;
        frame[3] = x;
        frame[4] = y >> 8;
        frame[5] = y;
        Wire.queueRequestFrom(frame.size(), frame);
    }
    void queueReleaseReport(uint8_t fill) {
        Wire.queueRequestFrom(32, std::vector<uint8_t>(32, fill));
    }
    void uart(uint32_t now, uint8_t a, uint8_t b, uint8_t c) {
        const uint8_t bytes[]{a, b, c, alpChecksum(a, b, c)};
        alp.testInjectBytes(bytes, sizeof(bytes));
        alp.testSetLastUartByteMs(now);
        loop(now);
    }
    void heartbeat(uint32_t now, uint8_t mode) { uart(now, 0xB0, mode, 0); }
    void laser() {
        heartbeat(100, 3);
        uart(200, 0x98, 0, 0xE3);
        uart(210, 0xC8, 0, 0xD5);
        TEST_ASSERT_TRUE(display.ut_alpHasLaserEvent());
        TEST_ASSERT_EQUAL_STRING("PL3", display.ut_alpFreqText());
    }
    void assertNoTransfer() {
        TEST_ASSERT_EQUAL_INT(0, display.testCanvas()->getFlushCount());
        TEST_ASSERT_TRUE(regionTransfers.empty());
    }
};
#include "drive_display.inc"
#include "profile_cycle.inc"
#include "profile_presentation.inc"

void test_disconnected_dli_mode_reaches_panel_without_an_event_or_v1_packet() {
    DriveRuntime r;
    r.heartbeat(100, 2);
    TEST_ASSERT_EQUAL(2, r.display.ut_elementCaches().alp.lastHbByte1);
    r.clearPaint();
    r.heartbeat(200, 3);
    TEST_ASSERT_EQUAL(3, r.alp.lastHeartbeatByte1());
    TEST_ASSERT_EQUAL(2, r.display.ut_elementCaches().alp.lastHbByte1);
    r.assertNoTransfer();
    r.loop(249);
    r.assertNoTransfer();
    r.loop(250);
    TEST_ASSERT_EQUAL(3, r.display.ut_elementCaches().alp.lastHbByte1);
    TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionTransfers.empty());
    TEST_ASSERT_EQUAL_INT(0, r.display.testCanvas()->getFillScreenCount());
    r.clearPaint();
    for (uint32_t now = 251; now < 10000; ++now) {
        if (now % 100 == 0) r.heartbeat(now, 3); else r.loop(now);
    }
    r.assertNoTransfer();
}

void test_lid_mode_event_still_updates_immediately() {
    DriveRuntime r;
    r.heartbeat(100, 2);
    r.clearPaint();
    r.heartbeat(200, 4);
    TEST_ASSERT_EQUAL(4, r.display.ut_elementCaches().alp.lastHbByte1);
    TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionTransfers.empty());
}

void test_battery_canvas_change_is_transferred_by_the_scheduled_owner_once() {
    DriveRuntime r;
    r.loop(250); // Establish the first scheduled owner and ordinary BLE/context cache.
    r.clearPaint();
    r.battery.setBatteryPercent(79);
    r.loop(300); // Real 50 ms connection cadence paints after presentation.
    TEST_ASSERT_EQUAL(79, r.display.ut_elementCaches().battery.lastPctDrawn);
    TEST_ASSERT_FALSE(r.display.ut_drawnRegionEmpty());
    r.assertNoTransfer();
    r.loop(500);
    TEST_ASSERT_TRUE(r.display.ut_drawnRegionEmpty());
    TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionTransfers.empty());
    r.clearPaint();
    for (uint32_t now = 501; now < 3000; ++now) r.loop(now);
    r.assertNoTransfer();
}

void test_unchanged_disconnected_idle_never_transfers() {
    DriveRuntime r;
    r.loop(250); // Settle initial status context before counting.
    r.clearPaint();
    for (uint32_t now = 251; now < 10000; ++now) r.loop(now);
    r.assertNoTransfer();
    TEST_ASSERT_EQUAL(DisplayMode::IDLE, r.mode);
    TEST_ASSERT_EQUAL_INT(0, r.display.testCanvas()->getFillScreenCount());
}

void test_preview_boot_overload_and_settings_gates_defer_status_refresh() {
    for (int gate = 0; gate < 4; ++gate) {
        DriveRuntime r;
        r.heartbeat(100, 2);
        r.clearPaint();
        r.preview_.running = gate == 0;
        r.state_.bootSplashHoldActive = gate == 1;
        r.overloaded = gate == 2;
        r.inSettings = gate == 3;
        for (uint32_t now = 200; now <= 1000; now += 100) r.heartbeat(now, 3);
        r.assertNoTransfer();
        TEST_ASSERT_EQUAL(2, r.display.ut_elementCaches().alp.lastHbByte1);
        r.preview_.running = false;
        r.state_.bootSplashHoldActive = false;
        r.overloaded = false;
        r.inSettings = false;
        r.loop(1001);
        TEST_ASSERT_EQUAL(3, r.display.ut_elementCaches().alp.lastHbByte1);
        TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
        TEST_ASSERT_TRUE(regionTransfers.empty());
    }
}

void test_live_and_persisted_alp_keep_ownership_until_the_scheduled_expiry() {
    DriveRuntime r(false, 3);
    r.settings.mutableSettings().stealthEnabled = true;
    r.laser();
    r.loop(250);
    TEST_ASSERT_TRUE(r.display.ut_alpHasLaserEvent());
    TEST_ASSERT_EQUAL_STRING("PL3", r.display.ut_alpFreqText());
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, r.mode);
    r.loop(3211);
    TEST_ASSERT_FALSE(r.display.ut_alpHasLaserEvent());
    TEST_ASSERT_EQUAL_STRING("PL3", r.display.ut_alpFreqText());
    r.loop(4000);
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, r.mode);
    r.clearPaint();
    r.loop(6210);
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, r.mode);
    r.clearPaint();
    r.loop(6211);
    r.scan();
    TEST_ASSERT_FALSE(r.display.isStealthScreen());
    r.clearPaint();
    r.loop(6500);
    r.assertNoTransfer();
}

void test_abnormal_listening_hold_and_tail_use_real_deadline_wakes() {
    DriveRuntime r(false, 3);
    r.laser();
    r.uart(250, 0xD0, 0, 0xFD);
    for (uint32_t now = 1000; now <= 5000; now += 1000) r.heartbeat(now, 6);
    r.heartbeat(5251, 6);
    TEST_ASSERT_FALSE(r.alp.currentEvent().active);
    TEST_ASSERT_TRUE(r.display.ut_alpHasLaserEvent());
    r.loop(5501); // Periodic status refresh must preserve the bounded hold.
    TEST_ASSERT_TRUE(r.display.ut_alpHasLaserEvent());
    r.loop(6251);
    TEST_ASSERT_FALSE(r.display.ut_alpHasLaserEvent());
    TEST_ASSERT_EQUAL_STRING("PL3", r.display.ut_alpFreqText());
    r.clearPaint();
    r.loop(9251);
    r.scan();
}

void test_connected_idle_is_not_repainted_by_the_disconnected_cadence() {
    DriveRuntime r(true);
    r.loop(100); // Real connection cadence restores the connected owner.
    TEST_ASSERT_EQUAL_STRING("0", r.display.ut_elementCaches().topCounter.lastText);
    r.clearPaint();
    for (uint32_t now = 101; now < 2000; ++now) r.loop(now);
    r.assertNoTransfer();
    r.ble.setConnected(false);
    r.loop(2000);
    TEST_ASSERT_EQUAL(DisplayMode::IDLE, r.mode);
    TEST_ASSERT_EQUAL_STRING("SCAN", r.display.ut_fontMgr().segment7.lastPrinted);
    TEST_ASSERT_FALSE(r.display.ut_alpHasLaserEvent());
    TEST_ASSERT_TRUE(r.display.testCanvas()->getFlushCount() > 0);
    r.clearPaint();
    r.loop(2250);
    r.assertNoTransfer();
    r.ble.setConnected(true);
    r.loop(2300);
    TEST_ASSERT_EQUAL_STRING("0", r.display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
}

void test_connection_changes_preserve_live_alp_and_release_to_current_owner() {
    DriveRuntime r(false, 3);
    r.laser();
    r.ble.setConnected(true);
    r.loop(300);
    TEST_ASSERT_TRUE(r.display.ut_alpHasLaserEvent());
    TEST_ASSERT_EQUAL_STRING("PL3", r.display.ut_alpFreqText());
    r.ble.setConnected(false);
    r.loop(350);
    TEST_ASSERT_TRUE(r.display.ut_alpHasLaserEvent());
    r.loop(3211);
    TEST_ASSERT_FALSE(r.display.ut_alpHasLaserEvent());
    TEST_ASSERT_EQUAL_STRING("PL3", r.display.ut_alpFreqText());
    r.ble.setConnected(true);
    r.loop(3300);
    TEST_ASSERT_EQUAL_STRING("PL3", r.display.ut_alpFreqText());
    r.loop(6211);
    TEST_ASSERT_EQUAL(DisplayMode::IDLE, r.mode);
    TEST_ASSERT_EQUAL_STRING("0", r.display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_FALSE(r.display.ut_alpFreqOverride());
}

void test_connected_v1_live_owner_survives_idle_ticks_then_disconnect_clears_it() {
    DriveRuntime r(true);
    r.loop(100);
    const uint8_t row[]{0xAA, 0xD8, 0xEA, 0x43, 8, 0x11, 0x5E, 0x56, 0xA0, 0, 0x24, 0x80};
    std::vector<uint8_t> packet(row, row + sizeof(row));
    uint8_t checksum = 0;
    for (uint8_t byte : packet) checksum += byte;
    packet.push_back(checksum);
    packet.push_back(0xAB);
    TEST_ASSERT_TRUE(r.parser.parse(packet.data(), packet.size(), 110));
    r.bleQueue_.setParsedFlag(true);
    r.loop(110);
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, r.mode);
    TEST_ASSERT_EQUAL(BAND_K, frequencyBand);
    r.loop(500);
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, r.mode);
    TEST_ASSERT_EQUAL(BAND_K, frequencyBand);
    r.ble.setConnected(false);
    r.clearPaint();
    r.loop(550);
    TEST_ASSERT_FALSE(r.parser.hasAlerts());
    TEST_ASSERT_EQUAL(DisplayMode::IDLE, r.mode);
    TEST_ASSERT_EQUAL_STRING("SCAN", r.display.ut_fontMgr().segment7.lastPrinted);
    TEST_ASSERT_EQUAL(BAND_NONE, r.display.ut_elementCaches().bands.lastMask);
}

void test_phone_label_changes_once_on_quiet_scan_and_connected_idle() {
    for (bool detectorConnected : {false, true}) {
        DriveRuntime r(detectorConnected);
        auto& settings = r.settings.mutableSettings();
        settings.hideBleIcon = true;
        // These equal-length names also collide under 32-bit FNV-1a.
        settings.slot0Name = "F8LKYYO5";
        settings.proxyDisplayLabel = "J5A00NAR";
        r.ble.setProxyConnected(true); // Occupancy can precede or outlive admission.
        r.loop(1000);
        if (!detectorConnected) TEST_ASSERT_EQUAL_STRING("SCAN", r.display.ut_fontMgr().segment7.lastPrinted);
        r.clearPaint();
        r.loop(1010);
        TEST_ASSERT_EQUAL_STRING("F8LKYYO5", r.display.ut_elementCaches().profile.lastName);
        r.assertNoTransfer();

        r.ble.activeProxyPhoneSession = true;
        r.loop(1011);
        TEST_ASSERT_EQUAL_STRING("J5A00NAR", r.display.ut_elementCaches().profile.lastName);
        TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
        TEST_ASSERT_EQUAL_INT(0, r.display.testCanvas()->getFillScreenCount());
        r.clearPaint();
        r.loop(1012);
        r.assertNoTransfer();

        settings.proxyDisplayLabel = "my Radio";
        r.loop(1013);
        TEST_ASSERT_EQUAL_STRING("my Radio", r.display.ut_elementCaches().profile.lastName);
        TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
        r.display.setProfileIndicatorSlot(2, 1014);
        r.loop(1014);
        TEST_ASSERT_EQUAL_INT(2, r.display.ut_elementCaches().profile.lastSlot);
        TEST_ASSERT_EQUAL_HEX16(settings.slot2Color, r.display.ut_elementCaches().profile.lastColor);
        settings.slot2Name = "EDITED";
        r.ble.activeProxyPhoneSession = false;
        r.loop(1015);
        TEST_ASSERT_EQUAL_STRING("EDITED", r.display.ut_elementCaches().profile.lastName);
        r.ble.activeProxyPhoneSession = true;
        r.loop(1016);
        TEST_ASSERT_EQUAL_STRING("my Radio", r.display.ut_elementCaches().profile.lastName);
        settings.proxyBLE = false;
        r.loop(1017);
        TEST_ASSERT_EQUAL_STRING("EDITED", r.display.ut_elementCaches().profile.lastName);
        TEST_ASSERT_EQUAL(DisplayMode::IDLE, r.mode);
        TEST_ASSERT_EQUAL_INT(0, r.display.testCanvas()->getFillScreenCount());
    }
}

void test_phone_attach_and_edits_respect_hidden_profile_and_quiet_reveal_deadline() {
    DriveRuntime r(true);
    r.settings.mutableSettings().hideProfileIndicator = true;
    r.loop(4000);
    TEST_ASSERT_TRUE(r.display.ut_elementCaches().profile.hiddenRender);
    r.clearPaint();
    r.ble.activeProxyPhoneSession = true;
    r.loop(4001);
    r.assertNoTransfer();
    r.display.setProfileIndicatorSlot(1, 4100);
    r.loop(4100);
    TEST_ASSERT_EQUAL_STRING("PROXY", r.display.ut_elementCaches().profile.lastName);
    r.display.setProfileIndicatorSlot(1, 4200);
    r.ble.activeProxyPhoneSession = false;
    r.loop(4200);
    TEST_ASSERT_EQUAL_STRING("HIGHWAY", r.display.ut_elementCaches().profile.lastName);
    r.ble.activeProxyPhoneSession = true;
    r.loop(7099);
    TEST_ASSERT_EQUAL_STRING("PROXY", r.display.ut_elementCaches().profile.lastName);
    r.clearPaint();
    r.loop(7100);
    TEST_ASSERT_TRUE(r.display.ut_elementCaches().profile.hiddenRender);
    TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
    r.clearPaint();
    r.settings.mutableSettings().proxyDisplayLabel = "my Radio";
    r.loop(7101);
    r.assertNoTransfer();
}

void test_preview_and_settings_defer_phone_label_until_owner_resumes() {
    DriveRuntime r(true);
    r.loop(4000);
    r.clearPaint();
    r.ble.activeProxyPhoneSession = true;
    r.preview_.running = true;
    r.loop(4001);
    r.assertNoTransfer();
    r.preview_.running = false;
    r.inSettings = true;
    r.loop(4002);
    r.assertNoTransfer();
    r.inSettings = false;
    r.loop(4003);
    TEST_ASSERT_EQUAL_STRING("PROXY", r.display.ut_elementCaches().profile.lastName);
    TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
}

void test_phone_label_repaints_under_live_alp_owner() {
    DriveRuntime r;
    r.laser();
    r.clearPaint();
    r.ble.activeProxyPhoneSession = true;
    r.loop(211);
    TEST_ASSERT_EQUAL_STRING("PROXY", r.display.ut_elementCaches().profile.lastName);
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, r.mode);
    TEST_ASSERT_TRUE(r.display.ut_alpHasLaserEvent());
    TEST_ASSERT_EQUAL_STRING("PL3", r.display.ut_alpFreqText());
    TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
    TEST_ASSERT_EQUAL_INT(0, r.display.testCanvas()->getFillScreenCount());
}

void test_disconnected_refresh_cadence_survives_millis_rollover() {
    DriveRuntime r;
    r.heartbeat(UINT32_MAX - 100, 2);
    r.loop(UINT32_MAX - 99);
    r.clearPaint();
    r.heartbeat(UINT32_MAX - 50, 3);
    r.loop(149); // 249 ms since the last scheduled refresh.
    r.assertNoTransfer();
    r.loop(150);
    TEST_ASSERT_EQUAL(3, r.display.ut_elementCaches().alp.lastHbByte1);
    TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionTransfers.empty());
}



// Raw I2C reports pass through the production touch reader, gesture recognizer,
// profile admission, coordinator, owner pipeline and painter. Storage admission
// is scripted; panel transfer requests are observed, not physical panel pixels.
void cycleProfileWithRawReleases(DriveRuntime& r, uint32_t start, uint8_t idleFill) {
    r.queueTouchReport(300, 80); r.loop(start);
    r.queueReleaseReport(idleFill); r.loop(start + 50);
    r.queueTouchReport(300, 80); r.loop(start + 250);
    r.queueReleaseReport(idleFill); r.loop(start + 300);
    TEST_ASSERT_EQUAL_INT(0, r.settings.setActiveSlotCalls);
    r.clearPaint();
    r.queueTouchReport(300, 80); r.loop(start + 500);
}
void assertSelectedProfileReachesPanel(DriveRuntime& r) {
    TEST_ASSERT_EQUAL_INT(1, r.settings.setActiveSlotCalls);
    TEST_ASSERT_EQUAL_INT(1, r.settings.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(1, r.display.ut_elementCaches().profile.lastSlot);
    TEST_ASSERT_EQUAL_STRING("HIGHWAY", r.display.ut_elementCaches().profile.lastName);
    const auto profile = DisplayLayout::profileRect();
    bool transferred = r.display.testCanvas()->getFlushCount() > 0;
    for (const auto& region : regionTransfers) {
        if (region.x <= profile.x && region.y <= profile.y &&
            region.x + region.w >= profile.x + profile.w &&
            region.y + region.h >= profile.y + profile.h) transferred = true;
    }
    TEST_ASSERT_TRUE_MESSAGE(transferred, "selected profile never reached the panel transfer boundary");
}
void test_raw_idle_reports_allow_three_taps_to_update_disconnected_scan() {
    for (uint8_t idleFill : {uint8_t{0}, uint8_t{0x38}}) {
        DriveRuntime r;
        r.loop(250);
        r.settings.mutableSettings().autoPushEnabled = true;
        TEST_ASSERT_EQUAL_STRING("SCAN", r.display.ut_fontMgr().segment7.lastPrinted);
        cycleProfileWithRawReleases(r, 1000, idleFill);
        assertSelectedProfileReachesPanel(r);
        TEST_ASSERT_FALSE(r.ble.isConnected());
        TEST_ASSERT_EQUAL_INT(0, r.settingsOperationCoordinator_.starts);
        TEST_ASSERT_EQUAL(DisplayMode::IDLE, r.mode);
        // The SCAN canvas is retained; changed status must use the panel's
        // reliable full-frame transfer, not redraw or partially blit SCAN.
        TEST_ASSERT_EQUAL_INT(1, r.display.testCanvas()->getFlushCount());
        TEST_ASSERT_EQUAL_INT(0, r.display.testCanvas()->getFillScreenCount());
        TEST_ASSERT_TRUE(regionTransfers.empty());
        r.queueTouchReport(300, 80); r.loop(1750); // A held third contact is not another tap.
        TEST_ASSERT_EQUAL_INT(1, r.settings.setActiveSlotCalls);
    }
}
void test_raw_idle_reports_do_not_bypass_rejected_profile_persistence() {
    DriveRuntime r;
    r.loop(250);
    r.settings.setActiveSlotSuccess = false;
    cycleProfileWithRawReleases(r, 1000, 0x38);
    TEST_ASSERT_EQUAL_INT(1, r.settings.setActiveSlotCalls);
    TEST_ASSERT_EQUAL_INT(0, r.settings.saveDeferredBackupCalls);
    TEST_ASSERT_EQUAL_INT(0, r.settings.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(0, r.display.ut_elementCaches().profile.lastSlot);
    r.assertNoTransfer();
}
void test_raw_idle_reports_keep_persisted_alp_owner_during_profile_cycle() {
    DriveRuntime r(false, 3);
    r.laser();
    r.loop(3211);
    TEST_ASSERT_FALSE(r.alp.currentEvent().active);
    TEST_ASSERT_EQUAL_STRING("PL3", r.display.ut_alpFreqText());
    cycleProfileWithRawReleases(r, 3500, 0x38);
    assertSelectedProfileReachesPanel(r);
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, r.mode);
    TEST_ASSERT_FALSE(r.display.ut_alpHasLaserEvent());
    TEST_ASSERT_TRUE(r.display.ut_alpFreqOverride());
    TEST_ASSERT_EQUAL_STRING("PL3", r.display.ut_alpFreqText());
}
void test_raw_idle_reports_reach_connected_profile_admission_without_early_feedback() {
    DriveRuntime r(true);
    r.loop(250);
    r.settings.mutableSettings().autoPushEnabled = true;
    cycleProfileWithRawReleases(r, 1000, 0x38);
    TEST_ASSERT_EQUAL_INT(1, r.settingsOperationCoordinator_.starts);
    TEST_ASSERT_EQUAL_INT(0, r.settings.setActiveSlotCalls);
    TEST_ASSERT_EQUAL_INT(0, r.settings.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(0, r.display.ut_elementCaches().profile.lastSlot);
    r.assertNoTransfer();
}

void test_idle_taps_under_phone_control_cannot_complete_a_profile_gesture_after_disconnect() {
    for (bool autoPush : {false, true}) {
        DriveRuntime r(true);
        r.loop(250);
        r.settings.mutableSettings().autoPushEnabled = autoPush;
        ++r.ble.proxyConnectionEpochForTest;
        r.ble.activeProxyPhoneSession = true;
        r.ble.setProxyConnected(true);
        r.loop(500);
        for (uint32_t now : {1000u, 1250u}) {
            r.queueTouchReport(300, 80); r.loop(now);
            r.queueReleaseReport(0x38); r.loop(now + 50);
        }

        // Disconnect retires the phone session without incrementing its generation.
        r.ble.activeProxyPhoneSession = false;
        r.ble.setProxyConnected(false);
        r.queueTouchReport(300, 80); r.loop(1500);
        TEST_ASSERT_EQUAL_INT(0, r.settings.setActiveSlotCalls);
        TEST_ASSERT_EQUAL_INT(0, r.settings.get().activeSlot);
        TEST_ASSERT_EQUAL_INT(0, r.settingsOperationCoordinator_.starts);

        // The first standalone tap still counts toward a fresh triple tap.
        r.queueReleaseReport(0x38); r.loop(1550);
        r.queueTouchReport(300, 80); r.loop(1750);
        r.queueReleaseReport(0x38); r.loop(1800);
        r.queueTouchReport(300, 80); r.loop(2000);
        TEST_ASSERT_EQUAL_INT(autoPush ? 0 : 1, r.settings.setActiveSlotCalls);
        TEST_ASSERT_EQUAL_INT(autoPush ? 1 : 0, r.settingsOperationCoordinator_.starts);
    }
}

void test_raw_triple_tap_with_phone_connected_changes_nothing() {
    for (bool autoPush : {false, true}) {
        for (bool sessionOnly : {false, true}) { // Session starts before the link flag settles.
            DriveRuntime r(true);
            r.loop(250);
            r.settings.mutableSettings().autoPushEnabled = autoPush;
            if (sessionOnly) r.ble.activeProxyPhoneSession = true;
            else r.ble.setProxyConnected(true);
            r.loop(500); // Settle the phone label before watching the panel.
            const int shown = r.display.ut_elementCaches().profile.lastSlot;
            cycleProfileWithRawReleases(r, 1000, 0x38);
            TEST_ASSERT_EQUAL_INT(0, r.settingsOperationCoordinator_.starts);
            TEST_ASSERT_EQUAL_INT(0, r.settings.setActiveSlotCalls);
            TEST_ASSERT_EQUAL_INT(0, r.settings.get().activeSlot);
            TEST_ASSERT_EQUAL_INT(shown, r.display.ut_elementCaches().profile.lastSlot);
            r.assertNoTransfer();
        }
    }
}

void test_profile_feedback_cannot_repaint_parked_or_transition_screen() {
    DriveRuntime r(true);
    r.loop(250);
    const int original = r.display.ut_elementCaches().profile.lastSlot;
    r.clearPaint();
    r.parkedDetectorBoot_ = true;
    r.presentProfileIndicator(2);
    r.parkedDetectorBoot_ = false;
    r.maintenanceRestartPending_ = true;
    r.presentProfileIndicator(2);
    TEST_ASSERT_EQUAL_INT(original, r.display.ut_elementCaches().profile.lastSlot);
    r.assertNoTransfer();
    r.maintenanceRestartPending_ = false;
    r.presentProfileIndicator(2);
    TEST_ASSERT_EQUAL_INT(2, r.display.ut_elementCaches().profile.lastSlot);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_profile_feedback_cannot_repaint_parked_or_transition_screen);
    RUN_TEST(test_phone_label_changes_once_on_quiet_scan_and_connected_idle);
    RUN_TEST(test_phone_attach_and_edits_respect_hidden_profile_and_quiet_reveal_deadline);
    RUN_TEST(test_preview_and_settings_defer_phone_label_until_owner_resumes);
    RUN_TEST(test_phone_label_repaints_under_live_alp_owner);
    RUN_TEST(test_disconnected_dli_mode_reaches_panel_without_an_event_or_v1_packet);
    RUN_TEST(test_lid_mode_event_still_updates_immediately);
    RUN_TEST(test_battery_canvas_change_is_transferred_by_the_scheduled_owner_once);
    RUN_TEST(test_unchanged_disconnected_idle_never_transfers);
    RUN_TEST(test_preview_boot_overload_and_settings_gates_defer_status_refresh);
    RUN_TEST(test_live_and_persisted_alp_keep_ownership_until_the_scheduled_expiry);
    RUN_TEST(test_abnormal_listening_hold_and_tail_use_real_deadline_wakes);
    RUN_TEST(test_connected_idle_is_not_repainted_by_the_disconnected_cadence);
    RUN_TEST(test_connection_changes_preserve_live_alp_and_release_to_current_owner);
    RUN_TEST(test_connected_v1_live_owner_survives_idle_ticks_then_disconnect_clears_it);
    RUN_TEST(test_disconnected_refresh_cadence_survives_millis_rollover);
    RUN_TEST(test_raw_idle_reports_allow_three_taps_to_update_disconnected_scan);
    RUN_TEST(test_raw_idle_reports_do_not_bypass_rejected_profile_persistence);
    RUN_TEST(test_raw_idle_reports_keep_persisted_alp_owner_during_profile_cycle);
    RUN_TEST(test_raw_idle_reports_reach_connected_profile_admission_without_early_feedback);
    RUN_TEST(test_idle_taps_under_phone_control_cannot_complete_a_profile_gesture_after_disconnect);
    RUN_TEST(test_raw_triple_tap_with_phone_connected_changes_nothing);
    return UNITY_END();
}
