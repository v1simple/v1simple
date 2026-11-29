#include <unity.h>

#include <algorithm>
#include <filesystem>
#include <string>

#include <ArduinoJson.h>

#include "../mocks/Arduino.h"
#include "../mocks/mock_heap_caps_state.h"
#include "../mocks/storage_manager.h"

namespace ArduinoJson {

inline void convertFromJson(JsonVariantConst src, ::String& dst) {
    const char* raw = src.as<const char*>();
    dst = ::String(raw ? raw : "");
}

inline bool canConvertFromJson(JsonVariantConst src, const ::String&) {
    return src.is<const char*>();
}

}  // namespace ArduinoJson

#include "../../src/storage_json_rollback.cpp"
#include "../../src/v1_devices.cpp"
#include "../../src/main_persist.cpp"

#ifndef ARDUINO
SerialClass Serial;
#endif

unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

namespace {

std::filesystem::path g_tempRoot;
int g_tempRootIndex = 0;

std::filesystem::path nextTempRoot() {
    return std::filesystem::temp_directory_path() /
           ("main_device_persistence_" + std::to_string(++g_tempRootIndex));
}

void runQueuedSave() {
    auto task = g_mock_task_create_state.lastTaskFunction;
    TEST_ASSERT_NOT_NULL(task);
    g_mock_task_create_state.lastTaskFunction = nullptr;
    task(g_mock_task_create_state.lastTaskParameter);
}

std::string readCatalog(fs::FS& filesystem) {
    File file = filesystem.open("/v1devices.json", FILE_READ);
    std::string contents;
    if (file) {
        int byte;
        while ((byte = file.read()) >= 0) contents.push_back(static_cast<char>(byte));
        file.close();
    }
    return contents;
}

}  // namespace

void setUp() {
    mockMillis = 1000;
    mockMicros = 1000000;
    mock_reset_heap_caps();
    mock_reset_task_create_state();
    mock_reset_task_delete_state();
    mockTaskDelayHook = nullptr;
    StorageManager::resetMockSdLockState();
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_write_budget();
    deviceStoreSaveState = DirtySaveState{};
    updateV1DeviceStoreConnection(false);
    deviceStoreSavePhase.store(DeviceStoreSavePhase::Idle);
    deviceStoreSaveJob.reset();
    g_tempRoot = nextTempRoot();
    std::filesystem::remove_all(g_tempRoot);
    std::filesystem::create_directories(g_tempRoot);
}

void tearDown() {
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_write_budget();
    if (!g_tempRoot.empty()) {
        std::filesystem::remove_all(g_tempRoot);
    }
}

void test_coordinator_waits_for_interval_then_flushes_injected_store() {
    fs::FS fs(g_tempRoot);
    StorageManager persistenceStorage;
    persistenceStorage.setFilesystem(&fs, false);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));

    processV1DeviceStoreSave(4999, persistenceStorage, devices);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.json"));
    TEST_ASSERT_EQUAL_UINT32(0u, g_mock_task_create_state.standardCalls);

    processV1DeviceStoreSave(5000, persistenceStorage, devices);
    TEST_ASSERT_EQUAL_UINT32(1u, g_mock_task_create_state.standardCalls);
    TEST_ASSERT_EQUAL_INT(0, g_mock_task_create_state.lastCore);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.json"));
    processV1DeviceStoreSave(6000, persistenceStorage, devices);
    TEST_ASSERT_EQUAL_UINT32(1u, g_mock_task_create_state.standardCalls);
    runQueuedSave();
    TEST_ASSERT_EQUAL_UINT32(1u, g_mock_task_delete_state.standardCalls);
    TEST_ASSERT_EQUAL_UINT32(0u, g_mock_task_delete_state.capsCalls);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_TRUE(fs.exists("/v1devices.json"));
    serviceV1DeviceStoreSaveCompletion(6010, devices);
    TEST_ASSERT_FALSE(devices.hasPendingSave());
}

