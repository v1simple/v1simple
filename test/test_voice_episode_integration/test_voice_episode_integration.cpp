// Real BLE queue -> parser -> voice coordinator -> worker admission.
// Hardware transport, settings and playback acceptance are substitutes.
#include <unity.h>

#include <initializer_list>
#include <vector>

#include "../mocks/Arduino.h"
#include "../mocks/ble_client.h"
#include "../mocks/settings.h"
#include "../mocks/modules/power/power_module.h"

SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

// Include the real parser before any module can select its test double.
#include "../../src/packet_parser.h"
#include "../../src/packet_parser.cpp"
#include "../../src/packet_parser_alerts.cpp"
#include "../../src/modules/quiet/quiet_coordinator_module.cpp"
#include "../../src/modules/voice/voice_module.cpp"
#include "../../src/modules/voice/voice_playback_coordinator.cpp"
#include "../support/voice_observation_fixture.h"

class DisplayPreviewModule {
  public:
    bool isRunning() const { return false; }
    void cancel() {}
};
#include "../../src/modules/ble/ble_queue_module.cpp"

namespace {
AudioPlaybackResult playbackResult = AudioPlaybackResult::Accepted;
AudioPlaybackReceipt::State playbackState = AudioPlaybackReceipt::State::Started;
AudioPlaybackReceipt* activeReceipt = nullptr;
std::vector<uint16_t> attemptedFrequencies;
std::vector<AlertBand> attemptedBands;
unsigned escalationAttempts = 0;
unsigned directionAttempts = 0;
bool expectDirection = false;

struct VoiceRuntime {
    BleQueueModule queue;
    PacketParser parser;
    V1BLEClient ble;
    DisplayPreviewModule preview;
    PowerModule power;
    SettingsManager settings;
    VoiceModule voice;
    VoicePlaybackCoordinator coordinator{voice, parser, ble};
    uint32_t ingressSequence = 0;
    uint32_t generation = 9;

    VoiceRuntime() {
        settings.settings.voiceAlertMode = VOICE_MODE_BAND_FREQ;
        voice.begin(&settings);
        coordinator.begin(parser.alertLifetime());
        TEST_ASSERT_TRUE(queue.begin(&ble, &parser, &preview, &power));
        queue.openSession(generation);
        enqueue(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 9000);
        present(9000);
    }

    ~VoiceRuntime() { queue.end(); }

    void enqueue(uint8_t id, std::initializer_list<uint8_t> payload, uint32_t nowMs) {
        const uint8_t destination = (id == PACKET_ID_ALERT_DATA || id == PACKET_ID_DISPLAY_DATA) ? 0xD8 : 0xD6;
        std::vector<uint8_t> frame{0xAA, destination, 0xEA, id, static_cast<uint8_t>(payload.size() + 1)};
        frame.insert(frame.end(), payload);
        uint8_t checksum = 0;
        for (uint8_t value : frame) checksum = static_cast<uint8_t>(checksum + value);
        frame.push_back(checksum);
        frame.push_back(0xAB);
        TEST_ASSERT_TRUE(queue.tryOnNotify(frame.data(), frame.size(), 0xB2CE, generation, nowMs, ++ingressSequence));
    }

    void closeSession() {
        queue.closeSession();
        parser.resetAlertState();
        parser.resetVolumeState();
        parser.resetModeAndDisplayState();
        ble.resetSessionSettingsCapture();
    }

    void reconnect(uint32_t nowMs) {
        mockMillis = nowMs;
        closeSession();
        parser.resetV1Version();
        queue.openSession(++generation);
        enqueue(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, nowMs + 1u);
    }

    void displayMute(uint32_t nowMs, bool muted, bool softMuted) {
        const uint8_t image = muted ? 0x32 : 0x22;
        enqueue(PACKET_ID_DISPLAY_DATA,
                {0x06, 0x06, 7, image, image, static_cast<uint8_t>(softMuted ? 0x0D : 0x0C), 0, 0x62},
                nowMs);
    }

    void alert(uint32_t nowMs, uint16_t frequency = 34700, bool secondary = false) {
        enqueue(PACKET_ID_ALERT_DATA,
                {static_cast<uint8_t>(secondary ? 0x12 : 0x11), static_cast<uint8_t>(frequency >> 8),
                 static_cast<uint8_t>(frequency), 0xAC, 0, 0x22, 0x80}, nowMs);
        if (secondary) {
            enqueue(PACKET_ID_ALERT_DATA, {0x22, 0x5E, 0x56, 0x90, 0, 0x24, 0}, nowMs);
        }
    }

