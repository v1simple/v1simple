/**
 * Regression boundary: deferred settings backups persist intent, coalesce to
 * the latest snapshot, retry failures, and close cleanly around shutdown.
 */
#include <unity.h>

#include <filesystem>
#include <fstream>
#include <iterator>

#include <ArduinoJson.h>

#include "../mocks/Arduino.h"
#include "../mocks/Preferences.h"
#include "../mocks/nvs.h"
#include "../mocks/storage_manager.h"
#include "../../src/settings.h"
#include "../../src/v1_profiles.h"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

namespace ArduinoJson {

inline void convertFromJson(JsonVariantConst src, ::String& dst) {
    const char* raw = src.as<const char*>();
    dst = ::String(raw ? raw : "");
}

inline bool canConvertFromJson(JsonVariantConst src, const ::String&) {
    return src.is<const char*>();
}

}  // namespace ArduinoJson

V1ProfileManager profiles;
SettingsManager settings(storage, profiles);

#include "../../src/v1_profiles.cpp"
#include "../../src/backup_payload_builder.cpp"
#include "../../src/psram_freertos_alloc.cpp"
#include "../../src/settings.cpp"
#include "../../src/settings_nvs.cpp"
#include "../../src/settings_backup.cpp"
#include "../../src/settings_backup_doc.cpp"
#include "../../src/settings_restore.cpp"

namespace {

std::filesystem::path g_tempRoot;
int g_tempRootIndex = 0;

std::filesystem::path nextTempRoot() {
    return std::filesystem::temp_directory_path() /
           ("settings_deferred_backup_" + std::to_string(++g_tempRootIndex));
}

String activeNamespaceOrEmpty() {
    return mock_preferences::getString(SETTINGS_NS_META, "active", "");
}

void prepareCurrentBackupSource(SettingsManager& manager) {
    // Deferred-backup tests model normal operation after the one-time
    // profile-ownership migration. Current v21 backups deliberately reject
    // legacy marker 0/2 state and legacy slot-owned command carriers.
    V1Settings& value = manager.mutableSettings();
    value.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
    value.slot0_default.mode = V1_MODE_UNKNOWN;
    value.slot1_highway.mode = V1_MODE_UNKNOWN;
    value.slot2_comfort.mode = V1_MODE_UNKNOWN;
    value.slot0Volume = 0xFF;
    value.slot0MuteVolume = 0xFF;
    value.slot1Volume = 0xFF;
    value.slot1MuteVolume = 0xFF;
    value.slot2Volume = 0xFF;
    value.slot2MuteVolume = 0xFF;
    value.slot0DarkMode = false;
    value.slot1DarkMode = false;
    value.slot2DarkMode = false;
    value.slot0MuteToZero = false;
    value.slot1MuteToZero = false;
    value.slot2MuteToZero = false;
}

bool loadJsonFile(fs::FS& fs, const char* path, JsonDocument& doc) {
    File file = fs.open(path, FILE_READ);
    if (!file) {
        return false;
    }
    const DeserializationError err = deserializeJson(doc, file);
    file.close();
    return !err;
}

void serviceAfterWriterBackoff(SettingsManager& manager, uint32_t nowMs,
                               SettingsManager::BackupAssembly assembly = SettingsManager::BackupAssembly::Inline) {
    manager.serviceDeferredBackup(nowMs, assembly);
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());
    manager.serviceDeferredBackup(nowMs + 250u, assembly);
}

void writeSeedBackup(fs::FS& fs, const char* apSsid, uint8_t brightness) {
    SettingsManager source(storage, profiles);
    prepareCurrentBackupSource(source);
    source.mutableSettings().apSSID = apSsid;
    source.mutableSettings().brightness = brightness;

    SerializedSettingsBackupPayload payload;
    TEST_ASSERT_TRUE(buildSerializedSdBackupPayload(payload, source.get(), profiles, 5000));
    TEST_ASSERT_TRUE(writeBackupAtomically(&fs, payload));
    releaseSerializedSettingsBackupPayload(payload);
}

void createRestorePendingNvsWithoutSd() {
    storage.reset();
    profiles = V1ProfileManager();

    SettingsManager noSdBoot(storage, profiles);
    noSdBoot.begin();
    prepareCurrentBackupSource(noSdBoot);
    noSdBoot.save();

    const String provisionalNs = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(provisionalNs.length() > 0);
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(provisionalNs.c_str(), kNvsRestorePending));
    TEST_ASSERT_TRUE(mock_preferences::getUnsigned(provisionalNs.c_str(), kNvsRestorePending, 0) != 0);
}

void resetRuntimeState() {
    mock_preferences::reset();
    mock_nvs::reset();
    mock_reset_heap_caps();
    mock_reset_queue_create_state();
    mock_reset_task_create_state();
    storage.reset();
    mock_reset_semaphore_state();
    StorageManager::resetMockSdLockState();
    resetDeferredSettingsBackupStateForTest();
    profiles = V1ProfileManager();
    settings = SettingsManager(storage, profiles);
    mockMillis = 1000;
    mockMicros = 1000000;
}

}  // namespace

void setUp() {
    g_tempRoot = nextTempRoot();
    std::filesystem::remove_all(g_tempRoot);
    std::filesystem::create_directories(g_tempRoot);
    resetRuntimeState();
    fs::mock_reset_fs_rename_state();
}

void tearDown() {
    std::filesystem::remove_all(g_tempRoot);
    resetDeferredSettingsBackupStateForTest();
}

void test_save_deferred_backup_persists_nvs_and_writes_snapshot_via_writer() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().apSSID = "DeferredSave";
    manager.mutableSettings().brightness = 88;

    manager.saveDeferredBackup();

    TEST_ASSERT_EQUAL_UINT32(2u, manager.backupRevision());
    TEST_ASSERT_TRUE(manager.recoveryStatus().backupQueued);
    TEST_ASSERT_FALSE(manager.recoveryStatus().hasWrittenSnapshot);
    TEST_ASSERT_TRUE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    TEST_ASSERT_FALSE(manager.deferredBackupRetryScheduled());
    TEST_ASSERT_EQUAL_UINT32(0u, manager.deferredBackupNextAttemptAtMs());
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());

    const String activeNs = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(activeNs.length() > 0);
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(activeNs.c_str(), "apSSID"));

    manager.serviceDeferredBackup(1000);

    TEST_ASSERT_FALSE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_EQUAL_UINT32(1u, g_mock_queue_create_state.staticCalls);
    TEST_ASSERT_EQUAL_UINT32(1u, g_mock_task_create_state.capsCalls);
    TEST_ASSERT_TRUE(manager.recoveryStatus().backupQueued);
    TEST_ASSERT_FALSE(manager.recoveryStatus().backupWriting); // An idle task is not a write.

    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());

    const SettingsRecoveryStatus completed = manager.recoveryStatus();
    TEST_ASSERT_EQUAL_INT(static_cast<int>(SettingsSaveObservation::Succeeded), static_cast<int>(completed.internalSave));
    TEST_ASSERT_TRUE(completed.hasWrittenSnapshot);
    TEST_ASSERT_TRUE(completed.lastWriteMatchesCurrent);
    TEST_ASSERT_EQUAL_UINT32(manager.backupRevision(), completed.lastWrittenRevision);

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_STRING("DeferredSave", backupDoc["apSSID"].as<const char*>());
    TEST_ASSERT_EQUAL_INT(88, backupDoc["brightness"].as<int>());
}

