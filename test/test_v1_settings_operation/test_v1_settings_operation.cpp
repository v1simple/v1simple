#include <unity.h>

#include <algorithm>
#include <vector>

#include <Preferences.h>
#include <nvs.h>

#include "../fixtures/settings_apply_lifecycle/legacy_capture.h"

#include "../../src/v1_settings_operation.h"
#include "../../src/v1_settings_operation.cpp"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

void setUp() {
    mock_preferences::reset();
    mock_nvs::reset();
}

void tearDown() {}

void test_component_outcomes_preserve_numeric_names_and_installed_record_bytes() {
    using Store = V1SettingsOperationStore;
    struct Expected { Store::ComponentOutcome outcome; uint8_t number; const char* name; uint32_t crc; };
    const Expected cases[] = {
        {Store::ComponentOutcome::NotRequested, 0, "not_requested", 0xDD686FDEu},
        {Store::ComponentOutcome::Pending, 1, "pending", 0xC7C145EBu},
        {Store::ComponentOutcome::Unchanged, 2, "unchanged", 0x025BBBD8u},
        {Store::ComponentOutcome::Sent, 3, "sent", 0x88C710D7u},
        {Store::ComponentOutcome::Verified, 4, "verified", 0x54F161FFu},
        {Store::ComponentOutcome::Unsupported, 5, "unsupported", 0xDE6DCAF0u},
        {Store::ComponentOutcome::Invalid, 6, "invalid", 0xA20CEF2Bu},
        {Store::ComponentOutcome::Blocked, 7, "blocked", 0x3F030E5Du},
        {Store::ComponentOutcome::WriteFailed, 8, "write_failed", 0x6997BAABu},
        {Store::ComponentOutcome::ReadFailed, 9, "read_failed", 0xF4985BDDu},
        {Store::ComponentOutcome::Mismatch, 10, "mismatch", 0x88F97E06u},
        {Store::ComponentOutcome::Timeout, 11, "timeout", 0x15F69F70u},
        {Store::ComponentOutcome::Disconnected, 12, "disconnected", 0x703B35B0u},
        {Store::ComponentOutcome::SessionChanged, 13, "session_changed", 0xED34D4C6u},
        {Store::ComponentOutcome::LoadFailed, 14, "load_failed", 0x9155F11Du},
    };
    for (const auto& expected : cases) {
        setUp();
        TEST_ASSERT_EQUAL_UINT8(expected.number, static_cast<uint8_t>(expected.outcome));
        TEST_ASSERT_EQUAL_STRING(expected.name, Store::componentOutcomeName(expected.outcome));
        Store store;
        TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
        TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started,
            store.startApply(0, "AA:BB:CC:DD:EE:FF", Store::Source::TripleTap, false, false).status);
        TEST_ASSERT_TRUE(store.markRunning(17));
        auto components = store.snapshot().components;
        auto& first = components[0];
        first.requested = expected.number != 0;
        first.sent = expected.number == 3 || expected.number == 4;
        first.verified = expected.number == 2 || expected.number == 4;
        first.outcome = expected.outcome;
        TEST_ASSERT_TRUE(store.updateComponents(components, 17));
        const auto actual = mock_preferences::getBlob(Store::namespaceForTest(), Store::recordKeyForTest());
        // Independently pinned installed v1 record layout and CRCs. No production
        // encoder, Record type or enum ordinal generates these expectations.
        std::vector<uint8_t> record(124, 0);
        const uint8_t prefix[] = {0x42,0x4A,0x31,0x56,1,0,1,2,4,0,0,0,1,0,0,0,17,0,0,0};
        std::copy(std::begin(prefix), std::end(prefix), record.begin());
        const char address[] = "AA:BB:CC:DD:EE:FF";
        std::copy(std::begin(address), std::end(address), record.begin() + 20);
        record[103] = expected.number != 0;
        record[104] = expected.number == 3 || expected.number == 4;
        record[105] = expected.number == 2 || expected.number == 4;
        record[106] = expected.number;
        for (unsigned byte = 0; byte < 4; ++byte) record[120 + byte] = expected.crc >> (8 * byte);
        TEST_ASSERT_EQUAL_UINT(record.size(), actual.size());
        TEST_ASSERT_EQUAL_UINT8_ARRAY(record.data(), actual.data(), record.size());
        Store reboot;
        TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, reboot.begin());
        TEST_ASSERT_EQUAL_UINT8(expected.number, static_cast<uint8_t>(reboot.snapshot().components[0].outcome));
    }
}

void test_fresh_namespace_is_ready_and_can_create_first_operation() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_FALSE(store.snapshot().available);
    const auto started = store.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", true, true);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started, started.status);
    TEST_ASSERT_EQUAL_UINT32(1, started.operationId);
}

