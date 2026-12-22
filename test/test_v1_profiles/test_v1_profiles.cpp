#include <unity.h>

#include <cstring>
#include <filesystem>
#include <random>
#include <functional>
#include <fstream>
#include <map>
#include <string>

#include <ArduinoJson.h>

#include "../mocks/Arduino.h"
#include "../mocks/Preferences.h"
#include "../mocks/nvs.h"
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

#include "../../src/v1_profiles.cpp"
#include "../../src/modules/wifi/wifi_v1_profile_api_service.cpp"
#include "../../src/backup_payload_builder.cpp"
#include "../../src/psram_freertos_alloc.cpp"
#include "../../src/settings.cpp"
#include "../../src/settings_nvs.cpp"
#include "../../src/settings_backup.cpp"
#include "../../src/settings_backup_doc.cpp"
#include "../../src/settings_restore.cpp"

#ifndef ARDUINO
SerialClass Serial;
#endif

unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

namespace {

std::filesystem::path g_tempRoot;
int g_tempRootIndex = 0;

std::filesystem::path nextTempRoot() {
    // Concurrent native and sanitizer runs must never clean each other's files.
    static const auto runId = std::to_string(std::random_device{}());
    return std::filesystem::temp_directory_path() /
           ("v1_profiles_" + runId + "_" + std::to_string(++g_tempRootIndex));
}

std::string readFileToString(fs::FS& fs, const char* path) {
    File file = fs.open(path, FILE_READ);
    if (!file) {
        return {};
    }

    std::string output;
    while (file.available()) {
        output.push_back(static_cast<char>(file.read()));
    }
    file.close();
    return output;
}

void writeFileFromString(fs::FS& fs, const char* path, const char* contents) {
    File file = fs.open(path, FILE_WRITE);
    TEST_ASSERT_TRUE(file);
    TEST_ASSERT_EQUAL_UINT(std::strlen(contents), file.print(contents));
    file.close();
}

std::map<std::string, std::string> filesSnapshot() {
    std::map<std::string, std::string> result;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(g_tempRoot)) {
        if (!entry.is_regular_file()) continue;
        std::ifstream file(entry.path(), std::ios::binary);
        result[entry.path().lexically_relative(g_tempRoot).string()] =
            std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    return result;
}

size_t countFilesInProfileDir(const char* suffix = nullptr) {
    const std::filesystem::path profileDir = g_tempRoot / "v1profiles";
    if (!std::filesystem::exists(profileDir)) {
        return 0;
    }

    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(profileDir)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string filename = entry.path().filename().string();
        if (suffix != nullptr) {
            const std::string wantedSuffix(suffix);
            if (filename.size() < wantedSuffix.size() ||
                filename.compare(filename.size() - wantedSuffix.size(),
                                 wantedSuffix.size(),
                                 wantedSuffix) != 0) {
                continue;
            }
        }
        ++count;
    }
    return count;
}

V1Profile makeProfile(const String& name,
                      uint8_t baseByte,
                      const String& description = "profile") {
    V1Profile profile(name);
    profile.description = description;
    profile.displayOn = true;
    profile.mainVolume = 6;
    profile.mutedVolume = 2;
    for (int i = 0; i < 6; ++i) {
        profile.settings.bytes[i] = static_cast<uint8_t>(baseByte + i);
    }
    return profile;
}

}  // namespace

void setUp() {
    mockMillis = 1000;
    mockMicros = 1000000;
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_write_budget();
    fs::mock_reset_fs_open_state();
    StorageDirectoryTest::reset();
    mock_reset_semaphore_state();
    mock_reset_heap_caps();
    mockStringCopyAssignmentsBeforeFailure = -1;
    g_tempRoot = nextTempRoot();
    std::filesystem::remove_all(g_tempRoot);
    std::filesystem::create_directories(g_tempRoot);
}

namespace {
struct SaveApiContext {
    V1ProfileManager& profiles;
    int backups = 0;
    int failMetadataCopyAfter = -1;
};

WifiV1ProfileApiService::Runtime realSaveRuntime(SaveApiContext& ctx) {
    WifiV1ProfileApiService::Runtime runtime{};
    runtime.parseSettingsJson = [](const JsonObject& source, uint8_t bytes[6], void* context) {
        auto& state = *static_cast<SaveApiContext*>(context);
        V1UserSettings settings;
        if (!state.profiles.jsonToSettings(source, settings)) return false;
        memcpy(bytes, settings.bytes, 6);
        // This is the last boundary before the actual metadata-copy adapter.
        mockStringCopyAssignmentsBeforeFailure = state.failMetadataCopyAfter;
        return true;
    };
    runtime.parseSettingsJsonCtx = &ctx;
    runtime.saveProfile = WifiV1ProfileApiService::saveProfile;
    runtime.saveProfileCtx = &ctx.profiles;
    runtime.loadProfileJsonResult = [](const String& name, String& json, void* arg) {
        using CatalogStatus = WifiV1ProfileApiService::CatalogStatus;
        auto& profiles = *static_cast<V1ProfileManager*>(arg);
        V1Profile profile;
        uint64_t editRevision = 0;
        const auto loaded = profiles.loadProfileResult(name, profile, 0, &editRevision);
        return loaded.success() && profiles.profileToJson(profile, json, &editRevision)
                   ? CatalogStatus::Success
                   : CatalogStatus::IoError;
    };
    runtime.loadProfileJsonResultCtx = &ctx.profiles;
    runtime.backupToSd = [](void* context) { ++static_cast<SaveApiContext*>(context)->backups; };
    runtime.backupToSdCtx = &ctx;
    return runtime;
}

void callRealSave(WebServer& server, SaveApiContext& context, const V1Profile& profile, bool createOnly,
                  const char* editRevision = nullptr) {
    JsonDocument doc;
    doc["name"] = profile.name;
    doc["description"] = profile.description;
    doc["createOnly"] = createOnly;
    if (editRevision) doc["editRevision"] = editRevision;
    appendV1DetectorConfiguration(doc["detector"].to<JsonObject>(), profile.detector);
    appendV1InTheBoxSettings(doc["inTheBox"].to<JsonObject>(), profile.inTheBox);
    JsonArray bytes = doc["settings"]["bytes"].to<JsonArray>();
    for (uint8_t value : profile.settings.bytes) bytes.add(value);
    std::string request;
    serializeJson(doc, request);
    WifiV1ProfileApiService::handleApiProfileSaveBody(
        server, realSaveRuntime(context), reinterpret_cast<const uint8_t*>(request.data()), request.size(),
        nullptr, nullptr);
    mockStringCopyAssignmentsBeforeFailure = -1;
}

String responseEditRevision(const WebServer& server) {
    JsonDocument body;
    TEST_ASSERT_FALSE(deserializeJson(body, server.lastBody.c_str(), server.lastBody.length()));
    const JsonString revision = body["editRevision"].as<JsonString>();
    TEST_ASSERT_NOT_NULL(revision.c_str());
    TEST_ASSERT_EQUAL_UINT(16u, revision.size());
    return String(revision.c_str());
}

String readProfileEditRevision(SaveApiContext& context) {
    constexpr char query[] = "name=Road";
    WebServer server;
    WifiV1ProfileApiService::handleApiProfileGetQuery(
        server, realSaveRuntime(context), reinterpret_cast<const uint8_t*>(query), sizeof(query) - 1);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    return responseEditRevision(server);
}

void assertProfileChanged(const WebServer& server) {
    TEST_ASSERT_EQUAL_INT(409, server.lastStatusCode);
    JsonDocument body;
    TEST_ASSERT_FALSE(deserializeJson(body, server.lastBody.c_str(), server.lastBody.length()));
    TEST_ASSERT_EQUAL_STRING("profile_changed", body["code"].as<const char*>());
}
}

void test_profile_result_constructors_default_to_no_failure_reason() {
    const ProfileSaveResult results[] = {
        ProfileSaveResult(), ProfileSaveResult(false), ProfileSaveResult(true),
        ProfileSaveResult(false, "busy"), ProfileSaveResult(true, ""),
        ProfileSaveResult(ProfileStorageStatus::Busy, "unavailable"),
        ProfileSaveResult(ProfileStorageStatus::Success)
    };
    for (const auto& result : results) TEST_ASSERT_EQUAL(ProfileFailureReason::None, result.reason);
    TEST_ASSERT_EQUAL(ProfileFailureReason::None, ProfileOperationResult{}.reason);
}

void test_real_save_handler_adapter_store_preserve_create_edit_and_conflicts() {
    fs::FS fs(g_tempRoot, fs::MockNameSemantics::ByteSensitive);
    StorageManager storage;
    storage.setFilesystem(&fs, true);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(storage));
    SaveApiContext context{manager};
    const V1Profile original = makeProfile("Road", 10, "original");
    const V1Profile replacement = makeProfile("Road", 30, "replacement");
    WebServer server;
    callRealSave(server, context, original, true);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_STRING(readProfileEditRevision(context).c_str(), responseEditRevision(server).c_str());
    JsonDocument success;
    TEST_ASSERT_FALSE(deserializeJson(success, server.lastBody.c_str(), server.lastBody.length()));
    TEST_ASSERT_TRUE(success["success"].as<bool>());
    TEST_ASSERT_EQUAL_INT(1, context.backups);
    auto before = filesSnapshot();
    callRealSave(server, context, replacement, true);
    TEST_ASSERT_EQUAL_INT(409, server.lastStatusCode);
    TEST_ASSERT_TRUE(before == filesSnapshot());
    callRealSave(server, context, makeProfile("road", 40, "alias"), true);
    TEST_ASSERT_EQUAL_INT(409, server.lastStatusCode);
    TEST_ASSERT_TRUE(before == filesSnapshot());
    TEST_ASSERT_EQUAL_INT(1, context.backups);

    mock_queue_semaphore_take_result(pdFALSE);
    callRealSave(server, context, replacement, false);
    TEST_ASSERT_EQUAL_INT(409, server.lastStatusCode);
    TEST_ASSERT_TRUE(before == filesSnapshot());
    TEST_ASSERT_EQUAL_INT(1, context.backups);

    callRealSave(server, context, replacement, false);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(2, context.backups);
    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("replacement", loaded.description.c_str());
    TEST_ASSERT_EQUAL_MEMORY(replacement.settings.bytes, loaded.settings.bytes, 6);

    for (size_t index = 1; index < V1_PROFILE_CATALOG_MAX_COUNT; ++index) {
        TEST_ASSERT_TRUE(manager.saveProfile(makeProfile(String("P") + String(index), 10)).success);
    }
    before = filesSnapshot();
    const auto directFull = manager.saveProfile(makeProfile("Extra", 10), true);
    TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, directFull.status);
    TEST_ASSERT_EQUAL(ProfileFailureReason::CatalogFull, directFull.reason);
    callRealSave(server, context, makeProfile("Extra", 10), true);
    TEST_ASSERT_EQUAL_INT(409, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(2, context.backups);
    TEST_ASSERT_TRUE(before == filesSnapshot());
}

void test_guarded_http_edit_preserves_newer_and_recreated_profiles() {
    fs::FS primary(g_tempRoot / "primary");
    fs::FS secondary(g_tempRoot / "secondary");
    std::filesystem::create_directories(g_tempRoot / "primary");
    std::filesystem::create_directories(g_tempRoot / "secondary");
    StorageManager storage;
    storage.setFilesystem(&primary, true);
    storage.setLittleFS(&secondary);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(storage));
    SaveApiContext context{manager};
    WebServer server;
    const V1Profile original = makeProfile("Road", 10, "original");
    const V1Profile newer = makeProfile("Road", 20, "newer");
    const V1Profile staleDraft = makeProfile("Road", 10, "stale description-only draft");
    const V1Profile recreated = makeProfile("Road", 30, "recreated");

    callRealSave(server, context, original, true);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    const String initialRevision = readProfileEditRevision(context);
    TEST_ASSERT_EQUAL_STRING(initialRevision.c_str(), responseEditRevision(server).c_str());

    callRealSave(server, context, staleDraft, true, initialRevision.c_str());
    TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    for (const char* invalid : {"0123", "0123456789ABCDEf", "0123456789abcdeg"}) {
        callRealSave(server, context, staleDraft, false, invalid);
        TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    }
    TEST_ASSERT_EQUAL_INT(1, context.backups);

    callRealSave(server, context, newer, false, initialRevision.c_str());
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    const String newerRevision = responseEditRevision(server);
    TEST_ASSERT_TRUE(newerRevision != initialRevision);
    TEST_ASSERT_EQUAL_STRING(newerRevision.c_str(), readProfileEditRevision(context).c_str());
    const auto newerFiles = filesSnapshot();
    callRealSave(server, context, staleDraft, false, initialRevision.c_str());
    assertProfileChanged(server);
    TEST_ASSERT_EQUAL_INT(2, context.backups);
    TEST_ASSERT_TRUE(newerFiles == filesSnapshot());

    mock_preferences::reset();
    mock_nvs::reset();
    SettingsManager settings(storage, manager);
    settings.load();
    TEST_ASSERT_TRUE(settings.deleteProfileAndReferences("Road").success());
    const auto deletedFiles = filesSnapshot();
    callRealSave(server, context, staleDraft, false, newerRevision.c_str());
    assertProfileChanged(server);
    TEST_ASSERT_EQUAL_INT(2, context.backups);
    TEST_ASSERT_TRUE(deletedFiles == filesSnapshot());

    callRealSave(server, context, recreated, true);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    const String recreatedRevision = responseEditRevision(server);
    TEST_ASSERT_TRUE(recreatedRevision != newerRevision);
    const auto recreatedFiles = filesSnapshot();
    callRealSave(server, context, staleDraft, false, newerRevision.c_str());
    assertProfileChanged(server);
    TEST_ASSERT_EQUAL_INT(3, context.backups);
    TEST_ASSERT_TRUE(recreatedFiles == filesSnapshot());

    V1ProfileManager reopened;
    TEST_ASSERT_TRUE(reopened.begin(storage));
    SaveApiContext reopenedContext{reopened};
    V1Profile observed;
    TEST_ASSERT_TRUE(reopened.loadProfile("Road", observed));
    TEST_ASSERT_EQUAL_MEMORY(recreated.settings.bytes, observed.settings.bytes, sizeof(observed.settings.bytes));
    TEST_ASSERT_EQUAL_STRING("recreated", observed.description.c_str());
    TEST_ASSERT_EQUAL_STRING(recreatedRevision.c_str(), readProfileEditRevision(reopenedContext).c_str());

    observed.description = "fresh edit";
    callRealSave(server, reopenedContext, observed, false, recreatedRevision.c_str());
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    const String freshRevision = responseEditRevision(server);
    TEST_ASSERT_TRUE(freshRevision != recreatedRevision);
    TEST_ASSERT_EQUAL_STRING(freshRevision.c_str(), readProfileEditRevision(reopenedContext).c_str());
    TEST_ASSERT_EQUAL_INT(1, reopenedContext.backups);
    TEST_ASSERT_TRUE(reopened.loadProfile("Road", observed));
    TEST_ASSERT_EQUAL_MEMORY(recreated.settings.bytes, observed.settings.bytes, sizeof(observed.settings.bytes));
    TEST_ASSERT_EQUAL_STRING("fresh edit", observed.description.c_str());
    const std::string storedPayload = readFileToString(primary, "/v1profiles/Road.json");
    TEST_ASSERT_TRUE(storedPayload.find("editRevision") == std::string::npos);
    mock_preferences::reset();
    mock_nvs::reset();
}

void test_guarded_http_edit_rejects_different_payload_at_equal_generation() {
    std::filesystem::create_directories(g_tempRoot / "original");
    std::filesystem::create_directories(g_tempRoot / "replacement");
    fs::FS original(g_tempRoot / "original");
    fs::FS replacement(g_tempRoot / "replacement");
    V1ProfileManager originalOwner;
    V1ProfileManager replacementOwner;
    TEST_ASSERT_TRUE(originalOwner.begin(&original));
    TEST_ASSERT_TRUE(replacementOwner.begin(&replacement));
    SaveApiContext originalContext{originalOwner};
    SaveApiContext replacementContext{replacementOwner};
    WebServer server;
    callRealSave(server, originalContext, makeProfile("Road", 10, "old card"), true);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    const String staleRevision = readProfileEditRevision(originalContext);
    callRealSave(server, replacementContext, makeProfile("Road", 30, "replacement card"), true);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    const String replacementRevision = readProfileEditRevision(replacementContext);
    TEST_ASSERT_EQUAL_STRING_LEN(staleRevision.c_str(), replacementRevision.c_str(), 8u);
    TEST_ASSERT_TRUE(staleRevision != replacementRevision);
    const auto beforeRejectedEdit = filesSnapshot();
    callRealSave(server, replacementContext, makeProfile("Road", 10, "stale edit"), false, staleRevision.c_str());
    assertProfileChanged(server);
    TEST_ASSERT_EQUAL_INT(1, replacementContext.backups);
    TEST_ASSERT_TRUE(beforeRejectedEdit == filesSnapshot());
}

void test_corrupt_catalog_alias_is_not_a_save_conflict_through_real_adapter() {
    fs::FS fs(g_tempRoot, fs::MockNameSemantics::ByteSensitive);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10)).success);
    writeFileFromString(fs, "/v1profiles/road.json", readFileToString(fs, "/v1profiles/Road.json").c_str());
    const auto before = filesSnapshot();
    const auto listed = manager.listProfilesResult();
    TEST_ASSERT_EQUAL(ProfileStorageStatus::Corrupt, listed.status);
    TEST_ASSERT_EQUAL(ProfileFailureReason::None, listed.reason);
    const auto saved = manager.saveProfile(makeProfile("Fresh", 20), true);
    TEST_ASSERT_EQUAL(ProfileStorageStatus::Corrupt, saved.status);
    TEST_ASSERT_EQUAL(ProfileFailureReason::None, saved.reason);
    SaveApiContext context{manager};
    WebServer server;
    callRealSave(server, context, makeProfile("Fresh", 20), true);
    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, context.backups);
    TEST_ASSERT_TRUE(before == filesSnapshot());
}

void test_real_save_adapter_metadata_failure_never_enters_store_or_requests_backup() {
    fs::FS fs(g_tempRoot);
    StorageManager storage;
    storage.setFilesystem(&fs, true);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(storage));
    SaveApiContext context{manager};
    const auto before = filesSnapshot();
    for (int failedCopy : {0, 1}) {
        context.failMetadataCopyAfter = failedCopy;
        const auto storageAdmissions = g_mock_semaphore_state.takeCalls;
        WebServer server;
        callRealSave(server, context, makeProfile("Road", 20, "description"), true);
        TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
        TEST_ASSERT_EQUAL_STRING("{\"error\":\"Profile metadata memory unavailable\",\"message\":\"Profile metadata memory unavailable\"}", server.lastBody.c_str());
        TEST_ASSERT_EQUAL_UINT(storageAdmissions, g_mock_semaphore_state.takeCalls);
        TEST_ASSERT_EQUAL_INT(0, context.backups);
        TEST_ASSERT_TRUE(before == filesSnapshot());
    }
    context.failMetadataCopyAfter = -1;
    WebServer server;
    callRealSave(server, context, makeProfile("Road", 20), true);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, context.backups);
}

void test_real_save_adapter_keeps_ordinary_io_failure_separate_from_conflicts() {
    V1ProfileManager unavailable;
    SaveApiContext context{unavailable};
    WebServer server;
    callRealSave(server, context, makeProfile("Road", 20), true);
    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, context.backups);
}

void test_cursor_pages_keep_grandfathered_over_limit_catalog_discoverable_and_prunable() {
    fs::FS catalogFs(g_tempRoot / "catalog");
    std::filesystem::create_directories(g_tempRoot / "catalog");
    TEST_ASSERT_TRUE(catalogFs.mkdir("/v1profiles"));
    for (int index = 11; index >= 0; --index) {
        const String name = String("P") + (index < 10 ? "0" : "") + String(index);
        const std::filesystem::path seedRoot = g_tempRoot / ("seed_" + std::to_string(index));
        std::filesystem::create_directories(seedRoot);
        fs::FS seedFs(seedRoot);
        V1ProfileManager seed;
        TEST_ASSERT_TRUE(seed.begin(&seedFs));
        TEST_ASSERT_TRUE(seed.saveProfile(makeProfile(name, static_cast<uint8_t>(index), "legacy")).success);
        writeFileFromString(catalogFs, (String("/v1profiles/") + name + ".json").c_str(),
                            readFileToString(seedFs, (String("/v1profiles/") + name + ".json").c_str()).c_str());
        writeFileFromString(catalogFs, (String("/v1profiles/") + name + ".json.meta").c_str(),
                            readFileToString(seedFs, (String("/v1profiles/") + name + ".json.meta").c_str()).c_str());
    }

    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&catalogFs));
    const ProfileListResult complete = manager.listProfilesResult();
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError),
                          static_cast<int>(complete.status));
    TEST_ASSERT_EQUAL(ProfileFailureReason::CatalogFull, complete.reason);
    TEST_ASSERT_EQUAL_UINT(0u, complete.profiles.size());
    const auto beforeOverflowSave = filesSnapshot();
    const ProfileSaveResult overflowSave = manager.saveProfile(makeProfile("New", 20), true);
    TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, overflowSave.status);
    TEST_ASSERT_EQUAL(ProfileFailureReason::CatalogFull, overflowSave.reason);
    TEST_ASSERT_TRUE(beforeOverflowSave == filesSnapshot());
    SaveApiContext context{manager};
    WebServer server;
    callRealSave(server, context, makeProfile("New", 20), true);
    TEST_ASSERT_EQUAL_INT(409, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, context.backups);
    TEST_ASSERT_TRUE(beforeOverflowSave == filesSnapshot());
    String cursor;
    size_t seen = 0;
    do {
        const ProfilePageResult page = manager.listProfilesPageResult(cursor, 3);
        TEST_ASSERT_TRUE(page.success());
        TEST_ASSERT_EQUAL_UINT(12u, page.total);
        TEST_ASSERT_GREATER_THAN(0u, page.profiles.size());
        for (const String& name : page.profiles) {
            if (cursor.length() > 0) TEST_ASSERT_TRUE(std::strcmp(name.c_str(), cursor.c_str()) > 0);
            cursor = name;
            ++seen;
        }
        if (!page.hasMore) break;
        TEST_ASSERT_EQUAL_STRING(cursor.c_str(), page.nextCursor.c_str());
    } while (seen < 20u);
    TEST_ASSERT_EQUAL_UINT(12u, seen);
    TEST_ASSERT_TRUE(manager.deleteProfileResult("P11").success());
    TEST_ASSERT_EQUAL_UINT(11u, manager.listProfilesPageResult("", 3).total);
}

