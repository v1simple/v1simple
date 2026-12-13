#include <unity.h>

#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <ArduinoJson.h>

#include "../mocks/Arduino.h"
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

#ifndef ARDUINO
SerialClass Serial;
#endif

unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

namespace {

std::filesystem::path g_tempRoot;
int g_tempRootIndex = 0;

struct DriveSaveLockObservation {
    SemaphoreHandle_t mutex;
    std::vector<bool> heldAtPromotion;
    unsigned pacedYields = 0;
    bool heldDuringPacing = false;
};
DriveSaveLockObservation* g_driveSaveLocks = nullptr;

StorageManager configureDriveStorage(fs::FS& filesystem, fs::FS& onboard) {
    StorageManager storage;
    storage.reset();
    storage.setFilesystem(&filesystem, &filesystem != &onboard);
    storage.setLittleFS(&onboard);
    return storage;
}

std::filesystem::path nextTempRoot() {
    return std::filesystem::temp_directory_path() /
           ("v1_devices_" + std::to_string(++g_tempRootIndex));
}

void writeFileFromString(fs::FS& fs, const char* path, const char* contents) {
    File file = fs.open(path, FILE_WRITE);
    TEST_ASSERT_TRUE(file);
    TEST_ASSERT_EQUAL_UINT(std::strlen(contents), file.print(contents));
    file.close();
}

void writeFileFromBytes(fs::FS& fs, const char* path, const std::string& contents) {
    File file = fs.open(path, FILE_WRITE);
    TEST_ASSERT_TRUE(file);
    TEST_ASSERT_EQUAL_UINT(contents.size(),
                           file.write(reinterpret_cast<const uint8_t*>(contents.data()), contents.size()));
    file.close();
}

std::string readFileToString(fs::FS& fs, const char* path) {
    File file = fs.open(path, FILE_READ);
    if (!file) return {};
    std::string contents;
    int byte = 0;
    while ((byte = file.read()) >= 0) contents.push_back(static_cast<char>(byte));
    file.close();
    return contents;
}

void writeDeviceStoreDocument(fs::FS& fs, const char* path, JsonDocument& doc) {
    doc["crc32"] = deviceStoreContentCrc(doc);
    String serialized;
    serializeJson(doc, serialized);
    writeFileFromString(fs, path, serialized.c_str());
}

JsonObject addValidV4Device(JsonDocument& doc, const char* name = "Captured") {
    doc["version"] = 4;
    doc["generation"] = 7;
    JsonObject device = doc["devices"].to<JsonArray>().add<JsonObject>();
    device["address"] = "AA:BB:CC:DD:EE:FF";
    device["name"] = name;
    device["defaultProfile"] = 2;
    device["lastSeenMs"] = 7000;
    JsonObject snapshot = device["snapshot"].to<JsonObject>();
    snapshot["capturedBootId"] = 10;
    snapshot["capturedUptimeMs"] = 2000;
    snapshot["sessionGeneration"] = 3;
    snapshot["captureTimedOut"] = false;
    snapshot["firmwareVersion"] = 41039;
    snapshot["mode"] = static_cast<uint8_t>('A');
    return device;
}

}  // namespace

void setUp() {
    mockMillis = 1000;
    mockMicros = 1000000;
    mock_reset_heap_caps();
    mock_reset_semaphore_state();
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_write_budget();
    fs::mock_reset_fs_open_state();
    fs::mock_reset_fs_remove_state();
    g_tempRoot = nextTempRoot();
    std::filesystem::remove_all(g_tempRoot);
    std::filesystem::create_directories(g_tempRoot);
}

void tearDown() {
    mock_reset_heap_caps();
    mock_reset_semaphore_state();
    mockTaskDelayHook = nullptr;
    g_driveSaveLocks = nullptr;
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_write_budget();
    fs::mock_reset_fs_open_state();
    fs::mock_reset_fs_remove_state();
    if (!g_tempRoot.empty()) {
        std::filesystem::remove_all(g_tempRoot);
    }
}

String catalogAddress(unsigned int index) {
    char address[18];
    snprintf(address, sizeof(address), "00:00:00:00:00:%02X", index);
    return String(address);
}

void seedDeviceCatalog(V1DeviceStore& devices, unsigned int count) {
    for (unsigned int index = 0; index < count; ++index) {
        mockMillis = 100000 + index;
        TEST_ASSERT_TRUE(devices.upsertDevice(catalogAddress(index)));
    }
}

bool catalogContains(const V1DeviceStore& devices, const String& address) {
    for (const auto& record : devices.listDevices()) {
        if (record.address == address) return true;
    }
    return false;
}

void test_new_device_survives_cross_boot_capacity_for_every_insertion_path() {
    for (unsigned int count : {16u, 15u}) {
        for (int action = 0; action < 4; ++action) {
            const auto root = g_tempRoot / (std::to_string(count) + "_" + std::to_string(action));
            std::filesystem::create_directories(root);
            fs::FS fs(root);
            V1DeviceStore priorBoot;
            TEST_ASSERT_TRUE(priorBoot.begin(&fs));
            seedDeviceCatalog(priorBoot, count);
            mockMillis = 1000;
            V1DeviceStore currentBoot;
            TEST_ASSERT_TRUE(currentBoot.begin(&fs));
            const String added = "AA:BB:CC:DD:EE:FF";
            if (action == 0) TEST_ASSERT_TRUE(currentBoot.setDeviceName(added, "Newest detector"));
            if (action == 1) TEST_ASSERT_TRUE(currentBoot.setDeviceDefaultProfile(added, 2));
            if (action == 2) TEST_ASSERT_TRUE(currentBoot.upsertDevice(added));
            if (action == 3) {
                TEST_ASSERT_TRUE(currentBoot.touchDeviceInMemory(added));
                TEST_ASSERT_TRUE(currentBoot.hasPendingSave());
                TEST_ASSERT_TRUE(currentBoot.flushPendingSave());
            }
            TEST_ASSERT_TRUE(catalogContains(currentBoot, added));
            V1DeviceStore reloaded;
            TEST_ASSERT_TRUE(reloaded.begin(&fs));
            const auto records = reloaded.listDevices();
            TEST_ASSERT_EQUAL_UINT(16, records.size());
            TEST_ASSERT_EQUAL_STRING(added.c_str(), records.front().address.c_str());
            TEST_ASSERT_EQUAL_UINT32(1000, records.front().lastSeenMs);
            if (action == 0) TEST_ASSERT_EQUAL_STRING("Newest detector", records.front().name.c_str());
            if (action == 1) TEST_ASSERT_EQUAL_UINT8(2, records.front().defaultProfile);
            TEST_ASSERT_EQUAL(count == 15, catalogContains(reloaded, catalogAddress(0)));
            TEST_ASSERT_TRUE(catalogContains(reloaded, catalogAddress(count - 1)));
        }
    }
}

void test_recency_survives_successive_boots_and_existing_device_metadata_edits() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore original;
    TEST_ASSERT_TRUE(original.begin(&fs));
    seedDeviceCatalog(original, 16);
    mockMillis = 1000;
    V1DeviceStore secondBoot;
    TEST_ASSERT_TRUE(secondBoot.begin(&fs));
    TEST_ASSERT_TRUE(secondBoot.touchDeviceInMemory(catalogAddress(0)));
    TEST_ASSERT_TRUE(secondBoot.flushPendingSave());

    mockMillis = 5;
    V1DeviceStore thirdBoot;
    TEST_ASSERT_TRUE(thirdBoot.begin(&fs));
    TEST_ASSERT_EQUAL_STRING(catalogAddress(0).c_str(), thirdBoot.listDevices().front().address.c_str());
    // Editing metadata is not another sighting and must not alter recency.
    const auto beforeEdit = thirdBoot.listDevices();
    TEST_ASSERT_TRUE(thirdBoot.setDeviceName(catalogAddress(1), "Oldest edited"));
    TEST_ASSERT_TRUE(thirdBoot.setDeviceDefaultProfile(catalogAddress(1), 3));
    const auto afterEdit = thirdBoot.listDevices();
    for (size_t index = 0; index < beforeEdit.size(); ++index) {
        TEST_ASSERT_EQUAL_STRING(beforeEdit[index].address.c_str(), afterEdit[index].address.c_str());
        TEST_ASSERT_EQUAL_UINT32(beforeEdit[index].lastSeenMs, afterEdit[index].lastSeenMs);
    }
    TEST_ASSERT_TRUE(thirdBoot.upsertDevice("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_FALSE(catalogContains(thirdBoot, catalogAddress(1)));
    TEST_ASSERT_TRUE(catalogContains(thirdBoot, catalogAddress(0)));

    mockMillis = 0;
    V1DeviceStore fourthBoot;
    TEST_ASSERT_TRUE(fourthBoot.begin(&fs));
    TEST_ASSERT_TRUE(fourthBoot.upsertDevice("11:22:33:44:55:66"));
    V1DeviceStore reloaded;
    TEST_ASSERT_TRUE(reloaded.begin(&fs));
    const auto records = reloaded.listDevices();
    TEST_ASSERT_EQUAL_UINT(16, records.size());
    TEST_ASSERT_EQUAL_STRING("11:22:33:44:55:66", records[0].address.c_str());
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", records[1].address.c_str());
    TEST_ASSERT_EQUAL_STRING(catalogAddress(0).c_str(), records[2].address.c_str());
    TEST_ASSERT_FALSE(catalogContains(reloaded, catalogAddress(2)));
}

void test_device_name_rejects_non_roundtrippable_bytes_without_mutation() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.setDeviceName("AA:BB:CC:DD:EE:FF", "Original"));
    const std::string before = readFileToString(fs, "/v1devices.json");

    for (const uint8_t byte : {uint8_t{0x01}, uint8_t{0xff}}) {
        String invalid("BAD");
        invalid += static_cast<char>(byte);
        TEST_ASSERT_FALSE(devices.setDeviceName("AA:BB:CC:DD:EE:FF", invalid));
        TEST_ASSERT_EQUAL_STRING("Original", devices.listDevices().front().name.c_str());
        TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(fs, "/v1devices.json").c_str());
    }
}

void test_device_recency_survives_mirror_recovery_and_millis_wrap() {
    std::filesystem::create_directories(g_tempRoot / "sd");
    std::filesystem::create_directories(g_tempRoot / "little");
    fs::FS sd(g_tempRoot / "sd"), little(g_tempRoot / "little");
    V1DeviceStore initial;
    TEST_ASSERT_TRUE(initial.begin(&sd, &little));
    seedDeviceCatalog(initial, 16);
    V1DeviceStore offline;
    TEST_ASSERT_TRUE(offline.begin(&little));
    mockMillis = UINT32_MAX - 1;
    TEST_ASSERT_TRUE(offline.upsertDevice(catalogAddress(0)));
    mockMillis = 0;
    TEST_ASSERT_TRUE(offline.upsertDevice(catalogAddress(1)));
    TEST_ASSERT_TRUE(offline.upsertDevice("AA:BB:CC:DD:EE:FF"));
    V1DeviceStore returned;
    TEST_ASSERT_TRUE(returned.begin(&sd, &little));
    TEST_ASSERT_EQUAL_STRING(readFileToString(little, "/v1devices.json").c_str(),
                             readFileToString(sd, "/v1devices.json").c_str());
    TEST_ASSERT_TRUE(sd.rename("/v1devices.json", "/v1devices.json.prev"));
    writeFileFromString(sd, "/v1devices.json", "invalid");
    V1DeviceStore recovered;
    TEST_ASSERT_TRUE(recovered.begin(&sd));
    const auto records = recovered.listDevices();
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", records[0].address.c_str());
    TEST_ASSERT_EQUAL_STRING(catalogAddress(1).c_str(), records[1].address.c_str());
    TEST_ASSERT_EQUAL_STRING(catalogAddress(0).c_str(), records[2].address.c_str());
    TEST_ASSERT_FALSE(catalogContains(recovered, catalogAddress(2)));
}

void test_touch_defers_device_write_until_flush_and_reloads_saved_record() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));

    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("aa-bb-cc-dd-ee-ff"));
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.json"));

    TEST_ASSERT_TRUE(devices.flushPendingSave());
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_TRUE(fs.exists("/v1devices.json"));

    V1DeviceStore reloaded;
    TEST_ASSERT_TRUE(reloaded.begin(&fs));
    const std::vector<V1DeviceRecord> records = reloaded.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", records[0].address.c_str());
    TEST_ASSERT_EQUAL_UINT32(1000u, records[0].lastSeenMs);
}

void test_drive_save_clears_pending_only_after_committed_completion() {
    fs::FS filesystem(g_tempRoot);
    auto storage = configureDriveStorage(filesystem, filesystem);
    V1DeviceStore devices;
    TEST_ASSERT_FALSE(devices.captureDriveSave());
    TEST_ASSERT_TRUE(devices.begin(&filesystem));
    TEST_ASSERT_FALSE(devices.captureDriveSave());
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));

    mockStringCopyAssignmentsBeforeFailure = 0;
    const auto failedCapture = devices.captureDriveSave();
    mockStringCopyAssignmentsBeforeFailure = -1;
    TEST_ASSERT_FALSE(failedCapture);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_FALSE(filesystem.exists("/v1devices.json"));

    const auto save = devices.captureDriveSave();
    TEST_ASSERT_TRUE(save);
    devices.acceptDriveSave(*save);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_FALSE(filesystem.exists("/v1devices.json"));

    TEST_ASSERT_TRUE(save->write(storage).fullyMirrored());
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    const std::string committed = readFileToString(filesystem, "/v1devices.json");
    TEST_ASSERT_TRUE(save->write(storage).fullyMirrored());
    TEST_ASSERT_EQUAL_STRING(committed.c_str(), readFileToString(filesystem, "/v1devices.json").c_str());
    devices.acceptDriveSave(*save);
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_FALSE(devices.captureDriveSave());

    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&filesystem));
    const auto records = rebooted.listDevices();
    TEST_ASSERT_EQUAL_UINT(1, records.size());
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", records.front().address.c_str());
}

void assertOlderDriveSaveKeepsNewerEdit(bool snapshotEdit) {
    fs::FS filesystem(g_tempRoot);
    auto storage = configureDriveStorage(filesystem, filesystem);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&filesystem));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    const auto firstSave = devices.captureDriveSave();
    TEST_ASSERT_TRUE(firstSave);

    mockMillis = 2000;
    if (snapshotEdit) {
        V1DetectorSnapshot snapshot;
        snapshot.available = true;
        snapshot.hasMode = true;
        snapshot.mode = 'A';
        TEST_ASSERT_TRUE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", snapshot));
    } else {
        TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    }

    TEST_ASSERT_TRUE(firstSave->write(storage).fullyMirrored());
    devices.acceptDriveSave(*firstSave);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    V1DeviceStore firstBoot;
    TEST_ASSERT_TRUE(firstBoot.begin(&filesystem));
    const auto firstRecords = firstBoot.listDevices();
    TEST_ASSERT_EQUAL_UINT(1, firstRecords.size());
    TEST_ASSERT_EQUAL_UINT32(1000u, firstRecords.front().lastSeenMs);
    TEST_ASSERT_FALSE(firstRecords.front().snapshot.available);
    const auto liveRecords = devices.listDevices();
    TEST_ASSERT_EQUAL_UINT(1, liveRecords.size());
    TEST_ASSERT_EQUAL_UINT32(2000u, liveRecords.front().lastSeenMs);
    TEST_ASSERT_EQUAL_INT(snapshotEdit, liveRecords.front().snapshot.available);

    const auto newestSave = devices.captureDriveSave();
    TEST_ASSERT_TRUE(newestSave);
    TEST_ASSERT_TRUE(newestSave->write(storage).fullyMirrored());
    devices.acceptDriveSave(*newestSave);
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    V1DeviceStore finalBoot;
    TEST_ASSERT_TRUE(finalBoot.begin(&filesystem));
    const auto records = finalBoot.listDevices();
    TEST_ASSERT_EQUAL_UINT(1, records.size());
    TEST_ASSERT_EQUAL_UINT32(2000u, records.front().lastSeenMs);
    TEST_ASSERT_EQUAL_INT(snapshotEdit, records.front().snapshot.available);
    if (snapshotEdit) TEST_ASSERT_EQUAL_CHAR('A', records.front().snapshot.mode);
}