void test_coordinator_defers_busy_sd_without_blocking_then_retries() {
    fs::FS fs(g_tempRoot);
    StorageManager persistenceStorage;
    persistenceStorage.setFilesystem(&fs, true);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("11:22:33:44:55:66"));
    StorageManager::mockSdLockState.failNextTryLockCount = 1;

    processV1DeviceStoreSave(5000, persistenceStorage, devices);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(0u, StorageManager::mockSdLockState.tryAcquireCalls);
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(5010, devices);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(1u, StorageManager::mockSdLockState.tryAcquireCalls);

    processV1DeviceStoreSave(5999, persistenceStorage, devices);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(1u, StorageManager::mockSdLockState.tryAcquireCalls);

    processV1DeviceStoreSave(6000, persistenceStorage, devices);
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(6010, devices);
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(2u, StorageManager::mockSdLockState.tryAcquireCalls);
    TEST_ASSERT_TRUE(fs.exists("/v1devices.json"));
}

void test_coordinator_defers_low_dma_then_recovers_without_losing_dirty_state() {
    fs::FS fs(g_tempRoot);
    StorageManager persistenceStorage;
    persistenceStorage.setFilesystem(&fs, true);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    mock_set_heap_caps(16000, 12000);

    processV1DeviceStoreSave(5000, persistenceStorage, devices);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(0u, g_mock_task_create_state.standardCalls);
    TEST_ASSERT_EQUAL_UINT32(0u, StorageManager::mockSdLockState.tryAcquireCalls);

    mock_set_heap_caps(320000, 8u * 1024u * 1024u);
    processV1DeviceStoreSave(6000, persistenceStorage, devices);
    // The worker has its own heap check after allocating its task stack.
    mock_set_heap_caps(16000, 12000);
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(6010, devices);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(0u, StorageManager::mockSdLockState.tryAcquireCalls);

    mock_set_heap_caps(320000, 8u * 1024u * 1024u);
    processV1DeviceStoreSave(7000, persistenceStorage, devices);
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(7010, devices);
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(1u, StorageManager::mockSdLockState.tryAcquireCalls);
    TEST_ASSERT_TRUE(fs.exists("/v1devices.json"));
}

void test_connected_save_commits_new_edits_to_sd_and_catches_up_mirror_on_disconnect() {
    fs::FS sd(g_tempRoot / "sd");
    fs::FS onboard(g_tempRoot / "onboard");
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&onboard);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&sd, &onboard));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_TRUE(devices.flushPendingSave());
    const std::string originalMirror = readCatalog(onboard);
    TEST_ASSERT_FALSE(originalMirror.empty());

    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("11:22:33:44:55:66"));
    processV1DeviceStoreSave(5000, storage, devices, true);
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("22:33:44:55:66:77"));
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(5010, devices);

    V1DeviceStore firstBoot;
    TEST_ASSERT_TRUE(firstBoot.begin(&sd));
    TEST_ASSERT_EQUAL_UINT(2u, firstBoot.listDevices().size());
    TEST_ASSERT_EQUAL_STRING(originalMirror.c_str(), readCatalog(onboard).c_str());
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(1u, deviceStoreSaveState.diag.success);
    TEST_ASSERT_EQUAL_UINT32(0u, deviceStoreSaveState.diag.fail);

    processV1DeviceStoreSave(10000, storage, devices, true);
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(10010, devices);
    V1DeviceStore secondBoot;
    TEST_ASSERT_TRUE(secondBoot.begin(&sd));
    TEST_ASSERT_EQUAL_UINT(3u, secondBoot.listDevices().size());
    TEST_ASSERT_EQUAL_STRING(originalMirror.c_str(), readCatalog(onboard).c_str());

    const std::string committedPrimary = readCatalog(sd);
    processV1DeviceStoreSave(15000, storage, devices, true);
    processV1DeviceStoreSave(16000, storage, devices, true);
    TEST_ASSERT_EQUAL_UINT32(2u, g_mock_task_create_state.standardCalls);
    TEST_ASSERT_EQUAL_UINT32(2u, deviceStoreSaveState.diag.attempts);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(committedPrimary.c_str(), readCatalog(sd).c_str());
    TEST_ASSERT_EQUAL_STRING(originalMirror.c_str(), readCatalog(onboard).c_str());
    TEST_ASSERT_FALSE(onboard.exists("/v1devices.tmp"));

    processV1DeviceStoreSave(16000, storage, devices, false);
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(16010, devices);
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(readCatalog(sd).c_str(), readCatalog(onboard).c_str());
    V1DeviceStore mirrorBoot;
    TEST_ASSERT_TRUE(mirrorBoot.begin(&onboard));
    TEST_ASSERT_EQUAL_UINT(3u, mirrorBoot.listDevices().size());
}

