#include <unity.h>

#include <initializer_list>

#include "../mocks/Arduino.h"
#include "../mocks/WebServer.h"
#include "../../src/modules/wifi/wifi_autopush_api_service.h"
#include "../../src/v1_settings_operation.cpp"
#include "../../src/modules/wifi/wifi_autopush_api_service.cpp"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

namespace {

struct FakeRuntime {
    WifiAutoPushApiService::SlotUpdateRequest update;
    int updateCalls = 0;
    bool snapshotAvailable = true;
    WifiAutoPushApiService::ProfileAssignmentStatus profileStatus =
        WifiAutoPushApiService::ProfileAssignmentStatus::Success;
    bool persistResult = true;
    bool profileOwned = false;
    bool profileHasVolumePolicy = true;
    int activationCalls = 0;
    WifiAutoPushApiService::ActivationRequest activation;
    WifiAutoPushApiService::OperationTargetStatus targetStatus =
        WifiAutoPushApiService::OperationTargetStatus::Allowed;
    V1SettingsOperationStore::StartStatus startStatus =
        V1SettingsOperationStore::StartStatus::Started;
    WifiAutoPushApiService::OperationStartRequest operationRequest;
    V1SettingsOperationStore::Snapshot operation;
    int operationStartCalls = 0;
    int restartCalls = 0;
};

WifiAutoPushApiService::Runtime makeRuntime(FakeRuntime& fake) {
    WifiAutoPushApiService::Runtime runtime{};
    runtime.loadSlotsSnapshotResult = [](WifiAutoPushApiService::SlotsSnapshot& snapshot, void* ctx) {
        auto* state = static_cast<FakeRuntime*>(ctx);
        if (!state->snapshotAvailable) return false;
        snapshot.profileOwned = state->profileOwned;
        snapshot.slots[0].volume = 0xFF;
        snapshot.slots[0].muteVolume = 0xFF;
        snapshot.slots[0].volumeConfigured = false;
        snapshot.slots[1].volume = 7;
        snapshot.slots[1].muteVolume = 2;
        snapshot.slots[1].volumeConfigured = true;
        snapshot.slots[1].darkModeConfigured = true;
        snapshot.slots[1].darkMode = true;
        snapshot.slots[0].name = "One";
        snapshot.slots[0].profile = "ROAD";
        snapshot.slots[0].alertPersist = 3;
        snapshot.slots[0].priorityArrowOnly = true;
        return true;
    };
    runtime.loadSlotsSnapshotResultCtx = &fake;
    runtime.applySlotUpdate = [](const WifiAutoPushApiService::SlotUpdateRequest& request, void* ctx) {
        auto* state = static_cast<FakeRuntime*>(ctx);
        state->update = request;
        state->updateCalls++;
        return state->persistResult;
    };
    runtime.applySlotUpdateCtx = &fake;
    runtime.applyActivation = [](const WifiAutoPushApiService::ActivationRequest& request, void* ctx) {
        auto* state = static_cast<FakeRuntime*>(ctx);
        state->activation = request;
        state->activationCalls++;
        return state->persistResult;
    };
    runtime.applyActivationCtx = &fake;
    runtime.validateProfileAssignment = [](const String&, void* ctx) {
        return static_cast<FakeRuntime*>(ctx)->profileStatus;
    };
    runtime.validateProfileAssignmentCtx = &fake;
    runtime.profileHasVolumePolicy = [](const String&, void* ctx) {
        return static_cast<FakeRuntime*>(ctx)->profileHasVolumePolicy;
    };
    runtime.profileHasVolumePolicyCtx = &fake;
    return runtime;
}

WifiAutoPushApiService::Runtime makeOperationRuntime(FakeRuntime& fake) {
    auto runtime = makeRuntime(fake);
    runtime.loadSlotsSnapshotResult = [](WifiAutoPushApiService::SlotsSnapshot& snapshot, void*) {
        snapshot.profileOwned = true;
        snapshot.slots[1].profile = "Road";
        return true;
    };
    runtime.validateOperationTarget = [](const String&, bool, void* ctx) {
        return static_cast<FakeRuntime*>(ctx)->targetStatus;
    };
    runtime.validateOperationTargetCtx = &fake;
    runtime.startOperation = [](const WifiAutoPushApiService::OperationStartRequest& request, void* ctx) {
        auto* state = static_cast<FakeRuntime*>(ctx);
        state->operationRequest = request;
        state->operationStartCalls++;
        return V1SettingsOperationStore::StartResult{state->startStatus, 42};
    };
    runtime.startOperationCtx = &fake;
    runtime.restartForOperation = [](void* ctx) { static_cast<FakeRuntime*>(ctx)->restartCalls++; };
    runtime.restartForOperationCtx = &fake;
    runtime.loadOperation = [](V1SettingsOperationStore::Snapshot& output, void* ctx) {
        output = static_cast<FakeRuntime*>(ctx)->operation;
        return output.valid;
    };
    runtime.loadOperationCtx = &fake;
    return runtime;
}

bool alwaysAllow(void*) {
    return true;
}

bool contains(const String& body, const char* text) {
    return body.indexOf(text) >= 0;
}

} // namespace

void setUp() {
    mock_preferences::reset();
    mock_nvs::reset();
}
void tearDown() {}

void test_slots_api_uses_explicit_volume_contract_and_never_emits_255() {
    WebServer server(80);
    FakeRuntime fake;

    WifiAutoPushApiService::handleApiSlots(server, makeRuntime(fake));

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"volumeConfigured\":false,\"volume\":0,\"muteVolume\":0"));
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"volumeConfigured\":true,\"volume\":7,\"muteVolume\":2"));
    TEST_ASSERT_FALSE(contains(server.lastBody, "255"));
}