void test_drive_save_preserves_newer_touch_until_next_commit() {
    assertOlderDriveSaveKeepsNewerEdit(false);
}

void test_drive_save_preserves_newer_snapshot_until_next_commit() {
    assertOlderDriveSaveKeepsNewerEdit(true);
}

void assertDriveSavePacesOnlyOnboardWrites(bool onboardOnly) {
    const auto sdRoot = g_tempRoot / "sd";
    const auto onboardRoot = g_tempRoot / "onboard";
    fs::FS sd(sdRoot);
    fs::FS onboard(onboardRoot);
    auto storage = configureDriveStorage(onboardOnly ? onboard : sd, onboard);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(onboardOnly ? &onboard : &sd, onboardOnly ? nullptr : &onboard));
    for (unsigned index = 0; index < 3; ++index) {
        TEST_ASSERT_TRUE(devices.touchDeviceInMemory(catalogAddress(index)));
    }
    const auto save = devices.captureDriveSave();
    TEST_ASSERT_TRUE(save);

    DriveSaveLockObservation locks{storage.getSDMutex(), {}};
    g_driveSaveLocks = &locks;
    fs::g_mock_fs_rename_state.afterRename = [](const char* from, const char* to) {
        if (std::strcmp(from, "/v1devices.tmp") == 0 && std::strcmp(to, "/v1devices.json") == 0) {
            g_driveSaveLocks->heldAtPromotion.push_back(mock_semaphore_is_held(g_driveSaveLocks->mutex));
        }
    };
    mockTaskDelayHook = [] {
        ++g_driveSaveLocks->pacedYields;
        g_driveSaveLocks->heldDuringPacing |= mock_semaphore_is_held(g_driveSaveLocks->mutex);
    };
    std::vector<fs::MockFileWrite> writes;
    fs::mock_capture_file_writes(&writes);
    const auto saved = save->write(storage);
    fs::mock_capture_file_writes(nullptr);
    mockTaskDelayHook = nullptr;
    fs::g_mock_fs_rename_state.afterRename = nullptr;
    g_driveSaveLocks = nullptr;
    TEST_ASSERT_TRUE(saved.fullyMirrored());
    devices.acceptDriveSave(*save);

    const std::string committed = readFileToString(onboard, "/v1devices.json");
    TEST_ASSERT_GREATER_THAN_UINT(512, committed.size());
    const size_t firstOnboardWrite = onboardOnly ? 0 : 1;
    TEST_ASSERT_EQUAL_UINT(firstOnboardWrite + (committed.size() + 511u) / 512u, writes.size());
    TEST_ASSERT_EQUAL_UINT(writes.size() - firstOnboardWrite, locks.pacedYields);
    TEST_ASSERT_FALSE(locks.heldDuringPacing);
    TEST_ASSERT_EQUAL_UINT(firstOnboardWrite + 1, locks.heldAtPromotion.size());
    TEST_ASSERT_FALSE(locks.heldAtPromotion.back());
    if (!onboardOnly) {
        TEST_ASSERT_TRUE(locks.heldAtPromotion.front());
        TEST_ASSERT_TRUE(writes.front().path == sdRoot / "v1devices.tmp");
        TEST_ASSERT_EQUAL_UINT(committed.size(), writes.front().requestedBytes);
        TEST_ASSERT_EQUAL_STRING(committed.c_str(), readFileToString(sd, "/v1devices.json").c_str());
    }
    size_t remaining = committed.size();
    for (size_t index = firstOnboardWrite; index < writes.size(); ++index) {
        TEST_ASSERT_TRUE(writes[index].path == onboardRoot / "v1devices.tmp");
        const size_t expected = std::min<size_t>(512, remaining);
        TEST_ASSERT_EQUAL_UINT(expected, writes[index].requestedBytes);
        remaining -= expected;
    }
    TEST_ASSERT_EQUAL_UINT(0, remaining);

    mockMillis = 2000;
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory(catalogAddress(0)));
    writes.clear();
    fs::mock_capture_file_writes(&writes);
    const bool flushed = devices.flushPendingSave();
    fs::mock_capture_file_writes(nullptr);
    TEST_ASSERT_TRUE(flushed);
    TEST_ASSERT_EQUAL_UINT(onboardOnly ? 1 : 2, writes.size());
    TEST_ASSERT_TRUE(writes.back().path == onboardRoot / "v1devices.tmp");
    TEST_ASSERT_EQUAL_UINT(readFileToString(onboard, "/v1devices.json").size(), writes.back().requestedBytes);
}

void test_drive_save_paces_onboard_mirror_but_keeps_sd_bulk_write() {
    assertDriveSavePacesOnlyOnboardWrites(false);
}

void test_drive_save_paces_onboard_primary_when_sd_is_absent() {
    assertDriveSavePacesOnlyOnboardWrites(true);
}

void test_failed_drive_save_preserves_pending_edit_and_committed_catalog() {
    fs::FS filesystem(g_tempRoot);
    auto storage = configureDriveStorage(filesystem, filesystem);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&filesystem));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("11:22:33:44:55:66"));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("22:33:44:55:66:77"));
    TEST_ASSERT_TRUE(devices.flushPendingSave());
    const std::string original = readFileToString(filesystem, "/v1devices.json");
    TEST_ASSERT_GREATER_THAN_UINT(520, original.size());

    mockMillis = 2000;
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    const auto failedSave = devices.captureDriveSave();
    TEST_ASSERT_TRUE(failedSave);
    fs::mock_set_fs_write_budget(520); // First onboard chunk succeeds and the second is short.
    TEST_ASSERT_EQUAL_INT(V1DeviceMutationStatus::NotCommitted, failedSave->write(storage).status);
    fs::mock_reset_fs_write_budget();
    devices.acceptDriveSave(*failedSave);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_UINT32(2000u, devices.listDevices().front().lastSeenMs);
    TEST_ASSERT_EQUAL_STRING(original.c_str(), readFileToString(filesystem, "/v1devices.json").c_str());
    TEST_ASSERT_FALSE(filesystem.exists("/v1devices.tmp"));

    TEST_ASSERT_TRUE(devices.flushPendingSave());
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&filesystem));
    TEST_ASSERT_EQUAL_UINT32(2000u, rebooted.listDevices().front().lastSeenMs);
}

void test_drive_save_partial_commit_preserves_mirror_retry() {
    fs::FS primary(g_tempRoot / "primary");
    fs::FS secondary(g_tempRoot / "secondary");
    auto storage = configureDriveStorage(primary, secondary);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&primary, &secondary));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_TRUE(devices.flushPendingSave());
    const std::string original = readFileToString(secondary, "/v1devices.json");

    mockMillis = 2000;
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    const auto save = devices.captureDriveSave();
    TEST_ASSERT_TRUE(save);
    fs::mock_reset_fs_rename_state();
    fs::mock_fail_rename_on_call(3); // The primary is durable before secondary promotion starts.
    TEST_ASSERT_EQUAL_INT(V1DeviceMutationStatus::PrimaryCommittedMirrorPending, save->write(storage).status);
    devices.acceptDriveSave(*save);
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_NOT_EQUAL(0, original.compare(readFileToString(primary, "/v1devices.json")));
    TEST_ASSERT_EQUAL_STRING(original.c_str(), readFileToString(secondary, "/v1devices.json").c_str());

    const auto mirrorRetry = devices.captureDriveSave();
    TEST_ASSERT_TRUE(mirrorRetry);
    TEST_ASSERT_TRUE(mirrorRetry->write(storage).fullyMirrored());
    devices.acceptDriveSave(*mirrorRetry);
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(readFileToString(primary, "/v1devices.json").c_str(),
                             readFileToString(secondary, "/v1devices.json").c_str());
    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&primary, &secondary));
    TEST_ASSERT_EQUAL_UINT32(2000u, rebooted.listDevices().front().lastSeenMs);
}

void test_failed_deferred_promotion_preserves_live_store_and_retry_succeeds() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_TRUE(devices.flushPendingSave());

    mockMillis = 2000;
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    fs::mock_fail_next_rename();

    TEST_ASSERT_FALSE(devices.flushPendingSave());
    TEST_ASSERT_TRUE(devices.hasPendingSave());

    V1DeviceStore unchanged;
    TEST_ASSERT_TRUE(unchanged.begin(&fs));
    const std::vector<V1DeviceRecord> beforeRetry = unchanged.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(beforeRetry.size()));
    TEST_ASSERT_EQUAL_UINT32(1000u, beforeRetry[0].lastSeenMs);

    TEST_ASSERT_TRUE(devices.flushPendingSave());
    TEST_ASSERT_FALSE(devices.hasPendingSave());

    V1DeviceStore updated;
    TEST_ASSERT_TRUE(updated.begin(&fs));
    const std::vector<V1DeviceRecord> afterRetry = updated.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(afterRetry.size()));
    TEST_ASSERT_EQUAL_UINT32(2000u, afterRetry[0].lastSeenMs);
}

void test_load_uses_valid_rollback_when_live_store_is_invalid() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("11:22:33:44:55:66"));
    TEST_ASSERT_TRUE(devices.flushPendingSave());

    TEST_ASSERT_TRUE(fs.rename("/v1devices.json", "/v1devices.json.prev"));
    writeFileFromString(fs, "/v1devices.json", "{not-json");

    V1DeviceStore reloaded;
    TEST_ASSERT_TRUE(reloaded.begin(&fs));
    const std::vector<V1DeviceRecord> records = reloaded.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("11:22:33:44:55:66", records[0].address.c_str());
}

void test_begin_migrates_device_store_from_secondary_filesystem() {
    const std::filesystem::path importRoot = nextTempRoot();
    std::filesystem::remove_all(importRoot);
    std::filesystem::create_directories(importRoot);

    fs::FS primary(g_tempRoot);
    fs::FS secondary(importRoot);
    V1DeviceStore source;
    TEST_ASSERT_TRUE(source.begin(&secondary));
    TEST_ASSERT_TRUE(source.setDeviceName("AA:BB:CC:DD:EE:FF", "Road V1"));
    TEST_ASSERT_TRUE(source.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 2));

    V1DeviceStore migrated;
    TEST_ASSERT_TRUE(migrated.begin(&primary, &secondary));
    TEST_ASSERT_TRUE(primary.exists("/v1devices.json"));
    const std::vector<V1DeviceRecord> records = migrated.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Road V1", records[0].name.c_str());
    TEST_ASSERT_EQUAL_UINT8(2u, records[0].defaultProfile);

    std::filesystem::remove_all(importRoot);
}

void assertShortDeviceStoreIoPreservesCommittedCatalog(bool shortReadback) {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.setDeviceName("AA:BB:CC:DD:EE:FF", "Original"));
    const std::string committed = readFileToString(fs, "/v1devices.json");

    if (shortReadback) {
        fs::mock_set_read_budget_for_full_path((g_tempRoot / "v1devices.tmp").c_str(), 20);
    } else {
        fs::mock_set_fs_write_budget(20);
    }
    const V1DeviceMutationResult failed =
        devices.setDeviceName("AA:BB:CC:DD:EE:FF", "Changed");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(V1DeviceMutationStatus::NotCommitted),
                          static_cast<int>(failed.status));
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING("Original", devices.listDevices().front().name.c_str());
    TEST_ASSERT_EQUAL_STRING(committed.c_str(), readFileToString(fs, "/v1devices.json").c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.tmp"));

    fs::mock_reset_fs_write_budget();
    fs::mock_reset_fs_open_state();
    V1DeviceStore afterReboot;
    TEST_ASSERT_TRUE(afterReboot.begin(&fs));
    const std::vector<V1DeviceRecord> records = afterReboot.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Original", records[0].name.c_str());
}

void test_short_device_store_write_fails_and_preserves_committed_catalog() {
    assertShortDeviceStoreIoPreservesCommittedCatalog(false);
}

void test_short_device_store_readback_fails_and_preserves_committed_catalog() {
    assertShortDeviceStoreIoPreservesCommittedCatalog(true);
}

void test_newer_fallback_device_edit_wins_when_stale_sd_returns() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1DeviceStore initial;
    TEST_ASSERT_TRUE(initial.begin(&sd, &little));
    TEST_ASSERT_TRUE(initial.setDeviceName("AA:BB:CC:DD:EE:FF", "Before"));
    TEST_ASSERT_TRUE(initial.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 1));

    V1DeviceStore fallback;
    TEST_ASSERT_TRUE(fallback.begin(&little));
    TEST_ASSERT_TRUE(fallback.setDeviceName("AA:BB:CC:DD:EE:FF", "Offline edit"));
    TEST_ASSERT_TRUE(fallback.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 3));

    V1DeviceStore reconciled;
    TEST_ASSERT_TRUE(reconciled.begin(&sd, &little));
    const std::vector<V1DeviceRecord> records = reconciled.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Offline edit", records[0].name.c_str());
    TEST_ASSERT_EQUAL_UINT8(3u, records[0].defaultProfile);
    TEST_ASSERT_EQUAL_STRING(readFileToString(sd, "/v1devices.json").c_str(),
                             readFileToString(little, "/v1devices.json").c_str());
}

void test_valid_secondary_repairs_corrupt_primary_device_store() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1DeviceStore fallback;
    TEST_ASSERT_TRUE(fallback.begin(&little));
    TEST_ASSERT_TRUE(fallback.setDeviceName("11:22:33:44:55:66", "Recovered"));
    writeFileFromString(sd, "/v1devices.json", "{not-json");

    V1DeviceStore repaired;
    TEST_ASSERT_TRUE(repaired.begin(&sd, &little));
    const std::vector<V1DeviceRecord> records = repaired.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Recovered", records[0].name.c_str());

    V1DeviceStore primaryOnlyAfterReboot;
    TEST_ASSERT_TRUE(primaryOnlyAfterReboot.begin(&sd));
    const std::vector<V1DeviceRecord> primaryRecords = primaryOnlyAfterReboot.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(primaryRecords.size()));
    TEST_ASSERT_EQUAL_STRING("Recovered", primaryRecords[0].name.c_str());
}

void test_equal_generation_device_conflict_converges_to_fallback_copy() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1DeviceStore sdOnly;
    TEST_ASSERT_TRUE(sdOnly.begin(&sd));
    TEST_ASSERT_TRUE(sdOnly.setDeviceName("AA:BB:CC:DD:EE:FF", "SD copy"));

    V1DeviceStore fallbackOnly;
    TEST_ASSERT_TRUE(fallbackOnly.begin(&little));
    TEST_ASSERT_TRUE(fallbackOnly.setDeviceName("AA:BB:CC:DD:EE:FF", "Fallback copy"));

    V1DeviceStore reconciled;
    TEST_ASSERT_TRUE(reconciled.begin(&sd, &little));
    const std::vector<V1DeviceRecord> records = reconciled.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Fallback copy", records[0].name.c_str());
    TEST_ASSERT_EQUAL_STRING(readFileToString(sd, "/v1devices.json").c_str(),
                             readFileToString(little, "/v1devices.json").c_str());
}

void test_legacy_v1_device_store_is_loaded_and_upgraded_with_integrity_metadata() {
    fs::FS fs(g_tempRoot);
    writeFileFromString(
        fs, "/v1devices.json",
        "{\"version\":1,\"devices\":[{\"address\":\"AA:BB:CC:DD:EE:FF\",\"name\":\"Legacy\","
        "\"defaultProfile\":2,\"lastSeenMs\":1234}]}");

    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    const std::vector<V1DeviceRecord> records = devices.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Legacy", records[0].name.c_str());
    TEST_ASSERT_EQUAL_UINT8(2u, records[0].defaultProfile);

    JsonDocument upgraded;
    File file = fs.open("/v1devices.json", FILE_READ);
    TEST_ASSERT_TRUE(file);
    TEST_ASSERT_FALSE(deserializeJson(upgraded, file));
    file.close();
    TEST_ASSERT_EQUAL_UINT8(5u, upgraded["version"].as<uint8_t>());
    TEST_ASSERT_EQUAL_UINT32(1u, upgraded["generation"].as<uint32_t>());
    TEST_ASSERT_TRUE(upgraded["crc32"].is<uint32_t>());
}

