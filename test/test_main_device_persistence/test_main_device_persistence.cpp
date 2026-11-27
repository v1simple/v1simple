#include <unity.h>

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

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_coordinator_waits_for_interval_then_flushes_injected_store);
    RUN_TEST(test_coordinator_defers_busy_sd_without_blocking_then_retries);
    RUN_TEST(test_coordinator_defers_low_dma_then_recovers_without_losing_dirty_state);
    RUN_TEST(test_foreground_settle_cancels_unclaimed_job_before_immediate_write);
    RUN_TEST(test_foreground_settle_bounds_a_running_job_and_accepts_later_completion);
    RUN_TEST(test_task_creation_failure_leaves_job_dirty_and_retries);
    return UNITY_END();
}