void test_slot_save_rejects_one_sided_volume_pair() {
    WebServer server(80);
    FakeRuntime fake;
    String body = "slot=0&profile=ROAD&mode=2&volume=7";

    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), alwaysAllow, nullptr);

    TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
}

void test_slot_save_can_explicitly_disable_volume_pair() {
    WebServer server(80);
    FakeRuntime fake;
    String body = "slot=0&profile=ROAD&mode=2&volumeConfigured=false";

    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), alwaysAllow, nullptr);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, fake.updateCalls);
    TEST_ASSERT_TRUE(fake.update.hasVolume);
    TEST_ASSERT_TRUE(fake.update.hasMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0xFF, fake.update.volume);
    TEST_ASSERT_EQUAL_UINT8(0xFF, fake.update.muteVolume);
}

void test_status_api_preserves_terminal_result() {
    WebServer server(80);
    FakeRuntime fake;

    fake.operation.available = true;
    fake.operation.valid = true;
    fake.operation.operationId = 42;
    fake.operation.kind = V1SettingsOperationStore::Kind::ApplyProfile;
    fake.operation.state = V1SettingsOperationStore::State::Partial;
    fake.operation.reason = V1SettingsOperationStore::Reason::ApplyPartial;
    WifiAutoPushApiService::handleApiStatusQuery(server, makeOperationRuntime(fake), nullptr, 0);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"state\":\"partial\""));
    TEST_ASSERT_TRUE(contains(server.lastBody, "apply_partial"));
}

void test_operation_status_requires_exact_canonical_identity_and_rejects_stale_status() {
    FakeRuntime fake;
    fake.operation.available = true;
    fake.operation.valid = true;
    fake.operation.operationId = 42;
    fake.operation.kind = V1SettingsOperationStore::Kind::ApplyProfile;
    fake.operation.state = V1SettingsOperationStore::State::Partial;
    fake.operation.reason = V1SettingsOperationStore::Reason::ApplyPartial;
    std::memcpy(fake.operation.targetAddress, "AA:BB:CC:DD:EE:FF", 18);
    std::memcpy(fake.operation.profileName, "Road", 5);

    for (const char* invalid : {"operationId=-1", "operationId=01", "operationId=0",
                                "operationId=4294967296", "operationId=%2B1",
                                "operationId=+1", "operationId=%201", "operationId=1%20",
                                "operationId=42&operationId=42"}) {
        WebServer server(80);
        WifiAutoPushApiService::handleApiStatusQuery(server, makeOperationRuntime(fake),
            reinterpret_cast<const uint8_t*>(invalid), std::strlen(invalid));
        TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    }
    const char uint32Max[] = "operationId=4294967295";
    WebServer uint32MaxServer(80);
    WifiAutoPushApiService::handleApiStatusQuery(uint32MaxServer, makeOperationRuntime(fake),
        reinterpret_cast<const uint8_t*>(uint32Max), sizeof(uint32Max) - 1u);
    TEST_ASSERT_EQUAL_INT(409, uint32MaxServer.lastStatusCode);
    TEST_ASSERT_TRUE(contains(uint32MaxServer.lastBody, "\"requestedOperationId\":4294967295"));
    const char stale[] = "operationId=41";
    WebServer staleServer(80);
    WifiAutoPushApiService::handleApiStatusQuery(staleServer, makeOperationRuntime(fake),
        reinterpret_cast<const uint8_t*>(stale), sizeof(stale) - 1u);
    TEST_ASSERT_EQUAL_INT(409, staleServer.lastStatusCode);
    TEST_ASSERT_TRUE(contains(staleServer.lastBody, "operation_mismatch"));

    const char exact[] = "operationId=42";
    WebServer exactServer(80);
    WifiAutoPushApiService::handleApiStatusQuery(exactServer, makeOperationRuntime(fake),
        reinterpret_cast<const uint8_t*>(exact), sizeof(exact) - 1u);
    TEST_ASSERT_EQUAL_INT(200, exactServer.lastStatusCode);
    TEST_ASSERT_TRUE(contains(exactServer.lastBody, "\"operationId\":42"));
    TEST_ASSERT_TRUE(contains(exactServer.lastBody, "\"state\":\"partial\""));

    fake.operation.valid = false;
    WebServer corruptServer(80);
    WifiAutoPushApiService::handleApiStatusQuery(corruptServer, makeOperationRuntime(fake),
        reinterpret_cast<const uint8_t*>(exact), sizeof(exact) - 1u);
    TEST_ASSERT_EQUAL_INT(503, corruptServer.lastStatusCode);
    TEST_ASSERT_TRUE(contains(corruptServer.lastBody, "operation_status_unavailable"));
}

void test_apply_profile_starts_only_saved_profile_for_captured_exact_target() {
    FakeRuntime fake;
    const char body[] = "profile=Road&address=AA%3ABB%3ACC%3ADD%3AEE%3AFF";
    WebServer server(80);
    WifiAutoPushApiService::handleApiApplyProfileBody(server, makeOperationRuntime(fake),
        reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1u);
    TEST_ASSERT_EQUAL_INT(202, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, fake.operationStartCalls);
    TEST_ASSERT_EQUAL_INT(1, fake.restartCalls);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::Kind::ApplyProfile,
                          fake.operationRequest.kind);
    TEST_ASSERT_EQUAL_STRING("Road", fake.operationRequest.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", fake.operationRequest.targetAddress.c_str());

    fake.targetStatus = WifiAutoPushApiService::OperationTargetStatus::NotFound;
    fake.operationStartCalls = 0;
    WebServer missing(80);
    WifiAutoPushApiService::handleApiApplyProfileBody(missing, makeOperationRuntime(fake),
        reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1u);
    TEST_ASSERT_EQUAL_INT(404, missing.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, fake.operationStartCalls);
}