void test_detector_snapshot_round_trips_with_partial_field_validity() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));

    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.capturedBootId = 12;
    snapshot.capturedUptimeMs = 3456;
    snapshot.sessionGeneration = 9;
    snapshot.captureTimedOut = true;
    snapshot.hasFirmwareVersion = true;
    snapshot.firmwareVersion = 41039;
    snapshot.hasUserBytes = true;
    snapshot.userBytes = {{0xFF, 0xFE, 0xFD, 0xFC, 0xFB, 0xA5}};
    snapshot.hasMode = true;
    snapshot.mode = 'L';
    snapshot.hasDisplayOn = true;
    snapshot.displayOn = false;
    snapshot.hasCurrentVolume = true;
    snapshot.currentMainVolume = 8;
    snapshot.currentMutedVolume = 3;
    // Saved volume deliberately unavailable.

    TEST_ASSERT_TRUE(devices.recordSnapshotInMemory("aa-bb-cc-dd-ee-ff", snapshot));
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_TRUE(devices.flushPendingSave());

    V1DeviceStore reloaded;
    TEST_ASSERT_TRUE(reloaded.begin(&fs));
    V1DeviceRecord record;
    TEST_ASSERT_TRUE(reloaded.getLatestSnapshot(record));
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", record.address.c_str());
    TEST_ASSERT_TRUE(record.snapshot.available);
    TEST_ASSERT_EQUAL_UINT32(12, record.snapshot.capturedBootId);
    TEST_ASSERT_EQUAL_UINT32(3456, record.snapshot.capturedUptimeMs);
    TEST_ASSERT_EQUAL_UINT32(9, record.snapshot.sessionGeneration);
    TEST_ASSERT_TRUE(record.snapshot.captureTimedOut);
    TEST_ASSERT_EQUAL_UINT32(41039, record.snapshot.firmwareVersion);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(snapshot.userBytes.data(), record.snapshot.userBytes.data(), 6);
    TEST_ASSERT_EQUAL_CHAR('L', record.snapshot.mode);
    TEST_ASSERT_FALSE(record.snapshot.displayOn);
    TEST_ASSERT_EQUAL_UINT8(8, record.snapshot.currentMainVolume);
    TEST_ASSERT_FALSE(record.snapshot.hasSavedVolume);
}

void test_worst_case_complete_sweep_catalog_round_trips_within_bounded_store() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    mockMillis = UINT32_MAX;
    const String escapedName(std::string(32, '\"').c_str());
    for (unsigned index = 0; index < 16; ++index) {
        const String address = catalogAddress(index);
        TEST_ASSERT_TRUE(devices.setDeviceName(address, escapedName));
    }

    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.capturedBootId = UINT32_MAX;
    snapshot.capturedUptimeMs = UINT32_MAX;
    snapshot.sessionGeneration = UINT32_MAX;
    snapshot.captureTimedOut = false;
    snapshot.hasFirmwareVersion = true;
    snapshot.firmwareVersion = UINT32_MAX;
    snapshot.hasUserBytes = true;
    snapshot.userBytes.fill(255);
    snapshot.hasMode = true;
    snapshot.mode = 'u';
    snapshot.hasDisplayOn = true;
    snapshot.displayOn = false;
    snapshot.hasBluetoothIndicator = true;
    snapshot.bluetoothIndicator = V1BluetoothIndicatorState::On;
    snapshot.hasCurrentVolume = true;
    snapshot.currentMainVolume = 9;
    snapshot.currentMutedVolume = 9;
    snapshot.hasSavedVolume = true;
    snapshot.savedMainVolume = 9;
    snapshot.savedMutedVolume = 9;
    snapshot.hasSweepSections = true;
    snapshot.sweepSectionCount = 15;
    for (uint8_t index = 0; index < snapshot.sweepSectionCount; ++index) {
        snapshot.sweepSections[index] = {index, snapshot.sweepSectionCount, 65534, 65535};
    }
    snapshot.hasMaxSweepIndex = true;
    snapshot.maxSweepIndex = 63;
    snapshot.hasSweepDefinitions = true;
    for (uint8_t index = 0; index <= snapshot.maxSweepIndex; ++index) {
        snapshot.sweepDefinitions[index] = {index, 65534, 65535};
    }
    for (unsigned index = 0; index < 16; ++index) {
        TEST_ASSERT_TRUE(devices.recordSnapshotInMemory(catalogAddress(index), snapshot));
    }
    for (const auto& record : devices.listDevices()) {
        TEST_ASSERT_EQUAL_UINT32(32, static_cast<uint32_t>(record.name.length()));
    }
    TEST_ASSERT_TRUE(devices.flushPendingSave());
    JsonDocument maximumStore;
    TEST_ASSERT_FALSE(deserializeJson(maximumStore, readFileToString(fs, "/v1devices.json")));
    maximumStore["generation"] = UINT32_MAX;
    // false is one byte longer than true; all legal range edges use five digits.
    for (JsonObject record : maximumStore["devices"].as<JsonArray>()) {
        for (JsonPair box : record["inTheBox"]["boxes"].as<JsonObject>()) box.value()["enabled"] = false;
    }
    maximumStore["crc32"] = deviceStoreContentCrc(maximumStore);
    String maximumStoreText;
    TEST_ASSERT_EQUAL_UINT(measureJson(maximumStore), serializeJson(maximumStore, maximumStoreText));
    writeFileFromString(fs, "/v1devices.json", maximumStoreText.c_str());
    const size_t storeSize = maximumStoreText.length();
    TEST_ASSERT_EQUAL_UINT32(79348, static_cast<uint32_t>(storeSize));
    TEST_ASSERT_LESS_THAN(80u * 1024u, storeSize);
    TEST_ASSERT_EQUAL_UINT32(2572, static_cast<uint32_t>(80u * 1024u - storeSize));

    V1DeviceStore reloaded;
    TEST_ASSERT_TRUE(reloaded.begin(&fs));
    const auto records = reloaded.listDevices();
    TEST_ASSERT_EQUAL_UINT32(16, static_cast<uint32_t>(records.size()));
    for (const auto& record : records) {
        TEST_ASSERT_TRUE(record.snapshot.hasSweepSections);
        TEST_ASSERT_EQUAL_UINT8(15, record.snapshot.sweepSectionCount);
        TEST_ASSERT_TRUE(record.snapshot.hasMaxSweepIndex);
        TEST_ASSERT_EQUAL_UINT8(63, record.snapshot.maxSweepIndex);
        TEST_ASSERT_TRUE(record.snapshot.hasSweepDefinitions);
        TEST_ASSERT_EQUAL_UINT16(65534, record.snapshot.sweepDefinitions[63].lowerMHz);
        TEST_ASSERT_EQUAL_UINT16(65535, record.snapshot.sweepDefinitions[63].upperMHz);
    }

    // Seed a genuine previously committed document. The production promote
    // helper removes .prev after a successful rename, so the fallback fixture
    // must model an interrupted/invalid live write explicitly.
    const std::string validStore = readFileToString(fs, "/v1devices.json");
    writeFileFromString(fs, "/v1devices.json.prev", validStore.c_str());
    const std::string oversized(80u * 1024u + 1u, ' ');
    writeFileFromString(fs, "/v1devices.json", oversized.c_str());
    V1DeviceStore recovered;
    TEST_ASSERT_TRUE(recovered.begin(&fs));
    TEST_ASSERT_EQUAL_UINT32(16, static_cast<uint32_t>(recovered.listDevices().size()));
    TEST_ASSERT_TRUE(recovered.listDevices()[0].snapshot.hasSweepDefinitions);
}

void test_null_sweep_section_slots_persist_without_losing_declared_selector_topology() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.upsertDevice("AA:BB:CC:DD:EE:FF"));

    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.capturedBootId = 7;
    snapshot.capturedUptimeMs = 100;
    snapshot.sessionGeneration = 2;
    snapshot.hasSweepSections = true;
    snapshot.sweepSectionCount = 3;
    snapshot.sweepSections = {{{0, 3, 23900, 25000}, {1, 3, 0, 0}, {2, 3, 33000, 37000}}};
    TEST_ASSERT_TRUE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", snapshot));
    TEST_ASSERT_TRUE(devices.flushPendingSave());

    V1DeviceStore reloaded;
    TEST_ASSERT_TRUE(reloaded.begin(&fs));
    const auto records = reloaded.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_TRUE(records[0].snapshot.hasSweepSections);
    TEST_ASSERT_EQUAL_UINT8(3, records[0].snapshot.sweepSectionCount);
    TEST_ASSERT_EQUAL_UINT8(1, records[0].snapshot.sweepSections[1].index);
    TEST_ASSERT_EQUAL_UINT8(3, records[0].snapshot.sweepSections[1].count);
    TEST_ASSERT_EQUAL_UINT16(0, records[0].snapshot.sweepSections[1].lowerMHz);
    TEST_ASSERT_EQUAL_UINT16(0, records[0].snapshot.sweepSections[1].upperMHz);
}

void test_malformed_claimed_complete_sweep_snapshot_is_not_serialized() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.upsertDevice("AA:BB:CC:DD:EE:FF"));
    const std::string before = readFileToString(fs, "/v1devices.json");
    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.hasSweepDefinitions = true;
    snapshot.hasMaxSweepIndex = false;
    TEST_ASSERT_FALSE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", snapshot));
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(fs, "/v1devices.json").c_str());
}

void test_invalid_claimed_scalar_snapshot_fields_are_rejected_before_staging() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.upsertDevice("AA:BB:CC:DD:EE:FF"));
    const std::string before = readFileToString(fs, "/v1devices.json");

    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.hasFirmwareVersion = true;
    snapshot.firmwareVersion = 0;
    TEST_ASSERT_FALSE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", snapshot));
    TEST_ASSERT_FALSE(devices.hasPendingSave());

    snapshot.hasFirmwareVersion = false;
    snapshot.hasMode = true;
    snapshot.mode = 'X';
    TEST_ASSERT_FALSE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", snapshot));
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(fs, "/v1devices.json").c_str());
}

void test_checksum_valid_semantic_snapshot_corruption_is_not_downgraded_to_absent() {
    for (int variant = 0; variant < 7; ++variant) {
        const std::filesystem::path root = g_tempRoot / ("semantic_" + std::to_string(variant));
        std::filesystem::create_directories(root);
        fs::FS fs(root);
        JsonDocument doc;
        JsonObject device = addValidV4Device(doc);
        JsonObject snapshot = device["snapshot"].as<JsonObject>();
        switch (variant) {
        case 0:
            device["snapshot"] = "not-an-object";
            break;
        case 1:
            snapshot["firmwareVersion"] = "41039";
            break;
        case 2:
            snapshot["currentVolume"]["main"] = 10;
            snapshot["currentVolume"]["muted"] = 1;
            break;
        case 3:
            snapshot["maxSweepIndex"] = 0;
            snapshot["sweepDefinitions"][0]["index"] = 0;
            snapshot["sweepDefinitions"][0]["lowerMHz"] = 0;
            snapshot["sweepDefinitions"][0]["upperMHz"] = 24000;
            break;
        case 4:
            device["defaultProfile"] = 4;
            break;
        case 5:
            device["lastSeenMs"] = "7000";
            break;
        case 6:
            snapshot["unexpectedClaim"] = true;
            break;
        }
        writeDeviceStoreDocument(fs, "/v1devices.json", doc);

        V1DeviceStore devices;
        TEST_ASSERT_TRUE(devices.begin(&fs));
        TEST_ASSERT_FALSE(devices.catalogReadable());
        std::vector<V1DeviceRecord> records;
        TEST_ASSERT_FALSE(devices.listDevicesChecked(records));
        TEST_ASSERT_TRUE(records.empty());
        V1DeviceRecord captured;
        TEST_ASSERT_FALSE(devices.getLatestSnapshot(captured));
    }
}

void test_semantically_invalid_primary_snapshot_recovers_from_valid_mirror() {
    const std::filesystem::path primaryRoot = g_tempRoot / "semantic_primary";
    const std::filesystem::path secondaryRoot = g_tempRoot / "semantic_secondary";
    std::filesystem::create_directories(primaryRoot);
    std::filesystem::create_directories(secondaryRoot);
    fs::FS primary(primaryRoot);
    fs::FS secondary(secondaryRoot);

    JsonDocument invalid;
    JsonObject invalidDevice = addValidV4Device(invalid, "Invalid primary");
    invalidDevice["snapshot"] = "not-an-object";
    writeDeviceStoreDocument(primary, "/v1devices.json", invalid);

    JsonDocument valid;
    addValidV4Device(valid, "Valid mirror");
    writeDeviceStoreDocument(secondary, "/v1devices.json", valid);

    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&primary, &secondary));
    TEST_ASSERT_TRUE(devices.catalogReadable());
    const auto records = devices.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Valid mirror", records[0].name.c_str());
    TEST_ASSERT_TRUE(records[0].snapshot.available);
    TEST_ASSERT_TRUE(records[0].snapshot.hasFirmwareVersion);
    TEST_ASSERT_EQUAL_STRING(readFileToString(primary, "/v1devices.json").c_str(),
                             readFileToString(secondary, "/v1devices.json").c_str());
}

