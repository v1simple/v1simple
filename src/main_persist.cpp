/**
 * Periodic persistence helpers using rate limits and non-blocking SD access.
 */

#include "main_internals.h"
#include "modules/wifi/wifi_heap_guard_module.h"
#include "storage_manager.h"
#include "v1_devices.h"
#include <atomic>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <memory>
#ifndef UNIT_TEST
#include <esp_task_wdt.h>
#endif

#ifndef MALLOC_CAP_DMA
#define MALLOC_CAP_DMA (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#endif

namespace {
static constexpr uint32_t SAVE_DIAG_REPORT_INTERVAL_MS = 60000; // 60 seconds

// Normal-boot persistence runs with WiFi off. The AP-only calibrated floors
// remain as conservative SD headroom thresholds.
struct SaveDmaThresholds {
    uint32_t minFree = 0;
    uint32_t minBlock = 0;
};

struct SaveDiagStats {
    uint32_t attempts = 0;
    uint32_t success = 0;
    uint32_t fail = 0;
    uint32_t deferLowDma = 0;
    uint32_t deferSdBusy = 0;
    uint32_t minFreeOnSuccess = UINT32_MAX;
    uint32_t minBlockOnSuccess = UINT32_MAX;
    uint32_t minFreeOnFail = UINT32_MAX;
    uint32_t minBlockOnFail = UINT32_MAX;
    uint32_t minFreeOnDeferLow = UINT32_MAX;
    uint32_t minBlockOnDeferLow = UINT32_MAX;
    uint32_t deferRecoveries = 0;
    uint32_t lastDeferToSaveMs = 0;
    uint32_t maxDeferToSaveMs = 0;
    uint32_t lastReportMs = 0;
    uint32_t lastReportedAttempts = 0;
};

SaveDmaThresholds getSaveDmaThresholds() {
    SaveDmaThresholds thresholds{};
    thresholds.minFree = WifiHeapThresholds::kRuntimeMinFreeApOnly;
    thresholds.minBlock = WifiHeapThresholds::kRuntimeMinBlockApOnly;
    return thresholds;
}

// MALLOC_CAP_DMA is narrower than the pool used to set these floors, making
// this normal-boot gate intentionally conservative.
inline bool hasDmaHeadroomForBackgroundSave(uint32_t& freeDma, uint32_t& largestDma,
                                            const SaveDmaThresholds& thresholds) {
    freeDma = heap_caps_get_free_size(MALLOC_CAP_DMA);
    largestDma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    return (freeDma >= thresholds.minFree) && (largestDma >= thresholds.minBlock);
}

inline void noteMin(uint32_t& target, uint32_t sample) {
    if (sample < target) {
        target = sample;
    }
}

inline unsigned long sampleOrZero(uint32_t sample) {
    return static_cast<unsigned long>((sample == UINT32_MAX) ? 0 : sample);
}

void maybeLogSaveDiag(const char* tag, SaveDiagStats& stats, uint32_t nowMs) {
    if ((nowMs - stats.lastReportMs) < SAVE_DIAG_REPORT_INTERVAL_MS) {
        return;
    }
    if (stats.attempts == stats.lastReportedAttempts) {
        stats.lastReportMs = nowMs;
        return;
    }
    stats.lastReportMs = nowMs;
    stats.lastReportedAttempts = stats.attempts;
    Serial.printf(
        "[%s] SaveDiag attempts=%lu ok=%lu fail=%lu deferLow=%lu deferBusy=%lu minOk=%lu/%lu "
        "minFail=%lu/%lu minDeferLow=%lu/%lu recoveries=%lu lastDeferMs=%lu maxDeferMs=%lu\n",
        tag, static_cast<unsigned long>(stats.attempts), static_cast<unsigned long>(stats.success),
        static_cast<unsigned long>(stats.fail), static_cast<unsigned long>(stats.deferLowDma),
        static_cast<unsigned long>(stats.deferSdBusy), sampleOrZero(stats.minFreeOnSuccess),
        sampleOrZero(stats.minBlockOnSuccess), sampleOrZero(stats.minFreeOnFail),
        sampleOrZero(stats.minBlockOnFail), sampleOrZero(stats.minFreeOnDeferLow),
        sampleOrZero(stats.minBlockOnDeferLow), static_cast<unsigned long>(stats.deferRecoveries),
        static_cast<unsigned long>(stats.lastDeferToSaveMs), static_cast<unsigned long>(stats.maxDeferToSaveMs));
}
struct DirtySaveState {
    uint32_t lastSaveMs = 0;
    uint32_t lastAttemptMs = 0;
    uint32_t dirtySinceMs = 0;
    uint32_t deferredSinceMs = 0;
    SaveDiagStats diag;
};

constexpr char kDeviceStoreSaveTag[] = "V1DeviceStore";
constexpr uint32_t kDeviceStoreSaveIntervalMs = 5000;
constexpr uint32_t kDeviceStoreSaveRetryMs = 1000;
constexpr uint32_t kDeviceStoreWriterStackBytes = 8192;
constexpr UBaseType_t kDeviceStoreWriterPriority = 1;
constexpr uint32_t kDeviceStoreSettleTimeoutMs = 1500;
constexpr uint32_t kDeviceStoreSettlePollMs = 10;

enum class DeviceStoreSavePhase { Idle, Queued, Running, Cancelled, Complete };
enum class DeviceStoreSaveOutcome { Saved, Failed, LowDma, SdBusy, Cancelled };

struct DeviceStoreSaveAttempt {
    DeviceStoreSaveOutcome outcome = DeviceStoreSaveOutcome::Failed;
    bool sampledDma = false;
    uint32_t freeDma = 0;
    uint32_t largestDma = 0;
};

DirtySaveState deviceStoreSaveState;
std::atomic<bool> deviceStoreConnected{false};
std::atomic<DeviceStoreSavePhase> deviceStoreSavePhase{DeviceStoreSavePhase::Idle};
// Drive publishes the job before creating the worker. Only the worker may
// touch it until the completion is visible to Drive.
std::unique_ptr<V1DeviceStore::DriveSave> deviceStoreSaveJob;
DeviceStoreSaveAttempt deviceStoreSaveCompletion;

bool sampleDeviceStoreSaveDma(DeviceStoreSaveAttempt& attempt) {
    attempt.sampledDma = true;
    return hasDmaHeadroomForBackgroundSave(attempt.freeDma, attempt.largestDma, getSaveDmaThresholds());
}

void recordDeviceStoreSaveAttempt(uint32_t nowMs, const V1DeviceStore& devices, const DeviceStoreSaveAttempt& attempt) {
    auto& state = deviceStoreSaveState;
    const uint32_t dirtyAgeMs = state.dirtySinceMs == 0 ? 0 : nowMs - state.dirtySinceMs;
    switch (attempt.outcome) {
    case DeviceStoreSaveOutcome::Saved:
        if (state.deferredSinceMs != 0) {
            const uint32_t deferLatencyMs = nowMs - state.deferredSinceMs;
            state.diag.deferRecoveries++;
            state.diag.lastDeferToSaveMs = deferLatencyMs;
            if (deferLatencyMs > state.diag.maxDeferToSaveMs) {
                state.diag.maxDeferToSaveMs = deferLatencyMs;
            }
            Serial.printf("[%s] Save recovered after defer latency=%lus dirty=%lus\n", kDeviceStoreSaveTag,
                          static_cast<unsigned long>(deferLatencyMs / 1000),
                          static_cast<unsigned long>(dirtyAgeMs / 1000));
            state.deferredSinceMs = 0;
        }
        state.lastSaveMs = state.lastAttemptMs;
        if (!devices.hasPendingSave()) state.dirtySinceMs = 0;
        state.diag.success++;
        if (attempt.sampledDma) {
            noteMin(state.diag.minFreeOnSuccess, attempt.freeDma);
            noteMin(state.diag.minBlockOnSuccess, attempt.largestDma);
        }
        break;
    case DeviceStoreSaveOutcome::Failed:
        state.diag.fail++;
        if (attempt.sampledDma) {
            noteMin(state.diag.minFreeOnFail, attempt.freeDma);
            noteMin(state.diag.minBlockOnFail, attempt.largestDma);
        }
        Serial.printf("[%s] Save failed\n", kDeviceStoreSaveTag);
        break;
    case DeviceStoreSaveOutcome::LowDma: {
        state.diag.deferLowDma++;
        noteMin(state.diag.minFreeOnDeferLow, attempt.freeDma);
        noteMin(state.diag.minBlockOnDeferLow, attempt.largestDma);
        static uint32_t lastLowDmaLogMs = 0;
        if ((nowMs - lastLowDmaLogMs) >= 10000) {
            lastLowDmaLogMs = nowMs;
            const SaveDmaThresholds thresholds = getSaveDmaThresholds();
            Serial.printf("[%s] Save deferred (low DMA heap free=%lu block=%lu need>=%lu/%lu dirty=%lus)\n",
                          kDeviceStoreSaveTag, static_cast<unsigned long>(attempt.freeDma),
                          static_cast<unsigned long>(attempt.largestDma),
                          static_cast<unsigned long>(thresholds.minFree),
                          static_cast<unsigned long>(thresholds.minBlock),
                          static_cast<unsigned long>(dirtyAgeMs / 1000));
        }
        if (state.deferredSinceMs == 0) state.deferredSinceMs = nowMs;
        break;
    }
    case DeviceStoreSaveOutcome::SdBusy: {
        state.diag.deferSdBusy++;
        static uint32_t lastSaveSkipLogMs = 0;
        if ((nowMs - lastSaveSkipLogMs) >= 10000) {
            lastSaveSkipLogMs = nowMs;
            Serial.printf("[%s] Save deferred (SD busy)\n", kDeviceStoreSaveTag);
        }
        if (state.deferredSinceMs == 0) state.deferredSinceMs = nowMs;
        break;
    }
    case DeviceStoreSaveOutcome::Cancelled:
        break;
    }
    maybeLogSaveDiag(kDeviceStoreSaveTag, state.diag, nowMs);
}

void runDeviceStoreSave(void* context) {
    auto expected = DeviceStoreSavePhase::Queued;
    DeviceStoreSaveAttempt attempt;
    if (deviceStoreSavePhase.compare_exchange_strong(expected, DeviceStoreSavePhase::Running,
                                                     std::memory_order_acq_rel)) {
        auto& storage = *static_cast<StorageManager*>(context);
        if (storage.isReady() && storage.getFilesystem()) {
            // The worker resamples after allocating its stack. Its floors
            // are stricter than the SD lock's automatic heap check.
            if (deviceStoreConnected.load(std::memory_order_acquire) &&
                deviceStoreSaveJob->isOnboardMirrorOnly(storage)) {
                attempt.outcome = DeviceStoreSaveOutcome::Cancelled;
            } else if (storage.isSDCard() && !sampleDeviceStoreSaveDma(attempt)) {
                attempt.outcome = DeviceStoreSaveOutcome::LowDma;
            } else {
                const V1DeviceMutationResult result = deviceStoreSaveJob->write(storage, &deviceStoreConnected);
                if (result.fullyMirrored() || deviceStoreSaveJob->onboardMirrorDeferred()) {
                    attempt.outcome = DeviceStoreSaveOutcome::Saved;
                } else if (result.status == V1DeviceMutationStatus::Busy) {
                    attempt.outcome = DeviceStoreSaveOutcome::SdBusy;
                }
            }
        }
    } else {
        attempt.outcome = DeviceStoreSaveOutcome::Cancelled;
    }
    // A foreground caller may take the SD mutex after accepting this result.
    deviceStoreSaveCompletion = attempt;
    deviceStoreSavePhase.store(DeviceStoreSavePhase::Complete, std::memory_order_release);
    vTaskDelete(nullptr);
}
} // namespace

