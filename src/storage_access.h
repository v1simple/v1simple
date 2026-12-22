#pragma once

#include <Arduino.h>
#include <FS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "storage_path_status.h"

// Shared by the board and native storage managers. Each manager supplies its
// own admission checks before taking the SD mutex.
class StorageAccess {
  protected:
    class SDLockGuard {
      protected:
        SDLockGuard(SemaphoreHandle_t mutex, TickType_t timeout, bool allowed) {
            if (allowed && mutex && xSemaphoreTake(mutex, timeout) == pdTRUE) held_ = mutex;
        }
        ~SDLockGuard() { release(); }

      public:
        SDLockGuard(const SDLockGuard&) = delete;
        SDLockGuard& operator=(const SDLockGuard&) = delete;

        operator bool() const { return held_ != nullptr; }

        void release() {
            if (held_) {
                xSemaphoreGive(held_);
                held_ = nullptr;
            }
        }

      private:
        SemaphoreHandle_t held_ = nullptr;
    };

  public:
    static String rollbackPathFor(const char* livePath) {
        if (!livePath || livePath[0] == '\0') {
            return String("");
        }
        return String(livePath) + ".prev";
    }

    static bool promoteTempFileWithRollback(fs::FS& fs_, const char* tempPath, const char* livePath,
                                            const char* backupPath = nullptr) {
        if (!tempPath || tempPath[0] == '\0' || !livePath || livePath[0] == '\0') {
            return false;
        }

        String derivedBackupPath;
        const char* backupPathToUse = backupPath;
        if (!backupPathToUse || backupPathToUse[0] == '\0') {
            derivedBackupPath = rollbackPathFor(livePath);
            backupPathToUse = derivedBackupPath.c_str();
        }

        const StoragePathStatus liveStatus = storagePathStatus(fs_, livePath);
        if (liveStatus == StoragePathStatus::Unavailable) return false;
        const bool liveExists = liveStatus == StoragePathStatus::Present;
        if (liveExists) {
            if (!storageRemoveFileIfPresent(fs_, backupPathToUse)) return false;
            if (!fs_.rename(livePath, backupPathToUse)) {
                fs_.remove(tempPath);
                return false;
            }
        }

        if (!fs_.rename(tempPath, livePath)) {
            if (liveExists && storagePathStatus(fs_, livePath) == StoragePathStatus::Missing) {
                if (!fs_.rename(backupPathToUse, livePath)) {
                    Serial.printf("[Storage] promoteTempFileWithRollback: rollback failed %s -> %s\n", backupPathToUse,
                                  livePath);
                }
            }
            fs_.remove(tempPath);
            return false;
        }

        // Promotion is already committed. An unsuccessful cleanup may leave a
        // recovery copy, but must not report the committed write as a failure.
        storageRemoveFileIfPresent(fs_, backupPathToUse);

        return true;
    }
};
