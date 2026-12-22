#pragma once
#ifndef STORAGE_MANAGER_H
#define STORAGE_MANAGER_H

#include "../../src/storage_access.h"
#include <atomic>

class StorageManager : public StorageAccess {
public:
    StorageManager() = default;

    bool begin() { return ready_; }

    void reset() {
        ready_ = false;
        usingSdCard_ = false;
        littlefsReady_ = false;
        filesystem_ = nullptr;
        littlefs_ = nullptr;
        if (!sdMutex_) {
            sdMutex_ = xSemaphoreCreateMutex();
        }
    }

    void setFilesystem(fs::FS* filesystem, bool useSdCard = true) {
        filesystem_ = filesystem;
        ready_ = filesystem != nullptr;
        usingSdCard_ = ready_ && useSdCard;
    }

    void setLittleFS(fs::FS* filesystem) {
        littlefs_ = filesystem;
        littlefsReady_ = filesystem != nullptr;
    }

    bool isReady() const { return ready_; }
    bool isSDCard() const { return usingSdCard_; }
    String statusText() const { return ready_ ? (usingSdCard_ ? "SD" : "FS") : "offline"; }

    fs::FS* getFilesystem() const { return filesystem_; }
    fs::FS* getLittleFS() const { return littlefsReady_ ? littlefs_ : nullptr; }
    SemaphoreHandle_t getSDMutex() const { return sdMutex_; }

    struct MockSdLockState {
        uint32_t blockingAcquireCalls;
        uint32_t tryAcquireCalls;
        uint32_t failNextTryLockCount;
        bool failNextBlockingLock;
    };

    static inline MockSdLockState mockSdLockState{0, 0, 0, false};

    static void resetMockSdLockState() {
        mockSdLockState = MockSdLockState{0, 0, 0, false};
    }

    static bool hasDmaHeapForSD() { return true; }
    static void updateDmaHeapCache() {}

private:
    static bool allowBlockingLock() {
        ++mockSdLockState.blockingAcquireCalls;
        if (!mockSdLockState.failNextBlockingLock) return true;
        mockSdLockState.failNextBlockingLock = false;
        return false;
    }

    static bool allowTryLock() {
        ++mockSdLockState.tryAcquireCalls;
        if (!mockSdLockState.failNextTryLockCount) return true;
        --mockSdLockState.failNextTryLockCount;
        return false;
    }

public:
    class SDLockBlocking : public SDLockGuard {
    public:
        explicit SDLockBlocking(SemaphoreHandle_t mutex, bool = false)
            : SDLockGuard(mutex, portMAX_DELAY, allowBlockingLock()) {}
    };

    class SDLockTimed : public SDLockGuard {
    public:
        SDLockTimed(SemaphoreHandle_t mutex, uint32_t timeoutMs, bool = false)
            : SDLockGuard(mutex, pdMS_TO_TICKS(timeoutMs), allowBlockingLock()) {}
    };

    class SDTryLock : public SDLockGuard {
    public:
        explicit SDTryLock(SemaphoreHandle_t mutex, bool = false)
            : SDLockGuard(mutex, 0, allowTryLock()) {}
    };

private:
    bool ready_ = false;
    bool usingSdCard_ = false;
    bool littlefsReady_ = false;
    fs::FS* filesystem_ = nullptr;
    fs::FS* littlefs_ = nullptr;
    SemaphoreHandle_t sdMutex_ = xSemaphoreCreateMutex();
};

inline StorageManager storage;

#endif  // STORAGE_MANAGER_H
