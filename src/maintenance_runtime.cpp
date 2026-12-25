#include "maintenance_runtime.h"

#include <ArduinoJson.h>
#include <driver/gpio.h>
#include <esp_heap_caps.h>

#include "audio_beep.h"
#include "battery_manager.h"
#include "ble_bond_backup_writer.h"
#include "ble_client.h"
#include "build_metadata.h"
#include "config.h"
#include "display.h"
#include "main_internals.h"
#include "modules/auto_push/auto_push_module.h"
#include "modules/display/display_preview_module.h"
#include "modules/gps/gps_runtime_module.h"
#include "modules/health/health_journal.h"
#include "modules/event_log/product_event_log.h"
#include "modules/obd/obd_runtime_module.h"
#include "modules/power/power_module.h"
#include "modules/quiet/quiet_coordinator_module.h"
#include "modules/speed/speed_source_selector.h"
#include "packet_parser.h"
#include "persistent_bootstrap.h"
#include "settings.h"
#include "storage_manager.h"
#include "touch_handler.h"
#include "v1_devices.h"
#include "v1_profiles.h"
#include "wifi_manager.h"

namespace {
constexpr uint32_t kMaintenanceExitLongPressMs = 4000UL;
}

MaintenanceRuntime::MaintenanceRuntime(WiFiManager& wifi, SettingsManager& settings, RuntimePresentationSource& presentation, V1ProfileManager& profiles,
                                       V1DeviceStore& devices, StorageManager& storage, V1Display& display,
                                       DisplayPreviewModule& preview, PowerModule& power, BatteryManager& battery,
                                       TouchHandler& touch,
                                       V1BLEClient& ble, PacketParser& parser, AutoPushModule& autoPush,
                                       ObdRuntimeModule& obd, SpeedSourceSelector& speed, GpsRuntimeModule& gps,
                                       QuietCoordinatorModule& quiet, ProductEventLog& events, HealthJournal& health,
                                       MainRuntimeState& state)
    : wifi_(wifi), settings_(settings), presentation_(presentation), profiles_(profiles), devices_(devices), storage_(storage), display_(display),
      preview_(preview), power_(power), battery_(battery), touch_(touch), ble_(ble), parser_(parser),
      autoPush_(autoPush), obd_(obd),
      speed_(speed), gps_(gps), quiet_(quiet), events_(events), health_(health), state_(state),
      wifiOrchestrator_(wifi, ble, parser) {}

void MaintenanceRuntime::logHeapSnapshot(const char* stage) const {
    const uint32_t freeInternal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const uint32_t largestInternal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const uint32_t freeDma = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    const uint32_t largestDma =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    Serial.printf("[MaintBoot] heap stage=%s freeInternal=%lu largestInternal=%lu freeDma=%lu largestDma=%lu\n",
                  stage, static_cast<unsigned long>(freeInternal), static_cast<unsigned long>(largestInternal),
                  static_cast<unsigned long>(freeDma), static_cast<unsigned long>(largestDma));
}