void test_unreadable_pending_record_blocks_replacement_and_recovers_original_on_reload() {
    using Store = V1SettingsOperationStore;
    for (int error : {ESP_FAIL, ESP_ERR_NO_MEM}) {
        mock_preferences::reset();
        mock_nvs::reset();
        Store writer;
        TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, writer.begin());
        const auto original = writer.startApply(2, "AA:BB:CC:DD:EE:FF",
            Store::Source::MaintenanceUi, true, true);
        TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started, original.status);
        const auto saved = mock_preferences::getBlob(Store::namespaceForTest(), Store::recordKeyForTest());
        // The same correctly typed read failure made Preferences::isKey() say
        // absent. Checked NVS loading must preserve its unavailable outcome.
        mock_preferences::set_scalar_read_fault(Store::namespaceForTest(), Store::recordKeyForTest(),
                                                PT_BLOB, error, 1);
        Store reboot;
        TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Unavailable, reboot.begin());
        TEST_ASSERT_FALSE(reboot.snapshot().valid);
        TEST_ASSERT_TRUE(mock_nvs::handles().empty());
        TEST_ASSERT_FALSE(reboot.beginNormalBoot());
        for (Store::Source source : {Store::Source::MaintenanceUi, Store::Source::TripleTap}) {
            const bool maintenance = source == Store::Source::MaintenanceUi;
            TEST_ASSERT_EQUAL_INT(Store::StartStatus::StorageUnavailable,
                reboot.startApply(0, "AA:BB:CC:DD:EE:FF", source, maintenance, maintenance).status);
        }
        TEST_ASSERT_EQUAL_INT(Store::StartStatus::StorageUnavailable,
            reboot.startProfileApply("Other", "AA:BB:CC:DD:EE:FF", true, true).status);
        TEST_ASSERT_EQUAL_INT(Store::StartStatus::StorageUnavailable,
            reboot.startFactoryReset("AA:BB:CC:DD:EE:FF", true, true).status);
        const auto retained = mock_preferences::getBlob(Store::namespaceForTest(), Store::recordKeyForTest());
        TEST_ASSERT_TRUE(saved == retained);

        TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, reboot.begin());
        TEST_ASSERT_TRUE(reboot.snapshot().valid);
        TEST_ASSERT_EQUAL_UINT32(original.operationId, reboot.snapshot().operationId);
        TEST_ASSERT_EQUAL_INT(2, reboot.snapshot().slot);
        TEST_ASSERT_EQUAL_INT(Store::State::PendingNormalBoot, reboot.snapshot().state);
        TEST_ASSERT_EQUAL_INT(Store::StartStatus::Active,
            reboot.startApply(0, "AA:BB:CC:DD:EE:FF", Store::Source::TripleTap, false, false).status);
        TEST_ASSERT_TRUE(reboot.beginNormalBoot());
        TEST_ASSERT_EQUAL_INT(Store::State::WaitingForDetector, reboot.snapshot().state);
        TEST_ASSERT_TRUE(mock_nvs::handles().empty());
    }
}

void test_wrong_type_and_oversized_records_are_corrupt_and_never_replaced() {
    using Store = V1SettingsOperationStore;
    for (bool wrongType : {true, false}) {
        mock_preferences::reset();
        mock_nvs::reset();
        Store writer;
        TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, writer.begin());
        TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started,
            writer.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", true, true).status);
        auto& entry = mock_preferences::ensureNamespace(Store::namespaceForTest())[Store::recordKeyForTest()];
        if (wrongType) {
            entry.type = PT_STR;
            entry.value = std::string("invalid record type");
        } else {
            std::get<std::vector<uint8_t>>(entry.value).push_back(0);
        }
        const auto saved = entry.value;
        Store reboot;
        TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Corrupt, reboot.begin());
        TEST_ASSERT_FALSE(reboot.snapshot().valid);
        TEST_ASSERT_EQUAL_INT(Store::Reason::InvalidRecord, reboot.snapshot().reason);
        TEST_ASSERT_EQUAL_INT(Store::StartStatus::StorageUnavailable,
            reboot.startProfileApply("Other", "AA:BB:CC:DD:EE:FF", true, true).status);
        TEST_ASSERT_TRUE(entry.value == saved);
        TEST_ASSERT_TRUE(mock_nvs::handles().empty());
    }
}

void test_pending_operation_survives_restart_and_repeated_wait_boot_fails_closed() {
    V1SettingsOperationStore first;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, first.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        first.startApply(1, "AA:BB:CC:DD:EE:FF",
                         V1SettingsOperationStore::Source::MaintenanceUi, true, true).status);

    V1SettingsOperationStore normalBoot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, normalBoot.begin());
    TEST_ASSERT_TRUE(normalBoot.beginNormalBoot());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::WaitingForDetector,
                          normalBoot.snapshot().state);

    V1SettingsOperationStore interruptedBoot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, interruptedBoot.begin());
    TEST_ASSERT_TRUE(interruptedBoot.beginNormalBoot());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Failed,
                          interruptedBoot.snapshot().state);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::Reason::Interrupted,
                          interruptedBoot.snapshot().reason);
}

void test_repeated_reboot_cannot_extend_interrupted_recapture() {
    V1SettingsOperationStore first;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, first.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        first.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", false, true).status);
    TEST_ASSERT_TRUE(first.markRunning(9));

    V1SettingsOperationStore firstReboot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, firstReboot.begin());
    TEST_ASSERT_TRUE(firstReboot.beginNormalBoot());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Recapturing,
                          firstReboot.snapshot().state);

    V1SettingsOperationStore secondReboot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, secondReboot.begin());
    TEST_ASSERT_TRUE(secondReboot.beginNormalBoot());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Partial,
                          secondReboot.snapshot().state);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::Reason::Interrupted,
                          secondReboot.snapshot().reason);
}

void test_component_truth_and_reason_survive_terminal_reboot() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        store.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", false, true).status);
    TEST_ASSERT_TRUE(store.markRunning(77));
    auto components = store.snapshot().components;
    auto& volume = components[static_cast<size_t>(V1SettingsOperationStore::Component::Volume)];
    volume.requested = true;
    volume.sent = true;
    volume.outcome = V1SettingsOperationStore::ComponentOutcome::Mismatch;
    volume.reason = V1SettingsOperationStore::ComponentReason::VolumeMismatch;
    auto& display = components[static_cast<size_t>(V1SettingsOperationStore::Component::Display)];
    display.requested = true;
    display.verified = true;
    display.outcome = V1SettingsOperationStore::ComponentOutcome::Unchanged;
    TEST_ASSERT_TRUE(store.updateComponents(components, 77));
    TEST_ASSERT_TRUE(store.markRecapturing(V1SettingsOperationStore::Reason::ApplyPartial));
    TEST_ASSERT_TRUE(store.finish(V1SettingsOperationStore::State::Partial,
                                  V1SettingsOperationStore::Reason::ApplyPartial));

    V1SettingsOperationStore rebooted;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, rebooted.begin());
    const auto& restored = rebooted.snapshot();
    TEST_ASSERT_EQUAL_UINT32(77, restored.executorOperationId);
    TEST_ASSERT_TRUE(restored.components[static_cast<size_t>(
        V1SettingsOperationStore::Component::Volume)].sent);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::ComponentReason::VolumeMismatch,
        restored.components[static_cast<size_t>(V1SettingsOperationStore::Component::Volume)].reason);
    const auto& unchanged = restored.components[static_cast<size_t>(
        V1SettingsOperationStore::Component::Display)];
    TEST_ASSERT_TRUE(unchanged.verified);
    TEST_ASSERT_FALSE(unchanged.sent);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::ComponentOutcome::Unchanged,
                          unchanged.outcome);
}

