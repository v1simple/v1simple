/**
 * Shared boot diagnostics and persistence lifecycle helpers.
 * Runtime-specific BLE, OBD, WiFi, touch, and display work belongs to the
 * owning DriveRuntime or MaintenanceRuntime.
 */

#include "main_internals.h"

#include <Arduino.h>
#include <esp_task_wdt.h>

#include "battery_manager.h"
#include "ble_bond_backup_writer.h"
#include "build_metadata.h"
#include "config.h"
#include "display_driver.h"
#include "modules/event_log/product_event_log.h"
#include "modules/health/health_journal.h"
#include "settings.h"
#include "settings_internals.h"
#include "storage_manager.h"
#include "touch_handler.h"
#include "waveshare_349_hardware.h"

namespace {
void feedLoopTaskWatchdogDuringShutdown() {
    (void)esp_task_wdt_reset();
}
} // namespace

bool preparePersistenceForShutdown(ProductEventLog& events, SettingsManager& settings,
                                   bool detectorWriterSettled) {
    feedLoopTaskWatchdogDuringShutdown();
    const bool eventWriterReleased = events.stopAndFlush(millis(), 750);
    if (!eventWriterReleased) {
        Serial.println("[Battery] WARN: product-event cleanup timed out; skipping competing SD writes");
    }
    feedLoopTaskWatchdogDuringShutdown();

    shutdownBleBondBackupWriter(1500);
    feedLoopTaskWatchdogDuringShutdown();

    // Settings live in internal flash. A busy SD writer defers only their SD
    // backup, which resumes on the next boot.
    const bool sdAvailable = eventWriterReleased && detectorWriterSettled;
    Serial.println("[Battery] Saving settings...");
    const bool settingsCommitted = sdAvailable ? settings.save() : settings.saveDeferredBackup();
    if (!settingsCommitted) {
        Serial.println("[Battery] ERROR: Final settings NVS commit failed; shutdown remains unclean");
    }
    feedLoopTaskWatchdogDuringShutdown();

    shutdownDeferredSettingsBackupWriter(1500);
    feedLoopTaskWatchdogDuringShutdown();
    return sdAvailable && settingsCommitted;
}

bool stopEventWriterForRestart(ProductEventLog& events) {
    if (!events.stopAndFlush(millis(), 750)) {
        Serial.println("[ProductEvents] WARN: cleanup timed out; restart continuing without competing SD writes");
        return false;
    }
    return true;
}

void finishCleanShutdown(HealthJournal& health) {
    const bool recorded = markCleanShutdown();
    if (!recorded) Serial.println("[Boot] Final shutdown marker unavailable");
    health.end(millis(), recorded ? ShutdownEvidence::Clean : ShutdownEvidence::Unknown);
}

void resumePersistenceAfterAbortedShutdown(ProductEventLog& events, HealthJournal& health) {
    Serial.println("[Battery] Shutdown aborted; restoring persistence services...");
    markUncleanShutdown();
    health.resumeAfterAbortedShutdown(millis());
    if (events.enabled() && !events.resumeAfterAbortedShutdown(750)) {
        Serial.println("[ProductEvents] ERROR: writer admission could not be restored after shutdown abort");
    }
    resumeBleBondBackupWriterAfterAbortedShutdown();
    resumeDeferredSettingsBackupWriterAfterAbortedShutdown();
}

void logBootStage(const char* stage, uint32_t setupStartMs, uint32_t& stageStartedMs) {
    const uint32_t nowMs = millis();
    Serial.printf("[Boot] stage=%s delta=%lu total=%lu\n", stage,
                  static_cast<unsigned long>(nowMs - stageStartedMs),
                  static_cast<unsigned long>(nowMs - setupStartMs));
    stageStartedMs = nowMs;
}

void beginBootHealth(StorageManager& storage, HealthJournal& health, uint32_t& bootId, esp_reset_reason_t resetReason) {
    const uint32_t id = nextBootId();
    const auto previousShutdown = previousShutdownEvidence();
    bootId = id;
    HealthCounters::reset();
    const bool crashReset = resetReason == ESP_RST_PANIC || resetReason == ESP_RST_INT_WDT ||
                            resetReason == ESP_RST_TASK_WDT || resetReason == ESP_RST_WDT;
    fs::FS* internalFs = storage.getLittleFS();
    const bool panic = crashReset || (internalFs && (internalFs->exists("/panic.txt") ||
                                                    internalFs->exists("/panic.prev.txt")));
    (void)health.begin(storage, bootId, getRuntimeImageId(), resetReasonToString(resetReason),
                       previousShutdown, panic);
    Serial.printf("[Boot] Previous shutdown: %s\n", shutdownEvidenceName(health.previousShutdown()));
}

void initializeBootControls(TouchHandler& touch) {
    Serial.println("Initializing touch handler...");
    if (touch.begin()) {
        Serial.println("Touch handler initialized successfully");
    } else {
        Serial.println("[Touch] WARN: Touch handler failed to initialize - continuing anyway");
    }

    pinMode(BOOT_BUTTON_GPIO, INPUT_PULLUP);
}

void logBootIdentity(uint32_t bootId, esp_reset_reason_t resetReason) {
    Serial.printf("BOOT bootId=%lu uptimeMs=%lu reset=%s git=%s image=%s\n",
                  static_cast<unsigned long>(bootId), static_cast<unsigned long>(millis()),
                  resetReasonToString(resetReason), getBuildGitSha(), getRuntimeImageId());
}

void initializeEarlyBootDiagnostics() {
    delay(50);
    waveshare_349::hardware().prepareEarlyCandidates();

    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);
    delay(30);
    logPanicBreadcrumbs();
    nvsHealthCheck();
}