void test_reinserting_sd_preserves_an_acknowledged_offline_edit_after_two_connected_saves() {
    constexpr char address[] = "AA:BB:CC:DD:EE:FF";
    fs::FS sd(g_tempRoot / "sd");
    fs::FS onboard(g_tempRoot / "onboard");
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&onboard);
    {
        V1DeviceStore connected;
        TEST_ASSERT_TRUE(connected.begin(&sd, &onboard));
        TEST_ASSERT_TRUE(connected.setDeviceName(address, "Initial").fullyMirrored());
        for (unsigned int index = 1; index <= 2; ++index) {
            TEST_ASSERT_TRUE(connected.touchDeviceInMemory(address));
            processV1DeviceStoreSave(5000 * index, storage, connected, true);
            runQueuedSave();
            serviceV1DeviceStoreSaveCompletion(5000 * index + 10, connected);
        }
    }  // Abrupt loss before mirror catch-up, followed by boot without SD.
    {
        V1DeviceStore onboardOnly;
        TEST_ASSERT_TRUE(onboardOnly.begin(&onboard));
        TEST_ASSERT_TRUE(onboardOnly.setDeviceName(address, "Saved without SD").fullyMirrored());
    }
    V1DeviceStore afterReinsertion;
    TEST_ASSERT_TRUE(afterReinsertion.begin(&sd, &onboard));
    TEST_ASSERT_EQUAL_STRING("Saved without SD", afterReinsertion.listDevices().front().name.c_str());
}

void test_failed_catch_up_does_not_make_the_sd_generation_hide_an_offline_edit() {
    constexpr char address[] = "AA:BB:CC:DD:EE:FF";
    fs::FS sd(g_tempRoot / "sd");
    fs::FS onboard(g_tempRoot / "onboard");
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&onboard);
    {
        V1DeviceStore connected;
        TEST_ASSERT_TRUE(connected.begin(&sd, &onboard));
        TEST_ASSERT_TRUE(connected.setDeviceName(address, "Initial").fullyMirrored());
        TEST_ASSERT_TRUE(connected.touchDeviceInMemory(address));
        processV1DeviceStoreSave(5000, storage, connected, true);
        runQueuedSave();
        serviceV1DeviceStoreSaveCompletion(5010, connected);
        const auto oldMirror = readCatalog(onboard);
        fs::mock_reset_fs_rename_state();
        fs::mock_fail_rename_on_call(3); // SD promotion succeeds; onboard promotion fails.
        TEST_ASSERT_FALSE(connected.flushPendingSave());
        TEST_ASSERT_TRUE(connected.hasPendingSave());
        TEST_ASSERT_EQUAL_STRING(oldMirror.c_str(), readCatalog(onboard).c_str());
        fs::mock_reset_fs_rename_state();
    }
    {
        V1DeviceStore onboardOnly;
        TEST_ASSERT_TRUE(onboardOnly.begin(&onboard));
        TEST_ASSERT_TRUE(onboardOnly.setDeviceName(address, "Saved without SD").fullyMirrored());
    }
    V1DeviceStore afterReinsertion;
    TEST_ASSERT_TRUE(afterReinsertion.begin(&sd, &onboard));
    TEST_ASSERT_EQUAL_STRING("Saved without SD", afterReinsertion.listDevices().front().name.c_str());
}