void test_service_deferred_backup_retries_after_sd_trylock_busy() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().apSSID = "RetryPath";
    manager.requestDeferredBackupFromCurrentState();

    mock_queue_semaphore_take_result(pdFALSE);
    manager.serviceDeferredBackup(1000);

    TEST_ASSERT_TRUE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    TEST_ASSERT_TRUE(manager.deferredBackupRetryScheduled());
    TEST_ASSERT_EQUAL_UINT32(1250u, manager.deferredBackupNextAttemptAtMs());
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());

    manager.serviceDeferredBackup(1200);
    TEST_ASSERT_TRUE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    TEST_ASSERT_TRUE(manager.deferredBackupRetryScheduled());
    TEST_ASSERT_EQUAL_UINT32(1250u, manager.deferredBackupNextAttemptAtMs());

    manager.serviceDeferredBackup(1250);
    TEST_ASSERT_FALSE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_FALSE(manager.deferredBackupPending());
    TEST_ASSERT_FALSE(manager.deferredBackupRetryScheduled());
    TEST_ASSERT_EQUAL_UINT32(0u, manager.deferredBackupNextAttemptAtMs());
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
}

void test_deferred_profile_reads_start_only_on_writer() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);

    const auto profilePath = g_tempRoot / "v1profiles" / "Road.json";
    constexpr size_t readBudget = 1000000;
    fs::mock_set_read_budget_for_full_path(profilePath.c_str(), readBudget);
    manager.requestDeferredBackupFromCurrentState();
    manager.serviceDeferredBackup(1000, SettingsManager::BackupAssembly::Worker);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_EQUAL_UINT(readBudget, mock_fs_detail::g_read_budget_remaining);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_LESS_THAN(readBudget, mock_fs_detail::g_read_budget_remaining);
}

void test_profile_revision_change_requires_a_fresh_deferred_snapshot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Initial")).success);
    TEST_ASSERT_TRUE(manager.backupToSD());

    manager.requestDeferredBackupFromCurrentState();
    manager.serviceDeferredBackup(1000, SettingsManager::BackupAssembly::Worker);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Added")).success);
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_EQUAL_UINT(1u, backup["profiles"].size());
    serviceAfterWriterBackoff(manager, 2000, SettingsManager::BackupAssembly::Worker);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_EQUAL_UINT(2u, backup["profiles"].size());
}

void test_drive_shutdown_leaves_dequeued_catalog_work_due() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().brightness = 61;
    TEST_ASSERT_TRUE(manager.save());
    manager.mutableSettings().brightness = 93;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    const auto worker = SettingsManager::BackupAssembly::Worker;
    manager.serviceDeferredBackup(1000, worker);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    gDeferredSettingsBackupState.shutdownRequested.store(true);
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_EQUAL_UINT8(61, backup["brightness"].as<uint8_t>());
    TEST_ASSERT_TRUE(manager.deferredBackupPending());

    resumeDeferredSettingsBackupWriterAfterAbortedShutdown();
    serviceAfterWriterBackoff(manager, 2000, worker);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_EQUAL_UINT8(93, backup["brightness"].as<uint8_t>());
}

void assert_deferred_backup_waits_for_sd_without_snapshot_work(bool storageUnavailable) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, false);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));

    SettingsManager manager(storage, profiles);
    manager.begin();
    manager.migrateAutoPushProfilesToV2();
    manager.validateProfileReferences(profiles);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    manager.updateBrightness(137);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const uint32_t dueRevision = manager.backupDueRevision();

    if (storageUnavailable) storage.reset();
    const auto profilePath = g_tempRoot / "v1profiles" / "Road.json";
    constexpr size_t readBudget = 1000000;
    fs::mock_set_read_budget_for_full_path(profilePath.c_str(), readBudget);
    const auto allocations = g_mock_heap_caps_malloc_calls;
    const auto taskCreations = g_mock_task_create_state.capsCalls;
    const auto queueCreations = g_mock_queue_create_state.staticCalls;
    for (uint32_t nowMs : {2000u, 2001u, 2249u, 2250u, 2500u, 3000u}) {
        manager.serviceDeferredBackup(nowMs);
        TEST_ASSERT_TRUE(manager.deferredBackupPending());
        TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());
        TEST_ASSERT_EQUAL_UINT(allocations, g_mock_heap_caps_malloc_calls);
        TEST_ASSERT_EQUAL_UINT(taskCreations, g_mock_task_create_state.capsCalls);
        TEST_ASSERT_EQUAL_UINT(queueCreations, g_mock_queue_create_state.staticCalls);
        TEST_ASSERT_EQUAL_UINT(readBudget, mock_fs_detail::g_read_budget_remaining);
    }
    fs::mock_reset_fs_open_state();

    // The saved setting and backup intent survive a reboot without SD.
    resetDeferredSettingsBackupStateForTest();
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(137, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_UINT32(dueRevision, rebooted.backupDueRevision());
    TEST_ASSERT_TRUE(rebooted.deferredBackupPending());

    storage.setFilesystem(&fs, true);
    storage.setLittleFS(&fs);
    rebooted.serviceDeferredBackup(4000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    JsonDocument backup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_EQUAL_UINT8(137, backup["brightness"].as<uint8_t>());
    bool foundRoad = false;
    for (JsonObjectConst profile : backup["profiles"].as<JsonArrayConst>()) {
        foundRoad |= strcmp(profile["name"].as<const char*>(), "Road") == 0;
    }
    TEST_ASSERT_TRUE(foundRoad);
    TEST_ASSERT_EQUAL_UINT32(dueRevision,
        mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));
    const auto completedAllocations = g_mock_heap_caps_malloc_calls;
    rebooted.serviceDeferredBackup(4001);
    TEST_ASSERT_FALSE(rebooted.deferredBackupPending());
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_EQUAL_UINT(completedAllocations, g_mock_heap_caps_malloc_calls);
}

void test_littlefs_only_backup_waits_for_sd_without_snapshot_work() {
    assert_deferred_backup_waits_for_sd_without_snapshot_work(false);
}

void test_unavailable_storage_backup_waits_for_sd_without_snapshot_work() {
    assert_deferred_backup_waits_for_sd_without_snapshot_work(true);
}