void test_app_policy_commit_failure_remains_partial_after_reboot() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        store.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", false, true).status);
    TEST_ASSERT_TRUE(store.markRunning(78));
    TEST_ASSERT_TRUE(store.markRecapturing(V1SettingsOperationStore::Reason::InTheBoxPersistFailed));
    TEST_ASSERT_TRUE(store.finish(V1SettingsOperationStore::State::Partial,
                                  V1SettingsOperationStore::Reason::InTheBoxPersistFailed));

    V1SettingsOperationStore rebooted;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, rebooted.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Partial, rebooted.snapshot().state);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::Reason::InTheBoxPersistFailed,
                          rebooted.snapshot().reason);
    TEST_ASSERT_EQUAL_STRING("in_the_box_persist_failed",
        V1SettingsOperationStore::reasonName(rebooted.snapshot().reason));
}

void test_component_success_shapes_fail_closed_and_noop_apply_is_valid() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        store.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", false, true).status);
    TEST_ASSERT_TRUE(store.markRunning(8));

    // A profile whose every policy is Unchanged is a legitimate verified
    // no-op. It requests no detector component and must remain readable.
    TEST_ASSERT_TRUE(store.finish(V1SettingsOperationStore::State::Succeeded,
                                  V1SettingsOperationStore::Reason::None));
    V1SettingsOperationStore noopReboot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, noopReboot.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Succeeded,
                          noopReboot.snapshot().state);

    mock_preferences::reset();
    V1SettingsOperationStore malformed;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, malformed.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        malformed.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", false, true).status);
    TEST_ASSERT_TRUE(malformed.markRunning(9));
    auto components = malformed.snapshot().components;
    auto& display = components[static_cast<size_t>(V1SettingsOperationStore::Component::Display)];
    display.requested = true;
    display.verified = true;
    display.outcome = V1SettingsOperationStore::ComponentOutcome::Mismatch;
    display.reason = V1SettingsOperationStore::ComponentReason::DisplayMismatch;
    TEST_ASSERT_FALSE(malformed.updateComponents(components, 9));

    V1SettingsOperationStore malformedReboot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, malformedReboot.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Running,
                          malformedReboot.snapshot().state);

    auto pendingSent = malformed.snapshot().components;
    auto& pending = pendingSent[static_cast<size_t>(V1SettingsOperationStore::Component::Display)];
    pending.requested = true;
    pending.sent = true;
    pending.verified = false;
    pending.outcome = V1SettingsOperationStore::ComponentOutcome::Pending;
    pending.reason = V1SettingsOperationStore::ComponentReason::None;
    TEST_ASSERT_FALSE(malformed.updateComponents(pendingSent, 9));

    auto sentWithoutTransportEvidence = malformed.snapshot().components;
    auto& sent = sentWithoutTransportEvidence[static_cast<size_t>(
        V1SettingsOperationStore::Component::Display)];
    sent.requested = true;
    sent.sent = false;
    sent.verified = false;
    sent.outcome = V1SettingsOperationStore::ComponentOutcome::Sent;
    sent.reason = V1SettingsOperationStore::ComponentReason::None;
    TEST_ASSERT_FALSE(malformed.updateComponents(sentWithoutTransportEvidence, 9));
}

void test_factory_reset_recovery_distinguishes_unproven_and_durable_send_windows() {
    V1SettingsOperationStore beforeSend;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, beforeSend.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        beforeSend.startFactoryReset("AA:BB:CC:DD:EE:FF", false, true).status);
    auto pending = beforeSend.snapshot().components;
    for (auto& component : pending) {
        component.requested = true;
        component.outcome = V1SettingsOperationStore::ComponentOutcome::Pending;
    }
    TEST_ASSERT_TRUE(beforeSend.updateComponents(pending, 0));
    TEST_ASSERT_TRUE(beforeSend.markRunning(0));
    TEST_ASSERT_FALSE(V1SettingsOperationStore::hasDurableFactoryResetSend(beforeSend.snapshot()));

    V1SettingsOperationStore interruptedBeforeSummary;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready,
                          interruptedBeforeSummary.begin());
    TEST_ASSERT_TRUE(interruptedBeforeSummary.beginNormalBoot());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Recapturing,
                          interruptedBeforeSummary.snapshot().state);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::Reason::Interrupted,
                          interruptedBeforeSummary.snapshot().reason);
    TEST_ASSERT_FALSE(V1SettingsOperationStore::hasDurableFactoryResetSend(
        interruptedBeforeSummary.snapshot()));

    mock_preferences::reset();
    V1SettingsOperationStore afterSend;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, afterSend.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        afterSend.startFactoryReset("AA:BB:CC:DD:EE:FF", false, true).status);
    auto sent = afterSend.snapshot().components;
    for (size_t index = 0; index < sent.size(); ++index) {
        sent[index].requested = true;
        sent[index].sent = true;
        sent[index].outcome = V1SettingsOperationStore::ComponentOutcome::Sent;
        sent[index].reason = index == static_cast<size_t>(V1SettingsOperationStore::Component::FactoryReset)
            ? V1SettingsOperationStore::ComponentReason::None
            : V1SettingsOperationStore::ComponentReason::FactoryDefaultUnverified;
    }
    TEST_ASSERT_TRUE(afterSend.updateComponents(sent, 0));
    TEST_ASSERT_TRUE(afterSend.markRunning(0));
    TEST_ASSERT_TRUE(V1SettingsOperationStore::hasDurableFactoryResetSend(afterSend.snapshot()));

    V1SettingsOperationStore interruptedAfterSummary;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready,
                          interruptedAfterSummary.begin());
    TEST_ASSERT_TRUE(interruptedAfterSummary.beginNormalBoot());
    TEST_ASSERT_TRUE(V1SettingsOperationStore::hasDurableFactoryResetSend(
        interruptedAfterSummary.snapshot()));

    std::array<uint8_t, 6> defaults{{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};
    TEST_ASSERT_TRUE(V1SettingsOperationStore::factoryUserDefaultsMatch(defaults, true));
    defaults[4] = 0xFE;
    TEST_ASSERT_FALSE(V1SettingsOperationStore::factoryUserDefaultsMatch(defaults, true));
    defaults[4] = 0xFF;
    TEST_ASSERT_FALSE(V1SettingsOperationStore::factoryUserDefaultsMatch(defaults, false));
}

