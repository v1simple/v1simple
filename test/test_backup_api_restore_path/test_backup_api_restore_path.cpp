#include <unity.h>

#include <cstring>
#include <string>

#include "../mocks/mock_heap_caps_state.h"
#include "../mocks/esp_heap_caps.h"
#include "../../src/psram_json_document.h"
#include "../../src/modules/wifi/backup_api_service.h"

#ifndef ARDUINO
SerialClass Serial;
#endif

unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

namespace BackupPayloadBuilder {

bool isRecognizedBackupType(const char* type) {
    return type != nullptr &&
           (std::strcmp(type, "v1simple_backup") == 0 ||
            std::strcmp(type, "v1simple_sd_backup") == 0);
}

uint32_t computeBackupCrc32(const JsonDocument&) {
    return 0x12345678u;
}

}  // namespace BackupPayloadBuilder

namespace BackupApiService {

bool sendCachedBackupSnapshot(WebServer& server,
                              BackupSnapshotCache& /*cache*/,
                              uint32_t /*settingsRevision*/,
                              uint32_t /*profileRevision*/,
                              BackupSnapshotBuildFn /*buildSnapshot*/,
                              void* /*buildCtx*/,
                              uint32_t (*/*millisFn*/)(void* ctx),
                              void* /*millisCtx*/) {
    server.sendHeader("Content-Disposition", "attachment; filename=\"v1simple_backup.json\"");
    server.send(200, "application/json", "{\"cached\":true}");
    return true;
}

}  // namespace BackupApiService

#include "../../src/modules/wifi/backup_api_service.cpp"

namespace {

bool responseContains(const WebServer& server, const char* needle) {
    return std::strstr(server.lastBody.c_str(), needle) != nullptr;
}

struct FakeRuntime {
    bool applyBackupReturn = true;
    int applyBackupCalls = 0;
    int syncAfterRestoreCalls = 0;
    int buildDocumentCalls = 0;
    int profilesRestored = 0;
    bool lastFullRestore = false;
    String lastBackupType;
};

BackupApiService::BackupRuntime makeRuntime(FakeRuntime& runtime) {
    BackupApiService::BackupRuntime apiRuntime;
    apiRuntime.ctx = &runtime;
    apiRuntime.getBackupRevision = [](void* /*ctx*/) -> uint32_t { return 7; };
    apiRuntime.getCatalogRevision = [](void* /*ctx*/) -> uint32_t { return 9; };
    apiRuntime.buildDocument = [](JsonDocument& doc, uint32_t snapshotMs, void* ctx) {
        auto* fakeRuntime = static_cast<FakeRuntime*>(ctx);
        fakeRuntime->buildDocumentCalls++;
        doc["_type"] = "v1simple_backup";
        doc["timestamp"] = snapshotMs;
        return BackupApiService::BackupSnapshotBuildResult{true};
    };
    apiRuntime.applyBackup = [](const JsonDocument& doc,
                                bool fullRestore,
                                int& profilesRestored,
                                void* ctx) {
        auto* fakeRuntime = static_cast<FakeRuntime*>(ctx);
        fakeRuntime->applyBackupCalls++;
        fakeRuntime->lastFullRestore = fullRestore;
        fakeRuntime->lastBackupType = doc["_type"].as<const char*>() ?
                                          doc["_type"].as<const char*>() :
                                          "";
        profilesRestored = fakeRuntime->profilesRestored;
        return fakeRuntime->applyBackupReturn;
    };
    apiRuntime.syncAfterRestore = [](void* ctx) {
        static_cast<FakeRuntime*>(ctx)->syncAfterRestoreCalls++;
    };
    return apiRuntime;
}

}  // namespace

void setUp() {
    mockMillis = 1000;
    mockMicros = 1000000;
    mock_reset_heap_caps();
}

void tearDown() {}

uint32_t fixedMillis(void* /*ctx*/) {
    return 4321;
}