void test_unreadable_operation_reports_unavailable_blocks_all_starts_and_recovers_same_id() {
    using Store = V1SettingsOperationStore;
    Store writer;
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, writer.begin());
    const auto original = writer.startApply(2, "AA:BB:CC:DD:EE:FF",
        Store::Source::MaintenanceUi, true, true);
    TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started, original.status);
    const auto saved = mock_preferences::getBlob(Store::namespaceForTest(), Store::recordKeyForTest());
    mock_preferences::set_scalar_read_fault(Store::namespaceForTest(), Store::recordKeyForTest(),
                                            PT_BLOB, ESP_FAIL, 1);
    Store reboot;
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Unavailable, reboot.begin());

    FakeRuntime fake;
    auto runtime = makeOperationRuntime(fake);
    // Replace only the runtime transport wiring; the API, durable admission,
    // persistence and status serialization below are production owners.
    runtime.loadOperation = [](Store::Snapshot& output, void* ctx) {
        output = static_cast<Store*>(ctx)->snapshot();
        return output.valid;
    };
    runtime.loadOperationCtx = &reboot;
    runtime.startOperation = [](const WifiAutoPushApiService::OperationStartRequest& request, void* ctx) {
        auto& store = *static_cast<Store*>(ctx);
        switch (request.kind) {
        case Store::Kind::ApplySlot:
            return store.startApply(request.slot, request.targetAddress.c_str(),
                Store::Source::MaintenanceUi, true, true);
        case Store::Kind::ApplyProfile:
            return store.startProfileApply(request.profileName.c_str(), request.targetAddress.c_str(), true, true);
        case Store::Kind::FactoryReset:
            return store.startFactoryReset(request.targetAddress.c_str(), true, true);
        case Store::Kind::None: break;
        }
        return Store::StartResult{Store::StartStatus::Invalid, 0};
    };
    runtime.startOperationCtx = &reboot;
    const char query[] = "operationId=1";
    WebServer status(80);
    WifiAutoPushApiService::handleApiStatusQuery(status, runtime,
        reinterpret_cast<const uint8_t*>(query), sizeof(query) - 1u);
    TEST_ASSERT_EQUAL_INT(503, status.lastStatusCode);
    TEST_ASSERT_TRUE(contains(status.lastBody, "operation_status_unavailable"));

    struct Request {
        void (*handler)(WebServer&, const WifiAutoPushApiService::Runtime&, const uint8_t*, size_t);
        const char* body;
    };
    const Request requests[] = {
        {WifiAutoPushApiService::handleApiApplySlotBody, "slot=1&address=AA%3ABB%3ACC%3ADD%3AEE%3AFF"},
        {WifiAutoPushApiService::handleApiApplyProfileBody, "profile=Road&address=AA%3ABB%3ACC%3ADD%3AEE%3AFF"},
        {WifiAutoPushApiService::handleApiFactoryResetBody, "address=AA%3ABB%3ACC%3ADD%3AEE%3AFF&confirm=RESET+V1"},
    };
    for (const auto& request : requests) {
        WebServer response(80);
        request.handler(response, runtime, reinterpret_cast<const uint8_t*>(request.body), std::strlen(request.body));
        TEST_ASSERT_EQUAL_INT(503, response.lastStatusCode);
        TEST_ASSERT_TRUE(contains(response.lastBody, "operation_storage_unavailable"));
    }
    TEST_ASSERT_EQUAL_INT(0, fake.restartCalls);
    TEST_ASSERT_TRUE(saved == mock_preferences::getBlob(Store::namespaceForTest(), Store::recordKeyForTest()));

    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, reboot.begin());
    WifiAutoPushApiService::handleApiStatusQuery(status, runtime,
        reinterpret_cast<const uint8_t*>(query), sizeof(query) - 1u);
    TEST_ASSERT_EQUAL_INT(200, status.lastStatusCode);
    TEST_ASSERT_TRUE(contains(status.lastBody, "\"operationId\":1"));
    TEST_ASSERT_TRUE(contains(status.lastBody, "\"slot\":2"));
    TEST_ASSERT_TRUE(contains(status.lastBody, "\"state\":\"pending_normal_boot\""));
    for (const auto& request : requests) {
        WebServer response(80);
        request.handler(response, runtime, reinterpret_cast<const uint8_t*>(request.body), std::strlen(request.body));
        TEST_ASSERT_EQUAL_INT(409, response.lastStatusCode);
        TEST_ASSERT_TRUE(contains(response.lastBody, "operation_active"));
        TEST_ASSERT_TRUE(contains(response.lastBody, "\"operationId\":1"));
    }
    TEST_ASSERT_EQUAL_INT(0, fake.restartCalls);
    TEST_ASSERT_TRUE(saved == mock_preferences::getBlob(Store::namespaceForTest(), Store::recordKeyForTest()));
}

