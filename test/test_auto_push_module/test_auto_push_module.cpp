#include <unity.h>

#include "../mocks/Arduino.h"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

#include "../../include/config.h"

#include "../mocks/ble_client.h"
#include "../mocks/settings.h"
#include "../mocks/v1_profiles.h"
#include "../mocks/modules/speed_mute/speed_mute_module.h"
#include "../../src/modules/volume_fade/volume_fade_module.cpp"

#include "../../src/packet_parser.h"
#include "../../src/packet_parser.cpp"
#include "../../src/packet_parser_alerts.cpp"
#include "../../src/modules/quiet/quiet_coordinator_module.cpp"
#include "../../src/modules/quiet/quiet_coordinator_templates.h"
#include "../../src/modules/auto_push/auto_push_module.cpp"

// Exercise response ingress through the production queue and parser as well as
// the AutoPush owner. Only the synchronous BLE transport is mocked.
#include "../mocks/modules/power/power_module.h"
class DisplayPreviewModule {
  public:
    bool isRunning() const { return false; }
    void cancel() {}
};
#include "../../src/modules/ble/ble_queue_module.cpp"

#include <array>
#include <vector>

static V1BLEClient ble;
static unsigned profilePresentationCalls = 0;
static void presentProfile(int, void*) { ++profilePresentationCalls; }
static PacketParser parser;
static SettingsManager settings;
static V1ProfileManager profiles;
static QuietCoordinatorModule quiet;
static AutoPushModule module;
static BleQueueModule protocolQueue;

namespace {

std::vector<uint8_t> makeV1Packet(uint8_t id, const std::vector<uint8_t>& data,
                                  uint8_t origin = 0xEA, uint8_t destination = 0) {
    if (destination == 0) destination = id == PACKET_ID_DISPLAY_DATA ? 0xD8 : 0xD6;
    std::vector<uint8_t> packet{0xAA, destination, origin, id,
                                static_cast<uint8_t>(data.size() + (origin == 0xEA ? 1 : 0))};
    packet.insert(packet.end(), data.begin(), data.end());
    if (origin == 0xEA) {
        uint8_t checksum = 0;
        for (uint8_t value : packet) checksum = static_cast<uint8_t>(checksum + value);
        packet.push_back(checksum);
    }
    packet.push_back(0xAB);
    return packet;
}

void parseVersion(uint32_t version = 41039) {
    const uint8_t major = static_cast<uint8_t>((version / 10000) % 10);
    const uint8_t minor = static_cast<uint8_t>((version / 1000) % 10);
    const uint8_t r1 = static_cast<uint8_t>((version / 100) % 10);
    const uint8_t r2 = static_cast<uint8_t>((version / 10) % 10);
    const uint8_t control = static_cast<uint8_t>(version % 10);
    const auto packet = makeV1Packet(PACKET_ID_RESP_VERSION,
                                     {'v', static_cast<uint8_t>('0' + major), '.', static_cast<uint8_t>('0' + minor),
                                      static_cast<uint8_t>('0' + r1), static_cast<uint8_t>('0' + r2),
                                      static_cast<uint8_t>('0' + control)});
    TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), mockMillis));
    ble.onV1FirmwareVersionReceived(version);
}

void observeDisplay(bool on, uint8_t mode, uint8_t origin = 0xEA, bool corruptChecksum = false,
                    uint8_t destination = 0xD8, uint32_t ingressSequence = UINT32_MAX,
                    V1BluetoothIndicatorState bluetooth = V1BluetoothIndicatorState::Off) {
    const uint8_t aux0 = static_cast<uint8_t>(0x04 | (on ? 0x08 : 0x00));
    uint8_t aux1 = static_cast<uint8_t>((mode & 0x03) << 2);
    if (bluetooth == V1BluetoothIndicatorState::Blinking) aux1 |= 0x40;
    else if (bluetooth == V1BluetoothIndicatorState::On) aux1 |= 0xC0;
    auto packet = makeV1Packet(PACKET_ID_DISPLAY_DATA,
                               {0x3F, 0x3F, 0x00, 0x00, 0x00, aux0,
                                aux1, 0x52}, origin, destination);
    if (corruptChecksum && origin == 0xEA) packet[packet.size() - 2] ^= 0x01;
    if (ingressSequence == UINT32_MAX) ingressSequence = ble.noteV1NotificationIngress();
    const bool parsed = parser.parse(packet.data(), packet.size(), mockMillis, ingressSequence);
    const bool expected = !corruptChecksum && destination == 0xD8 &&
                          (origin == 0xEA || origin == 0xE9);
    TEST_ASSERT_EQUAL(expected, parsed);
}

void observeCurrentVolume(uint8_t main, uint8_t muted, uint8_t origin = 0xEA,
                          bool corruptChecksum = false, uint8_t destination = 0xD6,
                          uint32_t ingressSequence = UINT32_MAX) {
    auto packet = makeV1Packet(PACKET_ID_RESP_CURRENT_VOLUME, {main, muted}, origin, destination);
    if (corruptChecksum && origin == 0xEA) packet[packet.size() - 2] ^= 0x01;
    if (ingressSequence == UINT32_MAX) ingressSequence = ble.noteV1NotificationIngress();
    const bool parsed = parser.parse(packet.data(), packet.size(), mockMillis, ingressSequence);
    TEST_ASSERT_EQUAL(!corruptChecksum, parsed);
}

void observeAllVolume(uint8_t main, uint8_t muted, uint8_t savedMain, uint8_t savedMuted,
                      uint8_t origin = 0xEA, bool corruptChecksum = false,
                      uint8_t destination = 0xD6, uint32_t ingressSequence = UINT32_MAX) {
    auto packet = makeV1Packet(PACKET_ID_RESP_ALL_VOLUME, {main, muted, savedMain, savedMuted},
                               origin, destination);
    if (corruptChecksum && origin == 0xEA) packet[packet.size() - 2] ^= 0x01;
    if (ingressSequence == UINT32_MAX) ingressSequence = ble.noteV1NotificationIngress();
    const bool parsed = parser.parse(packet.data(), packet.size(), mockMillis, ingressSequence);
    TEST_ASSERT_EQUAL(!corruptChecksum && destination == 0xD6, parsed);
}

void observeSweepMax(uint8_t maxIndex, uint32_t ingressSequence = UINT32_MAX,
                     bool corruptChecksum = false, uint8_t destination = 0xD6) {
    auto packet = makeV1Packet(PACKET_ID_RESP_MAX_SWEEP_INDEX, {maxIndex}, 0xEA, destination);
    if (corruptChecksum) packet[packet.size() - 2] ^= 0x01;
    if (ingressSequence == UINT32_MAX) ingressSequence = ble.noteV1NotificationIngress();
    const bool parsed = parser.parse(packet.data(), packet.size(), mockMillis, ingressSequence);
    TEST_ASSERT_EQUAL(!corruptChecksum && destination == 0xD6, parsed);
}

void observeSweepSections(const V1DetectorSnapshot& snapshot,
                          uint32_t ingressSequence = UINT32_MAX) {
    const auto hi = [](uint16_t value) { return static_cast<uint8_t>(value >> 8); };
    const auto lo = [](uint16_t value) { return static_cast<uint8_t>(value & 0xFF); };
    TEST_ASSERT_GREATER_THAN_UINT8(0, snapshot.sweepSectionCount);
    TEST_ASSERT_LESS_OR_EQUAL_UINT8(3, snapshot.sweepSectionCount);
    std::vector<uint8_t> data;
    data.reserve(static_cast<size_t>(snapshot.sweepSectionCount) * 5u);
    for (uint8_t index = 0; index < snapshot.sweepSectionCount; ++index) {
        const auto& section = snapshot.sweepSections[index];
        data.push_back(static_cast<uint8_t>(((index + 1u) << 4u) | snapshot.sweepSectionCount));
        data.push_back(hi(section.upperMHz));
        data.push_back(lo(section.upperMHz));
        data.push_back(hi(section.lowerMHz));
        data.push_back(lo(section.lowerMHz));
    }
    const auto packet = makeV1Packet(PACKET_ID_RESP_SWEEP_SECTIONS, data);
    if (ingressSequence == UINT32_MAX) ingressSequence = ble.noteV1NotificationIngress();
    TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), mockMillis, ingressSequence));
}

void observeSweepDefinition(uint8_t index, uint16_t lower, uint16_t upper,
                            uint32_t ingressSequence = UINT32_MAX,
                            bool corruptChecksum = false, uint8_t destination = 0xD6,
                            bool expectCollectorConflict = false) {
    auto packet = makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION,
                               {static_cast<uint8_t>(0x80u | index),
                                static_cast<uint8_t>(upper >> 8), static_cast<uint8_t>(upper & 0xFF),
                                static_cast<uint8_t>(lower >> 8), static_cast<uint8_t>(lower & 0xFF)},
                               0xEA, destination);
    if (corruptChecksum) packet[packet.size() - 2] ^= 0x01;
    if (ingressSequence == UINT32_MAX) ingressSequence = ble.noteV1NotificationIngress();
    const bool parsed = parser.parse(packet.data(), packet.size(), mockMillis, ingressSequence);
    TEST_ASSERT_EQUAL(!corruptChecksum && destination == 0xD6 && !expectCollectorConflict, parsed);
}

void observeSweepWriteResult(uint8_t result, uint32_t ingressSequence = UINT32_MAX) {
    const auto packet = makeV1Packet(PACKET_ID_RESP_SWEEP_WRITE_RESULT, {result});
    if (ingressSequence == UINT32_MAX) ingressSequence = ble.noteV1NotificationIngress();
    TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), mockMillis, ingressSequence));
}

void observeCapturedSweepSections(const V1DetectorSnapshot& snapshot) {
    const uint32_t ingress = ble.noteV1NotificationIngress();
    TEST_ASSERT_TRUE(ble.sessionSweepResponseEligible(
        PACKET_ID_RESP_SWEEP_SECTIONS, ingress));
    if (ble.consumeSessionSweepParserReset(PACKET_ID_RESP_SWEEP_SECTIONS)) {
        parser.resetSweepSectionsObservation();
    }
    observeSweepSections(snapshot, ingress);
    const auto& observed = parser.sweepSectionsObservation();
    ble.onSweepSectionsReceived(observed.available && observed.complete &&
                                !observed.poisoned);
}

void observeCapturedSweepMax(uint8_t maxIndex) {
    const uint32_t ingress = ble.noteV1NotificationIngress();
    TEST_ASSERT_TRUE(ble.sessionSweepResponseEligible(
        PACKET_ID_RESP_MAX_SWEEP_INDEX, ingress));
    if (ble.consumeSessionSweepParserReset(PACKET_ID_RESP_MAX_SWEEP_INDEX)) {
        parser.resetSweepMaxObservation();
    }
    observeSweepMax(maxIndex, ingress);
    const auto& observed = parser.sweepMaxObservation();
    ble.onSweepMaxReceived(observed.available && !observed.poisoned);
}

void observeCapturedSweepDefinition(uint8_t index, uint16_t lower, uint16_t upper) {
    const uint32_t ingress = ble.noteV1NotificationIngress();
    TEST_ASSERT_TRUE(ble.sessionSweepResponseEligible(
        PACKET_ID_RESP_SWEEP_DEFINITION, ingress));
    if (ble.consumeSessionSweepParserReset(PACKET_ID_RESP_SWEEP_DEFINITION)) {
        parser.resetSweepDefinitionsObservation();
    }
    observeSweepDefinition(index, lower, upper, ingress);
    const auto& maximum = parser.sweepMaxObservation();
    const auto& definitions = parser.sweepDefinitionsObservation();
    const uint64_t required = maximum.maxIndex == 63
                                  ? UINT64_MAX
                                  : ((uint64_t{1} << (maximum.maxIndex + 1u)) - 1u);
    ble.onSweepDefinitionsReceived(maximum.available && !maximum.poisoned &&
                                   !definitions.poisoned &&
                                   definitions.presentMask == required);
}

void completeTargetRegionSweepRefresh(const V1DetectorSnapshot& target,
                                      unsigned long verifyAt) {
    observeCapturedSweepSections(target);
    observeCapturedSweepMax(target.maxSweepIndex);
    for (uint8_t index = 0; index <= target.maxSweepIndex; ++index) {
        const auto& definition = target.sweepDefinitions[index];
        observeCapturedSweepDefinition(index, definition.lowerMHz,
                                       definition.upperMHz);
    }
    mockMillis = verifyAt;
    module.process();
}

void observeUserBytes(const uint8_t* bytes, uint32_t ingressSequence = UINT32_MAX) {
    if (ingressSequence == UINT32_MAX) ingressSequence = ble.noteV1NotificationIngress();
    ble.onUserBytesReceived(bytes, ingressSequence);
}

uint32_t responseIngressDuringSend = 0;
void queueResponseDuringSend() { responseIngressDuringSend = ble.noteV1NotificationIngress(); }
std::vector<uint8_t> replyDuringSend;
void enqueueProtocolReply(const std::vector<uint8_t>& wire) {
    const uint32_t ingress = ble.noteV1NotificationIngress();
    TEST_ASSERT_TRUE(protocolQueue.tryOnNotify(wire.data(), wire.size(), 0xB2CE,
                                               ble.sessionGeneration(), mockMillis, ingress));
}
void enqueueProtocolReplyDuringSend() { enqueueProtocolReply(replyDuringSend); }
void deliverProtocolReply(const std::vector<uint8_t>& wire) {
    enqueueProtocolReply(wire);
    protocolQueue.process();
}
void injectMatchingDisplayDuringSend() { observeDisplay(ble.lastDisplayOnValue, 1); }
void injectMatchingModeDuringSend() { observeDisplay(true, ble.lastModeValue); }

using ApplyResult = AutoPushModule::PublicResult;
using ApplyComponent = V1SettingsOperationStore::Component;
using ApplyOutcome = V1SettingsOperationStore::ComponentOutcome;
using ApplyReason = V1SettingsOperationStore::ComponentReason;

V1SettingsOperationStore::ComponentSummary componentStatus(ApplyComponent component) {
    return module.executionSummary().components[static_cast<size_t>(component)];
}

bool hasComponentOutcome(ApplyOutcome outcome) {
    for (const auto& component : module.executionSummary().components) {
        if (component.outcome == outcome) return true;
    }
    return false;
}

bool hasComponentReason(ApplyReason reason) {
    for (const auto& component : module.executionSummary().components) {
        if (component.reason == reason) return true;
    }
    return false;
}

void at(unsigned long now) {
    mockMillis = now;
    module.process();
}

void configureProfile(const std::array<uint8_t, 6>& desired = {{0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}}) {
    auto& config = settings.mutableSettings();
    config.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
    config.autoPushSlotView(0).config.profileName = "ROAD";
    profiles.loadProfileSuccess = true;
    profiles.nextLoadStatus = ProfileStorageStatus::NotFound;
    profiles.loadableProfileName = "ROAD";
    profiles.loadableProfile.name = "ROAD";
    profiles.loadableProfile.schemaVersion = V1_PROFILE_SCHEMA_VERSION;
    std::memcpy(profiles.loadableProfile.settings.bytes, desired.data(), desired.size());
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Value;
    detector.modePolicy = V1ModePolicy::Value;
    detector.mode = 2;
    detector.displayPolicy = V1DisplayPolicy::Off;
    detector.volumePolicy = V1VolumePolicy::Temporary;
    detector.mainVolume = 7;
    detector.mutedVolume = 3;
}

void overrideSlotVolume(uint8_t main, uint8_t muted) {
    auto slot = settings.mutableSettings().autoPushSlotView(0);
    slot.volumeOverride = true;
    slot.volume = main;
    slot.muteVolume = muted;
}

V1DetectorSnapshot makeSnapshot(uint32_t version = 41039,
                                const std::array<uint8_t, 6>& user = {{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}}) {
    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.capturedUptimeMs = mockMillis;
    snapshot.sessionGeneration = ble.sessionGeneration();
    snapshot.hasFirmwareVersion = true;
    snapshot.firmwareVersion = version;
    snapshot.hasUserBytes = true;
    snapshot.userBytes = user;
    snapshot.hasDisplayOn = true;
    snapshot.displayOn = true;
    snapshot.hasBluetoothIndicator = true;
    snapshot.bluetoothIndicator = V1BluetoothIndicatorState::Off;
    snapshot.hasMode = true;
    snapshot.mode = 'A';
    snapshot.hasCurrentVolume = true;
    snapshot.currentMainVolume = 5;
    snapshot.currentMutedVolume = 2;
    snapshot.hasSavedVolume = true;
    snapshot.savedMainVolume = 4;
    snapshot.savedMutedVolume = 1;
    return snapshot;
}

void stageSnapshot(const V1DetectorSnapshot& snapshot, bool primeObservations = true) {
    parseVersion(snapshot.firmwareVersion);
    if (snapshot.hasUserBytes) {
        ble.beginSessionUserBytesCapture(ble.latestV1NotificationIngressSequence());
        observeUserBytes(snapshot.userBytes.data());
    }
    if (primeObservations && snapshot.hasDisplayOn && snapshot.hasMode) {
        observeDisplay(snapshot.displayOn, snapshot.mode == 'L' ? 3 : snapshot.mode == 'l' ? 2 : 1,
                       0xEA, false, 0xD8, UINT32_MAX, snapshot.bluetoothIndicator);
    }
    if (primeObservations && snapshot.hasCurrentVolume && snapshot.hasSavedVolume) {
        ble.beginSessionAllVolumeCapture(ble.latestV1NotificationIngressSequence());
        observeAllVolume(snapshot.currentMainVolume, snapshot.currentMutedVolume,
                         snapshot.savedMainVolume, snapshot.savedMutedVolume);
    }
    if (primeObservations && snapshot.hasCurrentVolume) {
        observeCurrentVolume(snapshot.currentMainVolume, snapshot.currentMutedVolume);
    }
    if (primeObservations && snapshot.hasSweepSections) {
        parser.resetSweepSectionsObservation();
        observeSweepSections(snapshot);
    }
    if (primeObservations && snapshot.hasMaxSweepIndex) {
        parser.resetSweepMaxObservation();
        observeSweepMax(snapshot.maxSweepIndex);
    }
    if (primeObservations && snapshot.hasSweepDefinitions) {
        parser.resetSweepDefinitionsObservation();
        for (size_t index = 0; index <= snapshot.maxSweepIndex; ++index) {
            const auto& definition = snapshot.sweepDefinitions[index];
            observeSweepDefinition(definition.index, definition.lowerMHz, definition.upperMHz);
        }
    }
    module.setPreApplySnapshot(snapshot);
}

void addSweepSnapshot(V1DetectorSnapshot& snapshot) {
    snapshot.hasSweepSections = true;
    snapshot.sweepSectionCount = 2;
    snapshot.sweepSections = {{{0, 2, 23900, 25000}, {1, 2, 33000, 37000}}};
    snapshot.hasMaxSweepIndex = true;
    snapshot.maxSweepIndex = 3;
    snapshot.hasSweepDefinitions = true;
    snapshot.sweepDefinitions = {{{0, 24000, 24100}, {1, 0, 0},
                                  {2, 34000, 34100}, {3, 0, 0}}};
}

void configureCustomOnly(const std::vector<V1CustomFrequencyDefinition>& definitions) {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(definitions));
}

void queueAndPreflight(unsigned long now = 100) {
    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::QUEUED, module.queueSlotPush(0));
    at(now); // WaitReady -> LoadProfile
    at(now); // load -> Preflight
    at(now); // whole-plan preflight -> first needed component (or terminal)
}

void observeFadeAlert(bool active, unsigned long now) {
    mockMillis = now;
    const auto packet = makeV1Packet(PACKET_ID_ALERT_DATA,
                                     active ? std::vector<uint8_t>{0x11, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x80}
                                            : std::vector<uint8_t>{0, 0, 0, 0, 0, 0, 0},
                                     0xEA, 0xD8);
    TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), now, ble.noteV1NotificationIngress()));
}

void configureVolumeOnlyApplyWithFade(VolumeFadeModule& fade, uint8_t delaySec = 2) {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    settings.settings.alertVolumeFadeEnabled = true;
    settings.settings.alertVolumeFadeDelaySec = delaySec;
    settings.settings.alertVolumeFadeVolume = 1;
    fade.begin(&settings);
    stageSnapshot(makeSnapshot());
}

void verifyUserBytes(unsigned long now = 130) {
    at(100); // UserWrite
    at(130); // UserRead
    observeUserBytes(ble.lastUserBytes);
    at(now); // UserVerify
}

void finishFullApply() {
    at(160); // DisplayWrite
    observeDisplay(false, 1);
    at(160); // DisplayVerify
    at(190); // ModeWrite
    observeDisplay(false, 2);
    at(190); // ModeVerify
    at(220); // VolumeWrite
    at(250); // VolumeRead
    observeAllVolume(7, 3, 4, 1);
    at(250); // VolumeVerify
}

} // namespace