void test_unreadable_catalog_blocks_every_read_derived_mutation_and_preserves_bytes() {
    fs::FS fs(g_tempRoot);
    JsonDocument invalid;
    JsonObject item = addValidV4Device(invalid, "Unreadable authority");
    item["snapshot"] = "not-an-object";
    writeDeviceStoreDocument(fs, "/v1devices.json", invalid);
    const std::string before = readFileToString(fs, "/v1devices.json");

    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_FALSE(devices.catalogReadable());
    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.hasFirmwareVersion = true;
    snapshot.firmwareVersion = 41039;
    TEST_ASSERT_FALSE(devices.bootstrapDevice("11:22:33:44:55:66", false));
    TEST_ASSERT_FALSE(devices.upsertDevice("11:22:33:44:55:66"));
    TEST_ASSERT_FALSE(devices.touchDeviceInMemory("11:22:33:44:55:66"));
    TEST_ASSERT_FALSE(devices.recordSnapshotInMemory("11:22:33:44:55:66", snapshot));
    TEST_ASSERT_FALSE(devices.setDeviceName("11:22:33:44:55:66", "New name"));
    TEST_ASSERT_FALSE(devices.setDeviceDefaultProfile("11:22:33:44:55:66", 2));
    TEST_ASSERT_FALSE(devices.removeDevice("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_FALSE(devices.flushPendingSave());
    TEST_ASSERT_EQUAL_UINT8(0u, devices.getDeviceDefaultProfile("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_FALSE(devices.catalogReadable());
    TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(fs, "/v1devices.json").c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.json.prev"));
}

void test_present_store_markers_are_exact_and_semantic_rollback_preserves_capture() {
    enum class Mutation { QuotedVersion, NullGeneration, FractionGeneration, NegativeGeneration, LegacyCrc };
    const Mutation mutations[] = {Mutation::QuotedVersion, Mutation::NullGeneration,
                                  Mutation::FractionGeneration, Mutation::NegativeGeneration,
                                  Mutation::LegacyCrc};
    for (size_t index = 0; index < sizeof(mutations) / sizeof(mutations[0]); ++index) {
        const std::filesystem::path caseRoot = g_tempRoot / ("marker_" + std::to_string(index));
        std::filesystem::create_directories(caseRoot);
        fs::FS fs(caseRoot);
        JsonDocument rollback;
        addValidV4Device(rollback, "Rollback capture");
        rollback["generation"] = 6;
        writeDeviceStoreDocument(fs, "/v1devices.json.prev", rollback);

        JsonDocument invalid;
        addValidV4Device(invalid, "Invalid live");
        invalid["crc32"] = deviceStoreContentCrc(invalid);
        switch (mutations[index]) {
        case Mutation::QuotedVersion: invalid["version"] = "4"; break;
        case Mutation::NullGeneration: invalid["generation"] = nullptr; break;
        case Mutation::FractionGeneration: invalid["generation"] = 1.5; break;
        case Mutation::NegativeGeneration: invalid["generation"] = -1; break;
        case Mutation::LegacyCrc:
            invalid["version"] = 1;
            invalid.remove("generation");
            break;
        }
        String invalidBytes;
        serializeJson(invalid, invalidBytes);
        writeFileFromString(fs, "/v1devices.json", invalidBytes.c_str());

        V1DeviceStore devices;
        TEST_ASSERT_TRUE(devices.begin(&fs));
        std::vector<V1DeviceRecord> records;
        TEST_ASSERT_TRUE(devices.listDevicesChecked(records));
        TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
        TEST_ASSERT_EQUAL_STRING("Rollback capture", records[0].name.c_str());
        TEST_ASSERT_TRUE(records[0].snapshot.available);
    }
}

void test_current_store_rejects_duplicate_addresses_and_uses_valid_mirror() {
    const std::filesystem::path primaryRoot = g_tempRoot / "duplicate_primary";
    const std::filesystem::path secondaryRoot = g_tempRoot / "duplicate_secondary";
    std::filesystem::create_directories(primaryRoot);
    std::filesystem::create_directories(secondaryRoot);
    fs::FS primary(primaryRoot);
    fs::FS secondary(secondaryRoot);

    JsonDocument duplicate;
    JsonObject first = addValidV4Device(duplicate, "First");
    JsonObject second = duplicate["devices"].as<JsonArray>().add<JsonObject>();
    second.set(first);
    second["name"] = "Composite must not be invented";
    writeDeviceStoreDocument(primary, "/v1devices.json", duplicate);

    JsonDocument valid;
    addValidV4Device(valid, "Valid mirror");
    valid["generation"] = 6;
    writeDeviceStoreDocument(secondary, "/v1devices.json", valid);

    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&primary, &secondary));
    const auto records = devices.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Valid mirror", records[0].name.c_str());
}

void test_current_store_rejects_unknown_root_or_device_keys_and_uses_valid_mirror() {
    for (bool unknownRoot : {true, false}) {
        const std::filesystem::path caseRoot = g_tempRoot / (unknownRoot ? "root" : "item");
        const std::filesystem::path sdRoot = caseRoot / "sd";
        const std::filesystem::path littleRoot = caseRoot / "little";
        std::filesystem::create_directories(sdRoot);
        std::filesystem::create_directories(littleRoot);
        fs::FS sd(sdRoot);
        fs::FS little(littleRoot);

        JsonDocument invalid;
        JsonObject invalidDevice = addValidV4Device(invalid, "Typo copy");
        invalid["generation"] = 9;
        if (unknownRoot) invalid["generatoin"] = 9;
        else invalidDevice["snapshpt"] = true;
        writeDeviceStoreDocument(sd, "/v1devices.json", invalid);

        JsonDocument valid;
        addValidV4Device(valid, "Preserved capture");
        valid["generation"] = 4;
        writeDeviceStoreDocument(little, "/v1devices.json", valid);

        V1DeviceStore recovered;
        TEST_ASSERT_TRUE(recovered.begin(&sd, &little));
        TEST_ASSERT_TRUE(recovered.catalogReadable());
        V1DeviceRecord latest;
        TEST_ASSERT_TRUE(recovered.getLatestSnapshot(latest));
        TEST_ASSERT_EQUAL_STRING("Preserved capture", latest.name.c_str());
        TEST_ASSERT_TRUE(latest.snapshot.available);
        TEST_ASSERT_EQUAL_UINT32(10u, latest.snapshot.capturedBootId);
    }
}

void test_current_store_rejects_more_than_supported_device_count_before_copying() {
    fs::FS fs(g_tempRoot);
    JsonDocument overCap;
    overCap["version"] = 4;
    overCap["generation"] = 7;
    JsonArray devices = overCap["devices"].to<JsonArray>();
    for (unsigned index = 0; index < 17; ++index) {
        JsonObject device = devices.add<JsonObject>();
        device["address"] = catalogAddress(index);
        device["name"] = "Over-cap";
        device["defaultProfile"] = 0;
        device["lastSeenMs"] = index;
    }
    writeDeviceStoreDocument(fs, "/v1devices.json", overCap);
    V1DeviceStore loaded;
    TEST_ASSERT_TRUE(loaded.begin(&fs));
    TEST_ASSERT_FALSE(loaded.catalogReadable());
    std::vector<V1DeviceRecord> records;
    TEST_ASSERT_FALSE(loaded.listDevicesChecked(records));
    TEST_ASSERT_TRUE(records.empty());
}

void test_stale_valid_stage_cannot_acknowledge_a_different_catalog() {
    fs::FS filesystem(g_tempRoot);
    V1DeviceStore devices;
    const char* address = "AA:BB:CC:DD:EE:FF";
    TEST_ASSERT_TRUE(devices.begin(&filesystem));
    TEST_ASSERT_TRUE(devices.setDeviceName(address, "Original"));
    const auto original = readFileToString(filesystem, "/v1devices.json");

    // A retry can stage different bytes with the same generation after a failed rename.
    fs::mock_fail_next_rename();
    std::string stale;
    bool replaced = false;
    mock_fs_detail::g_after_file_operation = [&](const char* op, const std::string& path) {
        if (std::strcmp(op, "close") || std::filesystem::path(path).filename() != "v1devices.tmp") return;
        if (stale.empty()) {
            stale = readFileToString(filesystem, "/v1devices.tmp");
        } else {
            // Model a device returning the previous, internally consistent write.
            TEST_ASSERT_EQUAL_UINT(stale.size(), std::filesystem::file_size(path));
            std::ofstream(path, std::ios::binary) << stale;
            replaced = true;
        }
    };
    TEST_ASSERT_FALSE(devices.setDeviceName(address, "StaleOne").committed());
    const auto result = devices.setDeviceName(address, "Expected");
    mock_fs_detail::g_after_file_operation = {};
    TEST_ASSERT_TRUE(replaced);
    TEST_ASSERT_FALSE(result.committed());
    TEST_ASSERT_TRUE(original == readFileToString(filesystem, "/v1devices.json"));
    TEST_ASSERT_EQUAL_STRING("Original", devices.listDevices()[0].name.c_str());
    TEST_ASSERT_TRUE(devices.setDeviceName(address, "Expected"));
    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&filesystem));
    TEST_ASSERT_EQUAL_STRING("Expected", rebooted.listDevices()[0].name.c_str());
}

void test_corrupt_generation_cannot_exhaust_a_valid_mirror() {
    for (uint32_t damaged : {UINT32_MAX - 2u, UINT32_MAX - 1u, UINT32_MAX}) {
        fs::FS primary(g_tempRoot / std::to_string(damaged) / "primary");
        fs::FS mirror(g_tempRoot / std::to_string(damaged) / "mirror");
        V1DeviceStore initial;
        TEST_ASSERT_TRUE(initial.begin(&primary, &mirror));
        TEST_ASSERT_TRUE(initial.setDeviceName("AA:BB:CC:DD:EE:FF", "Intact"));
        JsonDocument corrupt;
        TEST_ASSERT_FALSE(deserializeJson(corrupt, readFileToString(primary, "/v1devices.json")));
        corrupt["generation"] = damaged; // Checksum no longer matches the generation.
        String serialized;
        serializeJson(corrupt, serialized);
        writeFileFromString(primary, "/v1devices.json", serialized.c_str());

        // Also exercise the later retry when a failed repair leaves the bad header in place.
        if (damaged == UINT32_MAX) fs::mock_set_fs_write_budget(0);
        V1DeviceStore recovered;
        TEST_ASSERT_TRUE(recovered.begin(&primary, &mirror));
        fs::mock_reset_fs_write_budget();
        TEST_ASSERT_TRUE(recovered.catalogReadable());
        TEST_ASSERT_EQUAL_STRING("Intact", recovered.listDevices()[0].name.c_str());
        TEST_ASSERT_TRUE(recovered.setDeviceName("AA:BB:CC:DD:EE:FF", "Repaired").fullyMirrored());
        V1DeviceStore rebooted;
        TEST_ASSERT_TRUE(rebooted.begin(&primary, &mirror));
        TEST_ASSERT_EQUAL_STRING("Repaired", rebooted.listDevices()[0].name.c_str());
        TEST_ASSERT_TRUE(rebooted.setDeviceName("AA:BB:CC:DD:EE:FF", "Second edit").fullyMirrored());
    }
}

void test_generation_exhaustion_never_promotes_zero_or_overwrites_valid_copies() {
    fs::FS fs(g_tempRoot);
    JsonDocument maximum;
    JsonObject maximumDevice = addValidV4Device(maximum, "Maximum generation");
    maximum["version"] = 5;
    appendV1InTheBoxSettings(maximumDevice["inTheBox"].to<JsonObject>(), V1InTheBoxSettings{});
    maximum["generation"] = 0xFFFFFFFFu;
    writeDeviceStoreDocument(fs, "/v1devices.json", maximum);
    const std::string before = readFileToString(fs, "/v1devices.json");

    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    V1DetectorSnapshot changed;
    changed.available = true;
    changed.capturedBootId = 2;
    changed.capturedUptimeMs = 3;
    changed.sessionGeneration = 4;
    changed.captureTimedOut = false;
    changed.hasMode = true;
    changed.mode = 'C';
    TEST_ASSERT_TRUE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", changed));
    TEST_ASSERT_FALSE(devices.flushPendingSave());
    TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(fs, "/v1devices.json").c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.tmp"));

    const std::filesystem::path secondaryRoot = g_tempRoot / "max_secondary";
    std::filesystem::create_directories(secondaryRoot);
    fs::FS secondary(secondaryRoot);
    JsonDocument divergent;
    JsonObject divergentDevice = addValidV4Device(divergent, "Divergent maximum");
    divergent["version"] = 5;
    appendV1InTheBoxSettings(divergentDevice["inTheBox"].to<JsonObject>(), V1InTheBoxSettings{});
    divergent["generation"] = 0xFFFFFFFFu;
    writeDeviceStoreDocument(secondary, "/v1devices.json", divergent);
    const std::string primaryBefore = readFileToString(fs, "/v1devices.json");
    const std::string secondaryBefore = readFileToString(secondary, "/v1devices.json");
    V1DeviceStore conflicted;
    TEST_ASSERT_TRUE(conflicted.begin(&fs, &secondary));
    TEST_ASSERT_FALSE(conflicted.catalogReadable());
    TEST_ASSERT_EQUAL_STRING(primaryBefore.c_str(), readFileToString(fs, "/v1devices.json").c_str());
    TEST_ASSERT_EQUAL_STRING(secondaryBefore.c_str(), readFileToString(secondary, "/v1devices.json").c_str());
}

void test_all_canonical_mode_glyphs_round_trip_in_persisted_snapshot() {
    const char modes[] = {'A', 'C', 'U', 'l', 'c', 'u', 'L'};
    for (char mode : modes) {
        const std::filesystem::path caseRoot = g_tempRoot / ("mode_" + std::to_string(static_cast<int>(mode)));
        std::filesystem::create_directories(caseRoot);
        fs::FS fs(caseRoot);
        V1DeviceStore devices;
        TEST_ASSERT_TRUE(devices.begin(&fs));
        V1DetectorSnapshot captured;
        captured.available = true;
        captured.capturedBootId = 10;
        captured.capturedUptimeMs = 20;
        captured.sessionGeneration = 3;
        captured.captureTimedOut = false;
        captured.hasMode = true;
        captured.mode = mode;
        TEST_ASSERT_TRUE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", captured));
        TEST_ASSERT_TRUE(devices.flushPendingSave());
        V1DeviceStore rebooted;
        TEST_ASSERT_TRUE(rebooted.begin(&fs));
        V1DeviceRecord restored;
        TEST_ASSERT_TRUE(rebooted.getLatestSnapshot(restored));
        TEST_ASSERT_EQUAL_CHAR(mode, restored.snapshot.mode);
    }
}

void test_device_store_crc_streams_without_bulk_allocations() {
    JsonDocument doc;
    doc["version"] = 4;
    doc["generation"] = 19;
    JsonObject device = doc["devices"].to<JsonArray>().add<JsonObject>();
    device["address"] = "AA:BB:CC:DD:EE:FF";
    device["name"] = "Road";

    mock_reset_heap_caps_tracking();
    g_mock_heap_caps_fail_all_allocations = true;
    uint32_t crc = 0;
    TEST_ASSERT_TRUE(deviceStoreContentCrc(doc, crc));
    g_mock_heap_caps_fail_all_allocations = false;
    TEST_ASSERT_NOT_EQUAL(0u, crc);
    TEST_ASSERT_EQUAL_UINT32(0u, g_mock_heap_caps_malloc_calls);
    TEST_ASSERT_EQUAL_UINT32(0u, g_mock_heap_caps_realloc_calls);
}

void test_device_store_psram_exhaustion_preserves_live_catalog_and_retries() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.setDeviceName("AA:BB:CC:DD:EE:FF", "Preserved"));
    const std::string committed = readFileToString(fs, "/v1devices.json");

    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.hasMode = true;
    snapshot.mode = 'A';
    TEST_ASSERT_TRUE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", snapshot));

    mock_reset_heap_caps_tracking();
    g_mock_heap_caps_fail_all_allocations = true;
    TEST_ASSERT_FALSE(devices.flushPendingSave());
    g_mock_heap_caps_fail_all_allocations = false;
    TEST_ASSERT_GREATER_THAN(0u, g_mock_heap_caps_realloc_calls + g_mock_heap_caps_malloc_calls);
    TEST_ASSERT_EQUAL_STRING(committed.c_str(), readFileToString(fs, "/v1devices.json").c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.tmp"));

    TEST_ASSERT_TRUE(devices.flushPendingSave());
    TEST_ASSERT_NOT_EQUAL(0, committed.compare(readFileToString(fs, "/v1devices.json")));
}

void test_device_store_boot_oom_does_not_import_legacy_or_clobber_catalog() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore source;
    TEST_ASSERT_TRUE(source.begin(&fs));
    TEST_ASSERT_TRUE(source.setDeviceName("AA:BB:CC:DD:EE:FF", "PSRAM authority"));
    const std::string committed = readFileToString(fs, "/v1devices.json");
    writeFileFromString(fs, "/known_v1.txt", "11:22:33:44:55:66\n");

    mock_reset_heap_caps_tracking();
    g_mock_heap_caps_fail_all_allocations = true;
    V1DeviceStore starved;
    TEST_ASSERT_TRUE(starved.begin(&fs));
    g_mock_heap_caps_fail_all_allocations = false;
    TEST_ASSERT_TRUE(starved.listDevices().empty());
    TEST_ASSERT_FALSE(starved.catalogReadable());
    std::vector<V1DeviceRecord> checked;
    TEST_ASSERT_FALSE(starved.listDevicesChecked(checked));
    V1DeviceRecord unavailableSnapshot;
    TEST_ASSERT_FALSE(starved.getLatestSnapshot(unavailableSnapshot));
    TEST_ASSERT_EQUAL_STRING(committed.c_str(), readFileToString(fs, "/v1devices.json").c_str());

    V1DeviceStore recovered;
    TEST_ASSERT_TRUE(recovered.begin(&fs));
    TEST_ASSERT_TRUE(recovered.catalogReadable());
    TEST_ASSERT_EQUAL_UINT(1, recovered.listDevices().size());
    TEST_ASSERT_EQUAL_STRING("PSRAM authority", recovered.listDevices()[0].name.c_str());
}

void test_unavailable_live_address_cannot_overwrite_prior_detector_snapshot() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));

    V1DetectorSnapshot prior;
    prior.available = true;
    prior.capturedBootId = 10;
    TEST_ASSERT_TRUE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", prior));
    TEST_ASSERT_TRUE(devices.flushPendingSave());

    V1DetectorSnapshot unrelatedSession;
    unrelatedSession.available = true;
    unrelatedSession.capturedBootId = 11;
    TEST_ASSERT_FALSE(devices.recordSnapshotInMemory("", unrelatedSession));

    V1DeviceRecord latest;
    TEST_ASSERT_TRUE(devices.getLatestSnapshot(latest));
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", latest.address.c_str());
    TEST_ASSERT_EQUAL_UINT32(10u, latest.snapshot.capturedBootId);

    // A non-null live identity must fail before the stale fallback branch if
    // either std::string or Arduino String materialization is unavailable.
    std::ifstream driveSource(std::string(PROJECT_DIR) + "/src/drive_runtime.cpp");
    const std::string source((std::istreambuf_iterator<char>(driveSource)), std::istreambuf_iterator<char>());
    const size_t owner = source.find("void DriveRuntime::processStableDetector(");
    const size_t nextOwner = source.find("void DriveRuntime::observeAlertTable(", owner);
    TEST_ASSERT_NOT_EQUAL(std::string::npos, owner);
    TEST_ASSERT_NOT_EQUAL(std::string::npos, nextOwner);
    const std::string stableDetector = source.substr(owner, nextOwner - owner);
    const size_t connectedBranch = stableDetector.find("if (!connected.isNull())");
    const size_t exactFailure = stableDetector.find("reason=device_identity_unavailable", connectedBranch);
    const size_t fallbackBranch = stableDetector.find("if (connected.isNull())", connectedBranch);
    TEST_ASSERT_NOT_EQUAL(std::string::npos, connectedBranch);
    TEST_ASSERT_NOT_EQUAL(std::string::npos, exactFailure);
    TEST_ASSERT_NOT_EQUAL(std::string::npos, fallbackBranch);
    TEST_ASSERT_LESS_THAN(fallbackBranch, exactFailure);
    TEST_ASSERT_NOT_EQUAL(std::string::npos, stableDetector.find("catch (const std::bad_alloc&)", connectedBranch));
    const size_t snapshotBlock = stableDetector.find("if (linkAddress.length() > 0 && devices_.isReady())");
    TEST_ASSERT_NOT_EQUAL(std::string::npos, snapshotBlock);
    TEST_ASSERT_NOT_EQUAL(std::string::npos,
                          stableDetector.find("recordSnapshotInMemory(linkAddress, snapshot)", snapshotBlock));
    TEST_ASSERT_NOT_EQUAL(std::string::npos,
                          stableDetector.find("reason=device_snapshot_unavailable", snapshotBlock));
}