void test_factory_reset_requires_confirmation_and_captured_gen2_before_queue() {
    FakeRuntime fake;
    const char unconfirmed[] = "address=AA%3ABB%3ACC%3ADD%3AEE%3AFF&confirm=RESET";
    WebServer rejected(80);
    WifiAutoPushApiService::handleApiFactoryResetBody(rejected, makeOperationRuntime(fake),
        reinterpret_cast<const uint8_t*>(unconfirmed), sizeof(unconfirmed) - 1u);
    TEST_ASSERT_EQUAL_INT(400, rejected.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, fake.operationStartCalls);

    const char confirmed[] = "address=AA%3ABB%3ACC%3ADD%3AEE%3AFF&confirm=RESET+V1";
    fake.targetStatus = WifiAutoPushApiService::OperationTargetStatus::UnsupportedFirmware;
    WebServer unsupported(80);
    WifiAutoPushApiService::handleApiFactoryResetBody(unsupported, makeOperationRuntime(fake),
        reinterpret_cast<const uint8_t*>(confirmed), sizeof(confirmed) - 1u);
    TEST_ASSERT_EQUAL_INT(409, unsupported.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, fake.operationStartCalls);

    fake.targetStatus = WifiAutoPushApiService::OperationTargetStatus::Allowed;
    WebServer accepted(80);
    WifiAutoPushApiService::handleApiFactoryResetBody(accepted, makeOperationRuntime(fake),
        reinterpret_cast<const uint8_t*>(confirmed), sizeof(confirmed) - 1u);
    TEST_ASSERT_EQUAL_INT(202, accepted.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, fake.operationStartCalls);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::Kind::FactoryReset,
                          fake.operationRequest.kind);
}

void test_profile_owned_slots_api_reports_explicit_modifiers() {
    WebServer server(80);
    FakeRuntime fake;
    fake.profileOwned = true;

    WifiAutoPushApiService::handleApiSlots(server, makeRuntime(fake));

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"schemaVersion\":4"));
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"detectorConfigurationOwner\":\"profile\""));
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"alertPersist\":3"));
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"priorityArrowOnly\":true"));
    TEST_ASSERT_FALSE(contains(server.lastBody, "\"mode\":"));
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"volumeConfigured\":false"));
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"darkModeConfigured\":false"));
    TEST_ASSERT_TRUE(contains(server.lastBody, "\"darkMode\":false"));
    TEST_ASSERT_FALSE(contains(server.lastBody, "\"muteToZero\":"));
}

void test_profile_owned_slot_save_accepts_only_assignment_and_slot_overlays() {
    WebServer server(80);
    FakeRuntime fake;
    fake.profileOwned = true;
    String body = "slot=0&profile=ROAD&name=COMMUTE&color=1234&alertPersist=4&priorityArrowOnly=true";

    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), alwaysAllow, nullptr);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, fake.updateCalls);
    TEST_ASSERT_TRUE(fake.update.profileOwned);
    TEST_ASSERT_EQUAL_STRING("ROAD", fake.update.profile.c_str());
    TEST_ASSERT_TRUE(fake.update.hasName);
    TEST_ASSERT_TRUE(fake.update.hasColor);
    TEST_ASSERT_TRUE(fake.update.hasAlertPersist);
    TEST_ASSERT_TRUE(fake.update.hasPriorityArrowOnly);
    TEST_ASSERT_FALSE(fake.update.hasVolumeConfigured);
    TEST_ASSERT_FALSE(fake.update.hasVolume);
    TEST_ASSERT_FALSE(fake.update.hasMuteVolume);
    TEST_ASSERT_FALSE(fake.update.hasDarkMode);
    TEST_ASSERT_FALSE(fake.update.hasMuteToZero);
}

void test_profile_owned_slot_save_accepts_explicit_volume_and_dark_modifiers() {
    WebServer server(80);
    FakeRuntime fake;
    fake.profileOwned = true;
    String body = "slot=0&profile=ROAD&volumeConfigured=true&volume=8&muteVol=2&darkModeConfigured=true&darkMode=true";

    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), alwaysAllow, nullptr);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, fake.updateCalls);
    TEST_ASSERT_TRUE(fake.update.hasVolumeConfigured);
    TEST_ASSERT_TRUE(fake.update.volumeConfigured);
    TEST_ASSERT_EQUAL_UINT8(8, fake.update.volume);
    TEST_ASSERT_EQUAL_UINT8(2, fake.update.muteVolume);
    TEST_ASSERT_TRUE(fake.update.hasDarkModeConfigured);
    TEST_ASSERT_TRUE(fake.update.darkModeConfigured);
    TEST_ASSERT_TRUE(fake.update.darkMode);
}

void test_profile_owned_slot_save_rejects_volume_override_without_profile_policy() {
    for (const bool overrideAlreadyEnabled : {false, true}) {
        WebServer server(80);
        FakeRuntime fake;
        fake.profileOwned = true;
        fake.profileHasVolumePolicy = false;
        String body = String("slot=") + (overrideAlreadyEnabled ? "1" : "0");
        body += "&profile=ROAD";
        if (!overrideAlreadyEnabled) {
            body += "&volumeConfigured=true";
            body += "&volume=8";
            body += "&muteVol=2";
        }

        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
            body.length(), alwaysAllow, nullptr);

        TEST_ASSERT_EQUAL_INT(409, server.lastStatusCode);
        TEST_ASSERT_TRUE(contains(server.lastBody, "Volume override requires"));
        TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
    }
}

void test_unassigned_slot_edit_preserves_an_existing_volume_override() {
    WebServer server(80);
    FakeRuntime fake;
    fake.profileOwned = true;
    const auto save = [&](const char* body) {
        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body), strlen(body),
            alwaysAllow, nullptr);
        return server.lastStatusCode;
    };
    // Slot 1 models an older deletion that left the volume pair in place.
    TEST_ASSERT_EQUAL_INT(200, save("slot=1&profile=&expectedProfile=&clearProfile=true&name=CITY&alertPersist=5"));
    TEST_ASSERT_TRUE(fake.update.hasName && fake.update.hasAlertPersist);
    TEST_ASSERT_FALSE(fake.update.hasVolumeConfigured || fake.update.hasVolume || fake.update.hasMuteVolume);
    TEST_ASSERT_EQUAL_INT(409, save("slot=1&profile=&clearProfile=true&volumeConfigured=true&volume=5&muteVol=2"));
    TEST_ASSERT_EQUAL_INT(409, save("slot=1&profile=&expectedProfile=ROAD&clearProfile=true&name=STALE"));
    TEST_ASSERT_EQUAL_INT(1, fake.updateCalls);
}