void setUp() {
    protocolQueue.end();
    replyDuringSend.clear();
    ble.reset();
    ble.activeProxyPhoneSession = false;
    profilePresentationCalls = 0;
    parser = PacketParser{};
    settings = SettingsManager{};
    profiles.reset();
    mockMillis = 0;
    mockMicros = 0;
    quiet.begin(&ble, &parser);
    module = AutoPushModule{};
    module.begin(&settings, &profiles, &ble, &parser, presentProfile, nullptr, &quiet);
    g_autoPushAdmissionFailurePointForTest = AutoPushAdmissionFailurePoint::None;
}

void tearDown() { protocolQueue.end(); }

void test_queue_rejects_failed_active_slot_persistence_before_operation_or_detector_write() {
    configureProfile();
    settings.settings.activeSlot = 0;
    settings.mutableSettings().autoPushSlotView(1).config.profileName = "ROAD";
    stageSnapshot(makeSnapshot());
    settings.setActiveSlotSuccess = false;

    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::ACTIVE_SLOT_PERSIST_FAILED,
                          module.queueSlotPush(1, true));
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_EQUAL_UINT8(0, settings.settings.activeSlot);
    TEST_ASSERT_EQUAL_INT(1, settings.setActiveSlotCalls);
    TEST_ASSERT_EQUAL_INT(0, profilePresentationCalls);
    at(1000);
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::None);
}

void test_queue_stages_every_owned_string_and_definition_capacity_before_activation() {
    const AutoPushAdmissionFailurePoint failures[] = {
        AutoPushAdmissionFailurePoint::OperationStorage,
        AutoPushAdmissionFailurePoint::SlotProfile,
        AutoPushAdmissionFailurePoint::ProfileName,
        AutoPushAdmissionFailurePoint::ProfileDescription,
        AutoPushAdmissionFailurePoint::DefinitionCapacity,
    };
    for (const AutoPushAdmissionFailurePoint failure : failures) {
        setUp();
        configureProfile();
        settings.settings.activeSlot = 0;
        settings.mutableSettings().autoPushSlotView(1).config.profileName = "ROAD";
        profiles.loadableProfile.description = "A description that requires owned storage";
        stageSnapshot(makeSnapshot());
        g_autoPushAdmissionFailurePointForTest = failure;

        TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::STAGING_UNAVAILABLE,
                              module.queueSlotPush(1, true));
        TEST_ASSERT_FALSE(module.isActive());
        TEST_ASSERT_EQUAL_UINT8(0, settings.settings.activeSlot);
        TEST_ASSERT_EQUAL_INT(0, settings.setActiveSlotCalls);
        TEST_ASSERT_EQUAL_INT(0, profilePresentationCalls);
        at(1000);
        TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
        TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
        TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
        TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
        TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    }
}

void test_queue_secures_maximum_v3_profile_before_activation_and_preserves_legacy_load_step() {
    configureProfile();
    String maximumName;
    for (size_t index = 0; index < 64; ++index) maximumName += 'N';
    String maximumDescription;
    for (size_t index = 0; index < 4096; ++index) {
        maximumDescription += 'D';
    }
    settings.settings.activeSlot = 0;
    settings.mutableSettings().autoPushSlotView(1).config.profileName = maximumName;
    profiles.loadableProfileName = maximumName;
    profiles.loadableProfile.name = maximumName;
    profiles.loadableProfile.description = maximumDescription;
    profiles.loadableProfile.detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    profiles.loadableProfile.detector.customFrequencyDefinitions.clear();
    for (uint8_t index = 0; index < 64; ++index) {
        profiles.loadableProfile.detector.customFrequencyDefinitions.push_back(
            V1CustomFrequencyDefinition{index, 0, 0});
    }
    stageSnapshot(makeSnapshot());

    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::QUEUED,
                          module.queueSlotPush(1, true));
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_EQUAL_UINT8(1, settings.settings.activeSlot);
    TEST_ASSERT_EQUAL_INT(1, settings.setActiveSlotCalls);
    TEST_ASSERT_EQUAL_INT(1, profilePresentationCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);

    setUp();
    configureProfile();
    settings.settings.autoPushProfileSchemaVersion = 0;
    settings.settings.activeSlot = 0;
    settings.mutableSettings().autoPushSlotView(1).config.profileName = "ROAD";
    profiles.loadableProfile.description = "Legacy load still stages before activation";
    stageSnapshot(makeSnapshot());
    g_autoPushAdmissionFailurePointForTest =
        AutoPushAdmissionFailurePoint::ProfileDescription;
    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::STAGING_UNAVAILABLE,
                          module.queueSlotPush(1, true));
    TEST_ASSERT_EQUAL_UINT8(0, settings.settings.activeSlot);
    TEST_ASSERT_EQUAL_INT(0, settings.setActiveSlotCalls);
    TEST_ASSERT_FALSE(module.isActive());
}

void test_full_apply_requires_fresh_canonical_readbacks_for_every_component() {
    configureProfile();
    stageSnapshot(makeSnapshot());
    ble.publishVerifiedSettingsApplyEdge(ble.sessionGeneration());
    queueAndPreflight();
    verifyUserBytes();
    TEST_ASSERT_GREATER_OR_EQUAL_INT(1, ble.clearVerifiedSettingsApplyEdgeCalls);
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
    finishFullApply();

    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    for (const auto component : {ApplyComponent::UserSettings, ApplyComponent::Display,
                                 ApplyComponent::Mode, ApplyComponent::Volume}) {
        TEST_ASSERT_TRUE(componentStatus(component).requested);
        TEST_ASSERT_TRUE(componentStatus(component).verified);
        TEST_ASSERT_EQUAL_INT(ApplyOutcome::Verified, componentStatus(component).outcome);
    }
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.setDisplayOnCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
    TEST_ASSERT_TRUE(ble.consumeVerifyPushMatchEdge());
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_all_noop_components_are_proven_unchanged_without_writes() {
    const std::array<uint8_t, 6> bytes{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    configureProfile(bytes);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::On;
    detector.mode = 1;
    detector.volumePolicy = V1VolumePolicy::Saved;
    detector.mainVolume = 5;
    detector.mutedVolume = 2;
    auto snapshot = makeSnapshot(41039, bytes);
    snapshot.savedMainVolume = 5;
    snapshot.savedMutedVolume = 2;
    stageSnapshot(snapshot);
    queueAndPreflight();

    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    for (const auto component : {ApplyComponent::UserSettings, ApplyComponent::Display,
                                 ApplyComponent::Mode, ApplyComponent::Volume}) {
        TEST_ASSERT_TRUE(componentStatus(component).verified);
        TEST_ASSERT_FALSE(componentStatus(component).sent);
        TEST_ASSERT_EQUAL_INT(ApplyOutcome::Unchanged, componentStatus(component).outcome);
    }
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(ble.consumeVerifyPushMatchEdge());
}

void test_slot_modifiers_win_over_profile_without_changing_direct_profile_apply() {
    configureProfile();
    settings.mutableSettings().slot0DarkModeOverride = true;
    settings.mutableSettings().slot0DarkMode = false;
    overrideSlotVolume(8, 2);
    stageSnapshot(makeSnapshot());
    queueAndPreflight();

    verifyUserBytes();
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls); // Slot keeps the already-on display.
    at(160);
    observeDisplay(true, 2);
    at(160);
    at(190);
    TEST_ASSERT_EQUAL_UINT8(8, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    at(220);
    observeAllVolume(8, 2, 4, 1);
    at(220);
    TEST_ASSERT_EQUAL_INT(ApplyResult::Succeeded, module.executionSummary().result);

    setUp();
    configureProfile();
    settings.mutableSettings().slot0DarkModeOverride = true;
    settings.mutableSettings().slot0DarkMode = false;
    overrideSlotVolume(8, 2);
    stageSnapshot(makeSnapshot());
    AutoPushModule::PushNowRequest direct;
    direct.slotIndex = 0;
    direct.hasProfileOverride = true;
    direct.profileName = "ROAD";
    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::QUEUED, module.queuePushNow(direct));
    at(100);
    at(100);

    verifyUserBytes();
    finishFullApply();
    TEST_ASSERT_EQUAL_INT(1, ble.setDisplayOnCalls);
    TEST_ASSERT_FALSE(ble.lastDisplayOnValue);
    TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_INT(ApplyResult::Succeeded, module.executionSummary().result);
}

void test_volume_modifier_is_dormant_when_profile_leaves_volume_unchanged() {
    configureProfile();
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    overrideSlotVolume(8, 2);
    stageSnapshot(makeSnapshot());
    queueAndPreflight();

    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::Volume).requested);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::Mode).requested);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_slot_volume_modifier_uses_profile_saved_policy() {
    configureProfile();
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Saved;
    overrideSlotVolume(8, 2);
    stageSnapshot(makeSnapshot());
    queueAndPreflight();

    verifyUserBytes();
    at(160);
    observeDisplay(false, 1);
    at(160);
    at(190);
    observeDisplay(false, 2);
    at(190);
    at(220);
    TEST_ASSERT_EQUAL_UINT8(8, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastVolumeAux & 4);
    at(250);
    observeAllVolume(8, 2, 8, 2);
    at(250);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::Volume).verified);
}

void test_supported_user_masks_match_every_vendor_boundary() {
    struct Case {
        uint32_t version;
        uint8_t expected[6];
    };
    const Case cases[] = {
        {41018, {0xFF, 0x0F, 0x00, 0x00, 0x00, 0x00}},
        {41030, {0xFF, 0x0F, 0x00, 0x00, 0x00, 0x00}},
        {41031, {0xFF, 0x3F, 0x00, 0x00, 0x00, 0x00}},
        {41032, {0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00}},
        {41034, {0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00}},
        {41035, {0xFF, 0xFF, 0x07, 0x00, 0x00, 0x00}},
        {41036, {0xFF, 0xFF, 0x1F, 0x00, 0x00, 0x00}},
        {41037, {0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00}},
        {41038, {0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00}},
        {41039, {0xFF, 0xFF, 0xFF, 0xFF, 0x03, 0x00}},
    };
    for (const auto& test : cases) {
        uint8_t actual[6] = {};
        V1FirmwareCompat::supportedUserByteMasks(test.version, actual);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(test.expected, actual, sizeof(actual));
    }
}

void test_supported_masks_preserve_unknown_bits_and_four_byte_firmware_shape() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xA0, 0x55, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> desired{{0xFE, 0xCF, 0x5F, 0xAA, 0x03, 0x00}};
    configureProfile(desired);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot(41038, before));
    queueAndPreflight();
    at(100);

    const uint8_t expected[] = {0xFE, 0xCF, 0x5F, 0xAA, 0xA4, 0x5A};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, ble.lastUserBytes, 6);
}

void test_41039_masks_only_modeled_byte_four_bits_and_preserves_byte_five() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> desired{{0xFE, 0xFF, 0xFF, 0xFF, 0x03, 0x00}};
    configureProfile(desired);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot(41039, before));
    queueAndPreflight();
    at(100);

    const uint8_t expected[] = {0xFE, 0xFF, 0xFF, 0xFF, 0xA7, 0x5A};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, ble.lastUserBytes, 6);
}

void test_alp_laser_override_is_in_effective_bytes_and_verified() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    configureProfile(before);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    settings.settings.alpEnabled = true;
    settings.settings.alpDisableV1LaserOnPush = true;
    stageSnapshot(makeSnapshot(41039, before));
    queueAndPreflight();
    at(100);

    TEST_ASSERT_EQUAL_HEX8(0xF7, ble.lastUserBytes[0]);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(before.data(), profiles.loadableProfile.settings.bytes, 6);
    const uint8_t effective[] = {0xF7, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(effective, ble.lastUserBytes, 6);
    at(130);
    observeUserBytes(effective);
    at(130);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::UserSettings).verified);
}

void test_user_readback_mismatch_is_failure_not_applied() {
    configureProfile();
    auto snapshot = makeSnapshot();
    profiles.loadableProfile.detector.displayPolicy = V1DisplayPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    at(130);
    const uint8_t wrong[] = {0xFD, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A};
    observeUserBytes(wrong);
    at(130);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UserBytesMismatch));
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::UserSettings).verified);
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_reserved_user_bits_must_round_trip_exactly_after_supported_overlay() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> desired{{0xFE, 0xFF, 0xFF, 0xFF, 0x03, 0x00}};
    configureProfile(desired);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot(41039, before));
    queueAndPreflight();
    at(100);
    at(130);

    uint8_t wrong[6];
    std::memcpy(wrong, ble.lastUserBytes, sizeof(wrong));
    wrong[4] ^= 0x40; // Outside the 4.1039 modeled 0x03 mask.
    observeUserBytes(wrong);
    at(130);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UserBytesMismatch));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_stale_user_readback_revision_times_out() {
    configureProfile();
    profiles.loadableProfile.detector.displayPolicy = V1DisplayPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    at(130);
    at(1630);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UserBytesTimeout));
    TEST_ASSERT_TRUE(hasComponentOutcome(ApplyOutcome::Timeout));
}

void test_user_response_arriving_between_write_and_read_request_is_not_fresh_evidence() {
    configureProfile();
    profiles.loadableProfile.detector.displayPolicy = V1DisplayPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    observeUserBytes(ble.lastUserBytes); // delayed response before 0x11
    at(130);
    at(1630);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UserBytesTimeout));
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_display_request_echo_and_corrupt_display_cannot_verify() {
    configureProfile();
    profiles.loadableProfile.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100); // display write

    const auto echo = makeV1Packet(PACKET_ID_TURN_OFF_DISPLAY, {});
    TEST_ASSERT_TRUE(parser.parse(echo.data(), echo.size(), mockMillis));
    observeDisplay(false, 1, 0xEA, true);
    at(1600);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::DisplayTimeout));
    TEST_ASSERT_EQUAL_UINT32(1, parser.displayOnObservationRevision()); // only the priming packet
}

void test_wrong_destination_display_cannot_verify() {
    configureProfile();
    profiles.loadableProfile.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    observeDisplay(false, 1, 0xEA, false, 0xD6);
    at(1600);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::DisplayTimeout));
    TEST_ASSERT_EQUAL_UINT32(1, parser.displayOnObservationRevision());
}

void test_rejected_display_interleaving_cannot_replace_canonical_evidence_value() {
    configureProfile();
    profiles.loadableProfile.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);

    observeDisplay(true, 1);                 // fresh canonical mismatch
    observeDisplay(false, 1, 0xEA, true);    // rejected before render/evidence mutation
    TEST_ASSERT_TRUE(parser.getDisplayState().displayOn);
    TEST_ASSERT_TRUE(parser.displayOnObservation().value);
    at(1600);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::DisplayMismatch));
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_fresh_display_mismatches_remain_pending_then_report_mismatch_at_deadline() {
    configureProfile();
    profiles.loadableProfile.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    observeDisplay(true, 1);
    at(100);
    TEST_ASSERT_TRUE(module.isActive());
    at(1600);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::DisplayMismatch));
}

void test_mode_requires_fresh_canonical_display_evidence_and_reports_mismatch() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100); // mode write

    const uint32_t primedRevision = parser.modeObservationRevision();
    const auto requestEcho = makeV1Packet(0x36, {2});
    TEST_ASSERT_TRUE(parser.parse(requestEcho.data(), requestEcho.size(), mockMillis));
    observeDisplay(true, 2, 0xEA, true);
    observeDisplay(true, 2, 0xEA, false, 0xD6);
    TEST_ASSERT_EQUAL_UINT32(primedRevision, parser.modeObservationRevision());
    at(1600);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::ModeTimeout));

    setUp();
    configureProfile();
    auto& mismatchDetector = profiles.loadableProfile.detector;
    mismatchDetector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    mismatchDetector.displayPolicy = V1DisplayPolicy::Unchanged;
    mismatchDetector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    observeDisplay(true, 1); // canonical D8 infDisplayData, wrong mode
    at(1600);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::ModeMismatch));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
}

void test_temporary_volume_uses_all_volume_readback_and_preserves_saved_pair() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumeFeedback = V1VolumeFeedbackPolicy::ChangedOnly;
    detector.volumeDisconnect = V1VolumeDisconnectPolicy::KeepCurrent;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100); // write
    TEST_ASSERT_EQUAL_HEX8(0x0B, ble.lastVolumeAux);
    at(130); // request 0x3c
    observeAllVolume(7, 3, 4, 1);
    at(130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::Volume).verified);
    // The wire carries behavior flags; readback verifies values, not those flags.
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::Volume).sent);
    TEST_ASSERT_EQUAL_UINT8(4, parser.allVolumeObservation().savedMain);
    TEST_ASSERT_EQUAL_UINT8(1, parser.allVolumeObservation().savedMuted);
}

void test_saved_volume_sets_save_aux_and_verifies_both_current_and_saved_pairs() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Saved;
    detector.volumeFeedback = V1VolumeFeedbackPolicy::Always;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    TEST_ASSERT_EQUAL_HEX8(0x05, ble.lastVolumeAux);
    at(130);
    observeAllVolume(7, 3, 7, 3);
    at(130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::Volume).verified);
    TEST_ASSERT_EQUAL_UINT8(7, parser.allVolumeObservation().savedMain);
    TEST_ASSERT_EQUAL_UINT8(3, parser.allVolumeObservation().savedMuted);

    // A saved profile still requires a fresh detector read when the reduction ends.
    SpeedMuteModule speed;
    VolumeFadeModule fade;
    speed.begin(true, 25, 3, 0);
    speed.state_.muteActive = true;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(200, speed, &fade));
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
    observeCurrentVolume(0, 3);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
    ble.requestAllVolumeSendHook = [] { observeAllVolume(0, 3, 7, 3); };
    speed.state_.muteActive = false;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(300, speed, &fade));
    TEST_ASSERT_EQUAL_INT(2, ble.requestAllVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
}

void test_volume_behavior_aux_is_sent_even_when_values_already_match() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.mainVolume = 5;
    detector.mutedVolume = 2;
    detector.volumeFeedback = V1VolumeFeedbackPolicy::None;
    detector.volumeDisconnect = V1VolumeDisconnectPolicy::RestoreSaved;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    // A previous keep-current command is not readable. Restore-saved b3=0
    // therefore still requires an explicit command even when values match.
    TEST_ASSERT_EQUAL_HEX8(0x00, ble.lastVolumeAux);
    at(130);
    observeAllVolume(5, 2, 4, 1);
    at(130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
}

void test_volume_readback_mismatch_is_not_success() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    at(130);
    observeAllVolume(6, 3, 4, 1);
    at(130);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeMismatch));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
}

void test_wrong_destination_and_corrupt_all_volume_responses_cannot_verify() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    at(130);
    observeAllVolume(7, 3, 4, 1, 0xEA, false, 0xD8);
    observeAllVolume(7, 3, 4, 1, 0xEA, true, 0xD6);
    at(1630);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeTimeout));
}

void test_all_volume_response_arriving_before_new_read_request_is_not_fresh_evidence() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    observeAllVolume(7, 3, 4, 1); // delayed 0x3d before this operation's 0x3c
    at(130);
    at(1630);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeTimeout));
}

void test_missing_display_before_state_fails_whole_plan_without_writes() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    auto snapshot = makeSnapshot();
    snapshot.hasDisplayOn = false;
    stageSnapshot(snapshot, false);
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
}

void test_missing_mode_and_volume_before_observations_each_fail_without_writes() {
    configureProfile();
    auto& modeDetector = profiles.loadableProfile.detector;
    modeDetector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    modeDetector.displayPolicy = V1DisplayPolicy::Unchanged;
    modeDetector.volumePolicy = V1VolumePolicy::Unchanged;
    auto missingMode = makeSnapshot();
    missingMode.hasMode = false;
    stageSnapshot(missingMode, false);
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);

    setUp();
    configureProfile();
    auto& volumeDetector = profiles.loadableProfile.detector;
    volumeDetector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    volumeDetector.displayPolicy = V1DisplayPolicy::Unchanged;
    volumeDetector.modePolicy = V1ModePolicy::Unchanged;
    auto missingVolume = makeSnapshot();
    missingVolume.hasCurrentVolume = false;
    stageSnapshot(missingVolume, false);
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_snapshot_value_must_still_match_latest_canonical_observation_at_preflight() {
    configureProfile();
    profiles.loadableProfile.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    const auto snapshot = makeSnapshot();
    stageSnapshot(snapshot);
    observeDisplay(false, 1);
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
}

void test_missing_user_before_fails_closed_to_preserve_region_and_unknown_bits() {
    configureProfile();
    auto snapshot = makeSnapshot();
    snapshot.hasUserBytes = false;
    stageSnapshot(snapshot);
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UserBytesBeforeRequired));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
}