void exercise_over_limit_reconciliation(bool failRead) {
    fs::FS sd(g_tempRoot / "sd_over_cap_union");
    fs::FS little(g_tempRoot / "little_over_cap_union");
    V1ProfileManager sdOnly, littleOnly;
    TEST_ASSERT_TRUE(sdOnly.begin(&sd));
    TEST_ASSERT_TRUE(littleOnly.begin(&little));
    for (int index = 0; index < 6; ++index) {
        TEST_ASSERT_TRUE(sdOnly.saveProfile(makeProfile(String("SD") + String(index),
                                                       static_cast<uint8_t>(index), "sd")).success);
        TEST_ASSERT_TRUE(littleOnly.saveProfile(makeProfile(String("LF") + String(index),
                                                           static_cast<uint8_t>(index + 10), "little")).success);
    }
    TEST_ASSERT_TRUE(sdOnly.saveProfile(makeProfile("Road", 1, "older")).success);
    TEST_ASSERT_TRUE(littleOnly.saveProfile(makeProfile("Road", 2, "newer")).success);
    TEST_ASSERT_TRUE(littleOnly.saveProfile(makeProfile("Road", 3, "newest")).success);
    TEST_ASSERT_TRUE(sdOnly.saveProfile(makeProfile("Deleted", 4)).success);
    TEST_ASSERT_TRUE(littleOnly.saveProfile(makeProfile("Deleted", 4)).success);
    TEST_ASSERT_TRUE(littleOnly.deleteProfile("Deleted"));
    const auto original = filesSnapshot();
    const std::string sdSentinel = readFileToString(sd, "/v1profiles/SD0.json");
    const std::string littleSentinel = readFileToString(little, "/v1profiles/LF0.json");

    StorageManager owner;
    owner.setFilesystem(&sd, true);
    owner.setLittleFS(&little);
    V1ProfileManager combined;
    if (failRead) fs::mock_fail_next_read_open("/v1profiles/SD5.json");
    TEST_ASSERT_EQUAL(!failRead, combined.begin(owner));
    if (failRead) {
        TEST_ASSERT_FALSE(combined.isReady());
        TEST_ASSERT_TRUE(original == filesSnapshot());
        combined.serviceRecovery(2000);
    }
    TEST_ASSERT_TRUE(combined.isReady());
    TEST_ASSERT_EQUAL_STRING(sdSentinel.c_str(), readFileToString(little, "/v1profiles/SD0.json").c_str());
    TEST_ASSERT_EQUAL_STRING(littleSentinel.c_str(), readFileToString(sd, "/v1profiles/LF0.json").c_str());
    V1Profile loaded;
    TEST_ASSERT_TRUE(combined.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_UINT8(3, loaded.settings.bytes[0]);
    TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, combined.loadProfileResult("Deleted", loaded).status);
    TEST_ASSERT_FALSE(combined.listProfilesResult().success());
    TEST_ASSERT_FALSE(combined.saveProfile(makeProfile("New", 1)).success);
    String cursor;
    size_t seen = 0;
    do {
        const ProfilePageResult page = combined.listProfilesPageResult(cursor, 3);
        TEST_ASSERT_TRUE(page.success());
        TEST_ASSERT_EQUAL_UINT(13u, page.total);
        seen += page.profiles.size();
        if (!page.hasMore) break;
        cursor = page.nextCursor;
    } while (seen < 20u);
    TEST_ASSERT_EQUAL_UINT(13u, seen);
    // Use the same durable settings/profile transaction as the maintenance
    // delete route, not an external filesystem edit, to return below the cap.
    mock_preferences::reset();
    mock_nvs::reset();
    SettingsManager settings(owner, combined);
    settings.load();
    for (const char* name : {"SD0", "SD1", "SD2"}) {
        TEST_ASSERT_TRUE(settings.deleteProfileAndReferences(name).success());
    }
    TEST_ASSERT_TRUE(combined.listProfilesResult().success());
    TEST_ASSERT_EQUAL_UINT(10u, combined.listProfilesResult().profiles.size());
    V1ProfileManager reboot;
    TEST_ASSERT_TRUE(reboot.begin(owner));
    TEST_ASSERT_EQUAL_UINT(10u, reboot.listProfilesResult().profiles.size());
    TEST_ASSERT_TRUE(reboot.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_UINT8(3, loaded.settings.bytes[0]);
    TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, reboot.loadProfileResult("Deleted", loaded).status);
    mock_preferences::reset();
    mock_nvs::reset();
}

void test_reconcile_over_limit_union_preserves_authority_and_allows_maintenance_pruning() {
    exercise_over_limit_reconciliation(false);
}
void test_over_limit_union_read_failure_still_blocks_stale_authority_until_recovery() {
    exercise_over_limit_reconciliation(true);
}

void test_retired_profile_history_does_not_block_supported_live_catalog_reconciliation() {
    // Nine retired names are the old passing boundary; ten exposed the stale
    // SD selection. Twenty-five crosses multiple repair pages; thirty-five
    // exceeds the healthy inventory and has to reach the streaming repair.
    for (const int retiredCount : {9, 10, 25, 35}) {
        const std::string suffix = std::to_string(retiredCount);
        fs::FS sd(g_tempRoot / ("sd_history_" + suffix));
        fs::FS little(g_tempRoot / ("little_history_" + suffix));

        V1ProfileManager mirrored;
        TEST_ASSERT_TRUE(mirrored.begin(&sd, &little));
        for (int index = 0; index < retiredCount; ++index) {
            const String name = String("Retired") + String(index);
            TEST_ASSERT_TRUE(mirrored.saveProfile(makeProfile(name, 40, "retired")).success);
            TEST_ASSERT_TRUE(mirrored.deleteProfileResult(name).success());
        }
        if (retiredCount == 25) {
            TEST_ASSERT_TRUE(mirrored.saveProfile(makeProfile("ZDeleted", 40, "old-sd")).success);
        }
        TEST_ASSERT_TRUE(mirrored.saveProfile(makeProfile("Road", 0xff, "old-sd")).success);
        TEST_ASSERT_EQUAL_UINT(retiredCount == 25 ? 2u : 1u, mirrored.listProfiles().size());

        V1ProfileManager offline;
        TEST_ASSERT_TRUE(offline.begin(&little));
        if (retiredCount == 25) {
            // This deletion exists only on LittleFS while SD is away. Its
            // tombstone must still beat the older live SD copy in a later page.
            TEST_ASSERT_TRUE(offline.deleteProfileResult("ZDeleted").success());
        }
        TEST_ASSERT_TRUE(offline.saveProfile(makeProfile("Road", 0xfe, "offline-new")).success);
        V1Profile loaded;
        TEST_ASSERT_TRUE(offline.loadProfile("Road", loaded));
        TEST_ASSERT_EQUAL_HEX8(0xfe, loaded.settings.bytes[0]);

        V1ProfileManager rejoined;
        TEST_ASSERT_TRUE(rejoined.begin(&sd, &little));
        TEST_ASSERT_EQUAL_STRING("", rejoined.getLastError().c_str());
        TEST_ASSERT_EQUAL_UINT(1u, rejoined.listProfiles().size());
        TEST_ASSERT_TRUE(rejoined.loadProfile("Road", loaded));
        TEST_ASSERT_EQUAL_HEX8(0xfe, loaded.settings.bytes[0]);
        TEST_ASSERT_EQUAL_STRING("offline-new", loaded.description.c_str());
        TEST_ASSERT_FALSE(sd.exists("/v1profiles/Retired0.json"));
        TEST_ASSERT_TRUE(sd.exists("/v1profiles/Retired0.json.meta"));
        if (retiredCount == 25) {
            TEST_ASSERT_FALSE(sd.exists("/v1profiles/ZDeleted.json"));
            TEST_ASSERT_TRUE(sd.exists("/v1profiles/ZDeleted.json.meta"));
        }
    }
}

void test_profile_sync_generation_exhaustion_preserves_live_profile_and_tombstone_state() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "original")).success);

    ProfileSyncState exhausted;
    exhausted.version = std::numeric_limits<uint32_t>::max();
    exhausted.deleted = false;
    TEST_ASSERT_TRUE(writeSyncState(fs, "/v1profiles/Road.json", exhausted));
    const std::string originalJson = readFileToString(fs, "/v1profiles/Road.json");
    const std::string originalMeta = readFileToString(fs, "/v1profiles/Road.json.meta");

    const ProfileSaveResult saved = manager.saveProfile(makeProfile("Road", 20, "replacement"));
    TEST_ASSERT_FALSE(saved.success);
    TEST_ASSERT_TRUE(saved.error.indexOf("generation exhausted") >= 0);
    const ProfileOperationResult deleted = manager.deleteProfileResult("Road");
    TEST_ASSERT_FALSE(deleted.success());
    TEST_ASSERT_TRUE(deleted.error.indexOf("generation exhausted") >= 0);
    TEST_ASSERT_EQUAL_STRING(originalJson.c_str(), readFileToString(fs, "/v1profiles/Road.json").c_str());
    TEST_ASSERT_EQUAL_STRING(originalMeta.c_str(), readFileToString(fs, "/v1profiles/Road.json.meta").c_str());

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("original", loaded.description.c_str());
}

void test_create_only_save_preserves_existing_profile() {
    const auto assertProfile = [](const V1Profile& expected, const V1Profile& actual) {
        TEST_ASSERT_EQUAL_STRING(expected.name.c_str(), actual.name.c_str());
        TEST_ASSERT_EQUAL_STRING(expected.description.c_str(), actual.description.c_str());
        TEST_ASSERT_EQUAL_UINT8(expected.schemaVersion, actual.schemaVersion);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(expected.settings.bytes, actual.settings.bytes, 6);
        TEST_ASSERT_TRUE(expected.detector == actual.detector);
        TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(expected.inTheBox, actual.inTheBox));
    };
    for (bool mirrored : {false, true}) {
        mock_preferences::reset();
        mock_nvs::reset();
        const auto root = g_tempRoot / (mirrored ? "mirrored" : "single");
        fs::FS primary(root / "primary");
        fs::FS secondary(root / "secondary");
        StorageManager storage;
        storage.setFilesystem(&primary, mirrored);
        storage.setLittleFS(mirrored ? &secondary : &primary);
        V1ProfileManager manager;
        TEST_ASSERT_TRUE(manager.begin(storage));
        const V1Profile unrelated = makeProfile("Other", 40, "unrelated profile");
        TEST_ASSERT_TRUE(manager.saveProfile(unrelated, true).success);

        // A client's list predates the first creator. Both later requests reach
        // the actual manager, which must check current storage, not that list.
        const ProfileListResult staleCatalog = manager.listProfilesResult();
        TEST_ASSERT_TRUE(staleCatalog.success());
        TEST_ASSERT_EQUAL_UINT(1, staleCatalog.profiles.size());
        TEST_ASSERT_EQUAL_STRING("Other", staleCatalog.profiles[0].c_str());
        V1Profile original = makeProfile("Road", 0x91, "original detector and app policy");
        original.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
        original.detector.modePolicy = V1ModePolicy::Value;
        original.detector.mode = 3;
        original.detector.displayPolicy = V1DisplayPolicy::Off;
        original.detector.volumePolicy = V1VolumePolicy::Saved;
        original.detector.mainVolume = 9;
        original.detector.mutedVolume = 0;
        original.detector.volumeFeedback = V1VolumeFeedbackPolicy::Always;
        original.detector.volumeDisconnect = V1VolumeDisconnectPolicy::RestoreSaved;
        original.detector.bluetoothLedPolicy = V1BluetoothLedPolicy::On;
        original.detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
        const std::array<V1CustomFrequencyDefinition, 2> originalDefinitions{{
            {0, 24050, 24150}, {1, 0, 0}}};
        TEST_ASSERT_TRUE(original.detector.customFrequencyDefinitions.assign(originalDefinitions));
        original.inTheBox.bands[2] = {true, true};
        original.inTheBox.boxes[2] = {true, 23900, 23900};
        original.inTheBox.boxes[4].enabled = false;
        TEST_ASSERT_TRUE(manager.saveProfile(original, true).success);

        SettingsManager settings(storage, manager);
        settings.load();
        auto& seeded = settings.mutableSettings();
        seeded.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
        seeded.autoPushEnabled = true;
        seeded.activeSlot = 2;
        seeded.slot0_default.profileName = "Road";
        seeded.slot1_highway.profileName = "Other";
        seeded.slot2_comfort.profileName = "Road";
        seeded.slot2AlertPersist = 4;
        seeded.slot2PriorityArrow = true;
        TEST_ASSERT_TRUE(settings.save());

        V1Profile replacement = makeProfile("Road", 0xA1, "later create must not replace");
        replacement.detector.modePolicy = V1ModePolicy::Value;
        replacement.detector.mode = 2;
        replacement.detector.displayPolicy = V1DisplayPolicy::On;
        replacement.detector.volumePolicy = V1VolumePolicy::Temporary;
        replacement.detector.mainVolume = 2;
        replacement.detector.mutedVolume = 1;
        replacement.detector.volumeDisconnect = V1VolumeDisconnectPolicy::KeepCurrent;
        replacement.detector.bluetoothLedPolicy = V1BluetoothLedPolicy::Off;
        replacement.detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
        const std::array<V1CustomFrequencyDefinition, 2> replacementDefinitions{{
            {0, 24060, 24160}, {1, 33000, 33500}}};
        TEST_ASSERT_TRUE(replacement.detector.customFrequencyDefinitions.assign(replacementDefinitions));
        replacement.inTheBox.bands[3] = {true, false};

        const auto filesBefore = filesSnapshot();
        const auto nvsBefore = mock_preferences::store();
        const uint32_t catalogBefore = manager.catalogRevision();
        const auto assertSettingsUnchanged = [&] {
            const auto& current = mock_preferences::store();
            TEST_ASSERT_EQUAL_UINT(nvsBefore.size(), current.size());
            for (const auto& ns : nvsBefore) {
                TEST_ASSERT_TRUE(current.count(ns.first) == 1);
                const auto& entries = current.at(ns.first);
                TEST_ASSERT_EQUAL_UINT(ns.second.size(), entries.size());
                for (const auto& entry : ns.second) {
                    TEST_ASSERT_TRUE(entries.count(entry.first) == 1);
                    TEST_ASSERT_EQUAL(entry.second.type, entries.at(entry.first).type);
                    TEST_ASSERT_TRUE(entry.second.value == entries.at(entry.first).value);
                }
            }
        };
        const ProfileSaveResult duplicate = manager.saveProfile(replacement, true);
        TEST_ASSERT_FALSE(duplicate.success);
        TEST_ASSERT_EQUAL(ProfileStorageStatus::InvalidName, duplicate.status);
        TEST_ASSERT_EQUAL(ProfileFailureReason::AlreadyExists, duplicate.reason);
        TEST_ASSERT_EQUAL_STRING("Profile already exists", duplicate.error.c_str());
        TEST_ASSERT_EQUAL_UINT32(catalogBefore, manager.catalogRevision());
        TEST_ASSERT_TRUE(filesBefore == filesSnapshot()); // Payloads, metadata, mirrors and settings backup.
        assertSettingsUnchanged();

        // Fresh owners read persisted assignments and resolve the active slot to
        // the complete original profile, rather than reusing an in-memory copy.
        V1ProfileManager reloaded;
        TEST_ASSERT_TRUE(reloaded.begin(storage));
        SettingsManager reloadedSettings(storage, reloaded);
        reloadedSettings.load();
        TEST_ASSERT_FALSE(reloadedSettings.recoveryPending());
        const V1Settings& persisted = reloadedSettings.get();
        TEST_ASSERT_TRUE(persisted.autoPushEnabled);
        TEST_ASSERT_EQUAL_INT(2, persisted.activeSlot);
        TEST_ASSERT_EQUAL_STRING("Road", persisted.slot0_default.profileName.c_str());
        TEST_ASSERT_EQUAL_STRING("Other", persisted.slot1_highway.profileName.c_str());
        TEST_ASSERT_EQUAL_STRING("Road", persisted.slot2_comfort.profileName.c_str());
        TEST_ASSERT_EQUAL_UINT8(4, persisted.slot2AlertPersist);
        TEST_ASSERT_TRUE(persisted.slot2PriorityArrow);
        const String assignedName = persisted.autoPushSlotView(persisted.activeSlot).config.profileName;
        V1Profile loaded;
        TEST_ASSERT_TRUE(reloaded.loadProfile(assignedName, loaded));
        assertProfile(original, loaded);
        TEST_ASSERT_TRUE(reloaded.loadProfile("Other", loaded));
        assertProfile(unrelated, loaded);
        TEST_ASSERT_TRUE(filesBefore == filesSnapshot());
        assertSettingsUnchanged();

        // Both configured storage copies independently retain usable content.
        if (mirrored) {
            V1ProfileManager mirrorOnly;
            TEST_ASSERT_TRUE(mirrorOnly.begin(&secondary));
            TEST_ASSERT_TRUE(mirrorOnly.loadProfile(assignedName, loaded));
            assertProfile(original, loaded);
            TEST_ASSERT_TRUE(filesBefore == filesSnapshot());
        }

        V1Profile created = replacement;
        created.name = "New";
        TEST_ASSERT_TRUE(reloaded.saveProfile(created, true).success);
        TEST_ASSERT_TRUE(reloaded.loadProfile("New", loaded));
        assertProfile(created, loaded);
        TEST_ASSERT_TRUE(reloaded.loadProfile(assignedName, loaded));
        assertProfile(original, loaded);
        const auto afterCreate = filesSnapshot();
        for (const auto& file : filesBefore) {
            TEST_ASSERT_TRUE(afterCreate.count(file.first) == 1);
            TEST_ASSERT_TRUE(file.second == afterCreate.at(file.first));
        }
        assertSettingsUnchanged();

        // Explicit Edit still replaces this profile; its references keep the
        // same name and resolve to the deliberate replacement after reload.
        TEST_ASSERT_TRUE(reloaded.saveProfile(replacement, false).success);
        V1ProfileManager afterEdit;
        TEST_ASSERT_TRUE(afterEdit.begin(storage));
        SettingsManager settingsAfterEdit(storage, afterEdit);
        settingsAfterEdit.load();
        const auto& editedSettings = settingsAfterEdit.get();
        const String editedName = editedSettings.autoPushSlotView(editedSettings.activeSlot).config.profileName;
        TEST_ASSERT_EQUAL_STRING("Road", editedName.c_str());
        TEST_ASSERT_TRUE(afterEdit.loadProfile(editedName, loaded));
        assertProfile(replacement, loaded);
        TEST_ASSERT_TRUE(afterEdit.loadProfile("New", loaded));
        assertProfile(created, loaded);
        TEST_ASSERT_TRUE(afterEdit.loadProfile("Other", loaded));
        assertProfile(unrelated, loaded);
        assertSettingsUnchanged();
    }
}

void test_profile_reconcile_generation_exhaustion_does_not_choose_or_overwrite_either_copy() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd_max_generation";
    const std::filesystem::path littleRoot = g_tempRoot / "little_max_generation";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    V1ProfileManager sdOnly;
    V1ProfileManager littleOnly;
    TEST_ASSERT_TRUE(sdOnly.begin(&sd));
    TEST_ASSERT_TRUE(littleOnly.begin(&little));
    TEST_ASSERT_TRUE(sdOnly.saveProfile(makeProfile("Road", 10, "sd-copy")).success);
    TEST_ASSERT_TRUE(littleOnly.saveProfile(makeProfile("Road", 20, "little-copy")).success);
    ProfileSyncState exhausted;
    exhausted.version = std::numeric_limits<uint32_t>::max();
    exhausted.deleted = false;
    TEST_ASSERT_TRUE(writeSyncState(sd, "/v1profiles/Road.json", exhausted));
    TEST_ASSERT_TRUE(writeSyncState(little, "/v1profiles/Road.json", exhausted));
    const std::string sdJson = readFileToString(sd, "/v1profiles/Road.json");
    const std::string sdMeta = readFileToString(sd, "/v1profiles/Road.json.meta");
    const std::string littleJson = readFileToString(little, "/v1profiles/Road.json");
    const std::string littleMeta = readFileToString(little, "/v1profiles/Road.json.meta");

    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    V1ProfileManager combined;
    TEST_ASSERT_FALSE(combined.begin(storage));
    TEST_ASSERT_FALSE(combined.isReady());
    TEST_ASSERT_EQUAL_STRING(sdJson.c_str(), readFileToString(sd, "/v1profiles/Road.json").c_str());
    TEST_ASSERT_EQUAL_STRING(sdMeta.c_str(), readFileToString(sd, "/v1profiles/Road.json.meta").c_str());
    TEST_ASSERT_EQUAL_STRING(littleJson.c_str(), readFileToString(little, "/v1profiles/Road.json").c_str());
    TEST_ASSERT_EQUAL_STRING(littleMeta.c_str(), readFileToString(little, "/v1profiles/Road.json.meta").c_str());
}

void test_interrupted_save_recovery_uses_bounded_scans_and_never_replaces_live_profile() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager seed;
    TEST_ASSERT_TRUE(seed.begin(&fs));
    TEST_ASSERT_TRUE(seed.saveProfile(makeProfile("Road", 10, "live")).success);
    const std::string liveJson = readFileToString(fs, "/v1profiles/Road.json");
    writeFileFromString(fs, "/v1profiles/Road.json.bak", "stale-backup");
    for (int index = 0; index < 64; ++index) {
        const String path = String("/v1profiles/T") + String(index) + ".json.tmp";
        writeFileFromString(fs, path.c_str(), "partial");
    }

    V1ProfileManager recovered;
    TEST_ASSERT_TRUE(recovered.begin(&fs));
    TEST_ASSERT_EQUAL_STRING(liveJson.c_str(), readFileToString(fs, "/v1profiles/Road.json").c_str());
    TEST_ASSERT_TRUE(fs.exists("/v1profiles/Road.json.bak"));
    TEST_ASSERT_EQUAL_UINT(0u, countFilesInProfileDir(".tmp"));
    V1Profile loaded;
    TEST_ASSERT_TRUE(recovered.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("live", loaded.description.c_str());
}

void assert_existing_profile_open_failure_preserves_live_and_backup(bool existsUsesReadOpen, bool legacy) {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "original")).success);

    // A failed cleanup can retain the previous version after a successful save.
    fs::mock_fail_next_remove("/v1profiles/Road.json.bak");
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 40, "replacement")).success);
    TEST_ASSERT_TRUE(fs.exists("/v1profiles/Road.json.bak"));
    if (legacy) TEST_ASSERT_TRUE(fs.remove("/v1profiles/Road.json.meta"));
    const auto before = filesSnapshot();

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("replacement", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(40, loaded.settings.bytes[0]);
    TEST_ASSERT_TRUE(before == filesSnapshot());

    fs::mock_exists_uses_read_open(existsUsesReadOpen);
    loaded = makeProfile("Sentinel", 90, "unchanged");
    fs::mock_fail_next_read_open("/v1profiles/Road.json");
    const ProfileOperationResult result = manager.loadProfileResult("Road", loaded);

    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError), static_cast<int>(result.status));
    TEST_ASSERT_EQUAL_STRING("Profile open failed", result.error.c_str());
    TEST_ASSERT_TRUE(before == filesSnapshot());
    TEST_ASSERT_EQUAL_STRING("Sentinel", loaded.name.c_str());
    TEST_ASSERT_EQUAL_STRING("unchanged", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(90, loaded.settings.bytes[0]);

    TEST_ASSERT_TRUE(manager.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("replacement", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(40, loaded.settings.bytes[0]);
    TEST_ASSERT_TRUE(before == filesSnapshot());
}

void test_load_existing_profile_open_failure_preserves_live_and_backup() {
    assert_existing_profile_open_failure_preserves_live_and_backup(false, false);
}

void test_load_open_based_exists_failure_preserves_live_and_backup() {
    assert_existing_profile_open_failure_preserves_live_and_backup(true, false);
}

void test_load_legacy_open_based_exists_failure_preserves_live_and_backup() {
    assert_existing_profile_open_failure_preserves_live_and_backup(true, true);
}

void test_load_stat_error_preserves_files_and_output() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "original")).success);
    fs::mock_fail_next_remove("/v1profiles/Road.json.bak");
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 40, "replacement")).success);

    // A non-directory path component makes stat fail with ENOTDIR, not ENOENT.
    TEST_ASSERT_TRUE(fs.rename("/v1profiles", "/preservedprofiles"));
    writeFileFromString(fs, "/v1profiles", "unavailable directory");
    const auto before = filesSnapshot();
    V1Profile loaded = makeProfile("Sentinel", 90, "unchanged");
    const auto result = manager.loadProfileResult("Road", loaded);

    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError), static_cast<int>(result.status));
    TEST_ASSERT_TRUE(before == filesSnapshot());
    TEST_ASSERT_EQUAL_STRING("Sentinel", loaded.name.c_str());
    TEST_ASSERT_EQUAL_STRING("unchanged", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(90, loaded.settings.bytes[0]);
}