void test_backup_default_uses_cached_snapshot_without_passwords() {
    WebServer server(80);
    BackupApiService::BackupSnapshotCache cache;
    FakeRuntime runtime;

    BackupApiService::handleApiBackup(server,
                                      cache,
                                      makeRuntime(runtime),
                                      nullptr,
                                      nullptr,
                                      fixedMillis,
                                      nullptr);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_TRUE(responseContains(server, "\"cached\":true"));
    TEST_ASSERT_EQUAL_STRING(
        "attachment; filename=\"v1simple_backup.json\"",
        server.sentHeader("Content-Disposition").c_str());
}

void test_backup_legacy_include_passwords_query_still_returns_sanitized_cached_export() {
    WebServer server(80);
    BackupApiService::BackupSnapshotCache cache;
    FakeRuntime runtime;
    server.setArg("includePasswords", "1");

    BackupApiService::handleApiBackup(server,
                                      cache,
                                      makeRuntime(runtime),
                                      nullptr,
                                      nullptr,
                                      fixedMillis,
                                      nullptr);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_TRUE(responseContains(server, "\"cached\":true"));
    TEST_ASSERT_EQUAL_STRING(
        "attachment; filename=\"v1simple_backup.json\"",
        server.sentHeader("Content-Disposition").c_str());
}

void test_restore_missing_body_returns_400_without_apply_or_sync() {
    for (const size_t size : {size_t{0}, size_t{1}}) {
        WebServer server(80);
        FakeRuntime runtime;
        BackupApiService::handleApiRestoreBody(
            server, makeRuntime(runtime), nullptr, size, nullptr, nullptr, nullptr, nullptr);

        TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
        TEST_ASSERT_TRUE(responseContains(server, size == 0 ? "Invalid JSON" : "No JSON body provided"));
        TEST_ASSERT_EQUAL_INT(0, runtime.applyBackupCalls);
        TEST_ASSERT_EQUAL_INT(0, runtime.syncAfterRestoreCalls);
    }
}

void test_restore_exact_span_rejects_nul_and_suffix_without_mutation() {
    const std::string valid = "{\"_type\":\"v1simple_backup\",\"brightness\":77}";
    for (const std::string suffix : {std::string("junk"), std::string("\0hidden", 7)}) {
        const std::string bytes = valid + suffix;
        for (const bool includeSuffix : {false, true}) {
            WebServer server(80);
            FakeRuntime runtime;
            server.setArg("plain", "must not be read");
            BackupApiService::handleApiRestoreBody(
                server, makeRuntime(runtime), reinterpret_cast<const uint8_t*>(bytes.data()),
                includeSuffix ? bytes.size() : valid.size(), nullptr, nullptr, nullptr, nullptr);
            TEST_ASSERT_EQUAL_INT(includeSuffix ? 400 : 200, server.lastStatusCode);
            TEST_ASSERT_EQUAL_INT(includeSuffix ? 0 : 1, runtime.applyBackupCalls);
            TEST_ASSERT_EQUAL_INT(includeSuffix ? 0 : 1, runtime.syncAfterRestoreCalls);
        }
    }
}

void test_restore_rate_limit_rejects_before_ui_activity_or_mutation() {
    WebServer server(80);
    FakeRuntime runtime;
    const char body[] = "{\"_type\":\"v1simple_backup\",\"brightness\":77}";
    int activityCalls = 0;
    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime), reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1u,
        [](void*) { return false; }, nullptr,
        [](void* ctx) { ++*static_cast<int*>(ctx); }, &activityCalls);
    TEST_ASSERT_EQUAL_INT(0, server.sendCount);
    TEST_ASSERT_EQUAL_INT(0, activityCalls);
    TEST_ASSERT_EQUAL_INT(0, runtime.applyBackupCalls);
    TEST_ASSERT_EQUAL_INT(0, runtime.syncAfterRestoreCalls);
}

// The 128 KB restore cap is a semantic/application limit, not a transport
// bound — WebServer has already buffered the body by the time the handler runs.
// It still has to reject oversize bodies before parsing or restoring anything.
void test_restore_oversize_body_returns_413_without_parse_apply_or_sync() {
    WebServer server(80);
    FakeRuntime runtime;

    std::string body = "{\"_type\":\"v1simple_backup\",\"pad\":\"";
    body.append(128 * 1024, 'x');
    body += "\"}";
    const String requestBody = String(body.c_str());

    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime),
        reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(413, server.lastStatusCode);
    TEST_ASSERT_TRUE(responseContains(server, "Body too large"));
    TEST_ASSERT_EQUAL_INT(0, runtime.applyBackupCalls);
    TEST_ASSERT_EQUAL_INT(0, runtime.syncAfterRestoreCalls);
}