void test_writer_failure_backs_off_without_rebuilding_or_renewing_deadline() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().brightness = 61;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.serviceDeferredBackup(1000);
    fs::mock_fail_next_rename();
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));

    const auto allocations = g_mock_heap_caps_malloc_calls;
    for (uint32_t nowMs : {1001u, 1002u, 1100u, 1250u}) {
        manager.serviceDeferredBackup(nowMs);
        TEST_ASSERT_TRUE(manager.deferredBackupPending());
        TEST_ASSERT_EQUAL_UINT32(1251u, manager.deferredBackupNextAttemptAtMs());
        TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());
        TEST_ASSERT_EQUAL_UINT(allocations, g_mock_heap_caps_malloc_calls);
    }

    manager.updateBrightness(99);
    manager.serviceDeferredBackup(1251);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    JsonDocument backup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_EQUAL_UINT8(99, backup["brightness"].as<uint8_t>());
    TEST_ASSERT_FALSE(manager.deferredBackupPending());
}

void test_repeated_requests_coalesce_to_latest_snapshot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().apSSID = "OldValue";
    manager.requestDeferredBackupFromCurrentState();
    manager.mutableSettings().apSSID = "NewValue";
    manager.requestDeferredBackupFromCurrentState();

    manager.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_STRING("NewValue", backupDoc["apSSID"].as<const char*>());
}

void test_repeated_save_deferred_backup_calls_coalesce_to_latest_snapshot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().apSSID = "FirstValue";
    manager.saveDeferredBackup();
    manager.mutableSettings().apSSID = "FinalValue";
    manager.saveDeferredBackup();

    TEST_ASSERT_TRUE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_EQUAL_UINT32(3u, manager.backupRevision());

    manager.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_STRING("FinalValue", backupDoc["apSSID"].as<const char*>());
}

void test_immediate_reset_recovers_one_latest_deferred_backup_from_persisted_intent() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager beforeReset(storage, profiles);
    prepareCurrentBackupSource(beforeReset);
    beforeReset.mutableSettings().brightness = 91;
    TEST_ASSERT_TRUE(beforeReset.saveDeferredBackup());
    beforeReset.mutableSettings().stealthEnabled = true;
    TEST_ASSERT_TRUE(beforeReset.saveDeferredBackup());
    beforeReset.mutableSettings().activeSlot = 2;
    TEST_ASSERT_TRUE(beforeReset.saveDeferredBackup());
    const uint32_t latestRevision = beforeReset.backupDueRevision();
    const String committedNamespace = activeNamespaceOrEmpty();

    TEST_ASSERT_TRUE(latestRevision != 0u);
    TEST_ASSERT_EQUAL_UINT64(
        latestRevision,
        mock_preferences::getUnsigned(committedNamespace.c_str(), kNvsBackupDueRevision, 0));
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_PATH));
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());

    // Model an immediate hard reset: NVS and media survive, all task/queue and
    // SettingsManager RAM state does not.
    resetDeferredSettingsBackupStateForTest();
    SettingsManager afterReset(storage, profiles);
    afterReset.load();

    TEST_ASSERT_EQUAL_UINT8(91, afterReset.get().brightness);
    TEST_ASSERT_TRUE(afterReset.get().stealthEnabled);
    TEST_ASSERT_EQUAL_INT(2, afterReset.get().activeSlot);
    TEST_ASSERT_EQUAL_UINT32(latestRevision, afterReset.backupDueRevision());
    TEST_ASSERT_TRUE(afterReset.deferredBackupPending());

    afterReset.serviceDeferredBackup(2000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_INT(91, backupDoc["brightness"].as<int>());
    TEST_ASSERT_TRUE(backupDoc["stealthEnabled"].as<bool>());
    TEST_ASSERT_EQUAL_INT(2, backupDoc["activeSlot"].as<int>());
    TEST_ASSERT_EQUAL_UINT64(
        latestRevision,
        mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));

    // A second reboot sees completion bound to the same revision and must not
    // enqueue or rewrite the already-current file.
    resetDeferredSettingsBackupStateForTest();
    SettingsManager secondBoot(storage, profiles);
    secondBoot.load();
    TEST_ASSERT_FALSE(secondBoot.deferredBackupPending());
    secondBoot.serviceDeferredBackup(3000);
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());
}

void test_older_writer_completion_does_not_suppress_newer_persisted_due_revision() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().brightness = 81;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const uint32_t olderRevision = manager.backupDueRevision();
    manager.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());

    manager.mutableSettings().brightness = 93;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const uint32_t newerRevision = manager.backupDueRevision();
    TEST_ASSERT_TRUE(newerRevision != olderRevision);

    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_EQUAL_UINT64(
        0u,
        mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));

    resetDeferredSettingsBackupStateForTest();
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT32(newerRevision, rebooted.backupDueRevision());
    TEST_ASSERT_TRUE(rebooted.deferredBackupPending());
    rebooted.serviceDeferredBackup(2000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_INT(93, backupDoc["brightness"].as<int>());
    TEST_ASSERT_EQUAL_UINT64(
        newerRevision,
        mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));
}

void test_completion_revision_write_failure_preserves_deferred_retry() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().brightness = 84;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const uint32_t dueRevision = manager.backupDueRevision();
    manager.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());

    mock_preferences::set_fail_writes(true);
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));
    mock_preferences::set_fail_writes(false);
    TEST_ASSERT_TRUE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_EQUAL_UINT64(
        0u,
        mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));

    serviceAfterWriterBackoff(manager, 2000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_EQUAL_UINT64(
        dueRevision,
        mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));
    TEST_ASSERT_FALSE(deferredSettingsBackupPendingForTest());
}

void test_stale_selector_cannot_roll_back_completed_revision() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    for (uint8_t brightness : {81u, 82u, 83u}) {
        manager.mutableSettings().brightness = brightness;
        TEST_ASSERT_TRUE(manager.saveDeferredBackup());
        manager.serviceDeferredBackup(1000u + brightness);
        TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    }
    const uint32_t completedRevision = manager.backupDueRevision();
    const String newestNamespace = activeNamespaceOrEmpty();
    const String rollbackNamespace = newestNamespace == SETTINGS_NS_A ? SETTINGS_NS_B : SETTINGS_NS_A;
    const uint32_t rollbackDue = static_cast<uint32_t>(
        mock_preferences::getUnsigned(rollbackNamespace.c_str(), kNvsBackupDueRevision, 0));
    TEST_ASSERT_TRUE(rollbackDue != 0u);
    TEST_ASSERT_TRUE(rollbackDue != completedRevision);

    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0u, meta.putString(kNvsMetaActive, rollbackNamespace));
    meta.end();

    resetDeferredSettingsBackupStateForTest();
    SettingsManager recovered(storage, profiles);
    recovered.load();
    TEST_ASSERT_EQUAL_UINT32(completedRevision, recovered.backupDueRevision());
    TEST_ASSERT_FALSE(recovered.deferredBackupPending());

    recovered.mutableSettings().brightness = 99;
    TEST_ASSERT_TRUE(recovered.saveDeferredBackup());
    const uint32_t latestRevision = recovered.backupDueRevision();
    TEST_ASSERT_TRUE(latestRevision != rollbackDue);
    TEST_ASSERT_TRUE(latestRevision != completedRevision);

    resetDeferredSettingsBackupStateForTest();
    SettingsManager afterImmediateReset(storage, profiles);
    afterImmediateReset.load();
    TEST_ASSERT_EQUAL_UINT32(latestRevision, afterImmediateReset.backupDueRevision());
    TEST_ASSERT_TRUE(afterImmediateReset.deferredBackupPending());
    afterImmediateReset.serviceDeferredBackup(3000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_INT(99, backupDoc["brightness"].as<int>());
    TEST_ASSERT_EQUAL_UINT64(
        latestRevision,
        mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));

    resetDeferredSettingsBackupStateForTest();
    SettingsManager settled(storage, profiles);
    settled.load();
    TEST_ASSERT_FALSE(settled.deferredBackupPending());
}