void test_load_profile_recovers_backup_when_main_is_missing() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "original")).success);
    const auto before = filesSnapshot();
    TEST_ASSERT_TRUE(fs.rename("/v1profiles/Road.json", "/v1profiles/Road.json.bak"));
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json"));

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfileResult("Road", loaded).success());
    TEST_ASSERT_EQUAL_STRING("original", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(10, loaded.settings.bytes[0]);
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json.bak"));
    TEST_ASSERT_TRUE(before == filesSnapshot());
}

void test_reconcile_psram_unavailable_never_overwrites_newer_profile_or_tombstone() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd_oom";
    const std::filesystem::path littleRoot = g_tempRoot / "little_oom";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    V1ProfileManager sdOnly;
    V1ProfileManager littleOnly;
    TEST_ASSERT_TRUE(sdOnly.begin(&sd));
    TEST_ASSERT_TRUE(littleOnly.begin(&little));
    TEST_ASSERT_TRUE(sdOnly.saveProfile(makeProfile("Road", 1, "older")).success);
    TEST_ASSERT_TRUE(littleOnly.saveProfile(makeProfile("Road", 2, "newer")).success);
    TEST_ASSERT_TRUE(littleOnly.saveProfile(makeProfile("Road", 3, "newest")).success);
    const std::string sdJson = readFileToString(sd, "/v1profiles/Road.json");
    const std::string sdMeta = readFileToString(sd, "/v1profiles/Road.json.meta");
    const std::string littleJson = readFileToString(little, "/v1profiles/Road.json");
    const std::string littleMeta = readFileToString(little, "/v1profiles/Road.json.meta");

    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    mock_reset_heap_caps_tracking();
    g_mock_heap_caps_fail_all_allocations = true;
    V1ProfileManager combined;
    TEST_ASSERT_FALSE(combined.begin(storage));
    TEST_ASSERT_FALSE(combined.isReady());
    g_mock_heap_caps_fail_all_allocations = false;
    TEST_ASSERT_EQUAL_STRING("Profile mirror inspection unavailable", combined.getLastError().c_str());

    TEST_ASSERT_EQUAL_STRING(sdJson.c_str(), readFileToString(sd, "/v1profiles/Road.json").c_str());
    TEST_ASSERT_EQUAL_STRING(sdMeta.c_str(), readFileToString(sd, "/v1profiles/Road.json.meta").c_str());
    TEST_ASSERT_EQUAL_STRING(littleJson.c_str(), readFileToString(little, "/v1profiles/Road.json").c_str());
    TEST_ASSERT_EQUAL_STRING(littleMeta.c_str(), readFileToString(little, "/v1profiles/Road.json.meta").c_str());
}

void test_secondary_rollback_path_allocation_failure_precedes_every_store_mutation() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd_syncbak_oom";
    const std::filesystem::path littleRoot = g_tempRoot / "little_syncbak_oom";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(storage));

    g_failProfilePathSuffixForTest = ".syncbak";
    const auto beforeNew = filesSnapshot();
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile("New", 1, "new")).success);
    TEST_ASSERT_TRUE(beforeNew == filesSnapshot());
    g_failProfilePathSuffixForTest = nullptr;

    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 2, "before")).success);
    const auto beforeExisting = filesSnapshot();
    g_failProfilePathSuffixForTest = ".syncbak";
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile("Road", 3, "after")).success);
    g_failProfilePathSuffixForTest = nullptr;
    TEST_ASSERT_TRUE(beforeExisting == filesSnapshot());
    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("before", loaded.description.c_str());
}

void tearDown() {
    g_failProfilePathSuffixForTest = nullptr;
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_write_budget();
    fs::mock_reset_fs_open_state();
    if (!g_tempRoot.empty()) {
        std::filesystem::remove_all(g_tempRoot);
    }
}

void test_save_profile_short_write_new_file_leaves_no_live_json() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    fs::mock_set_fs_write_budget(32);

    const ProfileSaveResult result = manager.saveProfile(makeProfile("Road", 10, "new"));

    TEST_ASSERT_FALSE(result.success);
    TEST_ASSERT_TRUE(result.error.indexOf("Partial write detected") >= 0);
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json"));
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json.tmp"));
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json.bak"));
}

void test_save_profile_short_write_existing_file_preserves_previous_profile() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    const V1Profile original = makeProfile("Road", 20, "original");
    ProfileSaveResult initialSave = manager.saveProfile(original);
    TEST_ASSERT_TRUE(initialSave.success);
    const std::string before = readFileToString(fs, "/v1profiles/Road.json");

    fs::mock_set_fs_write_budget(32);
    const ProfileSaveResult result = manager.saveProfile(makeProfile("Road", 80, "updated"));

    TEST_ASSERT_FALSE(result.success);
    TEST_ASSERT_TRUE(result.error.indexOf("Partial write detected") >= 0);
    TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(fs, "/v1profiles/Road.json").c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json.tmp"));
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json.bak"));

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("original", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(20, loaded.settings.bytes[0]);
    TEST_ASSERT_EQUAL_UINT8(25, loaded.settings.bytes[5]);
}

void test_save_profile_normal_path_still_succeeds() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    const V1Profile profile = makeProfile("Quiet", 30, "normal");
    const ProfileSaveResult result = manager.saveProfile(profile);

    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_TRUE(fs.exists("/v1profiles/Quiet.json"));

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Quiet", loaded));
    TEST_ASSERT_EQUAL_STRING("normal", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(30, loaded.settings.bytes[0]);
    TEST_ASSERT_EQUAL_UINT8(35, loaded.settings.bytes[5]);
}

void test_secondary_profile_directory_failure_stops_readiness_without_deleting_unrelated_data() {
    const std::filesystem::path initialRoot = g_tempRoot / "initial";
    const std::filesystem::path sdRoot = g_tempRoot / "sd_directory_failure";
    const std::filesystem::path littleRoot = g_tempRoot / "little_directory_failure";
    std::filesystem::create_directories(initialRoot);
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS initial(initialRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&initial));
    TEST_ASSERT_TRUE(manager.isReady());
    writeFileFromString(sd, "/keep.txt", "primary unrelated");
    writeFileFromString(little, "/keep.txt", "secondary unrelated");
    writeFileFromString(little, "/v1profiles", "not a directory");

    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_FALSE(manager.begin(storage));
    TEST_ASSERT_FALSE(manager.isReady());
    TEST_ASSERT_EQUAL_STRING("Profile storage directory unavailable", manager.getLastError().c_str());
    TEST_ASSERT_EQUAL_STRING("primary unrelated", readFileToString(sd, "/keep.txt").c_str());
    TEST_ASSERT_EQUAL_STRING("secondary unrelated", readFileToString(little, "/keep.txt").c_str());
    TEST_ASSERT_EQUAL_STRING("not a directory", readFileToString(little, "/v1profiles").c_str());
}

void test_maximum_description_and_64_definitions_fit_but_one_extra_byte_preserves_live_profile() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    const String maximumName(std::string(MAX_PROFILE_NAME_LEN, 'M'));
    V1Profile maximum = makeProfile(maximumName.c_str(), 0xFF,
                                    String(std::string(V1_PROFILE_DESCRIPTION_MAX_BYTES, '\"')));
    const uint8_t maximumRaw[] = {192, 217, 252, 255, 255, 255};
    memcpy(maximum.settings.bytes, maximumRaw, sizeof(maximumRaw));
    maximum.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    maximum.detector.modePolicy = V1ModePolicy::Value;
    maximum.detector.mode = 3;
    maximum.detector.displayPolicy = V1DisplayPolicy::Unchanged;
    maximum.detector.volumePolicy = V1VolumePolicy::Temporary;
    maximum.detector.mainVolume = 9;
    maximum.detector.mutedVolume = 9;
    maximum.detector.volumeFeedback = V1VolumeFeedbackPolicy::ChangedOnly;
    maximum.detector.volumeDisconnect = V1VolumeDisconnectPolicy::RestoreSaved;
    maximum.detector.bluetoothLedPolicy = V1BluetoothLedPolicy::Unchanged;
    maximum.detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    for (uint8_t index = 0; index < 64; ++index) {
        maximum.detector.customFrequencyDefinitions.push_back({index, 65534, 65535});
    }
    for (auto& box : maximum.inTheBox.boxes) box.enabled = false;
    const String compactRequest = manager.profileToJson(maximum);
    TEST_ASSERT_EQUAL_UINT(12768, compactRequest.length());
    TEST_ASSERT_EQUAL_UINT(3616, V1_PROFILE_HTTP_SAVE_MAX_BYTES - compactRequest.length());
    TEST_ASSERT_LESS_THAN(V1_PROFILE_HTTP_SAVE_MAX_BYTES, compactRequest.length());
    TEST_ASSERT_TRUE(manager.saveProfile(maximum).success);
    const String path = String("/v1profiles/") + maximumName + ".json";
    const std::string before = readFileToString(fs, path.c_str());
    TEST_ASSERT_EQUAL_UINT(17479, before.size());
    TEST_ASSERT_EQUAL_UINT(7097, V1_PROFILE_FILE_MAX_BYTES - before.size());
    TEST_ASSERT_LESS_THAN(V1_PROFILE_FILE_MAX_BYTES, before.size());

    maximum.description = String(std::string(V1_PROFILE_DESCRIPTION_MAX_BYTES + 1u, 'x'));
    const ProfileSaveResult rejected = manager.saveProfile(maximum);
    TEST_ASSERT_FALSE(rejected.success);
    TEST_ASSERT_TRUE(rejected.error.indexOf("4096") >= 0);
    TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(fs, path.c_str()).c_str());
    TEST_ASSERT_FALSE(fs.exists(path + ".tmp"));

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile(maximumName, loaded));
    TEST_ASSERT_EQUAL_UINT32(V1_PROFILE_DESCRIPTION_MAX_BYTES, loaded.description.length());
    TEST_ASSERT_EQUAL_UINT32(64, static_cast<uint32_t>(loaded.detector.customFrequencyDefinitions.size()));

    // The file reader admits the exact published cap (JSON permits trailing
    // whitespace) and rejects the next byte before replacing caller output.
    std::string atFileCap = before;
    atFileCap.append(V1_PROFILE_FILE_MAX_BYTES - atFileCap.size(), ' ');
    writeFileFromString(fs, path.c_str(), atFileCap.c_str());
    V1Profile capLoaded;
    TEST_ASSERT_TRUE(manager.loadProfile(maximumName, capLoaded));
    TEST_ASSERT_EQUAL_UINT32(V1_PROFILE_DESCRIPTION_MAX_BYTES, capLoaded.description.length());

    std::string aboveFileCap = atFileCap;
    aboveFileCap.push_back(' ');
    writeFileFromString(fs, path.c_str(), aboveFileCap.c_str());
    V1Profile untouched("Sentinel");
    untouched.description = "untouched";
    TEST_ASSERT_FALSE(manager.loadProfile(maximumName, untouched));
    TEST_ASSERT_EQUAL_STRING("Sentinel", untouched.name.c_str());
    TEST_ASSERT_EQUAL_STRING("untouched", untouched.description.c_str());
}

void test_schema_v3_detector_policy_round_trips_with_authoritative_raw_bytes() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    V1Profile profile = makeProfile("Policy", 0x91, "detector policy");
    profile.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    profile.detector.modePolicy = V1ModePolicy::Value;
    profile.detector.mode = 3;
    profile.detector.displayPolicy = V1DisplayPolicy::Off;
    profile.detector.volumePolicy = V1VolumePolicy::Saved;
    profile.detector.mainVolume = 9;
    profile.detector.mutedVolume = 0;
    profile.detector.volumeFeedback = V1VolumeFeedbackPolicy::Always;
    profile.detector.volumeDisconnect = V1VolumeDisconnectPolicy::RestoreSaved;
    profile.detector.bluetoothLedPolicy = V1BluetoothLedPolicy::On;
    profile.detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    const std::array<V1CustomFrequencyDefinition, 2> profileDefinitions{{
        {0, 24050, 24150}, {1, 0, 0}}};
    TEST_ASSERT_TRUE(profile.detector.customFrequencyDefinitions.assign(profileDefinitions));
    TEST_ASSERT_TRUE(manager.saveProfile(profile).success);

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Policy", loaded));
    TEST_ASSERT_EQUAL_UINT8(V1_PROFILE_SCHEMA_VERSION, loaded.schemaVersion);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(profile.settings.bytes, loaded.settings.bytes, 6);
    TEST_ASSERT_TRUE(profile.detector == loaded.detector);

    JsonDocument api;
    const String apiJson = manager.profileToJson(loaded);
    TEST_ASSERT_FALSE(deserializeJson(api, apiJson));
    TEST_ASSERT_EQUAL_INT(4, api["schemaVersion"].as<int>());
    TEST_ASSERT_EQUAL_STRING("unchanged", api["detector"]["userSettings"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("saved", api["detector"]["volume"]["policy"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("always", api["detector"]["volume"]["feedback"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("on", api["detector"]["bluetoothLed"].as<const char*>());
    TEST_ASSERT_EQUAL_UINT32(2, api["detector"]["customFrequencies"]["definitions"].size());
    TEST_ASSERT_EQUAL_UINT8(0x91, api["settings"]["bytes"][0].as<uint8_t>());
}

void test_detector_configuration_rejects_half_zero_sweep_without_mutating_output() {
    V1DetectorConfiguration valid;
    valid.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    const std::array<V1CustomFrequencyDefinition, 1> validDefinitions{{{0, 24000, 24100}}};
    TEST_ASSERT_TRUE(valid.customFrequencyDefinitions.assign(validDefinitions));
    JsonDocument doc;
    appendV1DetectorConfiguration(doc.to<JsonObject>(), valid);
    doc["customFrequencies"]["definitions"][0]["lowerMHz"] = 0;
    doc["customFrequencies"]["definitions"][0]["upperMHz"] = 1;
    V1DetectorConfiguration output;
    output.modePolicy = V1ModePolicy::Value;
    output.mode = 2;
    const V1DetectorConfiguration before = output;
    TEST_ASSERT_FALSE(parseV1DetectorConfiguration(doc.as<JsonObjectConst>(), output));
    TEST_ASSERT_TRUE(output == before);
}

void test_genuine_schema_v2_profile_migrates_without_reinterpretation() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    V1DetectorConfiguration detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Value;
    detector.mode = 2;
    detector.displayPolicy = V1DisplayPolicy::Off;
    detector.volumePolicy = V1VolumePolicy::Temporary;
    detector.mainVolume = 7;
    detector.mutedVolume = 2;
    const uint8_t bytes[] = {0xBF, 0xE1, 0xF2, 0x73, 0xA5, 0x5A};
    JsonDocument v2;
    v2["schemaVersion"] = V1_PROFILE_PREVIOUS_SCHEMA_VERSION;
    v2["name"] = "V2 Fixture";
    v2["description"] = "genuine prior shape";
    appendV1DetectorConfigurationV2(v2["detector"].to<JsonObject>(), detector);
    String detectorJson;
    serializeJson(v2["detector"], detectorJson);
    TEST_ASSERT_EQUAL_STRING(
        R"({"userSettings":"unchanged","mode":{"policy":"value","value":2},"display":"off",)"
        R"("volume":{"policy":"temporary","main":7,"muted":2},"bluetoothLed":"unchanged","customFrequencies":"unchanged"})",
        detectorJson.c_str());
    uint32_t detectorCrc = 0;
    TEST_ASSERT_TRUE(detectorConfigurationCrc(detector, detectorCrc, V1_PROFILE_PREVIOUS_SCHEMA_VERSION));
    v2["detectorCrc32"] = detectorCrc;
    JsonArray raw = v2["bytes"].to<JsonArray>();
    for (uint8_t byte : bytes) raw.add(byte);
    v2["crc32"] = profileStorageCrc32(bytes, sizeof(bytes));
    String serialized;
    serializeJson(v2, serialized);
    writeFileFromString(fs, "/v1profiles/V2 Fixture.json", serialized.c_str());

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("V2 Fixture", loaded));
    TEST_ASSERT_EQUAL_UINT8(V1_PROFILE_SCHEMA_VERSION, loaded.schemaVersion);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(bytes, loaded.settings.bytes, 6);
    TEST_ASSERT_EQUAL_INT(V1DisplayPolicy::Off, loaded.detector.displayPolicy);
    TEST_ASSERT_EQUAL_INT(V1BluetoothLedPolicy::Off, loaded.detector.bluetoothLedPolicy);
    TEST_ASSERT_EQUAL_INT(V1VolumePolicy::Temporary, loaded.detector.volumePolicy);
    TEST_ASSERT_EQUAL_INT(V1VolumeFeedbackPolicy::None, loaded.detector.volumeFeedback);
    TEST_ASSERT_EQUAL_INT(V1VolumeDisconnectPolicy::RestoreSaved, loaded.detector.volumeDisconnect);
    TEST_ASSERT_EQUAL_INT(V1CustomFrequencyPolicy::Unchanged, loaded.detector.customFrequencyPolicy);

    V1UserSettings authoritative;
    std::memcpy(authoritative.bytes, bytes, sizeof(bytes));
    v2["xBand"] = !authoritative.xBandEnabled();
    serialized = "";
    serializeJson(v2, serialized);
    writeFileFromString(fs, "/v1profiles/V2 Fixture.json", serialized.c_str());
    V1Profile unchanged = makeProfile("Sentinel", 90, "unchanged");
    const V1Profile before = unchanged;
    TEST_ASSERT_FALSE(manager.loadProfile("V2 Fixture", unchanged));
    TEST_ASSERT_EQUAL_STRING(before.name.c_str(), unchanged.name.c_str());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(before.settings.bytes, unchanged.settings.bytes, 6);
}

void test_schema_v3_rejects_crc_valid_unknown_missing_or_conflicting_readable_fields() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    const V1Profile profile = makeProfile("StrictReadable", 0xA0, "strict readable");
    TEST_ASSERT_TRUE(manager.saveProfile(profile).success);
    const std::string original = readFileToString(fs, "/v1profiles/StrictReadable.json");

    const auto rejects = [&](const std::function<void(JsonDocument&)>& mutate) {
        JsonDocument broken;
        TEST_ASSERT_FALSE(deserializeJson(broken, original.c_str()));
        mutate(broken);
        broken.remove("profileCrc32");
        uint32_t crc = 0;
        TEST_ASSERT_TRUE(profileDocumentCrc(broken, crc));
        broken["profileCrc32"] = crc;
        String text;
        serializeJson(broken, text);
        writeFileFromString(fs, "/v1profiles/StrictReadable.json", text.c_str());
        V1Profile output = makeProfile("Sentinel", 90, "unchanged");
        const V1Profile before = output;
        TEST_ASSERT_FALSE(manager.loadProfile("StrictReadable", output));
        TEST_ASSERT_EQUAL_STRING(before.name.c_str(), output.name.c_str());
        TEST_ASSERT_EQUAL_STRING(before.description.c_str(), output.description.c_str());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(before.settings.bytes, output.settings.bytes, 6);
    };

    rejects([](JsonDocument& doc) { doc["xBand"] = !doc["xBand"].as<bool>(); });
    rejects([](JsonDocument& doc) { doc["xBand"] = "true"; });
    rejects([](JsonDocument& doc) { doc.remove("xBand"); });
    rejects([](JsonDocument& doc) { doc["xBnnd"] = true; });
}

void test_schema_v2_mixed_markers_crc_omissions_and_malformed_policy_reject_atomically() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    V1Profile profile = makeProfile("Strict", 0xA0, "strict");
    profile.detector.modePolicy = V1ModePolicy::Value;
    profile.detector.mode = 2;
    profile.detector.displayPolicy = V1DisplayPolicy::On;
    profile.detector.volumePolicy = V1VolumePolicy::Temporary;
    profile.detector.mainVolume = 0;
    profile.detector.mutedVolume = 0;
    TEST_ASSERT_TRUE(manager.saveProfile(profile).success);
    const std::string original = readFileToString(fs, "/v1profiles/Strict.json");

    const auto rejects = [&](const std::function<void(JsonDocument&)>& mutate) {
        JsonDocument broken;
        TEST_ASSERT_FALSE(deserializeJson(broken, original.c_str()));
        mutate(broken);
        String text;
        serializeJson(broken, text);
        writeFileFromString(fs, "/v1profiles/Strict.json", text.c_str());
        V1Profile output = makeProfile("Sentinel", 0x30, "unchanged");
        const V1Profile before = output;
        const ProfileOperationResult result = manager.loadProfileResult("Strict", output);
        TEST_ASSERT_EQUAL_INT(ProfileStorageStatus::Corrupt, result.status);
        TEST_ASSERT_EQUAL_STRING(before.name.c_str(), output.name.c_str());
        TEST_ASSERT_EQUAL_STRING(before.description.c_str(), output.description.c_str());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(before.settings.bytes, output.settings.bytes, 6);
        writeFileFromString(fs, "/v1profiles/Strict.json", original.c_str());
    };

    rejects([](JsonDocument& d) { d.remove("schemaVersion"); });
    rejects([](JsonDocument& d) { d.remove("detector"); });
    rejects([](JsonDocument& d) { d.remove("detectorCrc32"); });
    rejects([](JsonDocument& d) { d.remove("bytes"); });
    rejects([](JsonDocument& d) { d.remove("crc32"); });
    rejects([](JsonDocument& d) { d["schemaVersion"] = 1; });
    rejects([](JsonDocument& d) { d["detector"]["display"] = "off"; });
    rejects([](JsonDocument& d) { d["detector"]["bluetoothLed"] = "on"; });
    rejects([](JsonDocument& d) { d["detector"]["volume"].remove("muted"); });

    V1Profile intact;
    TEST_ASSERT_TRUE(manager.loadProfile("Strict", intact));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(profile.settings.bytes, intact.settings.bytes, 6);
    TEST_ASSERT_TRUE(profile.detector == intact.detector);
}

void test_profile_storage_preserves_historical_crc_for_index_f5() {
    // The first byte selects 0xF5 in the original profile lookup table.
    const uint8_t bytes[] = {10, 1, 2, 3, 4, 5};
    TEST_ASSERT_EQUAL_HEX32(0x50B1C328u, profileStorageCrc32(bytes, sizeof(bytes)));
    TEST_ASSERT_EQUAL_HEX32(0x9170EC2Cu, computeCrc32(bytes, sizeof(bytes)));
}

void test_exact_legacy_profile_without_schema_or_crc_remains_backward_readable() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    writeFileFromString(fs, "/v1profiles/Legacy.json",
                        "{\"name\":\"Legacy\",\"description\":\"pre-v2\",\"displayOn\":false,"
                        "\"mainVolume\":7,\"mutedVolume\":2,\"bytes\":[191,225,146,115,165,90]}");
    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Legacy", loaded));
    TEST_ASSERT_EQUAL_UINT8(1, loaded.schemaVersion);
    TEST_ASSERT_FALSE(loaded.displayOn);
    TEST_ASSERT_EQUAL_UINT8(7, loaded.mainVolume);
    TEST_ASSERT_EQUAL_UINT8(2, loaded.mutedVolume);
    const uint8_t expected[] = {191, 225, 146, 115, 165, 90};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, loaded.settings.bytes, 6);
}