    void clear(uint32_t nowMs) { enqueue(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0}, nowMs); }

    void laser(uint32_t nowMs, bool active = true) {
        enqueue(PACKET_ID_DISPLAY_DATA,
                {0x06, 0x06, 0x0F, static_cast<uint8_t>(active ? 0x21 : 0x22),
                 static_cast<uint8_t>(active ? 0x21 : 0x22), 0x04, 0, 0x50}, nowMs);
    }

    void admit(uint32_t nowMs) {
        coordinator.onParsedPresentation(fixtureVoiceObservation(parser, ble), fixtureVoiceSettings(settings.get()), nowMs);
    }

    void present(uint32_t nowMs) {
        mockMillis = nowMs;
        queue.process();
        TEST_ASSERT_TRUE(queue.consumeParsedFlag());
        admit(nowMs);
        TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
    }
};
} // namespace

AudioPlaybackResult try_play_frequency_voice(AlertBand band, uint16_t frequency, AlertDirection,
                                             VoiceAlertMode, bool, uint8_t, AudioPlaybackReceipt* receipt) {
    if (receipt && playbackResult == AudioPlaybackResult::Accepted) {
        activeReceipt = receipt;
        receipt->state.store(playbackState);
    }
    attemptedFrequencies.push_back(frequency);
    attemptedBands.push_back(band);
    return playbackResult;
}
AudioPlaybackResult try_play_direction_only(AlertDirection, uint8_t, AudioPlaybackReceipt* receipt) {
    if (receipt) receipt->state.store(AudioPlaybackReceipt::State::Started);
    TEST_ASSERT_TRUE_MESSAGE(expectDirection, "unexpected direction-only announcement");
    ++directionAttempts;
    return AudioPlaybackResult::Accepted;
}
AudioPlaybackResult try_play_threat_escalation(AlertBand band, uint16_t frequency, AlertDirection,
                                               uint8_t, uint8_t, uint8_t, uint8_t,
                                               VoiceAlertMode, bool, bool, AudioPlaybackReceipt* receipt) {
    ++escalationAttempts;
    return try_play_frequency_voice(band, frequency, AlertDirection::AHEAD, VOICE_MODE_BAND_FREQ,
                                    false, 1, receipt);
}

void setUp() {
    mockMillis = mockMicros = 0;
    playbackResult = AudioPlaybackResult::Accepted;
    playbackState = AudioPlaybackReceipt::State::Started;
    activeReceipt = nullptr;
    attemptedFrequencies.clear();
    attemptedBands.clear();
    escalationAttempts = 0;
    directionAttempts = 0;
    expectDirection = false;
    HealthCounters::reset();
}
void tearDown() {}

void test_coalesced_clear_rearms_same_frequency_once() {
    VoiceRuntime runtime;
    runtime.alert(10000);
    runtime.present(10000);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());

    runtime.clear(12000);
    runtime.alert(12100);
    runtime.present(12100); // Both transitions are parsed before presentation.
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL_UINT16(34700, attemptedFrequencies.back());
    for (uint32_t nowMs = 12200; nowMs <= 16000; nowMs += 100) {
        runtime.alert(nowMs);
        runtime.present(nowMs);
    }
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
}

void test_separately_presented_clear_also_rearms_inside_cooldown() {
    VoiceRuntime runtime;
    runtime.alert(10000);
    runtime.present(10000);
    runtime.clear(10100);
    runtime.present(10100);
    runtime.alert(10200);
    runtime.present(10200);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
}

void test_continuing_encounter_preserves_dedup_and_frequency_change_cooldown() {
    VoiceRuntime runtime;
    runtime.alert(10000);
    runtime.present(10000);
    for (uint32_t nowMs = 10100; nowMs <= 13000; nowMs += 100) {
        runtime.alert(nowMs);
        runtime.present(nowMs);
    }
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());

    runtime.alert(13100, 35500);
    runtime.present(13100);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
    runtime.alert(13200, 33800);
    runtime.present(13200);
    runtime.alert(15099, 33800);
    runtime.present(15099);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
    runtime.alert(15100, 33800);
    runtime.present(15100);
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL_UINT16(33800, attemptedFrequencies.back());
}

void test_pending_busy_retry_keeps_its_deadline_within_one_encounter() {
    VoiceRuntime runtime;
    playbackResult = AudioPlaybackResult::Busy;
    runtime.alert(10000);
    runtime.present(10000);
    playbackResult = AudioPlaybackResult::Accepted;
    runtime.alert(10099);
    runtime.present(10099);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());
    runtime.alert(10100);
    runtime.present(10100);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
    runtime.alert(14000);
    runtime.present(14000);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
}

