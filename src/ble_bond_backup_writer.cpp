#include "ble_bond_backup_writer.h"

#include "ble_bond_backup_store.h"
#include "psram_freertos_alloc.h"
#include "storage_manager.h"

#include <Arduino.h>

extern "C" {
#include "nimble/nimble/host/include/host/ble_store.h"
#include "nimble/nimble/host/include/host/ble_sm.h"
}

#include <array>
#include <atomic>
#include <cstring>
#include <new>
#include <type_traits>

namespace {

constexpr UBaseType_t kBondBackupQueueDepth = 1;
// Keep extra headroom for the rarely exercised filesystem write and retry path.
constexpr uint32_t kBondBackupWriterStackSize = 6144;
constexpr UBaseType_t kBondBackupWriterPriority = 1;
constexpr uint32_t kBondBackupRetryDelayMs = 1000;
constexpr uint32_t kBootBackupWaitTimeoutMs = 1500;
constexpr uint32_t kBootBackupPollMs = 5;
constexpr int kStaleBondSnapshot = -2;

struct BondCollector {
    std::array<ble_store_value_sec, kMaxBleBondEntries> entries = {};
    size_t count = 0;
};

struct BondBackupSnapshot {
    BondCollector ourSecs;
    BondCollector peerSecs;
    uint32_t sequence = 0;
    uint32_t recoveryEpoch = 0;