void test_persisted_legacy_profile_shape_is_strict_and_never_mutates_output() {
    const char* invalidProfiles[] = {
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"mainVolume\":7,\"mutedVolume\":2,\"bytes\":[0,0,0,0,0,0]}",
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"displayOn\":\"false\",\"mainVolume\":7,\"mutedVolume\":2,\"bytes\":[0,0,0,0,0,0]}",
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"displayOn\":false,\"mainVolume\":10,\"mutedVolume\":2,\"bytes\":[0,0,0,0,0,0]}",
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"displayOn\":false,\"mainVolume\":7,\"mutedVolume\":-1,\"bytes\":[0,0,0,0,0,0]}",
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"displayOn\":false,\"mainVolume\":7,\"mutedVolume\":2}",
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"displayOn\":false,\"mainVolume\":7,\"mutedVolume\":2,\"crc32\":0}",
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"displayOn\":false,\"mainVolume\":7,\"mutedVolume\":2,\"bytes\":[0,0,0,0,0,0],\"crc32\":\"0\"}",
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"displayOn\":false,\"mainVolume\":7,\"mutedVolume\":2,\"bytes\":[0,0,0,0,0,0],\"xBand\":\"true\"}",
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"displayOn\":false,\"mainVolume\":7,\"mutedVolume\":2,\"bytes\":[0,0,0,0,0,0],\"xBand\":true}",
        "{\"name\":\"Legacy\",\"description\":\"bad\",\"displayOn\":false,\"mainVolume\":7,\"mutedVolume\":2,\"bytes\":[0,0,0,0,0,0],\"mystery\":true}",
    };

    for (const char* profileJson : invalidProfiles) {
        fs::FS fs(g_tempRoot);
        fs.mkdir("/v1profiles");
        writeFileFromString(fs, "/v1profiles/Legacy.json", profileJson);
        V1ProfileManager manager;
        TEST_ASSERT_TRUE(manager.begin(&fs));
        V1Profile output = makeProfile("Sentinel", 90, "unchanged");
        const V1Profile before = output;
        TEST_ASSERT_FALSE_MESSAGE(manager.loadProfile("Legacy", output), profileJson);
        TEST_ASSERT_EQUAL_STRING(before.name.c_str(), output.name.c_str());
        TEST_ASSERT_EQUAL_STRING(before.description.c_str(), output.description.c_str());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(before.settings.bytes, output.settings.bytes, 6);
        std::filesystem::remove_all(g_tempRoot);
        g_tempRoot = nextTempRoot();
        std::filesystem::create_directories(g_tempRoot);
    }
}

void test_save_requires_final_file_reopen_and_crc_validation() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "original")).success);

    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_next_read_open("/v1profiles/Road.json");
    const ProfileSaveResult result = manager.saveProfile(makeProfile("Road", 40, "replacement"));

    TEST_ASSERT_FALSE(result.success);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError), static_cast<int>(result.status));
    V1Profile restored;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", restored));
    TEST_ASSERT_EQUAL_STRING("original", restored.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(10, restored.settings.bytes[0]);
}

void test_unreadable_existing_primary_or_mirror_save_preserves_both_originals() {
    for (bool primaryFails : {true, false}) {
        fs::FS primary(g_tempRoot / (primaryFails ? "primary_failure/sd" : "mirror_failure/sd"));
        fs::FS secondary(g_tempRoot / (primaryFails ? "primary_failure/little" : "mirror_failure/little"));
        V1ProfileManager manager;
        TEST_ASSERT_TRUE(manager.begin(&primary, &secondary));
        TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "original")).success);
        const std::string primaryBefore = readFileToString(primary, "/v1profiles/Road.json");
        const std::string secondaryBefore = readFileToString(secondary, "/v1profiles/Road.json");
        const std::string unavailable =
            std::string((primaryFails ? primary : secondary).mountpoint()) + "/v1profiles/Road.json";
        fs::mock_exists_uses_read_open(true);
        fs::mock_fail_read_opens_for_full_path(unavailable.c_str());
        const ProfileSaveResult result = manager.saveProfile(makeProfile("Road", 40, "replacement"));
        fs::mock_reset_fs_open_state();
        TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, result.status);
        TEST_ASSERT_EQUAL_STRING(primaryBefore.c_str(), readFileToString(primary, "/v1profiles/Road.json").c_str());
        TEST_ASSERT_EQUAL_STRING(secondaryBefore.c_str(), readFileToString(secondary, "/v1profiles/Road.json").c_str());
        V1ProfileManager reboot;
        TEST_ASSERT_TRUE(reboot.begin(&primary, &secondary));
        V1Profile restored;
        TEST_ASSERT_TRUE(reboot.loadProfile("Road", restored));
        TEST_ASSERT_EQUAL_STRING("original", restored.description.c_str());
    }
}

void test_delete_does_not_misclassify_unreadable_payload_or_backup_as_missing() {
    for (bool backupOnly : {false, true}) {
        fs::FS fs(g_tempRoot / (backupOnly ? "backup" : "payload"));
        V1ProfileManager manager;
        TEST_ASSERT_TRUE(manager.begin(&fs));
        TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10)).success);
        const char* path = backupOnly ? "/v1profiles/Road.json.bak" : "/v1profiles/Road.json";
        if (backupOnly) TEST_ASSERT_TRUE(fs.rename("/v1profiles/Road.json", path));
        const std::string unavailable = std::string(fs.mountpoint()) + path;
        fs::mock_exists_uses_read_open(true);
        fs::mock_fail_read_opens_for_full_path(unavailable.c_str());
        TEST_ASSERT_EQUAL(ProfileStorageStatus::Success, manager.deleteProfileResult("Road").status);
        fs::mock_reset_fs_open_state();
        TEST_ASSERT_FALSE(fs.exists(path));
        V1ProfileManager reboot;
        TEST_ASSERT_TRUE(reboot.begin(&fs));
        TEST_ASSERT_TRUE(reboot.listProfilesResult().genuinelyEmpty);
    }
}

void test_load_profile_rejects_invalid_raw_bytes_without_mutating_output() {
    const char* invalidProfiles[] = {
        "{\"description\":\"bad-string\",\"bytes\":[1,2,3,4,5,\"6\"],\"crc32\":0}",
        "{\"description\":\"bad-bool\",\"bytes\":[1,2,3,4,5,true],\"crc32\":0}",
        "{\"description\":\"bad-null\",\"bytes\":[1,2,3,4,5,null],\"crc32\":0}",
        "{\"description\":\"bad-fraction\",\"bytes\":[1,2,3,4,5,5.5],\"crc32\":0}",
        "{\"description\":\"bad-low\",\"bytes\":[1,2,3,4,5,-1],\"crc32\":0}",
        "{\"description\":\"bad-high\",\"bytes\":[1,2,3,4,5,256],\"crc32\":0}",
    };

    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    for (const char* profileJson : invalidProfiles) {
        writeFileFromString(fs, "/v1profiles/Invalid.json", profileJson);
        V1Profile output = makeProfile("Sentinel", 90, "unchanged");
        const V1Profile before = output;

        TEST_ASSERT_FALSE(manager.loadProfile("Invalid", output));
        TEST_ASSERT_EQUAL_STRING(before.name.c_str(), output.name.c_str());
        TEST_ASSERT_EQUAL_STRING(before.description.c_str(), output.description.c_str());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(before.settings.bytes, output.settings.bytes, 6);
    }
}

void test_json_to_settings_rejects_invalid_raw_bytes_without_mutating_output() {
    const char* invalidSettings[] = {
        "{\"bytes\":[1,2,3,4,5,\"6\"]}",
        "{\"bytes\":[1,2,3,4,5,true]}",
        "{\"bytes\":[1,2,3,4,5,null]}",
        "{\"bytes\":[1,2,3,4,5,5.5]}",
        "{\"bytes\":[1,2,3,4,5,-1]}",
        "{\"bytes\":[1,2,3,4,5,256]}",
    };

    V1ProfileManager manager;
    for (const char* settingsJson : invalidSettings) {
        V1UserSettings settings = makeProfile("Sentinel", 100).settings;
        const V1UserSettings before = settings;

        TEST_ASSERT_FALSE(manager.jsonToSettings(String(settingsJson), settings));
        TEST_ASSERT_EQUAL_UINT8_ARRAY(before.bytes, settings.bytes, 6);
    }
}

void test_json_to_settings_strictly_validates_human_readable_fields_without_mutation() {
    const char* booleanFields[] = {
        "xBand",          "kBand",           "kaBand",          "laser",
        "kuBand",         "euro",            "kVerifier",       "laserRear",
        "customFreqs",    "kaAlwaysPriority", "fastLaserDetect", "muteToMuteVolume",
        "bogeyLockLoud",  "muteXKRear",       "startupSequence", "restingDisplay",
        "bsmPlus",         "mrct",             "driveSafe3D",      "driveSafe3DHD",
        "redflexHalo",     "redflexNK7",       "ekin",             "photoVerifier",
        "gatsoRT4",        "photoIntersectionFilter",
    };
    const char* enumFields[] = {"kaSensitivity", "kSensitivity", "xSensitivity", "autoMute"};

    V1ProfileManager manager;
    for (const char* field : booleanFields) {
        const std::string invalid = std::string("{\"") + field + "\":1}";
        V1UserSettings settings = makeProfile("Sentinel", 100).settings;
        const V1UserSettings before = settings;
        TEST_ASSERT_FALSE_MESSAGE(manager.jsonToSettings(String(invalid.c_str()), settings), field);
        TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(before.bytes, settings.bytes, 6, field);
    }

    for (const char* field : enumFields) {
        const char* invalidValues[] = {"0", "4", "true", "null", "1.5", "\"2\""};
        for (const char* value : invalidValues) {
            const std::string invalid = std::string("{\"") + field + "\":" + value + ",\"xBand\":true}";
            V1UserSettings settings = makeProfile("Sentinel", 100).settings;
            const V1UserSettings before = settings;
            TEST_ASSERT_FALSE_MESSAGE(manager.jsonToSettings(String(invalid.c_str()), settings), field);
            TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(before.bytes, settings.bytes, 6, field);
        }
    }

    V1UserSettings typo = makeProfile("Sentinel", 100).settings;
    const V1UserSettings typoBefore = typo;
    TEST_ASSERT_FALSE(manager.jsonToSettings(String("{\"xBand\":false,\"xBnnd\":true}"), typo));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(typoBefore.bytes, typo.bytes, 6);

    V1UserSettings valid;
    TEST_ASSERT_TRUE(manager.jsonToSettings(
        String("{\"muteToMuteVolume\":true,\"kaSensitivity\":1,\"kSensitivity\":2,"
               "\"xSensitivity\":3,\"autoMute\":2}"), valid));
    TEST_ASSERT_TRUE(valid.muteToMuteVolume());
    TEST_ASSERT_EQUAL_UINT8(1, valid.kaSensitivity());
    TEST_ASSERT_EQUAL_UINT8(2, valid.kSensitivity());
    TEST_ASSERT_EQUAL_UINT8(3, valid.xSensitivity());
    TEST_ASSERT_EQUAL_UINT8(2, valid.autoMute());
}

void test_conflicting_legacy_human_metadata_is_rejected_without_rewriting_raw_bytes() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    // Reproduce a profile written before the accessor fix: the canonical raw
    // byte says "mute to muted volume" while its redundant readable field says
    // false. The CRC remains valid because it protects the raw bytes.
    const uint8_t rawBytes[6] = {0x10, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    JsonDocument preFix;
    preFix["name"] = "Existing";
    preFix["description"] = "pre-fix readable metadata";
    preFix["displayOn"] = true;
    preFix["mainVolume"] = 255;
    preFix["mutedVolume"] = 255;
    JsonArray bytes = preFix["bytes"].to<JsonArray>();
    for (uint8_t value : rawBytes) bytes.add(value);
    preFix["muteToMuteVolume"] = false;
    preFix["crc32"] = profileStorageCrc32(rawBytes, sizeof(rawBytes));
    String preFixJson;
    serializeJson(preFix, preFixJson);
    writeFileFromString(fs, "/v1profiles/Existing.json", preFixJson.c_str());

    V1Profile loaded = makeProfile("Sentinel", 90, "unchanged");
    const V1Profile before = loaded;
    TEST_ASSERT_FALSE(manager.loadProfile("Existing", loaded));
    TEST_ASSERT_EQUAL_STRING(before.name.c_str(), loaded.name.c_str());
    TEST_ASSERT_EQUAL_STRING(before.description.c_str(), loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8_ARRAY(before.settings.bytes, loaded.settings.bytes, 6);
    TEST_ASSERT_EQUAL_STRING(preFixJson.c_str(), readFileToString(fs, "/v1profiles/Existing.json").c_str());
}

void test_json_to_settings_requires_redundant_raw_and_readable_fields_to_match() {
    V1ProfileManager manager;
    V1UserSettings settings = makeProfile("Sentinel", 77).settings;
    const V1UserSettings before = settings;

    TEST_ASSERT_FALSE(manager.jsonToSettings(
        String("{\"bytes\":[16,255,255,255,255,255],"
               "\"muteToMuteVolume\":false,\"autoMute\":1}"), settings));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(before.bytes, settings.bytes, 6);

    TEST_ASSERT_TRUE(manager.jsonToSettings(
        String("{\"bytes\":[16,255,255,255,255,255],"
               "\"muteToMuteVolume\":true,\"autoMute\":3}"), settings));
    TEST_ASSERT_EQUAL_UINT8(0x10, settings.bytes[0]);
    TEST_ASSERT_TRUE(settings.muteToMuteVolume());
    TEST_ASSERT_EQUAL_UINT8(3, settings.autoMute());

    TEST_ASSERT_FALSE(manager.jsonToSettings(
        String("{\"bytes\":[16,255,255,255,255,255],"
               "\"baseBytes\":[16,255,255,255,255,255]}"), settings));
}

void test_captured_base_bytes_preserve_reserved_bits_through_edit_save_and_reload() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    V1UserSettings captured;
    TEST_ASSERT_TRUE(manager.jsonToSettings(
        String("{\"baseBytes\":[255,255,255,255,165,90],\"gatsoRT4\":true}"), captured));
    // gatsoRT4 clears only byte 4 bit 0. Reserved/high bits and the wholly
    // opaque sixth byte must retain their detector-captured values.
    TEST_ASSERT_EQUAL_HEX8(0xA4, captured.bytes[4]);
    TEST_ASSERT_EQUAL_HEX8(0x5A, captured.bytes[5]);

    V1Profile draft("Captured draft");
    draft.settings = captured;
    TEST_ASSERT_TRUE(manager.saveProfile(draft).success);

    V1Profile reloaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Captured draft", reloaded));
    TEST_ASSERT_EQUAL_HEX8(0xA4, reloaded.settings.bytes[4]);
    TEST_ASSERT_EQUAL_HEX8(0x5A, reloaded.settings.bytes[5]);
    TEST_ASSERT_TRUE(reloaded.settings.gatsoRT4());
}

void test_malformed_base_bytes_are_rejected_without_partial_mutation() {
    V1ProfileManager manager;
    V1UserSettings settings = makeProfile("Sentinel", 100).settings;
    const V1UserSettings before = settings;

    TEST_ASSERT_FALSE(manager.jsonToSettings(
        String("{\"baseBytes\":[255,255,255,255,165,\"bad\"],\"gatsoRT4\":true}"), settings));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(before.bytes, settings.bytes, 6);
}

void test_v41039_photo_settings_round_trip_through_json() {
    V1ProfileManager manager;
    V1UserSettings settings;

    TEST_ASSERT_TRUE(manager.jsonToSettings(
        String("{\"gatsoRT4\":true,\"photoIntersectionFilter\":true}"), settings));
    TEST_ASSERT_TRUE(settings.gatsoRT4());
    TEST_ASSERT_TRUE(settings.photoIntersectionFilter());
    TEST_ASSERT_EQUAL_UINT8(0xFC, settings.bytes[4]);

    const String json = manager.settingsToJson(settings);
    JsonDocument doc;
    TEST_ASSERT_FALSE(deserializeJson(doc, json));
    TEST_ASSERT_TRUE(doc["gatsoRT4"].as<bool>());
    TEST_ASSERT_TRUE(doc["photoIntersectionFilter"].as<bool>());
}

void test_path_like_name_is_rejected_without_creating_a_profile() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    const ProfileSaveResult result = manager.saveProfile(makeProfile("Road/1", 50, "invalid"));
    TEST_ASSERT_FALSE(result.success);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::InvalidName), static_cast<int>(result.status));
    TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(countFilesInProfileDir(".json")));
}

void test_profile_name_contract_rejects_hidden_long_blank_and_canonical_collisions() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    String longName;
    for (int i = 0; i < 65; ++i) longName += 'A';
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile("   ", 1)).success);
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile(".hidden", 1)).success);
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile("_hidden", 1)).success);
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile("dir\\name", 1)).success);
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile(longName, 1)).success);
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 2)).success);
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile("road", 3)).success);
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("  Quiet  ", 4)).success);
    V1Profile quiet;
    TEST_ASSERT_TRUE(manager.loadProfile("Quiet", quiet));
    TEST_ASSERT_EQUAL_STRING("Quiet", quiet.name.c_str());
}

void test_alias_delete_cannot_split_sd_and_littlefs_profile_identity() {
    fs::FS sd(g_tempRoot / "sd", fs::MockNameSemantics::FatFs);
    fs::FS little(g_tempRoot / "little", fs::MockNameSemantics::ByteSensitive);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&sd, &little));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile(u8"École", 10)).success);
    const auto before = filesSnapshot();
    TEST_ASSERT_FALSE(manager.deleteProfileResult(u8"école").success());
    TEST_ASSERT_TRUE(before == filesSnapshot());
    V1ProfileManager reopened;
    TEST_ASSERT_TRUE(reopened.begin(&sd, &little));
    V1Profile loaded;
    TEST_ASSERT_TRUE(reopened.loadProfile(u8"École", loaded));
    TEST_ASSERT_TRUE(reopened.deleteProfileResult(u8"École").success());
}

void test_incomplete_delete_does_not_allow_an_alias_that_blocks_reboot() {
    fs::FS little(g_tempRoot / "little", fs::MockNameSemantics::ByteSensitive);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&little));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10)).success);
    const std::string stale = readFileToString(little, "/v1profiles/Road.json");
    TEST_ASSERT_TRUE(manager.deleteProfileResult("Road").success());
    writeFileFromString(little, "/v1profiles/Road.json", stale.c_str());
    const auto before = filesSnapshot();
    const auto saved = manager.saveProfile(makeProfile("road", 20), true);
    TEST_ASSERT_EQUAL(ProfileFailureReason::CanonicalCollision, saved.reason);
    TEST_ASSERT_TRUE(before == filesSnapshot());
    V1ProfileManager reopened;
    TEST_ASSERT_TRUE(reopened.begin(&little));
    TEST_ASSERT_TRUE(reopened.listProfilesResult().genuinelyEmpty);
    TEST_ASSERT_TRUE(reopened.saveProfile(makeProfile("Road", 20), true).success);
}

void test_unicode_sd_alias_is_rejected_without_mutation_on_every_store() {
    for (bool mirrored : {false, true}) {
        fs::FS primary(g_tempRoot / (mirrored ? "mirrored" : "single"), fs::MockNameSemantics::FatFs);
        fs::FS secondary(g_tempRoot / "secondary", fs::MockNameSemantics::ByteSensitive);
        V1ProfileManager manager;
        TEST_ASSERT_TRUE(manager.begin(&primary, mirrored ? &secondary : nullptr));
        TEST_ASSERT_TRUE(manager.saveProfile(makeProfile(u8"École Highway", 10, "retain original"), true).success);
        const auto before = filesSnapshot();
        for (bool createOnly : {false, true}) {
            const auto result = manager.saveProfile(makeProfile(u8"école Highway", 20, "must not replace"), createOnly);
            TEST_ASSERT_FALSE(result.success);
            TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::InvalidName), static_cast<int>(result.status));
            TEST_ASSERT_EQUAL(ProfileFailureReason::CanonicalCollision, result.reason);
            TEST_ASSERT_TRUE(before == filesSnapshot());
        }
        const auto rollbackCollision = manager.restoreProfileForTransaction(
            makeProfile(u8"école Highway", 20, "must not replace"));
        TEST_ASSERT_EQUAL(ProfileStorageStatus::InvalidName, rollbackCollision.status);
        TEST_ASSERT_EQUAL(ProfileFailureReason::CanonicalCollision, rollbackCollision.reason);
        TEST_ASSERT_TRUE(before == filesSnapshot());
        V1Profile loaded;
        TEST_ASSERT_TRUE(manager.loadProfile(u8"École Highway", loaded));
        TEST_ASSERT_EQUAL_STRING("retain original", loaded.description.c_str());
        TEST_ASSERT_EQUAL_UINT8(10, loaded.settings.bytes[0]);
        TEST_ASSERT_TRUE(manager.saveProfile(makeProfile(u8"École Highway", 30, "intentional update")).success);
        TEST_ASSERT_TRUE(manager.saveProfile(makeProfile(u8"école City", 40, "distinct UTF-8")).success);
        V1ProfileManager reopened;
        TEST_ASSERT_TRUE(reopened.begin(&primary, mirrored ? &secondary : nullptr));
        TEST_ASSERT_TRUE(reopened.loadProfile(u8"École Highway", loaded));
        TEST_ASSERT_EQUAL_STRING("intentional update", loaded.description.c_str());
        TEST_ASSERT_TRUE(reopened.loadProfile(u8"école City", loaded));
    }
}

void test_existing_unicode_aliases_defer_recovery_without_changing_payloads_or_sidecars() {
    for (bool interrupted : {false, true}) {
        fs::FS primary(g_tempRoot / (interrupted ? "pending_sd" : "live_sd"), fs::MockNameSemantics::FatFs);
        fs::FS secondary(g_tempRoot / (interrupted ? "pending_little" : "live_little"), fs::MockNameSemantics::ByteSensitive);
        V1ProfileManager original, offline;
        TEST_ASSERT_TRUE(original.begin(&primary));
        TEST_ASSERT_TRUE(offline.begin(&secondary));
        TEST_ASSERT_TRUE(original.saveProfile(makeProfile(u8"École Highway", 10, "original acknowledged")).success);
        TEST_ASSERT_TRUE(offline.saveProfile(makeProfile(u8"école Highway", 20, "offline acknowledged")).success);
        if (interrupted) {
            TEST_ASSERT_TRUE(primary.rename(u8"/v1profiles/École Highway.json", u8"/v1profiles/École Highway.json.bak"));
            writeFileFromString(primary, u8"/v1profiles/École Highway.json.tmp", "partial staged replacement");
        }
        const auto before = filesSnapshot();
        for (int boot = 0; boot < 2; ++boot) {
            V1ProfileManager reopened;
            TEST_ASSERT_FALSE(reopened.begin(&primary, &secondary));
            TEST_ASSERT_TRUE(before == filesSnapshot());
            reopened.serviceRecovery(mockMillis + 2000);
            TEST_ASSERT_TRUE(before == filesSnapshot());
        }
    }
}