// A body sitting exactly on the cap must still restore, so the check cannot
// regress into an off-by-one that rejects legitimate backups.
void test_restore_body_exactly_at_cap_still_applies() {
    WebServer server(80);
    FakeRuntime runtime;

    // Three padding fields keep each individual JSON string under ArduinoJson's
    // 64 KB per-string limit while the whole body lands exactly on the cap.
    const std::string prefix = "{\"_type\":\"v1simple_backup\"";
    const std::string keys[3] = {",\"p0\":\"", ",\"p1\":\"", ",\"p2\":\""};
    size_t overhead = prefix.size() + 1 /* closing brace */;
    for (const std::string& key : keys) {
        overhead += key.size() + 1 /* closing quote */;
    }

    const size_t fillerTotal = 128 * 1024 - overhead;
    std::string body = prefix;
    for (size_t i = 0; i < 3; ++i) {
        const size_t chunk = (i == 0) ? fillerTotal - 2 * (fillerTotal / 3) : fillerTotal / 3;
        body += keys[i];
        body.append(chunk, 'x');
        body += "\"";
    }
    body += "}";

    TEST_ASSERT_EQUAL_UINT32(128u * 1024u, static_cast<uint32_t>(body.size()));
    const String requestBody = String(body.c_str());

    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime),
        reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, runtime.applyBackupCalls);
    TEST_ASSERT_EQUAL_INT(1, runtime.syncAfterRestoreCalls);
}

void test_restore_invalid_json_returns_400_without_apply_or_sync() {
    WebServer server(80);
    FakeRuntime runtime;
    const String requestBody = "{bad";

    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime),
        reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    TEST_ASSERT_TRUE(responseContains(server, "Invalid JSON"));
    TEST_ASSERT_EQUAL_INT(0, runtime.applyBackupCalls);
    TEST_ASSERT_EQUAL_INT(0, runtime.syncAfterRestoreCalls);
}

void test_restore_invalid_backup_type_returns_400_without_apply_or_sync() {
    WebServer server(80);
    FakeRuntime runtime;
    const String requestBody = "{\"_type\":\"unsupported\",\"brightness\":77}";

    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime),
        reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    TEST_ASSERT_TRUE(responseContains(server, "Invalid backup format"));
    TEST_ASSERT_EQUAL_INT(0, runtime.applyBackupCalls);
    TEST_ASSERT_EQUAL_INT(0, runtime.syncAfterRestoreCalls);
}

void test_restore_crc_mismatch_returns_400_without_delegating_apply() {
    WebServer server(80);
    FakeRuntime runtime;
    const String requestBody = "{\"_type\":\"v1simple_backup\",\"_crc32\":1,\"brightness\":77}";

    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime),
        reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    TEST_ASSERT_TRUE(responseContains(server, "checksum mismatch"));
    TEST_ASSERT_EQUAL_INT(0, runtime.applyBackupCalls);
    TEST_ASSERT_EQUAL_INT(0, runtime.syncAfterRestoreCalls);
}