void test_pre_41037_volume_and_pre_41038_keep_current_send_zero_writes() {
    configureProfile();
    stageSnapshot(makeSnapshot(41036));
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UnsupportedFirmware));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);

    setUp();
    configureProfile();
    profiles.loadableProfile.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    profiles.loadableProfile.detector.displayPolicy = V1DisplayPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumeDisconnect = V1VolumeDisconnectPolicy::KeepCurrent;
    stageSnapshot(makeSnapshot(41037));
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UnsupportedFirmware));
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_unsupported_old_firmware_preflight_sends_nothing() {
    configureProfile();
    stageSnapshot(makeSnapshot(41017));
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UnsupportedFirmware));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
}

void test_unverified_future_major_firmware_blocks_every_write() {
    configureProfile();
    stageSnapshot(makeSnapshot(50000));
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UnsupportedFirmware));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_main_display_off_can_keep_on_or_blinking_bluetooth_indicator_from_41032() {
    const V1BluetoothIndicatorState activeStates[] = {
        V1BluetoothIndicatorState::On, V1BluetoothIndicatorState::Blinking};
    for (const auto observedState : activeStates) {
        setUp();
        configureProfile();
        auto& detector = profiles.loadableProfile.detector;
        detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
        detector.modePolicy = V1ModePolicy::Unchanged;
        detector.volumePolicy = V1VolumePolicy::Unchanged;
        detector.bluetoothLedPolicy = V1BluetoothLedPolicy::On;
        stageSnapshot(makeSnapshot(41032));
        queueAndPreflight();
        at(100);
        TEST_ASSERT_EQUAL_INT(1, ble.setDisplayOnCalls);
        TEST_ASSERT_FALSE(ble.lastDisplayOnValue);
        TEST_ASSERT_TRUE(ble.lastKeepBluetoothIndicatorOn);
        observeDisplay(false, 1, 0xEA, false, 0xD8, UINT32_MAX, observedState);
        at(100);
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    }
}

void test_legacy_display_off_implicitly_turns_bluetooth_off_but_keep_on_is_gated() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.bluetoothLedPolicy = V1BluetoothLedPolicy::Off;
    auto snapshot = makeSnapshot(41031);
    snapshot.bluetoothIndicator = V1BluetoothIndicatorState::On;
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    TEST_ASSERT_FALSE(ble.lastKeepBluetoothIndicatorOn);
    observeDisplay(false, 1, 0xEA, false, 0xD8, UINT32_MAX,
                   V1BluetoothIndicatorState::Off);
    at(100);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);

    setUp();
    configureProfile();
    auto& gated = profiles.loadableProfile.detector;
    gated.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    gated.modePolicy = V1ModePolicy::Unchanged;
    gated.volumePolicy = V1VolumePolicy::Unchanged;
    gated.bluetoothLedPolicy = V1BluetoothLedPolicy::On;
    stageSnapshot(makeSnapshot(41031));
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UnsupportedBluetoothLed));
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
}

void test_bluetooth_policy_requires_final_main_display_off() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::On;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.bluetoothLedPolicy = V1BluetoothLedPolicy::Off;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::InvalidPolicy));
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
}

void test_sparse_custom_definitions_write_used_only_commit_last_and_report_calibrated_readback() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    at(100);
    TEST_ASSERT_EQUAL_INT(1, ble.writeSweepDefinitionCalls);
    at(105);
    TEST_ASSERT_EQUAL_INT(2, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_UINT32(2, static_cast<uint32_t>(ble.sweepWriteHistory.size()));
    TEST_ASSERT_EQUAL_UINT8(0, ble.sweepWriteHistory[0].index);
    TEST_ASSERT_FALSE(ble.sweepWriteHistory[0].commit);
    TEST_ASSERT_EQUAL_UINT8(2, ble.sweepWriteHistory[1].index);
    TEST_ASSERT_TRUE(ble.sweepWriteHistory[1].commit);
    observeSweepWriteResult(0);
    at(105);
    at(135);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllSweepDefinitionsCalls);
    observeSweepDefinition(0, 23950, 24950); // V1-calibrated, intentionally far from request
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 33100, 36900);
    observeSweepDefinition(3, 0, 0);
    at(135);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_EQUAL_UINT16(24200, ble.sweepWriteHistory[0].lower);
    TEST_ASSERT_EQUAL_UINT16(34500, ble.sweepWriteHistory[1].lower);
    const auto& calibrated = parser.sweepDefinitionsObservation();
    TEST_ASSERT_EQUAL_UINT64(0x0F, calibrated.presentMask);
    TEST_ASSERT_EQUAL_UINT16(23950, calibrated.definitions[0].lowerMHz);
    TEST_ASSERT_EQUAL_UINT16(33100, calibrated.definitions[2].lowerMHz);
}

void test_custom_write_not_yet_has_bounded_send_deadline() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    ble.writeSweepDefinitionResult = SendResult::NOT_YET;
    at(100);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_EQUAL_INT(1, ble.writeSweepDefinitionCalls);
    at(1595); // Last paced retry before expiry.
    at(1600);

    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomWriteFailed));
    TEST_ASSERT_TRUE(hasComponentOutcome(ApplyOutcome::Timeout));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_EQUAL_INT(2, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllSweepDefinitionsCalls);
}

void test_compact_authored_ranges_fill_live_table_and_disable_omitted_slots() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 34500, 34600}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    at(100);
    TEST_ASSERT_EQUAL_INT(1, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_UINT8(0, ble.sweepWriteHistory[0].index);
    TEST_ASSERT_FALSE(ble.sweepWriteHistory[0].commit);
    at(105);
    TEST_ASSERT_EQUAL_INT(2, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.sweepWriteHistory[1].index);
    TEST_ASSERT_TRUE(ble.sweepWriteHistory[1].commit);
    observeSweepWriteResult(0);
    at(105);
    at(135);
    observeSweepDefinition(0, 24195, 24305);
    observeSweepDefinition(1, 34495, 34605);
    observeSweepDefinition(2, 0, 0);
    observeSweepDefinition(3, 0, 0);
    at(135);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_EQUAL_UINT16(24200, ble.sweepWriteHistory[0].lower);
    TEST_ASSERT_EQUAL_UINT16(34500, ble.sweepWriteHistory[1].lower);
    const auto& calibrated = parser.sweepDefinitionsObservation();
    TEST_ASSERT_EQUAL_UINT64(0x0F, calibrated.presentMask);
    TEST_ASSERT_EQUAL_UINT16(0, calibrated.definitions[2].lowerMHz);
    TEST_ASSERT_EQUAL_UINT16(0, calibrated.definitions[3].lowerMHz);
}

void test_exact_custom_definition_set_is_unchanged_and_sends_no_sweep_packets() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24000, 24100}, {1, 0, 0}, {2, 34000, 34100}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(hasComponentOutcome(ApplyOutcome::Unchanged));
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllSweepDefinitionsCalls);
}

void test_null_sweep_slots_round_trip_but_cannot_substitute_for_required_band_topology() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24000, 24100}, {1, 0, 0}, {2, 34000, 34100}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    snapshot.sweepSectionCount = 3;
    snapshot.sweepSections = {{{0, 3, 23900, 25000}, {1, 3, 0, 0}, {2, 3, 33000, 37000}}};
    stageSnapshot(snapshot);
    queueAndPreflight();
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(hasComponentOutcome(ApplyOutcome::Unchanged));
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);

    setUp();
    configureCustomOnly(desired);
    snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    snapshot.sweepSections = {{{0, 2, 0, 0}, {1, 2, 0, 0}}};
    stageSnapshot(snapshot);
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomConfigurationInvalid));
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
}

void test_custom_commit_result_and_full_readback_are_both_required() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    at(105);
    observeSweepWriteResult(1);
    at(105);
    TEST_ASSERT_EQUAL_UINT8(1, parser.sweepWriteResultObservation().result);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::CustomFrequencies).reason ==
                     ApplyReason::CustomCommitRejected);
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllSweepDefinitionsCalls);

    setUp();
    configureCustomOnly(desired);
    snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    at(105);
    observeSweepWriteResult(64);
    at(105);
    TEST_ASSERT_EQUAL_UINT8(64, parser.sweepWriteResultObservation().result);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::CustomFrequencies).reason ==
                     ApplyReason::CustomCommitRejected);

    setUp();
    configureCustomOnly(desired);
    snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    observeSweepWriteResult(0); // stale before the actual commit packet
    at(105);
    at(1605);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomCommitTimeout));
}

void runQueuedCustomCommitReply(bool duringSend) {
    configureCustomOnly({{0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}});
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
    protocolQueue.openSession(ble.sessionGeneration());
    queueAndPreflight();
    at(100); // First used definition, without commit.

    replyDuringSend = makeV1Packet(PACKET_ID_RESP_SWEEP_WRITE_RESULT, {0});
    if (duringSend) ble.writeSweepDefinitionSendHook = enqueueProtocolReplyDuringSend;
    else enqueueProtocolReply(replyDuringSend); // Queued before the commit, parsed afterward.
    at(105); // Last used definition commits the set.
    ble.writeSweepDefinitionSendHook = nullptr;
    protocolQueue.process();
    at(105);

    if (!duringSend) {
        TEST_ASSERT_TRUE(module.isActive());
        TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
        TEST_ASSERT_EQUAL_INT(0, ble.requestAllSweepDefinitionsCalls);
        at(1605);
        TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomCommitTimeout));
        return;
    }
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllSweepDefinitionsCalls);
    at(135);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllSweepDefinitionsCalls);
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x80, 0x5E, 0xF1, 0x5E, 0x83}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x81, 0, 0, 0, 0}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x82, 0x87, 0x2D, 0x86, 0xBF}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x83, 0, 0, 0, 0}));
    at(135);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(2, ble.writeSweepDefinitionCalls);
}

void test_custom_commit_accepts_reply_queued_during_send() { runQueuedCustomCommitReply(true); }
void test_custom_commit_rejects_reply_queued_before_send() { runQueuedCustomCommitReply(false); }

enum class CustomReadReplyTiming {
    FreshOnly,
    OldBeforeRequest,
    OldQueued,
    IdenticalOldQueued,
    FreshDuringSend,
    OldQueuedDuringRetry,
    FreshConflict,
};

void runQueuedCustomRefreshReply(uint8_t selectedStep, bool duringSend,
                                CustomReadReplyTiming readTiming = CustomReadReplyTiming::FreshOnly) {
    // A supported custom-on USA -> custom-on Euro change first disables custom
    // sweeps, reads the new region's capabilities, then writes and verifies them.
    const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    configureProfile({{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}});
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(
        std::array<V1CustomFrequencyDefinition, 2>{{{0, 24200, 24300}, {1, 34500, 34600}}}));
    auto snapshot = makeSnapshot(41039, before);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
    protocolQueue.openSession(ble.sessionGeneration());
    queueAndPreflight();
    verifyUserBytes();
    TEST_ASSERT_EQUAL_HEX8(0xFE, ble.lastUserBytes[1]);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_EQUAL_INT(0, ble.requestSweepSectionsCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);

    const std::vector<uint8_t> replies[] = {
        makeV1Packet(PACKET_ID_RESP_SWEEP_SECTIONS,
                     {0x12, 0x61, 0xA8, 0x5D, 0x5C, 0x22, 0x90, 0x88, 0x80, 0xE8}),
        makeV1Packet(PACKET_ID_RESP_MAX_SWEEP_INDEX, {3}),
        makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x80, 0x5E, 0x56, 0x5D, 0xF2}),
    };
    using SendHook = void (*)();
    SendHook* hooks[] = {&ble.requestSweepSectionsSendHook, &ble.requestMaxSweepIndexSendHook,
                        &ble.requestAllSweepDefinitionsSendHook};
    bool* resetPending[] = {&ble.sweepSectionsResetPending, &ble.sweepMaxResetPending,
                           &ble.sweepDefinitionsResetPending};
    for (uint8_t step = 0; step < 3; ++step) {
        const bool selected = step == selectedStep;
        replyDuringSend = replies[step];
        if (selected && duringSend) *hooks[step] = enqueueProtocolReplyDuringSend;
        if (selected && !duringSend) enqueueProtocolReply(replyDuringSend);
        at(160 + step * 30);
        *hooks[step] = nullptr;
        protocolQueue.process(); // Main-loop parsing always follows send return.
        if (selected && !duringSend) {
            // A stale queued reply cannot consume the new capture's reset or
            // authorize a write. A fresh reply must still establish the capture.
            TEST_ASSERT_TRUE(*resetPending[step]);
            TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
        }
        if (!selected || !duringSend) deliverProtocolReply(replies[step]);
        TEST_ASSERT_FALSE(*resetPending[step]);
    }
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x81, 0, 0, 0, 0}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x82, 0x85, 0x98, 0x85, 0x34}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x83, 0, 0, 0, 0}));
    at(220);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_EQUAL_INT(1, ble.requestSweepSectionsCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.requestMaxSweepIndexCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllSweepDefinitionsCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    at(250);
    at(255);
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_WRITE_RESULT, {0}));
    at(255);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_EQUAL_INT(2, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllSweepDefinitionsCalls);
    mockMillis = 285;
    protocolQueue.process(); // Queue service precedes callbacks and AutoPush.
    uint32_t readAt = 285;
    if (readTiming == CustomReadReplyTiming::OldQueuedDuringRetry) {
        const uint32_t previousBoundary = ble.sessionSweepDefinitionsIngressBoundary();
        ble.nextRequestAllSweepDefinitionsResult = SendResult::NOT_YET;
        at(readAt);
        TEST_ASSERT_TRUE(module.isActive());
        TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
        TEST_ASSERT_EQUAL_INT(2, ble.requestAllSweepDefinitionsCalls);
        TEST_ASSERT_EQUAL_UINT32(previousBoundary, ble.sessionSweepDefinitionsIngressBoundary());
        ble.nextRequestAllSweepDefinitionsResult = SendResult::SENT;
        readAt += 5;
        mockMillis = readAt;
    }
    if (readTiming == CustomReadReplyTiming::OldBeforeRequest ||
        readTiming == CustomReadReplyTiming::OldQueued ||
        readTiming == CustomReadReplyTiming::OldQueuedDuringRetry) {
        // A valid prior definition differs from the freshly written table.
        // It enters before the read request, but may wait in the BLE queue.
        enqueueProtocolReply(replies[2]);
        if (readTiming == CustomReadReplyTiming::OldBeforeRequest) protocolQueue.process();
    } else if (readTiming == CustomReadReplyTiming::IdenticalOldQueued) {
        enqueueProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x83, 0, 0, 0, 0}));
    }
    const auto firstReadback = makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x80, 0x5E, 0xF1, 0x5E, 0x83});
    if (readTiming == CustomReadReplyTiming::FreshDuringSend) {
        replyDuringSend = firstReadback;
        ble.requestAllSweepDefinitionsSendHook = enqueueProtocolReplyDuringSend;
    }
    at(readAt);
    ble.requestAllSweepDefinitionsSendHook = nullptr;
    protocolQueue.process();
    if (readTiming == CustomReadReplyTiming::OldQueued ||
        readTiming == CustomReadReplyTiming::OldQueuedDuringRetry) {
        TEST_ASSERT_EQUAL_UINT64(0, parser.sweepDefinitionsObservation().presentMask);
        TEST_ASSERT_TRUE(ble.sweepDefinitionsResetPending);
    }
    if (readTiming == CustomReadReplyTiming::FreshDuringSend) {
        TEST_ASSERT_EQUAL_UINT64(1, parser.sweepDefinitionsObservation().presentMask);
    } else {
        deliverProtocolReply(firstReadback);
    }
    if (readTiming == CustomReadReplyTiming::FreshConflict) {
        deliverProtocolReply(replies[2]); // Conflicting *fresh* data must still fail.
    }
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x81, 0x87, 0x2D, 0x86, 0xBF}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x82, 0, 0, 0, 0}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x83, 0, 0, 0, 0}));
    at(readAt);
    if (readTiming == CustomReadReplyTiming::FreshConflict) {
        TEST_ASSERT_TRUE(parser.sweepDefinitionsObservation().poisoned);
        at(readAt + 1500);
        TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomReadbackTimeout));
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
        TEST_ASSERT_EQUAL_HEX8(0xFE, ble.lastUserBytes[1]);
        TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
        return;
    }
    TEST_ASSERT_FALSE(parser.sweepDefinitionsObservation().poisoned);
    at(readAt + 30);
    at(readAt + 60);
    observeUserBytes(ble.lastUserBytes);
    at(readAt + 60);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_HEX8(0xF6, ble.lastUserBytes[1]);
    TEST_ASSERT_EQUAL_INT(2, ble.writeSweepDefinitionCalls);
}

void test_custom_refresh_sections_accepts_reply_queued_during_send() { runQueuedCustomRefreshReply(0, true); }
void test_custom_refresh_max_accepts_reply_queued_during_send() { runQueuedCustomRefreshReply(1, true); }
void test_custom_refresh_definition_accepts_reply_queued_during_send() { runQueuedCustomRefreshReply(2, true); }
void test_custom_refresh_sections_rejects_reply_queued_before_send() { runQueuedCustomRefreshReply(0, false); }
void test_custom_refresh_max_rejects_reply_queued_before_send() { runQueuedCustomRefreshReply(1, false); }
void test_custom_refresh_definition_rejects_reply_queued_before_send() { runQueuedCustomRefreshReply(2, false); }

void test_custom_readback_ignores_changed_reply_queued_before_request() {
    runQueuedCustomRefreshReply(2, true, CustomReadReplyTiming::OldQueued);
}
void test_custom_readback_old_reply_processed_before_request_control() {
    runQueuedCustomRefreshReply(2, true, CustomReadReplyTiming::OldBeforeRequest);
}
void test_custom_readback_identical_queued_reply_control() {
    runQueuedCustomRefreshReply(2, true, CustomReadReplyTiming::IdenticalOldQueued);
}
void test_custom_readback_accepts_queued_reply_during_send() {
    runQueuedCustomRefreshReply(2, true, CustomReadReplyTiming::FreshDuringSend);
}
void test_custom_readback_retry_rejects_reply_queued_before_successful_send() {
    runQueuedCustomRefreshReply(2, true, CustomReadReplyTiming::OldQueuedDuringRetry);
}
void test_custom_readback_rejects_fresh_conflicting_queue_reply() {
    runQueuedCustomRefreshReply(2, true, CustomReadReplyTiming::FreshConflict);
}

void test_custom_readback_rejects_lost_used_range_and_cross_section_calibration() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    at(105);
    observeSweepWriteResult(0);
    at(105);
    at(135);
    observeSweepDefinition(0, 0, 0); // lost write cannot masquerade as calibrated
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 34500, 34600);
    observeSweepDefinition(3, 0, 0);
    at(135);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomReadbackInvalid));

    setUp();
    configureCustomOnly(desired);
    snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    at(105);
    observeSweepWriteResult(0);
    at(105);
    at(135);
    observeSweepDefinition(0, 34000, 34100); // wrong live section
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 34500, 34600);
    observeSweepDefinition(3, 0, 0);
    at(135);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomReadbackInvalid));
}

void test_custom_readback_requires_every_definition_after_request_boundary() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    at(105);
    observeSweepWriteResult(0);
    at(105);

    // This notification entered before the read request but remained queued
    // until after the request-side collector reset. Fresh peers must not make
    // its aggregate look current.
    const uint32_t queuedBeforeRequest = ble.latestV1NotificationIngressSequence();
    at(135);
    observeSweepDefinition(3, 0, 0, queuedBeforeRequest);
    observeSweepDefinition(0, 23950, 24950);
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 33100, 36900);
    at(135);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(module.executionSummary().result == ApplyResult::Succeeded);

    observeSweepDefinition(3, 0, 0);
    at(145);
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
}

void test_custom_readback_accepts_first_definition_ingressed_during_send() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    at(105);
    observeSweepWriteResult(0);
    at(105);

    // The BLE callback stamps ingress before the acknowledged request returns;
    // main-loop parsing of that valid first reply follows the send.
    ble.requestAllSweepDefinitionsSendHook = queueResponseDuringSend;
    at(135);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllSweepDefinitionsCalls);
    TEST_ASSERT_GREATER_THAN_UINT32(0, responseIngressDuringSend);
    observeSweepDefinition(0, 23950, 24950, responseIngressDuringSend);
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 33100, 36900);
    observeSweepDefinition(3, 0, 0);
    at(135);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(2, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_TRUE(ble.consumeVerifyPushMatchEdge());
}

void test_custom_snapshot_mutation_before_preflight_blocks_every_write() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    observeSweepDefinition(0, 24200, 24300, UINT32_MAX, false, 0xD6,
                           true); // contradictory newer canonical evidence poisons baseline
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
}