void test_default_profile_lookup_distinguishes_no_override_from_unavailable() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));

    V1DeviceDefaultProfileResult lookup =
        devices.getDeviceDefaultProfileChecked("AA:BB:CC:DD:EE:FF");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(V1DeviceDefaultProfileStatus::NoOverride),
                          static_cast<int>(lookup.status));
    TEST_ASSERT_EQUAL_UINT8(0u, lookup.profile);
    TEST_ASSERT_TRUE(devices.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 0));
    lookup = devices.getDeviceDefaultProfileChecked("AA:BB:CC:DD:EE:FF");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(V1DeviceDefaultProfileStatus::NoOverride),
                          static_cast<int>(lookup.status));

    TEST_ASSERT_TRUE(devices.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 3));
    lookup = devices.getDeviceDefaultProfileChecked("AA:BB:CC:DD:EE:FF");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(V1DeviceDefaultProfileStatus::Found),
                          static_cast<int>(lookup.status));
    TEST_ASSERT_EQUAL_UINT8(3u, lookup.profile);
    lookup = devices.getDeviceDefaultProfileChecked("not-an-address");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(V1DeviceDefaultProfileStatus::Unavailable),
                          static_cast<int>(lookup.status));

    writeFileFromString(fs, "/v1devices.json", "invalid");
    V1DeviceStore unavailable;
    TEST_ASSERT_TRUE(unavailable.begin(&fs));
    lookup = unavailable.getDeviceDefaultProfileChecked("AA:BB:CC:DD:EE:FF");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(V1DeviceDefaultProfileStatus::Unavailable),
                          static_cast<int>(lookup.status));
}

void test_v2_device_catalog_upgrades_without_inventing_a_snapshot() {
    fs::FS fs(g_tempRoot);
    JsonDocument v2;
    v2["version"] = 2;
    v2["generation"] = 4;
    JsonObject device = v2["devices"].to<JsonArray>().add<JsonObject>();
    device["address"] = "AA:BB:CC:DD:EE:FF";
    device["name"] = "Existing";
    device["defaultProfile"] = 2;
    device["lastSeenMs"] = 9000;
    v2["crc32"] = deviceStoreContentCrc(v2);
    String serialized;
    serializeJson(v2, serialized);
    writeFileFromString(fs, "/v1devices.json", serialized.c_str());

    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    V1DeviceRecord snapshot;
    TEST_ASSERT_FALSE(devices.getLatestSnapshot(snapshot));
    TEST_ASSERT_EQUAL_STRING("Existing", devices.listDevices()[0].name.c_str());

    JsonDocument upgraded;
    TEST_ASSERT_FALSE(deserializeJson(upgraded, readFileToString(fs, "/v1devices.json")));
    TEST_ASSERT_EQUAL_UINT8(5, upgraded["version"].as<uint8_t>());
    TEST_ASSERT_FALSE(upgraded["devices"][0]["snapshot"].is<JsonObject>());
}

void test_corrupt_newer_v2_catalog_is_rejected_and_recovered_from_valid_mirror() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    JsonDocument primaryV2;
    primaryV2["version"] = 2;
    primaryV2["generation"] = 9;
    JsonObject primaryDevice = primaryV2["devices"].to<JsonArray>().add<JsonObject>();
    primaryDevice["address"] = "AA:BB:CC:DD:EE:FF";
    primaryDevice["name"] = "Checksum source";
    primaryDevice["defaultProfile"] = 3;
    primaryDevice["lastSeenMs"] = 9000;
    primaryV2["crc32"] = deviceStoreContentCrc(primaryV2);
    // Corrupt checksum-covered content after computing the real v2 checksum.
    primaryDevice["name"] = "Tampered newer copy";
    String primarySerialized;
    serializeJson(primaryV2, primarySerialized);
    writeFileFromString(sd, "/v1devices.json", primarySerialized.c_str());

    JsonDocument secondaryV2;
    secondaryV2["version"] = 2;
    secondaryV2["generation"] = 4;
    JsonObject secondaryDevice = secondaryV2["devices"].to<JsonArray>().add<JsonObject>();
    secondaryDevice["address"] = "AA:BB:CC:DD:EE:FF";
    secondaryDevice["name"] = "Recovered valid copy";
    secondaryDevice["defaultProfile"] = 1;
    secondaryDevice["lastSeenMs"] = 4000;
    secondaryV2["crc32"] = deviceStoreContentCrc(secondaryV2);
    String secondarySerialized;
    serializeJson(secondaryV2, secondarySerialized);
    writeFileFromString(little, "/v1devices.json", secondarySerialized.c_str());

    V1DeviceStore recovered;
    TEST_ASSERT_TRUE(recovered.begin(&sd, &little));
    const std::vector<V1DeviceRecord> records = recovered.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Recovered valid copy", records[0].name.c_str());
    TEST_ASSERT_EQUAL_UINT8(1u, records[0].defaultProfile);
    TEST_ASSERT_EQUAL_STRING(readFileToString(sd, "/v1devices.json").c_str(),
                             readFileToString(little, "/v1devices.json").c_str());

    JsonDocument repaired;
    TEST_ASSERT_FALSE(deserializeJson(repaired, readFileToString(sd, "/v1devices.json")));
    TEST_ASSERT_EQUAL_UINT8(5u, repaired["version"].as<uint8_t>());
    TEST_ASSERT_EQUAL_UINT32(10u, repaired["generation"].as<uint32_t>());
    TEST_ASSERT_EQUAL_UINT32(deviceStoreContentCrc(repaired), repaired["crc32"].as<uint32_t>());
}

void test_semantic_crc_failure_recovers_same_filesystem_rollback() {
    fs::FS fs(g_tempRoot);

    JsonDocument committed;
    committed["version"] = 3;
    committed["generation"] = 7;
    JsonObject committedDevice = committed["devices"].to<JsonArray>().add<JsonObject>();
    committedDevice["address"] = "AA:BB:CC:DD:EE:FF";
    committedDevice["name"] = "Committed rollback";
    committedDevice["defaultProfile"] = 2;
    committedDevice["lastSeenMs"] = 7000;
    committed["crc32"] = deviceStoreContentCrc(committed);
    String committedSerialized;
    serializeJson(committed, committedSerialized);
    writeFileFromString(fs, "/v1devices.json.prev", committedSerialized.c_str());

    // Keep the live file syntactically valid while changing checksum-covered
    // content without updating its committed checksum.
    committedDevice["name"] = "Tampered live copy";
    String tamperedSerialized;
    serializeJson(committed, tamperedSerialized);
    writeFileFromString(fs, "/v1devices.json", tamperedSerialized.c_str());

    V1DeviceStore recovered;
    TEST_ASSERT_TRUE(recovered.begin(&fs));
    const std::vector<V1DeviceRecord> records = recovered.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Committed rollback", records[0].name.c_str());
    TEST_ASSERT_EQUAL_UINT8(2u, records[0].defaultProfile);

    JsonDocument repaired;
    TEST_ASSERT_FALSE(deserializeJson(repaired, readFileToString(fs, "/v1devices.json")));
    TEST_ASSERT_EQUAL_UINT8(5u, repaired["version"].as<uint8_t>());
    TEST_ASSERT_EQUAL_UINT32(7u, repaired["generation"].as<uint32_t>());
    TEST_ASSERT_EQUAL_UINT32(deviceStoreContentCrc(repaired), repaired["crc32"].as<uint32_t>());
    TEST_ASSERT_EQUAL_STRING("Committed rollback", repaired["devices"][0]["name"].as<const char*>());
}

void test_failed_recovery_promotion_preserves_only_valid_rollback() {
    fs::FS fs(g_tempRoot);

    JsonDocument committed;
    committed["version"] = 3;
    committed["generation"] = 8;
    JsonObject committedDevice = committed["devices"].to<JsonArray>().add<JsonObject>();
    committedDevice["address"] = "AA:BB:CC:DD:EE:FF";
    committedDevice["name"] = "Only valid copy";
    committedDevice["defaultProfile"] = 2;
    committedDevice["lastSeenMs"] = 8000;
    committed["crc32"] = deviceStoreContentCrc(committed);
    String committedSerialized;
    serializeJson(committed, committedSerialized);
    writeFileFromString(fs, "/v1devices.json.prev", committedSerialized.c_str());
    writeFileFromString(fs, "/v1devices.json", "{known-bad-live");

    // In the recovery path the next rename is the verified temp candidate's
    // promotion. A failed promotion must leave the proven rollback untouched.
    fs::mock_fail_next_rename();
    V1DeviceStore recovered;
    TEST_ASSERT_TRUE(recovered.begin(&fs));
    const std::vector<V1DeviceRecord> records = recovered.listDevices();
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(records.size()));
    TEST_ASSERT_EQUAL_STRING("Only valid copy", records[0].name.c_str());
    TEST_ASSERT_TRUE(recovered.hasPendingSave());
    TEST_ASSERT_TRUE(fs.exists("/v1devices.json.prev"));
    TEST_ASSERT_EQUAL_STRING(committedSerialized.c_str(),
                             readFileToString(fs, "/v1devices.json.prev").c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1devices.json"));

    fs::mock_reset_fs_rename_state();
    V1DeviceStore afterReboot;
    TEST_ASSERT_TRUE(afterReboot.begin(&fs));
    TEST_ASSERT_EQUAL_UINT32(1u, static_cast<uint32_t>(afterReboot.listDevices().size()));
    TEST_ASSERT_EQUAL_STRING("Only valid copy", afterReboot.listDevices()[0].name.c_str());
    TEST_ASSERT_TRUE(fs.exists("/v1devices.json"));
    TEST_ASSERT_FALSE(fs.exists("/v1devices.json.prev"));

    JsonDocument repaired;
    TEST_ASSERT_FALSE(deserializeJson(repaired, readFileToString(fs, "/v1devices.json")));
    TEST_ASSERT_EQUAL_UINT32(deviceStoreContentCrc(repaired), repaired["crc32"].as<uint32_t>());
}

void exercise_startup_mirror_repair(bool primaryNewer, bool equalGeneration, bool rejectWrites) {
    fs::FS primary(g_tempRoot / "primary");
    fs::FS secondary(g_tempRoot / "secondary");
    V1DeviceStore primarySource;
    V1DeviceStore secondarySource;
    TEST_ASSERT_TRUE(primarySource.begin(&primary));
    TEST_ASSERT_TRUE(secondarySource.begin(&secondary));
    TEST_ASSERT_TRUE(primarySource.setDeviceName("AA:BB:CC:DD:EE:FF", "Primary edit"));
    TEST_ASSERT_TRUE(secondarySource.setDeviceName("AA:BB:CC:DD:EE:FF", "Offline edit"));
    if (!equalGeneration) {
        V1DeviceStore& newer = primaryNewer ? primarySource : secondarySource;
        TEST_ASSERT_TRUE(newer.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 3));
    }
    const std::string primaryBefore = readFileToString(primary, "/v1devices.json");
    const std::string secondaryBefore = readFileToString(secondary, "/v1devices.json");
    const char* expectedName = primaryNewer ? "Primary edit" : "Offline edit";
    const uint8_t expectedSlot = equalGeneration ? 0 : 3;

    if (rejectWrites) fs::mock_set_fs_write_budget(0);
    V1DeviceStore boot;
    TEST_ASSERT_TRUE(boot.begin(&primary, &secondary));
    TEST_ASSERT_TRUE(boot.catalogReadable());
    TEST_ASSERT_EQUAL_UINT32(1, boot.listDevices().size());
    TEST_ASSERT_EQUAL_STRING(expectedName, boot.listDevices()[0].name.c_str());
    TEST_ASSERT_EQUAL_UINT8(expectedSlot, boot.listDevices()[0].defaultProfile);
    TEST_ASSERT_EQUAL(rejectWrites, boot.hasPendingSave());
    if (rejectWrites) {
        TEST_ASSERT_EQUAL_STRING(primaryBefore.c_str(), readFileToString(primary, "/v1devices.json").c_str());
        TEST_ASSERT_EQUAL_STRING(secondaryBefore.c_str(), readFileToString(secondary, "/v1devices.json").c_str());
    }

    fs::mock_reset_fs_write_budget();
    TEST_ASSERT_TRUE(boot.flushPendingSave());
    TEST_ASSERT_FALSE(boot.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(readFileToString(primary, "/v1devices.json").c_str(),
                             readFileToString(secondary, "/v1devices.json").c_str());
    V1DeviceStore reboot;
    TEST_ASSERT_TRUE(reboot.begin(&primary, &secondary));
    TEST_ASSERT_EQUAL_UINT32(1, reboot.listDevices().size());
    TEST_ASSERT_EQUAL_STRING(expectedName, reboot.listDevices()[0].name.c_str());
    TEST_ASSERT_EQUAL_UINT8(expectedSlot, reboot.listDevices()[0].defaultProfile);
}

void test_both_startup_repairs_unwritable_preserve_newer_secondary() {
    exercise_startup_mirror_repair(false, false, true);
}

void test_both_startup_repairs_unwritable_preserve_equal_generation_offline_edit() {
    exercise_startup_mirror_repair(false, true, true);
}

void test_both_startup_repairs_unwritable_preserve_newer_primary() {
    exercise_startup_mirror_repair(true, false, true);
}

void test_writable_startup_repairs_preserve_newer_secondary() {
    exercise_startup_mirror_repair(false, false, false);
}

void test_failed_primary_repair_remains_pending_after_secondary_succeeds() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1DeviceStore sdOnly;
    TEST_ASSERT_TRUE(sdOnly.begin(&sd));
    TEST_ASSERT_TRUE(sdOnly.setDeviceName("AA:BB:CC:DD:EE:FF", "SD copy"));

    V1DeviceStore fallbackOnly;
    TEST_ASSERT_TRUE(fallbackOnly.begin(&little));
    TEST_ASSERT_TRUE(fallbackOnly.setDeviceName("AA:BB:CC:DD:EE:FF", "Fallback copy"));

    fs::mock_reset_fs_rename_state();
    fs::mock_fail_rename_on_call(1); // fail primary repair, then allow secondary repair
    V1DeviceStore reconciled;
    TEST_ASSERT_TRUE(reconciled.begin(&sd, &little));
    TEST_ASSERT_TRUE(reconciled.hasPendingSave());

    fs::mock_reset_fs_rename_state();
    const std::string onboardBefore = readFileToString(little, "/v1devices.json");
    auto storage = configureDriveStorage(sd, little);
    const auto repair = reconciled.captureDriveSave(/*deferOnboardMirror=*/true);
    TEST_ASSERT_TRUE(repair);
    TEST_ASSERT_TRUE(repair->write(storage).committed());
    TEST_ASSERT_TRUE(repair->onboardMirrorDeferred());
    reconciled.acceptDriveSave(*repair);
    TEST_ASSERT_EQUAL_STRING(onboardBefore.c_str(), readFileToString(little, "/v1devices.json").c_str());
    TEST_ASSERT_FALSE(reconciled.captureDriveSave(/*deferOnboardMirror=*/true));

    V1DeviceStore primaryBoot;
    TEST_ASSERT_TRUE(primaryBoot.begin(&sd));
    TEST_ASSERT_EQUAL_STRING("Fallback copy", primaryBoot.listDevices().front().name.c_str());
    TEST_ASSERT_TRUE(reconciled.flushPendingSave());
    TEST_ASSERT_FALSE(reconciled.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(readFileToString(sd, "/v1devices.json").c_str(),
                             readFileToString(little, "/v1devices.json").c_str());
}