void serviceV1DeviceStoreSaveCompletion(uint32_t nowMs, V1DeviceStore& devices) {
    if (deviceStoreSavePhase.load(std::memory_order_acquire) != DeviceStoreSavePhase::Complete) return;
    devices.acceptDriveSave(*deviceStoreSaveJob);
    deviceStoreSaveJob.reset();
    recordDeviceStoreSaveAttempt(nowMs, devices, deviceStoreSaveCompletion);
    deviceStoreSavePhase.store(DeviceStoreSavePhase::Idle, std::memory_order_release);
}

bool settleV1DeviceStoreSave(V1DeviceStore& devices) {
    // If the task has not claimed the job, it may only publish cancellation.
    // Running transactions keep their existing primary and mirror ordering.
    auto expected = DeviceStoreSavePhase::Queued;
    deviceStoreSavePhase.compare_exchange_strong(expected, DeviceStoreSavePhase::Cancelled,
                                                std::memory_order_acq_rel);
    const uint32_t startedMs = millis();
    while (deviceStoreSavePhase.load(std::memory_order_acquire) == DeviceStoreSavePhase::Running) {
        if (static_cast<uint32_t>(millis() - startedMs) >= kDeviceStoreSettleTimeoutMs) {
            Serial.printf("[%s] Save still running at foreground deadline\n", kDeviceStoreSaveTag);
            return false;
        }
#ifndef UNIT_TEST
        (void)esp_task_wdt_reset();
#endif
        vTaskDelay(pdMS_TO_TICKS(kDeviceStoreSettlePollMs));
    }
    serviceV1DeviceStoreSaveCompletion(millis(), devices);
    return true;
}