void test_profile_collisions_follow_fatfs_unicode_codepoints() {
    TEST_ASSERT_TRUE(profileCanonicalNamesCollide(u8"École", u8"école"));
    TEST_ASSERT_TRUE(profileCanonicalNamesCollide(u8"Σ Road", u8"ς Road"));
    TEST_ASSERT_TRUE(profileCanonicalNamesCollide(u8"Я Road", u8"я Road"));
    // U+023A and U+2C65 fold together despite different UTF-8 byte lengths.
    TEST_ASSERT_TRUE(profileCanonicalNamesCollide(u8"Ⱥ Road", u8"ⱥ Road"));
    TEST_ASSERT_FALSE(profileCanonicalNamesCollide(u8"École", u8"école City"));
    TEST_ASSERT_FALSE(profileCanonicalNamesCollide(u8"École", u8"Ecole"));
    TEST_ASSERT_FALSE(profileCanonicalNamesCollide(u8"🚘 Road", u8"🚙 Road"));
    TEST_ASSERT_TRUE(profileCanonicalNamesCollide(u8"🚘 Road", u8"🚘 road"));
}

void test_sd_contention_returns_busy_for_every_profile_transaction() {
    fs::FS fs(g_tempRoot);
    StorageManager localStorage;
    localStorage.setFilesystem(&fs, true);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(localStorage));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10)).success);

    V1Profile loaded;
    std::vector<V1Profile> snapshot;
    for (int i = 0; i < 5; ++i) mock_queue_semaphore_take_result(pdFALSE);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Busy),
                          static_cast<int>(manager.listProfilesResult().status));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Busy),
                          static_cast<int>(manager.loadProfileResult("Road", loaded).status));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Busy),
                          static_cast<int>(manager.saveProfile(makeProfile("Other", 20)).status));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Busy),
                          static_cast<int>(manager.deleteProfileResult("Road", 0).status));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Busy),
                          static_cast<int>(manager.snapshotProfiles(snapshot).status));
}

void test_catalog_collection_allocation_failures_return_unavailable_without_throw_or_mutation() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "durable")).success);

    manager.utFailAllocation(V1ProfileAllocationFailurePoint::ListGrowth);
    const ProfileListResult list = manager.listProfilesResult();
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError),
                          static_cast<int>(list.status));
    TEST_ASSERT_EQUAL_UINT(0u, list.profiles.size());

    manager.utFailAllocation(V1ProfileAllocationFailurePoint::PageGrowth);
    const ProfilePageResult page = manager.listProfilesPageResult("", 10);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError),
                          static_cast<int>(page.status));
    TEST_ASSERT_EQUAL_UINT(0u, page.profiles.size());

    std::vector<V1Profile> snapshot;
    manager.utFailAllocation(V1ProfileAllocationFailurePoint::SnapshotGrowth);
    const ProfileOperationResult snapshotResult = manager.snapshotProfiles(snapshot);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError),
                          static_cast<int>(snapshotResult.status));
    TEST_ASSERT_EQUAL_UINT(0u, snapshot.size());

    V1Profile durable;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", durable));
    TEST_ASSERT_EQUAL_STRING("durable", durable.description.c_str());
}

void test_directory_read_errors_never_publish_a_complete_list_page_or_snapshot() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10)).success);
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Spare", 20)).success);

    StorageDirectoryTest::failRead(1);
    const ProfileListResult list = manager.listProfilesResult();
    TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, list.status);
    TEST_ASSERT_FALSE(list.genuinelyEmpty);
    TEST_ASSERT_TRUE(list.profiles.empty());

    // Cover both the main page walk and its separate collision-validation walk.
    for (size_t scan : {1u, 2u}) {
        StorageDirectoryTest::failRead(1, scan);
        const ProfilePageResult page = manager.listProfilesPageResult("", 1);
        TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, page.status);
        TEST_ASSERT_TRUE(page.profiles.empty());
        TEST_ASSERT_EQUAL_UINT(0, page.total);
    }

    StorageDirectoryTest::failRead(1);
    std::vector<V1Profile> snapshot;
    TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, manager.snapshotProfiles(snapshot).status);
    TEST_ASSERT_TRUE(snapshot.empty());
    TEST_ASSERT_EQUAL_UINT(2, manager.listProfilesResult().profiles.size());
}

void test_directory_read_error_blocks_normal_and_transaction_saves_without_mutation() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10)).success);
    const auto before = filesSnapshot();

    StorageDirectoryTest::failRead(1);
    TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError,
                      manager.saveProfile(makeProfile("Spare", 20)).status);
    TEST_ASSERT_TRUE(before == filesSnapshot());
    StorageDirectoryTest::failRead(1);
    TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError,
                      manager.restoreProfileForTransaction(makeProfile("Spare", 20)).status);
    TEST_ASSERT_TRUE(before == filesSnapshot());
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Spare", 20)).success);
}

void test_directory_read_error_defers_interrupted_save_recovery_until_retry() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager original;
    TEST_ASSERT_TRUE(original.begin(&fs));
    TEST_ASSERT_TRUE(original.saveProfile(makeProfile("Road", 10)).success);
    TEST_ASSERT_TRUE(fs.rename("/v1profiles/Road.json", "/v1profiles/Road.json.bak"));
    const auto before = filesSnapshot();

    StorageDirectoryTest::failRead(0);
    V1ProfileManager recovering;
    TEST_ASSERT_FALSE(recovering.begin(&fs));
    TEST_ASSERT_FALSE(recovering.isReady());
    TEST_ASSERT_TRUE(before == filesSnapshot());
    recovering.serviceRecovery(2000);
    TEST_ASSERT_TRUE(recovering.isReady());
    V1Profile restored;
    TEST_ASSERT_TRUE(recovering.loadProfile("Road", restored));
    TEST_ASSERT_EQUAL_UINT8(10, restored.settings.bytes[0]);
}

void test_directory_read_error_defers_mirror_preflight_and_page_before_mutation() {
    fs::FS primary(g_tempRoot / "sd");
    fs::FS secondary(g_tempRoot / "little");
    V1ProfileManager old;
    TEST_ASSERT_TRUE(old.begin(&primary));
    TEST_ASSERT_TRUE(old.saveProfile(makeProfile("Road", 10)).success);
    V1ProfileManager newer;
    TEST_ASSERT_TRUE(newer.begin(&secondary));
    TEST_ASSERT_TRUE(newer.saveProfile(makeProfile("Road", 20)).success);
    TEST_ASSERT_TRUE(newer.saveProfile(makeProfile("Road", 30)).success);
    const auto before = filesSnapshot();

    // Secondary and primary preflight, then secondary and primary page scans.
    for (size_t scan : {1u, 2u, 3u, 4u}) {
        StorageDirectoryTest::failRead(1, scan);
        V1ProfileManager recovering;
        TEST_ASSERT_FALSE(recovering.begin(&primary, &secondary));
        TEST_ASSERT_FALSE(recovering.isReady());
        TEST_ASSERT_TRUE(before == filesSnapshot());
    }
    V1ProfileManager recovered;
    TEST_ASSERT_TRUE(recovered.begin(&primary, &secondary));
    V1Profile selected;
    TEST_ASSERT_TRUE(recovered.loadProfile("Road", selected));
    TEST_ASSERT_EQUAL_UINT8(30, selected.settings.bytes[0]);
}

void test_save_scratch_allocation_failure_precedes_new_save_files() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));

    manager.utFailAllocation(V1ProfileAllocationFailurePoint::SaveScratch);
    const ProfileSaveResult result = manager.saveProfile(makeProfile("Road", 10, "candidate"));
    TEST_ASSERT_FALSE(result.success);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError),
                          static_cast<int>(result.status));
    TEST_ASSERT_EQUAL_STRING("Profile save scratch memory unavailable", result.error.c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json"));
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json.tmp"));
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json.meta"));
}

void test_unchanged_current_profile_mirrors_do_not_rewrite_metadata() {
    fs::FS sd(g_tempRoot / "sd");
    fs::FS little(g_tempRoot / "little");
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&sd, &little));
    for (size_t index = 0; index < V1_PROFILE_CATALOG_MAX_COUNT; ++index) {
        TEST_ASSERT_TRUE(manager.saveProfile(
            makeProfile(String("Road") + String(index), static_cast<uint8_t>(index))).success);
    }
    const auto before = filesSnapshot();

    fs::mock_reset_fs_rename_state();
    V1ProfileManager rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(&sd, &little));
    TEST_ASSERT_TRUE(before == filesSnapshot());
    TEST_ASSERT_EQUAL_UINT(V1_PROFILE_CATALOG_MAX_COUNT, rebooted.listProfiles().size());
    TEST_ASSERT_EQUAL_UINT(0u, fs::g_mock_fs_rename_state.renameCalls);
}

void test_matching_legacy_profile_mirrors_still_materialize_current_metadata() {
    fs::FS sd(g_tempRoot / "sd");
    fs::FS little(g_tempRoot / "little");
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&sd, &little));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10)).success);
    const std::string payload = readFileToString(sd, "/v1profiles/Road.json");
    const char* legacyForms[] = {nullptr, "{\"version\":1,\"deleted\":false}"};

    for (const char* legacy : legacyForms) {
        for (const unsigned legacyMask : {1u, 2u, 3u}) {
            const auto setLegacy = [&](fs::FS& filesystem) {
                if (legacy) {
                    writeFileFromString(filesystem, "/v1profiles/Road.json.meta", legacy);
                } else {
                    TEST_ASSERT_TRUE(filesystem.remove("/v1profiles/Road.json.meta"));
                }
            };
            if (legacyMask & 1u) setLegacy(sd);
            if (legacyMask & 2u) setLegacy(little);

            V1ProfileManager rebooted;
            TEST_ASSERT_TRUE(rebooted.begin(&sd, &little));
            for (fs::FS* filesystem : {&sd, &little}) {
                const ProfileSyncState state = readSyncState(*filesystem, "/v1profiles/Road.json");
                TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileSyncState::Status::Current),
                                      static_cast<int>(state.status));
                TEST_ASSERT_EQUAL_UINT32(1u, state.version);
                TEST_ASSERT_FALSE(state.deleted);
                TEST_ASSERT_EQUAL_STRING(payload.c_str(),
                                         readFileToString(*filesystem, "/v1profiles/Road.json").c_str());
            }
        }
    }
}

void test_matching_tombstones_skip_writes_only_when_both_payloads_are_absent() {
    fs::FS sd(g_tempRoot / "sd");
    fs::FS little(g_tempRoot / "little");
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&sd, &little));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10)).success);
    const std::string stalePayload = readFileToString(sd, "/v1profiles/Road.json");
    TEST_ASSERT_TRUE(manager.deleteProfileResult("Road").success());
    const auto cleanTombstones = filesSnapshot();

    for (const unsigned staleMask : {0u, 1u, 2u, 3u}) {
        if (staleMask & 1u) writeFileFromString(sd, "/v1profiles/Road.json", stalePayload.c_str());
        if (staleMask & 2u) writeFileFromString(little, "/v1profiles/Road.json", stalePayload.c_str());
        fs::mock_reset_fs_rename_state();

        V1ProfileManager rebooted;
        TEST_ASSERT_TRUE(rebooted.begin(&sd, &little));
        TEST_ASSERT_TRUE(cleanTombstones == filesSnapshot());
        TEST_ASSERT_TRUE(rebooted.listProfilesResult().genuinelyEmpty);
        if (staleMask == 0u) TEST_ASSERT_EQUAL_UINT(0u, fs::g_mock_fs_rename_state.renameCalls);
    }
}

void test_matching_profile_mirrors_still_clean_interrupted_metadata_promotions() {
    fs::FS sd(g_tempRoot / "sd");
    fs::FS little(g_tempRoot / "little");
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&sd, &little));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10)).success);
    const auto cleanMirrors = filesSnapshot();

    for (fs::FS* filesystem : {&sd, &little}) {
        for (const char* suffix : {".tmp", ".prev"}) {
            const String artifact = String("/v1profiles/Road.json.meta") + suffix;
            writeFileFromString(*filesystem, artifact.c_str(), "interrupted metadata promotion");
            V1ProfileManager recovering;
            TEST_ASSERT_TRUE(recovering.begin(&sd, &little));
            TEST_ASSERT_TRUE(cleanMirrors == filesSnapshot());

            fs::mock_reset_fs_rename_state();
            V1ProfileManager cleanReboot;
            TEST_ASSERT_TRUE(cleanReboot.begin(&sd, &little));
            TEST_ASSERT_TRUE(cleanMirrors == filesSnapshot());
            TEST_ASSERT_EQUAL_UINT(0u, fs::g_mock_fs_rename_state.renameCalls);
        }
    }
}

void test_littlefs_fallback_edits_and_deletion_reconcile_without_resurrection() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1ProfileManager fallback;
    TEST_ASSERT_TRUE(fallback.begin(&little));
    TEST_ASSERT_TRUE(fallback.saveProfile(makeProfile("Road", 10, "fallback-new")).success);

    StorageManager localStorage;
    localStorage.setFilesystem(&sd, true);
    localStorage.setLittleFS(&little);
    V1ProfileManager onSd;
    TEST_ASSERT_TRUE(onSd.begin(localStorage));
    V1Profile loaded;
    TEST_ASSERT_TRUE(onSd.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("fallback-new", loaded.description.c_str());

    TEST_ASSERT_TRUE(onSd.saveProfile(makeProfile("Road", 30, "sd-newer")).success);
    V1ProfileManager fallbackAgain;
    TEST_ASSERT_TRUE(fallbackAgain.begin(&little));
    TEST_ASSERT_TRUE(fallbackAgain.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("sd-newer", loaded.description.c_str());
    const std::string stalePayload = readFileToString(little, "/v1profiles/Road.json");
    TEST_ASSERT_TRUE(fallbackAgain.deleteProfile("Road"));

    // Simulate stale bytes surviving/reappearing after deletion. The durable
    // tombstone must hide them locally and remove them when SD returns.
    writeFileFromString(little, "/v1profiles/Road.json", stalePayload.c_str());
    V1ProfileManager interruptedFallback;
    TEST_ASSERT_TRUE(interruptedFallback.begin(&little));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(interruptedFallback.loadProfileResult("Road", loaded).status));
    TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(interruptedFallback.listProfiles().size()));

    V1ProfileManager sdReturns;
    TEST_ASSERT_TRUE(sdReturns.begin(localStorage));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(sdReturns.loadProfileResult("Road", loaded).status));
    TEST_ASSERT_FALSE(sd.exists("/v1profiles/Road.json"));
    TEST_ASSERT_FALSE(little.exists("/v1profiles/Road.json"));
}

void test_equal_generation_divergence_converges_to_offline_fallback_edit() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1ProfileManager sdOnly;
    TEST_ASSERT_TRUE(sdOnly.begin(&sd));
    TEST_ASSERT_TRUE(sdOnly.saveProfile(makeProfile("Road", 10, "sd-v1")).success);
    TEST_ASSERT_TRUE(sdOnly.saveProfile(makeProfile("Road", 20, "sd-v2")).success);

    V1ProfileManager fallbackOnly;
    TEST_ASSERT_TRUE(fallbackOnly.begin(&little));
    TEST_ASSERT_TRUE(fallbackOnly.saveProfile(makeProfile("Road", 10, "fallback-v1")).success);
    TEST_ASSERT_TRUE(fallbackOnly.saveProfile(makeProfile("Road", 30, "fallback-v2")).success);

    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    V1ProfileManager reconciled;
    TEST_ASSERT_TRUE(reconciled.begin(storage));

    V1Profile loaded;
    TEST_ASSERT_TRUE(reconciled.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("fallback-v2", loaded.description.c_str());

    V1ProfileManager fallbackAfter;
    TEST_ASSERT_TRUE(fallbackAfter.begin(&little));
    TEST_ASSERT_TRUE(fallbackAfter.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("fallback-v2", loaded.description.c_str());
    TEST_ASSERT_EQUAL_STRING(readFileToString(sd, "/v1profiles/Road.json").c_str(),
                             readFileToString(little, "/v1profiles/Road.json").c_str());
}

void test_corrupt_newer_profile_cannot_replace_valid_older_mirror() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1ProfileManager sdOnly;
    TEST_ASSERT_TRUE(sdOnly.begin(&sd));
    TEST_ASSERT_TRUE(sdOnly.saveProfile(makeProfile("Road", 10, "valid-sd")).success);

    V1ProfileManager fallbackOnly;
    TEST_ASSERT_TRUE(fallbackOnly.begin(&little));
    TEST_ASSERT_TRUE(fallbackOnly.saveProfile(makeProfile("Road", 20, "fallback-v1")).success);
    TEST_ASSERT_TRUE(fallbackOnly.saveProfile(makeProfile("Road", 30, "fallback-v2")).success);
    writeFileFromString(little, "/v1profiles/Road.json", "{corrupt-json");

    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    V1ProfileManager reconciled;
    TEST_ASSERT_TRUE(reconciled.begin(storage));

    V1Profile loaded;
    TEST_ASSERT_TRUE(reconciled.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("valid-sd", loaded.description.c_str());

    V1ProfileManager fallbackAfter;
    TEST_ASSERT_TRUE(fallbackAfter.begin(&little));
    TEST_ASSERT_TRUE(fallbackAfter.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("valid-sd", loaded.description.c_str());
}

void test_profile_sync_metadata_short_write_is_rejected() {
    fs::FS fs(g_tempRoot);
    ProfileSyncState state;
    state.version = 42;
    state.deleted = true;

    fs::mock_set_fs_write_budget(2);
    TEST_ASSERT_FALSE(writeSyncState(fs, "/v1profiles/Road.json", state));
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json.meta"));
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json.meta.tmp"));
}

void test_secondary_profile_save_failure_is_reported_and_rolls_back_both_copies() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(storage));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "existing")).success);

    fs::mock_reset_fs_rename_state();
    fs::mock_fail_rename_on_call(6); // secondary live-file promotion after its rollback snapshot
    const ProfileSaveResult saved = manager.saveProfile(makeProfile("Road", 20, "replacement"));
    TEST_ASSERT_FALSE(saved.success);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError), static_cast<int>(saved.status));

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("existing", loaded.description.c_str());

    fs::mock_reset_fs_rename_state();
    V1ProfileManager fallbackOnly;
    TEST_ASSERT_TRUE(fallbackOnly.begin(&little));
    TEST_ASSERT_TRUE(fallbackOnly.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("existing", loaded.description.c_str());
}

void test_secondary_tombstone_failure_is_reported_and_preserves_profile() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);

    V1ProfileManager fallback;
    TEST_ASSERT_TRUE(fallback.begin(&little));
    TEST_ASSERT_TRUE(fallback.saveProfile(makeProfile("Road", 10, "existing")).success);

    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(storage));

    fs::mock_reset_fs_rename_state();
    fs::mock_fail_rename_on_call(3); // first rename of the secondary metadata promotion
    const ProfileOperationResult deleted = manager.deleteProfileResult("Road");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError), static_cast<int>(deleted.status));

    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("existing", loaded.description.c_str());

    fs::mock_reset_fs_rename_state();
    V1ProfileManager afterReboot;
    TEST_ASSERT_TRUE(afterReboot.begin(storage));
    TEST_ASSERT_TRUE(afterReboot.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("existing", loaded.description.c_str());
    TEST_ASSERT_TRUE(sd.exists("/v1profiles/Road.json"));
    TEST_ASSERT_TRUE(little.exists("/v1profiles/Road.json"));
}

void test_existing_malformed_sync_metadata_fails_closed_without_resurrecting_json() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "preserved-bytes")).success);

    const char* corruptDocuments[] = {"{}", "{\"version\":2", "{\"version\":2,\"deleted\":false,\"extra\":1}"};
    for (const char* corrupt : corruptDocuments) {
        writeFileFromString(fs, "/v1profiles/Road.json.meta", corrupt);
        V1Profile loaded;
        TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Corrupt),
                              static_cast<int>(manager.loadProfileResult("Road", loaded).status));
        const ProfileListResult catalog = manager.listProfilesResult();
        TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Corrupt),
                              static_cast<int>(catalog.status));
        TEST_ASSERT_TRUE(fs.exists("/v1profiles/Road.json"));
    }
}

void test_sync_metadata_crc_mutation_and_oversize_fail_closed() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 20, "crc")).success);

    JsonDocument meta;
    File input = fs.open("/v1profiles/Road.json.meta", FILE_READ);
    TEST_ASSERT_TRUE(input);
    TEST_ASSERT_FALSE(deserializeJson(meta, input));
    input.close();
    meta["version"] = meta["version"].as<uint32_t>() + 1u; // Deliberately retain the old CRC.
    String mutated;
    serializeJson(meta, mutated);
    writeFileFromString(fs, "/v1profiles/Road.json.meta", mutated.c_str());
    V1Profile loaded;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Corrupt),
                          static_cast<int>(manager.loadProfileResult("Road", loaded).status));

    std::string oversized(PROFILE_SYNC_META_MAX_BYTES + 1, 'x');
    writeFileFromString(fs, "/v1profiles/Road.json.meta", oversized.c_str());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Corrupt),
                          static_cast<int>(manager.loadProfileResult("Road", loaded).status));
}

void test_valid_tombstone_remains_authoritative_when_json_removal_was_incomplete() {
    fs::FS fs(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&fs));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 30, "deleted")).success);
    const std::string staleJson = readFileToString(fs, "/v1profiles/Road.json");
    TEST_ASSERT_TRUE(manager.deleteProfileResult("Road").success());
    writeFileFromString(fs, "/v1profiles/Road.json", staleJson.c_str());

    V1Profile loaded;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(manager.loadProfileResult("Road", loaded).status));
    TEST_ASSERT_TRUE(manager.listProfilesResult().genuinelyEmpty);
}

void test_valid_profile_metadata_mirror_repairs_corrupt_primary_and_legacy_is_rewritten() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    StorageManager storage;
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);

    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(storage));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 40, "mirror")).success);
    writeFileFromString(sd, "/v1profiles/Road.json.meta", "{}");

    V1ProfileManager rebooted;
    TEST_ASSERT_TRUE(rebooted.begin(storage));
    V1Profile loaded;
    TEST_ASSERT_TRUE(rebooted.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("mirror", loaded.description.c_str());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileSyncState::Status::Current),
                          static_cast<int>(readSyncState(sd, "/v1profiles/Road.json").status));

    writeFileFromString(sd, "/v1profiles/Road.json.meta", "{\"version\":7,\"deleted\":false}");
    storage.setLittleFS(nullptr);
    V1ProfileManager legacy;
    TEST_ASSERT_TRUE(legacy.begin(storage));
    TEST_ASSERT_TRUE(legacy.loadProfile("Road", loaded));
    TEST_ASSERT_TRUE(legacy.saveProfile(makeProfile("Road", 50, "legacy-rewritten")).success);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileSyncState::Status::Current),
                          static_cast<int>(readSyncState(sd, "/v1profiles/Road.json").status));
}