void assertSecondaryDeviceStoreFailureIsReportedAndRetried(bool shortWrite) {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&sd, &little));
    TEST_ASSERT_TRUE(devices.setDeviceName("AA:BB:CC:DD:EE:FF", "Before"));
    const std::string secondaryBefore = readFileToString(little, "/v1devices.json");

    fs::mock_reset_fs_rename_state();
    if (shortWrite) {
        fs::g_mock_fs_rename_state.afterRename = [](const char* from, const char* to) {
            if (std::strcmp(from, "/v1devices.tmp") == 0 && std::strcmp(to, "/v1devices.json") == 0) {
                // The primary has committed. Only the secondary temp open sees this budget.
                fs::mock_set_fs_write_budget(20);
            }
        };
    } else {
        fs::mock_fail_rename_on_call(3); // secondary live-store promotion
    }
    const V1DeviceMutationResult committed =
        devices.setDeviceName("AA:BB:CC:DD:EE:FF", "After");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(V1DeviceMutationStatus::PrimaryCommittedMirrorPending),
                          static_cast<int>(committed.status));
    TEST_ASSERT_TRUE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING("After", devices.listDevices().front().name.c_str());
    TEST_ASSERT_NOT_EQUAL(0, secondaryBefore.compare(readFileToString(sd, "/v1devices.json")));
    TEST_ASSERT_EQUAL_STRING(secondaryBefore.c_str(), readFileToString(little, "/v1devices.json").c_str());
    TEST_ASSERT_FALSE(little.exists("/v1devices.tmp"));

    fs::mock_reset_fs_write_budget();
    fs::mock_reset_fs_rename_state();
    TEST_ASSERT_TRUE(devices.flushPendingSave());
    TEST_ASSERT_FALSE(devices.hasPendingSave());
    TEST_ASSERT_EQUAL_STRING(readFileToString(sd, "/v1devices.json").c_str(),
                             readFileToString(little, "/v1devices.json").c_str());
}

void test_secondary_device_store_failure_is_reported_and_retried() {
    assertSecondaryDeviceStoreFailureIsReportedAndRetried(false);
}

void test_short_secondary_device_store_write_is_reported_and_retried() {
    assertSecondaryDeviceStoreFailureIsReportedAndRetried(true);
}

void test_deleted_last_legacy_device_stays_deleted_after_reload() {
    fs::FS fs(g_tempRoot);
    writeFileFromString(fs, "/known_v1.txt", "AA:BB:CC:DD:EE:FF\n");
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_EQUAL_UINT(1, devices.listDevices().size());
    TEST_ASSERT_TRUE(devices.removeDevice("AA:BB:CC:DD:EE:FF"));
    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&fs));
    TEST_ASSERT_TRUE(rebooted.listDevices().empty());
    TEST_ASSERT_TRUE(fs.exists("/known_v1.txt"));
}

void test_legacy_name_truncates_only_at_utf8_boundary_and_reboots_readably() {
    fs::FS fs(g_tempRoot);
    writeFileFromString(fs, "/known_v1.txt", "AA:BB:CC:DD:EE:FF\n");
    const std::string expected(31u, 'A');
    writeFileFromBytes(fs, "/known_v1_names.txt",
                       std::string("AA:BB:CC:DD:EE:FF|") + expected + "\xC3\xA9\n");

    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.catalogReadable());
    TEST_ASSERT_EQUAL_UINT(1u, devices.listDevices().size());
    TEST_ASSERT_EQUAL_STRING(expected.c_str(), devices.listDevices()[0].name.c_str());

    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&fs));
    TEST_ASSERT_TRUE(rebooted.catalogReadable());
    TEST_ASSERT_EQUAL_UINT(1u, rebooted.listDevices().size());
    TEST_ASSERT_EQUAL_STRING(expected.c_str(), rebooted.listDevices()[0].name.c_str());
}

void test_invalid_legacy_name_aborts_whole_migration_without_partial_catalog() {
    for (const std::string& badName : {std::string("Bad\x01Name", 8u),
                                      std::string("Bad\xFFName", 8u)}) {
        const std::filesystem::path root = nextTempRoot();
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root);
        fs::FS fs(root);
        writeFileFromString(fs, "/known_v1.txt",
                            "AA:BB:CC:DD:EE:FF\n11:22:33:44:55:66\n");
        writeFileFromBytes(fs, "/known_v1_names.txt",
                           std::string("AA:BB:CC:DD:EE:FF|Good\n11:22:33:44:55:66|") +
                               badName + "\n");

        V1DeviceStore devices;
        TEST_ASSERT_TRUE(devices.begin(&fs));
        TEST_ASSERT_TRUE(devices.listDevices().empty());
        TEST_ASSERT_FALSE(fs.exists("/v1devices.json"));
        std::filesystem::remove_all(root);
    }
}

void test_failed_legacy_catalog_persist_is_unavailable_until_clean_retry() {
    fs::FS fs(g_tempRoot);
    writeFileFromString(fs, "/known_v1.txt", "AA:BB:CC:DD:EE:FF\n");
    writeFileFromString(fs, "/known_v1_names.txt", "AA:BB:CC:DD:EE:FF|Legacy\n");
    fs::mock_set_fs_write_budget(0);
    V1DeviceStore failed;
    TEST_ASSERT_TRUE(failed.begin(&fs));
    TEST_ASSERT_FALSE(failed.catalogReadable());
    std::vector<V1DeviceRecord> unavailable;
    TEST_ASSERT_FALSE(failed.listDevicesChecked(unavailable));
    TEST_ASSERT_TRUE(failed.listDevices().empty());
    fs::mock_reset_fs_write_budget();

    V1DeviceStore retry;
    TEST_ASSERT_TRUE(retry.begin(&fs));
    TEST_ASSERT_TRUE(retry.catalogReadable());
    TEST_ASSERT_EQUAL_UINT(1u, retry.listDevices().size());
    TEST_ASSERT_EQUAL_STRING("Legacy", retry.listDevices()[0].name.c_str());
}

void test_empty_legacy_v1_catalog_overrides_legacy_text_import() {
    fs::FS fs(g_tempRoot);
    writeFileFromString(fs, "/v1devices.json", "{\"version\":1,\"devices\":[]}");
    writeFileFromString(fs, "/known_v1.txt", "AA:BB:CC:DD:EE:FF\n");
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.listDevices().empty());
    JsonDocument upgraded;
    TEST_ASSERT_FALSE(deserializeJson(upgraded, readFileToString(fs, "/v1devices.json")));
    TEST_ASSERT_EQUAL_INT(5, upgraded["version"].as<int>());
    TEST_ASSERT_TRUE(upgraded["crc32"].is<uint32_t>());
}

void test_newer_empty_littlefs_catalog_overrides_stale_sd_and_legacy_text() {
    std::filesystem::create_directories(g_tempRoot / "sd");
    std::filesystem::create_directories(g_tempRoot / "little");
    fs::FS sd(g_tempRoot / "sd"), little(g_tempRoot / "little");
    V1DeviceStore initial;
    TEST_ASSERT_TRUE(initial.begin(&sd, &little));
    TEST_ASSERT_TRUE(initial.upsertDevice("AA:BB:CC:DD:EE:FF"));
    V1DeviceStore offline;
    TEST_ASSERT_TRUE(offline.begin(&little));
    TEST_ASSERT_TRUE(offline.removeDevice("AA:BB:CC:DD:EE:FF"));
    writeFileFromString(sd, "/known_v1.txt", "AA:BB:CC:DD:EE:FF\n");
    V1DeviceStore returned;
    TEST_ASSERT_TRUE(returned.begin(&sd, &little));
    TEST_ASSERT_TRUE(returned.listDevices().empty());
    TEST_ASSERT_EQUAL_STRING(readFileToString(little, "/v1devices.json").c_str(),
                             readFileToString(sd, "/v1devices.json").c_str());
}

void test_missing_and_invalid_catalogs_still_import_legacy_text() {
    fs::FS fs(g_tempRoot);
    writeFileFromString(fs, "/known_v1.txt", "AA:BB:CC:DD:EE:FF\n");
    for (bool invalid : {false, true}) {
        if (invalid) writeFileFromString(fs, "/v1devices.json", "invalid");
        V1DeviceStore devices;
        TEST_ASSERT_TRUE(devices.begin(&fs));
        TEST_ASSERT_EQUAL_UINT(1, devices.listDevices().size());
    }
}

void test_empty_rollback_catalog_remains_authoritative() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.upsertDevice("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_TRUE(devices.removeDevice("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_TRUE(fs.rename("/v1devices.json", "/v1devices.json.prev"));
    writeFileFromString(fs, "/v1devices.json", "invalid");
    writeFileFromString(fs, "/known_v1.txt", "AA:BB:CC:DD:EE:FF\n");
    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&fs));
    TEST_ASSERT_TRUE(rebooted.listDevices().empty());
    TEST_ASSERT_TRUE(rebooted.bootstrapDevice("AA:BB:CC:DD:EE:FF", false));
    TEST_ASSERT_TRUE(rebooted.listDevices().empty());
}

void test_bootstrap_distinguishes_history_from_actual_degraded_connection() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_FALSE(devices.bootstrapDevice("AA:BB:CC:DD:EE:FF", true));
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_FALSE(devices.bootstrapDevice("invalid", false));
    TEST_ASSERT_TRUE(devices.bootstrapDevice("AA:BB:CC:DD:EE:FF", false));
    TEST_ASSERT_EQUAL_UINT(1, devices.listDevices().size());
    TEST_ASSERT_TRUE(devices.removeDevice("AA:BB:CC:DD:EE:FF"));
    const std::string emptyCatalog = readFileToString(fs, "/v1devices.json");
    TEST_ASSERT_TRUE(devices.bootstrapDevice("AA:BB:CC:DD:EE:FF", false));
    TEST_ASSERT_EQUAL_STRING(emptyCatalog.c_str(), readFileToString(fs, "/v1devices.json").c_str());
    // A later actual connection recorded while this valid catalog was offline
    // is recovery data, even when the old catalog was deliberately empty.
    TEST_ASSERT_TRUE(devices.bootstrapDevice("11:22:33:44:55:66", true));
    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&fs));
    TEST_ASSERT_EQUAL_UINT(1, rebooted.listDevices().size());
    TEST_ASSERT_EQUAL_STRING("11:22:33:44:55:66", rebooted.listDevices()[0].address.c_str());
}

void test_delete_preserves_other_devices_and_actual_rediscovery_uses_defaults() {
    fs::FS fs(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&fs));
    TEST_ASSERT_TRUE(devices.setDeviceName("AA:BB:CC:DD:EE:FF", "Old metadata"));
    TEST_ASSERT_TRUE(devices.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 3));
    TEST_ASSERT_TRUE(devices.setDeviceName("11:22:33:44:55:66", "Survivor"));
    writeFileFromString(fs, "/known_v1.txt", "AA:BB:CC:DD:EE:FF\n");
    TEST_ASSERT_TRUE(devices.removeDevice("AA:BB:CC:DD:EE:FF"));
    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&fs));
    TEST_ASSERT_TRUE(rebooted.bootstrapDevice("AA:BB:CC:DD:EE:FF", false));
    TEST_ASSERT_EQUAL_UINT(1, rebooted.listDevices().size());
    TEST_ASSERT_EQUAL_STRING("Survivor", rebooted.listDevices()[0].name.c_str());
    TEST_ASSERT_TRUE(rebooted.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    TEST_ASSERT_TRUE(rebooted.flushPendingSave());
    for (const auto& device : rebooted.listDevices()) {
        if (device.address == "AA:BB:CC:DD:EE:FF") {
            TEST_ASSERT_EQUAL_STRING("", device.name.c_str());
            TEST_ASSERT_EQUAL_UINT8(0, device.defaultProfile);
        }
    }
    TEST_ASSERT_EQUAL_UINT(2, rebooted.listDevices().size());
}

void test_both_boot_paths_use_catalog_bootstrap_and_connection_still_discovers() {
    for (const char* path : {"/src/drive_runtime.cpp", "/src/maintenance_runtime.cpp"}) {
        std::ifstream input(std::string(PROJECT_DIR) + path);
        const std::string source((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        TEST_ASSERT_TRUE(source.find("PersistentBootstrap::run(storage_, settings_, profiles_, devices_, effects)") != std::string::npos);
        if (std::string(path).find("drive_runtime") != std::string::npos) {
            const size_t callback = source.find("void DriveRuntime::onV1Connected()");
            const size_t detectorOwner = source.find("void DriveRuntime::processStableDetector(", callback);
            const size_t delegated = source.find("self.processStableDetector(false)", callback);
            TEST_ASSERT_NOT_EQUAL(std::string::npos, detectorOwner);
            TEST_ASSERT_NOT_EQUAL(std::string::npos, delegated);
            TEST_ASSERT_LESS_THAN(detectorOwner, delegated);
            TEST_ASSERT_NOT_EQUAL(std::string::npos,
                                  source.find("devices_.touchDeviceInMemory(*profileAddress)", detectorOwner));
        }
    }
}

void test_applied_in_the_box_snapshot_survives_unrelated_edits_reload_and_failed_replace() {
    fs::FS filesystem(g_tempRoot);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&filesystem));
    V1InTheBoxSettings applied;
    applied.bands[2] = {true, true};
    applied.boxes[2] = {true, 23900, 23900};
    applied.boxes[4].enabled = false;
    TEST_ASSERT_TRUE(devices.setDeviceInTheBox("AA:BB:CC:DD:EE:FF", applied).committed());
    const std::string committed = readFileToString(filesystem, "/v1devices.json");
    fs::mock_set_fs_write_budget(0);
    TEST_ASSERT_TRUE(devices.setDeviceInTheBox("AA:BB:CC:DD:EE:FF", applied).fullyMirrored());
    fs::mock_reset_fs_write_budget();
    TEST_ASSERT_EQUAL_STRING(committed.c_str(), readFileToString(filesystem, "/v1devices.json").c_str());
    TEST_ASSERT_TRUE(devices.setDeviceName("AA:BB:CC:DD:EE:FF", "Applied"));
    TEST_ASSERT_TRUE(devices.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 2));
    TEST_ASSERT_TRUE(devices.touchDeviceInMemory("AA:BB:CC:DD:EE:FF"));
    fs::mock_set_fs_write_budget(0);
    TEST_ASSERT_FALSE(devices.setDeviceInTheBox("AA:BB:CC:DD:EE:FF", applied).committed());
    fs::mock_reset_fs_write_budget();
    TEST_ASSERT_TRUE(devices.setDeviceInTheBox("AA:BB:CC:DD:EE:FF", applied).committed());
    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.hasMode = true;
    snapshot.mode = 'A';
    TEST_ASSERT_TRUE(devices.recordSnapshotInMemory("AA:BB:CC:DD:EE:FF", snapshot));
    TEST_ASSERT_TRUE(devices.flushPendingSave());
    V1InTheBoxSettings read;
    TEST_ASSERT_EQUAL_INT(V1DeviceSnapshotStatus::Found,
                          devices.getInTheBoxForAddressChecked("AA:BB:CC:DD:EE:FF", read));
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(applied, read));
    V1InTheBoxSettings replacement;
    replacement.bands[0].muteOutside = true;
    fs::mock_set_fs_write_budget(20);
    TEST_ASSERT_FALSE(devices.setDeviceInTheBox("AA:BB:CC:DD:EE:FF", replacement).committed());
    fs::mock_reset_fs_write_budget();
    TEST_ASSERT_EQUAL_INT(V1DeviceSnapshotStatus::Found,
                          devices.getInTheBoxForAddressChecked("AA:BB:CC:DD:EE:FF", read));
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(applied, read));
    V1DeviceStore rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&filesystem));
    TEST_ASSERT_EQUAL_INT(V1DeviceSnapshotStatus::Found,
                          rebooted.getInTheBoxForAddressChecked("AA:BB:CC:DD:EE:FF", read));
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(applied, read));
    TEST_ASSERT_EQUAL_INT(V1DeviceSnapshotStatus::NotFound,
                          rebooted.getInTheBoxForAddressChecked("11:22:33:44:55:66", read));
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(V1InTheBoxSettings{}, read));
}

