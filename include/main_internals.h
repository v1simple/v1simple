#pragma once

#include <cstdint>
#include "boot_shutdown_evidence.h"
#include "esp_system.h" // esp_reset_reason_t

class StorageManager;
class TouchHandler;
class HealthJournal;
class ProductEventLog;
class SettingsManager;
class V1Display;
class RuntimePresentationSource;
struct DisplayPaintContext;

// The display is double buffered; painting alone leaves the panel unchanged.
template <typename DisplayT>
void presentFatalBootFrame(DisplayT& display, const DisplayPaintContext& context) {
    display.showDisconnected(context);
    display.flush();
}

const char* resetReasonToString(esp_reset_reason_t reason);

/// Log crash recovery breadcrumbs (heap stats, coredump) to Serial + LittleFS.
void logPanicBreadcrumbs();

/// Check NVS health and attempt cleanup if >80% full.
void nvsHealthCheck();

// Increments the persistent counter.
uint32_t nextBootId();

ShutdownEvidence previousShutdownEvidence();
bool markCleanShutdown();
bool markUncleanShutdown();
void finishCleanShutdown(HealthJournal& health);

/// Request that the next boot enter maintenance mode. Returns false if the
/// request could not be persisted to NVS.
bool requestMaintenanceBoot();

// Consumes the one-shot request; true selects maintenance instead of drive mode.
bool readAndClearMaintenanceBootRequest(bool maintenanceIfUnavailable = false);

/// Show fatal error on display (if available), wait, then restart.
void fatalBootError(V1Display& display, RuntimePresentationSource& presentation, const char* message, bool displayAvailable);

/// Stop and flush shared persistence services before a runtime tears down its
/// own transports. Returns true when final writes and the clean marker remain safe.
bool preparePersistenceForShutdown(ProductEventLog& events, SettingsManager& settings,
                                   bool detectorWriterSettled = true);

/// Bounded event drain before the final settings save for a controlled reboot. Returns
/// false only while a timed-out writer still owns storage; restart still wins.
bool stopEventWriterForRestart(ProductEventLog& events);

/// Restore shared persistence admission and the unclean marker after the
/// hardware shutdown tail returns without powering down or entering deep sleep.
void resumePersistenceAfterAbortedShutdown(ProductEventLog& events, HealthJournal& health);

void logBootStage(const char* stage, uint32_t setupStartMs, uint32_t& stageStartedMs);
void beginBootHealth(StorageManager& storage, HealthJournal& health, uint32_t& bootId, esp_reset_reason_t resetReason);
void initializeBootControls(TouchHandler& touch);

/// Emit the privacy-safe identity line shared by normal and maintenance boots.
void logBootIdentity(uint32_t bootId, esp_reset_reason_t resetReason);

/// Early setup diagnostics: serial settle, GPIO hold release, panic/NVS checks.
void initializeEarlyBootDiagnostics();

// Drive admits a frozen catalog on a background task and reconciles its result on the loop.
class V1DeviceStore;
void updateV1DeviceStoreConnection(bool connected);
void processV1DeviceStoreSave(uint32_t nowMs, StorageManager& storage, V1DeviceStore& devices,
                              bool connected = false);
void serviceV1DeviceStoreSaveCompletion(uint32_t nowMs, V1DeviceStore& devices);
// Call before acquiring the SD lock for an immediate write, restart, or shutdown.
bool settleV1DeviceStoreSave(V1DeviceStore& devices);