void MaintenanceRuntime::appendStatus(JsonObject obj, void* context) {
    auto& self = *static_cast<MaintenanceRuntime*>(context);
    obj["maintenanceBoot"] = self.active_;
    obj["maintenanceBootUptimeMs"] = self.active_ && self.state_.maintenanceBootStartedMs != 0
                                          ? static_cast<uint32_t>(millis() - self.state_.maintenanceBootStartedMs)
                                          : 0;
    obj["maintenanceBootTimeoutMs"] = MainRuntimePolicy::MaintenanceBootTimeoutMs;

    const QuietCommittedState quietCommitted = self.quiet_.getCommittedState();
    const QuietDesiredState& quietDesired = self.quiet_.getDesiredState();
    const QuietPresentationState& quietPresentation = self.quiet_.getPresentationState();

    JsonObject quietObj = obj["quiet"].to<JsonObject>();
    JsonObject desiredObj = quietObj["desired"].to<JsonObject>();
    desiredObj["muteOwner"] = quietOwnerName(quietDesired.muteOwner);
    desiredObj["muteOwnerRaw"] = static_cast<uint8_t>(quietDesired.muteOwner);
    desiredObj["mutePending"] = quietDesired.mutePending;
    desiredObj["mute"] = quietDesired.mute;
    desiredObj["volumeOwner"] = quietOwnerName(quietDesired.volumeOwner);
    desiredObj["volumeOwnerRaw"] = static_cast<uint8_t>(quietDesired.volumeOwner);
    desiredObj["volumePending"] = quietDesired.volumePending;
    desiredObj["volume"] = quietDesired.volume;
    desiredObj["muteVolume"] = quietDesired.muteVolume;

    JsonObject committedObj = quietObj["committed"].to<JsonObject>();
    committedObj["connected"] = quietCommitted.connected;
    committedObj["hasDisplayState"] = quietCommitted.hasDisplayState;
    committedObj["muted"] = quietCommitted.muted;
    committedObj["mainVolume"] = quietCommitted.mainVolume;
    committedObj["muteVolume"] = quietCommitted.muteVolume;

    JsonObject presentationObj = quietObj["presentation"].to<JsonObject>();
    presentationObj["activeMuteOwner"] = quietOwnerName(quietPresentation.activeMuteOwner);
    presentationObj["activeMuteOwnerRaw"] = static_cast<uint8_t>(quietPresentation.activeMuteOwner);
    presentationObj["activeVolumeOwner"] = quietOwnerName(quietPresentation.activeVolumeOwner);
    presentationObj["activeVolumeOwnerRaw"] = static_cast<uint8_t>(quietPresentation.activeVolumeOwner);
    presentationObj["speedVolZeroActive"] = quietPresentation.speedVolZeroActive;
    presentationObj["voiceSuppressed"] = quietPresentation.voiceSuppressed;
    presentationObj["voiceAllowVolZeroBypass"] = quietPresentation.voiceAllowVolZeroBypass;
    presentationObj["effectiveMuted"] = quietPresentation.effectiveMuted;
}

void MaintenanceRuntime::configureWebApi() {
    wifi_.setMaintenanceDependencies(ble_, display_, preview_, battery_, events_, health_);
    wifi_.setMaintenanceDownloadPoll(
        [](void* context) { return static_cast<MaintenanceRuntime*>(context)->pollDownloadControls(); }, this);
    wifi_.setProfilePresentationCallback(
        [](int slot, void* context) { static_cast<MaintenanceRuntime*>(context)->presentProfileIndicator(slot); }, this);
    wifi_.setObdDependencies(&obd_, &speed_);
    wifi_.setGpsRuntime(&gps_);
    wifiOrchestrator_.ensureCallbacksConfigured();
    if (!statusCallbackConfigured_) {
        wifi_.appendStatusCallback(appendStatus, this);
        statusCallbackConfigured_ = true;
    }
}

void MaintenanceRuntime::initializeTouchAndDisplayControls() {
    Serial.println("Initializing touch handler...");
    if (touch_.begin(17, 18, AXS_TOUCH_ADDR, -1)) {
        Serial.println("Touch handler initialized successfully");
    } else {
        Serial.println("[Touch] WARN: Touch handler failed to initialize - continuing anyway");
    }

    pinMode(BOOT_BUTTON_GPIO, INPUT_PULLUP);
    appliedBrightness_ = settings_.get().brightness;
    display_.setBrightness(appliedBrightness_);
    Serial.printf("[Settings] Applied saved brightness: %d\n", appliedBrightness_);
}

bool MaintenanceRuntime::preservedPanicEvidencePresent(esp_reset_reason_t resetReason) const {
    const bool crashReset = resetReason == ESP_RST_PANIC || resetReason == ESP_RST_INT_WDT ||
                            resetReason == ESP_RST_TASK_WDT || resetReason == ESP_RST_WDT;
    fs::FS* internalFs = storage_.getLittleFS();
    return crashReset || (internalFs && (internalFs->exists("/panic.txt") || internalFs->exists("/panic.prev.txt")));
}