void test_coalesced_clear_discards_old_pending_secondary_before_new_priority() {
    VoiceRuntime runtime;
    runtime.settings.settings.announceSecondaryAlerts = true;
    runtime.settings.settings.secondaryK = true;
    runtime.alert(10000, 34700, true);
    runtime.present(10000);
    playbackResult = AudioPlaybackResult::Busy;
    runtime.alert(12000, 34700, true);
    runtime.present(12000);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL_UINT16(24150, attemptedFrequencies.back());

    runtime.clear(12010);
    runtime.alert(12020, 34700, true);
    playbackResult = AudioPlaybackResult::Accepted;
    runtime.present(12020);
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL_UINT16(34700, attemptedFrequencies.back());
    runtime.alert(12120, 34700, true);
    runtime.present(12120);
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
}

void test_short_laser_during_unavailable_radar_retry_gets_its_own_attempt() {
    VoiceRuntime runtime;
    playbackResult = AudioPlaybackResult::Unavailable;
    runtime.alert(10000);
    runtime.present(10000);
    const auto episode = runtime.parser.alertLifetime();
    TEST_ASSERT_EQUAL_UINT(1, attemptedBands.size());

    playbackResult = AudioPlaybackResult::Accepted;
    runtime.alert(10100);
    runtime.present(10100);
    TEST_ASSERT_EQUAL_UINT(1, attemptedBands.size()); // Same radar retains retry backoff.
    runtime.laser(10200);
    runtime.present(10200);
    TEST_ASSERT_EQUAL_UINT32(episode, runtime.parser.alertLifetime());
    TEST_ASSERT_EQUAL_UINT(2, attemptedBands.size());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(AlertBand::LASER), static_cast<int>(attemptedBands.back()));
    runtime.laser(10300);
    runtime.present(10300);
    runtime.laser(10400, false);
    runtime.present(10400);
    TEST_ASSERT_EQUAL_UINT(2, attemptedBands.size());
}

void test_new_encounter_does_not_inherit_unavailable_audio_retry_delay() {
    VoiceRuntime runtime;
    playbackResult = AudioPlaybackResult::Unavailable;
    runtime.alert(10000);
    runtime.present(10000);
    runtime.clear(10100);
    runtime.alert(10200);
    playbackResult = AudioPlaybackResult::Accepted;
    runtime.present(10200);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
    runtime.alert(11000);
    runtime.present(11000);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
}

static void startSecondaryEncounter(VoiceRuntime& runtime) {
    runtime.settings.settings.announceSecondaryAlerts = true;
    runtime.settings.settings.secondaryK = true;
    runtime.alert(10000, 34700, true);
    runtime.present(10000);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());
}

void test_busy_secondary_yields_to_short_laser_before_its_retry_deadline() {
    VoiceRuntime runtime;
    startSecondaryEncounter(runtime);
    playbackResult = AudioPlaybackResult::Busy;
    runtime.alert(12000, 34700, true);
    runtime.present(12000);
    TEST_ASSERT_EQUAL_UINT16(24150, attemptedFrequencies.back());
    playbackResult = AudioPlaybackResult::Accepted;
    runtime.laser(12010);
    runtime.present(12010);
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL(AlertBand::LASER, attemptedBands.back());
    runtime.laser(12100, false);
    runtime.present(12100);
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
}

void test_failed_secondary_start_yields_to_current_priority_without_dedup() {
    VoiceRuntime runtime;
    startSecondaryEncounter(runtime);
    playbackState = AudioPlaybackReceipt::State::Pending;
    runtime.alert(12000, 34700, true);
    runtime.present(12000);
    TEST_ASSERT_NOT_NULL(activeReceipt);
    runtime.laser(12010);
    runtime.present(12010);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size()); // The worker still owns its job.
    activeReceipt->state.store(AudioPlaybackReceipt::State::FailedBeforeStart);
    playbackState = AudioPlaybackReceipt::State::Started;
    runtime.laser(12020);
    runtime.present(12020);
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL(AlertBand::LASER, attemptedBands.back());
    runtime.laser(12100);
    runtime.present(12100);
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
}