void test_restore_present_markers_never_downgrade_to_legacy_absence() {
    const std::string futureBackup = R"({"_type":"v1simple_backup","_version":)" +
        std::to_string(SD_BACKUP_VERSION + 1) + R"(,"brightness":77})";
    const char* invalidBodies[] = {
        "{\"_type\":null,\"brightness\":77}",
        "{\"_type\":12,\"brightness\":77}",
        "{\"_type\":\"v1simple_backup\",\"_crc32\":null,\"brightness\":77}",
        "{\"_type\":\"v1simple_backup\",\"_crc32\":\"0\",\"brightness\":77}",
        "{\"_type\":\"v1simple_backup\",\"_crc32\":-1,\"brightness\":77}",
        "{\"_type\":\"v1simple_backup\",\"_crc32\":1.5,\"brightness\":77}",
        "{\"_type\":\"v1simple_backup\",\"_version\":null,\"brightness\":77}",
        "{\"_type\":\"v1simple_backup\",\"_version\":\"20\",\"brightness\":77}",
        "{\"_type\":\"v1simple_backup\",\"_version\":-1,\"brightness\":77}",
        "{\"_type\":\"v1simple_backup\",\"_version\":1.5,\"brightness\":77}",
        futureBackup.c_str(),
        "{\"_type\":\"v1simple_backup\",\"_version\":2147483647,\"brightness\":77}",
    };
    for (const char* body : invalidBodies) {
        WebServer server(80);
        FakeRuntime runtime;
        const String requestBody = body;
        BackupApiService::handleApiRestoreBody(
            server, makeRuntime(runtime),
            reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);
        TEST_ASSERT_EQUAL_INT_MESSAGE(400, server.lastStatusCode, body);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, runtime.applyBackupCalls, body);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, runtime.syncAfterRestoreCalls, body);
    }
}

void test_restore_apply_failure_returns_500_and_skips_sync() {
    WebServer server(80);
    FakeRuntime runtime;
    runtime.applyBackupReturn = false;
    const String requestBody = "{\"_type\":\"v1simple_backup\",\"brightness\":77}";

    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime),
        reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_TRUE(responseContains(server, "Failed to persist restored settings"));
    TEST_ASSERT_EQUAL_INT(1, runtime.applyBackupCalls);
    TEST_ASSERT_TRUE(runtime.lastFullRestore);
    TEST_ASSERT_EQUAL_STRING("v1simple_backup", runtime.lastBackupType.c_str());
    TEST_ASSERT_EQUAL_INT(0, runtime.syncAfterRestoreCalls);
}

void test_restore_success_syncs_runtime_and_reports_profiles_restored() {
    WebServer server(80);
    FakeRuntime runtime;
    runtime.profilesRestored = 2;
    const String requestBody = "{\"_type\":\"v1simple_backup\",\"brightness\":77}";

    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime),
        reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_TRUE(responseContains(server, "\"success\":true"));
    TEST_ASSERT_TRUE(responseContains(server, "Settings restored successfully (2 profiles)"));
    TEST_ASSERT_EQUAL_INT(1, runtime.applyBackupCalls);
    TEST_ASSERT_TRUE(runtime.lastFullRestore);
    TEST_ASSERT_EQUAL_STRING("v1simple_backup", runtime.lastBackupType.c_str());
    TEST_ASSERT_EQUAL_INT(1, runtime.syncAfterRestoreCalls);
}

void test_restore_success_uses_psram_only_json_allocator() {
    WebServer server(80);
    FakeRuntime runtime;
    const String requestBody = "{\"_type\":\"v1simple_backup\",\"profiles\":["
        "{\"name\":\"A\",\"settings\":{\"byte0\":1}},"
        "{\"name\":\"B\",\"settings\":{\"byte0\":2}}]}";

    mock_reset_heap_caps_tracking();
    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime),
        reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, runtime.applyBackupCalls);
    TEST_ASSERT_GREATER_THAN_UINT32(0u, g_mock_heap_caps_malloc_calls);
    TEST_ASSERT_EQUAL_UINT32(PsramJson::kCaps, g_mock_heap_caps_last_malloc_caps);
    TEST_ASSERT_EQUAL_UINT32(0u, g_mock_heap_caps_outstanding_allocations);
}

void test_restore_psram_exhaustion_returns_503_without_apply_or_sync() {
    WebServer server(80);
    FakeRuntime runtime;
    const String requestBody = "{\"_type\":\"v1simple_backup\",\"brightness\":77}";

    g_mock_heap_caps_fail_all_allocations = true;
    BackupApiService::handleApiRestoreBody(
        server, makeRuntime(runtime),
        reinterpret_cast<const uint8_t*>(requestBody.c_str()), requestBody.length(), nullptr, nullptr, nullptr, nullptr);
    g_mock_heap_caps_fail_all_allocations = false;

    TEST_ASSERT_EQUAL_INT(503, server.lastStatusCode);
    TEST_ASSERT_TRUE(responseContains(server, "memory unavailable"));
    TEST_ASSERT_EQUAL_INT(0, runtime.applyBackupCalls);
    TEST_ASSERT_EQUAL_INT(0, runtime.syncAfterRestoreCalls);
    TEST_ASSERT_EQUAL_UINT32(0u, g_mock_heap_caps_outstanding_allocations);
}