void test_revision_wrap_repeated_writes_never_collide_and_reset_requeues_latest() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager seed(storage, profiles);
    prepareCurrentBackupSource(seed);
    seed.mutableSettings().brightness = 70;
    TEST_ASSERT_TRUE(seed.saveDeferredBackup());
    const String activeNamespace = activeNamespaceOrEmpty();

    Preferences settingsPrefs;
    TEST_ASSERT_TRUE(settingsPrefs.begin(activeNamespace.c_str(), false));
    TEST_ASSERT_GREATER_THAN(0u, settingsPrefs.putUInt(kNvsBackupDueRevision, UINT32_MAX));
    settingsPrefs.end();
    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0u, meta.putUInt(kNvsBackupCompletedRevision, UINT32_MAX));
    meta.end();

    resetDeferredSettingsBackupStateForTest();
    SettingsManager wrapped(storage, profiles);
    wrapped.load();
    TEST_ASSERT_FALSE(wrapped.deferredBackupPending());
    wrapped.mutableSettings().brightness = 71;
    TEST_ASSERT_TRUE(wrapped.saveDeferredBackup());
    const uint32_t firstFresh = wrapped.backupDueRevision();
    TEST_ASSERT_EQUAL_UINT32(1u, firstFresh);
    wrapped.mutableSettings().brightness = 72;
    TEST_ASSERT_TRUE(wrapped.saveDeferredBackup());
    const uint32_t latestRevision = wrapped.backupDueRevision();
    TEST_ASSERT_EQUAL_UINT32(2u, latestRevision);
    TEST_ASSERT_TRUE(latestRevision != firstFresh);
    TEST_ASSERT_TRUE(latestRevision != UINT32_MAX);

    TEST_ASSERT_EQUAL_UINT32(
        3u, settings_backup_revision::nextFresh(UINT32_MAX, 1u, 2u));
    TEST_ASSERT_EQUAL_UINT32(
        2u, settings_backup_revision::nextFresh(UINT32_MAX, UINT32_MAX, 1u));

    resetDeferredSettingsBackupStateForTest();
    SettingsManager afterImmediateReset(storage, profiles);
    afterImmediateReset.load();
    TEST_ASSERT_EQUAL_UINT32(latestRevision, afterImmediateReset.backupDueRevision());
    TEST_ASSERT_TRUE(afterImmediateReset.deferredBackupPending());
    afterImmediateReset.serviceDeferredBackup(4000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_INT(72, backupDoc["brightness"].as<int>());
}

void test_service_deferred_backup_keeps_pending_when_writer_setup_fails() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    manager.mutableSettings().apSSID = "QueueFail";
    manager.requestDeferredBackupFromCurrentState();

    g_mock_heap_caps_fail_malloc = true;
    g_mock_queue_create_state.failDynamic = true;

    manager.serviceDeferredBackup(1000);

    TEST_ASSERT_TRUE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());
}

void test_aborted_shutdown_reopens_deferred_backup_writer_admission() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().apSSID = "AbortRecovery";
    shutdownDeferredSettingsBackupWriter(0);
    manager.requestDeferredBackupFromCurrentState();
    const uint32_t requestToken = gDeferredSettingsBackupState.requestToken.load();

    manager.serviceDeferredBackup(1000);
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    TEST_ASSERT_TRUE(manager.deferredBackupRetryScheduled());
    TEST_ASSERT_EQUAL_UINT32(1250u, manager.deferredBackupNextAttemptAtMs());
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());

    resumeDeferredSettingsBackupWriterAfterAbortedShutdown();
    manager.serviceDeferredBackup(1250);
    TEST_ASSERT_EQUAL_UINT32(requestToken, gDeferredSettingsBackupState.requestToken.load());

    TEST_ASSERT_FALSE(manager.deferredBackupPending());
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_STRING("AbortRecovery", backupDoc["apSSID"].as<const char*>());
}

void test_resume_handoffs_work_queued_while_old_deferred_writer_exits() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().apSSID = "BeforeAbort";
    manager.requestDeferredBackupFromCurrentState();
    manager.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT32(1u, g_mock_task_create_state.capsCalls);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    // Model the bounded-timeout boundary: the old task has committed to exit,
    // abort recovery reopens admission, and service queues work before the old
    // task publishes itself inactive.
    gDeferredSettingsBackupState.shutdownRequested.store(true, std::memory_order_release);
    resumeDeferredSettingsBackupWriterAfterAbortedShutdown();
    manager.mutableSettings().apSSID = "DuringExit";
    manager.requestDeferredBackupFromCurrentState();
    manager.serviceDeferredBackup(2000);
    TEST_ASSERT_EQUAL_UINT32(1u, g_mock_task_create_state.capsCalls);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());

    TEST_ASSERT_TRUE(completeDeferredBackupWriterExit());

    TEST_ASSERT_EQUAL_UINT32(1u, g_mock_task_create_state.capsCalls);
    TEST_ASSERT_TRUE(gDeferredSettingsBackupState.writerActive.load(std::memory_order_acquire));
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_STRING("DuringExit", backupDoc["apSSID"].as<const char*>());
}

void test_shutdown_exit_discards_late_deferred_payload_and_waits_for_admissions() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.requestDeferredBackupFromCurrentState();
    manager.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());

    gDeferredSettingsBackupState.writerActive.store(false, std::memory_order_release);
    TEST_ASSERT_FALSE(deferredBackupWriterQuiesced());
    gDeferredSettingsBackupState.writerActive.store(true, std::memory_order_release);

    gDeferredSettingsBackupState.shutdownRequested.store(true, std::memory_order_release);
    TEST_ASSERT_FALSE(completeDeferredBackupWriterExit());
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(deferredBackupWriterQuiesced());

    gDeferredSettingsBackupState.writerAdmissionsInFlight.store(1, std::memory_order_release);
    TEST_ASSERT_FALSE(deferredBackupWriterQuiesced());
    gDeferredSettingsBackupState.writerAdmissionsInFlight.store(0, std::memory_order_release);
    TEST_ASSERT_TRUE(deferredBackupWriterQuiesced());
}