void test_malformed_canonical_sweep_definition_poison_blocks_every_write() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);

    const auto malformed = makeV1Packet(
        PACKET_ID_RESP_SWEEP_DEFINITION,
        {0x80, 0x5E, 0x56, 0x00, 0x00});
    TEST_ASSERT_FALSE(parser.parse(malformed.data(), malformed.size(), mockMillis,
                                   ble.noteV1NotificationIngress()));
    TEST_ASSERT_TRUE(parser.sweepDefinitionsObservation().poisoned);
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
}

void test_poisoned_sweep_max_before_preflight_blocks_every_write() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    const auto conflictingMax = makeV1Packet(PACKET_ID_RESP_MAX_SWEEP_INDEX,
                                             {static_cast<uint8_t>(snapshot.maxSweepIndex - 1u)});
    TEST_ASSERT_FALSE(parser.parse(conflictingMax.data(), conflictingMax.size(), mockMillis,
                                   ble.noteV1NotificationIngress()));
    TEST_ASSERT_TRUE(parser.sweepMaxObservation().poisoned);
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
}

void test_vendor_invalid_zero_multibit_user_values_fail_preflight_at_version_boundaries() {
    struct Case {
        uint32_t version;
        std::array<uint8_t, 6> desired;
    };
    const Case cases[] = {
        {41032, {{0xFE, 0x3F, 0xFF, 0xFF, 0xFF, 0xFF}}}, // Ka sensitivity
        {41036, {{0xFE, 0xFF, 0xE7, 0xFF, 0xFF, 0xFF}}}, // Auto Mute
        {41037, {{0xFE, 0xFF, 0x9F, 0xFF, 0xFF, 0xFF}}}, // K sensitivity
        {41037, {{0xFE, 0xFF, 0xFF, 0xFC, 0xFF, 0xFF}}}, // X sensitivity
    };
    for (const auto& test : cases) {
        setUp();
        configureProfile(test.desired);
        auto& detector = profiles.loadableProfile.detector;
        detector.displayPolicy = V1DisplayPolicy::Unchanged;
        detector.modePolicy = V1ModePolicy::Unchanged;
        detector.volumePolicy = V1VolumePolicy::Unchanged;
        stageSnapshot(makeSnapshot(test.version));
        queueAndPreflight();
        TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::InvalidUserSettingValue));
        TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    }
}

void test_euro_bit_change_without_owned_definitions_accepts_detector_factory_reset() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> desired{{0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(desired);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot(41039, before));
    queueAndPreflight();
    at(100);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    at(130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
}

void test_euro_bit_change_restores_explicit_custom_definitions_after_user_write() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> desiredBytes{{0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(desiredBytes);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    const std::array<V1CustomFrequencyDefinition, 4> euroDefinitions{{
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}}};
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(euroDefinitions));
    auto snapshot = makeSnapshot(41039, before);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100); // user write
    at(130); // user read
    observeUserBytes(ble.lastUserBytes);
    at(130); // user verify; target-region recapture scheduled
    at(160); // sweep sections request
    at(190); // max index request
    at(220); // complete definitions request
    auto target = makeSnapshot(41039, desiredBytes);
    addSweepSnapshot(target);
    target.sweepDefinitions = {{{0, 24050, 24150}, {1, 0, 0},
                                {2, 34100, 34200}, {3, 0, 0}}};
    completeTargetRegionSweepRefresh(target, 220);
    at(250); // first used definition
    at(255); // final used definition and commit
    observeSweepWriteResult(0);
    at(255);
    at(285);
    observeSweepDefinition(0, 24195, 24305);
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 34495, 34605);
    observeSweepDefinition(3, 0, 0);
    at(285);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_UINT32(7, static_cast<uint32_t>(ble.commandHistory.size()));
    TEST_ASSERT_EQUAL_STRING("user-write", ble.commandHistory[0]);
    TEST_ASSERT_EQUAL_STRING("sweep-sections-read", ble.commandHistory[1]);
    TEST_ASSERT_EQUAL_STRING("sweep-max-read", ble.commandHistory[2]);
    TEST_ASSERT_EQUAL_STRING("sweep-read", ble.commandHistory[3]);
    TEST_ASSERT_EQUAL_STRING("sweep-write", ble.commandHistory[4]);
    TEST_ASSERT_EQUAL_STRING("sweep-commit", ble.commandHistory[5]);
    TEST_ASSERT_EQUAL_STRING("sweep-read", ble.commandHistory[6]);
}

void test_usa_to_euro_from_advanced_requires_explicit_non_advanced_mode_before_writes() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> desiredBytes{{0xFF, 0xFE, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(desiredBytes);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    const std::array<V1CustomFrequencyDefinition, 4> euroDefinitions{{
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}}};
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(euroDefinitions));
    auto snapshot = makeSnapshot(41039, before);
    snapshot.mode = 'L';
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::EuroAdvancedModeInvalid));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
}

void test_enabling_custom_filtering_without_profile_owned_ranges_is_rejected() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> enableCustom{{0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(enableCustom);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot(41039, before));
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomConfigurationInvalid));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllSweepDefinitionsCalls);
}

void test_enabling_custom_filtering_syncs_profile_owned_compact_ranges() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> enableCustom{{0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(enableCustom);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    const std::array<V1CustomFrequencyDefinition, 2> ranges{{
        {0, 24200, 24300}, {1, 34500, 34600}}};
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(ranges));
    auto snapshot = makeSnapshot(41039, before);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    at(100); // first sweep; the final enable byte has not been sent
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    at(105); // final sweep and commit
    observeSweepWriteResult(0);
    at(105);
    at(135); // focused full-table readback request
    observeSweepDefinition(0, 24195, 24305);
    observeSweepDefinition(1, 34495, 34605);
    observeSweepDefinition(2, 0, 0);
    observeSweepDefinition(3, 0, 0);
    at(135); // custom verify; final user write is now scheduled
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    at(165); // final user write enables Custom Frequencies
    TEST_ASSERT_EQUAL_HEX8(0xF7, ble.lastUserBytes[1]);
    at(195); // focused user-byte read
    observeUserBytes(ble.lastUserBytes);
    at(195);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(2, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllSweepDefinitionsCalls);
    TEST_ASSERT_EQUAL_UINT32(4, static_cast<uint32_t>(ble.commandHistory.size()));
    TEST_ASSERT_EQUAL_STRING("sweep-write", ble.commandHistory[0]);
    TEST_ASSERT_EQUAL_STRING("sweep-commit", ble.commandHistory[1]);
    TEST_ASSERT_EQUAL_STRING("sweep-read", ble.commandHistory[2]);
    TEST_ASSERT_EQUAL_STRING("user-write", ble.commandHistory[3]);
}

void test_enabling_custom_recommits_an_exact_complete_table_before_enable() {
    const std::array<uint8_t, 6> before{{0xFF, 0xFF, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> enableCustom{{0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(enableCustom);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    const std::array<V1CustomFrequencyDefinition, 4> exact{{
        {0, 24000, 24100}, {1, 0, 0}, {2, 34000, 34100}, {3, 0, 0}}};
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(exact));
    auto snapshot = makeSnapshot(41039, before);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    at(100);
    at(105);
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    observeSweepWriteResult(0);
    at(105);
    at(135);
    observeSweepDefinition(0, 24000, 24100);
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 34000, 34100);
    observeSweepDefinition(3, 0, 0);
    at(135);
    at(165);
    at(195);
    observeUserBytes(ble.lastUserBytes);
    at(195);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(2, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllSweepDefinitionsCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
}

void test_region_change_with_custom_on_uses_verified_disabled_intermediate_then_table_then_final_enable() {
    const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> euroCustomOn{{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(euroCustomOn);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    const std::array<V1CustomFrequencyDefinition, 2> ranges{{
        {0, 24200, 24300}, {1, 34500, 34600}}};
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(ranges));
    auto snapshot = makeSnapshot(41039, before);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    at(100); // target region, Custom Frequencies forced off
    TEST_ASSERT_EQUAL_HEX8(0xFE, ble.lastUserBytes[1]);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    at(130);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::UserSettings).requested);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::UserSettings).sent);
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::UserSettings).verified);
    at(160);
    at(190);
    at(220);
    auto target = makeSnapshot(41039, euroCustomOn);
    addSweepSnapshot(target);
    target.sweepDefinitions = {{{0, 24050, 24150}, {1, 0, 0},
                                {2, 34100, 34200}, {3, 0, 0}}};
    completeTargetRegionSweepRefresh(target, 220);
    at(250);
    at(255);
    observeSweepWriteResult(0);
    at(255);
    at(285);
    observeSweepDefinition(0, 24195, 24305);
    observeSweepDefinition(1, 34495, 34605);
    observeSweepDefinition(2, 0, 0);
    observeSweepDefinition(3, 0, 0);
    at(285);
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    at(315); // final target-region bytes enable Custom Frequencies
    TEST_ASSERT_EQUAL_HEX8(0xF6, ble.lastUserBytes[1]);
    at(345);
    observeUserBytes(ble.lastUserBytes);
    at(345);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(2, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_UINT32(8, static_cast<uint32_t>(ble.commandHistory.size()));
    TEST_ASSERT_EQUAL_STRING("user-write", ble.commandHistory[0]);
    TEST_ASSERT_EQUAL_STRING("sweep-sections-read", ble.commandHistory[1]);
    TEST_ASSERT_EQUAL_STRING("sweep-max-read", ble.commandHistory[2]);
    TEST_ASSERT_EQUAL_STRING("sweep-read", ble.commandHistory[3]);
    TEST_ASSERT_EQUAL_STRING("sweep-write", ble.commandHistory[4]);
    TEST_ASSERT_EQUAL_STRING("sweep-commit", ble.commandHistory[5]);
    TEST_ASSERT_EQUAL_STRING("sweep-read", ble.commandHistory[6]);
    TEST_ASSERT_EQUAL_STRING("user-write", ble.commandHistory[7]);
}

void test_region_change_k_only_uses_fresh_target_ka_not_source_region_ka() {
    const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> euroCustomOn{{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(euroCustomOn);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(
        std::array<V1CustomFrequencyDefinition, 1>{{{0, 24200, 24300}}}));
    auto source = makeSnapshot(41039, before);
    addSweepSnapshot(source); // source Ka is 34000-34100
    stageSnapshot(source);
    queueAndPreflight();

    at(100);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    at(130);
    at(160);
    at(190);
    at(220);
    auto target = makeSnapshot(41039, euroCustomOn);
    addSweepSnapshot(target);
    target.sweepDefinitions = {{{0, 24050, 24150}, {1, 0, 0},
                                {2, 35000, 35100}, {3, 0, 0}}};
    completeTargetRegionSweepRefresh(target, 220);

    at(250);
    TEST_ASSERT_EQUAL_UINT8(0, ble.sweepWriteHistory[0].index);
    TEST_ASSERT_EQUAL_UINT16(24200, ble.sweepWriteHistory[0].lower);
    at(255);
    TEST_ASSERT_EQUAL_UINT8(2, ble.sweepWriteHistory[1].index);
    TEST_ASSERT_EQUAL_UINT16(35000, ble.sweepWriteHistory[1].lower);
    TEST_ASSERT_EQUAL_UINT16(35100, ble.sweepWriteHistory[1].upper);
    TEST_ASSERT_TRUE(ble.sweepWriteHistory[1].commit);
    observeSweepWriteResult(0);
    at(255);
    at(285);
    observeSweepDefinition(0, 24195, 24305);
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 35000, 35100);
    observeSweepDefinition(3, 0, 0);
    at(285);
    at(315);
    at(345);
    observeUserBytes(ble.lastUserBytes);
    at(345);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_HEX8(0xF6, ble.lastUserBytes[1]);
}

void test_region_partial_ownership_fails_closed_on_incomplete_target_refresh() {
    const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> euroCustomOn{{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(euroCustomOn);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(
        std::array<V1CustomFrequencyDefinition, 1>{{{0, 24200, 24300}}}));
    auto source = makeSnapshot(41039, before);
    addSweepSnapshot(source);
    stageSnapshot(source);
    queueAndPreflight();

    at(100);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    at(130);
    at(160);
    at(190);
    at(220);
    auto target = makeSnapshot(41039, euroCustomOn);
    addSweepSnapshot(target);
    observeCapturedSweepSections(target);
    observeCapturedSweepMax(target.maxSweepIndex);
    at(1720);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomReadbackTimeout));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
}

void test_region_refresh_request_failures_never_reach_table_or_final_enable() {
    const auto prepare = []() {
        const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
        const std::array<uint8_t, 6> euroCustomOn{{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}};
        configureProfile(euroCustomOn);
        auto& detector = profiles.loadableProfile.detector;
        detector.displayPolicy = V1DisplayPolicy::Unchanged;
        detector.modePolicy = V1ModePolicy::Unchanged;
        detector.volumePolicy = V1VolumePolicy::Unchanged;
        detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
        TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(
            std::array<V1CustomFrequencyDefinition, 1>{{{0, 24200, 24300}}}));
        auto source = makeSnapshot(41039, before);
        addSweepSnapshot(source);
        stageSnapshot(source);
        queueAndPreflight();
        at(100);
        at(130);
        observeUserBytes(ble.lastUserBytes);
        at(130);
    };
    const auto assertStopped = []() {
        TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomReadFailed));
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
        TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
        TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    };

    prepare();
    ble.nextRequestSweepSectionsResult = SendResult::FAILED;
    at(160);
    assertStopped();

    setUp();
    prepare();
    at(160);
    ble.nextRequestMaxSweepIndexResult = SendResult::FAILED;
    at(190);
    assertStopped();

    setUp();
    prepare();
    at(160);
    at(190);
    ble.nextRequestAllSweepDefinitionsResult = SendResult::FAILED;
    at(220);
    assertStopped();
}

void test_region_refresh_not_yet_retries_each_request_without_failing_apply() {
    const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> euroCustomOn{{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(euroCustomOn);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(
        std::array<V1CustomFrequencyDefinition, 1>{{{0, 24200, 24300}}}));
    auto source = makeSnapshot(41039, before);
    addSweepSnapshot(source);
    stageSnapshot(source);
    queueAndPreflight();
    at(100);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    at(130);

    ble.nextRequestSweepSectionsResult = SendResult::NOT_YET;
    at(160);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(hasComponentReason(ApplyReason::CustomReadFailed));
    ble.nextRequestSweepSectionsResult = SendResult::SENT;
    at(165);

    ble.nextRequestMaxSweepIndexResult = SendResult::NOT_YET;
    at(195);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(hasComponentReason(ApplyReason::CustomReadFailed));
    ble.nextRequestMaxSweepIndexResult = SendResult::SENT;
    at(200);

    ble.nextRequestAllSweepDefinitionsResult = SendResult::NOT_YET;
    at(230);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(hasComponentReason(ApplyReason::CustomReadFailed));
    ble.nextRequestAllSweepDefinitionsResult = SendResult::SENT;
    at(235);

    auto target = makeSnapshot(41039, euroCustomOn);
    addSweepSnapshot(target);
    target.sweepDefinitions = {{{0, 24050, 24150}, {1, 0, 0},
                                {2, 34100, 34200}, {3, 0, 0}}};
    completeTargetRegionSweepRefresh(target, 235);

    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(hasComponentReason(ApplyReason::CustomReadFailed));
    TEST_ASSERT_EQUAL_INT(2, ble.requestSweepSectionsCalls);
    TEST_ASSERT_EQUAL_INT(2, ble.requestMaxSweepIndexCalls);
    TEST_ASSERT_EQUAL_INT(2, ble.requestAllSweepDefinitionsCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    at(265);
    TEST_ASSERT_EQUAL_INT(1, ble.writeSweepDefinitionCalls);
}

void test_region_refresh_not_yet_has_bounded_send_deadline() {
    const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> euroCustomOn{{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(euroCustomOn);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(
        std::array<V1CustomFrequencyDefinition, 1>{{{0, 24200, 24300}}}));
    auto source = makeSnapshot(41039, before);
    addSweepSnapshot(source);
    stageSnapshot(source);
    queueAndPreflight();
    at(100);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    at(130);

    ble.nextRequestSweepSectionsResult = SendResult::NOT_YET;
    at(160);
    TEST_ASSERT_TRUE(module.isActive());
    at(1655); // Last paced retry before expiry.
    at(1660);

    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomReadbackTimeout));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_EQUAL_INT(2, ble.requestSweepSectionsCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.requestMaxSweepIndexCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
}

void test_custom_readback_request_not_yet_retries_while_failed_is_terminal() {
    const std::vector<V1CustomFrequencyDefinition> desired = {
        {0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}};
    configureCustomOnly(desired);
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    at(105);
    observeSweepWriteResult(0);
    at(105);

    ble.nextRequestAllSweepDefinitionsResult = SendResult::NOT_YET;
    at(135);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(hasComponentReason(ApplyReason::CustomReadFailed));
    ble.nextRequestAllSweepDefinitionsResult = SendResult::SENT;
    at(140);
    observeSweepDefinition(0, 23950, 24950);
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 33100, 36900);
    observeSweepDefinition(3, 0, 0);
    at(140);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(2, ble.requestAllSweepDefinitionsCalls);

    setUp();
    configureCustomOnly(desired);
    snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    at(100);
    at(105);
    observeSweepWriteResult(0);
    at(105);
    ble.nextRequestAllSweepDefinitionsResult = SendResult::FAILED;
    at(135);

    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomReadFailed));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllSweepDefinitionsCalls);
}

void test_region_refresh_poisoned_definition_fails_before_table_or_final_enable() {
    const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> euroCustomOn{{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(euroCustomOn);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(
        std::array<V1CustomFrequencyDefinition, 1>{{{0, 24200, 24300}}}));
    auto source = makeSnapshot(41039, before);
    addSweepSnapshot(source);
    stageSnapshot(source);
    queueAndPreflight();
    at(100);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    at(130);
    at(160);
    at(190);
    at(220);

    auto target = makeSnapshot(41039, euroCustomOn);
    addSweepSnapshot(target);
    observeCapturedSweepSections(target);
    observeCapturedSweepMax(target.maxSweepIndex);
    observeCapturedSweepDefinition(0, 24050, 24150);
    observeSweepDefinition(0, 24060, 24160, UINT32_MAX, false, 0xD6,
                           true); // same fresh index, conflicting target evidence
    at(220);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomReadbackInvalid));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
}

void test_region_custom_on_disconnects_never_report_success_at_any_transaction_phase() {
    const auto prepare = []() {
        const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
        const std::array<uint8_t, 6> euroCustomOn{{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}};
        configureProfile(euroCustomOn);
        auto& detector = profiles.loadableProfile.detector;
        detector.displayPolicy = V1DisplayPolicy::Unchanged;
        detector.modePolicy = V1ModePolicy::Unchanged;
        detector.volumePolicy = V1VolumePolicy::Unchanged;
        detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
        const std::array<V1CustomFrequencyDefinition, 2> ranges{{
            {0, 24200, 24300}, {1, 34500, 34600}}};
        TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(ranges));
        auto snapshot = makeSnapshot(41039, before);
        addSweepSnapshot(snapshot);
        stageSnapshot(snapshot);
        queueAndPreflight();
    };
    const auto verifyIntermediate = []() {
        at(100);
        at(130);
        observeUserBytes(ble.lastUserBytes);
        at(130);
    };
    const auto verifyCustomTable = []() {
        at(160);
        at(190);
        at(220);
        auto target = makeSnapshot(41039,
                                   {{0xFF, 0xFE, 0xFF, 0xFF, 0xA4, 0x5A}});
        addSweepSnapshot(target);
        target.sweepDefinitions = {{{0, 24050, 24150}, {1, 0, 0},
                                    {2, 34100, 34200}, {3, 0, 0}}};
        completeTargetRegionSweepRefresh(target, 220);
        at(250);
        at(255);
        observeSweepWriteResult(0);
        at(255);
        at(285);
        observeSweepDefinition(0, 24195, 24305);
        observeSweepDefinition(1, 34495, 34605);
        observeSweepDefinition(2, 0, 0);
        observeSweepDefinition(3, 0, 0);
        at(285);
    };

    prepare();
    at(100); // intermediate write sent, not verified
    ble.setConnected(false);
    at(130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_FALSE(module.executionSummary().result == ApplyResult::Succeeded);

    setUp();
    prepare();
    verifyIntermediate();
    ble.setConnected(false); // intermediate verified, table not started
    at(160);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);

    setUp();
    prepare();
    verifyIntermediate();
    at(160);
    ble.setConnected(false); // sections requested, target refresh incomplete
    at(190);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);

    setUp();
    prepare();
    verifyIntermediate();
    at(160);
    at(190);
    ble.setConnected(false); // max requested, target refresh incomplete
    at(220);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);

    setUp();
    prepare();
    verifyIntermediate();
    at(160);
    at(190);
    at(220);
    ble.setConnected(false); // definitions requested, no complete target evidence
    at(220);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);

    setUp();
    prepare();
    verifyIntermediate();
    at(160);
    at(190);
    at(220);
    auto target = makeSnapshot(41039,
                               {{0xFF, 0xFE, 0xFF, 0xFF, 0xA4, 0x5A}});
    addSweepSnapshot(target);
    completeTargetRegionSweepRefresh(target, 220);
    at(250);
    at(255); // final sweep and commit sent, result not verified
    ble.setConnected(false);
    at(255);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_FALSE(module.executionSummary().result == ApplyResult::Succeeded);

    setUp();
    prepare();
    verifyIntermediate();
    verifyCustomTable();
    ble.setConnected(false); // full table verified, final enable not sent
    at(315);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Partial);
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    TEST_ASSERT_FALSE(module.executionSummary().result == ApplyResult::Succeeded);

    setUp();
    prepare();
    verifyIntermediate();
    verifyCustomTable();
    at(315); // final enable sent, readback not verified
    ble.setConnected(false);
    at(345);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Partial);
    TEST_ASSERT_EQUAL_INT(2, ble.writeUserBytesCalls);
    TEST_ASSERT_FALSE(module.executionSummary().result == ApplyResult::Succeeded);
}