void test_replayed_sd_only_completion_cannot_reopen_same_generation_mirror() {
    constexpr char address[] = "AA:BB:CC:DD:EE:FF";
    fs::FS sd(g_tempRoot / "sd");
    fs::FS onboard(g_tempRoot / "onboard");
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&onboard);
    V1DeviceStore connected;
    TEST_ASSERT_TRUE(connected.begin(&sd, &onboard));
    TEST_ASSERT_TRUE(connected.setDeviceName(address, "Initial").fullyMirrored());
    TEST_ASSERT_TRUE(connected.touchDeviceInMemory(address));
    auto first = connected.captureDriveSave(true);
    TEST_ASSERT_TRUE(first && first->write(storage).committed());
    connected.acceptDriveSave(*first);
    TEST_ASSERT_TRUE(connected.touchDeviceInMemory(address));
    auto second = connected.captureDriveSave(true);
    TEST_ASSERT_TRUE(second && second->write(storage).committed());
    connected.acceptDriveSave(*second);
    TEST_ASSERT_TRUE(connected.flushPendingSave());
    TEST_ASSERT_FALSE(connected.hasPendingSave());
    connected.acceptDriveSave(*second);
    TEST_ASSERT_FALSE(connected.hasPendingSave());
}

void test_connected_save_retries_busy_or_failed_sd_and_flushes_mirror_at_foreground_boundary() {
    fs::FS sd(g_tempRoot / "sd");
    fs::FS onboard(g_tempRoot / "onboard");
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&onboard);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&sd, &onboard));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_TRUE(devices.flushPendingSave());
    const std::string original = readCatalog(sd);
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("11:22:33:44:55:66"));

    StorageManager::mockSdLockState.failNextTryLockCount = 1;
    processV1DeviceStoreSave(5000, storage, devices, true);
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(5010, devices);
    TEST_ASSERT_EQUAL_UINT32(1u, deviceStoreSaveState.diag.deferSdBusy);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(original.c_str(), readCatalog(sd).c_str());
    TEST_ASSERT_EQUAL_STRING(original.c_str(), readCatalog(onboard).c_str());

    processV1DeviceStoreSave(6000, storage, devices, true);
    fs::mock_set_fs_write_budget(0);
    runQueuedSave();
    fs::mock_reset_fs_write_budget();
    serviceV1DeviceStoreSaveCompletion(6010, devices);
    TEST_ASSERT_EQUAL_UINT32(1u, deviceStoreSaveState.diag.fail);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(original.c_str(), readCatalog(sd).c_str());
    TEST_ASSERT_EQUAL_STRING(original.c_str(), readCatalog(onboard).c_str());

    processV1DeviceStoreSave(7000, storage, devices, true);
    runQueuedSave();
    mockMillis = 7010;
    TEST_ASSERT_TRUE(settleV1DeviceStoreSave(devices));
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_TRUE(original != readCatalog(sd));
    TEST_ASSERT_EQUAL_STRING(original.c_str(), readCatalog(onboard).c_str());

    TEST_ASSERT_TRUE(devices.flushPendingSave());
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(readCatalog(sd).c_str(), readCatalog(onboard).c_str());
}

void test_connected_save_writes_onboard_primary_when_sd_is_absent() {
    fs::FS onboard(g_tempRoot);
    StorageManager storage;
    storage.setFilesystem(&onboard, false);
    storage.setLittleFS(&onboard);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&onboard, &onboard));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));

    processV1DeviceStoreSave(5000, storage, devices, true);
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(5010, devices);
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(0u, StorageManager::mockSdLockState.tryAcquireCalls);
    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&onboard));
    TEST_ASSERT_EQUAL_UINT(1u, rebooted.listDevices().size());
}

void test_foreground_settle_cancels_unclaimed_job_before_immediate_write() {
    fs::FS fs(g_tempRoot);
    StorageManager persistenceStorage;
    persistenceStorage.setFilesystem(&fs, false);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    processV1DeviceStoreSave(5000, persistenceStorage, devices);

    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("11:22:33:44:55:66"));
    TEST_ASSERT_TRUE(settleV1DeviceStoreSave(devices));
    TEST_ASSERT_TRUE(devices.flushPendingSave());
    const size_t promotions = fs::g_mock_fs_rename_state.renameCalls;
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(5010, devices);
    TEST_ASSERT_EQUAL_UINT(promotions, fs::g_mock_fs_rename_state.renameCalls);
    TEST_ASSERT_FALSE(devices.hasPendingSave());

    V1DeviceStore reloaded;
    TEST_ASSERT_TRUE(reloaded.begin(&fs));
    TEST_ASSERT_EQUAL_UINT(2u, reloaded.listDevices().size());
}