void test_v4_device_catalog_defaults_app_actions_off_and_v5_rejects_bad_policy() {
    fs::FS filesystem(g_tempRoot);
    JsonDocument legacy;
    addValidV4Device(legacy);
    writeDeviceStoreDocument(filesystem, "/v1devices.json", legacy);
    V1DeviceStore devices;
    TEST_ASSERT_TRUE(devices.begin(&filesystem));
    V1InTheBoxSettings read;
    TEST_ASSERT_EQUAL_INT(V1DeviceSnapshotStatus::Found,
                          devices.getInTheBoxForAddressChecked("AA:BB:CC:DD:EE:FF", read));
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(V1InTheBoxSettings{}, read));
    JsonDocument current;
    TEST_ASSERT_FALSE(deserializeJson(current, readFileToString(filesystem, "/v1devices.json")));
    TEST_ASSERT_EQUAL_UINT8(5, current["version"].as<uint8_t>());
    current["devices"][0]["inTheBox"]["boxes"]["k"]["lowerMHz"] = 23899;
    writeDeviceStoreDocument(filesystem, "/v1devices.json", current);
    V1DeviceStore corrupt;
    corrupt.begin(&filesystem);
    TEST_ASSERT_EQUAL_INT(V1DeviceSnapshotStatus::Unavailable,
                          corrupt.getInTheBoxForAddressChecked("AA:BB:CC:DD:EE:FF", read));
}

void exercise_live_catalog_open_availability(bool failOpen, bool rollback) {
    fs::FS primary(g_tempRoot);
    fs::FS mirror(g_tempRoot / "mirror");
    V1DeviceStore original;
    TEST_ASSERT_TRUE(original.begin(&primary));
    TEST_ASSERT_TRUE(original.setDeviceName("AA:BB:CC:DD:EE:FF", "Previous").committed());
    TEST_ASSERT_TRUE(original.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 1).committed());
    const std::string stale = readFileToString(primary, "/v1devices.json");
    TEST_ASSERT_TRUE(original.setDeviceName("AA:BB:CC:DD:EE:FF", "Current").committed());
    TEST_ASSERT_TRUE(original.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 3).committed());
    const std::string current = readFileToString(primary, "/v1devices.json");
    if (rollback) writeFileFromBytes(primary, "/v1devices.json.prev", stale);
    else writeFileFromBytes(mirror, "/v1devices.json", stale);

    // Match Arduino FS::exists(): its read-open must not consume the fault
    // and turn the newer catalog into an apparently missing file.
    fs::mock_exists_uses_read_open(true);
    if (failOpen) fs::mock_fail_next_read_open("/v1devices.json");
    V1DeviceStore boot;
    TEST_ASSERT_TRUE(boot.begin(&primary, rollback ? nullptr : &mirror));
    TEST_ASSERT_EQUAL_STRING(current.c_str(), readFileToString(primary, "/v1devices.json").c_str());
    if (failOpen) {
        std::vector<V1DeviceRecord> records;
        TEST_ASSERT_FALSE(boot.listDevicesChecked(records));
        TEST_ASSERT_FALSE(boot.setDeviceName("AA:BB:CC:DD:EE:FF", "Must not replace").committed());
        TEST_ASSERT_EQUAL_STRING(current.c_str(), readFileToString(primary, "/v1devices.json").c_str());
        // Retry in the same boot, only after the recovery backoff.
        boot.serviceRecovery(1999);
        TEST_ASSERT_FALSE(boot.catalogReadable());
        boot.serviceRecovery(2000);
        TEST_ASSERT_TRUE(boot.catalogReadable());
    }
    std::vector<V1DeviceRecord> records;
    TEST_ASSERT_TRUE(boot.listDevicesChecked(records));
    TEST_ASSERT_EQUAL_UINT(1, records.size());
    TEST_ASSERT_EQUAL_STRING("Current", records[0].name.c_str());
    TEST_ASSERT_EQUAL_UINT8(3, records[0].defaultProfile);
    TEST_ASSERT_EQUAL_STRING(current.c_str(), readFileToString(primary, "/v1devices.json").c_str());
    if (!rollback) {
        TEST_ASSERT_EQUAL_STRING(current.c_str(), readFileToString(mirror, "/v1devices.json").c_str());
    }
}

void test_live_catalog_open_failure_preserves_newer_than_rollback() {
    exercise_live_catalog_open_availability(true, true);
}
void test_live_catalog_open_failure_preserves_newer_than_mirror() {
    exercise_live_catalog_open_availability(true, false);
}
void test_readable_live_catalog_wins_over_stale_rollback() {
    exercise_live_catalog_open_availability(false, true);
}
void test_readable_live_catalog_wins_over_stale_mirror() {
    exercise_live_catalog_open_availability(false, false);
}

void test_catalog_recovery_retries_memory_failure_with_backoff_and_keeps_newer_mirror() {
    fs::FS sd(g_tempRoot / "sd");
    fs::FS little(g_tempRoot / "little");
    V1DeviceStore source;
    TEST_ASSERT_TRUE(source.begin(&little));
    TEST_ASSERT_TRUE(source.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 1).committed());
    writeFileFromBytes(sd, "/v1devices.json", readFileToString(little, "/v1devices.json"));
    TEST_ASSERT_TRUE(source.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 3).committed());
    const std::string newest = readFileToString(little, "/v1devices.json");
    g_mock_heap_caps_fail_all_allocations = true;
    V1DeviceStore boot;
    TEST_ASSERT_TRUE(boot.begin(&sd, &little));
    TEST_ASSERT_FALSE(boot.catalogReadable());
    mock_reset_heap_caps_tracking();
    g_mock_heap_caps_fail_all_allocations = true;
    boot.serviceRecovery(1999);
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_heap_caps_malloc_calls + g_mock_heap_caps_realloc_calls);
    boot.serviceRecovery(2000);
    TEST_ASSERT_FALSE(boot.catalogReadable());
    g_mock_heap_caps_fail_all_allocations = false;
    boot.serviceRecovery(2999);
    TEST_ASSERT_FALSE(boot.catalogReadable());
    boot.serviceRecovery(3000);
    TEST_ASSERT_TRUE(boot.catalogReadable());
    TEST_ASSERT_EQUAL_UINT8(3, boot.getDeviceDefaultProfileChecked("AA:BB:CC:DD:EE:FF").profile);
    TEST_ASSERT_EQUAL_STRING(newest.c_str(), readFileToString(sd, "/v1devices.json").c_str());
    TEST_ASSERT_EQUAL_STRING(newest.c_str(), readFileToString(little, "/v1devices.json").c_str());
    // Once readable, service cannot replace accepted in-memory edits.
    TEST_ASSERT_TRUE(boot.touchDeviceInMemory("11:22:33:44:55:66"));
    boot.serviceRecovery(60000);
    bool present = false;
    TEST_ASSERT_TRUE(boot.containsDeviceChecked("11:22:33:44:55:66", present));
    TEST_ASSERT_TRUE(present);
}


void test_unreadable_semantic_rollback_blocks_stale_mirror_then_recovers() {
    fs::FS primary(g_tempRoot);
    fs::FS mirror(g_tempRoot / "mirror");
    V1DeviceStore source;
    TEST_ASSERT_TRUE(source.begin(&primary));
    TEST_ASSERT_TRUE(source.setDeviceName("AA:BB:CC:DD:EE:FF", "Older").committed());
    writeFileFromBytes(mirror, "/v1devices.json", readFileToString(primary, "/v1devices.json"));
    TEST_ASSERT_TRUE(source.setDeviceName("AA:BB:CC:DD:EE:FF", "Recover me").committed());
    const std::string recovery = readFileToString(primary, "/v1devices.json");
    writeFileFromBytes(primary, "/v1devices.json.prev", recovery);
    JsonDocument bad;
    TEST_ASSERT_FALSE(deserializeJson(bad, recovery));
    bad["crc32"] = bad["crc32"].as<uint32_t>() ^ 1u;
    String badBytes;
    serializeJson(bad, badBytes);
    writeFileFromString(primary, "/v1devices.json", badBytes.c_str());
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_read_opens_for_full_path((g_tempRoot / "v1devices.json.prev").c_str());
    V1DeviceStore blocked;
    TEST_ASSERT_TRUE(blocked.begin(&primary, &mirror));
    TEST_ASSERT_FALSE(blocked.catalogReadable());
    TEST_ASSERT_FALSE(blocked.setDeviceName("AA:BB:CC:DD:EE:FF", "Wrong").committed());
    fs::mock_reset_fs_open_state();
    TEST_ASSERT_EQUAL_STRING(recovery.c_str(), readFileToString(primary, "/v1devices.json.prev").c_str());
    blocked.serviceRecovery(2000);
    TEST_ASSERT_TRUE(blocked.catalogReadable());
    std::vector<V1DeviceRecord> devices;
    TEST_ASSERT_TRUE(blocked.listDevicesChecked(devices));
    TEST_ASSERT_EQUAL_STRING("Recover me", devices[0].name.c_str());
}

void test_unreadable_legacy_catalog_or_maps_defer_migration_without_defaults() {
    const char* paths[] = {"/known_v1.txt", "/known_v1_names.txt", "/known_v1_profiles.txt"};
    for (const char* path : paths) {
        std::filesystem::remove_all(g_tempRoot);
        fs::FS primary(g_tempRoot);
        writeFileFromString(primary, paths[0], "AA:BB:CC:DD:EE:FF\n");
        writeFileFromString(primary, paths[1], "AA:BB:CC:DD:EE:FF|Saved name\n");
        writeFileFromString(primary, paths[2], "AA:BB:CC:DD:EE:FF|3\n");
        fs::mock_exists_uses_read_open(true);
        fs::mock_fail_next_read_open(path);
        V1DeviceStore blocked;
        TEST_ASSERT_TRUE(blocked.begin(&primary));
        TEST_ASSERT_FALSE(blocked.catalogReadable());
        TEST_ASSERT_FALSE(blocked.setDeviceName("AA:BB:CC:DD:EE:FF", "Wrong").committed());
        fs::mock_reset_fs_open_state();
        TEST_ASSERT_FALSE(primary.exists("/v1devices.json"));
        blocked.serviceRecovery(2000);
        std::vector<V1DeviceRecord> devices;
        TEST_ASSERT_TRUE(blocked.listDevicesChecked(devices));
        TEST_ASSERT_EQUAL_STRING("Saved name", devices[0].name.c_str());
        TEST_ASSERT_EQUAL_UINT8(3, devices[0].defaultProfile);
    }
}

void test_promotion_uses_metadata_and_restores_unreadable_live_on_failed_rename() {
    fs::FS filesystem(g_tempRoot);
    writeFileFromString(filesystem, "/live", "authoritative");
    writeFileFromString(filesystem, "/temp", "candidate");
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_read_opens_for_full_path((g_tempRoot / "live").c_str());
    fs::mock_fail_rename_on_call(fs::g_mock_fs_rename_state.renameCalls + 2u);
    TEST_ASSERT_FALSE(StorageManager::promoteTempFileWithRollback(filesystem, "/temp", "/live"));
    fs::mock_reset_fs_open_state();
    fs::mock_reset_fs_rename_state();
    TEST_ASSERT_EQUAL_STRING("authoritative", readFileToString(filesystem, "/live").c_str());
    writeFileFromString(filesystem, "/temp", "candidate");
    TEST_ASSERT_TRUE(StorageManager::promoteTempFileWithRollback(filesystem, "/temp", "/live"));
    TEST_ASSERT_EQUAL_STRING("candidate", readFileToString(filesystem, "/live").c_str());
}

void test_unknown_path_metadata_is_not_absence_or_cleanup_success() {
    fs::FS filesystem(g_tempRoot);
    writeFileFromString(filesystem, "/parent", "not a directory");
    JsonDocument doc;
    TEST_ASSERT_EQUAL_INT(StoragePathStatus::Unavailable, storagePathStatus(filesystem, "/parent/live"));
    TEST_ASSERT_EQUAL_INT(JsonRollbackLoadResult::Unavailable,
        loadJsonDocumentWithRollback(filesystem, "/parent/live", 1024, doc));
    TEST_ASSERT_FALSE(storageRemoveFileIfPresent(filesystem, "/parent/live"));
    TEST_ASSERT_EQUAL_INT(JsonRollbackLoadResult::Missing,
        loadJsonDocumentWithRollback(filesystem, "/absent", 1024, doc));
    TEST_ASSERT_TRUE(storageRemoveFileIfPresent(filesystem, "/absent"));
}


// Exercise the real readStore callers with SDK-style cached size failures.
// The independent path stat and file bytes remain healthy throughout.
void seedCheckedSizeCatalog(fs::FS& filesystem, std::string& stale, std::string& current) {
    V1DeviceStore source;
    TEST_ASSERT_TRUE(source.begin(&filesystem));
    TEST_ASSERT_TRUE(source.setDeviceName("AA:BB:CC:DD:EE:FF", "Previous").committed());
    TEST_ASSERT_TRUE(source.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 1).committed());
    stale = readFileToString(filesystem, "/v1devices.json");
    TEST_ASSERT_TRUE(source.setDeviceName("AA:BB:CC:DD:EE:FF", "Current").committed());
    TEST_ASSERT_TRUE(source.setDeviceDefaultProfile("AA:BB:CC:DD:EE:FF", 3).committed());
    current = readFileToString(filesystem, "/v1devices.json");
}

void assertCheckedSizeCatalog(V1DeviceStore& store, const char* name = "Current") {
    std::vector<V1DeviceRecord> records;
    TEST_ASSERT_TRUE(store.listDevicesChecked(records));
    TEST_ASSERT_EQUAL_UINT(1, records.size());
    TEST_ASSERT_EQUAL_STRING(name, records[0].name.c_str());
    TEST_ASSERT_EQUAL_UINT8(3, records[0].defaultProfile);
}

void test_cached_live_size_keeps_current_primary_secondary_and_rollback_authority() {
    for (bool inject : {false, true}) {
        for (bool secondaryWins : {false, true}) {
            const auto root = g_tempRoot / (std::to_string(inject) + std::to_string(secondaryWins));
            fs::FS primary(root / "primary");
            fs::FS secondary(root / "secondary");
            fs::FS& winner = secondaryWins ? secondary : primary;
            fs::FS& loser = secondaryWins ? primary : secondary;
            std::string stale, current;
            seedCheckedSizeCatalog(winner, stale, current);
            writeFileFromBytes(winner, "/v1devices.json.prev", stale);
            writeFileFromBytes(loser, "/v1devices.json", stale);
            if (inject) fs::mock_zero_file_size_for_full_path(
                (root / (secondaryWins ? "secondary" : "primary") / "v1devices.json").c_str());
            V1DeviceStore boot;
            TEST_ASSERT_TRUE(boot.begin(&primary, &secondary));
            assertCheckedSizeCatalog(boot);
            TEST_ASSERT_EQUAL_STRING(current.c_str(), readFileToString(primary, "/v1devices.json").c_str());
            TEST_ASSERT_EQUAL_STRING(current.c_str(), readFileToString(secondary, "/v1devices.json").c_str());
            // Generation probes during a late edit must read the same authority.
            TEST_ASSERT_TRUE(boot.setDeviceName("AA:BB:CC:DD:EE:FF", "Later").fullyMirrored());
            boot.serviceRecovery(60000);
            assertCheckedSizeCatalog(boot, "Later");
            fs::mock_reset_fs_open_state();
            V1DeviceStore reboot;
            TEST_ASSERT_TRUE(reboot.begin(&primary, &secondary));
            assertCheckedSizeCatalog(reboot, "Later");
        }
    }
}

