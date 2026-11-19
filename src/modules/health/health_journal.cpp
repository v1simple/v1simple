#include "health_journal.h"

#include <algorithm>
#include <Arduino.h>
#include <FS.h>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "storage_manager.h"
#include "storage_path_status.h"

namespace {

constexpr uint32_t kHealthLockTimeoutMs = 500;
constexpr char kSchemaHeader[] = "# health_schema=1\n";

void copyToken(char* out, size_t capacity, const char* value) {
    if (!out || capacity == 0) {
        return;
    }
    size_t write = 0;
    for (const char* p = value ? value : "UNKNOWN"; *p != '\0' && write + 1 < capacity; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        out[write++] = (std::isalnum(c) || c == '_' || c == '-' || c == '.') ? static_cast<char>(c) : '_';
    }
    out[write] = '\0';
}

} // namespace

bool HealthJournal::begin(StorageManager& storage, uint32_t bootId, const char* imageId, const char* resetReason,
                          ShutdownEvidence previousShutdown, bool panicEvidencePresent) {
    storage_ = &storage;
    bootId_ = bootId;
    previousShutdown_ = previousShutdown;
    enabled_ = false;
    readyWritten_ = false;
    endWritten_ = false;

    if (bootId == 0 || !storage.isReady() || !storage.isSDCard() || !storage.getFilesystem()) {
        return false;
    }

    fs::FS& fs = *storage.getFilesystem();
    StorageManager::SDLockTimed lock(storage.getSDMutex(), kHealthLockTimeoutMs);
    if (!lock) {
        return false;
    }

    bool needsHeader = true;
    struct stat details {};
    const StoragePathStatus pathStatus = storagePathStatus(fs, kPath, &details);
    if (pathStatus == StoragePathStatus::Unavailable) {
        return false;
    }
    if (pathStatus == StoragePathStatus::Present) {
        if (!S_ISREG(details.st_mode) || details.st_size < 0 ||
            static_cast<uint64_t>(details.st_size) > UINT32_MAX) {
            return false;
        }
        File existing = fs.open(kPath, FILE_READ);
        if (!existing || existing.isDirectory()) {
            return false;
        }
        // VFS File::size() can report zero after its cached fstat fails even
        // though the read handle opened. Use the successful metadata probe.
        const size_t size = static_cast<size_t>(details.st_size);
        needsHeader = size == 0;
        int tail = '\n';
        if (size > 0) {
            // Reconcile the previous boot's last END/RESUME while validating
            // the append boundary. A returned power-off may have been unable
            // to revoke its flash receipt, or its final write may have failed.
            char suffix[257]{}; // One complete END or RESUME record fits here.
            const size_t bytes = std::min<size_t>(size, sizeof(suffix) - 1);
            if (!existing.seek(static_cast<uint32_t>(size - bytes)) ||
                existing.read(reinterpret_cast<uint8_t*>(suffix), bytes) != bytes) {
                existing.close();
                return false;
            }
            tail = suffix[bytes - 1];
            if (tail != '\n' && previousShutdown_ == ShutdownEvidence::Clean) {
                previousShutdown_ = ShutdownEvidence::Unknown;
            } else if (tail == '\n') {
                suffix[bytes - 1] = '\0';
                const char* line = std::strrchr(suffix, '\n');
                line = line ? line + 1 : suffix;
                char prefix[48];
                const auto previousId = static_cast<unsigned long>(bootId - 1);
                std::snprintf(prefix, sizeof(prefix), "RESUME,boot=%lu,", previousId);
                if (std::strncmp(line, prefix, std::strlen(prefix)) == 0) {
                    previousShutdown_ = ShutdownEvidence::Unclean;
                } else {
                    std::snprintf(prefix, sizeof(prefix), "END,boot=%lu,", previousId);
                    if (std::strncmp(line, prefix, std::strlen(prefix)) == 0 && std::strstr(line, ",result=UNKNOWN,"))
                        previousShutdown_ = ShutdownEvidence::Unknown;
                }
            }
        }
        existing.close();
        if (tail != '\n' || size >= kMaxBytes) {
            if (!storageRemoveFileIfPresent(fs, kPreviousPath)) {
                return false;
            }
            if (!fs.rename(kPath, kPreviousPath)) {
                return false;
            }
            needsHeader = true;
        }
    }

    File file = fs.open(kPath, FILE_APPEND);
    if (!file) {
        return false;
    }
    if (needsHeader && file.write(reinterpret_cast<const uint8_t*>(kSchemaHeader), sizeof(kSchemaHeader) - 1) !=
                           sizeof(kSchemaHeader) - 1) {
        file.close();
        return false;
    }

    char image[80];
    char reset[32];
    copyToken(image, sizeof(image), imageId);
    copyToken(reset, sizeof(reset), resetReason);
    char line[256];
    const int length = std::snprintf(line, sizeof(line),
                                     "BOOT,boot=%lu,image=%s,reset=%s,previous=%s,panic=%s\n",
                                     static_cast<unsigned long>(bootId), image, reset,
                                     shutdownEvidenceName(previousShutdown_),
                                     panicEvidencePresent ? "PRESENT" : "NONE");
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(line) ||
        file.write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(length)) !=
            static_cast<size_t>(length)) {
        file.close();
        return false;
    }
    file.flush();
    file.close();
    enabled_ = true;
    return true;
}

