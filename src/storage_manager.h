// Shared SD/LittleFS storage for profiles, audio, and persistence.

#pragma once
#ifndef STORAGE_MANAGER_H
#define STORAGE_MANAGER_H

#include "storage_access.h"
#include <LittleFS.h>
#include <atomic>
#include <esp_heap_caps.h>

// Waveshare 3.49 SD card pins (SDMMC interface)
#ifndef SD_MMC_CLK_PIN
#define SD_MMC_CLK_PIN 41
#endif
#ifndef SD_MMC_CMD_PIN
#define SD_MMC_CMD_PIN 39
#endif
#ifndef SD_MMC_D0_PIN
#define SD_MMC_D0_PIN 40
#endif

class StorageManager : public StorageAccess {
  public:
    StorageManager();

    // Mount storage (SD card preferred, LittleFS fallback)
    bool begin();

    bool isReady() const { return ready_; }
    bool isSDCard() const { return usingSDMMC_; }
    String statusText() const;

    fs::FS* getFilesystem() const { return fs_; }
    // Secondary LittleFS handle (available even when SD is primary)
    fs::FS* getLittleFS() const { return littlefsReady_ ? &LittleFS : nullptr; }

    // Thread-safe SD access mutex - MUST be held during all file operations
    // when multiple cores/tasks may access SD simultaneously
    SemaphoreHandle_t getSDMutex() const { return sdMutex_; }

    // WiFi can exhaust or fragment DMA-capable SRAM needed by SD_MMC. The
    // WiFi-secret SD lock sites in settings_nvs.cpp opt into this gate;
    // other normal-boot SD operations run with WiFi off and use the default false.
    static constexpr uint32_t MIN_DMA_FREE_FOR_SD = 16384; // 16KB total free
    static constexpr uint32_t MIN_DMA_BLOCK_FOR_SD = 2048; // 2KB largest block
    static constexpr uint32_t DMA_CHECK_CACHE_MS = 100;    // Cache check for 100ms

    struct DmaHeapCache {
        uint32_t freeDma;
        uint32_t largestDma;
        uint32_t lastCheckMs;
        bool valid;
    };
    static inline DmaHeapCache dmaCache_ = {0, 0, 0, false};

    static void updateDmaHeapCache() {
        dmaCache_.freeDma = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        dmaCache_.largestDma = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        dmaCache_.lastCheckMs = millis();
        dmaCache_.valid = true;
    }

    // All opt-in calls run on the main-loop task, so this cache is single-threaded.
    static bool hasDmaHeapForSD() {
        uint32_t now = millis();
        if (!dmaCache_.valid || (now - dmaCache_.lastCheckMs) > DMA_CHECK_CACHE_MS) {
            updateDmaHeapCache();
        }

        return (dmaCache_.freeDma >= MIN_DMA_FREE_FOR_SD) && (dmaCache_.largestDma >= MIN_DMA_BLOCK_FOR_SD);
    }

    // Core 0 writers and boot/shutdown may wait. Core 1 uses SDTryLock
    // and skips or defers optional work rather than blocking display updates.
    class SDLockBlocking : public SDLockGuard {
      public:
        explicit SDLockBlocking(SemaphoreHandle_t mutex, bool checkDmaHeap = false)
            : SDLockGuard(mutex, portMAX_DELAY, !checkDmaHeap || hasDmaHeapForSD()) {}
    };

    class SDLockTimed : public SDLockGuard {
      public:
        SDLockTimed(SemaphoreHandle_t mutex, uint32_t timeoutMs, bool checkDmaHeap = false)
            : SDLockGuard(mutex, pdMS_TO_TICKS(timeoutMs), !checkDmaHeap || hasDmaHeapForSD()) {}
    };

    class SDTryLock : public SDLockGuard {
      public:
        explicit SDTryLock(SemaphoreHandle_t mutex, bool checkDmaHeap = false)
            : SDLockGuard(mutex, 0, !checkDmaHeap || hasDmaHeapForSD()) {}
    };

  private:
    fs::FS* fs_;
    bool ready_;
    bool usingSDMMC_;
    bool littlefsReady_;
    SemaphoreHandle_t sdMutex_;
};

#endif // STORAGE_MANAGER_H