void test_factory_reset_failure_before_send_is_durable_without_invented_component_truth() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        store.startFactoryReset("AA:BB:CC:DD:EE:FF", false, true).status);
    TEST_ASSERT_TRUE(store.finish(V1SettingsOperationStore::State::Failed,
                                  V1SettingsOperationStore::Reason::DetectorTimeout));

    V1SettingsOperationStore rebooted;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, rebooted.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Failed, rebooted.snapshot().state);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::Reason::DetectorTimeout,
                          rebooted.snapshot().reason);
    TEST_ASSERT_FALSE(rebooted.snapshot().components[static_cast<size_t>(
        V1SettingsOperationStore::Component::FactoryReset)].requested);
    TEST_ASSERT_FALSE(V1SettingsOperationStore::hasDurableFactoryResetSend(rebooted.snapshot()));
}

void test_preparing_apply_requires_the_recorded_fresh_ingress_boundary() {
    TEST_ASSERT_EQUAL_UINT32(123,
        V1SettingsOperationStore::requiredPreApplyIngressBoundary(
            V1SettingsOperationStore::State::Preparing, 123));
    TEST_ASSERT_EQUAL_UINT32(0,
        V1SettingsOperationStore::requiredPreApplyIngressBoundary(
            V1SettingsOperationStore::State::WaitingForDetector, 123));
}

void test_start_rejects_source_and_boot_flag_combinations_that_cannot_reload() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Invalid,
        store.startApply(0, "AA:BB:CC:DD:EE:FF",
                         static_cast<V1SettingsOperationStore::Source>(99), false, false).status);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Invalid,
        store.startApply(0, "AA:BB:CC:DD:EE:FF",
                         V1SettingsOperationStore::Source::TripleTap, true, false).status);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Invalid,
        store.startApply(0, "AA:BB:CC:DD:EE:FF",
                         V1SettingsOperationStore::Source::TripleTap, false, true).status);
    TEST_ASSERT_FALSE(store.snapshot().available);
}

void test_operation_identity_exhaustion_never_wraps_to_a_reused_id() {
    uint32_t next = 0;
    TEST_ASSERT_TRUE(V1SettingsOperationStore::nextOperationId(0, next));
    TEST_ASSERT_EQUAL_UINT32(1, next);
    next = 123;
    TEST_ASSERT_FALSE(V1SettingsOperationStore::nextOperationId(UINT32_MAX, next));
    TEST_ASSERT_EQUAL_UINT32(123, next);
}

void test_destructive_send_latch_blocks_resend_after_persistence_failure() {
    V1DestructiveSendLatch latch;
    int framesSent = 0;
    const auto sendIfAllowed = [&]() {
        if (!latch.shouldSend()) return;
        ++framesSent;
        latch.noteSent();
    };

    sendIfAllowed();
    // Models the immediately following NVS update failing. The next executor
    // tick may retry persistence, but it cannot emit another reset frame.
    mock_preferences::set_fail_writes(true);
    sendIfAllowed();
    sendIfAllowed();
    TEST_ASSERT_EQUAL_INT(1, framesSent);
    TEST_ASSERT_TRUE(latch.sent());
}

void test_fresh_observation_gate_waits_once_for_late_parser_evidence() {
    V1FreshObservationGate gate;
    TEST_ASSERT_FALSE(gate.completeFor(7));
    TEST_ASSERT_FALSE(gate.shouldWait(false, 999, 5000, 7));

    gate.noteFollowupComplete(1000, 7);
    TEST_ASSERT_TRUE(gate.completeFor(7));
    TEST_ASSERT_FALSE(gate.completeFor(8));
    TEST_ASSERT_TRUE(gate.shouldWait(false, 5999, 5000, 7));
    TEST_ASSERT_FALSE(gate.shouldWait(true, 1001, 5000, 7));

    // A duplicate callback cannot extend the bounded wait window.
    gate.noteFollowupComplete(5900, 7);
    TEST_ASSERT_FALSE(gate.shouldWait(false, 6000, 5000, 7));

    // Starting an explicit capture in the same session invalidates any earlier
    // stable callback; only that capture's callback may reopen admission.
    gate.beginCapture(7);
    TEST_ASSERT_FALSE(gate.completeFor(7));
    gate.noteFollowupComplete(6100, 7);
    TEST_ASSERT_TRUE(gate.shouldWait(false, 11099, 5000, 7));

    // A replacement BLE session invalidates the old completion and receives
    // its own bounded window once that session's follow-up completes.
    TEST_ASSERT_TRUE(gate.observeSession(8));
    TEST_ASSERT_FALSE(gate.completeFor(7));
    TEST_ASSERT_FALSE(gate.completeFor(8));
    TEST_ASSERT_FALSE(gate.observeSession(8));
    gate.noteFollowupComplete(7000, 8);
    TEST_ASSERT_TRUE(gate.completeFor(8));
    TEST_ASSERT_TRUE(gate.shouldWait(false, 11999, 5000, 8));

    gate.reset();
    TEST_ASSERT_FALSE(gate.completeFor(8));
}