    int totalCount() const { return static_cast<int>(ourSecs.count + peerSecs.count); }
    BondBackupHeader header() const {
        BondBackupHeader result{};
        memcpy(result.magic, kBleBondMagic, sizeof(result.magic));
        result.ourSecCount = static_cast<uint32_t>(ourSecs.count);
        result.peerSecCount = static_cast<uint32_t>(peerSecs.count);
        return result;
    }
};

static_assert(std::is_trivially_destructible<BondBackupSnapshot>::value,
              "bond snapshots must be safe to release from the writer");
static_assert(sizeof(BondBackupSnapshot) <= 2048, "bond snapshot outgrew its bounded PSRAM allocation budget");

struct BondBackupWriterState {
    QueueHandle_t queue = nullptr;
    PsramQueueAllocation queueAllocation = {};
    std::atomic<bool> writerActive{false};
    std::atomic<uint32_t> writerAdmissionsInFlight{0};
    std::atomic<bool> shutdownRequested{false};
    std::atomic<uint32_t> nextSequence{0};
    std::atomic<uint32_t> lastSuccessfulSequence{0};
    StorageManager* storage = nullptr;
};

BondBackupWriterState gBondBackupWriterState;

BondBackupSnapshot* allocateBondBackupSnapshot() {
    void* memory = heap_caps_malloc(sizeof(BondBackupSnapshot), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
    if (!memory) {
        memory = heap_caps_malloc(sizeof(BondBackupSnapshot), MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    }
    if (!memory) {
        return nullptr;
    }
    return new (memory) BondBackupSnapshot{};
}

void releaseBondBackupSnapshot(BondBackupSnapshot* snapshot) {
    if (!snapshot) {
        return;
    }
    snapshot->~BondBackupSnapshot();
    heap_caps_free(snapshot);
}

int bondCollectCallback(int objType, union ble_store_value* value, void* cookie) {
    (void)objType;
    auto* collector = static_cast<BondCollector*>(cookie);
    if (collector && value && collector->count < collector->entries.size()) {
        memcpy(&collector->entries[collector->count], &value->sec, sizeof(ble_store_value_sec));
        ++collector->count;
    }
    return 0;
}

void collectCurrentBondSnapshot(BondBackupSnapshot& snapshot) {
    snapshot.recoveryEpoch = bleBondRecoveryEpoch();
    ble_store_iterate(BLE_STORE_OBJ_TYPE_OUR_SEC, bondCollectCallback, &snapshot.ourSecs);
    ble_store_iterate(BLE_STORE_OBJ_TYPE_PEER_SEC, bondCollectCallback, &snapshot.peerSecs);
}

int writeBondBackupSnapshot(fs::FS& sdFs, const BondBackupSnapshot& snapshot) {
    // Also reject a snapshot admitted before recovery started. Its partial NVS
    // contents must never replace the still-authoritative recovery source.
    if (snapshot.recoveryEpoch != bleBondRecoveryEpoch()) return kStaleBondSnapshot;
    if (bleBondRecoveryPending()) return -1;
    const String tmpPath = String(kBleBondBackupPath) + ".tmp";
    File file = sdFs.open(tmpPath.c_str(), "w");
    if (!file) {
        Serial.println("[BLE] WARN: Failed to open bond backup tmp file");
        return -1;
    }

    const BondBackupHeader header = snapshot.header();

    bool ok = file.write(reinterpret_cast<const uint8_t*>(&header), sizeof(header)) == sizeof(header);
    if (ok && snapshot.ourSecs.count > 0) {
        const size_t bytes = snapshot.ourSecs.count * sizeof(ble_store_value_sec);
        ok = file.write(reinterpret_cast<const uint8_t*>(snapshot.ourSecs.entries.data()), bytes) == bytes;
    }
    if (ok && snapshot.peerSecs.count > 0) {
        const size_t bytes = snapshot.peerSecs.count * sizeof(ble_store_value_sec);
        ok = file.write(reinterpret_cast<const uint8_t*>(snapshot.peerSecs.entries.data()), bytes) == bytes;
    }
    file.flush();
    file.close();

    if (!ok) {
        sdFs.remove(tmpPath.c_str());
        Serial.println("[BLE] WARN: Bond backup write incomplete");
        return -1;
    }

    if (inspectBleBondBackup(sdFs, tmpPath.c_str()) != BleBondBackupStatus::Valid) {
        sdFs.remove(tmpPath.c_str());
        return -1;
    }

    const BleBondBackupStatus liveStatus = inspectBleBondBackup(sdFs, kBleBondBackupPath);
    if (liveStatus == BleBondBackupStatus::Unavailable) return -1;
    if (liveStatus != BleBondBackupStatus::Valid) {
        const String rollbackPath = StorageManager::rollbackPathFor(kBleBondBackupPath);
        const BleBondBackupStatus previousStatus = inspectBleBondBackup(sdFs, rollbackPath.c_str());
        if (previousStatus == BleBondBackupStatus::Unavailable) return -1;
        if (previousStatus == BleBondBackupStatus::Valid &&
            !storageRemoveFileIfPresent(sdFs, kBleBondBackupPath)) return -1;
        // With no live file the promoter preserves .prev until the new live
        // commits. Never rotate a known-corrupt live over the recovery copy.
    }
    if (!StorageManager::promoteTempFileWithRollback(sdFs, tmpPath.c_str(), kBleBondBackupPath)) {
        Serial.println("[BLE] WARN: Bond backup rename failed");
        return -1;
    }

    const int total = snapshot.totalCount();
    Serial.printf("[BLE] Backed up %d bond(s) to SD (%u our, %u peer)\n", total,
                  static_cast<unsigned>(snapshot.ourSecs.count), static_cast<unsigned>(snapshot.peerSecs.count));
    return total;
}

int writeBondBackupSnapshotWithSdLock(const BondBackupSnapshot& snapshot, StorageManager& storage) {
    if (!storage.isReady() || !storage.isSDCard()) {
        return -1;
    }

    fs::FS* sdFs = storage.getFilesystem();
    if (!sdFs) {
        return -1;
    }

    // This function is called only by the Core-0 writer or the explicit
    // pre-runtime fresh-flash migration path.
    StorageManager::SDLockBlocking sdLock(storage.getSDMutex());
    if (!sdLock) {
        return -1;
    }

    return writeBondBackupSnapshot(*sdFs, snapshot);
}

void requeueOrReleaseFailedSnapshot(BondBackupSnapshot* snapshot) {
    if (gBondBackupWriterState.queue && xQueueSend(gBondBackupWriterState.queue, &snapshot, 0) == pdTRUE) {
        return;
    }

    // A full queue already contains a newer snapshot, so it safely supersedes
    // this failed one. A missing queue can only occur during test teardown.
    releaseBondBackupSnapshot(snapshot);
}

bool processBondBackupSnapshot(BondBackupSnapshot* snapshot, StorageManager& storage) {
    if (!snapshot) {
        return false;
    }

    const int result = writeBondBackupSnapshotWithSdLock(*snapshot, storage);
    if (result == kStaleBondSnapshot) {
        // Recovery supersedes this table even after it clears its marker.
        // A timed-out boot backup must not later commit its older snapshot.
        releaseBondBackupSnapshot(snapshot);
        return true;
    }
    if (result >= 0) {
        gBondBackupWriterState.lastSuccessfulSequence.store(snapshot->sequence, std::memory_order_release);
        releaseBondBackupSnapshot(snapshot);
        return true;
    }

    requeueOrReleaseFailedSnapshot(snapshot);
    Serial.println("[BLE] WARN: Core-0 bond backup failed; queued for retry");
    return false;
}

struct BondBackupWriterAdmission {
    BondBackupWriterAdmission() {
        gBondBackupWriterState.writerAdmissionsInFlight.fetch_add(1, std::memory_order_acq_rel);
    }

    ~BondBackupWriterAdmission() {
        gBondBackupWriterState.writerAdmissionsInFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
};

bool bondBackupWriterQuiesced() {
    return !gBondBackupWriterState.writerActive.load(std::memory_order_acquire) &&
           gBondBackupWriterState.writerAdmissionsInFlight.load(std::memory_order_acquire) == 0 &&
           (gBondBackupWriterState.queue == nullptr || uxQueueMessagesWaiting(gBondBackupWriterState.queue) == 0);
}

bool completeBondBackupWriterExit() {
    // A producer that observed this task active keeps an admission token until
    // its snapshot is queued. Wait for that bounded path before deciding whether
    // this already-allocated task can exit or must reclaim the queue.
    while (gBondBackupWriterState.writerAdmissionsInFlight.load(std::memory_order_acquire) > 0) {
        taskYIELD();
    }

    if (gBondBackupWriterState.shutdownRequested.load(std::memory_order_acquire) &&
        gBondBackupWriterState.queue != nullptr && uxQueueMessagesWaiting(gBondBackupWriterState.queue) > 0) {
        return true;
    }

    gBondBackupWriterState.writerActive.store(false, std::memory_order_release);

    // Close the small check-to-publish window for a producer that observed the
    // old task active immediately before writerActive became false.
    while (gBondBackupWriterState.writerAdmissionsInFlight.load(std::memory_order_acquire) > 0) {
        taskYIELD();
    }

    if (gBondBackupWriterState.queue == nullptr || uxQueueMessagesWaiting(gBondBackupWriterState.queue) == 0) {
        return false;
    }

    bool expectedInactive = false;
    return gBondBackupWriterState.writerActive.compare_exchange_strong(expectedInactive, true,
                                                                       std::memory_order_acq_rel);
}

void bondBackupWriterTaskEntry(void* context) {
    auto& storage = *static_cast<StorageManager*>(context);
    do {
        while (true) {
            if (gBondBackupWriterState.shutdownRequested.load(std::memory_order_acquire) &&
                uxQueueMessagesWaiting(gBondBackupWriterState.queue) == 0) {
                break;
            }

            BondBackupSnapshot* snapshot = nullptr;
            if (xQueueReceive(gBondBackupWriterState.queue, &snapshot, pdMS_TO_TICKS(1000)) != pdTRUE) {
                continue;
            }

            const bool ok = processBondBackupSnapshot(snapshot, storage);
            if (!ok) {
                if (gBondBackupWriterState.shutdownRequested.load(std::memory_order_acquire)) {
                    // Power-off is already bounded by the shutdown caller. Do not
                    // keep a failed retry alive after that deadline.
                    BondBackupSnapshot* discarded = nullptr;
                    if (xQueueReceive(gBondBackupWriterState.queue, &discarded, 0) == pdTRUE) {
                        releaseBondBackupSnapshot(discarded);
                    }
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(kBondBackupRetryDelayMs));
            }
            taskYIELD();
        }

    } while (completeBondBackupWriterExit());
    vTaskDeleteWithCaps(nullptr);
}

bool ensureBondBackupWriterReady() {
    if (gBondBackupWriterState.shutdownRequested.load(std::memory_order_acquire) ||
        gBondBackupWriterState.storage == nullptr) {
        return false;
    }

    if (!gBondBackupWriterState.queue) {
        gBondBackupWriterState.queue =
            createQueuePreferPsram(kBondBackupQueueDepth, sizeof(BondBackupSnapshot*),
                                   gBondBackupWriterState.queueAllocation);
        if (!gBondBackupWriterState.queue) {
            Serial.println("[BLE] ERROR: Failed to create bond backup queue");
            return false;
        }
    }

    bool expectedInactive = false;
    if (gBondBackupWriterState.writerActive.compare_exchange_strong(expectedInactive, true,
                                                                    std::memory_order_acq_rel)) {
        TaskHandle_t createdTask = nullptr;
        const BaseType_t rc =
            createTaskPinnedToCoreInternalStack(bondBackupWriterTaskEntry, "BleBondBackup", kBondBackupWriterStackSize,
                                                gBondBackupWriterState.storage, kBondBackupWriterPriority, &createdTask,
                                                0);
        if (rc != pdPASS) {
            gBondBackupWriterState.writerActive.store(false, std::memory_order_release);
            Serial.println("[BLE] ERROR: Failed to create Core-0 bond backup writer");
            return false;
        }
    }

    return true;
}

bool enqueueLatestSnapshot(BondBackupSnapshot* snapshot) {
    if (xQueueSend(gBondBackupWriterState.queue, &snapshot, 0) == pdTRUE) {
        return true;
    }

    BondBackupSnapshot* displaced = nullptr;
    const bool replaced = xQueueReceive(gBondBackupWriterState.queue, &displaced, 0) == pdTRUE;
    if (replaced) {
        releaseBondBackupSnapshot(displaced);
    }
    if (xQueueSend(gBondBackupWriterState.queue, &snapshot, 0) == pdTRUE) {
        return true;
    }

    Serial.println("[BLE] WARN: Bond backup snapshot dropped");
    releaseBondBackupSnapshot(snapshot);
    return false;
}

int enqueueCurrentBondSnapshotImpl(uint32_t* sequenceOut, uint64_t* identityOut = nullptr) {
    const uint32_t recoveryEpoch = bleBondRecoveryEpoch();
    if (bleBondRecoveryPending() || bleBondCardListDue()) return -1;
    // NimBLE owns the live bond table, so capture it on the caller while the
    // deletion/pairing event is current. No SD mutex or filesystem operation is
    // performed on this path.
    BondBackupSnapshot* snapshot = allocateBondBackupSnapshot();
    if (!snapshot) {
        Serial.println("[BLE] WARN: Bond backup snapshot allocation failed");
        return -1;
    }
    collectCurrentBondSnapshot(*snapshot);
    if (bleBondRecoveryPending() || recoveryEpoch != bleBondRecoveryEpoch()) {
        releaseBondBackupSnapshot(snapshot);
        return -1;
    }
    const int totalCount = snapshot->totalCount();
    snapshot->sequence = gBondBackupWriterState.nextSequence.fetch_add(1, std::memory_order_relaxed) + 1;
    if (snapshot->sequence == 0) {
        snapshot->sequence = gBondBackupWriterState.nextSequence.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    const uint32_t snapshotSequence = snapshot->sequence;
    if (identityOut) {
        *identityOut = identifyBleBondBackup(snapshot->header(), snapshot->ourSecs.entries.data(),
                                             snapshot->peerSecs.entries.data());
    }

    BondBackupWriterAdmission writerAdmission;
    if (!ensureBondBackupWriterReady()) {
        releaseBondBackupSnapshot(snapshot);
        return -1;
    }
    // enqueueLatestSnapshot owns the allocation on both success and failure.
    if (!enqueueLatestSnapshot(snapshot)) {
        return -1;
    }

    if (sequenceOut) {
        *sequenceOut = snapshotSequence;
    }
    return totalCount;
}

} // namespace

void registerBleBondBackupStorage(StorageManager& storage) {
    gBondBackupWriterState.storage = &storage;
}

int enqueueCurrentBleBondBackupSnapshot() {
    return enqueueCurrentBondSnapshotImpl(nullptr);
}

int backupCurrentBleBondsViaCore0AtBoot(uint64_t& identity) {
    uint32_t targetSequence = 0;
    const int bondCount = enqueueCurrentBondSnapshotImpl(&targetSequence, &identity);
    if (bondCount < 0) {
        return -1;
    }
    const uint32_t startMs = millis();
    while (gBondBackupWriterState.lastSuccessfulSequence.load(std::memory_order_acquire) != targetSequence) {
        if (static_cast<uint32_t>(millis() - startMs) >= kBootBackupWaitTimeoutMs) {
            Serial.println("[BLE] WARN: Timed out waiting for Core-0 fresh-flash bond backup");
            return -1;
        }
        vTaskDelay(pdMS_TO_TICKS(kBootBackupPollMs));
    }
    return bondCount;
}

void shutdownBleBondBackupWriter(uint32_t timeoutMs) {
    gBondBackupWriterState.shutdownRequested.store(true, std::memory_order_release);
    if (bondBackupWriterQuiesced()) {
        return;
    }

    const uint32_t startMs = millis();
    while (!bondBackupWriterQuiesced()) {
        if (static_cast<uint32_t>(millis() - startMs) > timeoutMs) {
            Serial.println("[BLE] WARN: Timed out draining Core-0 bond backup writer");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void resumeBleBondBackupWriterAfterAbortedShutdown() {
    gBondBackupWriterState.shutdownRequested.store(false, std::memory_order_release);
}

#ifdef UNIT_TEST
void resetBleBondBackupWriterForTest() {
    if (gBondBackupWriterState.queue) {
        BondBackupSnapshot* snapshot = nullptr;
        while (xQueueReceive(gBondBackupWriterState.queue, &snapshot, 0) == pdTRUE) {
            releaseBondBackupSnapshot(snapshot);
            snapshot = nullptr;
        }
        vQueueDelete(gBondBackupWriterState.queue);
    }
    gBondBackupWriterState.queue = nullptr;
    gBondBackupWriterState.writerActive.store(false, std::memory_order_relaxed);
    gBondBackupWriterState.writerAdmissionsInFlight.store(0, std::memory_order_relaxed);
    if (gBondBackupWriterState.queueAllocation.queueBuffer) {
        heap_caps_free(gBondBackupWriterState.queueAllocation.queueBuffer);
        gBondBackupWriterState.queueAllocation.queueBuffer = nullptr;
    }
    gBondBackupWriterState.shutdownRequested.store(false, std::memory_order_relaxed);
    gBondBackupWriterState.nextSequence.store(0, std::memory_order_relaxed);
    gBondBackupWriterState.lastSuccessfulSequence.store(0, std::memory_order_relaxed);
    gBondBackupWriterState.storage = nullptr;
}

bool runBleBondBackupWriterOnceForTest() {
    if (!gBondBackupWriterState.queue) {
        return false;
    }

    BondBackupSnapshot* snapshot = nullptr;
    if (xQueueReceive(gBondBackupWriterState.queue, &snapshot, 0) != pdTRUE) {
        return false;
    }
    if (gBondBackupWriterState.storage == nullptr) {
        releaseBondBackupSnapshot(snapshot);
        return false;
    }
    return processBondBackupSnapshot(snapshot, *gBondBackupWriterState.storage);
}

size_t bleBondBackupQueueDepthForTest() {
    if (!gBondBackupWriterState.queue) {
        return 0;
    }
    return static_cast<size_t>(uxQueueMessagesWaiting(gBondBackupWriterState.queue));
}

size_t bleBondBackupSnapshotSizeForTest() {
    return sizeof(BondBackupSnapshot);
}

#endif