void test_started_secondary_keeps_normal_cooldown_and_is_not_replayed() {
    VoiceRuntime runtime;
    startSecondaryEncounter(runtime);
    runtime.alert(12000, 34700, true);
    runtime.present(12000);
    runtime.laser(12010);
    runtime.present(12010);
    runtime.laser(13999);
    runtime.present(13999);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
    runtime.laser(14000);
    runtime.present(14000);
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL(AlertBand::LASER, attemptedBands.back());
}

void test_pending_escalation_cannot_extend_new_priority_cooldown() {
    VoiceRuntime runtime;
    startSecondaryEncounter(runtime);
    runtime.alert(12000, 34700, true);
    runtime.present(12000); // Secondary is heard normally.
    runtime.voice.testUpdateAlertHistory(BAND_K, 24150, 2, 12100);
    runtime.voice.testUpdateAlertHistory(BAND_K, 24150, 5, 12200);
    playbackResult = AudioPlaybackResult::Busy;
    // Complete table with a now-strong K secondary.
    runtime.enqueue(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80}, 12800);
    runtime.enqueue(PACKET_ID_ALERT_DATA, {0x22, 0x5E, 0x56, 0xC4, 0, 0x24, 0}, 12800);
    runtime.present(12800);
    TEST_ASSERT_EQUAL_UINT(1, escalationAttempts);
    playbackResult = AudioPlaybackResult::Accepted;
    for (uint32_t now : {12810u, 12900u, 13999u}) {
        runtime.laser(now);
        runtime.present(now);
    }
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL_UINT(1, escalationAttempts);
    runtime.laser(14000);
    runtime.present(14000);
    TEST_ASSERT_EQUAL_UINT(4, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL(AlertBand::LASER, attemptedBands.back());
}

void test_priority_replacing_pending_secondary_still_honors_suppression() {
    VoiceRuntime runtime;
    startSecondaryEncounter(runtime);
    playbackResult = AudioPlaybackResult::Busy;
    runtime.alert(12000, 34700, true);
    runtime.present(12000);
    playbackResult = AudioPlaybackResult::Accepted;
    runtime.ble.setProxyConnected(true);
    runtime.laser(12010);
    runtime.present(12010);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
    runtime.ble.setProxyConnected(false);
    runtime.laser(12020);
    runtime.present(12020);
    TEST_ASSERT_EQUAL_UINT(3, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL(AlertBand::LASER, attemptedBands.back());
}

void test_completed_radar_and_laser_episodes_never_submit_obsolete_speech() {
    VoiceRuntime runtime;
    runtime.alert(10000, 34700, true);
    runtime.clear(10100);
    runtime.present(11500);
    TEST_ASSERT_FALSE(runtime.parser.hasAlerts());
    TEST_ASSERT_EQUAL_UINT(0, attemptedFrequencies.size());
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x49, 0, 0xFF, 0x21, 0, 0x0C, 0, 0x62}, 12000);
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x3F, 0, 0, 0, 0, 0x0C, 0, 0x62}, 12100);
    runtime.present(12100);
    TEST_ASSERT_FALSE(runtime.parser.hasAlerts());
    TEST_ASSERT_EQUAL_UINT(0, attemptedFrequencies.size());
    runtime.alert(12200, 35500);
    runtime.present(12200);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL_UINT16(35500, attemptedFrequencies.back());
}

static void seedMutedSession(VoiceRuntime& runtime) {
    runtime.displayMute(10000, true, true);
    runtime.displayMute(10100, true, true);
    runtime.present(10100);
    TEST_ASSERT_TRUE(runtime.parser.getDisplayState().muted);
    TEST_ASSERT_TRUE(runtime.parser.getDisplayState().softMuted);
}

void test_reconnect_short_alert_is_announced_before_fresh_display_data() {
    VoiceRuntime runtime;
    seedMutedSession(runtime);
    runtime.reconnect(11000);
    runtime.alert(11002);
    runtime.present(11002);
    TEST_ASSERT_TRUE(runtime.parser.hasAlerts());
    TEST_ASSERT_FALSE(runtime.parser.getDisplayState().muted);
    TEST_ASSERT_FALSE(runtime.parser.getDisplayState().softMuted);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL_UINT16(34700, attemptedFrequencies.back());

    runtime.clear(11100);
    runtime.present(11100);
    runtime.displayMute(11300, false, false);
    runtime.present(11300);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());
}