void updateV1DeviceStoreConnection(bool connected) {
    deviceStoreConnected.store(connected, std::memory_order_release);
}

void processV1DeviceStoreSave(uint32_t nowMs, StorageManager& storage, V1DeviceStore& devices, bool connected) {
    updateV1DeviceStoreConnection(connected);
    auto& state = deviceStoreSaveState;
    if (!devices.hasPendingSave()) {
        state.dirtySinceMs = 0;
        state.deferredSinceMs = 0;
        return;
    }
    if (state.dirtySinceMs == 0) state.dirtySinceMs = nowMs;
    // With SD as the primary, Drive can durably save edits without exposing
    // connected input handling to the onboard flash mirror's erase latency.
    const bool deferOnboardMirror = connected && storage.isSDCard() && storage.getLittleFS();
    if (!devices.hasPendingDriveSave(deferOnboardMirror) || !storage.isReady() || !storage.getFilesystem() ||
        deviceStoreSavePhase.load(std::memory_order_acquire) != DeviceStoreSavePhase::Idle ||
        (nowMs - state.lastSaveMs) < kDeviceStoreSaveIntervalMs ||
        (nowMs - state.lastAttemptMs) < kDeviceStoreSaveRetryMs) {
        return;
    }

    state.diag.attempts++;
    state.lastAttemptMs = nowMs;
    DeviceStoreSaveAttempt attempt;
    if (storage.isSDCard() && !sampleDeviceStoreSaveDma(attempt)) {
        attempt.outcome = DeviceStoreSaveOutcome::LowDma;
        recordDeviceStoreSaveAttempt(nowMs, devices, attempt);
        return;
    }

    deviceStoreSaveJob = devices.captureDriveSave(deferOnboardMirror);
    if (deviceStoreSaveJob) {
        deviceStoreSavePhase.store(DeviceStoreSavePhase::Queued, std::memory_order_release);
        // The regular ESP32-S3 allocator uses internal RAM for the stack.
        // It also lets the idle task reclaim a finished worker without
        // allocating another task during cleanup.
        if (xTaskCreatePinnedToCore(runDeviceStoreSave, kDeviceStoreSaveTag, kDeviceStoreWriterStackBytes,
                                    &storage, kDeviceStoreWriterPriority, nullptr, 0) == pdPASS) {
            return;
        }
        deviceStoreSavePhase.store(DeviceStoreSavePhase::Idle, std::memory_order_release);
        deviceStoreSaveJob.reset();
    }
    recordDeviceStoreSaveAttempt(nowMs, devices, attempt);
}