void test_foreground_settle_bounds_a_running_job_and_accepts_later_completion() {
    fs::FS fs(g_tempRoot);
    StorageManager persistenceStorage;
    persistenceStorage.setFilesystem(&fs, false);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    processV1DeviceStoreSave(5000, persistenceStorage, devices);

    // Model the worker's claim while the storage call is still blocked.
    deviceStoreSavePhase.store(DeviceStoreSavePhase::Running);
    mockMillis = 5000;
    mockTaskDelayHook = []() { mockMillis += 10; };
    TEST_ASSERT_FALSE(settleV1DeviceStoreSave(devices));
    TEST_ASSERT_EQUAL_UINT32(6500u, mockMillis);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.json"));

    mockTaskDelayHook = nullptr;
    deviceStoreSavePhase.store(DeviceStoreSavePhase::Queued);
    runQueuedSave();
    TEST_ASSERT_TRUE(settleV1DeviceStoreSave(devices));
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_TRUE(fs.exists("/v1devices.json"));
}

void test_task_creation_failure_leaves_job_dirty_and_retries() {
    fs::FS fs(g_tempRoot);
    StorageManager persistenceStorage;
    persistenceStorage.setFilesystem(&fs, false);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));

    g_mock_task_create_state.failStandard = true;
    processV1DeviceStoreSave(5000, persistenceStorage, devices);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.json"));
    TEST_ASSERT_TRUE(settleV1DeviceStoreSave(devices));

    g_mock_task_create_state.failStandard = false;
    processV1DeviceStoreSave(6000, persistenceStorage, devices);
    runQueuedSave();
    TEST_ASSERT_TRUE(settleV1DeviceStoreSave(devices));
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_TRUE(fs.exists("/v1devices.json"));
}

void test_reconnect_before_queued_catch_up_keeps_onboard_copy_behind() {
    constexpr char address[] = "AA:BB:CC:DD:EE:FF";
    fs::FS sd(g_tempRoot / "sd");
    fs::FS onboard(g_tempRoot / "onboard");
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&onboard);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&sd, &onboard));
    TEST_ASSERT_TRUE(devices.setDeviceName(address, "Initial").fullyMirrored());
    const std::string laggingMirror = readCatalog(onboard);

    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("11:22:33:44:55:66"));
    processV1DeviceStoreSave(5000, storage, devices, true);
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(5010, devices);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(laggingMirror.c_str(), readCatalog(onboard).c_str());

    processV1DeviceStoreSave(10000, storage, devices, false);
    TEST_ASSERT_EQUAL(DeviceStoreSavePhase::Queued, deviceStoreSavePhase.load());
    updateV1DeviceStoreConnection(true);
    const auto catalog = readCatalog(sd);
    fs::mock_reset_fs_rename_state();
    runQueuedSave();
    serviceV1DeviceStoreSaveCompletion(10020, devices);
    TEST_ASSERT_EQUAL_UINT(0u, fs::g_mock_fs_rename_state.renameCalls);
    TEST_ASSERT_EQUAL_STRING(catalog.c_str(), readCatalog(sd).c_str());
    TEST_ASSERT_EQUAL_STRING(laggingMirror.c_str(), readCatalog(onboard).c_str());
    TEST_ASSERT_TRUE(devices.hasPendingSave());
}

void test_reconnect_while_sd_commit_runs_defers_onboard_write() {
    fs::FS sd(g_tempRoot / "sd");
    fs::FS onboard(g_tempRoot / "onboard");
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&onboard);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&sd, &onboard));
    TEST_ASSERT_TRUE(devices.setDeviceName("AA:BB:CC:DD:EE:FF", "Initial").fullyMirrored());
    const std::string original = readCatalog(sd);

    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("11:22:33:44:55:66"));
    processV1DeviceStoreSave(5000, storage, devices, false);
    fs::mock_reset_fs_rename_state();
    fs::g_mock_fs_rename_state.afterRename = [](const char*, const char* to) {
        // The first promotion belongs to SD, before any onboard work starts.
        if (std::string(to) == "/v1devices.json") {
            updateV1DeviceStoreConnection(true);
        }
    };
    runQueuedSave();
    fs::mock_reset_fs_rename_state();
    serviceV1DeviceStoreSaveCompletion(5010, devices);
    TEST_ASSERT_TRUE(original != readCatalog(sd));
    TEST_ASSERT_EQUAL_STRING(original.c_str(), readCatalog(onboard).c_str());
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(1u, deviceStoreSaveState.diag.success);
}