void test_in_the_box_profile_file_roundtrip_integrity_and_v3_default() {
    fs::FS filesystem(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&filesystem));
    V1Profile profile = makeProfile("App Policy", 0x91, "app-owned policy");
    profile.inTheBox.bands[2] = {true, true};
    profile.inTheBox.boxes[2] = {true, 23900, 23900};
    profile.inTheBox.boxes[4].enabled = false;
    TEST_ASSERT_TRUE(manager.saveProfile(profile).success);
    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfile(profile.name, loaded));
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(profile.inTheBox, loaded.inTheBox));
    JsonDocument stored;
    TEST_ASSERT_FALSE(deserializeJson(stored, readFileToString(filesystem, "/v1profiles/App Policy.json")));
    stored["inTheBox"]["bands"]["k"]["muteOutside"] = false;
    String serialized;
    serializeJson(stored, serialized);
    writeFileFromString(filesystem, "/v1profiles/App Policy.json", serialized.c_str());
    TEST_ASSERT_FALSE(manager.loadProfile(profile.name, loaded));
    stored["schemaVersion"] = 3;
    stored.remove("inTheBox");
    uint32_t crc = 0;
    TEST_ASSERT_TRUE(profileDocumentCrc(stored, crc));
    stored["profileCrc32"] = crc;
    serialized = "";
    serializeJson(stored, serialized);
    writeFileFromString(filesystem, "/v1profiles/App Policy.json", serialized.c_str());
    TEST_ASSERT_TRUE(manager.loadProfile(profile.name, loaded));
    TEST_ASSERT_EQUAL_UINT8(4, loaded.schemaVersion);
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(V1InTheBoxSettings{}, loaded.inTheBox));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(profile.settings.bytes, loaded.settings.bytes, 6);
    TEST_ASSERT_TRUE(profile.detector == loaded.detector);
}

void test_in_the_box_parser_is_exact_and_preserves_output_on_invalid_input() {
    V1InTheBoxSettings initial;
    initial.bands[3].unmuteInside = true;
    JsonDocument document;
    appendV1InTheBoxSettings(document.to<JsonObject>(), initial);
    document["boxes"]["k"]["lowerMHz"] = 23900;
    V1InTheBoxSettings output;
    TEST_ASSERT_TRUE(parseV1InTheBoxSettings(document.as<JsonVariantConst>(), output));
    const V1InTheBoxSettings before = output;
    document["boxes"]["k"]["enabled"] = false;
    document["boxes"]["k"]["lowerMHz"] = 23899;
    TEST_ASSERT_FALSE(parseV1InTheBoxSettings(document.as<JsonVariantConst>(), output));
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(before, output));
    document["boxes"]["k"]["lowerMHz"] = 23900;
    document["bands"]["ka"]["unmuteInside"] = 1;
    TEST_ASSERT_FALSE(parseV1InTheBoxSettings(document.as<JsonVariantConst>(), output));
}

enum class MirrorRecoveryFault { None, Read, Memory, Write };

void exercise_deferred_profile_authority(MirrorRecoveryFault fault, bool deleted) {
    fs::FS sd(g_tempRoot / "sd");
    fs::FS little(g_tempRoot / "little");
    V1ProfileManager sdOnly, littleOnly;
    TEST_ASSERT_TRUE(sdOnly.begin(&sd));
    TEST_ASSERT_TRUE(littleOnly.begin(&little));
    TEST_ASSERT_TRUE(sdOnly.saveProfile(makeProfile("Road", 1, "older")).success);
    TEST_ASSERT_TRUE(littleOnly.saveProfile(makeProfile("Road", 2, "newer")).success);
    TEST_ASSERT_TRUE(littleOnly.saveProfile(makeProfile("Road", 3, "newest")).success);
    if (deleted) TEST_ASSERT_TRUE(littleOnly.deleteProfile("Road"));
    const auto original = filesSnapshot();
    StorageManager owner;
    owner.setFilesystem(&sd, true);
    owner.setLittleFS(&little);
    if (fault == MirrorRecoveryFault::Read) fs::mock_fail_next_read_open("/v1profiles/Road.json");
    if (fault == MirrorRecoveryFault::Memory) g_mock_heap_caps_fail_all_allocations = true;
    if (fault == MirrorRecoveryFault::Write) fs::mock_set_fs_write_budget(0);
    V1ProfileManager boot;
    TEST_ASSERT_EQUAL(fault == MirrorRecoveryFault::None, boot.begin(owner));
    g_mock_heap_caps_fail_all_allocations = false;
    fs::mock_reset_fs_write_budget();
    if (fault != MirrorRecoveryFault::None) {
        TEST_ASSERT_FALSE(boot.isReady());
        V1Profile rejected;
        TEST_ASSERT_FALSE(boot.loadProfileResult("Road", rejected).success());
        TEST_ASSERT_FALSE(boot.listProfilesResult().success());
        TEST_ASSERT_FALSE(boot.saveProfile(makeProfile("Road", 1, "stale edit")).success);
        TEST_ASSERT_FALSE(boot.deleteProfileResult("Road").success());
        TEST_ASSERT_TRUE(original == filesSnapshot());
        // Recovery never runs before the bounded retry deadline, even though
        // the fault has cleared. It publishes only the reconciled authority.
        boot.serviceRecovery(1999);
        TEST_ASSERT_FALSE(boot.isReady());
        boot.serviceRecovery(2000);
        TEST_ASSERT_TRUE(boot.isReady());
        TEST_ASSERT_EQUAL_UINT32(2, boot.catalogRevision());
    }
    V1Profile recovered;
    const auto result = boot.loadProfileResult("Road", recovered);
    TEST_ASSERT_EQUAL(deleted ? ProfileStorageStatus::NotFound : ProfileStorageStatus::Success,
                      result.status);
    if (!deleted) {
        TEST_ASSERT_EQUAL_UINT8(3, recovered.settings.bytes[0]);
        recovered.description = "Updated description";
        TEST_ASSERT_TRUE(boot.saveProfile(recovered).success);
    }
    V1ProfileManager reboot;
    TEST_ASSERT_TRUE(reboot.begin(owner));
    const auto persisted = reboot.loadProfileResult("Road", recovered);
    TEST_ASSERT_EQUAL(deleted ? ProfileStorageStatus::NotFound : ProfileStorageStatus::Success,
                      persisted.status);
    if (!deleted) TEST_ASSERT_EQUAL_UINT8(3, recovered.settings.bytes[0]);
}

void test_profile_authority_recovers_after_read_failure_without_stale_edit() {
    exercise_deferred_profile_authority(MirrorRecoveryFault::Read, false);
}
void test_profile_tombstone_recovers_after_read_failure_without_resurrection() {
    exercise_deferred_profile_authority(MirrorRecoveryFault::Read, true);
}
void test_profile_authority_recovers_after_memory_failure() {
    exercise_deferred_profile_authority(MirrorRecoveryFault::Memory, false);
}
void test_profile_tombstone_recovers_after_memory_failure() {
    exercise_deferred_profile_authority(MirrorRecoveryFault::Memory, true);
}
void test_profile_authority_recovers_after_reconcile_write_failure() {
    exercise_deferred_profile_authority(MirrorRecoveryFault::Write, false);
}
void test_profile_authority_without_fault_still_selects_newest() {
    exercise_deferred_profile_authority(MirrorRecoveryFault::None, false);
}
void test_profile_authority_without_fault_still_preserves_deletion() {
    exercise_deferred_profile_authority(MirrorRecoveryFault::None, true);
}

void exercise_persistent_profile_read_failure(bool newestOnSd) {
    fs::FS sd(g_tempRoot / "sd"), little(g_tempRoot / "little");
    V1ProfileManager sdOnly, littleOnly;
    TEST_ASSERT_TRUE(sdOnly.begin(&sd));
    TEST_ASSERT_TRUE(littleOnly.begin(&little));
    V1ProfileManager& older = newestOnSd ? littleOnly : sdOnly;
    V1ProfileManager& newer = newestOnSd ? sdOnly : littleOnly;
    TEST_ASSERT_TRUE(older.saveProfile(makeProfile("Road", 1, "older")).success);
    TEST_ASSERT_TRUE(newer.saveProfile(makeProfile("Road", 2, "newer")).success);
    TEST_ASSERT_TRUE(newer.saveProfile(makeProfile("Road", 3, "newest")).success);
    const auto original = filesSnapshot();
    StorageManager owner;
    owner.setFilesystem(&sd, true);
    owner.setLittleFS(&little);
    fs::mock_exists_uses_read_open(true); // Arduino FS::exists opens for reading.
    const auto unavailable = g_tempRoot / (newestOnSd ? "sd" : "little") / "v1profiles/Road.json";
    fs::mock_fail_read_opens_for_full_path(unavailable.c_str());

    V1ProfileManager boot;
    TEST_ASSERT_FALSE(boot.begin(owner));
    TEST_ASSERT_FALSE(boot.isReady());
    TEST_ASSERT_TRUE(original == filesSnapshot());
    boot.serviceRecovery(2000);
    TEST_ASSERT_FALSE(boot.isReady());
    TEST_ASSERT_TRUE(original == filesSnapshot());

    fs::mock_fail_read_opens_for_full_path(nullptr);
    boot.serviceRecovery(3000);
    TEST_ASSERT_TRUE(boot.isReady());
    V1Profile recovered;
    TEST_ASSERT_TRUE(boot.loadProfile("Road", recovered));
    TEST_ASSERT_EQUAL_UINT8(3, recovered.settings.bytes[0]);
    TEST_ASSERT_EQUAL_STRING("newest", recovered.description.c_str());
    V1ProfileManager reboot;
    TEST_ASSERT_TRUE(reboot.begin(owner));
    TEST_ASSERT_TRUE(reboot.loadProfile("Road", recovered));
    TEST_ASSERT_EQUAL_UINT8(3, recovered.settings.bytes[0]);
}

void test_reconcile_preserves_unreadable_newer_littlefs_until_retry() {
    exercise_persistent_profile_read_failure(false);
}

void test_reconcile_preserves_unreadable_newer_sd_until_retry() {
    exercise_persistent_profile_read_failure(true);
}

void test_periodic_profile_recovery_never_waits_for_sd_and_honors_backoff() {
    fs::FS fs(g_tempRoot);
    StorageManager owner;
    owner.setFilesystem(&fs, true);
    V1ProfileManager manager;
    mock_queue_semaphore_take_result(pdFALSE);
    TEST_ASSERT_FALSE(manager.begin(owner));
    mock_queue_semaphore_take_result(pdFALSE);
    manager.serviceRecovery(2000);
    TEST_ASSERT_FALSE(manager.isReady());
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_semaphore_state.lastTakeTimeout);
    const unsigned attempts = g_mock_semaphore_state.takeCalls;
    manager.serviceRecovery(2999);
    TEST_ASSERT_EQUAL_UINT32(attempts, g_mock_semaphore_state.takeCalls);
    manager.serviceRecovery(3000);
    TEST_ASSERT_TRUE(manager.isReady());
    TEST_ASSERT_EQUAL_UINT32(0, g_mock_semaphore_state.lastTakeTimeout);
    const unsigned recoveredAttempts = g_mock_semaphore_state.takeCalls;
    manager.serviceRecovery(60000);
    TEST_ASSERT_EQUAL_UINT32(recoveredAttempts, g_mock_semaphore_state.takeCalls);
}


// Each interruption is after an actual successful rename. No error return is
// delivered to the old owner, so only boot recovery can preserve the durable
// intent. Exercise both primary choices, every rename and each mount topology.
void assert_reconcile_rename_lifecycle(bool secondaryWins, bool deleted) {
    size_t renameCount = 0;
    for (size_t interruption = 0; interruption <= renameCount; ++interruption) {
        for (unsigned topology = 0; topology < (interruption == 0 ? 1u : 3u); ++topology) {
            const std::string suffix = std::to_string(secondaryWins) + "_" + std::to_string(deleted) +
                "_" + std::to_string(interruption) + "_" + std::to_string(topology);
            fs::FS sd(g_tempRoot / ("sd_" + suffix));
            fs::FS little(g_tempRoot / ("little_" + suffix));
            V1ProfileManager initial;
            TEST_ASSERT_TRUE(initial.begin(&sd, &little));
            TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 10, "original")).success);
            TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 20, "previous")).success);
            fs::FS* winner = secondaryWins ? &little : &sd;
            V1ProfileManager offline;
            TEST_ASSERT_TRUE(offline.begin(winner));
            if (deleted) TEST_ASSERT_TRUE(offline.deleteProfileResult("Road").success());
            else TEST_ASSERT_TRUE(offline.saveProfile(makeProfile("Road", 30, "acknowledged")).success);
            fs::mock_reset_fs_rename_state();
            if (interruption) fs::mock_reset_after_rename_on_call(interruption);
            bool reset = false;
            try {
                V1ProfileManager interrupted;
                TEST_ASSERT_TRUE(interrupted.begin(&sd, &little));
            } catch (const fs::SimulatedReset&) { reset = true; }
            if (interruption == 0) renameCount = fs::g_mock_fs_rename_state.renameCalls;
            else TEST_ASSERT_TRUE(reset);
            fs::mock_reset_fs_rename_state();
            fs::FS* bootPrimary = topology == 2 ? &little : &sd;
            fs::FS* bootSecondary = topology == 0 ? &little : nullptr;
            V1ProfileManager reboot;
            TEST_ASSERT_TRUE(reboot.begin(bootPrimary, bootSecondary));
            V1Profile actual;
            const auto loaded = reboot.loadProfileResult("Road", actual);
            const bool newestAvailable = topology == 0 || bootPrimary == winner;
            if (deleted && newestAvailable) {
                TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, loaded.status);
                TEST_ASSERT_TRUE(reboot.listProfilesResult().genuinelyEmpty);
            } else if (!deleted) {
                TEST_ASSERT_TRUE(loaded.success());
                if (newestAvailable) TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
                else TEST_ASSERT_TRUE(actual.description == "previous" || actual.description == "acknowledged");
            }
            // A temporarily absent winner can return later. Repeated recovery
            // must converge without resurrecting or reverting its prior ACK.
            for (unsigned repeat = 0; repeat != 2; ++repeat) {
                V1ProfileManager reunited;
                TEST_ASSERT_TRUE(reunited.begin(&sd, &little));
                const auto result = reunited.loadProfileResult("Road", actual);
                if (deleted) {
                    TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, result.status);
                    TEST_ASSERT_TRUE(reunited.listProfilesResult().genuinelyEmpty);
                } else {
                    TEST_ASSERT_TRUE(result.success());
                    TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
                    std::vector<V1Profile> exported;
                    TEST_ASSERT_TRUE(reunited.snapshotProfiles(exported).success());
                    TEST_ASSERT_EQUAL_UINT(1, exported.size());
                    TEST_ASSERT_EQUAL_STRING("acknowledged", exported[0].description.c_str());
                }
            }
        }
    }
    TEST_ASSERT_GREATER_THAN_UINT(0, renameCount);
}

void test_sd_acknowledged_edit_survives_every_reconcile_rename_and_mount_topology() {
    assert_reconcile_rename_lifecycle(false, false);
}
void test_littlefs_acknowledged_edit_survives_every_reconcile_rename_and_mount_topology() {
    assert_reconcile_rename_lifecycle(true, false);
}
void test_sd_acknowledged_delete_survives_every_reconcile_rename_and_mount_topology() {
    assert_reconcile_rename_lifecycle(false, true);
}
void test_littlefs_acknowledged_delete_survives_every_reconcile_rename_and_mount_topology() {
    assert_reconcile_rename_lifecycle(true, true);
}


void assert_user_mutation_rename_lifecycle(bool deleted, bool mirrored) {
    size_t renameCount = 0;
    for (size_t interruption = 0; interruption <= renameCount; ++interruption) {
        for (unsigned topology = 0; topology < (mirrored && interruption ? 3u : 1u); ++topology) {
            const std::string suffix = std::to_string(deleted) + "_" + std::to_string(mirrored) +
                "_" + std::to_string(interruption) + "_" + std::to_string(topology);
            fs::FS primary(g_tempRoot / ("mutate_" + suffix));
            fs::FS secondary(g_tempRoot / ("mirror_" + suffix));
            V1ProfileManager initial;
            TEST_ASSERT_TRUE(initial.begin(&primary, mirrored ? &secondary : nullptr));
            TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 10, "acknowledged")).success);
            fs::mock_reset_fs_rename_state();
            if (interruption) fs::mock_reset_after_rename_on_call(interruption);
            bool reset = false;
            try {
                if (deleted) TEST_ASSERT_TRUE(initial.deleteProfileResult("Road").success());
                else TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 20, "replacement")).success);
            } catch (const fs::SimulatedReset&) { reset = true; }
            if (!interruption) renameCount = fs::g_mock_fs_rename_state.renameCalls;
            else TEST_ASSERT_TRUE(reset);
            fs::mock_reset_fs_rename_state();
            V1ProfileManager reboot;
            const auto beforeReopen = filesSnapshot();
            const bool ready = reboot.begin(topology == 2 ? &secondary : &primary,
                mirrored && topology == 0 ? &secondary : nullptr);
            V1Profile actual;
            auto loaded = reboot.loadProfileResult("Road", actual);
            if (!ready) {
                // A participant interrupted before receiving the coordinator's
                // decision must retain both payloads until its peer returns.
                TEST_ASSERT_FALSE(deleted);
                TEST_ASSERT_EQUAL_UINT(2, topology);
                TEST_ASSERT_TRUE(secondary.exists("/v1profiles/Road.json.savepending"));
                TEST_ASSERT_TRUE(beforeReopen == filesSnapshot());
                TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, loaded.status);
            } else if (deleted) {
                TEST_ASSERT_TRUE(loaded.success() || loaded.status == ProfileStorageStatus::NotFound);
                if (loaded.success()) TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
            } else {
                TEST_ASSERT_TRUE(loaded.success());
                TEST_ASSERT_TRUE(actual.description == "acknowledged" || actual.description == "replacement");
            }
            V1ProfileManager reunited;
            TEST_ASSERT_TRUE(reunited.begin(&primary, mirrored ? &secondary : nullptr));
            loaded = reunited.loadProfileResult("Road", actual);
            TEST_ASSERT_TRUE(loaded.success() || (deleted && loaded.status == ProfileStorageStatus::NotFound));
            const auto stableFiles = filesSnapshot();
            V1ProfileManager repeated;
            TEST_ASSERT_TRUE(repeated.begin(&primary, mirrored ? &secondary : nullptr));
            TEST_ASSERT_TRUE(stableFiles == filesSnapshot());
        }
    }
    TEST_ASSERT_GREATER_THAN_UINT(0, renameCount);
}
void test_single_store_profile_save_and_delete_survive_every_rename() {
    assert_user_mutation_rename_lifecycle(false, false);
    assert_user_mutation_rename_lifecycle(true, false);
}
void test_mirrored_profile_save_and_delete_survive_every_rename_and_mount_topology() {
    assert_user_mutation_rename_lifecycle(false, true);
    assert_user_mutation_rename_lifecycle(true, true);
}


void test_payload_recovery_selects_the_interrupted_writer_not_an_older_leftover() {
    for (bool localSave : {false, true}) {
        fs::FS sd(g_tempRoot / (localSave ? "save_sd" : "copy_sd"));
        fs::FS little(g_tempRoot / (localSave ? "save_little" : "copy_little"));
        V1ProfileManager initial;
        TEST_ASSERT_TRUE(initial.begin(&sd, &little));
        TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 10, "stale")).success);
        V1ProfileManager offline;
        TEST_ASSERT_TRUE(offline.begin(localSave ? &little : &sd));
        if (!localSave) fs::mock_fail_next_remove("/v1profiles/Road.json.bak");
        TEST_ASSERT_TRUE(offline.saveProfile(makeProfile("Road", 20, "acknowledged")).success);
        if (localSave) {
            // Retain the prior mirror payload only when post-commit cleanup
            // fails; the acknowledged replacement itself is fully committed.
            fs::mock_fail_next_remove("/v1profiles/Road.json.prev");
            V1ProfileManager reconcile;
            TEST_ASSERT_TRUE(reconcile.begin(&sd, &little));
            TEST_ASSERT_TRUE(sd.exists("/v1profiles/Road.json.prev"));
        } else {
            TEST_ASSERT_TRUE(sd.exists("/v1profiles/Road.json.bak"));
            V1ProfileManager other;
            TEST_ASSERT_TRUE(other.begin(&little));
            TEST_ASSERT_TRUE(other.saveProfile(makeProfile("Road", 30, "other intermediate")).success);
            TEST_ASSERT_TRUE(other.saveProfile(makeProfile("Road", 40, "other latest")).success);
        }
        fs::mock_reset_after_rename_to((std::string(sd.mountpoint()) +
            (localSave ? "/v1profiles/Road.json.bak" : "/v1profiles/Road.json.prev")).c_str());
        bool reset = false;
        try {
            V1ProfileManager interrupted;
            if (localSave) {
                TEST_ASSERT_TRUE(interrupted.begin(&sd));
                interrupted.saveProfile(makeProfile("Road", 50, "uncommitted"));
            } else {
                interrupted.begin(&sd, &little);
            }
        } catch (const fs::SimulatedReset&) { reset = true; }
        TEST_ASSERT_TRUE(reset);
        TEST_ASSERT_EQUAL(!localSave, sd.exists("/v1profiles/Road.json.prev"));
        TEST_ASSERT_EQUAL(localSave, sd.exists("/v1profiles/Road.json.bak"));
        V1ProfileManager reboot;
        TEST_ASSERT_TRUE(reboot.begin(&sd));
        V1Profile actual;
        TEST_ASSERT_TRUE(reboot.loadProfile("Road", actual));
        TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
    }
}

void test_profile_failed_promotion_and_failed_rollback_preserve_latest_acknowledged_payload() {
    for (bool primaryIsSd : {true, false}) {
        for (bool mirrored : {false, true}) {
            size_t renameCount = 0;
            // Measure the real successful lifecycle, then fail each rename and
            // the immediately following rollback operation with fresh owners.
            for (size_t failure = 0; failure <= renameCount; ++failure) {
                const auto root = g_tempRoot / (std::to_string(primaryIsSd) + "_" +
                    std::to_string(mirrored) + "_" + std::to_string(failure));
                fs::FS primary(root / (primaryIsSd ? "sd" : "little"));
                fs::FS secondary(root / (primaryIsSd ? "little" : "sd"));
                V1ProfileManager initial;
                TEST_ASSERT_TRUE(initial.begin(&primary, &secondary));
                TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 10, "stale")).success);
                V1ProfileManager offline;
                TEST_ASSERT_TRUE(offline.begin(&secondary));
                TEST_ASSERT_TRUE(offline.saveProfile(makeProfile("Road", 20, "acknowledged")).success);
                fs::mock_fail_next_remove("/v1profiles/Road.json.prev");
                V1ProfileManager reconcile;
                TEST_ASSERT_TRUE(reconcile.begin(&primary, &secondary));
                TEST_ASSERT_TRUE(primary.exists("/v1profiles/Road.json.prev"));
                V1ProfileManager writer;
                TEST_ASSERT_TRUE(writer.begin(&primary, mirrored ? &secondary : nullptr));
                fs::mock_reset_fs_rename_state();
                if (failure) fs::mock_fail_rename_on_calls(failure, failure + 1u);
                const auto result = writer.saveProfile(makeProfile("Road", 30, "replacement"));
                if (failure == 0) renameCount = fs::g_mock_fs_rename_state.renameCalls;
                fs::mock_reset_fs_rename_state();
                V1Profile actual;
                // Direct recovery and a fresh boot must agree, including after
                // final-file verification / metadata / mirror compensation.
                TEST_ASSERT_TRUE(writer.loadProfile("Road", actual));
                TEST_ASSERT_EQUAL_STRING(result.success ? "replacement" : "acknowledged",
                                         actual.description.c_str());
                V1ProfileManager reboot;
                TEST_ASSERT_TRUE(reboot.begin(&primary, mirrored ? &secondary : nullptr));
                TEST_ASSERT_TRUE(reboot.loadProfile("Road", actual));
                TEST_ASSERT_EQUAL_STRING(result.success ? "replacement" : "acknowledged",
                                         actual.description.c_str());
                V1ProfileManager repeated;
                TEST_ASSERT_TRUE(repeated.begin(&primary, mirrored ? &secondary : nullptr));
                TEST_ASSERT_TRUE(repeated.loadProfile("Road", actual));
                TEST_ASSERT_EQUAL_STRING(result.success ? "replacement" : "acknowledged",
                                         actual.description.c_str());
            }
            TEST_ASSERT_GREATER_THAN_UINT(0, renameCount);
        }
    }
}