void test_recovery_status_reports_unknown_and_protected_state_without_building_or_restoring() {
    WebServer server(80);
    FakeRuntime fake;
    auto runtime = makeRuntime(fake);
    runtime.getRecoveryStatus = [](void*) {
        SettingsRecoveryStatus status;
        status.sdMounted = true;
        status.storageReady = true;
        status.restorePending = true;
        status.lastAttempt = BackupWriteObservation::Preserved;
        status.currentRevision = 9;
        return status;
    };
    BackupApiService::handleApiRecoveryStatus(server, runtime);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    JsonDocument doc;
    TEST_ASSERT_FALSE(deserializeJson(doc, server.lastBody));
    TEST_ASSERT_EQUAL_STRING("unknown", doc["internal_save"]);
    TEST_ASSERT_EQUAL_STRING("preserved", doc["last_backup_attempt"]);
    TEST_ASSERT_TRUE(doc["restore_pending"].as<bool>());
    TEST_ASSERT_FALSE(doc["last_write_matches_current"].as<bool>());
    TEST_ASSERT_TRUE(doc["last_written_revision"].isNull());
    TEST_ASSERT_EQUAL_INT(0, fake.buildDocumentCalls);
    TEST_ASSERT_EQUAL_INT(0, fake.applyBackupCalls);
    TEST_ASSERT_EQUAL_INT(0, fake.syncAfterRestoreCalls);
}

void test_recovery_status_missing_owner_or_memory_fails_closed() {
    WebServer server(80);
    FakeRuntime fake;
    auto runtime = makeRuntime(fake);
    BackupApiService::handleApiRecoveryStatus(server, runtime);
    TEST_ASSERT_EQUAL_INT(503, server.lastStatusCode);
    runtime.getRecoveryStatus = [](void*) { return SettingsRecoveryStatus{}; };
    g_mock_heap_caps_fail_all_allocations = true;
    BackupApiService::handleApiRecoveryStatus(server, runtime);
    g_mock_heap_caps_fail_all_allocations = false;
    TEST_ASSERT_EQUAL_INT(503, server.lastStatusCode);
    TEST_ASSERT_FALSE(responseContains(server, "succeeded"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_recovery_status_reports_unknown_and_protected_state_without_building_or_restoring);
    RUN_TEST(test_recovery_status_missing_owner_or_memory_fails_closed);
    RUN_TEST(test_backup_default_uses_cached_snapshot_without_passwords);
    RUN_TEST(test_backup_legacy_include_passwords_query_still_returns_sanitized_cached_export);
    RUN_TEST(test_restore_missing_body_returns_400_without_apply_or_sync);
    RUN_TEST(test_restore_exact_span_rejects_nul_and_suffix_without_mutation);
    RUN_TEST(test_restore_rate_limit_rejects_before_ui_activity_or_mutation);
    RUN_TEST(test_restore_oversize_body_returns_413_without_parse_apply_or_sync);
    RUN_TEST(test_restore_body_exactly_at_cap_still_applies);
    RUN_TEST(test_restore_invalid_json_returns_400_without_apply_or_sync);
    RUN_TEST(test_restore_invalid_backup_type_returns_400_without_apply_or_sync);
    RUN_TEST(test_restore_crc_mismatch_returns_400_without_delegating_apply);
    RUN_TEST(test_restore_present_markers_never_downgrade_to_legacy_absence);
    RUN_TEST(test_restore_apply_failure_returns_500_and_skips_sync);
    RUN_TEST(test_restore_success_syncs_runtime_and_reports_profiles_restored);
    RUN_TEST(test_restore_success_uses_psram_only_json_allocator);
    RUN_TEST(test_restore_psram_exhaustion_returns_503_without_apply_or_sync);
    return UNITY_END();
}