void test_writer_failure_requeues_backup_request_for_rebuild() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().apSSID = "Initial";
    manager.requestDeferredBackupFromCurrentState();
    manager.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());

    storage.reset();
    StorageManager::resetMockSdLockState();
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_TRUE(deferredSettingsBackupPendingForTest());

    storage.setFilesystem(&fs, true);
    manager.mutableSettings().apSSID = "Recovered";
    serviceAfterWriterBackoff(manager, 2000);

    TEST_ASSERT_FALSE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_STRING("Recovered", backupDoc["apSSID"].as<const char*>());
}

void test_restore_pending_deferred_backup_preserves_existing_sd_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    writeSeedBackup(fs, "SD-Rig", 88);

    mock_preferences::reset();
    createRestorePendingNvsWithoutSd();

    storage.setFilesystem(&fs, true);
    profiles = V1ProfileManager();
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager pendingWriter(storage, profiles);
    pendingWriter.load();
    pendingWriter.mutableSettings().apSSID = "Factory-Default";
    pendingWriter.mutableSettings().brightness = 200;
    pendingWriter.requestDeferredBackupFromCurrentState();
    pendingWriter.serviceDeferredBackup(1000);

    TEST_ASSERT_FALSE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_FALSE(deferredSettingsBackupPendingForTest());

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_STRING("SD-Rig", backupDoc["apSSID"].as<const char*>());
    TEST_ASSERT_EQUAL_INT(88, backupDoc["brightness"].as<int>());
    TEST_ASSERT_EQUAL_UINT32(pendingWriter.backupDueRevision(),
                            mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));
    const auto status = pendingWriter.recoveryStatus();
    TEST_ASSERT_TRUE(status.restorePending);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(BackupWriteObservation::Preserved), static_cast<int>(status.lastAttempt));
    TEST_ASSERT_FALSE(status.hasWrittenSnapshot);
    TEST_ASSERT_FALSE(status.lastWriteMatchesCurrent);
}

void test_restore_pending_writers_preserve_unreadable_sd_backup_until_retry() {
    createRestorePendingNvsWithoutSd();

    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    writeSeedBackup(fs, "SD-Rig", 88);
    const auto backupPath = g_tempRoot / (SETTINGS_BACKUP_PATH + 1);
    const auto readBackup = [&]() {
        std::ifstream file(backupPath, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    };
    const std::string original = readBackup();
    TEST_ASSERT_FALSE(original.empty());

    SettingsManager pendingWriter(storage, profiles);
    pendingWriter.load();
    pendingWriter.mutableSettings().brightness = 200;
    TEST_ASSERT_TRUE(pendingWriter.recoveryStatus().restorePending);
    TEST_ASSERT_FALSE(pendingWriter.recoveryPending());
    const auto completionRevision = []() {
        return mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0);
    };
    const uint32_t dueRevision = pendingWriter.backupDueRevision();
    const uint32_t completedBefore = completionRevision();
    TEST_ASSERT_NOT_EQUAL(dueRevision, completedBefore);

    fs::mock_fail_read_opens_for_full_path(backupPath.c_str());
    const bool syncWrote = pendingWriter.backupToSD();
    fs::mock_fail_read_opens_for_full_path(nullptr);
    TEST_ASSERT_FALSE(syncWrote);
    TEST_ASSERT_TRUE(readBackup() == original);
    TEST_ASSERT_EQUAL_UINT32(completedBefore, completionRevision());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(BackupWriteObservation::Failed),
                          static_cast<int>(pendingWriter.recoveryStatus().lastAttempt));

    constexpr auto worker = SettingsManager::BackupAssembly::Worker;
    pendingWriter.requestDeferredBackupFromCurrentState();
    pendingWriter.serviceDeferredBackup(1000, worker);
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    fs::mock_fail_read_opens_for_full_path(backupPath.c_str());
    const bool workerCompleted = runDeferredSettingsBackupWriterOnceForTest(storage);
    fs::mock_fail_read_opens_for_full_path(nullptr);
    TEST_ASSERT_FALSE(workerCompleted);
    TEST_ASSERT_TRUE(pendingWriter.deferredBackupPending());
    TEST_ASSERT_TRUE(readBackup() == original);
    TEST_ASSERT_EQUAL_UINT32(completedBefore, completionRevision());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(BackupWriteObservation::Failed),
                          static_cast<int>(pendingWriter.recoveryStatus().lastAttempt));
    TEST_ASSERT_FALSE(pendingWriter.recoveryStatus().hasWrittenSnapshot);

    serviceAfterWriterBackoff(pendingWriter, 2000, worker);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_TRUE(readBackup() == original);
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_PREV_PATH));
    TEST_ASSERT_EQUAL_UINT32(dueRevision, completionRevision());
    const auto status = pendingWriter.recoveryStatus();
    TEST_ASSERT_EQUAL_INT(static_cast<int>(BackupWriteObservation::Preserved), static_cast<int>(status.lastAttempt));
    TEST_ASSERT_FALSE(status.hasWrittenSnapshot);
}

void test_restore_pending_deferred_backup_creates_baseline_when_no_valid_sd_backup_exists() {
    fs::FS fs(g_tempRoot);

    createRestorePendingNvsWithoutSd();

    storage.setFilesystem(&fs, true);
    profiles = V1ProfileManager();
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager pendingWriter(storage, profiles);
    pendingWriter.load();
    pendingWriter.mutableSettings().apSSID = "Factory-Baseline";
    pendingWriter.mutableSettings().brightness = 200;
    pendingWriter.requestDeferredBackupFromCurrentState();
    pendingWriter.serviceDeferredBackup(1000);

    TEST_ASSERT_FALSE(deferredSettingsBackupPendingForTest());
    TEST_ASSERT_EQUAL_UINT(1u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_FALSE(deferredSettingsBackupPendingForTest());

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_STRING("Factory-Baseline", backupDoc["apSSID"].as<const char*>());
    TEST_ASSERT_EQUAL_INT(200, backupDoc["brightness"].as<int>());
}

void test_zero_profile_snapshot_with_configured_reference_preserves_good_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);

    SettingsManager source(storage, profiles);
    prepareCurrentBackupSource(source);
    source.mutableSettings().slot0_default.profileName = "Road";
    SerializedSettingsBackupPayload seed;
    TEST_ASSERT_TRUE(buildSerializedSdBackupPayload(seed, source.get(), profiles, 100));
    TEST_ASSERT_TRUE(writeBackupAtomically(&fs, seed));
    releaseSerializedSettingsBackupPayload(seed);
    TEST_ASSERT_TRUE(fs.remove("/v1profiles/Road.json"));
    fs.remove("/v1profiles/Road.json.meta");

    source.requestDeferredBackupFromCurrentState();
    source.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(source.deferredBackupPending());

    JsonDocument preserved;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, preserved));
    TEST_ASSERT_EQUAL_UINT(1u, preserved["profiles"].as<JsonArrayConst>().size());
    TEST_ASSERT_EQUAL_STRING("Road", preserved["profiles"][0]["name"].as<const char*>());
}