void test_reconnect_requires_two_new_frames_to_confirm_display_mute() {
    VoiceRuntime runtime;
    seedMutedSession(runtime);
    runtime.reconnect(11000);
    runtime.displayMute(11002, true, false);
    runtime.alert(11002);
    runtime.present(11002);
    TEST_ASSERT_FALSE(runtime.parser.getDisplayState().muted);
    TEST_ASSERT_FALSE(runtime.parser.getDisplayState().softMuted);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());

    runtime.displayMute(11100, true, false);
    runtime.present(11100);
    TEST_ASSERT_TRUE(runtime.parser.getDisplayState().muted);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());
}

void test_reconnect_fresh_soft_mute_still_suppresses_until_unmuted() {
    VoiceRuntime runtime;
    seedMutedSession(runtime);
    runtime.reconnect(11000);
    runtime.displayMute(11002, false, true);
    runtime.alert(11002);
    runtime.present(11002);
    TEST_ASSERT_TRUE(runtime.parser.getDisplayState().softMuted);
    TEST_ASSERT_EQUAL_UINT(0, attemptedFrequencies.size());

    runtime.displayMute(11300, false, false);
    runtime.present(11300);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());
}

void test_table_clear_within_session_preserves_display_mute_authority() {
    VoiceRuntime runtime;
    seedMutedSession(runtime);
    runtime.alert(10200);
    runtime.present(10200);
    runtime.clear(10300);
    runtime.present(10300);
    runtime.alert(10400);
    runtime.present(10400);
    TEST_ASSERT_TRUE(runtime.parser.getDisplayState().muted);
    TEST_ASSERT_TRUE(runtime.parser.getDisplayState().softMuted);
    TEST_ASSERT_EQUAL_UINT(0, attemptedFrequencies.size());
}

static void checkPendingKaRetirement(bool laser) {
    VoiceRuntime runtime;
    playbackState = AudioPlaybackReceipt::State::Pending;
    runtime.alert(10000, 34700);
    runtime.present(10000);
    TEST_ASSERT_NOT_NULL(activeReceipt);
    TEST_ASSERT_EQUAL_UINT16(34700, attemptedFrequencies.back());
    auto* prior = activeReceipt;
    const auto episode = runtime.parser.alertLifetime();
    if (laser) {
        runtime.laser(10012);
        runtime.present(10012);
        runtime.clear(10025); // Radar table disappears while display laser remains.
    } else {
        runtime.alert(10025, 35500);
    }
    runtime.present(10025);
    TEST_ASSERT_EQUAL_UINT32(episode, runtime.parser.alertLifetime());
    TEST_ASSERT_FALSE(prior->tryStart());
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::CancelRequested, prior->state.load());
    TEST_ASSERT_EQUAL_UINT(1, attemptedBands.size()); // Worker still owns the receipt.

    prior->state.store(AudioPlaybackReceipt::State::CancelledBeforeStart);
    playbackState = AudioPlaybackReceipt::State::Started;
    if (laser) runtime.laser(10040);
    else runtime.alert(10040, 35500);
    runtime.present(10040);
    TEST_ASSERT_EQUAL_UINT(2, attemptedBands.size());
    TEST_ASSERT_EQUAL(laser ? AlertBand::LASER : AlertBand::KA, attemptedBands.back());
    if (!laser) TEST_ASSERT_EQUAL_UINT16(35500, attemptedFrequencies.back());
}

void test_pending_ka_is_retired_when_only_laser_remains() { checkPendingKaRetirement(true); }
void test_pending_ka_is_retired_when_frequency_is_replaced() { checkPendingKaRetirement(false); }

void test_unstarted_speech_is_discarded_when_its_encounter_ends() {
    enum class End { Clear, Replaced, SessionClosed };
    for (const End end : {End::Clear, End::Replaced, End::SessionClosed}) {
        setUp();
        VoiceRuntime runtime;
        playbackState = AudioPlaybackReceipt::State::Pending;
        runtime.alert(10000);
        runtime.present(10000);
        TEST_ASSERT_NOT_NULL(activeReceipt);
        runtime.coordinator.servicePendingCancellation();
        TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Pending, activeReceipt->state.load());
        if (end == End::SessionClosed) {
            runtime.closeSession();
        } else {
            runtime.clear(10020);
            if (end == End::Replaced) runtime.alert(10021, 35500);
            mockMillis = 10021;
            runtime.queue.process();
        }
        // The policy pass runs even when no frame is presented.
        runtime.coordinator.servicePendingCancellation();
        TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::CancelRequested, activeReceipt->state.load());
        TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());
    }
}