void test_short_and_crc_corrupt_records_fail_closed_and_block_new_admission() {
    const auto corruptAndVerify = [](bool truncate) {
        V1SettingsOperationStore writer;
        TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, writer.begin());
        TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
            writer.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", true, true).status);
        std::vector<uint8_t> blob = mock_preferences::getBlob(
            V1SettingsOperationStore::namespaceForTest(),
            V1SettingsOperationStore::recordKeyForTest());
        TEST_ASSERT_GREATER_THAN(4u, blob.size());
        if (truncate) blob.pop_back();
        else blob[3] ^= 0x80u;
        auto& entry = mock_preferences::ensureNamespace(
            V1SettingsOperationStore::namespaceForTest())[
                V1SettingsOperationStore::recordKeyForTest()];
        entry.type = PT_BLOB;
        entry.value = std::move(blob);

        V1SettingsOperationStore corrupted;
        TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Corrupt, corrupted.begin());
        TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::StorageUnavailable,
            corrupted.startProfileApply("Other", "AA:BB:CC:DD:EE:FF", true, true).status);
    };

    corruptAndVerify(true);
    mock_preferences::reset();
    corruptAndVerify(false);
}

void test_checksum_valid_unterminated_record_strings_fail_closed() {
    V1SettingsOperationStore writer;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, writer.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        writer.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", true, true).status);
    std::vector<uint8_t> blob = mock_preferences::getBlob(
        V1SettingsOperationStore::namespaceForTest(),
        V1SettingsOperationStore::recordKeyForTest());

    static constexpr char address[] = "AA:BB:CC:DD:EE:FF";
    size_t addressOffset = blob.size();
    for (size_t offset = 0; offset + sizeof(address) <= blob.size(); ++offset) {
        if (std::memcmp(blob.data() + offset, address, sizeof(address)) == 0) {
            addressOffset = offset;
            break;
        }
    }
    TEST_ASSERT_LESS_THAN(blob.size(), addressOffset);

    const auto crc32 = [](const uint8_t* data, size_t length) {
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t index = 0; index < length; ++index) {
            crc ^= data[index];
            for (unsigned bit = 0; bit < 8; ++bit) {
                crc = (crc >> 1u) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
            }
        }
        return crc ^ 0xFFFFFFFFu;
    };
    TEST_ASSERT_GREATER_OR_EQUAL_UINT(sizeof(uint32_t), blob.size());
    for (bool unterminatedProfile : {false, true}) {
        auto invalid = blob;
        if (unterminatedProfile) {
            // No later field supplies an accidental terminator after the name.
            std::fill(invalid.begin() + addressOffset + sizeof(address), invalid.end(), 'A');
        } else {
            invalid[addressOffset + sizeof(address) - 1u] = 'A';
        }
        const uint32_t checksum = crc32(invalid.data(), invalid.size() - sizeof(uint32_t));
        std::memcpy(invalid.data() + invalid.size() - sizeof(checksum), &checksum, sizeof(checksum));
        auto& entry = mock_preferences::ensureNamespace(
            V1SettingsOperationStore::namespaceForTest())[V1SettingsOperationStore::recordKeyForTest()];
        entry.type = PT_BLOB;
        entry.value = std::move(invalid);

        V1SettingsOperationStore corrupted;
        TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Corrupt, corrupted.begin());
        TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::StorageUnavailable,
            corrupted.startProfileApply("Other", "AA:BB:CC:DD:EE:FF", true, true).status);
    }
}

void test_failed_nvs_update_does_not_publish_false_state() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        store.startApply(0, "AA:BB:CC:DD:EE:FF",
                         V1SettingsOperationStore::Source::TripleTap, false, false).status);
    mock_preferences::set_fail_writes(true);
    TEST_ASSERT_FALSE(store.markRunning(12));
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::WaitingForDetector,
                          store.snapshot().state);
}

void test_return_ack_is_durable_and_not_replayed_on_later_normal_boot() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        store.startApply(0, "AA:BB:CC:DD:EE:FF",
                         V1SettingsOperationStore::Source::MaintenanceUi, true, true).status);
    TEST_ASSERT_TRUE(store.finish(V1SettingsOperationStore::State::Failed,
                                  V1SettingsOperationStore::Reason::DetectorTimeout));

    // Models power loss after the maintenance marker was committed but before
    // the normal runtime could consume the return flag.
    V1SettingsOperationStore maintenanceBoot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, maintenanceBoot.begin());
    TEST_ASSERT_TRUE(maintenanceBoot.snapshot().returnToMaintenance);
    TEST_ASSERT_TRUE(maintenanceBoot.acknowledgeReturnToMaintenance());

    V1SettingsOperationStore laterNormalBoot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, laterNormalBoot.begin());
    TEST_ASSERT_FALSE(laterNormalBoot.snapshot().returnToMaintenance);
    TEST_ASSERT_TRUE(laterNormalBoot.beginNormalBoot());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Failed,
                          laterNormalBoot.snapshot().state);
}

void test_failed_return_ack_preserves_retryable_return_intent() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        store.startApply(0, "AA:BB:CC:DD:EE:FF",
                         V1SettingsOperationStore::Source::MaintenanceUi, true, true).status);
    TEST_ASSERT_TRUE(store.finish(V1SettingsOperationStore::State::Failed,
                                  V1SettingsOperationStore::Reason::DetectorTimeout));

    mock_preferences::set_fail_writes(true);
    TEST_ASSERT_FALSE(store.acknowledgeReturnToMaintenance());
    TEST_ASSERT_TRUE(store.snapshot().returnToMaintenance);

    mock_preferences::set_fail_writes(false);
    V1SettingsOperationStore retry;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, retry.begin());
    TEST_ASSERT_TRUE(retry.snapshot().returnToMaintenance);
    TEST_ASSERT_TRUE(retry.acknowledgeReturnToMaintenance());
}