void assertBackupBrightness(fs::FS& fs, uint8_t expected) {
    JsonDocument doc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, doc));
    TEST_ASSERT_EQUAL_UINT8(expected, doc["brightness"].as<uint8_t>());
}

void assert_newer_immediate_backup_survives_old_worker(bool oldFirst, bool markerFailure) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().brightness = 61;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.serviceDeferredBackup(1000);
    if (oldFirst) TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    manager.mutableSettings().brightness = 99;
    if (markerFailure) mock_preferences::set_fail_writes_for_key(kNvsBackupCompletedRevision);
    TEST_ASSERT_TRUE(manager.save());
    mock_preferences::set_fail_writes_for_key(nullptr);
    const uint32_t due = manager.backupDueRevision();
    const uint32_t completedBeforeOld = mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0);
    assertBackupBrightness(fs, 99); // Promotion succeeded even when its NVS marker failed.
    TEST_ASSERT_EQUAL_INT(static_cast<int>(markerFailure ? BackupWriteObservation::Failed : BackupWriteObservation::Written),
                         static_cast<int>(manager.recoveryStatus().lastAttempt));
    if (markerFailure) TEST_ASSERT_FALSE(manager.recoveryStatus().lastWriteMatchesCurrent);
    if (!oldFirst) {
        const bool accepted = runDeferredSettingsBackupWriterOnceForTest(storage);
        assertBackupBrightness(fs, 99);
        TEST_ASSERT_FALSE(accepted);
        TEST_ASSERT_EQUAL_UINT32(completedBeforeOld,
                                 mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));
        TEST_ASSERT_TRUE(manager.deferredBackupPending());
        serviceAfterWriterBackoff(manager, 2000);
        TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    }
    assertBackupBrightness(fs, 99);
    TEST_ASSERT_EQUAL_UINT32(due, mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));
    TEST_ASSERT_FALSE(manager.deferredBackupPending());
    resetDeferredSettingsBackupStateForTest();
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(99, rebooted.get().brightness);
    TEST_ASSERT_FALSE(rebooted.deferredBackupPending());
    TEST_ASSERT_FALSE(rebooted.recoveryStatus().hasWrittenSnapshot);
    TEST_ASSERT_FALSE(rebooted.recoveryStatus().lastWriteMatchesCurrent);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(SettingsSaveObservation::Unknown),
                         static_cast<int>(rebooted.recoveryStatus().internalSave));
}

void test_old_worker_before_new_immediate_backup() { assert_newer_immediate_backup_survives_old_worker(true, false); }
void test_old_worker_after_new_immediate_backup() { assert_newer_immediate_backup_survives_old_worker(false, false); }
void test_old_worker_cannot_replace_promoted_backup_when_completion_marker_failed() {
    assert_newer_immediate_backup_survives_old_worker(false, true);
}

void test_failed_newer_promotion_skips_old_bytes_and_rebuilds_current_state() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().brightness = 61;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.serviceDeferredBackup(1000);
    manager.mutableSettings().brightness = 99;
    fs::mock_fail_next_rename();
    TEST_ASSERT_TRUE(manager.save());
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_PATH));
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_PATH));
    serviceAfterWriterBackoff(manager, 2000);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    assertBackupBrightness(fs, 99);
}

void assert_manual_backup_protects_same_due_profile_snapshot(bool persistedRevision) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.description = "Old profile";
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    if (persistedRevision) TEST_ASSERT_TRUE(manager.save());
    const uint32_t due = manager.backupDueRevision();
    manager.requestDeferredBackupFromCurrentState();
    manager.serviceDeferredBackup(1000);
    road.description = "New profile";
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    TEST_ASSERT_TRUE(manager.backupToSD());
    TEST_ASSERT_EQUAL_UINT32(due, manager.backupDueRevision());
    const bool accepted = runDeferredSettingsBackupWriterOnceForTest(storage);
    JsonDocument doc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, doc));
    TEST_ASSERT_EQUAL_STRING("New profile", doc["profiles"][0]["description"].as<const char*>());
    TEST_ASSERT_FALSE(accepted);
    serviceAfterWriterBackoff(manager, 2000);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_FALSE(manager.deferredBackupPending());
}

void test_manual_backup_protects_same_due_profile_change() { assert_manual_backup_protects_same_due_profile_snapshot(true); }
void test_manual_backup_protects_profile_change_with_zero_durable_revision() {
    assert_manual_backup_protects_same_due_profile_snapshot(false);
}

void test_completion_holds_sd_lock_and_preserves_request_published_during_old_write() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().brightness = 61;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const uint32_t oldRevision = manager.backupDueRevision();
    manager.serviceDeferredBackup(1000);
    struct PromotionProbe {
        SettingsManager& manager;
        bool promotedUnderLock = false;
        bool published = false;
        bool writingObserved = false;
    } probe{manager};
    static PromotionProbe* activeProbe = nullptr;
    activeProbe = &probe;
    fs::g_mock_fs_rename_state.afterRename = [](const char* from, const char* to) {
        if (std::strcmp(from, SETTINGS_BACKUP_TMP_PATH) != 0 || std::strcmp(to, SETTINGS_BACKUP_PATH) != 0) return;
        auto& current = *activeProbe;
        current.promotedUnderLock = mock_semaphore_is_held(storage.getSDMutex());
        current.writingObserved = current.manager.recoveryStatus().backupWriting;
        // Publish real NVS intent after promotion, before the worker records completion.
        current.manager.mutableSettings().brightness = 99;
        current.published = current.manager.saveDeferredBackup();
    };
    bool completedUnderLock = false;
    bool publishedBeforeCompletion = false;
    mock_preferences::afterWrite() = [&](const char* key) {
        if (std::strcmp(key, kNvsBackupCompletedRevision) != 0) return;
        completedUnderLock = mock_semaphore_is_held(storage.getSDMutex());
        publishedBeforeCompletion = probe.published;
    };
    const bool completed = runDeferredSettingsBackupWriterOnceForTest(storage);
    mock_preferences::afterWrite() = nullptr;
    fs::g_mock_fs_rename_state.afterRename = nullptr;
    activeProbe = nullptr;

    TEST_ASSERT_TRUE(completed);
    TEST_ASSERT_TRUE(probe.promotedUnderLock);
    TEST_ASSERT_TRUE(probe.writingObserved);
    TEST_ASSERT_TRUE(completedUnderLock);
    TEST_ASSERT_TRUE(publishedBeforeCompletion);
    TEST_ASSERT_EQUAL_UINT32(oldRevision,
                             mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    TEST_ASSERT_TRUE(manager.recoveryStatus().hasWrittenSnapshot);
    TEST_ASSERT_FALSE(manager.recoveryStatus().lastWriteMatchesCurrent);
    assertBackupBrightness(fs, 61);
    manager.serviceDeferredBackup(2000);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    assertBackupBrightness(fs, 99);
    TEST_ASSERT_EQUAL_UINT32(manager.backupDueRevision(),
                             mock_preferences::getUnsigned(SETTINGS_NS_META, kNvsBackupCompletedRevision, 0));
}