void test_ongoing_or_started_speech_is_not_discarded() {
    for (const bool started : {false, true}) {
        setUp();
        VoiceRuntime runtime;
        playbackState = started ? AudioPlaybackReceipt::State::Started : AudioPlaybackReceipt::State::Pending;
        runtime.alert(10000);
        runtime.present(10000);
        if (started) runtime.clear(10020);
        else runtime.alert(10020); // Same encounter, next table.
        runtime.present(10020);
        runtime.coordinator.servicePendingCancellation();
        TEST_ASSERT_EQUAL(playbackState, activeReceipt->state.load());
    }
}

static void turnWhileMuted(VoiceRuntime& runtime) {
    runtime.enqueue(PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0x8C, 0, 0x24, 0x80}, 10000);
    runtime.present(10000);
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {6, 6, 3, 0x34, 0x34, 0x8D, 0xD8, 0x60}, 13000);
    runtime.present(13000);
    runtime.enqueue(PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0xA9, 0, 0x44, 0x80}, 15000);
    runtime.present(15000);
    TEST_ASSERT_EQUAL_UINT(1, attemptedFrequencies.size());
}

void test_unmute_between_rows_does_not_spend_priority_cooldown_on_old_direction() {
    VoiceRuntime runtime;
    turnWhileMuted(runtime);
    runtime.enqueue(PACKET_ID_ALERT_DATA, {0x12, 0x5E, 0x56, 0xA9, 0, 0x44, 0}, 18000);
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x5B, 0x5B, 15, 0xC6, 0x44, 0x8C, 0xC8, 0x60}, 18001);
    runtime.present(18001);
    runtime.enqueue(PACKET_ID_ALERT_DATA, {0x22, 0x87, 0x8C, 0, 0xA1, 0x82, 0x80}, 18078);
    runtime.present(18078);
    TEST_ASSERT_EQUAL_UINT(2, attemptedFrequencies.size());
    TEST_ASSERT_EQUAL_UINT16(34700, attemptedFrequencies.back());
}

void test_unmute_preserves_direction_if_next_table_confirms_it() {
    VoiceRuntime runtime;
    turnWhileMuted(runtime);
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {6, 6, 31, 0x44, 0x44, 0x8C, 0xC8, 0x60}, 18000);
    runtime.present(18000);
    expectDirection = true;
    runtime.enqueue(PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0xA9, 0, 0x44, 0x80}, 18075);
    runtime.present(18075);
    TEST_ASSERT_EQUAL_UINT(1, directionAttempts);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_pending_ka_is_retired_when_only_laser_remains);
    RUN_TEST(test_pending_ka_is_retired_when_frequency_is_replaced);
    RUN_TEST(test_unmute_between_rows_does_not_spend_priority_cooldown_on_old_direction);
    RUN_TEST(test_unmute_preserves_direction_if_next_table_confirms_it);
    RUN_TEST(test_completed_radar_and_laser_episodes_never_submit_obsolete_speech);
    RUN_TEST(test_unstarted_speech_is_discarded_when_its_encounter_ends);
    RUN_TEST(test_ongoing_or_started_speech_is_not_discarded);
    RUN_TEST(test_reconnect_short_alert_is_announced_before_fresh_display_data);
    RUN_TEST(test_reconnect_requires_two_new_frames_to_confirm_display_mute);
    RUN_TEST(test_reconnect_fresh_soft_mute_still_suppresses_until_unmuted);
    RUN_TEST(test_table_clear_within_session_preserves_display_mute_authority);
    RUN_TEST(test_coalesced_clear_rearms_same_frequency_once);
    RUN_TEST(test_separately_presented_clear_also_rearms_inside_cooldown);
    RUN_TEST(test_continuing_encounter_preserves_dedup_and_frequency_change_cooldown);
    RUN_TEST(test_pending_busy_retry_keeps_its_deadline_within_one_encounter);
    RUN_TEST(test_coalesced_clear_discards_old_pending_secondary_before_new_priority);
    RUN_TEST(test_short_laser_during_unavailable_radar_retry_gets_its_own_attempt);
    RUN_TEST(test_new_encounter_does_not_inherit_unavailable_audio_retry_delay);
    RUN_TEST(test_busy_secondary_yields_to_short_laser_before_its_retry_deadline);
    RUN_TEST(test_failed_secondary_start_yields_to_current_priority_without_dedup);
    RUN_TEST(test_started_secondary_keeps_normal_cooldown_and_is_not_replayed);
    RUN_TEST(test_pending_escalation_cannot_extend_new_priority_cooldown);
    RUN_TEST(test_priority_replacing_pending_secondary_still_honors_suppression);
    return UNITY_END();
}