void MaintenanceRuntime::initializeStorageAndProfiles() {
    const PersistentBootstrapEffects effects{
        this,
        [](void*) {
            Serial.println("[Setup] Maintenance boot: skipping audio buffer/voice init");
        },
        [](void* context) {
            auto& self = *static_cast<MaintenanceRuntime*>(context);
            self.display_.updateColorTheme(makeDisplayStyleView(self.settings_));
            self.display_.setBrightness(self.settings_.get().brightness);
        },
    };
    PersistentBootstrap::run(storage_, settings_, profiles_, devices_, effects);

    // GPS settings remain editable and durable in maintenance, but the live
    // UART/parser belongs exclusively to the normal-drive runtime.
    Serial.println("[Setup] Maintenance boot: skipping GPS UART/parser init");
}

void MaintenanceRuntime::start(uint32_t setupStartMs, esp_reset_reason_t resetReason) {
    if (active_) {
        return;
    }

    uint32_t stageStartedMs = millis();
    const auto logBootStage = [&](const char* stage) {
        const uint32_t nowMs = millis();
        Serial.printf("[Boot] stage=%s delta=%lu total=%lu\n", stage,
                      static_cast<unsigned long>(nowMs - stageStartedMs),
                      static_cast<unsigned long>(nowMs - setupStartMs));
        stageStartedMs = nowMs;
    };

    initializeStorageAndProfiles();

    const uint32_t bootId = nextBootId();
    const auto previousShutdown = previousShutdownEvidence();
    bootId_ = bootId;
    HealthCounters::reset();
    (void)health_.begin(storage_, bootId, getRuntimeImageId(), resetReasonToString(resetReason),
                        previousShutdown, preservedPanicEvidencePresent(resetReason));
    Serial.printf("[Boot] Previous shutdown: %s\n", shutdownEvidenceName(health_.previousShutdown()));
    logBootIdentity(bootId, resetReason);
    Serial.println("[MaintBoot] request consumed; entering maintenance boot");
    logBootStage("storage");

    Serial.printf("[MaintBoot] active bootId=%lu reset=%s timeoutMs=%lu maxSessionMs=%lu\n",
                  static_cast<unsigned long>(bootId), resetReasonToString(resetReason),
                  static_cast<unsigned long>(MainRuntimePolicy::MaintenanceBootTimeoutMs),
                  static_cast<unsigned long>(MainRuntimePolicy::MaintenanceBootMaxSessionMs));

    active_ = true;
    state_.maintenanceBootActive = true;
    wifi_.setMaintenanceBootMode(true);
    power_.setLifecycle(*this);

    logHeapSnapshot("pre_wifi");
    configureWebApi();
    initializeTouchAndDisplayControls();
    logBootStage("maintenance_touch");

    const uint32_t wifiStartMs = millis();
    const bool wifiStarted = MaintenanceWifiCoordinator::start(*this);
    Serial.printf("[MaintBoot] wifi_start ok=%s elapsedMs=%lu\n", wifiStarted ? "true" : "false",
                  static_cast<unsigned long>(millis() - wifiStartMs));
    logHeapSnapshot(wifiStarted ? "post_wifi" : "wifi_start_failed");
    logBootStage("maintenance_wifi");

    state_.bootReady = true;
    health_.ready(millis());
    const uint32_t sessionStartMs = millis();
    state_.maintenanceBootSessionStartedMs = sessionStartMs == 0 ? 1UL : sessionStartMs;
    state_.maintenanceLastUiActivityMs = 0;
    state_.maintenanceBootStartedMs = state_.maintenanceBootSessionStartedMs;
    Serial.printf("[MaintBoot] setup total: %lu ms\n", static_cast<unsigned long>(millis() - setupStartMs));
}