void test_k_only_authorship_preserves_live_ka_when_compiled_table_is_unchanged() {
    const std::array<uint8_t, 6> enabled{{0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureCustomOnly({{0, 24000, 24100}, {1, 0, 0},
                         {2, 0, 0}, {3, 0, 0}});
    auto snapshot = makeSnapshot(41039, enabled);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_TRUE(hasComponentOutcome(ApplyOutcome::Unchanged));
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
}

void test_k_only_authorship_replaces_k_and_copies_live_ka_without_invention() {
    const std::array<uint8_t, 6> enabled{{0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureCustomOnly({{0, 24200, 24300}});
    auto snapshot = makeSnapshot(41039, enabled);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    at(100);
    TEST_ASSERT_EQUAL_UINT8(0, ble.sweepWriteHistory[0].index);
    TEST_ASSERT_EQUAL_UINT16(24200, ble.sweepWriteHistory[0].lower);
    at(105);
    TEST_ASSERT_EQUAL_UINT8(2, ble.sweepWriteHistory[1].index);
    TEST_ASSERT_EQUAL_UINT16(34000, ble.sweepWriteHistory[1].lower);
    TEST_ASSERT_EQUAL_UINT16(34100, ble.sweepWriteHistory[1].upper);
    TEST_ASSERT_TRUE(ble.sweepWriteHistory[1].commit);
    observeSweepWriteResult(0);
    at(105);
    at(135);
    observeSweepDefinition(0, 24195, 24305);
    observeSweepDefinition(1, 0, 0);
    observeSweepDefinition(2, 34000, 34100);
    observeSweepDefinition(3, 0, 0);
    at(135);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
}

void test_ka_only_authorship_relocates_around_and_preserves_live_k() {
    const std::array<uint8_t, 6> enabled{{0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureCustomOnly({{0, 34500, 34600}});
    auto snapshot = makeSnapshot(41039, enabled);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    at(100);
    TEST_ASSERT_EQUAL_UINT8(0, ble.sweepWriteHistory[0].index);
    TEST_ASSERT_EQUAL_UINT16(24000, ble.sweepWriteHistory[0].lower);
    TEST_ASSERT_EQUAL_UINT16(24100, ble.sweepWriteHistory[0].upper);
    at(105);
    TEST_ASSERT_EQUAL_UINT8(1, ble.sweepWriteHistory[1].index);
    TEST_ASSERT_EQUAL_UINT16(34500, ble.sweepWriteHistory[1].lower);
    TEST_ASSERT_TRUE(ble.sweepWriteHistory[1].commit);
    observeSweepWriteResult(0);
    at(105);
    at(135);
    observeSweepDefinition(0, 24000, 24100);
    observeSweepDefinition(1, 34495, 34605);
    observeSweepDefinition(2, 0, 0);
    observeSweepDefinition(3, 0, 0);
    at(135);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
}

void test_unowned_band_readback_must_equal_the_fresh_live_definition() {
    const std::array<uint8_t, 6> enabled{{0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureCustomOnly({{0, 34500, 34600}});
    auto snapshot = makeSnapshot(41039, enabled);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    at(100);
    at(105);
    observeSweepWriteResult(0);
    at(105);
    at(135);
    observeSweepDefinition(0, 24010, 24110); // still K, but not the preserved live range
    observeSweepDefinition(1, 34495, 34605);
    observeSweepDefinition(2, 0, 0);
    observeSweepDefinition(3, 0, 0);
    at(135);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomReadbackInvalid));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
}

void test_no_authored_ranges_infers_no_owned_bands_and_preserves_live_table() {
    const std::array<uint8_t, 6> enabled{{0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureCustomOnly({});
    auto snapshot = makeSnapshot(41039, enabled);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    queueAndPreflight();

    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_TRUE(hasComponentOutcome(ApplyOutcome::Unchanged));
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
}

void test_enabling_band_while_custom_is_on_requires_profile_owned_ranges() {
    const std::array<uint8_t, 6> kOnlyBefore{{0xFB, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> kAndKaAfter{{0xFF, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(kAndKaAfter);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot(41039, kOnlyBefore));
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::CustomConfigurationInvalid));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllSweepDefinitionsCalls);
}

void test_disabling_custom_filtering_does_not_require_or_write_definitions() {
    const std::array<uint8_t, 6> enabled{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    const std::array<uint8_t, 6> disabled{{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};
    configureProfile(disabled);
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot(41039, enabled)); // no sweep capture
    queueAndPreflight();
    at(100);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    at(130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
}

void test_unrelated_display_apply_does_not_require_sweeps_when_custom_was_already_enabled() {
    const std::array<uint8_t, 6> enabled{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    configureProfile(enabled);
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot(41039, enabled));
    queueAndPreflight();
    at(100);
    observeDisplay(false, 1);
    at(100);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
}

void test_advanced_logic_in_existing_euro_mode_is_rejected_before_writes() {
    const std::array<uint8_t, 6> euro{{0xFF, 0xFE, 0xFF, 0xFF, 0xA4, 0x5A}};
    configureProfile(euro);
    profiles.loadableProfile.detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    profiles.loadableProfile.detector.mode = 3;
    stageSnapshot(makeSnapshot(41039, euro));
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::EuroAdvancedModeInvalid));
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
}

void test_proxy_owner_blocks_apply_without_writes_or_later_replay_and_detach_allows_fresh_apply() {
    configureProfile();
    const V1Profile originalProfile = profiles.loadableProfile;
    const auto before = makeSnapshot();
    stageSnapshot(before);
    ble.setProxyConnected(true);

    queueAndPreflight();
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    for (const auto component : {ApplyComponent::UserSettings, ApplyComponent::Display,
                                 ApplyComponent::Mode, ApplyComponent::Volume}) {
        const auto status = componentStatus(component);
        TEST_ASSERT_TRUE(status.requested);
        TEST_ASSERT_FALSE(status.sent);
        TEST_ASSERT_FALSE(status.verified);
        TEST_ASSERT_EQUAL_INT(ApplyOutcome::Blocked, status.outcome);
        TEST_ASSERT_EQUAL_INT(ApplyReason::ProxyOwnsDetector, status.reason);
    }
    TEST_ASSERT_FALSE(ble.commandPending);
    TEST_ASSERT_TRUE(ble.commandHistory.empty());
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_INT(1, profilePresentationCalls); // Requested label is not a verified-apply edge.
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
    TEST_ASSERT_EQUAL_MEMORY(before.userBytes.data(), ble.sessionUserBytes, before.userBytes.size());
    TEST_ASSERT_EQUAL_UINT8(before.currentMainVolume, parser.allVolumeObservation().currentMain);
    TEST_ASSERT_EQUAL_UINT8(before.currentMutedVolume, parser.allVolumeObservation().currentMuted);
    TEST_ASSERT_EQUAL_UINT8(before.savedMainVolume, parser.allVolumeObservation().savedMain);
    TEST_ASSERT_EQUAL_UINT8(before.savedMutedVolume, parser.allVolumeObservation().savedMuted);
    TEST_ASSERT_EQUAL_STRING(originalProfile.name.c_str(), profiles.loadableProfile.name.c_str());
    TEST_ASSERT_EQUAL_MEMORY(originalProfile.settings.bytes, profiles.loadableProfile.settings.bytes, 6);
    TEST_ASSERT_EQUAL_INT(originalProfile.detector.userSettingsPolicy, profiles.loadableProfile.detector.userSettingsPolicy);
    TEST_ASSERT_EQUAL_INT(originalProfile.detector.displayPolicy, profiles.loadableProfile.detector.displayPolicy);
    TEST_ASSERT_EQUAL_UINT8(originalProfile.detector.mode, profiles.loadableProfile.detector.mode);
    TEST_ASSERT_EQUAL_INT(originalProfile.detector.volumePolicy, profiles.loadableProfile.detector.volumePolicy);
    TEST_ASSERT_EQUAL_UINT8(originalProfile.detector.mainVolume, profiles.loadableProfile.detector.mainVolume);
    TEST_ASSERT_EQUAL_UINT8(originalProfile.detector.mutedVolume, profiles.loadableProfile.detector.mutedVolume);
    TEST_ASSERT_EQUAL_STRING("ROAD", settings.getSlot(0).profileName.c_str());

    // Releasing the phone does not replay the refused operation. Only an
    // explicit new request with a current snapshot may start a local apply.
    ble.setProxyConnected(false);
    at(110);
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_TRUE(ble.commandHistory.empty());
    TEST_ASSERT_FALSE(ble.commandPending);
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());

    stageSnapshot(makeSnapshot());
    queueAndPreflight(210);
    at(210); // UserWrite
    at(240); // UserRead
    observeUserBytes(ble.lastUserBytes);
    at(240); // UserVerify
    at(270); // DisplayWrite
    observeDisplay(false, 1);
    at(270); // DisplayVerify
    at(300); // ModeWrite
    observeDisplay(false, 2);
    at(300); // ModeVerify
    at(330); // VolumeWrite
    at(360); // VolumeRead
    observeAllVolume(7, 3, 4, 1);
    at(360); // VolumeVerify

    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    for (const auto component : {ApplyComponent::UserSettings, ApplyComponent::Display,
                                 ApplyComponent::Mode, ApplyComponent::Volume}) {
        TEST_ASSERT_TRUE(componentStatus(component).sent);
        TEST_ASSERT_TRUE(componentStatus(component).verified);
        TEST_ASSERT_EQUAL_INT(ApplyOutcome::Verified, componentStatus(component).outcome);
        TEST_ASSERT_EQUAL_INT(ApplyReason::None, componentStatus(component).reason);
    }
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.setDisplayOnCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_TRUE(ble.consumeVerifyPushMatchEdge());
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_reconnect_preserves_knob_choice_but_explicit_profile_still_sets_volume() {
    VolumeFadeModule fade;
    quiet.beginDetectorVolumeSession("AA:BB:CC:DD:EE:01", &fade);
    configureVolumeOnlyApplyWithFade(fade);
    SpeedMuteModule speed;
    speed.begin(true, 25, 3, 0);
    speed.state_.muteActive = true;
    quiet.processSpeedVolume(10, speed, &fade);
    observeCurrentVolume(6, 1);
    quiet.processSpeedVolume(120, speed, &fade);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);

    ble.setSessionGeneration(ble.sessionGeneration() + 1);
    quiet.beginDetectorVolumeSession("AA:BB:CC:DD:EE:01", &fade);
    parser.resetVolumeState();
    auto snapshot = makeSnapshot();
    snapshot.currentMainVolume = snapshot.savedMainVolume = 6;
    snapshot.currentMutedVolume = snapshot.savedMutedVolume = 1;
    stageSnapshot(snapshot);
    quiet.processSpeedVolume(150, speed, &fade);
    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::QUEUED, module.queueConnectionPush(0));
    TEST_ASSERT_EQUAL_INT(0, settings.setActiveSlotCalls);
    TEST_ASSERT_EQUAL_INT(0, profilePresentationCalls);
    at(300); // WaitReady
    at(300); // LoadProfile
    at(300); // Preflight
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::Volume).requested);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(7, profiles.loadableProfile.detector.mainVolume);

    stageSnapshot(snapshot);
    queueAndPreflight(500);
    at(500);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    at(530);
    observeAllVolume(7, 3, 6, 1);
    at(530);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
}

void test_reconnect_rechecks_driver_volume_after_mode_verification() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade);
    quiet.beginDetectorVolumeSession("AA:BB:CC:DD:EE:01", &fade);
    auto& detector = profiles.loadableProfile.detector;
    detector.modePolicy = V1ModePolicy::Value;
    detector.mode = 2;
    detector.volumePolicy = V1VolumePolicy::Saved;
    stageSnapshot(makeSnapshot());
    TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
    protocolQueue.openSession(ble.sessionGeneration());
    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::QUEUED, module.queueConnectionPush(0));
    at(100);
    at(100);
    at(100);
    at(105);
    TEST_ASSERT_EQUAL_INT(1, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);

    SpeedMuteModule speed;
    speed.begin(true, 30, 3, 1);
    speed.state_.volumeEpisodeOpen = speed.state_.muteActive = true;
    auto panel = [&](unsigned long now, uint8_t mode, uint8_t pair) {
        mockMillis = now;
        deliverProtocolReply(makeV1Packet(PACKET_ID_DISPLAY_DATA,
            {0x3F, 0x3F, 0, 0, 0, 0x0C, static_cast<uint8_t>(mode << 2), pair}, 0xEA, 0xD8));
        quiet.processSpeedVolume(now, speed, &fade);
        at(now);
    };
    panel(200, 1, 0x52);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    panel(300, 1, 0x12);
    TEST_ASSERT_FALSE(quiet.hasDriverVolume());
    // The driver turns the reduced volume down to zero before the mode reply.
    panel(550, 1, 0x02);
    TEST_ASSERT_TRUE(quiet.hasDriverVolume());
    panel(650, 2, 0x02);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::Mode).verified);
    TEST_ASSERT_TRUE(quiet.hasDriverVolume());
    at(690); // Reconnect may finish the mode change but must leave the knob choice intact.
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::Volume).requested);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_TRUE(quiet.hasDriverVolume());
}

void test_only_verified_profile_volume_replaces_driver_choice_during_speed_loss() {
    enum class Result { Rejected, Mismatch, Verified };
    for (Result result : {Result::Rejected, Result::Mismatch, Result::Verified}) {
        setUp();
        VolumeFadeModule fade;
        quiet.beginDetectorVolumeSession("AA:BB:CC:DD:EE:01", &fade);
        configureVolumeOnlyApplyWithFade(fade);
        TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
        protocolQueue.openSession(ble.sessionGeneration());
        SpeedMuteModule speed;
        speed.begin(true, 30, 3, 0);
        speed.state_.volumeEpisodeOpen = true;
        speed.state_.muteActive = true;
        quiet.processSpeedVolume(10, speed, &fade);
        observeCurrentVolume(0, 2);
        quiet.processSpeedVolume(100, speed, &fade);
        observeCurrentVolume(6, 0);
        quiet.processSpeedVolume(120, speed, &fade);
        TEST_ASSERT_TRUE(quiet.hasDriverVolume());
        speed.state_.muteActive = false;
        quiet.processSpeedVolume(200, speed, &fade);

        auto snapshot = makeSnapshot();
        snapshot.currentMainVolume = snapshot.savedMainVolume = 6;
        snapshot.currentMutedVolume = snapshot.savedMutedVolume = 0;
        stageSnapshot(snapshot);
        queueAndPreflight(500);
        at(500);
        const bool verified = result == Result::Verified;
        if (result == Result::Rejected) deliverProtocolReply(makeV1Packet(0x65, {0x39}));
        at(530);
        if (result != Result::Rejected) {
            if (verified) deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME, {7, 3, 6, 0}));
            else deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME, {6, 0, 6, 0}));
            at(530);
        }
        TEST_ASSERT_TRUE(module.executionSummary().result == (verified ? ApplyResult::Succeeded : ApplyResult::Failed));
        TEST_ASSERT_EQUAL(!verified, quiet.hasDriverVolume());
        const int before = ble.setVolumeCalls;
        speed.state_.muteActive = true;
        quiet.processSpeedVolume(3000, speed, &fade);
        TEST_ASSERT_EQUAL_INT(before + (verified ? 1 : 0), ble.setVolumeCalls);
        if (verified) observeCurrentVolume(0, 3);
        speed.state_.muteActive = false;
        speed.state_.volumeEpisodeOpen = false;
        quiet.processSpeedVolume(5200, speed, &fade);
        TEST_ASSERT_EQUAL_INT(before + (verified ? 2 : 0), ble.setVolumeCalls);
        if (verified) {
            TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
            TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
            TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
            TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls); // Only the profile verification.
        }
    }
}

void test_knob_during_speed_mute_cancels_verified_temporary_profile() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade);
    queueAndPreflight();
    at(100);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux & 4);
    at(130);
    observeAllVolume(7, 3, 4, 1);
    at(130);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::Volume).verified);

    SpeedMuteModule speed;
    speed.begin(true, 25, 3, 0);
    speed.state_.volumeEpisodeOpen = speed.state_.muteActive = true;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(200, speed, &fade));
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    observeCurrentVolume(0, 3);
    quiet.processSpeedVolume(300, speed, &fade);
    observeCurrentVolume(6, 1); // Knob. The last all-volume packet still reports saved 4/1.
    quiet.processSpeedVolume(400, speed, &fade);
    TEST_ASSERT_TRUE(quiet.hasDriverVolume());
    speed.state_.volumeEpisodeOpen = speed.state_.muteActive = false;
    quiet.processSpeedVolume(500, speed, &fade);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls); // No re-mute or restore over the knob.

    ++speed.state_.volumeEpisode;
    speed.state_.volumeEpisodeOpen = speed.state_.muteActive = true;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(600, speed, &fade));
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastMuteVolume);
    observeCurrentVolume(0, 1);
    const int reads = ble.requestAllVolumeCalls;
    ble.requestAllVolumeSendHook = [] { observeAllVolume(0, 1, 6, 1); };
    speed.state_.volumeEpisodeOpen = speed.state_.muteActive = false;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(700, speed, &fade));
    TEST_ASSERT_EQUAL_INT(reads + 1, ble.requestAllVolumeCalls);
    TEST_ASSERT_EQUAL_INT(4, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
}

void test_speed_volume_owner_blocks_whole_plan_before_any_detector_write() {
    configureProfile();
    stageSnapshot(makeSnapshot());
    SpeedMuteModule speedMute;
    VolumeFadeModule fade;
    speedMute.begin(true, 25, 3, 0);
    speedMute.state_.muteActive = true;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(10, speedMute, &fade));
    ble.setVolumeCalls = 0; // discard setup write; preflight itself must send zero
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeOwnerBusy));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_active_volume_fade_owner_blocks_whole_plan_before_writes() {
    configureProfile();
    stageSnapshot(makeSnapshot());
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendVolumeResult(QuietOwner::VolumeFade, 4, 2));
    ble.setVolumeCalls = 0;
    queueAndPreflight();
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeOwnerBusy));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_fade_delay_blocks_apply_before_any_detector_write() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade);
    observeFadeAlert(true, 50);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(50, &fade));
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);

    queueAndPreflight(150);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeOwnerBusy));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    at(150);
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_alert_clearing_before_fade_delay_releases_apply_without_restore() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade);
    observeFadeAlert(true, 50);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(50, &fade));
    observeFadeAlert(false, 60);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(60, &fade));
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);

    queueAndPreflight(160);
    at(160); // VolumeWrite
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    at(190); // VolumeRead
    observeAllVolume(7, 3, 4, 1);
    at(190); // VolumeVerify
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(3000, &fade));
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
}

void test_apply_without_fade_baseline_restores_applied_pair_after_later_alert() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(0, &fade));
    queueAndPreflight();
    at(100); // VolumeWrite
    at(130); // VolumeRead
    observeAllVolume(7, 3, 4, 1);
    at(130); // VolumeVerify
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);

    observeFadeAlert(true, 150);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(150, &fade));
    observeFadeAlert(true, 2150);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(2150, &fade));
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    observeAllVolume(1, 3, 4, 1);
    observeFadeAlert(false, 2200);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(2200, &fade));
    TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
}

void test_successful_fade_restore_releases_apply_while_failed_restore_stays_blocked() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade, 0);
    observeFadeAlert(true, 10);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(10, &fade));
    observeAllVolume(1, 2, 4, 1);
    observeFadeAlert(false, 20);
    ble.requestAllVolumeSendHook = [] { observeAllVolume(1, 2, 4, 1); };
    ble.nextVolumeSendResult = SendResult::FAILED;
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(20, &fade));
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastMuteVolume);
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());

    mockMillis = 100;
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(100, &fade));
    TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    ble.requestAllVolumeSendHook = nullptr;
    observeAllVolume(4, 1, 4, 1);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(110, &fade));
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    ble.setVolumeCalls = 0;
    stageSnapshot(makeSnapshot());
    queueAndPreflight(200);
    at(200);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
}

