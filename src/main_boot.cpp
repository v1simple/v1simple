
#include "main_internals.h"
#include "runtime_presentation_source.h"
#include "display.h"
#include "settings_keys.h"
#include "boot_metadata.h"
#include "littlefs_mount.h"
#include "esp_heap_caps.h"
#include "esp_core_dump.h"
#include <Arduino.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <nvs_flash.h>
#include <nvs.h>


const char* resetReasonToString(esp_reset_reason_t reason) {
    switch (reason) {
    case ESP_RST_POWERON:
        return "POWERON";
    case ESP_RST_SW:
        return "SW";
    case ESP_RST_PANIC:
        return "PANIC";
    case ESP_RST_INT_WDT:
        return "WDT_INT";
    case ESP_RST_TASK_WDT:
        return "WDT_TASK";
    case ESP_RST_WDT:
        return "WDT";
    case ESP_RST_DEEPSLEEP:
        return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:
        return "BROWNOUT";
    case ESP_RST_SDIO:
        return "SDIO";
    case ESP_RST_USB:
        return "USB";
    default:
        return "UNKNOWN";
    }
}


void logPanicBreadcrumbs() {
    esp_reset_reason_t reason = esp_reset_reason();
    bool isCrash =
        (reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT || reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT);

    if (!isCrash)
        return;

    Serial.println("\n!!! CRASH RECOVERY DETECTED !!!");
    Serial.printf("Reset reason: %s\n", resetReasonToString(reason));

    // Post-reset heap values are baseline only; the coredump holds the crash state.
    uint32_t freeHeap = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    uint32_t largestBlock = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT);
    uint32_t minFreeHeap = heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT);
    Serial.printf("Heap now: free=%lu, largest=%lu, minEver=%lu\n", (unsigned long)freeHeap,
                  (unsigned long)largestBlock, (unsigned long)minFreeHeap);

    esp_core_dump_summary_t summary;
    esp_err_t err = esp_core_dump_get_summary(&summary);
    if (err == ESP_OK) {
        Serial.println("Coredump found:");
        Serial.printf("  Crashed task: %s\n", summary.exc_task);
        Serial.printf("  Exception cause: %lu\n", (unsigned long)summary.ex_info.exc_cause);
        Serial.printf("  Exception PC: 0x%08lx\n", (unsigned long)summary.exc_pc);

        if (summary.exc_bt_info.depth > 0) {
            Serial.print("  Backtrace: ");
            for (int i = 0; i < summary.exc_bt_info.depth && i < 16; i++) {
                Serial.printf("0x%08lx ", (unsigned long)summary.exc_bt_info.bt[i]);
            }
            Serial.println();
        }
    } else {
        Serial.printf("No coredump available (err=%d) - check serial log for backtrace\n", err);
    }

    Serial.println("!!! END CRASH RECOVERY INFO !!!\n");

    // Storage is not initialized yet. Append and rotate in LittleFS to retain
    // recent crash history without letting a crash loop fill the partition.
    static constexpr size_t kPanicLogMaxBytes = 8192;
    if (fsmount::mountStorage()) { // never auto-format during panic logging
        if (LittleFS.exists("/panic.txt")) {
            File probe = LittleFS.open("/panic.txt", FILE_READ);
            const size_t existing = probe ? probe.size() : 0;
            if (probe) {
                probe.close();
            }
            if (existing >= kPanicLogMaxBytes) {
                LittleFS.remove("/panic.prev.txt");
                LittleFS.rename("/panic.txt", "/panic.prev.txt");
            }
        }

        File f = LittleFS.open("/panic.txt", FILE_APPEND);
        if (f) {
            // Boot IDs are unavailable before storage init; append order preserves sequence.
            f.printf("--- CRASH at boot (millis=%lu)\n", millis());
            f.printf("Reset reason: %s\n", resetReasonToString(reason));
            f.printf("Heap: free=%lu, largest=%lu, minEver=%lu\n", (unsigned long)freeHeap, (unsigned long)largestBlock,
                     (unsigned long)minFreeHeap);

            if (err == ESP_OK) {
                f.printf("Task: %s\n", summary.exc_task);
                f.printf("Exception cause: %lu\n", (unsigned long)summary.ex_info.exc_cause);
                f.printf("PC: 0x%08lx\n", (unsigned long)summary.exc_pc);
                if (summary.exc_bt_info.depth > 0) {
                    f.print("BT: ");
                    for (int i = 0; i < summary.exc_bt_info.depth && i < 16; i++) {
                        f.printf("0x%08lx ", (unsigned long)summary.exc_bt_info.bt[i]);
                    }
                    f.println();
                }
            } else {
                f.printf("No coredump available (err=%d)\n", static_cast<int>(err));
            }
            f.close();
            Serial.println("[PANIC] Appended to /panic.txt on LittleFS");
        }
        LittleFS.end(); // Release mount before storage manager takes ownership
    }
}