void MaintenanceRuntime::servicePowerDisplayOwnership(uint32_t nowMs) {
    if (power_.ownsDisplayPresentation()) {
        power_.restoreCriticalBatteryWarning();
        if (preview_.isRunning()) {
            preview_.cancel();
        }
        (void)preview_.consumeEnded();
        return;
    }

    if (!power_.consumeDisplayRestoreRequest()) {
        return;
    }

    const bool restoreBrightness = power_.consumeDisplayBrightnessRestoreRequest();
    if (preview_.isRunning()) {
        preview_.cancel();
    }
    (void)preview_.consumeEnded();
    display_.forceNextRedraw();

    const bool stationMode = wifi_.isConnected();
    const String ip = stationMode ? wifi_.getIPAddress() : wifi_.getAPIPAddress();
    {
        const auto inputs = presentation_.captureForPaint();
        display_.showMaintenanceMode(inputs.context(), ip.c_str(), stationMode);
    }
    if (restoreBrightness) {
        const uint8_t savedBrightness = settings_.get().brightness;
        display_.setBrightness(savedBrightness);
        Serial.printf("[Power] Restored display brightness=%u after shutdown abort\n",
                      static_cast<unsigned>(savedBrightness));
    }
    (void)nowMs;
}

void MaintenanceRuntime::restartNormal(const char* reason) {
    if (!wifi_.acknowledgeDeliveredSettingsOperationReturn()) {
        Serial.println("[MaintBoot] normal restart blocked: operation return acknowledgement unavailable");
        return;
    }
    Serial.printf("[MaintBoot] %s -> rebooting normal runtime\n", reason);
    const bool persistenceSafe = stopEventWriterForRestart(events_);
    if (persistenceSafe) {
        if (settings_.save()) {
            finishCleanShutdown(health_);
        } else {
            Serial.println("[MaintBoot] WARN: settings save failed; restart continuing unclean");
        }
    } else {
        // As in Drive, commit to internal flash and leave the SD backup for the next boot.
        const bool saved = settings_.saveDeferredBackup();
        Serial.printf("[MaintBoot] WARN: restart continuing without SD writes; settings %s\n",
                      saved ? "saved" : "save failed");
    }
    ESP.restart();
}

bool MaintenanceRuntime::usbConfigurationAllowed() const {
    return active_ && state_.bootReady && !power_.ownsDisplayPresentation();
}

void MaintenanceRuntime::requestUsbNormalBoot() {
    if (usbConfigurationAllowed()) restartNormal("USB profile session complete");
}

void MaintenanceRuntime::recordUsbActivity(uint32_t nowMs) {
    if (active_) state_.maintenanceLastUiActivityMs = nowMs == 0 ? 1 : nowMs;
}

bool MaintenanceRuntime::startMaintenanceWifi() {
    return wifi_.startSetupMode(false);
}

void MaintenanceRuntime::processMaintenanceWifi() {
    wifi_.process();
}

WifiMaintenanceRecoveryResult MaintenanceRuntime::evaluateMaintenanceWifiRecovery(uint32_t nowMs) {
    WifiMaintenanceRecoveryInput recoveryInput;
    recoveryInput.maintenanceBootActive = true;
    recoveryInput.wifiServiceReachable = wifi_.isWifiServiceReachable();
    recoveryInput.nowMs = nowMs;
    return wifiRecovery_.evaluate(recoveryInput);
}

void MaintenanceRuntime::restartMaintenanceWifi(uint32_t attemptNumber) {
    Serial.printf("[MaintBoot] wifi service down - restart attempt %lu\n",
                  static_cast<unsigned long>(attemptNumber));
    const bool restarted = wifi_.startSetupMode(false);
    Serial.printf("[MaintBoot] wifi_restart ok=%s\n", restarted ? "true" : "false");
}

bool MaintenanceRuntime::maintenanceWifiActive() const {
    return wifi_.isWifiServiceActive();
}