void test_connected_save_with_existing_two_generation_lag_preserves_later_offline_edit() {
    constexpr char address[] = "AA:BB:CC:DD:EE:FF";
    fs::FS sd(g_tempRoot / "sd");
    fs::FS onboard(g_tempRoot / "onboard");
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&onboard);
    {
        V1DeviceStore initial;
        TEST_ASSERT_TRUE(initial.begin(&sd, &onboard));
        TEST_ASSERT_TRUE(initial.setDeviceName(address, "Initial").fullyMirrored());
    }
    {
        V1DeviceStore sdOnly;
        TEST_ASSERT_TRUE(sdOnly.begin(&sd));
        TEST_ASSERT_TRUE(sdOnly.setDeviceName(address, "SD edit 1").fullyMirrored());
        TEST_ASSERT_TRUE(sdOnly.setDeviceName(address, "SD edit 2").fullyMirrored());
    }
    {
        V1DeviceStore connected;
        fs::mock_set_fs_write_budget(0);
        TEST_ASSERT_TRUE(connected.begin(&sd, &onboard));
        fs::mock_reset_fs_write_budget();
        TEST_ASSERT_TRUE(connected.hasPendingSave());
        TEST_ASSERT_TRUE(connected.touchDeviceInMemory("11:22:33:44:55:66"));
        processV1DeviceStoreSave(5000, storage, connected, true);
        runQueuedSave();
        serviceV1DeviceStoreSaveCompletion(5010, connected);
        TEST_ASSERT_FALSE(connected.hasPendingSave());
        TEST_ASSERT_EQUAL_STRING(readCatalog(sd).c_str(), readCatalog(onboard).c_str());
    }
    {
        V1DeviceStore onboardOnly;
        TEST_ASSERT_TRUE(onboardOnly.begin(&onboard));
        TEST_ASSERT_TRUE(onboardOnly.setDeviceName(address, "Saved without SD").fullyMirrored());
    }
    V1DeviceStore reinserted;
    TEST_ASSERT_TRUE(reinserted.begin(&sd, &onboard));
    const auto devices = reinserted.listDevices();
    const auto edited = std::find_if(devices.begin(), devices.end(),
                                     [&address](const V1DeviceRecord& device) { return device.address == address; });
    TEST_ASSERT_TRUE(edited != devices.end());
    TEST_ASSERT_EQUAL_STRING("Saved without SD", edited->name.c_str());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_reconnect_before_queued_catch_up_keeps_onboard_copy_behind);
    RUN_TEST(test_reconnect_while_sd_commit_runs_defers_onboard_write);
    RUN_TEST(test_connected_save_with_existing_two_generation_lag_preserves_later_offline_edit);
    RUN_TEST(test_coordinator_waits_for_interval_then_flushes_injected_store);
    RUN_TEST(test_coordinator_defers_busy_sd_without_blocking_then_retries);
    RUN_TEST(test_coordinator_defers_low_dma_then_recovers_without_losing_dirty_state);
    RUN_TEST(test_connected_save_commits_new_edits_to_sd_and_catches_up_mirror_on_disconnect);
    RUN_TEST(test_connected_save_retries_busy_or_failed_sd_and_flushes_mirror_at_foreground_boundary);
    RUN_TEST(test_reinserting_sd_preserves_an_acknowledged_offline_edit_after_two_connected_saves);
    RUN_TEST(test_failed_catch_up_does_not_make_the_sd_generation_hide_an_offline_edit);
    RUN_TEST(test_replayed_sd_only_completion_cannot_reopen_same_generation_mirror);
    RUN_TEST(test_connected_save_writes_onboard_primary_when_sd_is_absent);
    RUN_TEST(test_foreground_settle_cancels_unclaimed_job_before_immediate_write);
    RUN_TEST(test_foreground_settle_bounds_a_running_job_and_accepts_later_completion);
    RUN_TEST(test_task_creation_failure_leaves_job_dirty_and_retries);
    return UNITY_END();
}