void test_two_stale_payloads_converge_after_at_most_two_current_writes() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().brightness = 61;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.serviceDeferredBackup(1000);
    DeferredBackupJob* inFlight = nullptr;
    DeferredBackupJob* queued = nullptr;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(gDeferredSettingsBackupState.queue, &inFlight, 0));
    manager.mutableSettings().brightness = 62;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.serviceDeferredBackup(1100);
    manager.mutableSettings().brightness = 99;
    TEST_ASSERT_TRUE(manager.save());
    TEST_ASSERT_FALSE(processDeferredBackupQueueItem(std::unique_ptr<DeferredBackupJob>(inFlight), storage));
    // Worker dequeues its second old payload before main consumes the retry.
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(gDeferredSettingsBackupState.queue, &queued, 0));
    serviceAfterWriterBackoff(manager, 2000);
    TEST_ASSERT_FALSE(processDeferredBackupQueueItem(std::unique_ptr<DeferredBackupJob>(queued), storage));
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    serviceAfterWriterBackoff(manager, 3000);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    manager.serviceDeferredBackup(4000);
    TEST_ASSERT_EQUAL_UINT(0, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_FALSE(manager.deferredBackupPending());
    assertBackupBrightness(fs, 99);
}

void test_request_token_wrap_skips_old_payload_and_retry_keeps_current_token() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    gDeferredSettingsBackupState.requestToken.store(UINT32_MAX - 1u);
    manager.mutableSettings().brightness = 61;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    TEST_ASSERT_EQUAL_UINT32(UINT32_MAX, gDeferredSettingsBackupState.requestToken.load());
    manager.serviceDeferredBackup(1000);
    manager.mutableSettings().brightness = 99;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    TEST_ASSERT_EQUAL_UINT32(1u, gDeferredSettingsBackupState.requestToken.load());
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));
    serviceAfterWriterBackoff(manager, 2000);
    TEST_ASSERT_EQUAL_UINT32(1u, gDeferredSettingsBackupState.requestToken.load());
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    assertBackupBrightness(fs, 99);
    TEST_ASSERT_FALSE(manager.deferredBackupPending());
}

void test_failed_persist_and_absent_sd_attempt_do_not_invalidate_queued_snapshot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    manager.mutableSettings().brightness = 61;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.serviceDeferredBackup(1000);
    const uint32_t requestToken = gDeferredSettingsBackupState.requestToken.load();
    manager.mutableSettings().brightness = 99;
    mock_preferences::set_fail_writes_for_key("brightness");
    TEST_ASSERT_FALSE(manager.saveDeferredBackup());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(SettingsSaveObservation::Failed),
                         static_cast<int>(manager.recoveryStatus().internalSave));
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_EQUAL_UINT32(requestToken, gDeferredSettingsBackupState.requestToken.load());
    storage.reset();
    TEST_ASSERT_FALSE(manager.backupToSD());
    TEST_ASSERT_FALSE(manager.recoveryStatus().sdMounted);
    TEST_ASSERT_FALSE(manager.recoveryStatus().lastWriteMatchesCurrent);
    TEST_ASSERT_EQUAL_UINT32(requestToken, gDeferredSettingsBackupState.requestToken.load());
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    assertBackupBrightness(fs, 61);
    TEST_ASSERT_FALSE(manager.deferredBackupPending());
    TEST_ASSERT_FALSE(manager.recoveryStatus().lastWriteMatchesCurrent); // Failed RAM change is not the saved payload.
}

void test_recovery_status_is_observational_and_profile_changes_invalidate_receipt() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    prepareCurrentBackupSource(manager);
    TEST_ASSERT_TRUE(manager.backupToSD());
    TEST_ASSERT_TRUE(manager.recoveryStatus().lastWriteMatchesCurrent);

    const auto reads = mock_preferences::readOnlyBeginCounts();
    unsigned writes = 0;
    mock_preferences::afterWrite() = [&writes](const char*) { ++writes; };
    const std::string backupPath = (g_tempRoot / "v1simple_backup.json").string();
    fs::mock_set_read_budget_for_full_path(backupPath.c_str(), 1);
    const auto renames = fs::g_mock_fs_rename_state.renameCalls;
    const auto queues = deferredSettingsBackupQueueDepthForTest();
    for (int i = 0; i < 50; ++i) {
        TEST_ASSERT_TRUE(manager.recoveryStatus().lastWriteMatchesCurrent);
    }
    TEST_ASSERT_TRUE(reads == mock_preferences::readOnlyBeginCounts());
    TEST_ASSERT_EQUAL_UINT(0u, writes);
    TEST_ASSERT_EQUAL_UINT(1u, mock_fs_detail::g_read_budget_remaining);
    TEST_ASSERT_EQUAL_UINT(renames, fs::g_mock_fs_rename_state.renameCalls);
    TEST_ASSERT_EQUAL_UINT(queues, deferredSettingsBackupQueueDepthForTest());
    mock_preferences::afterWrite() = nullptr;
    fs::mock_reset_fs_open_state();

    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Later")).success);
    TEST_ASSERT_FALSE(manager.recoveryStatus().lastWriteMatchesCurrent);
    TEST_ASSERT_TRUE(manager.backupToSD());
    TEST_ASSERT_TRUE(manager.recoveryStatus().lastWriteMatchesCurrent);
    manager.requestDeferredPersist();
    TEST_ASSERT_TRUE(manager.recoveryStatus().internalSavePending);
    TEST_ASSERT_FALSE(manager.recoveryStatus().lastWriteMatchesCurrent);
}