void test_profile_final_verification_error_and_failed_rollback_keep_save_authority() {
    fs::FS primary(g_tempRoot / "sd"), secondary(g_tempRoot / "little");
    V1ProfileManager initial;
    TEST_ASSERT_TRUE(initial.begin(&primary, &secondary));
    TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 10, "stale")).success);
    V1ProfileManager offline;
    TEST_ASSERT_TRUE(offline.begin(&secondary));
    TEST_ASSERT_TRUE(offline.saveProfile(makeProfile("Road", 20, "acknowledged")).success);
    fs::mock_fail_next_remove("/v1profiles/Road.json.prev");
    V1ProfileManager writer;
    TEST_ASSERT_TRUE(writer.begin(&primary, &secondary));
    TEST_ASSERT_TRUE(primary.exists("/v1profiles/Road.json.prev"));
    fs::g_mock_fs_rename_state.afterRename = [](const char* from, const char* to) {
        if (std::strcmp(from, "/v1profiles/Road.json.tmp") == 0 &&
            std::strcmp(to, "/v1profiles/Road.json") == 0) {
            fs::mock_fail_next_read_open("/v1profiles/Road.json");
            fs::mock_fail_next_rename();
            fs::g_mock_fs_rename_state.afterRename = nullptr;
        }
    };
    TEST_ASSERT_FALSE(writer.saveProfile(makeProfile("Road", 30, "rejected")).success);
    TEST_ASSERT_NULL(fs::g_mock_fs_rename_state.afterRename);
    fs::mock_reset_fs_rename_state();
    V1Profile actual;
    TEST_ASSERT_TRUE(writer.loadProfile("Road", actual));
    TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
    V1ProfileManager reboot;
    TEST_ASSERT_TRUE(reboot.begin(&primary, &secondary));
    TEST_ASSERT_TRUE(reboot.loadProfile("Road", actual));
    TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
}

void test_profile_cached_size_failure_never_selects_older_payload_or_metadata() {
    fs::FS filesystem(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&filesystem));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "stale")).success);
    fs::mock_fail_next_remove("/v1profiles/Road.json.meta.prev");
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 20, "acknowledged")).success);
    const auto committed = readSyncState(filesystem, "/v1profiles/Road.json");
    TEST_ASSERT_TRUE(filesystem.exists("/v1profiles/Road.json.meta.prev"));
    fs::mock_zero_file_size_for_full_path((g_tempRoot / "v1profiles/Road.json.meta").c_str());
    const auto withUnavailableCache = readSyncState(filesystem, "/v1profiles/Road.json");
    TEST_ASSERT_EQUAL_UINT32(committed.version, withUnavailableCache.version);
    fs::mock_zero_file_size_for_full_path((g_tempRoot / "v1profiles/Road.json").c_str());
    V1Profile actual;
    TEST_ASSERT_TRUE(manager.loadProfile("Road", actual));
    TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
    fs::mock_reset_fs_rename_state();
    fs::mock_fail_rename_on_calls(2, 3);
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile("Road", 30, "rejected")).success);
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_open_state();
    V1ProfileManager reboot;
    TEST_ASSERT_TRUE(reboot.begin(&filesystem));
    TEST_ASSERT_TRUE(reboot.loadProfile("Road", actual));
    TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
}

void test_payload_recovery_defers_unreadable_candidate_and_rejects_corrupt_or_staged_payloads() {
    fs::FS filesystem(g_tempRoot);
    V1ProfileManager initial;
    TEST_ASSERT_TRUE(initial.begin(&filesystem));
    TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 10, "acknowledged")).success);
    TEST_ASSERT_TRUE(filesystem.rename("/v1profiles/Road.json", "/v1profiles/Road.json.prev"));
    writeFileFromString(filesystem, "/v1profiles/Road.json.tmpsync", "not committed");
    fs::mock_fail_read_opens_for_full_path((g_tempRoot / "v1profiles/Road.json.prev").c_str());
    V1ProfileManager reboot;
    TEST_ASSERT_FALSE(reboot.begin(&filesystem));
    TEST_ASSERT_TRUE(filesystem.exists("/v1profiles/Road.json.prev"));
    fs::mock_reset_fs_open_state();
    writeFileFromString(filesystem, "/v1profiles/Road.json.prev", "corrupt payload");
    TEST_ASSERT_TRUE(reboot.begin(&filesystem));
    V1Profile actual;
    TEST_ASSERT_EQUAL(ProfileStorageStatus::Corrupt, reboot.loadProfileResult("Road", actual).status);
    TEST_ASSERT_FALSE(filesystem.exists("/v1profiles/Road.json"));
    TEST_ASSERT_FALSE(filesystem.exists("/v1profiles/Road.json.tmpsync"));
    TEST_ASSERT_TRUE(filesystem.remove("/v1profiles/Road.json.prev"));
    writeFileFromString(filesystem, "/v1profiles/Road.json.tmp", "not committed");
    TEST_ASSERT_TRUE(reboot.begin(&filesystem));
    TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, reboot.loadProfileResult("Road", actual).status);
}


void test_new_local_save_clears_obsolete_mirror_staging_before_owning_recovery() {
    fs::FS filesystem(g_tempRoot);
    V1ProfileManager manager;
    TEST_ASSERT_TRUE(manager.begin(&filesystem));
    TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "acknowledged")).success);
    writeFileFromString(filesystem, "/v1profiles/Road.json.tmpsync", "failed mirror cleanup");
    const auto before = filesSnapshot();
    fs::mock_fail_next_remove("/v1profiles/Road.json.tmpsync");
    TEST_ASSERT_FALSE(manager.saveProfile(makeProfile("Road", 20, "replacement")).success);
    TEST_ASSERT_TRUE(before == filesSnapshot());
    fs::mock_reset_after_rename_to((g_tempRoot / "v1profiles/Road.json.bak").c_str());
    bool reset = false;
    try { manager.saveProfile(makeProfile("Road", 20, "replacement")); }
    catch (const fs::SimulatedReset&) { reset = true; }
    TEST_ASSERT_TRUE(reset);
    TEST_ASSERT_FALSE(filesystem.exists("/v1profiles/Road.json.tmpsync"));
    V1ProfileManager reboot;
    TEST_ASSERT_TRUE(reboot.begin(&filesystem));
    V1Profile actual;
    TEST_ASSERT_TRUE(reboot.loadProfile("Road", actual));
    TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
}


void test_metadata_rollback_generations_and_tombstones_agree_before_and_after_restart() {
    for (bool deleted : {false, true}) {
        for (const char* newestSuffix : {".prev", ".bak"}) {
            fs::FS filesystem(g_tempRoot / (std::to_string(deleted) + newestSuffix));
            V1ProfileManager manager;
            TEST_ASSERT_TRUE(manager.begin(&filesystem));
            TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 10, "old")).success);
            const std::string older = readFileToString(filesystem, "/v1profiles/Road.json.meta");
            TEST_ASSERT_TRUE(manager.saveProfile(makeProfile("Road", 20, "acknowledged")).success);
            const std::string payload = readFileToString(filesystem, "/v1profiles/Road.json");
            if (deleted) TEST_ASSERT_TRUE(manager.deleteProfileResult("Road").success());
            const String newestPath = String("/v1profiles/Road.json.meta") + newestSuffix;
            const String olderPath = String("/v1profiles/Road.json.meta") +
                (std::strcmp(newestSuffix, ".prev") == 0 ? ".bak" : ".prev");
            TEST_ASSERT_TRUE(filesystem.rename("/v1profiles/Road.json.meta", newestPath));
            writeFileFromString(filesystem, olderPath.c_str(), older.c_str());
            if (deleted) writeFileFromString(filesystem, "/v1profiles/Road.json.prev", payload.c_str());
            else TEST_ASSERT_TRUE(filesystem.rename("/v1profiles/Road.json", "/v1profiles/Road.json.prev"));
            fs::mock_fail_read_opens_for_full_path((std::string(filesystem.mountpoint()) + newestPath.c_str()).c_str());
            V1Profile actual;
            TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, manager.loadProfileResult("Road", actual).status);
            TEST_ASSERT_FALSE(filesystem.exists("/v1profiles/Road.json"));
            fs::mock_reset_fs_open_state();
            // The existing owner must select the same authority as a fresh
            // boot; callers need not rerun begin() to use retained backups.
            const auto loaded = manager.loadProfileResult("Road", actual);
            if (deleted) {
                TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, loaded.status);
                TEST_ASSERT_FALSE(filesystem.exists("/v1profiles/Road.json"));
            } else {
                TEST_ASSERT_TRUE(loaded.success());
                TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
            }
            V1ProfileManager reboot;
            TEST_ASSERT_TRUE(reboot.begin(&filesystem));
            const auto rebooted = reboot.loadProfileResult("Road", actual);
            if (deleted) TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, rebooted.status);
            else {
                TEST_ASSERT_TRUE(rebooted.success());
                TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
            }
            TEST_ASSERT_EQUAL_UINT32(deleted ? 3u : 2u,
                readSyncState(filesystem, "/v1profiles/Road.json").version);
        }
    }
}

void test_recovery_candidates_validate_and_defer_without_publishing_temporary_files() {
    for (const char* suffix : {".prev", ".bak", ".syncbak"}) {
        fs::FS filesystem(g_tempRoot / (std::string("candidate") + suffix));
        V1ProfileManager initial;
        TEST_ASSERT_TRUE(initial.begin(&filesystem));
        TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 20, "acknowledged")).success);
        const String backup = String("/v1profiles/Road.json") + suffix;
        TEST_ASSERT_TRUE(filesystem.rename("/v1profiles/Road.json", backup));
        TEST_ASSERT_TRUE(filesystem.rename("/v1profiles/Road.json.meta", "/v1profiles/Road.json.meta.prev"));
        writeFileFromString(filesystem, "/v1profiles/Road.json.tmp", "incomplete payload");
        writeFileFromString(filesystem, "/v1profiles/Road.json.meta.tmp", "incomplete metadata");
        const std::string previousMeta = std::string(filesystem.mountpoint()) + "/v1profiles/Road.json.meta.prev";
        fs::mock_fail_read_opens_for_full_path(previousMeta.c_str());
        V1ProfileManager reboot;
        TEST_ASSERT_FALSE(reboot.begin(&filesystem));
        TEST_ASSERT_TRUE(filesystem.exists(backup));
        TEST_ASSERT_TRUE(filesystem.exists("/v1profiles/Road.json.meta.prev"));
        fs::mock_reset_fs_open_state();
        fs::mock_reset_after_rename_to((std::string(filesystem.mountpoint()) + "/v1profiles/Road.json.meta").c_str());
        bool reset = false;
        try { reboot.serviceRecovery(2000); } catch (const fs::SimulatedReset&) { reset = true; }
        TEST_ASSERT_TRUE(reset);
        fs::mock_reset_fs_rename_state();
        TEST_ASSERT_TRUE(reboot.begin(&filesystem));
        V1Profile actual;
        TEST_ASSERT_TRUE(reboot.loadProfile("Road", actual));
        TEST_ASSERT_EQUAL_STRING("acknowledged", actual.description.c_str());
        TEST_ASSERT_FALSE(filesystem.exists("/v1profiles/Road.json.tmp"));
        TEST_ASSERT_FALSE(filesystem.exists("/v1profiles/Road.json.meta.tmp"));
    }
}

void test_tombstone_rollback_prevents_all_payload_recovery_names_from_resurrecting() {
    fs::FS filesystem(g_tempRoot);
    V1ProfileManager initial;
    TEST_ASSERT_TRUE(initial.begin(&filesystem));
    TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 10)).success);
    const std::string payload = readFileToString(filesystem, "/v1profiles/Road.json");
    TEST_ASSERT_TRUE(initial.deleteProfileResult("Road").success());
    TEST_ASSERT_TRUE(filesystem.rename("/v1profiles/Road.json.meta", "/v1profiles/Road.json.meta.prev"));
    for (const char* suffix : {".prev", ".bak", ".syncbak", ".tmp", ".tmpsync"}) {
        writeFileFromString(filesystem, (String("/v1profiles/Road.json") + suffix).c_str(), payload.c_str());
    }
    V1ProfileManager reboot;
    TEST_ASSERT_TRUE(reboot.begin(&filesystem));
    V1Profile actual;
    TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, reboot.loadProfileResult("Road", actual).status);
    TEST_ASSERT_TRUE(reboot.listProfilesResult().genuinelyEmpty);
    TEST_ASSERT_FALSE(filesystem.exists("/v1profiles/Road.json"));
}

void test_corrupt_rollback_metadata_never_becomes_legacy_and_valid_live_stays_authoritative() {
    fs::FS filesystem(g_tempRoot);
    V1ProfileManager initial;
    TEST_ASSERT_TRUE(initial.begin(&filesystem));
    TEST_ASSERT_TRUE(initial.saveProfile(makeProfile("Road", 10)).success);
    const std::string metadata = readFileToString(filesystem, "/v1profiles/Road.json.meta");
    writeFileFromString(filesystem, "/v1profiles/Road.json.meta.prev", "corrupt");
    V1ProfileManager healthy;
    TEST_ASSERT_TRUE(healthy.begin(&filesystem));
    V1Profile actual;
    TEST_ASSERT_TRUE(healthy.loadProfile("Road", actual));
    TEST_ASSERT_TRUE(filesystem.remove("/v1profiles/Road.json.meta"));
    V1ProfileManager corrupt;
    TEST_ASSERT_TRUE(corrupt.begin(&filesystem));
    TEST_ASSERT_EQUAL(ProfileStorageStatus::Corrupt, corrupt.loadProfileResult("Road", actual).status);
    writeFileFromString(filesystem, "/v1profiles/Road.json.meta.prev", metadata.c_str());
    writeFileFromString(filesystem, "/v1profiles/Road.json.meta", "corrupt live");
    V1ProfileManager recovered;
    TEST_ASSERT_TRUE(recovered.begin(&filesystem));
    TEST_ASSERT_TRUE(recovered.loadProfile("Road", actual));
}

namespace {
enum class SaveFaultBoundary { Verification, PrimaryMetadata, MirrorMetadata, Commit };
SaveFaultBoundary saveFaultBoundary;
unsigned saveCompensationMask;
unsigned saveMetadataPromotions;
unsigned saveCommitMetadataCount;
bool saveFaultReached;

void injectSaveFailure(const char* from, const char* to) {
    const bool promoted = std::strcmp(from, "/v1profiles/Road.json.tmp") == 0 &&
                          std::strcmp(to, "/v1profiles/Road.json") == 0;
    const bool mirrored = std::strcmp(from, "/v1profiles/Road.json.tmpsync") == 0 &&
                          std::strcmp(to, "/v1profiles/Road.json") == 0;
    const bool metadata = std::strcmp(from, "/v1profiles/Road.json.meta.tmp") == 0 &&
                          std::strcmp(to, "/v1profiles/Road.json.meta") == 0;
    if (metadata) ++saveMetadataPromotions;
    if ((saveFaultBoundary == SaveFaultBoundary::Verification && promoted) ||
        (saveFaultBoundary == SaveFaultBoundary::PrimaryMetadata && promoted) ||
        (saveFaultBoundary == SaveFaultBoundary::MirrorMetadata && mirrored) ||
        (saveFaultBoundary == SaveFaultBoundary::Commit && metadata &&
         saveMetadataPromotions == saveCommitMetadataCount)) {
        saveFaultReached = true;
        fs::g_mock_fs_rename_state.afterRename = nullptr;
        if (saveFaultBoundary == SaveFaultBoundary::Commit) {
            const size_t next = fs::g_mock_fs_rename_state.renameCalls + 1u;
            fs::mock_fail_rename_on_calls(next, (saveCompensationMask & 2u) ? next + 1u : 0u);
        } else {
            fs::mock_fail_next_read_open(saveFaultBoundary == SaveFaultBoundary::Verification
                                            ? "/v1profiles/Road.json" : "/v1profiles/Road.json.meta.tmp");
            if (saveCompensationMask & 2u) fs::mock_fail_next_rename();
        }
        if (saveCompensationMask & 1u) fs::mock_fail_next_remove("/v1profiles/Road.json");
    }
}

void assertAcknowledged(V1ProfileManager& manager, const char* description) {
    V1Profile loaded;
    TEST_ASSERT_TRUE(manager.loadProfileResult("Road", loaded).success());
    TEST_ASSERT_EQUAL_STRING(description, loaded.description.c_str());
    std::vector<V1Profile> exported;
    TEST_ASSERT_TRUE(manager.snapshotProfiles(exported).success());
    TEST_ASSERT_EQUAL_UINT(1, exported.size());
    TEST_ASSERT_EQUAL_STRING(description, exported[0].description.c_str());
}
}

void test_failed_save_compensation_preserves_authority_through_load_reopen_and_next_mutation() {
    for (unsigned topology = 0; topology != 3; ++topology) {
        for (SaveFaultBoundary boundary : {SaveFaultBoundary::Verification, SaveFaultBoundary::PrimaryMetadata,
                                          SaveFaultBoundary::MirrorMetadata, SaveFaultBoundary::Commit}) {
            if (boundary == SaveFaultBoundary::MirrorMetadata && topology != 2) continue;
            for (unsigned mask = 0; mask != 4; ++mask) {
                const auto root = g_tempRoot / (std::to_string(topology) + "_" +
                    std::to_string(static_cast<unsigned>(boundary)) + "_" + std::to_string(mask));
                fs::FS primary(root / (topology == 0 ? "little" : "sd"));
                fs::FS secondary(root / "mirror");
                StorageManager store;
                store.setFilesystem(&primary, topology != 0);
                if (topology == 2) store.setLittleFS(&secondary);
                V1ProfileManager writer;
                TEST_ASSERT_TRUE(writer.begin(store));
                TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 10, "acknowledged")).success);
                saveFaultBoundary = boundary;
                saveCompensationMask = mask;
                saveMetadataPromotions = 0;
                saveCommitMetadataCount = topology == 2 ? 2u : 1u;
                saveFaultReached = false;
                fs::g_mock_fs_rename_state.afterRename = injectSaveFailure;
                TEST_ASSERT_FALSE(writer.saveProfile(makeProfile("Road", 20, "rejected")).success);
                TEST_ASSERT_TRUE(saveFaultReached);
                fs::mock_reset_fs_rename_state();
                fs::mock_reset_fs_remove_state();
                fs::mock_reset_fs_open_state();
                assertAcknowledged(writer, "acknowledged");
                V1ProfileManager reboot;
                TEST_ASSERT_TRUE(reboot.begin(store));
                assertAcknowledged(reboot, "acknowledged");
                // Replacing after recovery may retire the old backup only
                // after the acknowledged payload has been restored as live.
                TEST_ASSERT_TRUE(reboot.saveProfile(makeProfile("Road", 30, "next acknowledged")).success);
                V1ProfileManager repeated;
                TEST_ASSERT_TRUE(repeated.begin(store));
                assertAcknowledged(repeated, "next acknowledged");
                TEST_ASSERT_TRUE(repeated.deleteProfileResult("Road").success());
                TEST_ASSERT_TRUE(repeated.begin(store));
                TEST_ASSERT_TRUE(repeated.listProfilesResult().genuinelyEmpty);
            }
        }
    }
}

void test_unresolved_failed_save_blocks_candidate_and_preserves_backup_until_recovery() {
    fs::FS primary(g_tempRoot);
    V1ProfileManager writer;
    TEST_ASSERT_TRUE(writer.begin(&primary));
    TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 10, "acknowledged")).success);
    saveFaultBoundary = SaveFaultBoundary::Verification;
    saveCompensationMask = 3;
    fs::g_mock_fs_rename_state.afterRename = injectSaveFailure;
    TEST_ASSERT_FALSE(writer.saveProfile(makeProfile("Road", 20, "rejected")).success);
    fs::mock_reset_fs_rename_state();
    TEST_ASSERT_TRUE(primary.exists("/v1profiles/Road.json.bak"));
    TEST_ASSERT_TRUE(primary.exists("/v1profiles/Road.json.savepending"));
    const auto retained = filesSnapshot();
    V1Profile loaded = makeProfile("Untouched", 99, "sentinel");
    fs::mock_fail_next_remove("/v1profiles/Road.json");
    TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, writer.loadProfileResult("Road", loaded).status);
    TEST_ASSERT_EQUAL_STRING("sentinel", loaded.description.c_str());
    TEST_ASSERT_TRUE(retained == filesSnapshot());
    fs::mock_fail_next_remove("/v1profiles/Road.json");
    V1ProfileManager reboot;
    TEST_ASSERT_FALSE(reboot.begin(&primary));
    TEST_ASSERT_TRUE(retained == filesSnapshot());
    fs::mock_fail_next_remove("/v1profiles/Road.json");
    TEST_ASSERT_FALSE(writer.saveProfile(makeProfile("Road", 30, "must wait")).success);
    TEST_ASSERT_TRUE(retained == filesSnapshot());
    fs::mock_fail_next_remove("/v1profiles/Road.json");
    TEST_ASSERT_FALSE(writer.deleteProfileResult("Road").success());
    TEST_ASSERT_TRUE(retained == filesSnapshot());
    fs::mock_reset_fs_remove_state();
    TEST_ASSERT_TRUE(reboot.begin(&primary));
    assertAcknowledged(reboot, "acknowledged");
}