void MaintenanceRuntime::stopMaintenanceWifi(const char* reason) {
    wifi_.stopSetupMode(true, reason);
}

bool MaintenanceRuntime::pollExitButton(uint32_t nowMs, bool powerPresentationOwned) {
    const bool bootPressed = digitalRead(BOOT_BUTTON_GPIO) == LOW;
    if (powerPresentationOwned) {
        bootButtonTracking_ = false;
        bootButtonReleaseRequired_ = true;
        exitRequestFired_ = false;
    } else if (bootButtonReleaseRequired_) {
        if (!bootPressed) {
            bootButtonReleaseRequired_ = false;
        }
    } else if (!bootPressed) {
        bootButtonTracking_ = false;
        exitRequestFired_ = false;
    } else if (!bootButtonTracking_) {
        bootButtonTracking_ = true;
        bootButtonPressStartMs_ = nowMs;
        exitRequestFired_ = false;
    } else if (!exitRequestFired_ &&
               static_cast<uint32_t>(nowMs - bootButtonPressStartMs_) >= kMaintenanceExitLongPressMs) {
        exitRequestFired_ = true;
        return true;
    }
    return false;
}

bool MaintenanceRuntime::pollDownloadControls() {
    if (downloadControl_ == DownloadControl::None) {
        if (power_.pollPowerButton()) {
            downloadControl_ = DownloadControl::Power;
        } else if (pollExitButton(millis(), power_.ownsDisplayPresentation())) {
            downloadControl_ = DownloadControl::Exit;
        }
    }
    return downloadControl_ != DownloadControl::None;
}

void MaintenanceRuntime::tick(uint32_t nowMs) {
    if (!active_) {
        return;
    }

    audio_process_amp_timeout();
    power_.process();
    servicePowerDisplayOwnership(nowMs);
    const bool powerPresentationOwned = power_.ownsDisplayPresentation();
    MaintenanceWifiCoordinator::service(*this, nowMs, powerPresentationOwned);
    // The socket owner can sample input but must unwind the request before
    // the normal power or restart path can change network/storage lifetimes.
    if (downloadControl_ != DownloadControl::None) {
        const auto control = downloadControl_;
        downloadControl_ = DownloadControl::None;
        if (control == DownloadControl::Power) {
            power_.performShutdown();
        } else {
            restartNormal("BOOT long-press exit");
        }
        return;
    }

    profiles_.serviceRecovery(nowMs);
    if (!devices_.catalogReadable() && storage_.isSDCard()) {
        StorageManager::SDTryLock lock(storage_.getSDMutex(), /*checkDmaHeap=*/true);
        if (lock) devices_.serviceRecovery(nowMs);
    } else {
        devices_.serviceRecovery(nowMs);
    }
    settings_.serviceDeferredPersist(nowMs);
    settings_.serviceDeferredBackup(nowMs);

    // Recovery and backup uploads can replace settings after maintenance has
    // started. Apply their brightness through the same periodic owner, once
    // the settings are authoritative and the display is available.
    if (!powerPresentationOwned && !settings_.recoveryPending() &&
        appliedBrightness_ != settings_.get().brightness) {
        appliedBrightness_ = settings_.get().brightness;
        display_.setBrightness(appliedBrightness_);
    }

    const bool stationConnected = wifi_.isConnected();
    const String ip = stationConnected ? wifi_.getIPAddress() : wifi_.getAPIPAddress();
    const bool previewRunning = preview_.isRunning();
    if (!powerPresentationOwned && !previewRunning && (ip != shownIp_ || stationConnected != shownStation_)) {
        {
            const auto inputs = presentation_.captureForPaint();
            display_.showMaintenanceMode(inputs.context(), ip.c_str(), stationConnected);
        }
    }
    shownIp_ = ip;
    shownStation_ = stationConnected;

    if (!powerPresentationOwned && previewRunning) {
        preview_.update();
    }
    if (!powerPresentationOwned && preview_.consumeEnded()) {
        {
            const auto inputs = presentation_.captureForPaint();
            display_.showMaintenanceMode(inputs.context(), ip.c_str(), stationConnected);
        }
    }

    if (!idleHeapLogged_ && state_.maintenanceBootSessionStartedMs != 0 &&
        static_cast<uint32_t>(nowMs - state_.maintenanceBootSessionStartedMs) >= 5000UL) {
        idleHeapLogged_ = true;
        logHeapSnapshot("idle_5s");
    }

    if (pollExitButton(millis(), powerPresentationOwned)) {
        restartNormal("BOOT long-press exit");
    }

    if (wifi_.isUiActive(MainRuntimePolicy::MaintenanceUiActivityProbeMs)) {
        state_.maintenanceLastUiActivityMs = nowMs == 0 ? 1UL : nowMs;
    }

    MainRuntimePolicy::MaintenanceSessionInput sessionInput;
    sessionInput.nowMs = nowMs;
    sessionInput.sessionStartedMs = state_.maintenanceBootSessionStartedMs;
    sessionInput.lastUiActivityMs = state_.maintenanceLastUiActivityMs;
    sessionInput.sessionActive = state_.maintenanceBootSessionStartedMs != 0;
    const MainRuntimePolicy::MaintenanceSessionDecision session =
        MainRuntimePolicy::evaluateMaintenanceSession(sessionInput);
    state_.maintenanceBootStartedMs = session.deadlineAnchorMs;

    // Let the pending voltage check decide shutdown first. The original
    // timeout is still due if the battery recovers.
    if (session.shouldReboot && !powerPresentationOwned) {
        Serial.printf("[MaintBoot] timeout reason=%s sessionMs=%lu idleMs=%lu\n",
                      session.maxSessionReached ? "max_session" : "idle",
                      static_cast<unsigned long>(session.elapsedSinceStartMs),
                      static_cast<unsigned long>(session.elapsedSinceActivityMs));
        restartNormal("timeout");
    }

    vTaskDelay(pdMS_TO_TICKS(1));
}