void test_volume_owner_race_is_rechecked_immediately_before_volume_write() {
    configureProfile();
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    verifyUserBytes();
    at(160);
    observeDisplay(false, 1);
    at(160);
    at(190);
    observeDisplay(false, 2);
    at(190);

    SpeedMuteModule speedMute;
    VolumeFadeModule fade;
    speedMute.begin(true, 25, 3, 0);
    speedMute.state_.muteActive = true;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(200, speedMute, &fade));
    const int competingWriteCalls = ble.setVolumeCalls;
    at(220);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeOwnerBusy));
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Partial);
    TEST_ASSERT_EQUAL_INT(competingWriteCalls, ble.setVolumeCalls);
}

void test_volume_verification_lease_defers_competing_owner_until_transaction_finishes() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade, 0);
    queueAndPreflight();
    at(100);
    observeFadeAlert(true, 110);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(110, &fade));
    TEST_ASSERT_EQUAL_INT(SendResult::NOT_YET,
                          quiet.sendVolumeResult(QuietOwner::VolumeFade, 1, 1));
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    at(130);
    observeAllVolume(7, 3, 4, 1);
    at(130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(140, &fade));
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    observeAllVolume(1, 3, 4, 1);
    observeFadeAlert(false, 200);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(200, &fade));
    TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
}

void test_session_change_cancels_operation_and_blocks_remaining_components() {
    configureProfile();
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    ble.setSessionGeneration(2);
    at(100);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::SessionChanged));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
}

void test_new_session_snapshot_terminates_old_operation_without_erasing_new_capture() {
    configureProfile();
    stageSnapshot(makeSnapshot());
    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::QUEUED, module.queueSlotPush(0));

    ble.setSessionGeneration(2);
    parser.resetV1Version();
    parser.resetModeAndDisplayState();
    parser.resetVolumeState();
    ble.resetSessionSettingsCapture();
    auto replacement = makeSnapshot();
    replacement.sessionGeneration = 2;
    stageSnapshot(replacement);

    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::QUEUED, module.queueSlotPush(0));
    TEST_ASSERT_TRUE(module.isActive());
    at(100); // replacement WaitReady -> LoadProfile
    at(100); // LoadProfile -> Preflight
    at(100); // session-2 snapshot admitted
    at(100); // first needed user-byte write
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    TEST_ASSERT_FALSE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_FALSE(hasComponentReason(ApplyReason::SessionChanged));
}

void test_disconnect_after_user_verification_reports_partial_and_blocks_later_writes() {
    configureProfile();
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    verifyUserBytes();
    ble.setConnected(false);
    at(160);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Partial);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::Disconnected));
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
}

void test_stale_snapshot_and_one_shot_reuse_fail_before_writes() {
    configureProfile();
    auto snapshot = makeSnapshot();
    snapshot.capturedUptimeMs = 1;
    stageSnapshot(snapshot);
    mockMillis = 6002;
    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::QUEUED, module.queueSlotPush(0));
    at(6102);
    at(6102);
    at(6102);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);

    mockMillis = 6200;
    TEST_ASSERT_EQUAL_INT(AutoPushModule::QueueResult::QUEUED, module.queueSlotPush(0));
    at(6300);
    at(6300);
    at(6300);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::MissingLiveSnapshot));
    TEST_ASSERT_EQUAL_INT(0, ble.writeUserBytesCalls);
}

void test_queued_before_request_user_evidence_cannot_verify_after_late_processing() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100); // write
    const uint32_t queuedBeforeRequest = ble.noteV1NotificationIngress();
    at(130); // focused read request; boundary includes the queued callback
    observeUserBytes(ble.lastUserBytes, queuedBeforeRequest); // parsed late
    at(1630);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UserBytesTimeout));
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_queued_before_command_display_and_mode_evidence_cannot_verify() {
    configureProfile();
    auto& displayOnly = profiles.loadableProfile.detector;
    displayOnly.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    displayOnly.modePolicy = V1ModePolicy::Unchanged;
    displayOnly.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    const uint32_t queuedBeforeDisplayCommand = ble.noteV1NotificationIngress();
    at(100);
    observeDisplay(false, 1, 0xEA, false, 0xD8, queuedBeforeDisplayCommand);
    // A direct parser call without BLE ingress provenance is also ineligible.
    observeDisplay(false, 1, 0xEA, false, 0xD8, 0);
    at(1600);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::DisplayTimeout));

    setUp();
    configureProfile();
    auto& modeOnly = profiles.loadableProfile.detector;
    modeOnly.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    modeOnly.displayPolicy = V1DisplayPolicy::Unchanged;
    modeOnly.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    const uint32_t queuedBeforeModeCommand = ble.noteV1NotificationIngress();
    at(100);
    observeDisplay(true, 2, 0xEA, false, 0xD8, queuedBeforeModeCommand);
    at(1600);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::ModeTimeout));
}

void test_queued_before_request_volume_evidence_cannot_verify_after_late_processing() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100); // write
    const uint32_t queuedBeforeRequest = ble.noteV1NotificationIngress();
    at(130); // 0x3c request
    observeAllVolume(7, 3, 4, 1, 0xEA, false, 0xD6, queuedBeforeRequest);
    at(1630);

    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeTimeout));
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_ingress_sequence_wrap_skips_zero_and_accepts_only_the_later_response() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    ble.v1NotificationIngressSequenceValue = UINT32_MAX;
    at(130);
    observeUserBytes(ble.lastUserBytes); // wraps to 1, never zero
    at(130);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_TRUE(ble.consumeVerifyPushMatchEdge());
}

void test_terminal_session_recheck_prevents_success_and_generation_qualifies_edge() {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    ble.changeSessionOnNextUserBytesCopy = true;
    at(130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Partial);
    TEST_ASSERT_TRUE(componentStatus(ApplyComponent::UserSettings).verified);
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());

    setUp();
    configureProfile();
    auto& edgeDetector = profiles.loadableProfile.detector;
    edgeDetector.displayPolicy = V1DisplayPolicy::Unchanged;
    edgeDetector.modePolicy = V1ModePolicy::Unchanged;
    edgeDetector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    at(130);
    observeUserBytes(ble.lastUserBytes);
    ble.changeSessionDuringPublish = true;
    at(130);
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

// The focused-read contract captures ingress before send: a notification can
// arrive while the synchronous GATT write waits, then be parsed by the main loop.
void test_user_reply_ingressed_during_send_verifies_after_queued_parsing() {
    configureProfile();
    auto& userOnly = profiles.loadableProfile.detector;
    userOnly.displayPolicy = V1DisplayPolicy::Unchanged;
    userOnly.modePolicy = V1ModePolicy::Unchanged;
    userOnly.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    ble.requestUserBytesSendHook = queueResponseDuringSend;
    at(130);
    observeUserBytes(ble.lastUserBytes, responseIngressDuringSend);
    at(130);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.requestUserBytesCalls);
    TEST_ASSERT_TRUE(ble.consumeVerifyPushMatchEdge());
}

void test_volume_reply_ingressed_during_send_verifies_after_queued_parsing() {
    configureProfile();
    auto& volumeOnly = profiles.loadableProfile.detector;
    volumeOnly.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    volumeOnly.displayPolicy = V1DisplayPolicy::Unchanged;
    volumeOnly.modePolicy = V1ModePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    at(100);
    ble.requestAllVolumeSendHook = queueResponseDuringSend;
    at(130);
    observeAllVolume(7, 3, 4, 1, 0xEA, false, 0xD6, responseIngressDuringSend);
    at(130);

    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
    TEST_ASSERT_TRUE(ble.consumeVerifyPushMatchEdge());
}

void test_unsolicited_display_and_mode_ingressed_during_write_cannot_verify_the_operation() {
    configureProfile();
    auto& displayOnly = profiles.loadableProfile.detector;
    displayOnly.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    displayOnly.modePolicy = V1ModePolicy::Unchanged;
    displayOnly.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    ble.setDisplayOnSendHook = injectMatchingDisplayDuringSend;
    at(100);
    at(1600);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::DisplayTimeout));

    setUp();
    configureProfile();
    auto& modeOnly = profiles.loadableProfile.detector;
    modeOnly.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    modeOnly.displayPolicy = V1DisplayPolicy::Unchanged;
    modeOnly.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    ble.setModeSendHook = injectMatchingModeDuringSend;
    at(100);
    at(1600);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::ModeTimeout));
}

namespace {
enum class BasicSendPhase { UserWrite, UserRead, Display, Mode, VolumeWrite, VolumeRead };
constexpr BasicSendPhase kBasicSendPhases[] = {
    BasicSendPhase::UserWrite, BasicSendPhase::UserRead, BasicSendPhase::Display,
    BasicSendPhase::Mode, BasicSendPhase::VolumeWrite, BasicSendPhase::VolumeRead};

unsigned long prepareBasicSendPhase(BasicSendPhase phase) {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    const bool user = phase == BasicSendPhase::UserWrite || phase == BasicSendPhase::UserRead;
    const bool volume = phase == BasicSendPhase::VolumeWrite || phase == BasicSendPhase::VolumeRead;
    if (!user) detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    if (phase != BasicSendPhase::Display) detector.displayPolicy = V1DisplayPolicy::Unchanged;
    if (phase != BasicSendPhase::Mode) detector.modePolicy = V1ModePolicy::Unchanged;
    if (!volume) detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    if (phase == BasicSendPhase::UserRead || phase == BasicSendPhase::VolumeRead) {
        at(100); // The write succeeds before this read is deferred.
        return 130;
    }
    return 100;
}

void setBasicSendResult(BasicSendPhase phase, SendResult result) {
    switch (phase) {
    case BasicSendPhase::UserWrite: ble.nextUserBytesWriteSendResult = result; break;
    case BasicSendPhase::UserRead: ble.nextUserBytesReadSendResult = result; break;
    case BasicSendPhase::Display: ble.nextDisplaySendResult = result; break;
    case BasicSendPhase::Mode: ble.nextModeSendResult = result; break;
    case BasicSendPhase::VolumeWrite: ble.nextVolumeSendResult = result; break;
    case BasicSendPhase::VolumeRead: ble.nextAllVolumeReadSendResult = result; break;
    }
}

void finishBasicSendPhase(BasicSendPhase phase, unsigned long sentAt) {
    switch (phase) {
    case BasicSendPhase::UserWrite:
        sentAt += 30;
        at(sentAt);
        [[fallthrough]];
    case BasicSendPhase::UserRead:
        observeUserBytes(ble.lastUserBytes);
        break;
    case BasicSendPhase::Display: observeDisplay(false, 1); break;
    case BasicSendPhase::Mode: observeDisplay(true, 2); break;
    case BasicSendPhase::VolumeWrite:
        sentAt += 30;
        at(sentAt);
        [[fallthrough]];
    case BasicSendPhase::VolumeRead:
        observeAllVolume(7, 3, 4, 1);
        break;
    }
    at(sentAt);
}
} // namespace

void test_phone_handoff_between_snapshot_and_queue_invalidates_capture() {
    configureProfile();
    stageSnapshot(makeSnapshot());
    ++ble.proxyConnectionEpochForTest;
    queueAndPreflight();
    at(100);
    TEST_ASSERT_TRUE(ble.commandHistory.empty());
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::ProxyOwnsDetector));
}

void test_phone_handoff_after_preflight_blocks_stale_plan_even_after_detach() {
    prepareBasicSendPhase(BasicSendPhase::Display);
    ++ble.proxyConnectionEpochForTest;
    at(100);
    TEST_ASSERT_EQUAL_INT(0, ble.setDisplayOnCalls);
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::ProxyOwnsDetector));
}

void test_phone_handoff_during_readback_cannot_verify_matching_display() {
    prepareBasicSendPhase(BasicSendPhase::Display);
    at(100);
    TEST_ASSERT_EQUAL_INT(1, ble.setDisplayOnCalls);
    ble.activeProxyPhoneSession = true;
    observeDisplay(false, 1);
    at(100);
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::ProxyOwnsDetector));
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_expired_deferred_commands_are_never_dispatched_when_transport_recovers() {
    for (const auto phase : kBasicSendPhases) {
        setUp();
        const unsigned long firstAttempt = prepareBasicSendPhase(phase);
        setBasicSendResult(phase, SendResult::NOT_YET);
        at(firstAttempt);
        const auto attempts = ble.commandHistory.size();
        at(firstAttempt + 1501);
        TEST_ASSERT_EQUAL_UINT32(attempts, ble.commandHistory.size());
        TEST_ASSERT_FALSE(module.isActive());
        TEST_ASSERT_TRUE(hasComponentOutcome(ApplyOutcome::Timeout));
    }
}

void test_basic_apply_phases_retry_temporary_deferral_and_complete() {
    for (const auto phase : kBasicSendPhases) {
        setUp();
        const unsigned long firstAttempt = prepareBasicSendPhase(phase);
        setBasicSendResult(phase, SendResult::NOT_YET);
        at(firstAttempt);
        TEST_ASSERT_TRUE(module.isActive());
        TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
        if (phase == BasicSendPhase::VolumeWrite || phase == BasicSendPhase::VolumeRead) {
            TEST_ASSERT_EQUAL_INT(SendResult::NOT_YET,
                                  quiet.sendVolumeResult(QuietOwner::VolumeFade, 1, 1));
        }
        // The mock returns SENT on the next attempt. Keep the transaction's
        // volume lease without trying to reacquire it against itself.
        at(firstAttempt + 5);
        finishBasicSendPhase(phase, firstAttempt + 5);
        TEST_ASSERT_FALSE(module.isActive());
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
        TEST_ASSERT_TRUE(ble.consumeVerifyPushMatchEdge());
    }
}

void test_basic_apply_phases_bound_persistent_deferral_and_release_ownership() {
    for (const auto phase : kBasicSendPhases) {
        setUp();
        const unsigned long firstAttempt = prepareBasicSendPhase(phase);
        setBasicSendResult(phase, SendResult::NOT_YET);
        at(firstAttempt);
        setBasicSendResult(phase, SendResult::NOT_YET);
        at(firstAttempt + 1495);
        TEST_ASSERT_TRUE(module.isActive());
        at(firstAttempt + 1500);
        TEST_ASSERT_FALSE(module.isActive());
        TEST_ASSERT_TRUE(hasComponentOutcome(ApplyOutcome::Timeout));
        TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
        if (phase == BasicSendPhase::VolumeWrite || phase == BasicSendPhase::VolumeRead) {
            TEST_ASSERT_EQUAL_INT(SendResult::SENT,
                                  quiet.sendVolumeResult(QuietOwner::VolumeFade, 1, 1));
        }
    }
}

void test_basic_apply_phases_do_not_retry_hard_failures() {
    for (const auto phase : kBasicSendPhases) {
        setUp();
        const unsigned long firstAttempt = prepareBasicSendPhase(phase);
        setBasicSendResult(phase, SendResult::FAILED);
        at(firstAttempt);
        TEST_ASSERT_FALSE(module.isActive());
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
        TEST_ASSERT_TRUE(hasComponentOutcome(ApplyOutcome::WriteFailed) ||
                         hasComponentOutcome(ApplyOutcome::ReadFailed));
        TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
    }
}

void test_basic_read_retries_resample_ingress_and_accept_in_send_replies() {
    for (const auto phase : {BasicSendPhase::UserRead, BasicSendPhase::VolumeRead}) {
        setUp();
        const unsigned long firstAttempt = prepareBasicSendPhase(phase);
        setBasicSendResult(phase, SendResult::NOT_YET);
        at(firstAttempt);
        const uint32_t oldIngress = ble.noteV1NotificationIngress();
        if (phase == BasicSendPhase::UserRead) ble.requestUserBytesSendHook = queueResponseDuringSend;
        else ble.requestAllVolumeSendHook = queueResponseDuringSend;
        at(firstAttempt + 5);
        if (phase == BasicSendPhase::UserRead) observeUserBytes(ble.lastUserBytes, oldIngress);
        else observeAllVolume(7, 3, 4, 1, 0xEA, false, 0xD6, oldIngress);
        at(firstAttempt + 5);
        TEST_ASSERT_TRUE(module.isActive());
        if (phase == BasicSendPhase::UserRead) observeUserBytes(ble.lastUserBytes, responseIngressDuringSend);
        else observeAllVolume(7, 3, 4, 1, 0xEA, false, 0xD6, responseIngressDuringSend);
        at(firstAttempt + 15);
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    }
}

// The real queue/parser continue to run while the transport owns an ACK wait.
// These fixtures isolate the caller contract; the BLE transport suite supplies
// the actual worker, delayed write, cancellation and session-lifetime checks.
void test_in_flight_basic_apply_waits_for_ack_before_advancing() {
    for (const auto phase : kBasicSendPhases) {
        setUp();
        const unsigned long first = prepareBasicSendPhase(phase);
        setBasicSendResult(phase, SendResult::IN_FLIGHT);
        at(first);
        TEST_ASSERT_TRUE(module.isActive());
        TEST_ASSERT_TRUE(ble.commandInFlight(V1CommandOwner::AutoPush));
        TEST_ASSERT_EQUAL_INT(V1CommandOwner::AutoPush, ble.lastCommandOwner);
        TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
        setBasicSendResult(phase, SendResult::IN_FLIGHT);
        at(first + 100);
        TEST_ASSERT_TRUE(module.isActive());
        at(first + 105); // ACK completion, rather than a new write.
        finishBasicSendPhase(phase, first + 105);
        TEST_ASSERT_FALSE(module.isActive());
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    }
}

void test_in_flight_focused_reads_keep_replies_parsed_before_ack() {
    for (const auto phase : {BasicSendPhase::UserRead, BasicSendPhase::VolumeRead}) {
        setUp();
        const unsigned long first = prepareBasicSendPhase(phase);
        TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
        protocolQueue.openSession(ble.sessionGeneration());
        setBasicSendResult(phase, SendResult::IN_FLIGHT);
        at(first);
        if (phase == BasicSendPhase::UserRead)
            deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_USER_BYTES,
                                  std::vector<uint8_t>(ble.lastUserBytes, ble.lastUserBytes + 6)));
        else
            deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME, {7, 3, 4, 1}));
        setBasicSendResult(phase, SendResult::IN_FLIGHT);
        at(first + 100); // Parsing the response cannot bypass the pending ACK.
        TEST_ASSERT_TRUE(module.isActive());
        TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
        at(first + 105);
        at(first + 105);
        TEST_ASSERT_FALSE(module.isActive());
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    }
}

void test_in_flight_focused_reads_reject_pre_worker_response() {
    for (const auto phase : {BasicSendPhase::UserRead, BasicSendPhase::VolumeRead}) {
        setUp();
        const unsigned long first = prepareBasicSendPhase(phase);
        setBasicSendResult(phase, SendResult::IN_FLIGHT);
        at(first);
        // A response from an earlier request arrives after task admission but
        // before the worker actually starts this write.
        if (phase == BasicSendPhase::UserRead) observeUserBytes(ble.lastUserBytes);
        else observeAllVolume(7, 3, 4, 1);
        ble.commandBoundaryValue = ble.latestV1NotificationIngressSequence();
        at(first + 5);
        at(first + 5);
        TEST_ASSERT_TRUE(module.isActive());
        if (phase == BasicSendPhase::UserRead) observeUserBytes(ble.lastUserBytes);
        else observeAllVolume(7, 3, 4, 1);
        at(first + 15);
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    }
}

void test_in_flight_apply_cancel_retires_owned_command() {
    for (const auto phase : kBasicSendPhases) {
        setUp();
        const unsigned long first = prepareBasicSendPhase(phase);
        setBasicSendResult(phase, SendResult::IN_FLIGHT);
        at(first);
        TEST_ASSERT_TRUE(ble.commandInFlight(V1CommandOwner::AutoPush));
        module.cancelForTimeout();
        TEST_ASSERT_FALSE(module.isActive());
        TEST_ASSERT_FALSE(ble.commandInFlight(V1CommandOwner::AutoPush));
        TEST_ASSERT_EQUAL_INT(V1CommandOwner::AutoPush, ble.lastCancelledCommandOwner);
        TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
    }
}