void test_cached_rollback_size_recovers_missing_empty_syntax_crc_and_semantic_live() {
    for (bool inject : {false, true}) {
        // Missing/empty/syntax use the generic .prev reader; CRC/schema/record
        // errors use both branches of the specialized semantic .prev reader.
        for (int failure = 0; failure < 6; ++failure) {
            const auto root = g_tempRoot / (std::to_string(inject) + std::to_string(failure));
            fs::FS primary(root / "primary");
            fs::FS mirror(root / "mirror");
            std::string stale, current;
            seedCheckedSizeCatalog(primary, stale, current);
            writeFileFromBytes(primary, "/v1devices.json.prev", current);
            writeFileFromBytes(mirror, "/v1devices.json", stale);
            if (failure == 0) TEST_ASSERT_TRUE(primary.remove("/v1devices.json"));
            else if (failure == 1) writeFileFromString(primary, "/v1devices.json", "");
            else if (failure == 2) writeFileFromString(primary, "/v1devices.json", "{");
            else {
                JsonDocument invalid;
                TEST_ASSERT_FALSE(deserializeJson(invalid, current));
                if (failure == 3) invalid["crc32"] = invalid["crc32"].as<uint32_t>() ^ 1u;
                else if (failure == 4) invalid["version"] = 255;
                else {
                    invalid["devices"][0]["defaultProfile"] = 4;
                    invalid["crc32"] = deviceStoreContentCrc(invalid);
                }
                String bytes;
                serializeJson(invalid, bytes);
                writeFileFromString(primary, "/v1devices.json", bytes.c_str());
            }
            if (inject) fs::mock_zero_file_size_for_full_path((root / "primary/v1devices.json.prev").c_str());
            V1DeviceStore boot;
            TEST_ASSERT_TRUE(boot.begin(&primary, &mirror));
            assertCheckedSizeCatalog(boot);
            TEST_ASSERT_EQUAL_STRING(current.c_str(), readFileToString(primary, "/v1devices.json").c_str());
            TEST_ASSERT_EQUAL_STRING(current.c_str(), readFileToString(mirror, "/v1devices.json").c_str());
            fs::mock_reset_fs_open_state();
            V1DeviceStore reboot;
            TEST_ASSERT_TRUE(reboot.begin(&primary, &mirror));
            assertCheckedSizeCatalog(reboot);
        }
    }
}

void test_unknown_catalog_metadata_blocks_mirror_promotion_until_retry() {
    for (int candidate = 0; candidate < 4; ++candidate) {
        const auto root = g_tempRoot / std::to_string(candidate);
        fs::FS primary(root / "primary");
        fs::FS mirror(root / "mirror");
        const bool secondaryWins = candidate == 1;
        fs::FS& winner = secondaryWins ? mirror : primary;
        fs::FS& loser = secondaryWins ? primary : mirror;
        const auto winnerRoot = root / (secondaryWins ? "mirror" : "primary");
        std::string stale, current;
        seedCheckedSizeCatalog(winner, stale, current);
        writeFileFromBytes(loser, "/v1devices.json", stale);
        const char* path = candidate < 2 ? "/v1devices.json" : "/v1devices.json.prev";
        if (candidate >= 2) {
            writeFileFromBytes(winner, path, current);
            if (candidate == 2) writeFileFromString(winner, "/v1devices.json", "{");
            else {
                JsonDocument invalid;
                TEST_ASSERT_FALSE(deserializeJson(invalid, current));
                invalid["crc32"] = invalid["crc32"].as<uint32_t>() ^ 1u;
                String bytes;
                serializeJson(invalid, bytes);
                writeFileFromString(winner, "/v1devices.json", bytes.c_str());
            }
        }
        const auto target = winnerRoot / (path + 1);
        const auto held = winnerRoot / "held.json";
        std::filesystem::rename(target, held);
        // A self-referential link produces a real stat ELOOP, distinct from
        // missing or empty bytes, without depending on host permissions.
        std::filesystem::create_symlink(target.filename(), target);
        TEST_ASSERT_EQUAL_INT(StoragePathStatus::Unavailable, storagePathStatus(winner, path));
        const size_t renameCalls = fs::g_mock_fs_rename_state.renameCalls;
        V1DeviceStore boot;
        TEST_ASSERT_TRUE(boot.begin(&primary, &mirror));
        TEST_ASSERT_FALSE(boot.catalogReadable());
        TEST_ASSERT_FALSE(boot.setDeviceName("AA:BB:CC:DD:EE:FF", "Wrong").committed());
        boot.serviceRecovery(2000);
        TEST_ASSERT_FALSE(boot.catalogReadable());
        TEST_ASSERT_EQUAL_UINT(renameCalls, fs::g_mock_fs_rename_state.renameCalls);
        TEST_ASSERT_EQUAL_STRING(stale.c_str(), readFileToString(loser, "/v1devices.json").c_str());
        std::filesystem::remove(target);
        std::filesystem::rename(held, target);
        boot.serviceRecovery(3000);
        assertCheckedSizeCatalog(boot);
        TEST_ASSERT_TRUE(boot.setDeviceName("AA:BB:CC:DD:EE:FF", "Later").fullyMirrored());
        boot.serviceRecovery(60000);
        assertCheckedSizeCatalog(boot, "Later");
        V1DeviceStore reboot;
        TEST_ASSERT_TRUE(reboot.begin(&primary, &mirror));
        assertCheckedSizeCatalog(reboot, "Later");
    }
}

void test_cached_live_size_generation_probe_advances_past_both_durable_copies() {
    for (bool secondaryHigher : {false, true}) {
        const auto root = g_tempRoot / std::to_string(secondaryHigher);
        fs::FS primary(root / "primary");
        fs::FS mirror(root / "mirror");
        std::string stale, current;
        seedCheckedSizeCatalog(primary, stale, current);
        V1DeviceStore boot;
        TEST_ASSERT_TRUE(boot.begin(&primary, &mirror));
        fs::FS& advanced = secondaryHigher ? mirror : primary;
        JsonDocument newer;
        TEST_ASSERT_FALSE(deserializeJson(newer, current));
        const uint32_t higherGeneration = newer["generation"].as<uint32_t>() + 100;
        newer["generation"] = higherGeneration;
        writeDeviceStoreDocument(advanced, "/v1devices.json", newer);
        writeFileFromBytes(advanced, "/v1devices.json.prev", stale);
        fs::mock_zero_file_size_for_full_path(
            (root / (secondaryHigher ? "mirror" : "primary") / "v1devices.json").c_str());
        TEST_ASSERT_TRUE(boot.setDeviceName("AA:BB:CC:DD:EE:FF", "Later").fullyMirrored());
        fs::mock_reset_fs_open_state();
        JsonDocument saved;
        TEST_ASSERT_FALSE(deserializeJson(saved, readFileToString(primary, "/v1devices.json")));
        TEST_ASSERT_EQUAL_UINT32(higherGeneration + 1, saved["generation"].as<uint32_t>());
        TEST_ASSERT_EQUAL_STRING(readFileToString(primary, "/v1devices.json").c_str(),
                                 readFileToString(mirror, "/v1devices.json").c_str());
        V1DeviceStore reboot;
        TEST_ASSERT_TRUE(reboot.begin(&primary, &mirror));
        assertCheckedSizeCatalog(reboot, "Later");
    }
}


void test_cached_legacy_size_preserves_address_name_and_default_profile_through_migration() {
    const char* paths[] = {"/known_v1.txt", "/known_v1_names.txt", "/known_v1_profiles.txt"};
    for (bool inject : {false, true}) {
        for (int candidate = 0; candidate < 3; ++candidate) {
            const auto root = g_tempRoot / (std::to_string(inject) + std::to_string(candidate));
            fs::FS primary(root);
            writeFileFromString(primary, paths[0], "AA:BB:CC:DD:EE:FF\n");
            writeFileFromString(primary, paths[1], "AA:BB:CC:DD:EE:FF|Current\n");
            writeFileFromString(primary, paths[2], "AA:BB:CC:DD:EE:FF|3\n");
            if (inject) fs::mock_zero_file_size_for_full_path((root / (paths[candidate] + 1)).c_str());
            V1DeviceStore boot;
            TEST_ASSERT_TRUE(boot.begin(&primary));
            assertCheckedSizeCatalog(boot);
            TEST_ASSERT_TRUE(boot.setDeviceName("AA:BB:CC:DD:EE:FF", "Later").committed());
            fs::mock_reset_fs_open_state();
            V1DeviceStore reboot;
            TEST_ASSERT_TRUE(reboot.begin(&primary));
            assertCheckedSizeCatalog(reboot, "Later");
        }
    }
}

void test_checked_empty_or_oversized_rollback_remains_invalid() {
    fs::FS filesystem(g_tempRoot);
    for (const std::string& invalid : {std::string(), std::string(1025, ' ')}) {
        writeFileFromBytes(filesystem, "/v1devices.json.prev", invalid);
        JsonDocument doc;
        TEST_ASSERT_EQUAL_INT(JsonRollbackLoadResult::Invalid,
            loadJsonDocumentWithRollback(filesystem, "/v1devices.json", 1024, doc));
        TEST_ASSERT_EQUAL_INT(JsonRollbackLoadResult::Invalid,
            loadDeviceStoreRollbackDocument(filesystem, 1024, doc));
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_stale_valid_stage_cannot_acknowledge_a_different_catalog);
    RUN_TEST(test_corrupt_generation_cannot_exhaust_a_valid_mirror);
    RUN_TEST(test_cached_live_size_keeps_current_primary_secondary_and_rollback_authority);
    RUN_TEST(test_cached_rollback_size_recovers_missing_empty_syntax_crc_and_semantic_live);
    RUN_TEST(test_unknown_catalog_metadata_blocks_mirror_promotion_until_retry);
    RUN_TEST(test_cached_live_size_generation_probe_advances_past_both_durable_copies);
    RUN_TEST(test_checked_empty_or_oversized_rollback_remains_invalid);
    RUN_TEST(test_cached_legacy_size_preserves_address_name_and_default_profile_through_migration);
    RUN_TEST(test_unreadable_semantic_rollback_blocks_stale_mirror_then_recovers);
    RUN_TEST(test_unreadable_legacy_catalog_or_maps_defer_migration_without_defaults);
    RUN_TEST(test_promotion_uses_metadata_and_restores_unreadable_live_on_failed_rename);
    RUN_TEST(test_unknown_path_metadata_is_not_absence_or_cleanup_success);
    RUN_TEST(test_catalog_recovery_retries_memory_failure_with_backoff_and_keeps_newer_mirror);
    RUN_TEST(test_live_catalog_open_failure_preserves_newer_than_rollback);
    RUN_TEST(test_live_catalog_open_failure_preserves_newer_than_mirror);
    RUN_TEST(test_readable_live_catalog_wins_over_stale_rollback);
    RUN_TEST(test_readable_live_catalog_wins_over_stale_mirror);
    RUN_TEST(test_applied_in_the_box_snapshot_survives_unrelated_edits_reload_and_failed_replace);
    RUN_TEST(test_v4_device_catalog_defaults_app_actions_off_and_v5_rejects_bad_policy);
    RUN_TEST(test_new_device_survives_cross_boot_capacity_for_every_insertion_path);
    RUN_TEST(test_recency_survives_successive_boots_and_existing_device_metadata_edits);
    RUN_TEST(test_device_name_rejects_non_roundtrippable_bytes_without_mutation);
    RUN_TEST(test_device_recency_survives_mirror_recovery_and_millis_wrap);
    RUN_TEST(test_deleted_last_legacy_device_stays_deleted_after_reload);
    RUN_TEST(test_legacy_name_truncates_only_at_utf8_boundary_and_reboots_readably);
    RUN_TEST(test_invalid_legacy_name_aborts_whole_migration_without_partial_catalog);
    RUN_TEST(test_failed_legacy_catalog_persist_is_unavailable_until_clean_retry);
    RUN_TEST(test_empty_legacy_v1_catalog_overrides_legacy_text_import);
    RUN_TEST(test_newer_empty_littlefs_catalog_overrides_stale_sd_and_legacy_text);
    RUN_TEST(test_missing_and_invalid_catalogs_still_import_legacy_text);
    RUN_TEST(test_empty_rollback_catalog_remains_authoritative);
    RUN_TEST(test_bootstrap_distinguishes_history_from_actual_degraded_connection);
    RUN_TEST(test_delete_preserves_other_devices_and_actual_rediscovery_uses_defaults);
    RUN_TEST(test_both_boot_paths_use_catalog_bootstrap_and_connection_still_discovers);
    RUN_TEST(test_touch_defers_device_write_until_flush_and_reloads_saved_record);
    RUN_TEST(test_drive_save_clears_pending_only_after_committed_completion);
    RUN_TEST(test_drive_save_preserves_newer_touch_until_next_commit);
    RUN_TEST(test_drive_save_preserves_newer_snapshot_until_next_commit);
    RUN_TEST(test_drive_save_paces_onboard_mirror_but_keeps_sd_bulk_write);
    RUN_TEST(test_drive_save_paces_onboard_primary_when_sd_is_absent);
    RUN_TEST(test_failed_drive_save_preserves_pending_edit_and_committed_catalog);
    RUN_TEST(test_drive_save_partial_commit_preserves_mirror_retry);
    RUN_TEST(test_failed_deferred_promotion_preserves_live_store_and_retry_succeeds);
    RUN_TEST(test_load_uses_valid_rollback_when_live_store_is_invalid);
    RUN_TEST(test_begin_migrates_device_store_from_secondary_filesystem);
    RUN_TEST(test_short_device_store_write_fails_and_preserves_committed_catalog);
    RUN_TEST(test_short_device_store_readback_fails_and_preserves_committed_catalog);
    RUN_TEST(test_newer_fallback_device_edit_wins_when_stale_sd_returns);
    RUN_TEST(test_valid_secondary_repairs_corrupt_primary_device_store);
    RUN_TEST(test_equal_generation_device_conflict_converges_to_fallback_copy);
    RUN_TEST(test_legacy_v1_device_store_is_loaded_and_upgraded_with_integrity_metadata);
    RUN_TEST(test_detector_snapshot_round_trips_with_partial_field_validity);
    RUN_TEST(test_worst_case_complete_sweep_catalog_round_trips_within_bounded_store);
    RUN_TEST(test_null_sweep_section_slots_persist_without_losing_declared_selector_topology);
    RUN_TEST(test_malformed_claimed_complete_sweep_snapshot_is_not_serialized);
    RUN_TEST(test_invalid_claimed_scalar_snapshot_fields_are_rejected_before_staging);
    RUN_TEST(test_checksum_valid_semantic_snapshot_corruption_is_not_downgraded_to_absent);
    RUN_TEST(test_semantically_invalid_primary_snapshot_recovers_from_valid_mirror);
    RUN_TEST(test_unreadable_catalog_blocks_every_read_derived_mutation_and_preserves_bytes);
    RUN_TEST(test_present_store_markers_are_exact_and_semantic_rollback_preserves_capture);
    RUN_TEST(test_current_store_rejects_duplicate_addresses_and_uses_valid_mirror);
    RUN_TEST(test_current_store_rejects_unknown_root_or_device_keys_and_uses_valid_mirror);
    RUN_TEST(test_current_store_rejects_more_than_supported_device_count_before_copying);
    RUN_TEST(test_generation_exhaustion_never_promotes_zero_or_overwrites_valid_copies);
    RUN_TEST(test_all_canonical_mode_glyphs_round_trip_in_persisted_snapshot);
    RUN_TEST(test_device_store_crc_streams_without_bulk_allocations);
    RUN_TEST(test_device_store_psram_exhaustion_preserves_live_catalog_and_retries);
    RUN_TEST(test_device_store_boot_oom_does_not_import_legacy_or_clobber_catalog);
    RUN_TEST(test_unavailable_live_address_cannot_overwrite_prior_detector_snapshot);
    RUN_TEST(test_default_profile_lookup_distinguishes_no_override_from_unavailable);
    RUN_TEST(test_v2_device_catalog_upgrades_without_inventing_a_snapshot);
    RUN_TEST(test_corrupt_newer_v2_catalog_is_rejected_and_recovered_from_valid_mirror);
    RUN_TEST(test_semantic_crc_failure_recovers_same_filesystem_rollback);
    RUN_TEST(test_failed_recovery_promotion_preserves_only_valid_rollback);
    RUN_TEST(test_both_startup_repairs_unwritable_preserve_newer_secondary);
    RUN_TEST(test_both_startup_repairs_unwritable_preserve_equal_generation_offline_edit);
    RUN_TEST(test_both_startup_repairs_unwritable_preserve_newer_primary);
    RUN_TEST(test_writable_startup_repairs_preserve_newer_secondary);
    RUN_TEST(test_failed_primary_repair_remains_pending_after_secondary_succeeds);
    RUN_TEST(test_secondary_device_store_failure_is_reported_and_retried);
    RUN_TEST(test_short_secondary_device_store_write_is_reported_and_retried);
    return UNITY_END();
}