void HealthJournal::ready(uint32_t nowMs) {
    if (!enabled_ || readyWritten_) {
        return;
    }
    char line[96];
    const int length = std::snprintf(line, sizeof(line), "READY,boot=%lu,ms=%lu\n",
                                     static_cast<unsigned long>(bootId_), static_cast<unsigned long>(nowMs));
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(line) ||
        !appendLine(line, static_cast<size_t>(length))) {
        disable();
        return;
    }
    readyWritten_ = true;
}

void HealthJournal::end(uint32_t nowMs, ShutdownEvidence result) {
    if (!enabled_ || endWritten_) {
        return;
    }
    char line[256];
    const int length =
        std::snprintf(line, sizeof(line),
                      "END,boot=%lu,ms=%lu,result=%s,input_drop=%lu,event_drop=%lu,"
                      "event_shutdown_fail=%lu,event_retention_full=%lu\n",
                      static_cast<unsigned long>(bootId_), static_cast<unsigned long>(nowMs),
                      shutdownEvidenceName(result), static_cast<unsigned long>(HealthCounters::inputDrops()),
                      static_cast<unsigned long>(HealthCounters::eventDrops()),
                      static_cast<unsigned long>(HealthCounters::eventShutdownFailures()),
                      static_cast<unsigned long>(HealthCounters::eventRetentionExhaustions()));
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(line) ||
        !appendLine(line, static_cast<size_t>(length))) {
        disable();
        return;
    }
    endWritten_ = true;
}

void HealthJournal::resumeAfterAbortedShutdown(uint32_t nowMs) {
    if (!enabled_ || !endWritten_) {
        return;
    }
    char line[96];
    const int length = std::snprintf(line, sizeof(line), "RESUME,boot=%lu,ms=%lu\n",
                                     static_cast<unsigned long>(bootId_), static_cast<unsigned long>(nowMs));
    if (length <= 0 || static_cast<size_t>(length) >= sizeof(line) ||
        !appendLine(line, static_cast<size_t>(length))) {
        disable();
        return;
    }
    endWritten_ = false;
}

bool HealthJournal::appendLine(const char* line, size_t length) {
    if (!storage_ || !storage_->getFilesystem()) {
        return false;
    }
    StorageManager::SDLockTimed lock(storage_->getSDMutex(), kHealthLockTimeoutMs);
    if (!lock) {
        return false;
    }
    File file = storage_->getFilesystem()->open(kPath, FILE_APPEND);
    if (!file) {
        return false;
    }
    const bool ok = file.write(reinterpret_cast<const uint8_t*>(line), length) == length;
    if (ok) {
        file.flush();
    }
    file.close();
    return ok;
}

void HealthJournal::disable() {
    enabled_ = false;
#ifndef UNIT_TEST
    Serial.println("[Health] SD journal disabled for this boot");
#endif
}