void test_profile_owned_slot_save_rejects_incomplete_modifiers_without_mutation() {
    for (const char* field : {"volumeConfigured", "darkModeConfigured"}) {
        WebServer server(80);
        FakeRuntime fake;
        fake.profileOwned = true;
        String body = "slot=0&profile=ROAD";
        body += String("&") + field + "=true";
        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
            body.length(), alwaysAllow, nullptr);
        TEST_ASSERT_EQUAL_INT_MESSAGE(400, server.lastStatusCode, field);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, fake.updateCalls, field);
    }
}

void test_profile_owned_slot_save_clears_disabled_modifiers() {
    WebServer server(80);
    FakeRuntime fake;
    fake.profileOwned = true;
    String body = "slot=0&profile=ROAD&volumeConfigured=false&darkModeConfigured=false";
    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), alwaysAllow, nullptr);

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_TRUE(fake.update.hasVolume);
    TEST_ASSERT_EQUAL_UINT8(0xFF, fake.update.volume);
    TEST_ASSERT_TRUE(fake.update.hasMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0xFF, fake.update.muteVolume);
    TEST_ASSERT_TRUE(fake.update.hasDarkMode);
    TEST_ASSERT_FALSE(fake.update.darkMode);
    TEST_ASSERT_TRUE(fake.update.hasDarkModeConfigured);
    TEST_ASSERT_FALSE(fake.update.darkModeConfigured);
}

void test_slot_save_rejects_non_roundtrippable_display_name_without_mutation() {
    for (const uint8_t byte : {uint8_t{0x01}, uint8_t{0xff}}) {
        WebServer server(80);
        FakeRuntime fake;
        fake.profileOwned = true;
        String body = "slot=0&profile=ROAD";
        String invalid("BAD");
        invalid += static_cast<char>(byte);
        body += String("&name=") + invalid;

        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
            body.length(), alwaysAllow, nullptr);

        TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
        TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
        TEST_ASSERT_TRUE(contains(server.lastBody, "Invalid form body"));
    }

    WebServer lowercaseServer(80);
    FakeRuntime lowercaseFake;
    lowercaseFake.profileOwned = true;
    String lowercaseBody = "slot=0&profile=ROAD&name=Commute";
    WifiAutoPushApiService::handleApiSlotSaveBody(
        lowercaseServer, makeRuntime(lowercaseFake), reinterpret_cast<const uint8_t*>(lowercaseBody.c_str()),
        lowercaseBody.length(), alwaysAllow, nullptr);
    TEST_ASSERT_EQUAL_INT(400, lowercaseServer.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, lowercaseFake.updateCalls);
}

void test_profile_owned_slot_save_rejects_detector_overrides_atomically() {
    const char* detectorFields[] = {
        "mode", "muteVolume", "mainVolume", "mutedVolume", "muteToZero",
    };
    for (const char* field : detectorFields) {
        WebServer server(80);
        FakeRuntime fake;
        fake.profileOwned = true;
        String body = "slot=0&profile=ROAD";
        body += String("&") + field + "=1";

        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
            body.length(), alwaysAllow, nullptr);

        TEST_ASSERT_EQUAL_INT_MESSAGE(400, server.lastStatusCode, field);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, fake.updateCalls, field);
        TEST_ASSERT_TRUE(contains(server.lastBody,
            std::strcmp(field, "mode") == 0 || std::strcmp(field, "muteToZero") == 0
                ? "belong to the selected profile" : "Invalid form body"));
    }
}

void test_slot_save_rejects_nonexistent_profile_without_mutating_settings() {
    WebServer server(80);
    FakeRuntime fake;
    fake.profileStatus = WifiAutoPushApiService::ProfileAssignmentStatus::NotFound;
    String body = "slot=0&profile=ROAD&mode=2";

    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), alwaysAllow, nullptr);

    TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
    TEST_ASSERT_TRUE(contains(server.lastBody, "does not exist"));
}

void test_slot_save_reports_busy_for_temporarily_unreadable_profile() {
    WebServer server(80);
    FakeRuntime fake;
    fake.profileStatus = WifiAutoPushApiService::ProfileAssignmentStatus::Busy;
    String body = "slot=0&profile=ROAD&mode=2";

    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), alwaysAllow, nullptr);

    TEST_ASSERT_EQUAL_INT(409, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
}

void test_slot_save_requires_persistence_but_accepts_noop_success() {
    WebServer server(80);
    FakeRuntime fake;
    String body = "slot=0&profile=ROAD&mode=2";
    fake.persistResult = false;
    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), alwaysAllow, nullptr);
    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);

    WebServer noopServer(80);
    String noopBody = "slot=0&profile=ROAD&mode=2";
    fake.persistResult = true; // runtime defines this as durable success, changed or no-op
    WifiAutoPushApiService::handleApiSlotSaveBody(
        noopServer, makeRuntime(fake), reinterpret_cast<const uint8_t*>(noopBody.c_str()),
        noopBody.length(), alwaysAllow, nullptr);
    TEST_ASSERT_EQUAL_INT(200, noopServer.lastStatusCode);
}

void test_activate_reports_persistence_failure_instead_of_success() {
    WebServer server(80);
    FakeRuntime fake;
    fake.persistResult = false;
    String body = "slot=2&enable=true";

    WifiAutoPushApiService::handleApiActivateBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), alwaysAllow, nullptr);

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, fake.activationCalls);
    TEST_ASSERT_EQUAL_INT(2, fake.activation.slot);
    TEST_ASSERT_TRUE(fake.activation.enable);
    TEST_ASSERT_TRUE(contains(server.lastBody, "settings_persist_failed"));
}