void test_in_flight_custom_commit_and_readback_keep_early_replies() {
    configureCustomOnly({{0, 24200, 24300}, {1, 0, 0}, {2, 34500, 34600}, {3, 0, 0}});
    auto snapshot = makeSnapshot();
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
    protocolQueue.openSession(ble.sessionGeneration());
    queueAndPreflight();
    at(100);
    ble.writeSweepDefinitionResult = SendResult::IN_FLIGHT;
    at(105);
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_WRITE_RESULT, {0}));
    at(110);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_TRUE(ble.commandInFlight(V1CommandOwner::AutoPush));
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllSweepDefinitionsCalls);
    ble.writeSweepDefinitionResult = SendResult::SENT;
    at(115);
    at(115);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_FALSE(ble.commandInFlight(V1CommandOwner::AutoPush));
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllSweepDefinitionsCalls);
    const int writesBeforeReadback = ble.writeSweepDefinitionCalls;
    ble.nextRequestAllSweepDefinitionsResult = SendResult::IN_FLIGHT;
    at(145);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllSweepDefinitionsCalls);
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x80, 0x5E, 0xF1, 0x5E, 0x83}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x81, 0, 0, 0, 0}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x82, 0x87, 0x2D, 0x86, 0xBF}));
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x83, 0, 0, 0, 0}));
    at(150);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_TRUE(ble.commandInFlight(V1CommandOwner::AutoPush));
    TEST_ASSERT_EQUAL_INT(writesBeforeReadback, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_FALSE(parser.sweepDefinitionsObservation().poisoned);
    ble.nextRequestAllSweepDefinitionsResult = SendResult::SENT;
    at(155);
    at(155);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
}

void test_in_flight_region_refresh_keeps_each_early_capture() {
    const std::array<uint8_t, 6> before{{0xFF, 0xF7, 0xFF, 0xFF, 0xA4, 0x5A}};
    configureProfile({{0xFF, 0xF6, 0xFF, 0xFF, 0xFF, 0xFF}});
    auto& detector = profiles.loadableProfile.detector;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.volumePolicy = V1VolumePolicy::Unchanged;
    detector.customFrequencyPolicy = V1CustomFrequencyPolicy::Value;
    TEST_ASSERT_TRUE(detector.customFrequencyDefinitions.assign(
        std::array<V1CustomFrequencyDefinition, 2>{{{0, 24200, 24300}, {1, 34500, 34600}}}));
    auto snapshot = makeSnapshot(41039, before);
    addSweepSnapshot(snapshot);
    stageSnapshot(snapshot);
    TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
    protocolQueue.openSession(ble.sessionGeneration());
    queueAndPreflight();
    verifyUserBytes();
    SendResult* results[] = {&ble.nextRequestSweepSectionsResult, &ble.nextRequestMaxSweepIndexResult,
                            &ble.nextRequestAllSweepDefinitionsResult};
    const std::vector<uint8_t> replies[] = {
        makeV1Packet(PACKET_ID_RESP_SWEEP_SECTIONS,
                     {0x12, 0x61, 0xA8, 0x5D, 0x5C, 0x22, 0x90, 0x88, 0x80, 0xE8}),
        makeV1Packet(PACKET_ID_RESP_MAX_SWEEP_INDEX, {3}),
        makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x80, 0x5E, 0x56, 0x5D, 0xF2}),
    };
    for (size_t step = 0; step < 3; ++step) {
        const unsigned long first = 160 + step * 40;
        *results[step] = SendResult::IN_FLIGHT;
        at(first);
        deliverProtocolReply(replies[step]);
        if (step == 2) {
            deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x81, 0, 0, 0, 0}));
            deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x82, 0x85, 0x98, 0x85, 0x34}));
            deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_SWEEP_DEFINITION, {0x83, 0, 0, 0, 0}));
        }
        at(first + 5);
        TEST_ASSERT_TRUE(module.isActive());
        TEST_ASSERT_TRUE(ble.commandInFlight(V1CommandOwner::AutoPush));
        TEST_ASSERT_EQUAL_INT(0, ble.writeSweepDefinitionCalls);
        *results[step] = SendResult::SENT;
        at(first + 10);
        TEST_ASSERT_FALSE(ble.commandInFlight(V1CommandOwner::AutoPush));
    }
    at(250);
    TEST_ASSERT_TRUE(module.isActive());
    TEST_ASSERT_FALSE(componentStatus(ApplyComponent::CustomFrequencies).verified);
    TEST_ASSERT_FALSE(parser.sweepDefinitionsObservation().poisoned);
    at(280);
    TEST_ASSERT_EQUAL_INT(1, ble.writeSweepDefinitionCalls);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastSweepIndex);
    TEST_ASSERT_EQUAL_UINT16(24200, ble.lastSweepLower);
    TEST_ASSERT_FALSE(ble.lastSweepCommit);
}

void test_later_send_deferral_timeout_preserves_earlier_verified_component() {
    configureProfile();
    profiles.loadableProfile.detector.displayPolicy = V1DisplayPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    verifyUserBytes();
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    at(160);
    TEST_ASSERT_TRUE(module.isActive());
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    at(1660);
    TEST_ASSERT_FALSE(module.isActive());
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Partial);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeTimeout));
    TEST_ASSERT_EQUAL_INT(1, ble.writeUserBytesCalls);
    TEST_ASSERT_EQUAL_UINT8(0xFE, ble.lastUserBytes[0]);
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllVolumeCalls);
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_unsent_apply_volume_never_becomes_later_speed_restore_baseline() {
    for (const auto result : {SendResult::NOT_YET, SendResult::FAILED}) {
        setUp();
        VolumeFadeModule fade;
        configureVolumeOnlyApplyWithFade(fade, 0); // Observed 5/2, requested 7/3.
        queueAndPreflight();
        ble.nextVolumeSendResult = result;
        at(100);
        if (result == SendResult::NOT_YET) {
            at(1600);
            TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeTimeout));
        } else {
            TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeWriteFailed));
        }
        TEST_ASSERT_FALSE(module.isActive());

        SpeedMuteModule speedMute;
        speedMute.begin(true, 25, 3, 0);
        speedMute.state_.muteActive = true;
        TEST_ASSERT_TRUE(quiet.processSpeedVolume(1700, speedMute, &fade));
        observeCurrentVolume(0, 2);
        TEST_ASSERT_EQUAL_INT(0, ble.requestAllVolumeCalls);
        ble.requestAllVolumeSendHook = [] { observeAllVolume(0, 2, 4, 1); };
        speedMute.state_.muteActive = false;
        TEST_ASSERT_TRUE(quiet.processSpeedVolume(1800, speedMute, &fade));
        TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
        TEST_ASSERT_EQUAL_UINT8(4, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(1, ble.lastMuteVolume);
        TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
    }
}

void test_speed_activation_waits_for_deferred_apply_and_uses_its_final_baseline() {
    for (const bool completes : {true, false}) {
        setUp();
        VolumeFadeModule fade;
        configureVolumeOnlyApplyWithFade(fade, 0);
        queueAndPreflight();
        ble.nextVolumeSendResult = SendResult::NOT_YET;
        at(100);
        SpeedMuteModule speedMute;
        speedMute.begin(true, 25, 3, 0);
        speedMute.state_.muteActive = true;
        TEST_ASSERT_FALSE(quiet.processSpeedVolume(102, speedMute, &fade));
        TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
        if (completes) {
            at(105);
            TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
            TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
            TEST_ASSERT_FALSE(quiet.processSpeedVolume(110, speedMute, &fade));
            at(135);
            observeAllVolume(7, 3, 4, 1);
            at(135);
            TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
        } else {
            at(1600);
            TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeTimeout));
        }
        TEST_ASSERT_FALSE(module.isActive());
        TEST_ASSERT_TRUE(quiet.processSpeedVolume(1700, speedMute, &fade));
        TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(completes ? 3 : 2, ble.lastMuteVolume);
        observeCurrentVolume(0, completes ? 3 : 2);
        TEST_ASSERT_EQUAL_INT(completes ? 1 : 0, ble.requestAllVolumeCalls);
        if (!completes) ble.requestAllVolumeSendHook = [] { observeAllVolume(0, 2, 4, 1); };
        speedMute.state_.muteActive = false;
        TEST_ASSERT_TRUE(quiet.processSpeedVolume(1800, speedMute, &fade));
        TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls); // Profile check or fresh saved-volume read.
        TEST_ASSERT_EQUAL_UINT8(completes ? 7 : 4, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(completes ? 3 : 1, ble.lastMuteVolume);
        TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
    }
}

void test_speed_activation_cleared_during_apply_readback_leaves_no_restore() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade, 0);
    queueAndPreflight();
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    at(100);
    SpeedMuteModule speedMute;
    speedMute.begin(true, 25, 3, 0);
    speedMute.state_.muteActive = true;
    TEST_ASSERT_FALSE(quiet.processSpeedVolume(102, speedMute, &fade));
    at(105);
    TEST_ASSERT_FALSE(quiet.processSpeedVolume(110, speedMute, &fade));
    speedMute.state_.muteActive = false;
    TEST_ASSERT_FALSE(quiet.processSpeedVolume(120, speedMute, &fade));
    at(135);
    observeAllVolume(7, 3, 4, 1);
    at(135);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_FALSE(quiet.processSpeedVolume(140, speedMute, &fade));
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls); // One deferral and the Apply send only.
    TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
}

void test_write_and_read_failures_are_distinct_and_never_applied() {
    configureProfile();
    profiles.loadableProfile.detector.displayPolicy = V1DisplayPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    ble.writeUserBytesResult = false;
    queueAndPreflight();
    at(100);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UserBytesWriteFailed));

    setUp();
    configureProfile();
    profiles.loadableProfile.detector.displayPolicy = V1DisplayPolicy::Unchanged;
    profiles.loadableProfile.detector.modePolicy = V1ModePolicy::Unchanged;
    profiles.loadableProfile.detector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    ble.requestUserBytesSuccess = false;
    queueAndPreflight();
    at(100);
    ble.publishVerifiedSettingsApplyEdge(ble.sessionGeneration());
    at(130);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::UserBytesReadFailed));
    observeUserBytes(ble.lastUserBytes);
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_display_mode_and_volume_transport_failures_are_distinct_and_release_volume_lease() {
    configureProfile();
    auto& displayDetector = profiles.loadableProfile.detector;
    displayDetector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    displayDetector.modePolicy = V1ModePolicy::Unchanged;
    displayDetector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    ble.setDisplayOnSuccess = false;
    queueAndPreflight();
    at(100);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::DisplayWriteFailed));
    TEST_ASSERT_EQUAL_INT(0, ble.setModeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);

    setUp();
    configureProfile();
    auto& modeDetector = profiles.loadableProfile.detector;
    modeDetector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    modeDetector.displayPolicy = V1DisplayPolicy::Unchanged;
    modeDetector.volumePolicy = V1VolumePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    ble.setModeSuccess = false;
    queueAndPreflight();
    at(100);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::ModeWriteFailed));
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);

    setUp();
    configureProfile();
    auto& volumeWriteDetector = profiles.loadableProfile.detector;
    volumeWriteDetector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    volumeWriteDetector.displayPolicy = V1DisplayPolicy::Unchanged;
    volumeWriteDetector.modePolicy = V1ModePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    ble.setVolumeSuccess = false;
    queueAndPreflight();
    at(100);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeWriteFailed));
    ble.setVolumeSuccess = true;
    TEST_ASSERT_EQUAL_INT(SendResult::SENT,
                          quiet.sendVolumeResult(QuietOwner::VolumeFade, 1, 1));

    setUp();
    configureProfile();
    auto& volumeReadDetector = profiles.loadableProfile.detector;
    volumeReadDetector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    volumeReadDetector.displayPolicy = V1DisplayPolicy::Unchanged;
    volumeReadDetector.modePolicy = V1ModePolicy::Unchanged;
    stageSnapshot(makeSnapshot());
    ble.requestAllVolumeSuccess = false;
    queueAndPreflight();
    at(100);
    at(130);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeReadFailed));
    TEST_ASSERT_EQUAL_INT(SendResult::SENT,
                          quiet.sendVolumeResult(QuietOwner::VolumeFade, 1, 1));
    TEST_ASSERT_FALSE(ble.consumeVerifyPushMatchEdge());
}

void test_queue_failures_preserve_durable_admission_taxonomy() {
    using Queue = AutoPushModule::QueueResult;
    using Reason = V1SettingsOperationStore::Reason;
    TEST_ASSERT_EQUAL_INT(Reason::None, AutoPushModule::durableReasonForQueueResult(Queue::QUEUED));
    TEST_ASSERT_EQUAL_INT(Reason::DetectorDisconnected,
                          AutoPushModule::durableReasonForQueueResult(Queue::V1_NOT_CONNECTED));
    TEST_ASSERT_EQUAL_INT(Reason::ExecutorBusy,
                          AutoPushModule::durableReasonForQueueResult(Queue::ALREADY_IN_PROGRESS));
    TEST_ASSERT_EQUAL_INT(Reason::NoProfileConfigured,
                          AutoPushModule::durableReasonForQueueResult(Queue::NO_PROFILE_CONFIGURED));
    TEST_ASSERT_EQUAL_INT(Reason::ProfileBusy,
                          AutoPushModule::durableReasonForQueueResult(Queue::PROFILE_BUSY));
    TEST_ASSERT_EQUAL_INT(Reason::ProfileLoadFailed,
                          AutoPushModule::durableReasonForQueueResult(Queue::PROFILE_LOAD_FAILED));
    TEST_ASSERT_EQUAL_INT(Reason::InvalidConfiguration,
                          AutoPushModule::durableReasonForQueueResult(Queue::INVALID_VOLUME_PAIR));
    TEST_ASSERT_EQUAL_INT(Reason::UnsupportedConfiguration,
                          AutoPushModule::durableReasonForQueueResult(Queue::UNSUPPORTED_CONFIGURATION));
    TEST_ASSERT_EQUAL_INT(Reason::ActiveSlotPersistFailed,
                          AutoPushModule::durableReasonForQueueResult(Queue::ACTIVE_SLOT_PERSIST_FAILED));
    TEST_ASSERT_EQUAL_INT(Reason::StagingUnavailable,
                          AutoPushModule::durableReasonForQueueResult(Queue::STAGING_UNAVAILABLE));
}

struct InTheBoxApplyProbe {
    bool success = true;
    int calls = 0;
    V1InTheBoxSettings received;
};
bool recordInTheBoxApply(const V1InTheBoxSettings& config, void* context) {
    auto& probe = *static_cast<InTheBoxApplyProbe*>(context);
    ++probe.calls;
    probe.received = config;
    return probe.success;
}

void test_box_policy_activates_only_after_verified_apply_and_durable_commit() {
    configureProfile();
    profiles.loadableProfile.inTheBox.bands[2].muteOutside = true;
    InTheBoxApplyProbe probe;
    module.setInTheBoxApplyCallback(recordInTheBoxApply, &probe);
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    TEST_ASSERT_EQUAL_INT(0, probe.calls);
    TEST_ASSERT_FALSE(quiet.inTheBoxSettings().bands[2].muteOutside);
    verifyUserBytes();
    TEST_ASSERT_EQUAL_INT(0, probe.calls);
    finishFullApply();
    TEST_ASSERT_EQUAL_INT(1, probe.calls);
    TEST_ASSERT_TRUE(probe.received.bands[2].muteOutside);
    TEST_ASSERT_TRUE(quiet.inTheBoxSettings().bands[2].muteOutside);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
}

void test_box_policy_commit_failure_keeps_previous_policy_and_reports_partial() {
    configureProfile();
    profiles.loadableProfile.inTheBox.bands[2].muteOutside = true;
    V1InTheBoxSettings before;
    before.bands[0].unmuteInside = true;
    quiet.setInTheBoxSettings(before, ble.sessionGeneration());
    InTheBoxApplyProbe probe;
    probe.success = false;
    module.setInTheBoxApplyCallback(recordInTheBoxApply, &probe);
    stageSnapshot(makeSnapshot());
    queueAndPreflight();
    verifyUserBytes();
    finishFullApply();
    TEST_ASSERT_EQUAL_INT(1, probe.calls);
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(before, quiet.inTheBoxSettings()));
    TEST_ASSERT_TRUE(module.executionSummary().inTheBoxPersistFailed);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Partial);
}

void test_box_policy_is_not_committed_after_detector_apply_failure() {
    configureProfile();
    profiles.loadableProfile.inTheBox.bands[2].muteOutside = true;
    InTheBoxApplyProbe probe;
    module.setInTheBoxApplyCallback(recordInTheBoxApply, &probe);
    stageSnapshot(makeSnapshot());
    ble.setModeSuccess = false;
    queueAndPreflight();
    verifyUserBytes();
    finishFullApply();
    TEST_ASSERT_EQUAL_INT(0, probe.calls);
    TEST_ASSERT_FALSE(quiet.inTheBoxSettings().bands[2].muteOutside);
}

enum class VolumeRejectionTiming { None, BeforeWrite, DuringWrite, BeforeRead, AfterRead, OtherSession };

void checkVolumePolicyReceipt(VolumeRejectionTiming timing, V1VolumeDisconnectPolicy disconnect,
                              V1VolumeFeedbackPolicy feedback, bool changeNumbers,
                              V1VolumePolicy policy = V1VolumePolicy::Temporary) {
    configureProfile();
    auto& detector = profiles.loadableProfile.detector;
    detector.userSettingsPolicy = V1UserSettingsPolicy::Unchanged;
    detector.displayPolicy = V1DisplayPolicy::Unchanged;
    detector.modePolicy = V1ModePolicy::Unchanged;
    detector.mainVolume = changeNumbers ? 7 : 5;
    detector.mutedVolume = changeNumbers ? 3 : 2;
    detector.volumeFeedback = feedback;
    detector.volumeDisconnect = disconnect;
    detector.volumePolicy = policy;
    stageSnapshot(makeSnapshot());
    TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
    protocolQueue.openSession(ble.sessionGeneration());
    ble.enforceVolumeFlowControl = true;
    deliverProtocolReply(makeV1Packet(PACKET_ID_DISPLAY_DATA, {0x3F, 0x3F, 0, 0, 0, 0x0C, 4, 0x52}));
    int policyActivations = 0;
    module.setInTheBoxApplyCallback([](const V1InTheBoxSettings&, void* context) {
        ++*static_cast<int*>(context);
        return true;
    }, &policyActivations);
    const auto rejected = makeV1Packet(0x65, {0x39});
    if (timing == VolumeRejectionTiming::BeforeWrite) enqueueProtocolReply(rejected);
    if (timing == VolumeRejectionTiming::DuringWrite) {
        replyDuringSend = rejected;
        ble.setVolumeSendHook = enqueueProtocolReplyDuringSend;
    }
    queueAndPreflight();
    at(100);
    ble.setVolumeSendHook = nullptr;
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    const uint32_t receipt = ble.volumeWriteRevision();
    TEST_ASSERT_NOT_EQUAL(0, receipt);
    protocolQueue.process();
    if (timing == VolumeRejectionTiming::BeforeRead) deliverProtocolReply(rejected);
    if (timing == VolumeRejectionTiming::OtherSession) {
        const uint32_t ingress = ble.noteV1NotificationIngress();
        TEST_ASSERT_FALSE(protocolQueue.tryOnNotify(rejected.data(), rejected.size(), 0xB2CE,
                                                    ble.sessionGeneration() + 1, mockMillis, ingress));
    }
    const bool explicitlyRejected = timing == VolumeRejectionTiming::DuringWrite ||
        timing == VolumeRejectionTiming::BeforeRead || timing == VolumeRejectionTiming::AfterRead;
    deliverProtocolReply(makeV1Packet(PACKET_ID_DISPLAY_DATA, {0x3F, 0x3F, 0, 0, 0, 0x0C, 4, 0x52}));
    at(130);
    if (timing == VolumeRejectionTiming::AfterRead) deliverProtocolReply(rejected);
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME,
        {static_cast<uint8_t>(explicitlyRejected ? 5 : detector.mainVolume),
         static_cast<uint8_t>(explicitlyRejected ? 2 : detector.mutedVolume),
         static_cast<uint8_t>(!explicitlyRejected && policy == V1VolumePolicy::Saved ? detector.mainVolume : 4),
         static_cast<uint8_t>(!explicitlyRejected && policy == V1VolumePolicy::Saved ? detector.mutedVolume : 1)}));
    at(130);
    const auto summary = module.executionSummary();
    const auto& volumeResult = summary.components[static_cast<size_t>(V1SettingsOperationStore::Component::Volume)];
    TEST_ASSERT_FALSE(summary.active);
    TEST_ASSERT_EQUAL(!explicitlyRejected, volumeResult.verified);
    TEST_ASSERT_EQUAL_INT(explicitlyRejected ? 0 : 1, policyActivations);
    TEST_ASSERT_EQUAL_INT(explicitlyRejected ? 0 : 1, ble.publishVerifiedSettingsApplyEdgeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    if (explicitlyRejected) {
        TEST_ASSERT_EQUAL_INT(AutoPushModule::PublicResult::Failed, summary.result);
        TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::ComponentOutcome::WriteFailed, volumeResult.outcome);
        TEST_ASSERT_EQUAL_INT(V1SettingsOperationStore::ComponentReason::VolumeWriteFailed, volumeResult.reason);

        for (unsigned now = 200; now < 3000; now += 100) at(now);
        TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls); // No blind retries after failure.
        // A later explicit Apply owns a new receipt and can succeed normally.
        mockMillis = 3000;
        stageSnapshot(makeSnapshot());
        deliverProtocolReply(makeV1Packet(PACKET_ID_DISPLAY_DATA, {0x3F, 0x3F, 0, 0, 0, 0x0C, 4, 0x52}));
        queueAndPreflight(3100);
        at(3100);
        TEST_ASSERT_NOT_EQUAL(receipt, ble.volumeWriteRevision());
        at(3130);
        deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME,
            {detector.mainVolume, detector.mutedVolume,
             static_cast<uint8_t>(policy == V1VolumePolicy::Saved ? detector.mainVolume : 4),
             static_cast<uint8_t>(policy == V1VolumePolicy::Saved ? detector.mutedVolume : 1)}));
        at(3130);
        TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
        TEST_ASSERT_EQUAL_INT(1, policyActivations);
        TEST_ASSERT_EQUAL_INT(1, ble.publishVerifiedSettingsApplyEdgeCalls);
    } else {
        TEST_ASSERT_EQUAL_INT(AutoPushModule::PublicResult::Succeeded, summary.result);
    }
}