void test_interrupted_terminal_return_owns_detector_admission_until_acknowledged() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        store.startProfileApply("Road", "AA:BB:CC:DD:EE:FF", false, true).status);
    TEST_ASSERT_TRUE(store.markRunning(9));

    V1SettingsOperationStore firstReboot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, firstReboot.begin());
    TEST_ASSERT_TRUE(firstReboot.beginNormalBoot());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Recapturing,
                          firstReboot.snapshot().state);

    V1SettingsOperationStore interruptedBoot;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, interruptedBoot.begin());
    TEST_ASSERT_TRUE(interruptedBoot.beginNormalBoot());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Partial,
                          interruptedBoot.snapshot().state);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::Reason::Interrupted,
                          interruptedBoot.snapshot().reason);
    TEST_ASSERT_FALSE(interruptedBoot.isActive());
    TEST_ASSERT_TRUE(interruptedBoot.snapshot().returnToMaintenance);
    TEST_ASSERT_TRUE(interruptedBoot.requiresExclusiveDetectorAdmission());
    const uint32_t terminalOperationId = interruptedBoot.snapshot().operationId;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Active,
        interruptedBoot.startApply(1, "AA:BB:CC:DD:EE:FF",
                                   V1SettingsOperationStore::Source::TripleTap,
                                   false, false).status);
    TEST_ASSERT_EQUAL_UINT32(terminalOperationId, interruptedBoot.snapshot().operationId);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::State::Partial,
                          interruptedBoot.snapshot().state);
    TEST_ASSERT_TRUE(interruptedBoot.snapshot().returnToMaintenance);

    TEST_ASSERT_TRUE(interruptedBoot.acknowledgeReturnToMaintenance());
    TEST_ASSERT_FALSE(interruptedBoot.snapshot().returnToMaintenance);
    TEST_ASSERT_FALSE(interruptedBoot.requiresExclusiveDetectorAdmission());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        interruptedBoot.startApply(1, "AA:BB:CC:DD:EE:FF",
                                   V1SettingsOperationStore::Source::TripleTap,
                                   false, false).status);
    TEST_ASSERT_TRUE(interruptedBoot.snapshot().operationId != terminalOperationId);
}

void test_return_retry_policy_is_bounded_and_rollover_safe() {
    using namespace V1SettingsOperationPolicy;

    ReturnToMaintenanceRetry retry;
    TEST_ASSERT_TRUE(retry.due(100u));
    retry.defer(100u);
    TEST_ASSERT_FALSE(retry.due(2099u));
    TEST_ASSERT_TRUE(retry.due(2100u));

    retry.defer(UINT32_MAX - 500u);
    TEST_ASSERT_FALSE(retry.due(UINT32_MAX));
    TEST_ASSERT_FALSE(retry.due(1498u));
    TEST_ASSERT_TRUE(retry.due(1499u));

    retry.clear();
    TEST_ASSERT_TRUE(retry.due(1499u));
}

void test_return_retry_deadline_zero_remains_armed_at_exact_rollover() {
    using namespace V1SettingsOperationPolicy;

    ReturnToMaintenanceRetry retry;
    const uint32_t exactZeroDeadlineStart = UINT32_MAX - kReturnToMaintenanceRetryMs + 1u;
    retry.defer(exactZeroDeadlineStart);

    TEST_ASSERT_FALSE(retry.due(exactZeroDeadlineStart));
    TEST_ASSERT_FALSE(retry.due(UINT32_MAX));
    TEST_ASSERT_TRUE(retry.due(0u));
}

void test_new_operation_is_rejected_while_one_is_active_and_storage_failures_are_retryable() {
    V1SettingsOperationStore store;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Started,
        store.startApply(0, "AA:BB:CC:DD:EE:FF",
                         V1SettingsOperationStore::Source::TripleTap, false, false).status);
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::Active,
        store.startApply(1, "AA:BB:CC:DD:EE:FF",
                         V1SettingsOperationStore::Source::TripleTap, false, false).status);

    mock_preferences::reset();
    mock_preferences::set_fail_begin_for_namespace(V1SettingsOperationStore::namespaceForTest());
    V1SettingsOperationStore unavailable;
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::LoadStatus::Unavailable, unavailable.begin());
    TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::StartStatus::StorageUnavailable,
        unavailable.startApply(0, "AA:BB:CC:DD:EE:FF",
                               V1SettingsOperationStore::Source::TripleTap, false, false).status);
}

void test_capture_preserves_legacy_mutation_record_and_newest_operation_wins() {
    using Store = V1SettingsOperationStore;
    Store store;
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
    const char* address = "AA:BB:CC:DD:EE:FF";
    const auto prior = store.startApply(1, address, Store::Source::TripleTap, false, false);
    TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started, prior.status);
    TEST_ASSERT_TRUE(store.finish(Store::State::Failed, Store::Reason::DetectorTimeout));
    const auto mutation = mock_preferences::getBlob(Store::namespaceForTest(), Store::recordKeyForTest());

    const auto capture = store.startProfileCapture(address);
    TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started, capture.status);
    TEST_ASSERT_EQUAL_UINT32(prior.operationId + 1, capture.operationId);
    TEST_ASSERT_TRUE(store.beginNormalBoot());
    TEST_ASSERT_TRUE(store.finishProfileCapture(27, true));
    TEST_ASSERT_TRUE(store.acknowledgeReturnToMaintenance());
    TEST_ASSERT_TRUE(mutation == mock_preferences::getBlob(Store::namespaceForTest(), Store::recordKeyForTest()));

    Store next;
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, next.begin());
    TEST_ASSERT_EQUAL_UINT32(capture.operationId, next.snapshot().operationId);
    TEST_ASSERT_EQUAL_UINT32(27, next.snapshot().captureBootId);
    const auto apply = next.startApply(1, address, Store::Source::TripleTap, false, false);
    TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started, apply.status);
    TEST_ASSERT_EQUAL_UINT32(capture.operationId + 1, apply.operationId);

    Store reloaded;
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, reloaded.begin());
    TEST_ASSERT_EQUAL_UINT32(apply.operationId, reloaded.snapshot().operationId);
    TEST_ASSERT_EQUAL_UINT32(0, reloaded.snapshot().captureBootId);
}

namespace {
using Store = V1SettingsOperationStore;
using legacy_capture_fixture::captureTarget;
using legacy_capture_fixture::installLegacyCapture;

void settleMutation(Store& store) {
    TEST_ASSERT_EQUAL_INT(Store::StartStatus::Started,
        store.startApply(0, captureTarget, Store::Source::TripleTap, false, false).status);
    TEST_ASSERT_TRUE(store.finish(Store::State::Failed, Store::Reason::DetectorTimeout));
}
}