void test_partial_profile_loss_preserves_backups_until_assigned_profile_recovers() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    const std::string description = std::string(161, 'r') + " \xc3\xa9\n";
    road.description = description.c_str();
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Spare")).success);
    SettingsManager source(storage, profiles);
    prepareCurrentBackupSource(source);
    source.mutableSettings().slot2_comfort.profileName = "Road";
    TEST_ASSERT_TRUE(source.saveDeferredBackup());
    TEST_ASSERT_TRUE(source.backupToSD());
    JsonDocument good;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, good));
    String goodJson;
    serializeJson(good, goodJson);
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_PREV_PATH));
    TEST_ASSERT_TRUE(fs.remove("/v1profiles/Road.json"));
    TEST_ASSERT_TRUE(fs.remove("/v1profiles/Road.json.meta"));

    for (int slot = 0; slot < 3; ++slot) {
        for (int index = 0; index < 3; ++index) source.mutableSettings().autoPushSlotView(index).config.profileName = "";
        source.mutableSettings().autoPushSlotView(slot).config.profileName = "Road";
        JsonDocument download;
        const auto result = BackupPayloadBuilder::buildBackupDocument(
            download, source.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 1000);
        TEST_ASSERT_EQUAL_INT(1, result.profilesBackedUp);
        TEST_ASSERT_FALSE(result.safeToCommit);
        // A second ordinary backup attempt must not rotate away the last
        // recoverable copy merely because the unrelated Spare survives.
        TEST_ASSERT_FALSE(source.backupToSD());
        TEST_ASSERT_FALSE(source.backupToSD());
        JsonDocument preserved;
        TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, preserved));
        String preservedJson;
        serializeJson(preserved, preservedJson);
        TEST_ASSERT_EQUAL_STRING(goodJson.c_str(), preservedJson.c_str());
        TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_PREV_PATH));
    }
    source.requestDeferredBackupFromCurrentState();
    source.serviceDeferredBackup(1000);
    TEST_ASSERT_EQUAL_UINT(0, deferredSettingsBackupQueueDepthForTest());
    TEST_ASSERT_TRUE(source.deferredBackupPending());

    // A normal later boot can recover the assigned profile and its complete
    // metadata from the preserved backup, then admit healthy backups again.
    resetDeferredSettingsBackupStateForTest();
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    V1Profile recovered;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", recovered));
    TEST_ASSERT_EQUAL_STRING(description.c_str(), recovered.description.c_str());
    TEST_ASSERT_TRUE(rebooted.backupToSD());
    JsonDocument download;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
        download, rebooted.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 2000).safeToCommit);
    TEST_ASSERT_EQUAL_UINT(2, download["profiles"].size());
}

void test_backup_accepts_empty_unassigned_and_complete_canonical_references() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager source(storage, profiles);
    prepareCurrentBackupSource(source);
    JsonDocument doc;
    auto result = BackupPayloadBuilder::buildBackupDocument(
        doc, source.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 1000);
    TEST_ASSERT_TRUE(result.safeToCommit);
    TEST_ASSERT_TRUE(result.profileCatalogGenuinelyEmpty);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    for (int slot = 0; slot < 3; ++slot) source.mutableSettings().autoPushSlotView(slot).config.profileName = "Road";
    result = BackupPayloadBuilder::buildBackupDocument(
        doc, source.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 1000);
    TEST_ASSERT_TRUE(result.safeToCommit);
    TEST_ASSERT_TRUE(source.applyBackupDocument(doc, true).success);
    for (int slot = 0; slot < 3; ++slot) {
        TEST_ASSERT_EQUAL_STRING("Road", source.get().autoPushSlotView(slot).config.profileName.c_str());
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_recovery_status_is_observational_and_profile_changes_invalidate_receipt);
    RUN_TEST(test_littlefs_only_backup_waits_for_sd_without_snapshot_work);
    RUN_TEST(test_unavailable_storage_backup_waits_for_sd_without_snapshot_work);
    RUN_TEST(test_writer_failure_backs_off_without_rebuilding_or_renewing_deadline);
    RUN_TEST(test_partial_profile_loss_preserves_backups_until_assigned_profile_recovers);
    RUN_TEST(test_backup_accepts_empty_unassigned_and_complete_canonical_references);
    RUN_TEST(test_old_worker_before_new_immediate_backup);
    RUN_TEST(test_old_worker_after_new_immediate_backup);
    RUN_TEST(test_old_worker_cannot_replace_promoted_backup_when_completion_marker_failed);
    RUN_TEST(test_failed_newer_promotion_skips_old_bytes_and_rebuilds_current_state);
    RUN_TEST(test_manual_backup_protects_same_due_profile_change);
    RUN_TEST(test_manual_backup_protects_profile_change_with_zero_durable_revision);
    RUN_TEST(test_completion_holds_sd_lock_and_preserves_request_published_during_old_write);
    RUN_TEST(test_two_stale_payloads_converge_after_at_most_two_current_writes);
    RUN_TEST(test_request_token_wrap_skips_old_payload_and_retry_keeps_current_token);
    RUN_TEST(test_failed_persist_and_absent_sd_attempt_do_not_invalidate_queued_snapshot);
    RUN_TEST(test_save_deferred_backup_persists_nvs_and_writes_snapshot_via_writer);
    RUN_TEST(test_service_deferred_backup_retries_after_sd_trylock_busy);
    RUN_TEST(test_deferred_profile_reads_start_only_on_writer);
    RUN_TEST(test_profile_revision_change_requires_a_fresh_deferred_snapshot);
    RUN_TEST(test_drive_shutdown_leaves_dequeued_catalog_work_due);
    RUN_TEST(test_repeated_requests_coalesce_to_latest_snapshot);
    RUN_TEST(test_repeated_save_deferred_backup_calls_coalesce_to_latest_snapshot);
    RUN_TEST(test_immediate_reset_recovers_one_latest_deferred_backup_from_persisted_intent);
    RUN_TEST(test_older_writer_completion_does_not_suppress_newer_persisted_due_revision);
    RUN_TEST(test_completion_revision_write_failure_preserves_deferred_retry);
    RUN_TEST(test_stale_selector_cannot_roll_back_completed_revision);
    RUN_TEST(test_revision_wrap_repeated_writes_never_collide_and_reset_requeues_latest);
    RUN_TEST(test_service_deferred_backup_keeps_pending_when_writer_setup_fails);
    RUN_TEST(test_aborted_shutdown_reopens_deferred_backup_writer_admission);
    RUN_TEST(test_resume_handoffs_work_queued_while_old_deferred_writer_exits);
    RUN_TEST(test_shutdown_exit_discards_late_deferred_payload_and_waits_for_admissions);
    RUN_TEST(test_writer_failure_requeues_backup_request_for_rebuild);
    RUN_TEST(test_restore_pending_deferred_backup_preserves_existing_sd_backup);
    RUN_TEST(test_restore_pending_writers_preserve_unreadable_sd_backup_until_retry);
    RUN_TEST(test_restore_pending_deferred_backup_creates_baseline_when_no_valid_sd_backup_exists);
    RUN_TEST(test_zero_profile_snapshot_with_configured_reference_preserves_good_backup);
    return UNITY_END();
}