void nvsHealthCheck() {
    nvs_stats_t stats;
    if (nvs_get_stats(NULL, &stats) == ESP_OK) {
        if (stats.total_entries == 0) {
            Serial.println("[NVS] WARN: NVS reports zero total entries — partition may be corrupt");
            return;
        }
        uint32_t usedPct = (stats.used_entries * 100) / stats.total_entries;
        Serial.printf("[NVS] Entries: %lu/%lu used (%lu%%), namespaces: %lu, free: %lu\n",
                      (unsigned long)stats.used_entries, (unsigned long)stats.total_entries, (unsigned long)usedPct,
                      (unsigned long)stats.namespace_count, (unsigned long)stats.free_entries);

        if (usedPct > 80) {
            Serial.println("[NVS] WARN: NVS >80% full; deferring namespace cleanup until settings load resolves the "
                           "active namespace");
        }
    } else {
        Serial.println("[NVS] WARN: Could not get NVS stats");
    }
}


namespace {
uint32_t currentBootId = 0;
}

uint32_t nextBootId() {
    if (currentBootId) return currentBootId;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        currentBootId = BootMetadata::reserveBootId();
        if (currentBootId) return currentBootId;
        if (attempt != 2) delay(10);
    }
    if (!BootMetadata::recordUnidentifiedBoot())
        Serial.println("[Boot] WARN: could not record the gap in boot identities");
    Serial.println("[Boot] Boot ID unavailable; skipping per-boot logs");
    return 0;
}

ShutdownEvidence previousShutdownEvidence() {
    return BootMetadata::previousShutdown(currentBootId);
}

bool markCleanShutdown() {
    return BootMetadata::writeShutdownEvidence(currentBootId, true);
}

bool markUncleanShutdown() {
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (BootMetadata::writeShutdownEvidence(currentBootId, false)) return true;
        if (attempt != 2) delay(10);
    }
    Serial.println("[Battery] WARN: shutdown marker unavailable after abort");
    return false;
}

// Maintenance is a one-shot boot path: late WiFi startup after normal
// BLE/display/SD initialization may lack contiguous internal DMA memory.

bool requestMaintenanceBoot() {
    Preferences prefs;
    if (!prefs.begin("v1boot", false)) {
        return false;
    }
    const bool ok = prefs.putBool(kNvsMaintenanceBootReq, true) > 0;
    prefs.end();
    return ok;
}

bool readAndClearMaintenanceBootRequest(bool maintenanceIfUnavailable) {
    // Retry before the runtime chooses BLE or maintenance Wi-Fi. After that
    // boundary a pending request belongs to the next boot.
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        const auto result = BootMetadata::consumeMaintenanceRequest();
        if (result != BootMetadata::BootRequest::Unavailable)
            return result == BootMetadata::BootRequest::Maintenance;
        if (attempt != 2) delay(10);
    }
    Serial.println("[Boot] Maintenance request unavailable; preserving stored intent");
    return maintenanceIfUnavailable;
}

void fatalBootError(V1Display& display, RuntimePresentationSource& presentation, const char* message, bool displayAvailable) {
    Serial.printf("FATAL: %s\n", message);

    if (displayAvailable) {
        const auto inputs = presentation.captureForPaint();
        presentFatalBootFrame(display, inputs.context());
        Serial.println("Showing error on display, will restart in 10 seconds...");

        for (int i = 10; i > 0; i--) {
            Serial.printf("Restarting in %d...\n", i);
            delay(1000);
        }
    } else {
        Serial.println("Display unavailable. Restarting in 10 seconds...");
        delay(10000);
    }

    Serial.println("Restarting...");
    ESP.restart();
}