void test_save_commit_witness_survives_mirror_finalization_failure_and_peer_return() {
    fs::FS primary(g_tempRoot / "sd"), secondary(g_tempRoot / "little");
    V1ProfileManager writer;
    TEST_ASSERT_TRUE(writer.begin(&primary, &secondary));
    TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 10, "previous")).success);
    fs::g_mock_fs_rename_state.afterRename = [](const char* from, const char* to) {
        if (std::strcmp(from, "/v1profiles/Road.json.savepending") == 0 &&
            std::strcmp(to, "/v1profiles/Road.json.savecommitted") == 0) {
            fs::g_mock_fs_rename_state.afterRename = nullptr;
            fs::mock_fail_next_rename();
        }
    };
    TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 20, "acknowledged")).success);
    fs::mock_reset_fs_rename_state();
    TEST_ASSERT_TRUE(primary.exists("/v1profiles/Road.json.savecommitted"));
    TEST_ASSERT_TRUE(secondary.exists("/v1profiles/Road.json.savepending"));
    const auto retained = filesSnapshot();
    V1ProfileManager participant;
    TEST_ASSERT_FALSE(participant.begin(&secondary));
    TEST_ASSERT_TRUE(retained == filesSnapshot());
    V1ProfileManager coordinator;
    TEST_ASSERT_TRUE(coordinator.begin(&primary));
    assertAcknowledged(coordinator, "acknowledged");
    TEST_ASSERT_FALSE(coordinator.saveProfile(makeProfile("Road", 30, "must wait")).success);
    TEST_ASSERT_FALSE(coordinator.deleteProfileResult("Road").success());
    TEST_ASSERT_TRUE(coordinator.saveProfile(makeProfile("Other", 10, "independent")).success);
    TEST_ASSERT_TRUE(coordinator.deleteProfileResult("Other").success());
    TEST_ASSERT_TRUE(primary.exists("/v1profiles/Road.json.savecommitted"));
    V1ProfileManager reunited;
    TEST_ASSERT_TRUE(reunited.begin(&primary, &secondary));
    assertAcknowledged(reunited, "acknowledged");
    TEST_ASSERT_TRUE(participant.begin(&secondary));
    assertAcknowledged(participant, "acknowledged");
    TEST_ASSERT_TRUE(coordinator.begin(&primary));
    assertAcknowledged(coordinator, "acknowledged");
    TEST_ASSERT_TRUE(reunited.saveProfile(makeProfile("Road", 30, "later")).success);
    TEST_ASSERT_TRUE(participant.begin(&secondary));
    assertAcknowledged(participant, "later");
    TEST_ASSERT_TRUE(reunited.deleteProfileResult("Road").success());
    TEST_ASSERT_TRUE(participant.begin(&secondary));
    TEST_ASSERT_TRUE(participant.listProfilesResult().genuinelyEmpty);
}

void test_acknowledged_save_cleanup_failures_never_restore_older_payload() {
    for (const char* suffix : {".bak", ".syncbak", ".savecommitted"}) {
        fs::FS primary(g_tempRoot / (std::string("sd") + suffix));
        fs::FS secondary(g_tempRoot / (std::string("little") + suffix));
        V1ProfileManager writer;
        TEST_ASSERT_TRUE(writer.begin(&primary, &secondary));
        TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 10, "previous")).success);
        const String failPath = String("/v1profiles/Road.json") + suffix;
        fs::mock_fail_next_remove(failPath.c_str());
        TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 20, "acknowledged")).success);
        fs::mock_reset_fs_remove_state();
        // A completed healthy commit is usable on either store independently,
        // even when optional artifact cleanup did not finish.
        for (fs::FS* filesystem : {&primary, &secondary}) {
            V1ProfileManager independent;
            TEST_ASSERT_TRUE(independent.begin(filesystem));
            assertAcknowledged(independent, "acknowledged");
        }
        TEST_ASSERT_TRUE(writer.begin(&primary, &secondary));
        TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 30, "later")).success);
        assertAcknowledged(writer, "later");
    }
}

void test_failed_creation_and_tombstone_recreation_never_publish_rejected_payload() {
    for (bool mirrored : {false, true}) {
        for (bool deleted : {false, true}) {
            const auto root = g_tempRoot / (std::to_string(mirrored) + "_" + std::to_string(deleted));
            fs::FS primary(root / "primary"), secondary(root / "secondary");
            V1ProfileManager writer;
            TEST_ASSERT_TRUE(writer.begin(&primary, mirrored ? &secondary : nullptr));
            if (deleted) {
                TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 10, "old")).success);
                TEST_ASSERT_TRUE(writer.deleteProfileResult("Road").success());
            }
            const auto previous = readSyncState(primary, "/v1profiles/Road.json");
            saveFaultBoundary = SaveFaultBoundary::Verification;
            saveCompensationMask = 3;
            fs::g_mock_fs_rename_state.afterRename = injectSaveFailure;
            TEST_ASSERT_FALSE(writer.saveProfile(makeProfile("Road", 20, "rejected")).success);
            fs::mock_reset_fs_rename_state();
            fs::mock_reset_fs_remove_state();
            V1Profile loaded;
            TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, writer.loadProfileResult("Road", loaded).status);
            V1ProfileManager reboot;
            TEST_ASSERT_TRUE(reboot.begin(&primary, mirrored ? &secondary : nullptr));
            TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, reboot.loadProfileResult("Road", loaded).status);
            TEST_ASSERT_TRUE(reboot.listProfilesResult().genuinelyEmpty);
            const auto recovered = readSyncState(primary, "/v1profiles/Road.json");
            TEST_ASSERT_EQUAL_UINT32(previous.version, recovered.version);
            TEST_ASSERT_EQUAL(previous.deleted, recovered.deleted);
            TEST_ASSERT_TRUE(reboot.saveProfile(makeProfile("Road", 30, "acknowledged")).success);
            assertAcknowledged(reboot, "acknowledged");
        }
    }
}

void test_unreadable_or_corrupt_save_intent_preserves_authority_and_other_profile_reads() {
    fs::FS primary(g_tempRoot);
    V1ProfileManager writer;
    TEST_ASSERT_TRUE(writer.begin(&primary));
    TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 10, "acknowledged")).success);
    TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Other", 10, "unaffected")).success);
    saveFaultBoundary = SaveFaultBoundary::Verification;
    saveCompensationMask = 3;
    fs::g_mock_fs_rename_state.afterRename = injectSaveFailure;
    TEST_ASSERT_FALSE(writer.saveProfile(makeProfile("Road", 20, "rejected")).success);
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_remove_state();
    const auto before = filesSnapshot();
    const auto intentPath = g_tempRoot / "v1profiles/Road.json.savepending";
    fs::mock_fail_read_opens_for_full_path(intentPath.c_str());
    V1Profile loaded;
    TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, writer.loadProfileResult("Road", loaded).status);
    TEST_ASSERT_TRUE(writer.loadProfileResult("Other", loaded).success());
    TEST_ASSERT_EQUAL_STRING("unaffected", loaded.description.c_str());
    TEST_ASSERT_FALSE(writer.listProfilesResult().success());
    V1ProfileManager reboot;
    TEST_ASSERT_FALSE(reboot.begin(&primary));
    TEST_ASSERT_TRUE(before == filesSnapshot());
    fs::mock_reset_fs_open_state();
    const std::string valid = readFileToString(primary, "/v1profiles/Road.json.savepending");
    {
        File file = primary.open("/v1profiles/Road.json.savepending", FILE_WRITE);
        TEST_ASSERT_EQUAL_UINT(3, file.print("bad"));
    }
    const auto corrupt = filesSnapshot();
    TEST_ASSERT_EQUAL(ProfileStorageStatus::IoError, writer.loadProfileResult("Road", loaded).status);
    TEST_ASSERT_FALSE(reboot.begin(&primary));
    TEST_ASSERT_TRUE(corrupt == filesSnapshot());
    {
        File file = primary.open("/v1profiles/Road.json.savepending", FILE_WRITE);
        TEST_ASSERT_EQUAL_UINT(valid.size(), file.write(reinterpret_cast<const uint8_t*>(valid.data()), valid.size()));
    }
    TEST_ASSERT_TRUE(reboot.begin(&primary));
    TEST_ASSERT_TRUE(reboot.loadProfileResult("Road", loaded).success());
    TEST_ASSERT_EQUAL_STRING("acknowledged", loaded.description.c_str());
}

void test_save_intent_preparation_failure_precedes_profile_mutation() {
    for (bool interrupted : {false, true}) {
        fs::FS primary(g_tempRoot / (interrupted ? "interrupted" : "verify"));
        V1ProfileManager writer;
        TEST_ASSERT_TRUE(writer.begin(&primary));
        TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 10, "acknowledged")).success);
        if (interrupted) {
            // Intent publication precedes the first payload mutation.
            fs::mock_reset_after_rename_to((std::string(primary.mountpoint()) +
                "/v1profiles/Road.json.savepending").c_str());
            bool reset = false;
            try { writer.saveProfile(makeProfile("Road", 20, "rejected")); }
            catch (const fs::SimulatedReset&) { reset = true; }
            TEST_ASSERT_TRUE(reset);
            fs::mock_reset_fs_rename_state();
        } else {
            fs::mock_fail_next_read_open("/v1profiles/Road.json.saveintent.tmp");
            TEST_ASSERT_FALSE(writer.saveProfile(makeProfile("Road", 20, "rejected")).success);
        }
        V1ProfileManager reboot;
        TEST_ASSERT_TRUE(reboot.begin(&primary));
        assertAcknowledged(reboot, "acknowledged");
        TEST_ASSERT_TRUE(reboot.saveProfile(makeProfile("Road", 30, "later")).success);
        assertAcknowledged(reboot, "later");
    }
}

void test_detached_store_transactions_reconcile_after_commit_cleanup_failure() {
    for (bool pendingLaterSave : {false, true}) {
        const auto root = g_tempRoot / (pendingLaterSave ? "pending" : "committed");
        fs::FS sd(root / "sd"), little(root / "little");
        V1ProfileManager paired;
        TEST_ASSERT_TRUE(paired.begin(&sd, &little));
        TEST_ASSERT_TRUE(paired.saveProfile(makeProfile("Road", 10, "previous")).success);
        fs::mock_fail_next_remove_for_full_path((std::string(sd.mountpoint()) +
            "/v1profiles/Road.json.savecommitted").c_str());
        TEST_ASSERT_TRUE(paired.saveProfile(makeProfile("Road", 20, "paired acknowledged")).success);
        TEST_ASSERT_TRUE(sd.exists("/v1profiles/Road.json.savecommitted"));
        TEST_ASSERT_FALSE(little.exists("/v1profiles/Road.json.savecommitted"));
        V1ProfileManager detached;
        TEST_ASSERT_TRUE(detached.begin(&little));
        if (!pendingLaterSave) {
            fs::mock_fail_next_remove_for_full_path((std::string(little.mountpoint()) +
                "/v1profiles/Road.json.savecommitted").c_str());
        }
        TEST_ASSERT_TRUE(detached.saveProfile(makeProfile("Road", 30, "offline acknowledged")).success);
        if (pendingLaterSave) {
            saveFaultBoundary = SaveFaultBoundary::Verification;
            saveCompensationMask = 3;
            fs::g_mock_fs_rename_state.afterRename = injectSaveFailure;
            TEST_ASSERT_FALSE(detached.saveProfile(makeProfile("Road", 40, "offline rejected")).success);
            fs::mock_reset_fs_rename_state();
            fs::mock_reset_fs_remove_state();
            TEST_ASSERT_TRUE(little.exists("/v1profiles/Road.json.savepending"));
        } else {
            TEST_ASSERT_TRUE(little.exists("/v1profiles/Road.json.savecommitted"));
        }
        V1ProfileManager reunited;
        TEST_ASSERT_TRUE(reunited.begin(&sd, &little));
        assertAcknowledged(reunited, "offline acknowledged");
        TEST_ASSERT_TRUE(detached.begin(&little));
        assertAcknowledged(detached, "offline acknowledged");
        TEST_ASSERT_TRUE(reunited.saveProfile(makeProfile("Road", 50, "later paired")).success);
        TEST_ASSERT_TRUE(reunited.begin(&sd, &little));
        assertAcknowledged(reunited, "later paired");
    }
}

void test_partial_secondary_save_intent_never_authorizes_profile_mutation() {
    fs::FS primary(g_tempRoot / "sd"), secondary(g_tempRoot / "little");
    V1ProfileManager writer;
    TEST_ASSERT_TRUE(writer.begin(&primary, &secondary));
    TEST_ASSERT_TRUE(writer.saveProfile(makeProfile("Road", 10, "acknowledged")).success);
    const auto primaryPayload = readFileToString(primary, "/v1profiles/Road.json");
    const auto secondaryPayload = readFileToString(secondary, "/v1profiles/Road.json");
    fs::g_mock_fs_rename_state.afterRename = [](const char* from, const char* to) {
        if (std::strcmp(from, "/v1profiles/Road.json.saveintent.tmp") == 0 &&
            std::strcmp(to, "/v1profiles/Road.json.savepending") == 0) {
            fs::g_mock_fs_rename_state.afterRename = nullptr;
            fs::mock_set_fs_write_budget(16);
        }
    };
    TEST_ASSERT_FALSE(writer.saveProfile(makeProfile("Road", 20, "rejected")).success);
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_write_budget();
    TEST_ASSERT_EQUAL_STRING(primaryPayload.c_str(), readFileToString(primary, "/v1profiles/Road.json").c_str());
    TEST_ASSERT_EQUAL_STRING(secondaryPayload.c_str(), readFileToString(secondary, "/v1profiles/Road.json").c_str());
    V1ProfileManager reboot;
    TEST_ASSERT_TRUE(reboot.begin(&primary, &secondary));
    assertAcknowledged(reboot, "acknowledged");
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_profile_result_constructors_default_to_no_failure_reason);
    RUN_TEST(test_real_save_handler_adapter_store_preserve_create_edit_and_conflicts);
    RUN_TEST(test_guarded_http_edit_preserves_newer_and_recreated_profiles);
    RUN_TEST(test_guarded_http_edit_rejects_different_payload_at_equal_generation);
    RUN_TEST(test_corrupt_catalog_alias_is_not_a_save_conflict_through_real_adapter);
    RUN_TEST(test_real_save_adapter_metadata_failure_never_enters_store_or_requests_backup);
    RUN_TEST(test_real_save_adapter_keeps_ordinary_io_failure_separate_from_conflicts);
    RUN_TEST(test_detached_store_transactions_reconcile_after_commit_cleanup_failure);
    RUN_TEST(test_partial_secondary_save_intent_never_authorizes_profile_mutation);
    RUN_TEST(test_failed_creation_and_tombstone_recreation_never_publish_rejected_payload);
    RUN_TEST(test_unreadable_or_corrupt_save_intent_preserves_authority_and_other_profile_reads);
    RUN_TEST(test_save_intent_preparation_failure_precedes_profile_mutation);
    RUN_TEST(test_failed_save_compensation_preserves_authority_through_load_reopen_and_next_mutation);
    RUN_TEST(test_unresolved_failed_save_blocks_candidate_and_preserves_backup_until_recovery);
    RUN_TEST(test_save_commit_witness_survives_mirror_finalization_failure_and_peer_return);
    RUN_TEST(test_acknowledged_save_cleanup_failures_never_restore_older_payload);
    RUN_TEST(test_sd_acknowledged_edit_survives_every_reconcile_rename_and_mount_topology);
    RUN_TEST(test_littlefs_acknowledged_edit_survives_every_reconcile_rename_and_mount_topology);
    RUN_TEST(test_sd_acknowledged_delete_survives_every_reconcile_rename_and_mount_topology);
    RUN_TEST(test_littlefs_acknowledged_delete_survives_every_reconcile_rename_and_mount_topology);
    RUN_TEST(test_single_store_profile_save_and_delete_survive_every_rename);
    RUN_TEST(test_mirrored_profile_save_and_delete_survive_every_rename_and_mount_topology);
    RUN_TEST(test_payload_recovery_selects_the_interrupted_writer_not_an_older_leftover);
    RUN_TEST(test_profile_failed_promotion_and_failed_rollback_preserve_latest_acknowledged_payload);
    RUN_TEST(test_profile_final_verification_error_and_failed_rollback_keep_save_authority);
    RUN_TEST(test_profile_cached_size_failure_never_selects_older_payload_or_metadata);
    RUN_TEST(test_payload_recovery_defers_unreadable_candidate_and_rejects_corrupt_or_staged_payloads);
    RUN_TEST(test_new_local_save_clears_obsolete_mirror_staging_before_owning_recovery);
    RUN_TEST(test_metadata_rollback_generations_and_tombstones_agree_before_and_after_restart);
    RUN_TEST(test_recovery_candidates_validate_and_defer_without_publishing_temporary_files);
    RUN_TEST(test_tombstone_rollback_prevents_all_payload_recovery_names_from_resurrecting);
    RUN_TEST(test_corrupt_rollback_metadata_never_becomes_legacy_and_valid_live_stays_authoritative);
    RUN_TEST(test_directory_read_errors_never_publish_a_complete_list_page_or_snapshot);
    RUN_TEST(test_directory_read_error_blocks_normal_and_transaction_saves_without_mutation);
    RUN_TEST(test_directory_read_error_defers_interrupted_save_recovery_until_retry);
    RUN_TEST(test_directory_read_error_defers_mirror_preflight_and_page_before_mutation);
    RUN_TEST(test_periodic_profile_recovery_never_waits_for_sd_and_honors_backoff);
    RUN_TEST(test_profile_authority_recovers_after_read_failure_without_stale_edit);
    RUN_TEST(test_profile_tombstone_recovers_after_read_failure_without_resurrection);
    RUN_TEST(test_profile_authority_recovers_after_memory_failure);
    RUN_TEST(test_profile_tombstone_recovers_after_memory_failure);
    RUN_TEST(test_profile_authority_recovers_after_reconcile_write_failure);
    RUN_TEST(test_profile_authority_without_fault_still_selects_newest);
    RUN_TEST(test_profile_authority_without_fault_still_preserves_deletion);
    RUN_TEST(test_reconcile_preserves_unreadable_newer_littlefs_until_retry);
    RUN_TEST(test_reconcile_preserves_unreadable_newer_sd_until_retry);

    RUN_TEST(test_in_the_box_profile_file_roundtrip_integrity_and_v3_default);
    RUN_TEST(test_in_the_box_parser_is_exact_and_preserves_output_on_invalid_input);
    RUN_TEST(test_save_profile_short_write_new_file_leaves_no_live_json);
    RUN_TEST(test_save_profile_short_write_existing_file_preserves_previous_profile);
    RUN_TEST(test_save_profile_normal_path_still_succeeds);
    RUN_TEST(test_secondary_profile_directory_failure_stops_readiness_without_deleting_unrelated_data);
    RUN_TEST(test_maximum_description_and_64_definitions_fit_but_one_extra_byte_preserves_live_profile);
    RUN_TEST(test_schema_v3_detector_policy_round_trips_with_authoritative_raw_bytes);
    RUN_TEST(test_detector_configuration_rejects_half_zero_sweep_without_mutating_output);
    RUN_TEST(test_genuine_schema_v2_profile_migrates_without_reinterpretation);
    RUN_TEST(test_schema_v3_rejects_crc_valid_unknown_missing_or_conflicting_readable_fields);
    RUN_TEST(test_schema_v2_mixed_markers_crc_omissions_and_malformed_policy_reject_atomically);
    RUN_TEST(test_profile_storage_preserves_historical_crc_for_index_f5);
    RUN_TEST(test_exact_legacy_profile_without_schema_or_crc_remains_backward_readable);
    RUN_TEST(test_persisted_legacy_profile_shape_is_strict_and_never_mutates_output);
    RUN_TEST(test_save_requires_final_file_reopen_and_crc_validation);
    RUN_TEST(test_unreadable_existing_primary_or_mirror_save_preserves_both_originals);
    RUN_TEST(test_delete_does_not_misclassify_unreadable_payload_or_backup_as_missing);
    RUN_TEST(test_load_profile_rejects_invalid_raw_bytes_without_mutating_output);
    RUN_TEST(test_json_to_settings_rejects_invalid_raw_bytes_without_mutating_output);
    RUN_TEST(test_json_to_settings_strictly_validates_human_readable_fields_without_mutation);
    RUN_TEST(test_conflicting_legacy_human_metadata_is_rejected_without_rewriting_raw_bytes);
    RUN_TEST(test_json_to_settings_requires_redundant_raw_and_readable_fields_to_match);
    RUN_TEST(test_captured_base_bytes_preserve_reserved_bits_through_edit_save_and_reload);
    RUN_TEST(test_malformed_base_bytes_are_rejected_without_partial_mutation);
    RUN_TEST(test_v41039_photo_settings_round_trip_through_json);
    RUN_TEST(test_path_like_name_is_rejected_without_creating_a_profile);
    RUN_TEST(test_profile_name_contract_rejects_hidden_long_blank_and_canonical_collisions);
    RUN_TEST(test_alias_delete_cannot_split_sd_and_littlefs_profile_identity);
    RUN_TEST(test_incomplete_delete_does_not_allow_an_alias_that_blocks_reboot);
    RUN_TEST(test_unicode_sd_alias_is_rejected_without_mutation_on_every_store);
    RUN_TEST(test_existing_unicode_aliases_defer_recovery_without_changing_payloads_or_sidecars);
    RUN_TEST(test_profile_collisions_follow_fatfs_unicode_codepoints);
    RUN_TEST(test_sd_contention_returns_busy_for_every_profile_transaction);
    RUN_TEST(test_catalog_collection_allocation_failures_return_unavailable_without_throw_or_mutation);
    RUN_TEST(test_save_scratch_allocation_failure_precedes_new_save_files);
    RUN_TEST(test_unchanged_current_profile_mirrors_do_not_rewrite_metadata);
    RUN_TEST(test_matching_legacy_profile_mirrors_still_materialize_current_metadata);
    RUN_TEST(test_matching_tombstones_skip_writes_only_when_both_payloads_are_absent);
    RUN_TEST(test_matching_profile_mirrors_still_clean_interrupted_metadata_promotions);
    RUN_TEST(test_littlefs_fallback_edits_and_deletion_reconcile_without_resurrection);
    RUN_TEST(test_equal_generation_divergence_converges_to_offline_fallback_edit);
    RUN_TEST(test_corrupt_newer_profile_cannot_replace_valid_older_mirror);
    RUN_TEST(test_profile_sync_metadata_short_write_is_rejected);
    RUN_TEST(test_secondary_profile_save_failure_is_reported_and_rolls_back_both_copies);
    RUN_TEST(test_secondary_tombstone_failure_is_reported_and_preserves_profile);
    RUN_TEST(test_existing_malformed_sync_metadata_fails_closed_without_resurrecting_json);
    RUN_TEST(test_sync_metadata_crc_mutation_and_oversize_fail_closed);
    RUN_TEST(test_valid_tombstone_remains_authoritative_when_json_removal_was_incomplete);
    RUN_TEST(test_valid_profile_metadata_mirror_repairs_corrupt_primary_and_legacy_is_rewritten);
    RUN_TEST(test_cursor_pages_keep_grandfathered_over_limit_catalog_discoverable_and_prunable);
    RUN_TEST(test_reconcile_over_limit_union_preserves_authority_and_allows_maintenance_pruning);
    RUN_TEST(test_over_limit_union_read_failure_still_blocks_stale_authority_until_recovery);
    RUN_TEST(test_retired_profile_history_does_not_block_supported_live_catalog_reconciliation);
    RUN_TEST(test_reconcile_psram_unavailable_never_overwrites_newer_profile_or_tombstone);
    RUN_TEST(test_secondary_rollback_path_allocation_failure_precedes_every_store_mutation);
    RUN_TEST(test_profile_sync_generation_exhaustion_preserves_live_profile_and_tombstone_state);
    RUN_TEST(test_create_only_save_preserves_existing_profile);
    RUN_TEST(test_profile_reconcile_generation_exhaustion_does_not_choose_or_overwrite_either_copy);
    RUN_TEST(test_interrupted_save_recovery_uses_bounded_scans_and_never_replaces_live_profile);
    RUN_TEST(test_load_existing_profile_open_failure_preserves_live_and_backup);
    RUN_TEST(test_load_open_based_exists_failure_preserves_live_and_backup);
    RUN_TEST(test_load_legacy_open_based_exists_failure_preserves_live_and_backup);
    RUN_TEST(test_load_stat_error_preserves_files_and_output);
    RUN_TEST(test_load_profile_recovers_backup_when_main_is_missing);
    return UNITY_END();
}