void test_slot_save_and_activation_require_persistence_callbacks() {
    FakeRuntime fake;
    auto runtime = makeRuntime(fake);
    runtime.applySlotUpdate = nullptr;
    runtime.applyActivation = nullptr;

    WebServer slotServer(80);
    String slotBody = "slot=0&profile=ROAD&mode=2";
    WifiAutoPushApiService::handleApiSlotSaveBody(
        slotServer, runtime, reinterpret_cast<const uint8_t*>(slotBody.c_str()),
        slotBody.length(), alwaysAllow, nullptr);
    TEST_ASSERT_EQUAL_INT(500, slotServer.lastStatusCode);
    TEST_ASSERT_EQUAL_STRING("{\"error\":\"Slot persistence failed\"}", slotServer.lastBody.c_str());
    TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);

    WebServer activationServer(80);
    String activationBody = "slot=2&enable=true";
    WifiAutoPushApiService::handleApiActivateBody(
        activationServer, runtime, reinterpret_cast<const uint8_t*>(activationBody.c_str()),
        activationBody.length(), alwaysAllow, nullptr);
    TEST_ASSERT_EQUAL_INT(500, activationServer.lastStatusCode);
    TEST_ASSERT_EQUAL_STRING("{\"success\":false,\"error\":\"settings_persist_failed\"}",
                             activationServer.lastBody.c_str());
    TEST_ASSERT_EQUAL_INT(0, fake.activationCalls);
}

void test_slot_rename_checks_the_original_assignment_and_omits_unedited_overlays() {
    struct Case { const char* body; int status; };
    const Case cases[] = {
        {"slot=0&profile=ROAD&expectedProfile=ROAD&name=NIGHT", 200},
        {"slot=2&profile=ROAD&expectedProfile=&name=NIGHT", 200},
        {"slot=0&profile=OLD&expectedProfile=OLD&name=NIGHT", 409},
        {"slot=0&profile=&clearProfile=true&expectedProfile=", 409},
        {"slot=2&profile=ROAD&expectedProfile=ROAD", 409},
        {"slot=0&profile=ROAD&expectedProfile=OLD&expectedProfile=ROAD", 400},
    };
    for (const auto& item : cases) {
        WebServer server(80);
        FakeRuntime fake;
        fake.profileOwned = true;
        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(item.body),
            std::strlen(item.body), alwaysAllow, nullptr);
        TEST_ASSERT_EQUAL_INT_MESSAGE(item.status, server.lastStatusCode, item.body);
        TEST_ASSERT_EQUAL_INT(item.status == 200 ? 1 : 0, fake.updateCalls);
        if (item.status == 409) TEST_ASSERT_TRUE(contains(server.lastBody, "\"code\":\"profile_conflict\""));
        if (item.status == 200) {
            TEST_ASSERT_TRUE(fake.update.hasName);
            TEST_ASSERT_FALSE(fake.update.hasAlertPersist);
            TEST_ASSERT_FALSE(fake.update.hasVolumeConfigured);
            TEST_ASSERT_FALSE(fake.update.hasDarkModeConfigured);
            TEST_ASSERT_FALSE(fake.update.hasPriorityArrowOnly);
        }
    }
}

void test_exact_body_slot_save_preserves_every_optional_field() {
    WebServer server(80);
    FakeRuntime fake;
    fake.profileOwned = true;
    const char body[] = "slot=2&profile=ROAD&name=NIGHT+DRIVE&color=4660&alertPersist=4&priorityArrowOnly=true";
    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1u,
        alwaysAllow, nullptr);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, fake.updateCalls);
    TEST_ASSERT_EQUAL_INT(2, fake.update.slot);
    TEST_ASSERT_TRUE(fake.update.hasName);
    TEST_ASSERT_EQUAL_STRING("NIGHT DRIVE", fake.update.name.c_str());
    TEST_ASSERT_TRUE(fake.update.hasColor);
    TEST_ASSERT_EQUAL_UINT16(4660, fake.update.color);
    TEST_ASSERT_TRUE(fake.update.hasPriorityArrowOnly);
    TEST_ASSERT_TRUE(fake.update.priorityArrowOnly);
}

void test_exact_body_rejects_duplicate_or_missing_requested_optional_without_mutation() {
    for (const char* body : {
             "slot=1&profile=ROAD&name=One&n%61me=Two",
             "slot=1&profile=ROAD&priorityArrowOnly",
             "slot=1&profile=ROAD&priorityArrowOnyl=true",
         }) {
        WebServer server(80);
        FakeRuntime fake;
        fake.profileOwned = true;
        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body), std::strlen(body),
            alwaysAllow, nullptr);
        TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
        TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
    }
}

void test_exact_body_activation_rejects_unknown_field_without_mutation() {
    WebServer server(80);
    FakeRuntime fake;
    const char body[] = "slot=2&enable=true&enabel=false";
    WifiAutoPushApiService::handleApiActivateBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1u,
        alwaysAllow, nullptr);
    TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, fake.activationCalls);
}