void MaintenanceRuntime::stop() {
    if (!active_) {
        return;
    }
    MaintenanceWifiCoordinator::stop(*this, "maintenance_stop");
    active_ = false;
    state_.maintenanceBootActive = false;
    wifi_.setMaintenanceBootMode(false);
}

bool MaintenanceRuntime::preparePersistenceForShutdownPhase() {
    return preparePersistenceForShutdown(events_, settings_);
}

void MaintenanceRuntime::stopMaintenanceWifiForShutdown() {
    Serial.println("[Battery] Stopping WiFi after shutdown flush...");
    wifi_.stopSetupMode(true, "poweroff");
    delay(100);
}

void MaintenanceRuntime::writeCleanShutdownMarker() {
    Serial.println("[Battery] Writing clean-shutdown marker...");
    finishCleanShutdown(health_);
}

void MaintenanceRuntime::resumePersistenceAfterAbortedShutdownPhase() {
    resumePersistenceAfterAbortedShutdown(events_, health_);
}

void MaintenanceRuntime::resumeMaintenanceWifiAfterAbortedShutdown() {
    const bool restored = wifi_.startSetupMode(false);
    Serial.printf("[Battery] Maintenance WiFi restore ok=%s\n", restored ? "true" : "false");
}

void MaintenanceRuntime::prepareForShutdown() {
    RuntimeServiceLifecycleCoordinator::prepareMaintenance(*this);
}

void MaintenanceRuntime::resumeAfterAbortedShutdown() {
    RuntimeServiceLifecycleCoordinator::resumeMaintenance(*this);
}

void MaintenanceRuntime::presentProfileIndicator(int slot) {
    display_.setProfileIndicatorSlot(slot, static_cast<uint32_t>(millis()));
    const auto inputs = presentation_.captureForPaint();
    display_.drawProfileIndicator(inputs.context());
}