void test_mutation_after_downgrade_owns_status_and_new_ids_clear_both_records() {
    for (unsigned captureCount : {1u, 2u}) {
        for (bool completed : {false, true}) {
            setUp();
            Store legacy;
            TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, legacy.begin());
            settleMutation(legacy);
            Store current;
            TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, current.begin());
            for (unsigned index = 0; index < captureCount; ++index) {
                TEST_ASSERT_EQUAL_UINT32(2u + index, current.startProfileCapture(captureTarget).operationId);
                TEST_ASSERT_TRUE(current.beginNormalBoot());
                TEST_ASSERT_TRUE(current.finishProfileCapture(40u + index, true));
                TEST_ASSERT_TRUE(current.acknowledgeReturnToMaintenance());
            }
            // The installed mutation-only reader sees exactly the mutation
            // record legacy already holds. Its next Apply has ID 2 in both cases.
            TEST_ASSERT_EQUAL_UINT32(2, legacy.startProfileApply("Road", captureTarget, true, true).operationId);
            if (completed) {
                TEST_ASSERT_TRUE(legacy.finish(Store::State::Failed, Store::Reason::DetectorTimeout));
                TEST_ASSERT_TRUE(legacy.acknowledgeReturnToMaintenance());
            }
            Store upgraded;
            TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, upgraded.begin());
            TEST_ASSERT_EQUAL_INT(Store::Kind::ApplyProfile, upgraded.snapshot().kind);
            TEST_ASSERT_EQUAL_UINT32(2, upgraded.snapshot().operationId);
            TEST_ASSERT_EQUAL_INT(completed ? Store::State::Failed : Store::State::PendingNormalBoot,
                                  upgraded.snapshot().state);
            TEST_ASSERT_EQUAL(!completed, upgraded.requiresExclusiveDetectorAdmission());
            if (!completed) {
                TEST_ASSERT_TRUE(upgraded.finish(Store::State::Failed, Store::Reason::DetectorTimeout));
                TEST_ASSERT_TRUE(upgraded.acknowledgeReturnToMaintenance());
            }
            mock_preferences::set_fail_writes(true);
            TEST_ASSERT_EQUAL_INT(Store::StartStatus::StorageUnavailable,
                                  upgraded.startProfileCapture(captureTarget).status);
            mock_preferences::set_fail_writes(false);
            Store retry;
            TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, retry.begin());
            TEST_ASSERT_EQUAL_INT(Store::Kind::ApplyProfile, retry.snapshot().kind);
            TEST_ASSERT_EQUAL_UINT32(2u + captureCount, retry.startProfileCapture(captureTarget).operationId);
        }
    }
}

void test_ambiguous_unmarked_capture_is_retired_without_replacing_mutation_status() {
    for (bool completed : {false, true}) {
        for (bool failRetirement : {false, true}) {
            setUp();
            Store store;
            TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
            settleMutation(store);
            settleMutation(store);
            installLegacyCapture(completed, true);
            const auto original = mock_preferences::getBlob("v1setjob", "capture");

            mock_preferences::set_fail_writes(failRetirement);
            TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
            TEST_ASSERT_EQUAL_INT(Store::Kind::ApplySlot, store.snapshot().kind);
            TEST_ASSERT_EQUAL_UINT32(2, store.snapshot().operationId);
            TEST_ASSERT_EQUAL_UINT32(0, store.snapshot().captureBootId);
            TEST_ASSERT_TRUE(store.requiresReadOnlyDetectorBoot());
            TEST_ASSERT_TRUE(store.requiresExclusiveDetectorAdmission());
            TEST_ASSERT_TRUE(store.beginNormalBoot());
            TEST_ASSERT_TRUE(store.requiresReadOnlyDetectorBoot());
            TEST_ASSERT_EQUAL_INT(Store::StartStatus::Active,
                store.startApply(0, captureTarget, Store::Source::TripleTap, false, false).status);
            TEST_ASSERT_TRUE(store.acknowledgeReturnToMaintenance());
            TEST_ASSERT_EQUAL_INT(Store::Kind::ApplySlot, store.snapshot().kind);
            TEST_ASSERT_EQUAL(failRetirement, original == mock_preferences::getBlob("v1setjob", "capture"));

            mock_preferences::set_fail_writes(false);
            Store reboot;
            TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, reboot.begin());
            TEST_ASSERT_EQUAL(failRetirement, reboot.requiresReadOnlyDetectorBoot());
            TEST_ASSERT_EQUAL_INT(Store::Kind::ApplySlot, reboot.snapshot().kind);
            TEST_ASSERT_EQUAL_UINT32(4, reboot.startProfileCapture(captureTarget).operationId);
        }
    }
}

void test_unmarked_capture_survives_alone_and_never_displaces_pending_mutation() {
    Store store;
    installLegacyCapture(true, false);
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_UINT32(42, store.snapshot().captureBootId);
    installLegacyCapture(false, true);
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
    TEST_ASSERT_TRUE(store.requiresReadOnlyDetectorBoot());
    TEST_ASSERT_TRUE(store.beginNormalBoot());
    TEST_ASSERT_TRUE(store.finishProfileCapture(51, true));
    TEST_ASSERT_TRUE(store.acknowledgeReturnToMaintenance());
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_UINT32(51, store.snapshot().captureBootId);

    setUp();
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
    settleMutation(store);
    TEST_ASSERT_EQUAL_UINT32(2, store.startProfileApply("Road", captureTarget, true, true).operationId);
    installLegacyCapture(false, true);
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(Store::Kind::ApplyProfile, store.snapshot().kind);
    TEST_ASSERT_EQUAL_INT(Store::State::PendingNormalBoot, store.snapshot().state);
    TEST_ASSERT_TRUE(store.requiresExclusiveDetectorAdmission());
    TEST_ASSERT_FALSE(store.requiresReadOnlyDetectorBoot());
}