void test_exact_slot_forms_reject_noncanonical_numeric_and_relationship_values() {
    const char* invalidUrlEncoded[] = {
        "slot=1&profile=ROAD&mode=4",
        "slot=1&profile=ROAD&mode=2&color=0",
        "slot=1&profile=ROAD&mode=2&color=-1",
        "slot=1&profile=ROAD&mode=2&color=65536",
        "slot=1&profile=ROAD&mode=2&alertPersist=-1",
        "slot=1&profile=ROAD&mode=2&alertPersist=6",
        "slot=1&profile=ROAD&mode=2&volumeConfigured=false&volume=1&muteVol=2",
        "slot=1&profile=ROAD&mode=2&name=Commute",
    };
    for (const char* body : invalidUrlEncoded) {
        WebServer server(80);
        FakeRuntime fake;
        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body),
            std::strlen(body), alwaysAllow, nullptr);
        TEST_ASSERT_EQUAL_INT_MESSAGE(400, server.lastStatusCode, body);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, fake.updateCalls, body);
    }

    struct Field { const char* name; const char* value; };
    const auto assertMultipartRejected = [](std::initializer_list<Field> fields) {
        constexpr char boundary[] = "exact-invalid";
        String body;
        for (const Field& field : fields) {
            body += "--exact-invalid\r\nContent-Disposition: form-data; name=\"";
            body += field.name;
            body += "\"\r\n\r\n";
            body += field.value;
            body += "\r\n";
        }
        body += "--exact-invalid--\r\n";
        WebServer server(80);
        FakeRuntime fake;
        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body.c_str()),
            body.length(), alwaysAllow, nullptr, boundary, sizeof(boundary) - 1u);
        TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
        TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
    };
    assertMultipartRejected({{"slot", "1"}, {"profile", "ROAD"}, {"mode", "4"}});
    assertMultipartRejected({{"slot", "1"}, {"profile", "ROAD"}, {"mode", "2"},
                             {"color", "65536"}});
    assertMultipartRejected({{"slot", "1"}, {"profile", "ROAD"}, {"mode", "2"},
                             {"alertPersist", "6"}});
    assertMultipartRejected({{"slot", "1"}, {"profile", "ROAD"}, {"mode", "2"},
                             {"volumeConfigured", "false"}, {"volume", "1"},
                             {"muteVol", "2"}});
}

void test_shipped_ui_multipart_slot_and_activation_forms_remain_compatible() {
    constexpr char boundary[] = "legacy-v203";
    const char slotBody[] =
        "--legacy-v203\r\nContent-Disposition: form-data; name=\"slot\"\r\n\r\n2\r\n"
        "--legacy-v203\r\nContent-Disposition: form-data; name=\"profile\"\r\n\r\nROAD\r\n"
        "--legacy-v203\r\nContent-Disposition: form-data; name=\"name\"\r\n\r\nNIGHT DRIVE\r\n"
        "--legacy-v203--\r\n";
    WebServer slotServer(80);
    FakeRuntime slotFake;
    slotFake.profileOwned = true;
    WifiAutoPushApiService::handleApiSlotSaveBody(
        slotServer, makeRuntime(slotFake), reinterpret_cast<const uint8_t*>(slotBody),
        sizeof(slotBody) - 1u, alwaysAllow, nullptr, boundary, sizeof(boundary) - 1u);
    TEST_ASSERT_EQUAL_INT(200, slotServer.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, slotFake.updateCalls);
    TEST_ASSERT_EQUAL_INT(2, slotFake.update.slot);
    TEST_ASSERT_EQUAL_STRING("NIGHT DRIVE", slotFake.update.name.c_str());

    const char activateBody[] =
        "--legacy-v203\r\nContent-Disposition: form-data; name=\"slot\"\r\n\r\n1\r\n"
        "--legacy-v203\r\nContent-Disposition: form-data; name=\"enable\"\r\n\r\nfalse\r\n"
        "--legacy-v203--\r\n";
    WebServer activateServer(80);
    FakeRuntime activateFake;
    WifiAutoPushApiService::handleApiActivateBody(
        activateServer, makeRuntime(activateFake), reinterpret_cast<const uint8_t*>(activateBody),
        sizeof(activateBody) - 1u, alwaysAllow, nullptr, boundary, sizeof(boundary) - 1u);
    TEST_ASSERT_EQUAL_INT(200, activateServer.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, activateFake.activationCalls);
    TEST_ASSERT_EQUAL_INT(1, activateFake.activation.slot);
    TEST_ASSERT_FALSE(activateFake.activation.enable);
}

void test_slot_clear_requires_explicit_token_and_never_clears_a_nonempty_profile() {
    struct Case { const char* body; int status; bool clears; };
    const Case cases[] = {
        {"slot=0&profile=", 503, false},
        {"slot=0&profile=&clearProfile=false", 503, false},
        {"slot=0&profile=&clearProfile=true", 200, true},
        {"slot=0&profile=ROAD&clearProfile=true", 400, false},
    };
    for (const Case& item : cases) {
        WebServer server(80);
        FakeRuntime fake;
        fake.profileOwned = true;
        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(item.body),
            std::strlen(item.body), alwaysAllow, nullptr);
        TEST_ASSERT_EQUAL_INT_MESSAGE(item.status, server.lastStatusCode, item.body);
        TEST_ASSERT_EQUAL_INT(item.clears ? 1 : 0, fake.updateCalls);
        if (item.clears) {
            TEST_ASSERT_EQUAL_INT(0, fake.update.slot);
            TEST_ASSERT_EQUAL_STRING("", fake.update.profile.c_str());
        }
    }
}

void test_exact_slot_and_activation_rate_limit_prevents_mutation() {
    const char slotBody[] = "slot=0&profile=ROAD&mode=2";
    const char activationBody[] = "slot=0&enable=true";
    WebServer server(80);
    FakeRuntime fake;
    const auto deny = [](void*) { return false; };
    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(slotBody),
        sizeof(slotBody) - 1u, deny, nullptr);
    WifiAutoPushApiService::handleApiActivateBody(
        server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(activationBody),
        sizeof(activationBody) - 1u, deny, nullptr);
    TEST_ASSERT_EQUAL_INT(0, server.sendCount);
    TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
    TEST_ASSERT_EQUAL_INT(0, fake.activationCalls);
}