void test_explicit_volume_policy_rejection_reaches_terminal_failure_and_releases_ownership() {
    for (auto timing : {VolumeRejectionTiming::DuringWrite, VolumeRejectionTiming::BeforeRead,
                        VolumeRejectionTiming::AfterRead}) {
        for (auto disconnect : {V1VolumeDisconnectPolicy::RestoreSaved, V1VolumeDisconnectPolicy::KeepCurrent}) {
            for (auto feedback : {V1VolumeFeedbackPolicy::None, V1VolumeFeedbackPolicy::ChangedOnly,
                                  V1VolumeFeedbackPolicy::Always}) {
                for (auto policy : {V1VolumePolicy::Temporary, V1VolumePolicy::Saved}) {
                    if (policy == V1VolumePolicy::Saved && disconnect == V1VolumeDisconnectPolicy::KeepCurrent)
                        continue; // This combination is rejected by preflight, before any write.
                    for (bool changeNumbers : {false, true}) {
                        setUp();
                        checkVolumePolicyReceipt(timing, disconnect, feedback, changeNumbers, policy);
                    }
                }
            }
        }
    }
}

void test_volume_rejection_keeps_earlier_verified_components_but_never_publishes_success() {
    configureProfile();
    stageSnapshot(makeSnapshot());
    TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
    protocolQueue.openSession(ble.sessionGeneration());
    queueAndPreflight();
    verifyUserBytes();
    at(160);
    observeDisplay(false, 1);
    at(160);
    at(190);
    observeDisplay(false, 2);
    at(190);
    at(220);
    deliverProtocolReply(makeV1Packet(0x65, {0x39}));
    at(250);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Partial);

    const auto summary = module.executionSummary();
    TEST_ASSERT_TRUE(summary.components[static_cast<size_t>(V1SettingsOperationStore::Component::UserSettings)].verified);
    TEST_ASSERT_FALSE(summary.components[static_cast<size_t>(V1SettingsOperationStore::Component::Volume)].verified);
    TEST_ASSERT_EQUAL_INT(0, ble.publishVerifiedSettingsApplyEdgeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_stale_and_other_session_volume_rejections_do_not_poison_apply() {
    for (auto timing : {VolumeRejectionTiming::None, VolumeRejectionTiming::BeforeWrite,
                        VolumeRejectionTiming::OtherSession}) {
        for (bool changeNumbers : {false, true}) {
            setUp();
            checkVolumePolicyReceipt(timing, V1VolumeDisconnectPolicy::RestoreSaved,
                                      V1VolumeFeedbackPolicy::None, changeNumbers);
        }
    }
}

void test_new_volume_writer_cannot_verify_an_older_apply_policy() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade);
    queueAndPreflight();
    at(100);
    const uint32_t original = ble.volumeWriteRevision();
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, ble.setVolumeResult(7, 3));
    TEST_ASSERT_NOT_EQUAL(original, ble.volumeWriteRevision());
    ble.onV1RequestNotProcessed(0x39, ble.noteV1NotificationIngress());
    TEST_ASSERT_FALSE(ble.volumeWriteRejected(original));
    at(130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Failed);
    TEST_ASSERT_TRUE(hasComponentReason(ApplyReason::VolumeOwnerBusy));
    TEST_ASSERT_EQUAL_INT(0, ble.publishVerifiedSettingsApplyEdgeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_queue_manual_choice_clear_then_verified_apply_uses_only_the_new_baseline() {
    VolumeFadeModule fade;
    configureVolumeOnlyApplyWithFade(fade);
    TEST_ASSERT_TRUE(protocolQueue.begin(&ble, &parser, nullptr, nullptr));
    protocolQueue.openSession(ble.sessionGeneration());
    const auto live = makeV1Packet(PACKET_ID_ALERT_DATA, {0x11, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80}, 0xEA, 0xD8);
    const auto clear = makeV1Packet(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0}, 0xEA, 0xD8);
    mockMillis = 10000;
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 4, 1}));
    deliverProtocolReply(live);
    quiet.executeVolumeFade(10000, &fade);
    mockMillis = 12500;
    deliverProtocolReply(live);
    quiet.executeVolumeFade(12500, &fade);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME, {1, 2, 4, 1}));
    quiet.executeVolumeFade(12510, &fade);
    mockMillis = 13000;
    // Same drain: a manual zero and clear must retire the old restore before
    // the quiet owner runs, then allow an explicit profile transaction.
    enqueueProtocolReply(makeV1Packet(PACKET_ID_DISPLAY_DATA, {0x3F, 0x3F, 0, 0, 0, 0x0C, 4, 0x04}));
    enqueueProtocolReply(clear);
    protocolQueue.process();
    const int before = ble.setVolumeCalls;
    quiet.executeVolumeFade(13000, &fade);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_FALSE(fade.hasActiveVolumeOverride());
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    auto snapshot = makeSnapshot();
    snapshot.currentMainVolume = snapshot.savedMainVolume = 0;
    snapshot.currentMutedVolume = snapshot.savedMutedVolume = 4;
    stageSnapshot(snapshot);
    queueAndPreflight(13100);
    at(13100);
    at(13130);
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME, {7, 3, 0, 4}));
    at(13130);
    TEST_ASSERT_TRUE(module.executionSummary().result == ApplyResult::Succeeded);
    TEST_ASSERT_EQUAL_INT(1, ble.publishVerifiedSettingsApplyEdgeCalls);
    mockMillis = 14000;
    deliverProtocolReply(live);
    quiet.executeVolumeFade(14000, &fade);
    mockMillis = 16500;
    deliverProtocolReply(live);
    quiet.executeVolumeFade(16500, &fade);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME, {1, 3, 0, 4}));
    quiet.executeVolumeFade(16510, &fade);
    mockMillis = 17000;
    deliverProtocolReply(clear);
    quiet.executeVolumeFade(17000, &fade);
    TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
    deliverProtocolReply(makeV1Packet(PACKET_ID_RESP_ALL_VOLUME, {7, 3, 0, 4}));
    quiet.executeVolumeFade(17010, &fade);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_explicit_volume_policy_rejection_reaches_terminal_failure_and_releases_ownership);
    RUN_TEST(test_stale_and_other_session_volume_rejections_do_not_poison_apply);
    RUN_TEST(test_new_volume_writer_cannot_verify_an_older_apply_policy);
    RUN_TEST(test_volume_rejection_keeps_earlier_verified_components_but_never_publishes_success);
    RUN_TEST(test_queue_manual_choice_clear_then_verified_apply_uses_only_the_new_baseline);
    RUN_TEST(test_box_policy_activates_only_after_verified_apply_and_durable_commit);
    RUN_TEST(test_box_policy_commit_failure_keeps_previous_policy_and_reports_partial);
    RUN_TEST(test_box_policy_is_not_committed_after_detector_apply_failure);
    RUN_TEST(test_queue_rejects_failed_active_slot_persistence_before_operation_or_detector_write);
    RUN_TEST(test_queue_stages_every_owned_string_and_definition_capacity_before_activation);
    RUN_TEST(test_queue_secures_maximum_v3_profile_before_activation_and_preserves_legacy_load_step);
    RUN_TEST(test_full_apply_requires_fresh_canonical_readbacks_for_every_component);
    RUN_TEST(test_all_noop_components_are_proven_unchanged_without_writes);
    RUN_TEST(test_slot_modifiers_win_over_profile_without_changing_direct_profile_apply);
    RUN_TEST(test_volume_modifier_is_dormant_when_profile_leaves_volume_unchanged);
    RUN_TEST(test_slot_volume_modifier_uses_profile_saved_policy);
    RUN_TEST(test_supported_user_masks_match_every_vendor_boundary);
    RUN_TEST(test_supported_masks_preserve_unknown_bits_and_four_byte_firmware_shape);
    RUN_TEST(test_41039_masks_only_modeled_byte_four_bits_and_preserves_byte_five);
    RUN_TEST(test_alp_laser_override_is_in_effective_bytes_and_verified);
    RUN_TEST(test_user_readback_mismatch_is_failure_not_applied);
    RUN_TEST(test_reserved_user_bits_must_round_trip_exactly_after_supported_overlay);
    RUN_TEST(test_stale_user_readback_revision_times_out);
    RUN_TEST(test_user_response_arriving_between_write_and_read_request_is_not_fresh_evidence);
    RUN_TEST(test_display_request_echo_and_corrupt_display_cannot_verify);
    RUN_TEST(test_wrong_destination_display_cannot_verify);
    RUN_TEST(test_rejected_display_interleaving_cannot_replace_canonical_evidence_value);
    RUN_TEST(test_fresh_display_mismatches_remain_pending_then_report_mismatch_at_deadline);
    RUN_TEST(test_mode_requires_fresh_canonical_display_evidence_and_reports_mismatch);
    RUN_TEST(test_temporary_volume_uses_all_volume_readback_and_preserves_saved_pair);
    RUN_TEST(test_saved_volume_sets_save_aux_and_verifies_both_current_and_saved_pairs);
    RUN_TEST(test_volume_behavior_aux_is_sent_even_when_values_already_match);
    RUN_TEST(test_volume_readback_mismatch_is_not_success);
    RUN_TEST(test_wrong_destination_and_corrupt_all_volume_responses_cannot_verify);
    RUN_TEST(test_all_volume_response_arriving_before_new_read_request_is_not_fresh_evidence);
    RUN_TEST(test_missing_display_before_state_fails_whole_plan_without_writes);
    RUN_TEST(test_missing_mode_and_volume_before_observations_each_fail_without_writes);
    RUN_TEST(test_snapshot_value_must_still_match_latest_canonical_observation_at_preflight);
    RUN_TEST(test_missing_user_before_fails_closed_to_preserve_region_and_unknown_bits);
    RUN_TEST(test_pre_41037_volume_and_pre_41038_keep_current_send_zero_writes);
    RUN_TEST(test_unsupported_old_firmware_preflight_sends_nothing);
    RUN_TEST(test_unverified_future_major_firmware_blocks_every_write);
    RUN_TEST(test_main_display_off_can_keep_on_or_blinking_bluetooth_indicator_from_41032);
    RUN_TEST(test_legacy_display_off_implicitly_turns_bluetooth_off_but_keep_on_is_gated);
    RUN_TEST(test_bluetooth_policy_requires_final_main_display_off);
    RUN_TEST(test_sparse_custom_definitions_write_used_only_commit_last_and_report_calibrated_readback);
    RUN_TEST(test_custom_write_not_yet_has_bounded_send_deadline);
    RUN_TEST(test_compact_authored_ranges_fill_live_table_and_disable_omitted_slots);
    RUN_TEST(test_exact_custom_definition_set_is_unchanged_and_sends_no_sweep_packets);
    RUN_TEST(test_null_sweep_slots_round_trip_but_cannot_substitute_for_required_band_topology);
    RUN_TEST(test_custom_commit_result_and_full_readback_are_both_required);
    RUN_TEST(test_custom_commit_accepts_reply_queued_during_send);
    RUN_TEST(test_custom_commit_rejects_reply_queued_before_send);
    RUN_TEST(test_custom_refresh_sections_accepts_reply_queued_during_send);
    RUN_TEST(test_custom_refresh_max_accepts_reply_queued_during_send);
    RUN_TEST(test_custom_refresh_definition_accepts_reply_queued_during_send);
    RUN_TEST(test_custom_refresh_sections_rejects_reply_queued_before_send);
    RUN_TEST(test_custom_refresh_max_rejects_reply_queued_before_send);
    RUN_TEST(test_custom_refresh_definition_rejects_reply_queued_before_send);
    RUN_TEST(test_custom_readback_rejects_lost_used_range_and_cross_section_calibration);
    RUN_TEST(test_custom_readback_requires_every_definition_after_request_boundary);
    RUN_TEST(test_custom_readback_accepts_first_definition_ingressed_during_send);
    RUN_TEST(test_custom_readback_ignores_changed_reply_queued_before_request);
    RUN_TEST(test_custom_readback_old_reply_processed_before_request_control);
    RUN_TEST(test_custom_readback_identical_queued_reply_control);
    RUN_TEST(test_custom_readback_accepts_queued_reply_during_send);
    RUN_TEST(test_custom_readback_retry_rejects_reply_queued_before_successful_send);
    RUN_TEST(test_custom_readback_rejects_fresh_conflicting_queue_reply);
    RUN_TEST(test_custom_snapshot_mutation_before_preflight_blocks_every_write);
    RUN_TEST(test_malformed_canonical_sweep_definition_poison_blocks_every_write);
    RUN_TEST(test_poisoned_sweep_max_before_preflight_blocks_every_write);
    RUN_TEST(test_vendor_invalid_zero_multibit_user_values_fail_preflight_at_version_boundaries);
    RUN_TEST(test_euro_bit_change_without_owned_definitions_accepts_detector_factory_reset);
    RUN_TEST(test_euro_bit_change_restores_explicit_custom_definitions_after_user_write);
    RUN_TEST(test_usa_to_euro_from_advanced_requires_explicit_non_advanced_mode_before_writes);
    RUN_TEST(test_enabling_custom_filtering_without_profile_owned_ranges_is_rejected);
    RUN_TEST(test_enabling_custom_filtering_syncs_profile_owned_compact_ranges);
    RUN_TEST(test_enabling_custom_recommits_an_exact_complete_table_before_enable);
    RUN_TEST(test_region_change_with_custom_on_uses_verified_disabled_intermediate_then_table_then_final_enable);
    RUN_TEST(test_region_change_k_only_uses_fresh_target_ka_not_source_region_ka);
    RUN_TEST(test_region_partial_ownership_fails_closed_on_incomplete_target_refresh);
    RUN_TEST(test_region_refresh_request_failures_never_reach_table_or_final_enable);
    RUN_TEST(test_region_refresh_not_yet_retries_each_request_without_failing_apply);
    RUN_TEST(test_region_refresh_not_yet_has_bounded_send_deadline);
    RUN_TEST(test_custom_readback_request_not_yet_retries_while_failed_is_terminal);
    RUN_TEST(test_region_refresh_poisoned_definition_fails_before_table_or_final_enable);
    RUN_TEST(test_region_custom_on_disconnects_never_report_success_at_any_transaction_phase);
    RUN_TEST(test_k_only_authorship_preserves_live_ka_when_compiled_table_is_unchanged);
    RUN_TEST(test_k_only_authorship_replaces_k_and_copies_live_ka_without_invention);
    RUN_TEST(test_ka_only_authorship_relocates_around_and_preserves_live_k);
    RUN_TEST(test_unowned_band_readback_must_equal_the_fresh_live_definition);
    RUN_TEST(test_no_authored_ranges_infers_no_owned_bands_and_preserves_live_table);
    RUN_TEST(test_enabling_band_while_custom_is_on_requires_profile_owned_ranges);
    RUN_TEST(test_disabling_custom_filtering_does_not_require_or_write_definitions);
    RUN_TEST(test_unrelated_display_apply_does_not_require_sweeps_when_custom_was_already_enabled);
    RUN_TEST(test_advanced_logic_in_existing_euro_mode_is_rejected_before_writes);
    RUN_TEST(test_proxy_owner_blocks_apply_without_writes_or_later_replay_and_detach_allows_fresh_apply);
    RUN_TEST(test_reconnect_preserves_knob_choice_but_explicit_profile_still_sets_volume);
    RUN_TEST(test_reconnect_rechecks_driver_volume_after_mode_verification);
    RUN_TEST(test_only_verified_profile_volume_replaces_driver_choice_during_speed_loss);
    RUN_TEST(test_knob_during_speed_mute_cancels_verified_temporary_profile);
    RUN_TEST(test_speed_volume_owner_blocks_whole_plan_before_any_detector_write);
    RUN_TEST(test_active_volume_fade_owner_blocks_whole_plan_before_writes);
    RUN_TEST(test_fade_delay_blocks_apply_before_any_detector_write);
    RUN_TEST(test_alert_clearing_before_fade_delay_releases_apply_without_restore);
    RUN_TEST(test_apply_without_fade_baseline_restores_applied_pair_after_later_alert);
    RUN_TEST(test_successful_fade_restore_releases_apply_while_failed_restore_stays_blocked);
    RUN_TEST(test_volume_owner_race_is_rechecked_immediately_before_volume_write);
    RUN_TEST(test_volume_verification_lease_defers_competing_owner_until_transaction_finishes);
    RUN_TEST(test_session_change_cancels_operation_and_blocks_remaining_components);
    RUN_TEST(test_new_session_snapshot_terminates_old_operation_without_erasing_new_capture);
    RUN_TEST(test_disconnect_after_user_verification_reports_partial_and_blocks_later_writes);
    RUN_TEST(test_stale_snapshot_and_one_shot_reuse_fail_before_writes);
    RUN_TEST(test_queued_before_request_user_evidence_cannot_verify_after_late_processing);
    RUN_TEST(test_queued_before_command_display_and_mode_evidence_cannot_verify);
    RUN_TEST(test_queued_before_request_volume_evidence_cannot_verify_after_late_processing);
    RUN_TEST(test_ingress_sequence_wrap_skips_zero_and_accepts_only_the_later_response);
    RUN_TEST(test_terminal_session_recheck_prevents_success_and_generation_qualifies_edge);
    RUN_TEST(test_user_reply_ingressed_during_send_verifies_after_queued_parsing);
    RUN_TEST(test_volume_reply_ingressed_during_send_verifies_after_queued_parsing);
    RUN_TEST(test_unsolicited_display_and_mode_ingressed_during_write_cannot_verify_the_operation);
    RUN_TEST(test_phone_handoff_between_snapshot_and_queue_invalidates_capture);
    RUN_TEST(test_phone_handoff_after_preflight_blocks_stale_plan_even_after_detach);
    RUN_TEST(test_phone_handoff_during_readback_cannot_verify_matching_display);
    RUN_TEST(test_expired_deferred_commands_are_never_dispatched_when_transport_recovers);
    RUN_TEST(test_basic_apply_phases_retry_temporary_deferral_and_complete);
    RUN_TEST(test_basic_apply_phases_bound_persistent_deferral_and_release_ownership);
    RUN_TEST(test_basic_apply_phases_do_not_retry_hard_failures);
    RUN_TEST(test_basic_read_retries_resample_ingress_and_accept_in_send_replies);
    RUN_TEST(test_in_flight_basic_apply_waits_for_ack_before_advancing);
    RUN_TEST(test_in_flight_focused_reads_keep_replies_parsed_before_ack);
    RUN_TEST(test_in_flight_focused_reads_reject_pre_worker_response);
    RUN_TEST(test_in_flight_apply_cancel_retires_owned_command);
    RUN_TEST(test_in_flight_custom_commit_and_readback_keep_early_replies);
    RUN_TEST(test_in_flight_region_refresh_keeps_each_early_capture);
    RUN_TEST(test_later_send_deferral_timeout_preserves_earlier_verified_component);
    RUN_TEST(test_unsent_apply_volume_never_becomes_later_speed_restore_baseline);
    RUN_TEST(test_speed_activation_waits_for_deferred_apply_and_uses_its_final_baseline);
    RUN_TEST(test_speed_activation_cleared_during_apply_readback_leaves_no_restore);
    RUN_TEST(test_write_and_read_failures_are_distinct_and_never_applied);
    RUN_TEST(test_display_mode_and_volume_transport_failures_are_distinct_and_release_volume_lease);
    RUN_TEST(test_queue_failures_preserve_durable_admission_taxonomy);
    return UNITY_END();
}