void test_capture_detects_loss_of_preceding_mutation_and_recovers_when_restored() {
    Store store;
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
    settleMutation(store);
    TEST_ASSERT_EQUAL_UINT32(2, store.startProfileCapture(captureTarget).operationId);
    auto& entries = mock_preferences::ensureNamespace("v1setjob");
    auto mutation = entries.at("record");
    entries.erase("record");
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Corrupt, store.begin());
    TEST_ASSERT_TRUE(store.requiresReadOnlyDetectorBoot());
    entries["record"] = mutation;
    TEST_ASSERT_EQUAL_INT(Store::LoadStatus::Ready, store.begin());
    TEST_ASSERT_EQUAL_INT(Store::Kind::CaptureProfile, store.snapshot().kind);
    TEST_ASSERT_EQUAL_UINT32(2, store.snapshot().operationId);
}

void test_warning_admission_follows_durable_parked_intent_across_boots() {
    using Store = V1SettingsOperationStore;
    constexpr char detector[] = "AA:BB:CC:DD:EE:FF";
    for (auto kind : {Store::Kind::ApplyProfile, Store::Kind::ApplySlot, Store::Kind::FactoryReset, Store::Kind::CaptureProfile}) {
        setUp();
        Store store;
        TEST_ASSERT_EQUAL(Store::LoadStatus::Ready, store.begin());
        TEST_ASSERT_FALSE(store.requiresParkedBoot());
        Store::StartResult result;
        switch (kind) {
        case Store::Kind::ApplyProfile: result = store.startProfileApply("Highway", detector, true, true); break;
        case Store::Kind::ApplySlot: result = store.startApply(0, detector, Store::Source::MaintenanceUi, true, true); break;
        case Store::Kind::FactoryReset: result = store.startFactoryReset(detector, true, true); break;
        case Store::Kind::CaptureProfile: result = store.startProfileCapture(detector); break;
        default: TEST_FAIL_MESSAGE("Unexpected parked operation");
        }
        TEST_ASSERT_EQUAL(Store::StartStatus::Started, result.status);
        Store reboot;
        TEST_ASSERT_EQUAL(Store::LoadStatus::Ready, reboot.begin());
        TEST_ASSERT_TRUE(reboot.requiresParkedBoot());
        TEST_ASSERT_TRUE(reboot.beginNormalBoot());
        TEST_ASSERT_TRUE(reboot.finish(Store::State::Failed, Store::Reason::DetectorTimeout));
        TEST_ASSERT_TRUE(reboot.requiresParkedBoot());
        TEST_ASSERT_TRUE(reboot.acknowledgeReturnToMaintenance());
        Store drive;
        TEST_ASSERT_EQUAL(Store::LoadStatus::Ready, drive.begin());
        TEST_ASSERT_FALSE(drive.requiresParkedBoot());
        TEST_ASSERT_EQUAL(Store::StartStatus::Started,
            drive.startApply(1, detector, Store::Source::TripleTap, false, false).status);
        TEST_ASSERT_FALSE(drive.requiresParkedBoot());
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_warning_admission_follows_durable_parked_intent_across_boots);
    RUN_TEST(test_mutation_after_downgrade_owns_status_and_new_ids_clear_both_records);
    RUN_TEST(test_ambiguous_unmarked_capture_is_retired_without_replacing_mutation_status);
    RUN_TEST(test_unmarked_capture_survives_alone_and_never_displaces_pending_mutation);
    RUN_TEST(test_capture_detects_loss_of_preceding_mutation_and_recovers_when_restored);
    RUN_TEST(test_capture_preserves_legacy_mutation_record_and_newest_operation_wins);
    RUN_TEST(test_component_outcomes_preserve_numeric_names_and_installed_record_bytes);
    RUN_TEST(test_fresh_namespace_is_ready_and_can_create_first_operation);
    RUN_TEST(test_unreadable_pending_record_blocks_replacement_and_recovers_original_on_reload);
    RUN_TEST(test_wrong_type_and_oversized_records_are_corrupt_and_never_replaced);
    RUN_TEST(test_pending_operation_survives_restart_and_repeated_wait_boot_fails_closed);
    RUN_TEST(test_repeated_reboot_cannot_extend_interrupted_recapture);
    RUN_TEST(test_component_truth_and_reason_survive_terminal_reboot);
    RUN_TEST(test_app_policy_commit_failure_remains_partial_after_reboot);
    RUN_TEST(test_component_success_shapes_fail_closed_and_noop_apply_is_valid);
    RUN_TEST(test_factory_reset_recovery_distinguishes_unproven_and_durable_send_windows);
    RUN_TEST(test_factory_reset_failure_before_send_is_durable_without_invented_component_truth);
    RUN_TEST(test_preparing_apply_requires_the_recorded_fresh_ingress_boundary);
    RUN_TEST(test_start_rejects_source_and_boot_flag_combinations_that_cannot_reload);
    RUN_TEST(test_operation_identity_exhaustion_never_wraps_to_a_reused_id);
    RUN_TEST(test_destructive_send_latch_blocks_resend_after_persistence_failure);
    RUN_TEST(test_fresh_observation_gate_waits_once_for_late_parser_evidence);
    RUN_TEST(test_short_and_crc_corrupt_records_fail_closed_and_block_new_admission);
    RUN_TEST(test_checksum_valid_unterminated_record_strings_fail_closed);
    RUN_TEST(test_failed_nvs_update_does_not_publish_false_state);
    RUN_TEST(test_return_ack_is_durable_and_not_replayed_on_later_normal_boot);
    RUN_TEST(test_failed_return_ack_preserves_retryable_return_intent);
    RUN_TEST(test_interrupted_terminal_return_owns_detector_admission_until_acknowledged);
    RUN_TEST(test_return_retry_policy_is_bounded_and_rollover_safe);
    RUN_TEST(test_return_retry_deadline_zero_remains_armed_at_exact_rollover);
    RUN_TEST(test_new_operation_is_rejected_while_one_is_active_and_storage_failures_are_retryable);
    return UNITY_END();
}