void test_slot_save_rejects_unavailable_snapshot_without_mutation() {
    for (bool profileOwned : {false, true}) {
        WebServer server(80);
        FakeRuntime fake;
        fake.profileOwned = profileOwned;
        fake.snapshotAvailable = false;
        const char* body = profileOwned ? "slot=0&profile=ROAD&alertPersist=5"
                                        : "slot=0&profile=ROAD&mode=2&alertPersist=5";

        WifiAutoPushApiService::handleApiSlotSaveBody(
            server, makeRuntime(fake), reinterpret_cast<const uint8_t*>(body), strlen(body),
            alwaysAllow, nullptr);

        TEST_ASSERT_EQUAL_INT(503, server.lastStatusCode);
        TEST_ASSERT_EQUAL_STRING("application/json", server.lastContentType.c_str());
        TEST_ASSERT_EQUAL_STRING(
            "{\"error\":\"Slot settings memory unavailable\",\"retryable\":true}",
            server.lastBody.c_str());
        TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
        TEST_ASSERT_EQUAL_INT(0, fake.activationCalls);
        TEST_ASSERT_EQUAL_INT(0, fake.operationStartCalls);
    }
}

void test_slot_save_requires_snapshot_callback_before_mutation() {
    WebServer server(80);
    FakeRuntime fake;
    auto runtime = makeRuntime(fake);
    runtime.loadSlotsSnapshotResult = nullptr;
    const char* body = "slot=0&profile=ROAD&mode=2";

    WifiAutoPushApiService::handleApiSlotSaveBody(
        server, runtime, reinterpret_cast<const uint8_t*>(body), strlen(body), alwaysAllow, nullptr);

    TEST_ASSERT_EQUAL_INT(503, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
}

void test_slots_api_rejects_unavailable_snapshot_instead_of_empty_success() {
    for (bool missingCallback : {false, true}) {
        WebServer server(80);
        FakeRuntime fake;
        fake.snapshotAvailable = false;
        auto runtime = makeRuntime(fake);
        if (missingCallback) runtime.loadSlotsSnapshotResult = nullptr;

        WifiAutoPushApiService::handleApiSlots(server, runtime);

        TEST_ASSERT_EQUAL_INT(503, server.lastStatusCode);
        TEST_ASSERT_EQUAL_STRING(
            "{\"error\":\"Slot settings memory unavailable\",\"retryable\":true}",
            server.lastBody.c_str());
        TEST_ASSERT_EQUAL_INT(0, fake.updateCalls);
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_slot_clear_requires_explicit_token_and_never_clears_a_nonempty_profile);
    RUN_TEST(test_exact_slot_and_activation_rate_limit_prevents_mutation);
    RUN_TEST(test_slots_api_uses_explicit_volume_contract_and_never_emits_255);
    RUN_TEST(test_slot_save_rejects_unavailable_snapshot_without_mutation);
    RUN_TEST(test_slot_save_requires_snapshot_callback_before_mutation);
    RUN_TEST(test_slots_api_rejects_unavailable_snapshot_instead_of_empty_success);
    RUN_TEST(test_slot_save_rejects_one_sided_volume_pair);
    RUN_TEST(test_slot_save_can_explicitly_disable_volume_pair);
    RUN_TEST(test_status_api_preserves_terminal_result);
    RUN_TEST(test_operation_status_requires_exact_canonical_identity_and_rejects_stale_status);
    RUN_TEST(test_apply_profile_starts_only_saved_profile_for_captured_exact_target);
    RUN_TEST(test_unreadable_operation_reports_unavailable_blocks_all_starts_and_recovers_same_id);
    RUN_TEST(test_factory_reset_requires_confirmation_and_captured_gen2_before_queue);
    RUN_TEST(test_profile_owned_slots_api_reports_explicit_modifiers);
    RUN_TEST(test_profile_owned_slot_save_accepts_only_assignment_and_slot_overlays);
    RUN_TEST(test_profile_owned_slot_save_accepts_explicit_volume_and_dark_modifiers);
    RUN_TEST(test_profile_owned_slot_save_rejects_volume_override_without_profile_policy);
    RUN_TEST(test_unassigned_slot_edit_preserves_an_existing_volume_override);
    RUN_TEST(test_profile_owned_slot_save_rejects_incomplete_modifiers_without_mutation);
    RUN_TEST(test_profile_owned_slot_save_clears_disabled_modifiers);
    RUN_TEST(test_slot_save_rejects_non_roundtrippable_display_name_without_mutation);
    RUN_TEST(test_profile_owned_slot_save_rejects_detector_overrides_atomically);
    RUN_TEST(test_slot_save_rejects_nonexistent_profile_without_mutating_settings);
    RUN_TEST(test_slot_save_reports_busy_for_temporarily_unreadable_profile);
    RUN_TEST(test_slot_save_requires_persistence_but_accepts_noop_success);
    RUN_TEST(test_activate_reports_persistence_failure_instead_of_success);
    RUN_TEST(test_slot_save_and_activation_require_persistence_callbacks);
    RUN_TEST(test_slot_rename_checks_the_original_assignment_and_omits_unedited_overlays);
    RUN_TEST(test_exact_body_slot_save_preserves_every_optional_field);
    RUN_TEST(test_exact_body_rejects_duplicate_or_missing_requested_optional_without_mutation);
    RUN_TEST(test_exact_body_activation_rejects_unknown_field_without_mutation);
    RUN_TEST(test_exact_slot_forms_reject_noncanonical_numeric_and_relationship_values);
    RUN_TEST(test_shipped_ui_multipart_slot_and_activation_forms_remain_compatible);
    return UNITY_END();
}
