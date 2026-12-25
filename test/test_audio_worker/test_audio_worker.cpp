#include "../support/audio_worker_harness.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

// Independent G.711 expansion and literal phrase expectations. Do not use the
// production lookup table or its chosen filenames to generate this oracle.
static int16_t referenceMulaw(uint8_t encoded) {
    const uint8_t value = static_cast<uint8_t>(~encoded);
    const int magnitude = ((value & 0x0f) * 8 + 132) << ((value >> 4) & 7);
    return static_cast<int16_t>((value & 0x80) ? 132 - magnitude : magnitude - 132);
}

static std::vector<int16_t> referencePhrase(std::initializer_list<const char*> clips) {
    TEST_ASSERT_EQUAL_INT16(-32124, referenceMulaw(0));
    TEST_ASSERT_EQUAL_INT16(32124, referenceMulaw(128));
    TEST_ASSERT_EQUAL_INT16(0, referenceMulaw(127));
    TEST_ASSERT_EQUAL_INT16(0, referenceMulaw(255));
    std::vector<int16_t> expected;
    for (const char* clip : clips) {
        const auto path = std::filesystem::path(PROJECT_DIR) / "tools/freq_audio/mulaw" / clip;
        std::ifstream input(path, std::ios::binary);
        TEST_ASSERT_TRUE_MESSAGE(input.good(), clip);
        const std::vector<char> bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        TEST_ASSERT_FALSE_MESSAGE(bytes.empty(), clip);
        for (const char byte : bytes) {
            const int16_t sample = referenceMulaw(static_cast<uint8_t>(byte));
            expected.push_back(sample);
            expected.push_back(sample);
        }
    }
    return expected;
}

static std::vector<int16_t> capturedPcm(bool acceptedOnly = true) {
    std::vector<int16_t> samples;
    for (const auto& write : g_mock_i2s_state.pcmWrites) {
        const size_t bytes = acceptedOnly ? write.acceptedBytes : write.submitted.size();
        TEST_ASSERT_LESS_OR_EQUAL_UINT(write.submitted.size(), bytes);
        TEST_ASSERT_EQUAL_UINT(0, bytes % (2 * sizeof(int16_t)));
        const size_t offset = samples.size();
        samples.resize(offset + bytes / sizeof(int16_t));
        if (bytes) std::memcpy(samples.data() + offset, write.submitted.data(), bytes);
    }
    return samples;
}

static void assertPhrase(const std::vector<int16_t>& expected) {
    const auto actual = capturedPcm();
    TEST_ASSERT_EQUAL_UINT(expected.size(), actual.size());
    TEST_ASSERT_EQUAL_INT16_ARRAY(expected.data(), actual.data(), expected.size());
    for (const auto& write : g_mock_i2s_state.pcmWrites) {
        TEST_ASSERT_EQUAL(ESP_OK, write.result);
        TEST_ASSERT_EQUAL_UINT(write.submitted.size(), write.acceptedBytes);
    }
}

void test_preserving_upgrade_plays_exact_stock_pcm_for_missing_ku_and_photo() {
    fs::FS legacy{audioRoot / "legacy"};
    const auto dir = audioRoot / "legacy/audio";
    std::filesystem::create_directories(dir);
    std::filesystem::copy_file(audioRoot / "audio/dir_ahead.mul", dir / "dir_ahead.mul");
    audioStorage.setLittleFS(&legacy);
    audio_init_sd(audioStorage);
    for (const auto band : {AlertBand::KU, AlertBand::PHOTO}) {
        const char* clip = band == AlertBand::KU ? "band_ku.mul" : "band_photo.mul";
        for (const bool direction : {false, true}) {
            g_mock_i2s_state.capturePcm = true;
            g_mock_i2s_state.pcmWrites.clear();
            AudioPlaybackReceipt receipt;
            TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted, try_play_frequency_voice(
                band, 0, AlertDirection::AHEAD, VOICE_MODE_BAND_ONLY, direction, 1, &receipt));
            runAcceptedJob();
            TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Started, receipt.state.load());
            assertPhrase(direction ? referencePhrase({clip, "dir_ahead.mul"}) : referencePhrase({clip}));
            TEST_ASSERT_FALSE(std::filesystem::exists(dir / clip));
        }
    }
    audioStorage.setLittleFS(&audioFiles);
    audio_init_sd(audioStorage);
}

void test_preserving_upgrade_prefers_installed_clip_and_preserves_io_failures() {
    const auto dir = audioRoot / "installed/audio";
    std::filesystem::create_directories(dir);
    std::filesystem::copy_file(audioRoot / "audio/dir_ahead.mul", dir / "band_photo.mul");
    fs::FS installed{dir.parent_path()};
    audioStorage.setLittleFS(&installed);
    audio_init_sd(audioStorage);
    auto playPhoto = [] {
        AudioPlaybackReceipt receipt;
        TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted, try_play_frequency_voice(
            AlertBand::PHOTO, 0, AlertDirection::AHEAD, VOICE_MODE_BAND_ONLY, false, 1, &receipt));
        runAcceptedJob();
        return receipt.state.load();
    };
    g_mock_i2s_state.capturePcm = true;
    // A present, distinct clip is authoritative. An I/O error must remain retryable.
    fs::mock_fail_next_read_open("/audio/band_photo.mul");
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::FailedBeforeStart, playPhoto());
    TEST_ASSERT_TRUE(g_mock_i2s_state.pcmWrites.empty());
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Started, playPhoto());
    assertPhrase(referencePhrase({"dir_ahead.mul"}));
    std::filesystem::resize_file(dir / "band_photo.mul", 0);
    g_mock_i2s_state.pcmWrites.clear();
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Unavailable, playPhoto());
    TEST_ASSERT_TRUE(g_mock_i2s_state.pcmWrites.empty());
    std::filesystem::remove_all(dir);
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::FailedBeforeStart, playPhoto());
    TEST_ASSERT_TRUE(g_mock_i2s_state.pcmWrites.empty());
    audioStorage.setLittleFS(&audioFiles);
    audio_init_sd(audioStorage);
}

static void configureFullPhrase(AudioRuntime& runtime) {
    runtime.settings.settings.voiceAlertMode = VOICE_MODE_BAND_FREQ;
    runtime.settings.settings.voiceDirectionEnabled = true;
    runtime.settings.settings.announceBogeyCount = false;
    runtime.settings.settings.announceSecondaryAlerts = false;
    g_mock_i2s_state.capturePcm = true;
}

static RenderFrame parsedV1Frame(const PacketParser& parser) {
    V1Snapshot snapshot;
    snapshot.state = parser.getDisplayState();
    snapshot.hasDisplayRadar = parser.hasDisplayRadar();
    snapshot.hasRenderablePriority = parser.getRenderablePriorityAlert(snapshot.priority);
    snapshot.alerts = parser.getAllAlerts().data();
    snapshot.alertCount = static_cast<int>(parser.getAlertCount());
    return RenderFrameComposer{}.compose(snapshot, {});
}

void test_parsed_full_phrase_emits_exact_stereo_pcm_once() {
    AudioRuntime runtime;
    configureFullPhrase(runtime);
    audio_set_volume(100);
    const auto lastClip = (audioRoot / "audio/dir_ahead.mul").string();
    g_mock_i2s_state.onWrite = [&] {
        TEST_ASSERT_EQUAL_UINT8(0xbf, lastVolumeRegister());
        // LittleFS must no longer be needed once the first sample is queued.
        fs::mock_set_read_budget_for_full_path(lastClip.c_str(), 0);
    };
    runtime.alert(34700);
    runAcceptedJob();
    const auto expected = referencePhrase({"band_ka.mul", "tens_34.mul", "digit_7.mul", "tens_00.mul", "dir_ahead.mul"});
    assertPhrase(expected);
    for (unsigned i = 0; i < 20; ++i) {
        mockMillis += 100;
        runtime.alert(34700);
    }
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    assertPhrase(expected);
}

void test_phrase_buffer_fallbacks_preserve_exact_pcm() {
    const auto bandBytes = static_cast<size_t>(std::filesystem::file_size(audioRoot / "audio/band_ka.mul"));
    const auto expected = referencePhrase({"band_ka.mul", "tens_34.mul", "digit_7.mul", "tens_00.mul", "dir_ahead.mul"});
    // Both the single-chunk allocation and a phrase that outgrows the buffer.
    for (size_t capacity : {static_cast<size_t>(AUDIO_CHUNK_SAMPLES), bandBytes}) {
        setUp();
        g_mulawBufferBytes = capacity;
        AudioRuntime runtime;
        configureFullPhrase(runtime);
        runtime.alert(34700);
        runAcceptedJob();
        assertPhrase(expected);
    }
}

void test_detector_zero_then_live_and_new_episode_preserve_exact_pcm() {
    AudioRuntime runtime;
    configureFullPhrase(runtime);
    runtime.settings.settings.muteVoiceIfVolZero = true;
    runtime.packet(PACKET_ID_RESP_ALL_VOLUME, {0, 0, 4, 0});
    runtime.alert(34700);
    TEST_ASSERT_FALSE(audio_playing.load());
    TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_TRUE(g_mock_i2s_state.pcmWrites.empty());
    mockMillis += 100;
    runtime.packet(PACKET_ID_RESP_ALL_VOLUME, {4, 0, 4, 0});
    runtime.alert(34700);
    runAcceptedJob();
    auto expected = referencePhrase({"band_ka.mul", "tens_34.mul", "digit_7.mul", "tens_00.mul", "dir_ahead.mul"});
    assertPhrase(expected);
    mockMillis += 100;
    runtime.alert(34700); // Consume the receipt before ending this episode.
    runtime.clear();
    mockMillis += 3000;
    runtime.clear();
    // Literal wire frame: one priority X10.525 alert from behind.
    runtime.packet(PACKET_ID_ALERT_DATA, {0x11, 0x29, 0x1d, 0xac, 0, 0x88, 0x80});
    runtime.present(mockMillis);
    runAcceptedJob();
    const auto next = referencePhrase({"band_x.mul", "tens_10.mul", "digit_5.mul", "tens_25.mul", "dir_behind.mul"});
    expected.insert(expected.end(), next.begin(), next.end());
    assertPhrase(expected);
    for (unsigned i = 0; i < 20; ++i) {
        mockMillis += 100;
        runtime.present(mockMillis);
    }
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    assertPhrase(expected);
}

void test_three_fresh_k_encounters_follow_detector_volume_on_one_session() {
    AudioRuntime runtime;
    configureFullPhrase(runtime);
    runtime.settings.settings.muteVoiceIfVolZero = true;
    audio_set_volume(50);
    const auto phrase = referencePhrase({"band_k.mul", "tens_24.mul", "digit_1.mul", "tens_50.mul", "dir_ahead.mul"});
    auto present = [&](const RenderFrame& frame) {
        const auto observed = makeV1VoiceObservation(frame, runtime.parser.alertLifetime(),
                                                     runtime.ble.isProxyClientConnected());
        runtime.coordinator.onParsedPresentation(observed, fixtureVoiceSettings(runtime.settings.get()), mockMillis);
    };
    unsigned expectedJobs = 0;
    for (const uint8_t mainVolume : {4, 0, 4}) {
        const uint8_t volumeByte = mainVolume << 4; // InfDisplayData carries main/muted in its last byte.
        runtime.packet(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0});
        runtime.packet(PACKET_ID_DISPLAY_DATA, {0x77, 0x77, 0, 0, 0, 0x0c, 0x04, volumeByte});
        const RenderFrame clear = parsedV1Frame(runtime.parser);
        TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, clear.primaryKind);
        TEST_ASSERT_EQUAL_UINT8(mainVolume, clear.context.mainVolume);
        present(clear);
        const auto idleEpisode = runtime.parser.alertLifetime();
        g_mock_i2s_state.pcmWrites.clear();
        if (mainVolume) ++expectedJobs;

        for (unsigned sample = 0; sample < 28; ++sample) {
            mockMillis += 333;
            // One priority K 24.150 GHz alert, six bars, ahead; neither mute flag is set.
            runtime.packet(PACKET_ID_ALERT_DATA, {0x11, 0x5e, 0x56, 0xb3, 0, 0x24, 0x80});
            runtime.packet(PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 0x3f, 0x24, 0x24, 0x0c, 0x04, volumeByte});
            const RenderFrame frame = parsedV1Frame(runtime.parser);
            TEST_ASSERT_EQUAL_UINT32(idleEpisode + 1, runtime.parser.alertLifetime());
            TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_LIVE, frame.primaryKind);
            TEST_ASSERT_EQUAL(BAND_K, frame.v1Priority.band);
            TEST_ASSERT_EQUAL_UINT16(24150, frame.v1Priority.frequency);
            TEST_ASSERT_EQUAL_UINT8(mainVolume, frame.context.mainVolume);
            TEST_ASSERT_FALSE(frame.context.muted);
            TEST_ASSERT_FALSE(frame.context.softMuted);
            present(frame);
            TEST_ASSERT_EQUAL_UINT(expectedJobs, g_mock_task_notify_state.giveCalls);
            if (audio_playing.load()) runAcceptedJob();
        }
        if (mainVolume) assertPhrase(phrase);
        else TEST_ASSERT_TRUE(g_mock_i2s_state.pcmWrites.empty());
    }
}

void test_local_speaker_zero_keeps_pcm_and_applies_codec_mute_at_every_write() {
    AudioRuntime runtime;
    configureFullPhrase(runtime);
    audio_set_volume(0);
    g_mock_i2s_state.onWrite = [] { TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister()); };
    runtime.alert(34700);
    runAcceptedJob();
    const auto expected = referencePhrase({"band_ka.mul", "tens_34.mul", "digit_7.mul", "tens_00.mul", "dir_ahead.mul"});
    assertPhrase(expected);
    // Codec mute, not zero PCM, is the local speaker's hardware contract.
    TEST_ASSERT_TRUE(std::any_of(expected.begin(), expected.end(), [](int16_t sample) { return sample != 0; }));
}

void test_volume_preview_emits_only_ka_ahead_pcm() {
    g_mock_i2s_state.capturePcm = true;
    play_test_voice();
    runAcceptedJob();
    assertPhrase(referencePhrase({"band_ka.mul", "dir_ahead.mul"}));
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_failed_pcm_write_preserves_exact_submitted_prefix_without_retry() {
    AudioRuntime runtime;
    configureFullPhrase(runtime);
    runtime.alert(34700);
    g_mock_i2s_state.writeResults = {ESP_OK, ESP_ERR_TIMEOUT};
    runAcceptedJob();
    const auto expected = referencePhrase({"band_ka.mul", "tens_34.mul", "digit_7.mul", "tens_00.mul", "dir_ahead.mul"});
    TEST_ASSERT_EQUAL_UINT(2, g_mock_i2s_state.pcmWrites.size());
    const auto submitted = capturedPcm(false);
    const auto accepted = capturedPcm();
    TEST_ASSERT_GREATER_THAN_UINT(0, accepted.size());
    TEST_ASSERT_LESS_THAN_UINT(submitted.size(), accepted.size());
    TEST_ASSERT_LESS_THAN_UINT(expected.size(), submitted.size());
    TEST_ASSERT_EQUAL_INT16_ARRAY(expected.data(), submitted.data(), submitted.size());
    TEST_ASSERT_EQUAL_INT16_ARRAY(expected.data(), accepted.data(), accepted.size());
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, g_mock_i2s_state.pcmWrites[1].result);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.pcmWrites[1].acceptedBytes);
    for (unsigned i = 0; i < 20; ++i) {
        mockMillis += 100;
        runtime.alert(34700);
    }
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_UINT(2, g_mock_i2s_state.pcmWrites.size());
}

void test_failed_mute_is_applied_before_first_pcm_without_another_user_request() {
    mock_queue_semaphore_take_result(pdFALSE);
    audio_set_volume(0);
    TEST_ASSERT_EQUAL_INT(75, applied_volume_percent.load());
    g_mock_i2s_state.onWrite = [] { TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister()); };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_INT(0, applied_volume_percent.load());
}

void test_failed_volume_raise_is_applied_before_playback() {
    audio_set_volume(0);
    tca9554Wire.queueEndTransmission(4); // A write failure, not just mutex contention.
    audio_set_volume(100);
    TEST_ASSERT_EQUAL_INT(-1, applied_volume_percent.load());
    g_mock_i2s_state.onWrite = [] { TEST_ASSERT_EQUAL_UINT8(0xBF, lastVolumeRegister()); };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_INT(100, applied_volume_percent.load());
}

void test_periodic_service_retries_failed_volume_without_an_alert() {
    mock_queue_semaphore_take_result(pdFALSE);
    audio_set_volume(0);
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_INT(0, applied_volume_percent.load());
    TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister());
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
}

void test_uncertain_raise_and_failed_remute_block_all_pcm() {
    audio_set_volume(0);
    tca9554Wire.queueEndTransmission(5);
    audio_set_volume(100);
    // Re-mute plus all three worker attempts fail to acquire the bus.
    for (unsigned i = 0; i < 4; ++i) {
        mock_queue_semaphore_take_result(pdFALSE);
    }
    audio_set_volume(0);
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister());
}

void test_timeout_after_unmute_requires_fresh_mute_before_pcm() {
    audio_set_volume(0);
    TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister());

    // Model an unmute reaching the DAC but the bus timing out before confirmation.
    // A timeout cannot tell us whether the device latched the register.
    tca9554Wire.queueEndTransmission(5);
    audio_set_volume(100);
    TEST_ASSERT_EQUAL_UINT8(0xBF, lastVolumeRegister());
    audio_set_volume(0);
    g_mock_i2s_state.onWrite = [] { TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister()); };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
}

void test_newer_mute_during_an_older_write_remains_pending() {
    bool inject = true;
    tca9554Wire.onEndTransmission = [&] {
        if (!inject)
            return;
        inject = false;
        // Model the loop publishing a new request while the worker owns I2C.
        mock_queue_semaphore_take_result(pdFALSE);
        audio_set_volume(0);
    };
    audio_set_volume(100);
    tca9554Wire.onEndTransmission = nullptr;
    TEST_ASSERT_EQUAL_INT(0, current_volume_percent.load());
    TEST_ASSERT_EQUAL_INT(100, applied_volume_percent.load());
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_INT(0, applied_volume_percent.load());
    TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister());
}

void test_failed_mid_clip_mute_is_retried_before_next_pcm_chunk() {
    g_mock_i2s_state.onWrite = [] {
        if (g_mock_i2s_state.writeCalls == 1) {
            mock_queue_semaphore_take_result(pdFALSE);
            audio_set_volume(0);
        } else {
            TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister());
        }
    };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(1, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_INT(0, applied_volume_percent.load());
}

void test_failed_mid_clip_volume_retry_stops_pcm_without_replaying_clip() {
    g_mock_i2s_state.onWrite = [] {
        mock_queue_semaphore_take_result(pdFALSE);
        audio_set_volume(0);
        mock_queue_semaphore_take_result(pdFALSE); // Worker cannot apply it either.
    };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_FALSE(amp_is_warm.load());
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    g_mock_i2s_state.onWrite = nullptr;
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_INT(0, applied_volume_percent.load());
}

void test_pending_volume_failure_exhausts_bounded_startup_without_pcm() {
    mock_queue_semaphore_take_result(pdFALSE);
    audio_set_volume(0);
    for (unsigned i = 0; i < 3; ++i)
        mock_queue_semaphore_take_result(pdFALSE);
    const auto takeCalls = g_mock_semaphore_state.takeCalls;
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(takeCalls + 3, g_mock_semaphore_state.takeCalls);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_INT(75, applied_volume_percent.load());
}

void test_one_amp_failure_recovers_the_accepted_announcement_without_duplicate() {
    SettingsManager settings;
    VoiceModule voice;
    voice.begin(&settings);
    const AlertData alert = AlertData::create(BAND_KA, DIR_FRONT, 4, 0, 34700);
    VoiceContext context;
    context.alerts = &alert;
    context.alertCount = 1;
    context.priority = &alert;
    context.mainVolume = 5;
    context.now = mockMillis;
    const auto action = voice.prepareAction(context);
    TEST_ASSERT_TRUE(action.hasAction());
    TEST_ASSERT_EQUAL(
        AudioPlaybackResult::Accepted,
        try_play_frequency_voice(action.band, action.freq, action.dir, VOICE_MODE_BAND_ONLY, false));
    voice.commitAction(action, context.now);
    mock_queue_semaphore_take_result(pdFALSE); // First amp-enable attempt.
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    for (unsigned i = 0; i < 100; ++i) {
        context.now += 100;
        TEST_ASSERT_FALSE(voice.prepareAction(context).hasAction());
    }
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_one_warm_amp_failure_recovers_without_resubmitting_job() {
    amp_is_warm = true;
    mock_queue_semaphore_take_result(pdFALSE);
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_one_codec_initialization_failure_recovers_before_pcm() {
    es8311_initialized = false;
    mock_queue_semaphore_take_result(pdFALSE);
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_TRUE(es8311_initialized.load());
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
}

void test_one_i2s_initialization_failure_recovers_before_pcm() {
    i2s_tx_chan = nullptr;
    i2s_initialized = false;
    g_mock_i2s_state.createResults.push_back(ESP_ERR_TIMEOUT);
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(2, g_mock_i2s_state.createCalls);
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
}

void test_permanent_amp_failure_releases_job_after_three_attempts() {
    for (unsigned i = 0; i < 3; ++i)
        mock_queue_semaphore_take_result(pdFALSE);
    const auto takeCalls = g_mock_semaphore_state.takeCalls;
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(takeCalls + 3, g_mock_semaphore_state.takeCalls);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    // A later independent request can still use the recovered hardware.
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
}

// Model both expander registers: output can change even if the later
// configuration write fails. A queued generic I2C failure cannot expose this.
struct AmpRegisterModel {
    uint8_t config = 0xff;
    uint8_t output = 0;
    unsigned enableFailures = 0;
    unsigned disableFailures = 0;
    bool failBeforeOutput = false;

    bool enabled() const { return !(config & 0x80) && (output & 0x80); }

    void install() {
        tca9554Wire.onEndTransmission = [this] {
            const auto& tx = tca9554Wire.transmissionHistory.back();
            if (tx.address != 0x20 || tx.data.empty()) return;
            const uint8_t reg = tx.data[0];
            if (tx.data.size() == 1) {
                tca9554Wire.queueRequestFrom(1, {reg == 3 ? config : output});
                return;
            }
            const bool enableFailure = enableFailures &&
                ((failBeforeOutput && reg == 1 && (tx.data[1] & 0x80)) ||
                 (!failBeforeOutput && reg == 3 && (output & 0x80)));
            const bool disableFailure = disableFailures && reg == 1 && !(tx.data[1] & 0x80);
            if (enableFailure || disableFailure) {
                if (enableFailure) --enableFailures;
                if (disableFailure) --disableFailures;
                tca9554Wire.queueEndTransmission(4);
                return;
            }
            if (reg == 1) output = tx.data[1];
            if (reg == 3) config = tx.data[1];
        };
    }
};
static AmpRegisterModel ampRegisters;

static void exercisePartialAmpStartup(unsigned failures, bool beforeOutput, unsigned disableFailures = 0) {
    ampRegisters = AmpRegisterModel{};
    ampRegisters.install();
    // A healthy job establishes the output configuration, then turns it off.
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_TRUE(ampRegisters.enabled());
    mockMillis += AMP_WARM_TIMEOUT_MS + 100;
    audio_process_amp_timeout();
    TEST_ASSERT_FALSE(ampRegisters.enabled());
    TEST_ASSERT_FALSE(amp_is_warm.load());

    ampRegisters.enableFailures = failures;
    ampRegisters.failBeforeOutput = beforeOutput;
    ampRegisters.disableFailures = disableFailures;
    const unsigned previousPcmWrites = g_mock_i2s_state.writeCalls;
    acceptBandJob();
    runAcceptedJob();
    if (failures >= 3) {
        TEST_ASSERT_EQUAL_UINT(previousPcmWrites, g_mock_i2s_state.writeCalls);
        if (disableFailures) {
            TEST_ASSERT_TRUE(ampRegisters.enabled());
            TEST_ASSERT_TRUE(amp_is_warm.load());
        }
    } else {
        TEST_ASSERT_GREATER_THAN_UINT(previousPcmWrites, g_mock_i2s_state.writeCalls);
    }
    for (unsigned i = 0; i < 600; ++i) {
        mockMillis += 100;
        audio_process_amp_timeout();
    }
    tca9554Wire.onEndTransmission = nullptr;
    TEST_ASSERT_FALSE_MESSAGE(ampRegisters.enabled(), "Failed startup abandoned amplifier shutdown");
    TEST_ASSERT_FALSE(amp_is_warm.load());
}

void test_partial_amp_enable_failure_shuts_down_after_startup_exhaustion() {
    exercisePartialAmpStartup(3, false);
}

void test_partial_amp_startup_cleanup_keeps_retrying_after_bus_errors() {
    exercisePartialAmpStartup(3, false, 6);
}

void test_partial_amp_enable_failure_can_recover_and_play_once() {
    exercisePartialAmpStartup(1, false);
}

void test_amp_failures_before_output_leave_hardware_off() {
    exercisePartialAmpStartup(3, true);
}

void test_missing_clip_is_not_retried_or_left_busy() {
    SDAudioTaskParams params{};
    params.numClips = 1;
    strcpy(params.filePaths[0], "/audio/missing.mul");
    TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted, start_sd_audio_task(params));
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_UINT(1, g_mock_semaphore_state.takeCalls - 1); // One amp operation after setup volume.
}

void test_maintenance_stops_pending_and_playing_pcm_and_prevents_amp_reenable() {
    for (bool playing : {false, true}) {
        setUp();
        ampRegisters = AmpRegisterModel{};
        ampRegisters.install();
        acceptBandJob();
        if (playing) {
            g_mock_i2s_state.onWrite = [] {
                TEST_ASSERT_TRUE(ampRegisters.enabled());
                audio_stop_for_maintenance();
                TEST_ASSERT_FALSE(ampRegisters.enabled());
            };
        } else {
            audio_stop_for_maintenance();
        }
        runAcceptedJob();
        TEST_ASSERT_EQUAL_UINT(playing ? 1u : 0u, g_mock_i2s_state.writeCalls);
        TEST_ASSERT_FALSE(ampRegisters.enabled());
        TEST_ASSERT_EQUAL(AudioI2cResult::Busy, set_speaker_amp(true));
        TEST_ASSERT_EQUAL(AudioPlaybackResult::Unavailable,
            try_play_frequency_voice(AlertBand::KA, 34700, AlertDirection::AHEAD, VOICE_MODE_BAND_ONLY, false));
    }
}

void test_pcm_failure_does_not_retry_an_already_started_announcement() {
    const auto before = audio_output_log();
    g_mock_i2s_state.writeResults.push_back(ESP_ERR_TIMEOUT);
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT32(before.pcmJobs + 1, audio_output_log().pcmJobs);
    TEST_ASSERT_EQUAL_UINT(1, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_FALSE(amp_is_warm.load());
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

static unsigned countAmpOutputWrites() {
    unsigned count = 0;
    for (const auto& tx : tca9554Wire.transmissionHistory) {
        if (tx.address == 0x20 && tx.data.size() == 2 && tx.data[0] == 1) ++count;
    }
    return count;
}

static bool lastAmpOutputEnabled() {
    for (auto it = tca9554Wire.transmissionHistory.rbegin(); it != tca9554Wire.transmissionHistory.rend(); ++it) {
        if (it->address == 0x20 && it->data.size() == 2 && it->data[0] == 1) return (it->data[1] & 0x80) != 0;
    }
    TEST_FAIL_MESSAGE("No amplifier output write");
    return false;
}

static void failAmpTimeout(unsigned failures) {
    mockMillis += AMP_WARM_TIMEOUT_MS;
    for (unsigned i = 0; i < failures; ++i) {
        tca9554Wire.queueEndTransmission(4); // Fail before the output register can change.
        audio_process_amp_timeout();
        mockMillis += 100;
    }
}

void test_amp_timeout_recovers_after_four_transient_errors() {
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_TRUE(lastAmpOutputEnabled());
    failAmpTimeout(4);
    const unsigned before = countAmpOutputWrites();
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_UINT(before + 1, countAmpOutputWrites());
    TEST_ASSERT_FALSE(lastAmpOutputEnabled());
    TEST_ASSERT_FALSE(amp_is_warm.load());
}

void test_amp_timeout_keeps_retry_ownership_after_five_transient_errors() {
    acceptBandJob();
    runAcceptedJob();
    failAmpTimeout(5);
    TEST_ASSERT_TRUE(amp_is_warm.load());
    TEST_ASSERT_TRUE(lastAmpOutputEnabled());
    const unsigned callsBefore = tca9554Wire.beginTransmissionCalls;
    for (unsigned i = 0; i < 9; ++i) {
        audio_process_amp_timeout();
        mockMillis += 100;
    }
    TEST_ASSERT_EQUAL_UINT(callsBefore, tca9554Wire.beginTransmissionCalls);
    audio_process_amp_timeout(); // Recovery at the bounded, slower retry cadence.
    TEST_ASSERT_FALSE(lastAmpOutputEnabled());
    TEST_ASSERT_FALSE(amp_is_warm.load());
    const unsigned writesAfterRecovery = countAmpOutputWrites();
    mockMillis += 10000;
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_UINT(writesAfterRecovery, countAmpOutputWrites());
}

void test_amp_timeout_persistent_failure_remains_pending_without_busy_retry() {
    acceptBandJob();
    runAcceptedJob();
    failAmpTimeout(5);
    const unsigned callsBefore = tca9554Wire.beginTransmissionCalls;
    for (unsigned i = 0; i < 20; ++i) {
        // Only the two due retries should consume these failures.
        if (i == 9 || i == 19) tca9554Wire.queueEndTransmission(4);
        audio_process_amp_timeout();
        mockMillis += 100;
    }
    TEST_ASSERT_EQUAL_UINT(callsBefore + 2, tca9554Wire.beginTransmissionCalls);
    TEST_ASSERT_TRUE(amp_is_warm.load());
    TEST_ASSERT_TRUE(lastAmpOutputEnabled());
    mockMillis += 1000;
    audio_process_amp_timeout();
    TEST_ASSERT_FALSE(lastAmpOutputEnabled());
}

void test_amp_abort_failure_hands_shutdown_to_periodic_retry() {
    g_mock_i2s_state.writeResults.push_back(ESP_ERR_TIMEOUT);
    g_mock_i2s_state.onWrite = [] { tca9554Wire.queueEndTransmission(4); };
    acceptBandJob();
    runAcceptedJob();
    g_mock_i2s_state.onWrite = nullptr;
    TEST_ASSERT_EQUAL_UINT(1, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_TRUE(lastAmpOutputEnabled());
    TEST_ASSERT_TRUE(amp_is_warm.load());
    // The aborted worker must hand off immediately, without another warm period.
    for (unsigned i = 0; i < 4; ++i) {
        mockMillis += 100;
        tca9554Wire.queueEndTransmission(4);
        audio_process_amp_timeout();
    }
    mockMillis += 1000;
    audio_process_amp_timeout();
    TEST_ASSERT_FALSE(lastAmpOutputEnabled());
    TEST_ASSERT_FALSE(amp_is_warm.load());
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_new_playback_resets_shutdown_backoff_and_owns_new_warm_period() {
    acceptBandJob();
    runAcceptedJob();
    failAmpTimeout(5);
    acceptBandJob();
    runAcceptedJob();
    const unsigned writesBefore = countAmpOutputWrites();
    mockMillis += 1000;
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_UINT(writesBefore, countAmpOutputWrites());
    TEST_ASSERT_TRUE(lastAmpOutputEnabled());
    mockMillis += 2000;
    tca9554Wire.queueEndTransmission(4);
    audio_process_amp_timeout();
    mockMillis += 100;
    audio_process_amp_timeout(); // New playback restarts the fast retry allowance.
    TEST_ASSERT_FALSE(lastAmpOutputEnabled());
}

void test_shutdown_retry_handles_clock_wrap_and_bus_contention() {
    mockMillis = ULONG_MAX - AMP_WARM_TIMEOUT_MS - 450;
    acceptBandJob();
    runAcceptedJob();
    failAmpTimeout(5);
    mockMillis += 1000;
    mock_queue_semaphore_take_result(pdFALSE);
    const unsigned callsBefore = tca9554Wire.beginTransmissionCalls;
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_UINT(callsBefore, tca9554Wire.beginTransmissionCalls);
    TEST_ASSERT_TRUE(amp_is_warm.load());
    TEST_ASSERT_TRUE(lastAmpOutputEnabled());
    mockMillis += 1000;
    audio_process_amp_timeout();
    TEST_ASSERT_FALSE(lastAmpOutputEnabled());
    TEST_ASSERT_FALSE(amp_is_warm.load());
}

void test_idle_service_does_not_disable_amp_while_worker_owns_playback() {
    acceptBandJob();
    runAcceptedJob();
    failAmpTimeout(5);
    acceptBandJob(); // The next worker already owns the audio path.
    const unsigned writesBefore = countAmpOutputWrites();
    mockMillis += 1000;
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_UINT(writesBefore, countAmpOutputWrites());
    TEST_ASSERT_TRUE(lastAmpOutputEnabled());
    runAcceptedJob();
    mockMillis += AMP_WARM_TIMEOUT_MS;
    audio_process_amp_timeout();
    TEST_ASSERT_FALSE(lastAmpOutputEnabled());
}


void test_directory_discovery_failure_recovers_current_episode_without_duplicate_voice() {
    fs::mock_fail_next_read_open("/audio");
    audio_init_sd(audioStorage);
    AudioRuntime runtime;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
    // A second fault waits for the due retry instead of being consumed by fast admissions.
    fs::mock_fail_next_read_open("/audio");
    for (unsigned i = 0; i < 99; ++i) {
        mockMillis += 10;
        runtime.alert();
        audio_process_amp_timeout();
    }
    TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
    mockMillis += 10;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
    mockMillis += 1000;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_TRUE(audio_playing.load());
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    for (unsigned i = 0; i < 60; ++i) {
        mockMillis += 100;
        runtime.alert();
        audio_process_amp_timeout();
    }
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_discovery_recovery_does_not_announce_an_ended_or_replaced_episode() {
    for (bool replace : {false, true}) {
        setUp();
        fs::mock_fail_next_read_open("/audio");
        audio_init_sd(audioStorage);
        AudioRuntime runtime;
        runtime.alert();
        mockMillis += 100;
        runtime.clear();
        mockMillis += 1000;
        audio_process_amp_timeout();
        runtime.clear();
        TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
        if (replace) {
            runtime.alert(35500);
            TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
            runAcceptedJob();
            mockMillis += 1000;
            runtime.alert(35500);
            TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
        }
    }
}

void test_all_voice_entry_points_recover_asset_discovery_without_boot_reinitialization() {
    const std::function<void()> playback[] = {
        [] { play_test_voice(); },
        [] { (void)try_play_frequency_voice(AlertBand::KA, 0, AlertDirection::UNKNOWN, VOICE_MODE_BAND_ONLY, false); },
        [] { (void)try_play_frequency_voice(AlertBand::KA, 34700, AlertDirection::AHEAD, VOICE_MODE_BAND_FREQ, true, 2); },
        [] { (void)try_play_frequency_voice(AlertBand::KA, 34700, AlertDirection::AHEAD, VOICE_MODE_BAND_ONLY, false); },
        [] { (void)try_play_direction_only(AlertDirection::BEHIND, 2); },
        [] { (void)try_play_threat_escalation(AlertBand::KA, 34700, AlertDirection::AHEAD, 3, 1, 1, 1); },
    };
    for (const auto& play : playback) {
        setUp();
        fs::mock_fail_next_read_open("/audio");
        audio_init_sd(audioStorage);
        play();
        TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
        mockMillis += 1000;
        play();
        TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
        play(); // Admission during the accepted job must not duplicate it.
        TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
        runAcceptedJob();
        TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    }
}

void test_idle_discovery_recovers_late_mounted_assets_and_handles_rollover() {
    mockMillis = UINT32_MAX - 500;
    audioStorage.setLittleFS(nullptr);
    audio_init_sd(audioStorage);
    play_test_voice();
    TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
    audioStorage.setLittleFS(&audioFiles);
    mockMillis = 498; // 999 ms since the failed attempt, across the 32-bit wrap.
    play_test_voice();
    TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
    mockMillis = 499;
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_PTR(&audioFiles, audioFS);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
    play_test_voice();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
}

void test_missing_asset_directory_remains_quiet_and_recovers_when_installed() {
    const auto missingRoot = audioRoot / "late-assets";
    fs::FS lateAssets{missingRoot};
    audioStorage.setLittleFS(&lateAssets);
    audio_init_sd(audioStorage);
    for (unsigned i = 0; i < 30; ++i) {
        mockMillis += 1000;
        audio_process_amp_timeout();
        play_test_voice();
    }
    TEST_ASSERT_EQUAL_UINT(0, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    std::filesystem::copy(audioRoot / "audio", missingRoot / "audio", std::filesystem::copy_options::recursive);
    mockMillis += 1000;
    audio_process_amp_timeout();
    play_test_voice();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    audioStorage.setLittleFS(&audioFiles);
    audio_init_sd(audioStorage);
    std::filesystem::remove_all(missingRoot);
}

void test_discovery_initialization_cannot_replace_filesystem_owned_by_pending_worker() {
    acceptBandJob();
    StorageManager unavailableStorage;
    audio_init_sd(unavailableStorage);
    mockMillis += 1000;
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
}

static void threeDirectionalAlerts(AudioRuntime& runtime, uint8_t secondaryStrength,
                                   uint8_t thirdDirection = 0x44) {
    runtime.packet(PACKET_ID_ALERT_DATA, {0x13, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80});
    runtime.packet(PACKET_ID_ALERT_DATA, {0x23, 0x8A, 0xAC, 0, secondaryStrength, 0x82, 0});
    runtime.packet(PACKET_ID_ALERT_DATA, {0x33, 0x5E, 0x56, 0x90, 0, thirdDirection, 0});
    runtime.present(mockMillis);
}

void test_parsed_frequency_only_escalation_plays_all_twelve_clips_once() {
    AudioRuntime runtime;
    runtime.settings.settings.voiceAlertMode = VOICE_MODE_FREQ_ONLY;
    runtime.settings.settings.voiceDirectionEnabled = true;
    runtime.settings.settings.announceBogeyCount = true;
    runtime.settings.settings.announceSecondaryAlerts = true;
    runtime.settings.settings.secondaryKa = true;
    runtime.settings.settings.secondaryK = false;
    threeDirectionalAlerts(runtime, 0x90);
    runAcceptedJob();
    mockMillis += 1600;
    threeDirectionalAlerts(runtime, 0x90);
    runAcceptedJob();
    mockMillis += 100;
    threeDirectionalAlerts(runtime, 0x90);
    mockMillis += 600;
    threeDirectionalAlerts(runtime, 0x9E);
    mockMillis += 600;
    threeDirectionalAlerts(runtime, 0x9E);
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_INT(12, g_sdAudioTaskParams.numClips);
    TEST_ASSERT_EQUAL_STRING("/audio/digit_3.mul", g_sdAudioTaskParams.filePaths[4]);
    TEST_ASSERT_EQUAL_STRING("/audio/dir_ahead.mul", g_sdAudioTaskParams.filePaths[7]);
    TEST_ASSERT_EQUAL_STRING("/audio/dir_behind.mul", g_sdAudioTaskParams.filePaths[9]);
    TEST_ASSERT_EQUAL_STRING("/audio/digit_1.mul", g_sdAudioTaskParams.filePaths[10]);
    TEST_ASSERT_EQUAL_STRING("/audio/dir_side.mul", g_sdAudioTaskParams.filePaths[11]);
    const unsigned writesBefore = g_mock_i2s_state.writeCalls;
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(writesBefore, g_mock_i2s_state.writeCalls);
    for (unsigned i = 0; i < 20; ++i) {
        mockMillis += 100;
        threeDirectionalAlerts(runtime, 0x9E);
    }
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
}

void test_unchanged_alert_recovers_after_all_worker_startup_attempts_fail() {
    AudioRuntime runtime;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    for (unsigned i = 0; i < 3; ++i)
        mock_queue_semaphore_take_result(pdFALSE);
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    mockMillis += 100;
    runtime.alert(); // Consume failed receipt, arm retry.
    mockMillis += 99;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    ++mockMillis;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    for (unsigned i = 0; i < 100; ++i) {
        mockMillis += 100;
        runtime.alert();
    }
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
}

void test_failed_startup_is_discarded_when_alert_ends() {
    AudioRuntime runtime;
    runtime.alert();
    for (unsigned i = 0; i < 3; ++i)
        mock_queue_semaphore_take_result(pdFALSE);
    runAcceptedJob();
    mockMillis += 100;
    runtime.clear();
    for (unsigned i = 0; i < 30; ++i) {
        mockMillis += 100;
        runtime.clear();
    }
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    runtime.alert(35500); // A new live episode is independently eligible.
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_NOT_NULL(strstr(g_sdAudioTaskParams.filePaths[0], "band_ka"));
    runAcceptedJob();
}

void test_failed_startup_cannot_retry_replaced_priority() {
    AudioRuntime runtime;
    runtime.settings.settings.voiceAlertMode = VOICE_MODE_BAND_FREQ;
    runtime.alert(34700);
    for (unsigned i = 0; i < 3; ++i)
        mock_queue_semaphore_take_result(pdFALSE);
    runAcceptedJob();
    mockMillis += 100;
    runtime.alert(35500);
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_NOT_NULL(strstr(g_sdAudioTaskParams.filePaths[1], "tens_35"));
    runAcceptedJob();
}

void test_partial_pcm_failure_does_not_replay_unchanged_alert() {
    AudioRuntime runtime;
    runtime.alert();
    g_mock_i2s_state.writeResults.push_back(ESP_OK);
    g_mock_i2s_state.writeResults.push_back(ESP_ERR_TIMEOUT);
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(2, g_mock_i2s_state.writeCalls);
    for (unsigned i = 0; i < 100; ++i) {
        mockMillis += 100;
        runtime.alert();
    }
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_unrelated_test_voice_cannot_overwrite_failed_alert_receipt() {
    AudioRuntime runtime;
    runtime.alert();
    for (unsigned i = 0; i < 3; ++i)
        mock_queue_semaphore_take_result(pdFALSE);
    runAcceptedJob();
    play_test_voice(); // A different caller has no receipt for this pipeline.
    runAcceptedJob();
    mockMillis += 100;
    runtime.alert();
    mockMillis += 100;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
}

void test_pending_worker_does_not_admit_duplicate_announcement() {
    AudioRuntime runtime;
    runtime.alert();
    for (unsigned i = 0; i < 10; ++i) {
        mockMillis += 100;
        runtime.alert();
    }
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    mockMillis += 100;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_late_cancelled_receipt_cannot_consume_new_episode() {
    AudioRuntime runtime;
    runtime.alert();
    mockMillis += 100;
    runtime.clear(); // Old worker has not reported anything yet.
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls); // Its alert ended first.
    mockMillis += 100;
    runtime.alert(); // Identical identity in a new encounter.
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    for (unsigned i = 0; i < 100; ++i) {
        mockMillis += 100;
        runtime.alert();
    }
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
}

void test_missing_asset_receipt_does_not_retry_forever() {
    AudioRuntime runtime;
    runtime.alert();
    fs::FS missingFiles{audioRoot / "missing"};
    audioFS = &missingFiles;
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    for (unsigned i = 0; i < 100; ++i) {
        mockMillis += 100;
        runtime.alert();
    }
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    audio_init_sd(audioStorage);
}

static void assert_asset_failure_recovers_current_alert(AudioRuntime& runtime) {
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    runtime.alert(); // Consume the failed receipt and establish the retry deadline.
    mockMillis += 99;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    ++mockMillis;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    for (unsigned i = 0; i < 100; ++i) {
        mockMillis += 100;
        runtime.alert();
    }
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
}

void test_transient_clip_open_failure_recovers_unheard_live_alert() {
    AudioRuntime runtime;
    // The default direction clip also exists. Do not play that fragment after
    // a temporary failure of the preceding band clip and consume the episode.
    runtime.alert();
    TEST_ASSERT_EQUAL_INT(2, g_sdAudioTaskParams.numClips);
    fs::mock_fail_next_read_open("/audio/band_ka.mul");
    runAcceptedJob();
    File readable = audioFiles.open("/audio/band_ka.mul", FILE_READ);
    TEST_ASSERT_TRUE(readable);
    readable.close();
    assert_asset_failure_recovers_current_alert(runtime);
}

void test_persistent_clip_open_failure_retries_only_after_current_frame_deadline() {
    AudioRuntime runtime;
    runtime.settings.settings.voiceDirectionEnabled = false;
    runtime.alert();
    const std::string path = (audioRoot / "audio/band_ka.mul").string();
    fs::mock_fail_read_opens_for_full_path(path.c_str());
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        runAcceptedJob();
        TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
        runtime.alert();
        for (unsigned tick = 0; tick < 99; ++tick) {
            ++mockMillis;
            runtime.alert();
        }
        TEST_ASSERT_EQUAL_UINT(attempt + 1, g_mock_task_notify_state.giveCalls);
        ++mockMillis;
        runtime.alert();
        TEST_ASSERT_EQUAL_UINT(attempt + 2, g_mock_task_notify_state.giveCalls);
    }
    fs::mock_fail_read_opens_for_full_path(nullptr);
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    mockMillis += 1000;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(5, g_mock_task_notify_state.giveCalls);
}

void test_zero_and_short_first_clip_reads_recover_without_consuming_voice() {
    for (const size_t availableBytes : {0u, 17u}) {
        setUp();
        AudioRuntime runtime;
        runtime.alert();
        const std::string path = (audioRoot / "audio/band_ka.mul").string();
        fs::mock_set_read_budget_for_full_path(path.c_str(), availableBytes);
        runAcceptedJob();
        fs::mock_set_read_budget_for_full_path(nullptr, 0);
        assert_asset_failure_recovers_current_alert(runtime);
    }
}

void test_unavailable_clip_metadata_remains_retryable() {
    AudioRuntime runtime;
    runtime.alert();
    const auto unavailableRoot = audioRoot / "unavailable-mount";
    fs::FS unavailableFiles{unavailableRoot};
    std::filesystem::remove(unavailableRoot);
    std::ofstream(unavailableRoot).close(); // stat reports ENOTDIR, not ENOENT.
    audioFS = &unavailableFiles;
    runAcceptedJob();
    audioFS = &audioFiles;
    std::filesystem::remove(unavailableRoot);
    assert_asset_failure_recovers_current_alert(runtime);
}

void test_clip_read_failure_after_pcm_does_not_replay_or_emit_following_clip() {
    for (const size_t trailingBytes : {0u, 17u}) {
        setUp();
        AudioRuntime runtime;
        runtime.alert();
        const std::string path = (audioRoot / "audio/band_ka.mul").string();
        fs::mock_set_read_budget_for_full_path(path.c_str(), AUDIO_CHUNK_SAMPLES + trailingBytes);
        runAcceptedJob();
        TEST_ASSERT_EQUAL_UINT(1, g_mock_i2s_state.writeCalls);
        fs::mock_set_read_budget_for_full_path(nullptr, 0);
        for (unsigned i = 0; i < 100; ++i) {
            mockMillis += 100;
            runtime.alert();
        }
        TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    }
}

void test_later_clip_open_failure_does_not_replay_started_speech() {
    AudioRuntime runtime;
    runtime.alert();
    fs::mock_fail_next_read_open("/audio/dir_ahead.mul");
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    for (unsigned i = 0; i < 100; ++i) {
        mockMillis += 100;
        runtime.alert();
    }
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_asset_failure_never_retries_an_ended_episode() {
    AudioRuntime runtime;
    runtime.alert();
    fs::mock_fail_next_read_open("/audio/band_ka.mul");
    runAcceptedJob();
    runtime.clear();
    for (unsigned i = 0; i < 30; ++i) {
        mockMillis += 100;
        runtime.clear();
    }
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    runtime.alert(35500);
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
}

void test_verified_missing_and_empty_optional_clips_preserve_playable_content() {
    File empty = audioFiles.open("/audio/empty.mul", FILE_WRITE);
    TEST_ASSERT_TRUE(empty);
    empty.close();
    SDAudioTaskParams params{};
    params.numClips = 3;
    strcpy(params.filePaths[0], "/audio/missing.mul");
    strcpy(params.filePaths[1], "/audio/empty.mul");
    strcpy(params.filePaths[2], "/audio/band_ka.mul");
    AudioPlaybackReceipt receipt;
    TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted, start_sd_audio_task(params, &receipt));
    runAcceptedJob();
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Started, receipt.state.load());
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
}

void test_empty_only_asset_job_is_terminal_without_pcm() {
    File empty = audioFiles.open("/audio/empty.mul", FILE_WRITE);
    TEST_ASSERT_TRUE(empty);
    empty.close();
    SDAudioTaskParams params{};
    params.numClips = 1;
    strcpy(params.filePaths[0], "/audio/empty.mul");
    AudioPlaybackReceipt receipt;
    TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted, start_sd_audio_task(params, &receipt));
    runAcceptedJob();
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Unavailable, receipt.state.load());
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
}

void test_clip_reads_use_independent_size_when_handle_metadata_is_unavailable() {
    const std::string path = (audioRoot / "audio/band_ka.mul").string();
    fs::mock_zero_file_size_for_full_path(path.c_str());
    AudioRuntime runtime;
    runtime.settings.settings.voiceDirectionEnabled = false;
    runtime.alert();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    mockMillis += 1000;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_unheard_direction_retries_without_repeating_full_priority() {
    AudioRuntime runtime;
    runtime.settings.settings.voiceDirectionEnabled = true;
    runtime.alert();
    runAcceptedJob();
    mockMillis += 100;
    runtime.alert();
    mockMillis += 2000;
    runtime.alert(34700, 0x80);
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_NOT_NULL(strstr(g_sdAudioTaskParams.filePaths[0], "dir_behind"));
    for (unsigned i = 0; i < 3; ++i)
        mock_queue_semaphore_take_result(pdFALSE);
    runAcceptedJob();
    mockMillis += 100;
    runtime.alert(34700, 0x80);
    mockMillis += 100;
    runtime.alert(34700, 0x80);
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_NOT_NULL(strstr(g_sdAudioTaskParams.filePaths[0], "dir_behind"));
    runAcceptedJob();
    mockMillis += 3000;
    runtime.alert(34700, 0x80);
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
}

static void checkDirectionAfterMutedCountChange(bool countChanges) {
    AudioRuntime runtime;
    runtime.settings.settings.muteVoiceIfVolZero = true;
    runtime.settings.settings.voiceDirectionEnabled = true;
    runtime.settings.settings.announceSecondaryAlerts = false;
    g_mock_i2s_state.capturePcm = true;
    const auto start = mockMillis;

    auto present = [&](uint32_t elapsed, bool hasSecondary, uint8_t volume, uint8_t direction) {
        mockMillis = start + elapsed;
        const uint8_t lamps = direction | 0x02;
        runtime.packet(PACKET_ID_ALERT_DATA, {static_cast<uint8_t>(hasSecondary ? 0x12 : 0x11),
                                              0x87, 0x8c, 0xac, 0, lamps, 0x80});
        if (hasSecondary) runtime.packet(PACKET_ID_ALERT_DATA, {0x22, 0x5e, 0x56, 0x90, 0, 0x24, 0});
        runtime.packet(PACKET_ID_DISPLAY_DATA, {0x5b, 0x5b, 0x0f, lamps, lamps, 0x0c, 0x04,
                                                static_cast<uint8_t>(volume << 4)});
        const auto frame = parsedV1Frame(runtime.parser);
        const auto observation = makeV1VoiceObservation(frame, runtime.parser.alertLifetime(), false);
        TEST_ASSERT_EQUAL_UINT8(hasSecondary ? 2 : 1, observation.count);
        TEST_ASSERT_EQUAL_UINT8(volume, observation.mainVolume);
        runtime.coordinator.onParsedPresentation(observation, fixtureVoiceSettings(runtime.settings.get()), mockMillis);
    };

    present(0, false, 4, 0x20);
    runAcceptedJob();
    assertPhrase(referencePhrase({"band_ka.mul", "dir_ahead.mul"}));
    g_mock_i2s_state.pcmWrites.clear();
    present(100, false, 4, 0x20);
    present(1000, countChanges, 0, 0x20);
    present(2950, false, 0, 0x80);
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    present(3000, false, 4, 0x80);
    if (countChanges) {
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1, g_mock_task_notify_state.giveCalls,
                                       "The detector count restabilized only 50 ms before unmute");
        present(4449, false, 4, 0x80);
        TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
        present(4450, false, 4, 0x80);
    }
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    assertPhrase(referencePhrase({"dir_behind.mul"}));
}

void test_direction_waits_for_count_that_changed_while_muted() {
    checkDirectionAfterMutedCountChange(true);
}

void test_direction_is_ready_when_count_stays_stable_through_mute() {
    checkDirectionAfterMutedCountChange(false);
}

static void checkSecondaryAfterDetectorMute(bool priorityChangesWhileMuted) {
    AudioRuntime runtime;
    runtime.settings.settings.muteVoiceIfVolZero = true;
    runtime.settings.settings.voiceDirectionEnabled = false;
    runtime.settings.settings.announceSecondaryAlerts = true;
    runtime.settings.settings.secondaryK = true;
    runtime.settings.settings.announceBogeyCount = false;
    g_mock_i2s_state.capturePcm = true;
    const auto start = mockMillis;

    // Two simultaneous radar rows. A complete table identifies its priority,
    // and the following display packet carries the detector's volume.
    auto present = [&](unsigned elapsed, bool kaPriority, uint8_t volume) {
        mockMillis = start + elapsed;
        runtime.packet(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8c, 0xac, 0, 0x22,
                                              static_cast<uint8_t>(kaPriority ? 0x80 : 0)});
        runtime.packet(PACKET_ID_ALERT_DATA, {0x22, 0x5e, 0x56, 0x90, 0, 0x24,
                                              static_cast<uint8_t>(kaPriority ? 0 : 0x80)});
        const uint8_t lamps = kaPriority ? 0x22 : 0x24;
        runtime.packet(PACKET_ID_DISPLAY_DATA, {0x5b, 0x5b, 0x0f, lamps, lamps, 0x0c, 0x04,
                                                static_cast<uint8_t>(volume << 4)});
        const RenderFrame frame = parsedV1Frame(runtime.parser);
        const auto observation = makeV1VoiceObservation(frame, runtime.parser.alertLifetime(), false);
        TEST_ASSERT_EQUAL_UINT8(2, observation.count);
        TEST_ASSERT_EQUAL(kaPriority ? BAND_KA : BAND_K, observation.priority.band);
        TEST_ASSERT_EQUAL_UINT8(volume, observation.mainVolume);
        runtime.coordinator.onParsedPresentation(observation, fixtureVoiceSettings(runtime.settings.get()), mockMillis);
    };

    present(0, true, 4);
    runAcceptedJob();
    assertPhrase(referencePhrase({"band_ka.mul"}));
    g_mock_i2s_state.pcmWrites.clear();
    present(100, true, 4);
    present(800, !priorityChangesWhileMuted, 0);
    present(1950, true, 0);
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    present(2000, true, 4); // Last priority speech was 2 s ago. Ka just regained priority or stayed stable.
    if (priorityChangesWhileMuted) {
        TEST_ASSERT_EQUAL_UINT_MESSAGE(1, g_mock_task_notify_state.giveCalls,
                                       "A secondary must wait for the returning primary to stabilize");
        present(2949, true, 4);
        TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
        present(2950, true, 4);
    }
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    assertPhrase(referencePhrase({"band_k.mul"}));
    present(5000, true, 4);
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
}

void test_secondary_waits_for_priority_that_changed_during_detector_mute() {
    checkSecondaryAfterDetectorMute(true);
}

void test_secondary_remains_eligible_when_priority_stays_stable_during_detector_mute() {
    checkSecondaryAfterDetectorMute(false);
}

static void twoAlerts(AudioRuntime& runtime, uint8_t secondaryStrength) {
    runtime.packet(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80});
    runtime.packet(PACKET_ID_ALERT_DATA, {0x22, 0x8A, 0xAC, secondaryStrength, 0, 0x22, 0});
    runtime.present(mockMillis);
}

static void assertUnheardPriorityUsesCurrentCount(bool startupFails, bool initiallyTwo, bool finallyTwo) {
    AudioRuntime runtime;
    runtime.settings.settings.voiceDirectionEnabled = false;
    runtime.settings.settings.announceSecondaryAlerts = false;
    runtime.settings.settings.announceBogeyCount = true;
    if (!startupFails) {
        play_test_voice(); // Settings preview owns the worker as the live alert arrives.
    }
    if (initiallyTwo) twoAlerts(runtime, 0x90);
    else runtime.alert();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    if (startupFails) {
        for (unsigned i = 0; i < 3; ++i) mock_queue_semaphore_take_result(pdFALSE);
        runAcceptedJob();
        TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
    }

    mockMillis += 20;
    if (finallyTwo) twoAlerts(runtime, 0x90);
    else runtime.alert();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
    if (!startupFails) runAcceptedJob(); // Release the unrelated preview.
    mockMillis += 100;
    if (finallyTwo) twoAlerts(runtime, 0x90);
    else runtime.alert();
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_UINT(finallyTwo ? 2 : 1, runtime.parser.getAlertCount());
    TEST_ASSERT_EQUAL_INT(finallyTwo ? 3 : 1, g_sdAudioTaskParams.numClips);
    TEST_ASSERT_EQUAL_STRING("/audio/band_ka.mul", g_sdAudioTaskParams.filePaths[0]);
    if (finallyTwo) {
        TEST_ASSERT_EQUAL_STRING("/audio/digit_2.mul", g_sdAudioTaskParams.filePaths[1]);
        TEST_ASSERT_EQUAL_STRING("/audio/bogeys.mul", g_sdAudioTaskParams.filePaths[2]);
    }
    const unsigned writesBefore = g_mock_i2s_state.writeCalls;
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(writesBefore, g_mock_i2s_state.writeCalls);
    mockMillis += 3000;
    if (finallyTwo) twoAlerts(runtime, 0x90);
    else runtime.alert();
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls); // Commit once.
}

void test_busy_unheard_priority_uses_decreased_current_count() {
    assertUnheardPriorityUsesCurrentCount(false, true, false);
}
void test_busy_unheard_priority_uses_increased_current_count() {
    assertUnheardPriorityUsesCurrentCount(false, false, true);
}
void test_failed_startup_priority_uses_decreased_current_count() {
    assertUnheardPriorityUsesCurrentCount(true, true, false);
}
void test_failed_startup_priority_uses_increased_current_count() {
    assertUnheardPriorityUsesCurrentCount(true, false, true);
}
void test_busy_unheard_priority_preserves_unchanged_count() {
    assertUnheardPriorityUsesCurrentCount(false, true, true);
}

static void configureEscalation(AudioRuntime& runtime) {
    runtime.settings.settings.voiceAlertMode = VOICE_MODE_FREQ_ONLY;
    runtime.settings.settings.voiceDirectionEnabled = true;
    runtime.settings.settings.announceBogeyCount = true;
    runtime.settings.settings.announceSecondaryAlerts = true;
    runtime.settings.settings.secondaryKa = true;
    runtime.settings.settings.secondaryK = false;
}

static void assertCurrentEscalationBreakdown() {
    TEST_ASSERT_EQUAL_INT(10, g_sdAudioTaskParams.numClips);
    TEST_ASSERT_EQUAL_STRING("/audio/digit_3.mul", g_sdAudioTaskParams.filePaths[4]);
    TEST_ASSERT_EQUAL_STRING("/audio/bogeys.mul", g_sdAudioTaskParams.filePaths[5]);
    TEST_ASSERT_EQUAL_STRING("/audio/digit_2.mul", g_sdAudioTaskParams.filePaths[6]);
    TEST_ASSERT_EQUAL_STRING("/audio/dir_ahead.mul", g_sdAudioTaskParams.filePaths[7]);
    TEST_ASSERT_EQUAL_STRING("/audio/digit_1.mul", g_sdAudioTaskParams.filePaths[8]);
    TEST_ASSERT_EQUAL_STRING("/audio/dir_behind.mul", g_sdAudioTaskParams.filePaths[9]);
}

void test_busy_escalation_recomposes_changed_directions_with_unchanged_count() {
    AudioRuntime runtime;
    configureEscalation(runtime);
    threeDirectionalAlerts(runtime, 0x90);
    runAcceptedJob();
    mockMillis += 1600;
    threeDirectionalAlerts(runtime, 0x90);
    // The secondary is heard while current main-loop tables qualify an escalation.
    bool interleaved = false;
    g_mock_i2s_state.onWrite = [&] {
        if (interleaved) return;
        interleaved = true;
        mockMillis += 100;
        threeDirectionalAlerts(runtime, 0x90); // Consume Started and track weak.
        mockMillis += 600;
        threeDirectionalAlerts(runtime, 0x9E);
        mockMillis += 600;
        threeDirectionalAlerts(runtime, 0x9E); // Escalation receives Busy.
        TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
        mockMillis += 20;
        threeDirectionalAlerts(runtime, 0x9E, 0x24); // Third row moves side -> front.
    };
    runAcceptedJob();
    g_mock_i2s_state.onWrite = nullptr;
    TEST_ASSERT_TRUE(interleaved);
    mockMillis += 100;
    threeDirectionalAlerts(runtime, 0x9E, 0x24);
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_UINT(3, runtime.parser.getAlertCount());
    assertCurrentEscalationBreakdown();
    runAcceptedJob();
    mockMillis += 3000;
    threeDirectionalAlerts(runtime, 0x9E, 0x24);
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
}

void test_failed_startup_escalation_recomposes_current_direction_breakdown() {
    AudioRuntime runtime;
    configureEscalation(runtime);
    threeDirectionalAlerts(runtime, 0x90);
    runAcceptedJob();
    mockMillis += 1600;
    threeDirectionalAlerts(runtime, 0x90);
    runAcceptedJob();
    mockMillis += 100;
    threeDirectionalAlerts(runtime, 0x90);
    mockMillis += 600;
    threeDirectionalAlerts(runtime, 0x9E);
    mockMillis += 600;
    threeDirectionalAlerts(runtime, 0x9E);
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_INT(12, g_sdAudioTaskParams.numClips);
    const unsigned writesBefore = g_mock_i2s_state.writeCalls;
    for (unsigned i = 0; i < 3; ++i) mock_queue_semaphore_take_result(pdFALSE);
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(writesBefore, g_mock_i2s_state.writeCalls);
    mockMillis += 20;
    threeDirectionalAlerts(runtime, 0x9E, 0x24);
    mockMillis += 100;
    threeDirectionalAlerts(runtime, 0x9E, 0x24);
    TEST_ASSERT_EQUAL_UINT(4, g_mock_task_notify_state.giveCalls);
    assertCurrentEscalationBreakdown();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(writesBefore, g_mock_i2s_state.writeCalls);
    mockMillis += 3000;
    threeDirectionalAlerts(runtime, 0x9E, 0x24);
    TEST_ASSERT_EQUAL_UINT(4, g_mock_task_notify_state.giveCalls);
}

void test_started_priority_keeps_worker_content_and_does_not_replay_on_count_change() {
    AudioRuntime runtime;
    runtime.settings.settings.voiceDirectionEnabled = false;
    runtime.settings.settings.announceSecondaryAlerts = false;
    twoAlerts(runtime, 0x90);
    TEST_ASSERT_EQUAL_INT(3, g_sdAudioTaskParams.numClips);
    bool interleaved = false;
    g_mock_i2s_state.onWrite = [&] {
        if (interleaved) return;
        interleaved = true;
        mockMillis += 20;
        runtime.alert(); // Consume Started after the worker's first PCM submission.
        TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
        TEST_ASSERT_EQUAL_INT(3, g_sdAudioTaskParams.numClips);
    };
    runAcceptedJob();
    g_mock_i2s_state.onWrite = nullptr;
    TEST_ASSERT_TRUE(interleaved);
    mockMillis += 3000;
    runtime.alert();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_k_and_photo_at_identical_frequency_have_independent_escalation_histories() {
    AudioRuntime runtime;
    auto& settings = runtime.settings.settings;
    settings.voiceAlertMode = VOICE_MODE_BAND_ONLY;
    settings.voiceDirectionEnabled = false;
    settings.announceBogeyCount = false;
    settings.announceSecondaryAlerts = true;
    settings.secondaryK = true;
    runtime.packet(PACKET_ID_RESP_VERSION, {'V','4','.','1','0','3','9'});
    g_mock_i2s_state.capturePcm = true;

    const auto k = referencePhrase({"band_k.mul"});
    const auto photo = referencePhrase({"band_photo.mul"});
    const auto ka = referencePhrase({"band_ka.mul"});
    int jobs = 0;
    for (int tick = 0; tick < 100; ++tick) {
        const bool isPhoto = tick >= 40;
        const bool strong = (tick >= 40 && tick < 65) || tick >= 75;
        runtime.packet(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8c, 0xac, 0, 0x22, 0x80});
        runtime.packet(PACKET_ID_ALERT_DATA, {0x22, 0x5e, 0x4a, static_cast<uint8_t>(strong ? 0xa4 : 0x86),
                                              0, 0x24, static_cast<uint8_t>(isPhoto ? 1 : 0)});
        runtime.present(mockMillis);
        if (audio_playing.load()) {
            ++jobs;
            g_mock_i2s_state.pcmWrites.clear();
            runAcceptedJob();
            assertPhrase(jobs == 1 ? ka : (jobs == 2 ? k : photo));
        }
        // Only the actual weak-to-strong transition of the Photo row may escalate it.
        if (tick == 64) TEST_ASSERT_EQUAL_INT(3, jobs);
        mockMillis += 100;
    }
    TEST_ASSERT_EQUAL_INT(4, jobs);
}

void test_silent_secondary_cannot_starve_a_measured_row_following_it() {
    AudioRuntime runtime;
    auto& settings = runtime.settings.settings;
    settings.voiceAlertMode = VOICE_MODE_FREQ_ONLY;
    settings.voiceDirectionEnabled = false;
    settings.announceBogeyCount = false;
    settings.announceSecondaryAlerts = true;
    settings.secondaryK = true;
    settings.secondaryX = true;
    g_mock_i2s_state.capturePcm = true;
    auto feed = [&] {
        runtime.packet(PACKET_ID_ALERT_DATA, {0x13, 0x87, 0x8c, 0xac, 0, 0x22, 0x80});
        runtime.packet(PACKET_ID_ALERT_DATA, {0x23, 0, 0, 0xac, 0, 0x24, 0});
        runtime.packet(PACKET_ID_ALERT_DATA, {0x33, 0x29, 0x1d, 0xac, 0, 0x28, 0});
        runtime.present(mockMillis);
    };
    feed();
    runAcceptedJob();
    assertPhrase(referencePhrase({"tens_34.mul", "digit_7.mul", "tens_00.mul"}));
    g_mock_i2s_state.pcmWrites.clear();
    mockMillis += 2000;
    feed();
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    assertPhrase(referencePhrase({"tens_10.mul", "digit_5.mul", "tens_25.mul"}));
    for (int n = 0; n < 20; ++n) {
        mockMillis += 1000;
        feed();
    }
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
}

void test_missing_secondary_frequency_never_speaks_zero_on_arrival_or_escalation() {
    AudioRuntime runtime;
    configureFullPhrase(runtime);
    runtime.settings.settings.announceSecondaryAlerts = true;
    runtime.settings.settings.secondaryK = true;
    auto publish = [&](uint8_t strength) {
        runtime.packet(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80});
        runtime.packet(PACKET_ID_ALERT_DATA, {0x22, 0, 0, strength, 0, 0x24, 0});
        runtime.present(mockMillis);
    };
    publish(0x86);
    runAcceptedJob();
    assertPhrase(referencePhrase({"band_ka.mul", "tens_34.mul", "digit_7.mul", "tens_00.mul", "dir_ahead.mul"}));
    const auto secondary = referencePhrase({"band_k.mul", "dir_ahead.mul"});
    g_mock_i2s_state.pcmWrites.clear();
    mockMillis += 2100;
    publish(0x86);
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    assertPhrase(secondary);
    g_mock_i2s_state.pcmWrites.clear();
    mockMillis += 100;
    publish(0x86);
    mockMillis += 600;
    publish(0xA4);
    mockMillis += 600;
    publish(0xA4);
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    assertPhrase(secondary);
}

void test_escalation_honors_band_only_with_direction_and_count_disabled() {
    AudioRuntime runtime;
    runtime.settings.settings.voiceAlertMode = VOICE_MODE_BAND_ONLY;
    runtime.settings.settings.voiceDirectionEnabled = false;
    runtime.settings.settings.announceBogeyCount = false;
    runtime.settings.settings.announceSecondaryAlerts = true;
    runtime.settings.settings.secondaryKa = true;
    twoAlerts(runtime, 0x90); // Two-bar secondary beside the stable priority.
    TEST_ASSERT_EQUAL_INT(1, g_sdAudioTaskParams.numClips);
    TEST_ASSERT_EQUAL_STRING("/audio/band_ka.mul", g_sdAudioTaskParams.filePaths[0]);
    runAcceptedJob();
    mockMillis += 1600;
    twoAlerts(runtime, 0x90);
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_INT(1, g_sdAudioTaskParams.numClips);
    runAcceptedJob();
    mockMillis += 100;
    twoAlerts(runtime, 0x90);
    mockMillis += 600;
    twoAlerts(runtime, 0x9E); // Four bars, sustained long enough for escalation.
    TEST_ASSERT_FALSE(audio_playing.load());
    mockMillis += 600;
    twoAlerts(runtime, 0x9E);
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
    TEST_ASSERT_EQUAL_INT(1, g_sdAudioTaskParams.numClips);
    TEST_ASSERT_EQUAL_STRING("/audio/band_ka.mul", g_sdAudioTaskParams.filePaths[0]);
    runAcceptedJob();
    mockMillis += 1600;
    twoAlerts(runtime, 0x9E);
    TEST_ASSERT_EQUAL_UINT(3, g_mock_task_notify_state.giveCalls);
}

static void checkPrimaryCount(unsigned count, VoiceAlertMode mode, bool direction, bool photo,
                              bool announceCount = true) {
    AudioRuntime runtime;
    runtime.settings.settings.voiceAlertMode = mode;
    runtime.settings.settings.voiceDirectionEnabled = direction;
    runtime.settings.settings.announceSecondaryAlerts = false;
    runtime.settings.settings.announceBogeyCount = announceCount;
    const unsigned before = g_mock_task_notify_state.giveCalls;
    const size_t writesBefore = g_mock_i2s_state.writeCalls;
    for (unsigned i = 0; i < count; ++i) {
        const uint16_t frequency = static_cast<uint16_t>((photo ? 24125 : 33700) + i * 10);
        runtime.packet(PACKET_ID_ALERT_DATA,
                       {static_cast<uint8_t>(((i + 1) << 4) | count), static_cast<uint8_t>(frequency >> 8),
                        static_cast<uint8_t>(frequency), 0xAC, 0, static_cast<uint8_t>(photo ? 0x24 : 0x22),
                        static_cast<uint8_t>(i == 0 ? (photo ? 0x81 : 0x80) : 0)});
    }
    runtime.present(mockMillis);
    TEST_ASSERT_EQUAL_UINT(count, runtime.parser.getAlertCount());
    TEST_ASSERT_EQUAL_UINT(before + 1, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(writesBefore, g_mock_i2s_state.writeCalls);
    const int base = (photo ? 1 : (mode == VOICE_MODE_BAND_ONLY ? 1 :
                                 (mode == VOICE_MODE_FREQ_ONLY ? 3 : 4))) + (direction ? 1 : 0);
    const bool suffix = announceCount && count > 1;
    TEST_ASSERT_EQUAL_INT(base + (suffix ? 2 : 0), g_sdAudioTaskParams.numClips);
    if (suffix) {
        char expected[48];
        snprintf(expected, sizeof(expected), count >= 10 ? "/audio/tens_%02u.mul" : "/audio/digit_%u.mul", count);
        TEST_ASSERT_EQUAL_STRING(expected, g_sdAudioTaskParams.filePaths[base]);
        TEST_ASSERT_EQUAL_STRING("/audio/bogeys.mul", g_sdAudioTaskParams.filePaths[base + 1]);
    }
}

void test_primary_bogey_count_covers_complete_protocol_domain() {
    for (unsigned count = 1; count <= 15; ++count)
        checkPrimaryCount(count, VOICE_MODE_BAND_ONLY, false, false);
}

void test_dense_counts_keep_mode_direction_photo_and_disabled_contracts() {
    for (unsigned count : {10u, 11u, 15u}) {
        for (VoiceAlertMode mode : {VOICE_MODE_BAND_ONLY, VOICE_MODE_FREQ_ONLY, VOICE_MODE_BAND_FREQ}) {
            for (bool direction : {false, true}) {
                checkPrimaryCount(count, mode, direction, false);
                checkPrimaryCount(count, mode, direction, true);
            }
        }
        checkPrimaryCount(count, VOICE_MODE_BAND_FREQ, true, false, false);
    }
}

void test_direction_count_domain() {
    for (uint8_t count : {11, 15, 16}) {
        TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted,
                          try_play_direction_only(AlertDirection::AHEAD, count));
        runAcceptedJob();
        TEST_ASSERT_EQUAL_INT(count <= 15 ? 3 : 1, g_sdAudioTaskParams.numClips);
        if (count <= 15) {
            char expected[48];
            snprintf(expected, sizeof(expected), "/audio/tens_%02u.mul", static_cast<unsigned>(count));
            TEST_ASSERT_EQUAL_STRING(expected, g_sdAudioTaskParams.filePaths[1]);
            TEST_ASSERT_EQUAL_STRING("/audio/bogeys.mul", g_sdAudioTaskParams.filePaths[2]);
        }
    }
}

static void checkLaserPriorityPhrase(uint8_t radarCount, bool direction, bool announceCount,
                                     std::initializer_list<const char*> expectedClips) {
    AudioRuntime runtime;
    runtime.settings.settings.voiceAlertMode = VOICE_MODE_FREQ_ONLY;
    runtime.settings.settings.voiceDirectionEnabled = direction;
    runtime.settings.settings.announceBogeyCount = announceCount;
    runtime.settings.settings.announceSecondaryAlerts = false;
    for (uint8_t index = 1; index <= radarCount; ++index) {
        const uint16_t frequency = 33700 + index * 10;
        runtime.packet(PACKET_ID_ALERT_DATA,
                       {static_cast<uint8_t>((index << 4) | radarCount), static_cast<uint8_t>(frequency >> 8),
                        static_cast<uint8_t>(frequency), 0xAC, 0, 0x22, static_cast<uint8_t>(index == 1 ? 0x80 : 0)});
    }
    // The front laser indication comes from the display packet, outside the radar table.
    runtime.packet(PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 0x0F, 0x21, 0x21, 0x04, 0, 0x50});
    TEST_ASSERT_TRUE(runtime.parser.canPresentRadarTable());
    const RenderFrame frame = parsedV1Frame(runtime.parser);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_LIVE, frame.primaryKind);
    TEST_ASSERT_EQUAL(BAND_LASER, frame.v1Priority.band);
    TEST_ASSERT_EQUAL_INT(radarCount, frame.cardCount);
    const auto observation = makeV1VoiceObservation(frame, runtime.parser.alertLifetime(), false);
    const unsigned jobsBefore = g_mock_task_notify_state.giveCalls;
    g_mock_i2s_state.capturePcm = true;
    g_mock_i2s_state.pcmWrites.clear();
    runtime.coordinator.onParsedPresentation(observation, fixtureVoiceSettings(runtime.settings.get()), mockMillis);
    TEST_ASSERT_EQUAL_UINT(jobsBefore + 1, g_mock_task_notify_state.giveCalls);
    runAcceptedJob();
    assertPhrase(referencePhrase(expectedClips));
}

void test_laser_priority_plays_count_for_laser_and_radar_rows() {
    checkLaserPriorityPhrase(1, true, true, {"band_laser.mul", "dir_ahead.mul", "digit_2.mul", "bogeys.mul"});
    checkLaserPriorityPhrase(15, false, true, {"band_laser.mul", "tens_16.mul", "bogeys.mul"});
}

void test_laser_priority_omits_count_when_alone_or_disabled() {
    checkLaserPriorityPhrase(0, true, true, {"band_laser.mul", "dir_ahead.mul"});
    checkLaserPriorityPhrase(1, true, false, {"band_laser.mul", "dir_ahead.mul"});
}

static void acceptCancellableBandJob(AudioPlaybackReceipt& receipt) {
    TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted,
                      try_play_frequency_voice(AlertBand::KA, 34700, AlertDirection::AHEAD,
                                               VOICE_MODE_BAND_ONLY, false, 1, &receipt));
    TEST_ASSERT_TRUE(receipt.isOwned());
}

static void assertCancellationFinished(const AudioPlaybackReceipt& receipt) {
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::CancelledBeforeStart, receipt.state.load());
    TEST_ASSERT_FALSE(receipt.isOwned());
    TEST_ASSERT_NULL(sdAudioReceipt);
    TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
}

void test_cold_muted_job_keeps_receipt_without_amp_cycle_then_recovers() {
    ampRegisters = AmpRegisterModel{};
    ampRegisters.output = 0x40; // Adjacent power latch.
    ampRegisters.install();
    audio_set_volume(0);
    AudioPlaybackReceipt receipt;
    acceptCancellableBandJob(receipt);
    runAcceptedJob();
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Started, receipt.state.load());
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_FALSE(amp_is_warm.load());
    mockMillis += AMP_WARM_TIMEOUT_MS + 100;
    audio_process_amp_timeout();
    TEST_ASSERT_EQUAL_UINT(0, countAmpOutputWrites());

    // Audible control on the same worker and expander.
    audio_set_volume(50);
    g_mock_i2s_state.onWrite = [] { TEST_ASSERT_TRUE(ampRegisters.enabled()); };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_TRUE(ampRegisters.enabled());
    TEST_ASSERT_EQUAL_UINT(1, countAmpOutputWrites());
    audio_set_volume(0);
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_TRUE(amp_is_warm.load());
    mockMillis += AMP_WARM_TIMEOUT_MS + 100;
    audio_process_amp_timeout();
    TEST_ASSERT_FALSE(ampRegisters.enabled());
    TEST_ASSERT_EQUAL_UINT8(0x40, ampRegisters.output);
}

void test_cold_unmute_mid_clip_starts_amp_without_replaying_pcm() {
    ampRegisters = AmpRegisterModel{};
    ampRegisters.install();
    audio_set_volume(0);
    g_mock_i2s_state.capturePcm = true;
    g_mock_i2s_state.onWrite = [] {
        if (g_mock_i2s_state.writeCalls == 1) {
            TEST_ASSERT_FALSE(ampRegisters.enabled());
            audio_set_volume(75);
            mock_queue_semaphore_take_result(pdFALSE); // First enable is busy.
        } else {
            TEST_ASSERT_TRUE(ampRegisters.enabled());
            TEST_ASSERT_EQUAL_INT(75, applied_volume_percent.load());
        }
    };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(1, countAmpOutputWrites());
    assertPhrase(referencePhrase({"band_ka.mul"}));
}

void test_mute_during_codec_lock_delay_keeps_cold_amp_off() {
    audioWorkerDelayHook = [](TickType_t ticks) {
        if (ticks == 20) audio_set_volume(0);
    };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister());
    TEST_ASSERT_EQUAL_UINT(0, countAmpOutputWrites());
}

void test_pending_mute_during_lock_delay_retries_before_enabling_amp() {
    bool requested = false;
    audioWorkerDelayHook = [&](TickType_t ticks) {
        if (ticks == 20 && !requested) {
            requested = true;
            mock_queue_semaphore_take_result(pdFALSE);
            audio_set_volume(0);
        }
    };
    g_mock_i2s_state.onWrite = [] { TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister()); };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_TRUE(requested);
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_UINT(0, countAmpOutputWrites());
}

void test_cold_muted_pcm_failure_does_not_arm_shutdown() {
    audio_set_volume(0);
    g_mock_i2s_state.writeResults.push_back(ESP_ERR_TIMEOUT);
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_FALSE(amp_is_warm.load());
    TEST_ASSERT_EQUAL_UINT(0, countAmpOutputWrites());
}

void test_partial_enable_then_mute_releases_amp_before_pcm() {
    ampRegisters = AmpRegisterModel{};
    ampRegisters.config = 0x7f;
    ampRegisters.enableFailures = 1;
    ampRegisters.install();
    audioWorkerDelayHook = [](TickType_t ticks) {
        if (ticks == 25) {
            TEST_ASSERT_TRUE(ampRegisters.enabled());
            audio_set_volume(0);
        }
    };
    g_mock_i2s_state.onWrite = [] {
        TEST_ASSERT_FALSE(ampRegisters.enabled());
        TEST_ASSERT_EQUAL_UINT8(0, lastVolumeRegister());
    };
    acceptBandJob();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_UINT(2, countAmpOutputWrites());
    TEST_ASSERT_FALSE(amp_is_warm.load());
}

void test_unmute_startup_exhaustion_stops_without_replaying_muted_prefix() {
    audio_set_volume(0);
    g_mock_i2s_state.onWrite = [] {
        audio_set_volume(75);
        for (unsigned i = 0; i < 3; ++i) mock_queue_semaphore_take_result(pdFALSE);
    };
    AudioPlaybackReceipt receipt;
    acceptCancellableBandJob(receipt);
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT(1, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Started, receipt.state.load());
    TEST_ASSERT_FALSE(amp_is_warm.load());
    TEST_ASSERT_EQUAL_UINT(0, countAmpOutputWrites());
}

void test_cancel_before_worker_dispatch_never_prepares_or_writes_pcm() {
    const auto before = audio_output_log();
    AudioPlaybackReceipt receipt;
    acceptCancellableBandJob(receipt);
    const unsigned busCalls = tca9554Wire.beginTransmissionCalls;
    TEST_ASSERT_TRUE(receipt.requestCancellation());
    TEST_ASSERT_FALSE(receipt.requestCancellation());
    TEST_ASSERT_TRUE(receipt.isOwned());
    TEST_ASSERT_TRUE(audio_playing.load());
    runAcceptedJob();
    assertCancellationFinished(receipt);
    TEST_ASSERT_EQUAL_UINT32(before.jobs + 1, audio_output_log().jobs);
    TEST_ASSERT_EQUAL_UINT32(before.pcmJobs, audio_output_log().pcmJobs);
    TEST_ASSERT_EQUAL_UINT(busCalls, tca9554Wire.beginTransmissionCalls);
    TEST_ASSERT_FALSE(amp_is_warm.load());
}

void test_cancel_during_each_startup_yield_prevents_pcm_and_finishes_cleanup() {
    for (const TickType_t targetDelay : {20u, 30u, 50u}) {
        setUp();
        AudioPlaybackReceipt receipt;
        if (targetDelay == 30) i2s_initialized = false;
        bool cancelled = false;
        audioWorkerDelayHook = [&](TickType_t ticks) {
            TEST_ASSERT_FALSE_MESSAGE(cancelled, "Cancelled startup performed another delay");
            if (ticks != targetDelay) return;
            TEST_ASSERT_TRUE(g_mock_semaphore_state.heldHandles.empty());
            TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
            TEST_ASSERT_TRUE(receipt.requestCancellation());
            TEST_ASSERT_TRUE(receipt.isOwned());
            TEST_ASSERT_TRUE(audio_playing.load());
            TEST_ASSERT_EQUAL(AudioPlaybackResult::Busy,
                              try_play_direction_only(AlertDirection::BEHIND, 1, &receipt));
            cancelled = true;
        };
        acceptCancellableBandJob(receipt);
        runAcceptedJob();
        TEST_ASSERT_TRUE(cancelled);
        assertCancellationFinished(receipt);
        TEST_ASSERT_FALSE(amp_is_warm.load());
        if (targetDelay == 50) TEST_ASSERT_FALSE(lastAmpOutputEnabled());
        tearDown();
    }
}

void test_cancel_at_either_startup_retry_stops_remaining_attempts() {
    for (unsigned retry = 1; retry <= 2; ++retry) {
        setUp();
        AudioPlaybackReceipt receipt;
        for (unsigned i = 0; i < retry; ++i) mock_queue_semaphore_take_result(pdFALSE);
        const auto takesBefore = g_mock_semaphore_state.takeCalls;
        unsigned delays = 0;
        audioWorkerDelayHook = [&](TickType_t ticks) {
            if (ticks == 25 && ++delays == retry) {
                TEST_ASSERT_TRUE(g_mock_semaphore_state.heldHandles.empty());
                TEST_ASSERT_TRUE(receipt.requestCancellation());
            }
        };
        acceptCancellableBandJob(receipt);
        runAcceptedJob();
        TEST_ASSERT_EQUAL_UINT(retry, delays);
        TEST_ASSERT_EQUAL_UINT(takesBefore + retry, g_mock_semaphore_state.takeCalls);
        assertCancellationFinished(receipt);
        tearDown();
    }
}

void test_cancel_at_final_volume_write_wins_first_pcm_commit() {
    AudioPlaybackReceipt receipt;
    bool cancelled = false;
    // Publish a new speaker volume after preparation's volume check, so the
    // worker performs one more I2C operation immediately before its first PCM.
    audioWorkerDelayHook = [&](TickType_t ticks) {
        if (ticks == 50) current_volume_percent.store(60);
    };
    tca9554Wire.onEndTransmission = [&] {
        const auto& tx = tca9554Wire.transmissionHistory.back();
        if (tx.address != 0x18 || tx.data.size() != 2 || tx.data[0] != 0x32) return;
        TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
        TEST_ASSERT_TRUE(receipt.requestCancellation());
        cancelled = true;
    };
    acceptCancellableBandJob(receipt);
    runAcceptedJob();
    TEST_ASSERT_TRUE(cancelled);
    assertCancellationFinished(receipt);
    TEST_ASSERT_FALSE(amp_is_warm.load());
    TEST_ASSERT_FALSE(lastAmpOutputEnabled());
}

void test_started_commit_wins_later_cancellation_without_truncation() {
    AudioPlaybackReceipt receipt;
    g_mock_i2s_state.onWrite = [&] {
        TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Started, receipt.state.load());
        TEST_ASSERT_FALSE(receipt.isOwned());
        TEST_ASSERT_FALSE(receipt.requestCancellation());
        TEST_ASSERT_NULL(sdAudioReceipt);
    };
    acceptCancellableBandJob(receipt);
    const auto clipBytes = std::filesystem::file_size(audioRoot / "audio/band_ka.mul");
    runAcceptedJob();
    TEST_ASSERT_EQUAL_UINT((clipBytes + AUDIO_CHUNK_SAMPLES - 1) / AUDIO_CHUNK_SAMPLES,
                           g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Started, receipt.state.load());
    TEST_ASSERT_EQUAL_UINT(1, g_mock_task_notify_state.giveCalls);
}

void test_cancel_racing_unheard_read_failure_is_acknowledged_after_cleanup() {
    AudioPlaybackReceipt receipt;
    bool cancelled = false;
    fs::mock_fail_next_read_open("/audio/band_ka.mul");
    tca9554Wire.onEndTransmission = [&] {
        const auto& tx = tca9554Wire.transmissionHistory.back();
        if (tx.address == 0x20 && tx.data.size() == 2 && tx.data[0] == 1 && !(tx.data[1] & 0x80)) {
            // The error is known, but the worker still owns cleanup. A mute
            // here must not be overwritten by FailedBeforeStart completion.
            TEST_ASSERT_TRUE(receipt.requestCancellation());
            TEST_ASSERT_TRUE(receipt.isOwned());
            TEST_ASSERT_TRUE(audio_playing.load());
            cancelled = true;
        }
    };
    acceptCancellableBandJob(receipt);
    runAcceptedJob();
    TEST_ASSERT_TRUE(cancelled);
    assertCancellationFinished(receipt);
    TEST_ASSERT_FALSE(amp_is_warm.load());
}

void test_cancel_racing_missing_asset_completion_stays_unheard() {
    AudioPlaybackReceipt receipt;
    SDAudioTaskParams params{};
    params.numClips = 1;
    strcpy(params.filePaths[0], "/audio/missing.mul");
    bool cancelled = false;
    audioWorkerDelayHook = [&](TickType_t ticks) {
        if (ticks == 30) { // Existing completion delay after the missing clip.
            TEST_ASSERT_EQUAL_UINT(0, g_mock_i2s_state.writeCalls);
            TEST_ASSERT_TRUE(receipt.requestCancellation());
            cancelled = true;
        }
    };
    TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted, start_sd_audio_task(params, &receipt));
    runAcceptedJob();
    TEST_ASSERT_TRUE(cancelled);
    assertCancellationFinished(receipt);
    TEST_ASSERT_FALSE(amp_is_warm.load());
}

void test_cancelled_cleanup_failure_retains_shutdown_and_allows_receipt_reuse() {
    AudioPlaybackReceipt receipt;
    ampRegisters = AmpRegisterModel{};
    ampRegisters.install();
    bool cancellationRequested = false;
    auto modelWrite = tca9554Wire.onEndTransmission;
    tca9554Wire.onEndTransmission = [&] {
        modelWrite();
        if (cancellationRequested) {
            TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::CancelRequested, receipt.state.load());
            TEST_ASSERT_TRUE(audio_playing.load());
            TEST_ASSERT_EQUAL(AudioPlaybackResult::Busy,
                              try_play_direction_only(AlertDirection::BEHIND, 1, &receipt));
        }
    };
    audioWorkerDelayHook = [&](TickType_t ticks) {
        if (ticks == 50) {
            TEST_ASSERT_TRUE(receipt.requestCancellation());
            cancellationRequested = true;
            ampRegisters.disableFailures = 1;
        }
    };
    acceptCancellableBandJob(receipt);
    runAcceptedJob();
    assertCancellationFinished(receipt);
    TEST_ASSERT_TRUE(amp_is_warm.load());
    TEST_ASSERT_TRUE(ampRegisters.enabled());
    cancellationRequested = false;
    audioWorkerDelayHook = nullptr;
    mockMillis += 100;
    audio_process_amp_timeout();
    TEST_ASSERT_FALSE(amp_is_warm.load());
    TEST_ASSERT_FALSE(ampRegisters.enabled());
    TEST_ASSERT_FALSE(receipt.requestCancellation());
    acceptCancellableBandJob(receipt);
    runAcceptedJob();
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Started, receipt.state.load());
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
}

void test_receiptless_preview_does_not_inherit_previous_cancellation() {
    AudioPlaybackReceipt receipt;
    acceptCancellableBandJob(receipt);
    TEST_ASSERT_TRUE(receipt.requestCancellation());
    runAcceptedJob();
    assertCancellationFinished(receipt);
    play_test_voice();
    runAcceptedJob();
    TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
    TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::CancelledBeforeStart, receipt.state.load());
    TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
}

void test_each_alert_entrypoint_cancels_and_can_accept_a_fresh_job() {
    for (unsigned entrypoint = 0; entrypoint < 3; ++entrypoint) {
        setUp();
        AudioPlaybackReceipt receipt;
        const auto submit = [&] {
            if (entrypoint == 0) {
                return try_play_frequency_voice(AlertBand::KA, 34700, AlertDirection::AHEAD,
                                                 VOICE_MODE_BAND_FREQ, true, 2, &receipt);
            }
            if (entrypoint == 1) return try_play_direction_only(AlertDirection::BEHIND, 2, &receipt);
            return try_play_threat_escalation(AlertBand::KA, 34700, AlertDirection::AHEAD,
                                               3, 2, 1, 0, VOICE_MODE_BAND_FREQ, true, true, &receipt);
        };
        TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted, submit());
        TEST_ASSERT_TRUE(receipt.requestCancellation());
        runAcceptedJob();
        assertCancellationFinished(receipt);
        TEST_ASSERT_EQUAL(AudioPlaybackResult::Accepted, submit());
        TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Pending, receipt.state.load());
        runAcceptedJob();
        TEST_ASSERT_EQUAL(AudioPlaybackReceipt::State::Started, receipt.state.load());
        TEST_ASSERT_GREATER_THAN_UINT(0, g_mock_i2s_state.writeCalls);
        TEST_ASSERT_EQUAL_UINT(2, g_mock_task_notify_state.giveCalls);
        tearDown();
    }
}

void test_audio_log_counts_jobs_once_across_warm_reuse_and_idle() {
    const auto before = audio_output_log();
    for (unsigned i = 1; i <= 2; ++i) {
        acceptBandJob();
        TEST_ASSERT_TRUE(audio_output_log().busy);
        TEST_ASSERT_EQUAL_UINT32(before.jobs + i, audio_output_log().jobs);
        TEST_ASSERT_EQUAL_UINT32(before.pcmJobs + i - 1, audio_output_log().pcmJobs);
        runAcceptedJob();
        const auto after = audio_output_log();
        TEST_ASSERT_FALSE(after.busy);
        TEST_ASSERT_TRUE(after.ampWarm);
        TEST_ASSERT_EQUAL_UINT32(before.pcmJobs + i, after.pcmJobs);
    }
    mockMillis += AMP_WARM_TIMEOUT_MS + 100;
    audio_process_amp_timeout();
    const auto idle = audio_output_log();
    TEST_ASSERT_FALSE(idle.busy);
    TEST_ASSERT_FALSE(idle.ampWarm);
    TEST_ASSERT_EQUAL_UINT32(before.jobs + 2, idle.jobs);
    TEST_ASSERT_EQUAL_UINT32(before.pcmJobs + 2, idle.pcmJobs);
}

int main() {
    std::filesystem::copy(std::filesystem::path(PROJECT_DIR) / "tools" / "freq_audio" / "mulaw",
                          audioRoot / "audio", std::filesystem::copy_options::recursive);
    UNITY_BEGIN();
    RUN_TEST(test_audio_log_counts_jobs_once_across_warm_reuse_and_idle);
    RUN_TEST(test_parsed_full_phrase_emits_exact_stereo_pcm_once);
    RUN_TEST(test_direction_waits_for_count_that_changed_while_muted);
    RUN_TEST(test_direction_is_ready_when_count_stays_stable_through_mute);
    RUN_TEST(test_secondary_waits_for_priority_that_changed_during_detector_mute);
    RUN_TEST(test_secondary_remains_eligible_when_priority_stays_stable_during_detector_mute);
    RUN_TEST(test_phrase_buffer_fallbacks_preserve_exact_pcm);
    RUN_TEST(test_detector_zero_then_live_and_new_episode_preserve_exact_pcm);
    RUN_TEST(test_three_fresh_k_encounters_follow_detector_volume_on_one_session);
    RUN_TEST(test_local_speaker_zero_keeps_pcm_and_applies_codec_mute_at_every_write);
    RUN_TEST(test_volume_preview_emits_only_ka_ahead_pcm);
    RUN_TEST(test_preserving_upgrade_plays_exact_stock_pcm_for_missing_ku_and_photo);
    RUN_TEST(test_preserving_upgrade_prefers_installed_clip_and_preserves_io_failures);
    RUN_TEST(test_failed_pcm_write_preserves_exact_submitted_prefix_without_retry);
    RUN_TEST(test_cold_muted_job_keeps_receipt_without_amp_cycle_then_recovers);
    RUN_TEST(test_cold_unmute_mid_clip_starts_amp_without_replaying_pcm);
    RUN_TEST(test_mute_during_codec_lock_delay_keeps_cold_amp_off);
    RUN_TEST(test_pending_mute_during_lock_delay_retries_before_enabling_amp);
    RUN_TEST(test_cold_muted_pcm_failure_does_not_arm_shutdown);
    RUN_TEST(test_partial_enable_then_mute_releases_amp_before_pcm);
    RUN_TEST(test_unmute_startup_exhaustion_stops_without_replaying_muted_prefix);
    RUN_TEST(test_cancel_before_worker_dispatch_never_prepares_or_writes_pcm);
    RUN_TEST(test_cancel_during_each_startup_yield_prevents_pcm_and_finishes_cleanup);
    RUN_TEST(test_cancel_at_either_startup_retry_stops_remaining_attempts);
    RUN_TEST(test_cancel_at_final_volume_write_wins_first_pcm_commit);
    RUN_TEST(test_started_commit_wins_later_cancellation_without_truncation);
    RUN_TEST(test_cancel_racing_unheard_read_failure_is_acknowledged_after_cleanup);
    RUN_TEST(test_cancel_racing_missing_asset_completion_stays_unheard);
    RUN_TEST(test_cancelled_cleanup_failure_retains_shutdown_and_allows_receipt_reuse);
    RUN_TEST(test_receiptless_preview_does_not_inherit_previous_cancellation);
    RUN_TEST(test_each_alert_entrypoint_cancels_and_can_accept_a_fresh_job);
    RUN_TEST(test_primary_bogey_count_covers_complete_protocol_domain);
    RUN_TEST(test_dense_counts_keep_mode_direction_photo_and_disabled_contracts);
    RUN_TEST(test_direction_count_domain);
    RUN_TEST(test_laser_priority_plays_count_for_laser_and_radar_rows);
    RUN_TEST(test_laser_priority_omits_count_when_alone_or_disabled);
    RUN_TEST(test_directory_discovery_failure_recovers_current_episode_without_duplicate_voice);
    RUN_TEST(test_discovery_recovery_does_not_announce_an_ended_or_replaced_episode);
    RUN_TEST(test_all_voice_entry_points_recover_asset_discovery_without_boot_reinitialization);
    RUN_TEST(test_idle_discovery_recovers_late_mounted_assets_and_handles_rollover);
    RUN_TEST(test_missing_asset_directory_remains_quiet_and_recovers_when_installed);
    RUN_TEST(test_discovery_initialization_cannot_replace_filesystem_owned_by_pending_worker);
    RUN_TEST(test_parsed_frequency_only_escalation_plays_all_twelve_clips_once);
    RUN_TEST(test_busy_unheard_priority_uses_decreased_current_count);
    RUN_TEST(test_busy_unheard_priority_uses_increased_current_count);
    RUN_TEST(test_failed_startup_priority_uses_decreased_current_count);
    RUN_TEST(test_failed_startup_priority_uses_increased_current_count);
    RUN_TEST(test_busy_unheard_priority_preserves_unchanged_count);
    RUN_TEST(test_busy_escalation_recomposes_changed_directions_with_unchanged_count);
    RUN_TEST(test_failed_startup_escalation_recomposes_current_direction_breakdown);
    RUN_TEST(test_started_priority_keeps_worker_content_and_does_not_replay_on_count_change);
    RUN_TEST(test_partial_amp_enable_failure_shuts_down_after_startup_exhaustion);
    RUN_TEST(test_partial_amp_startup_cleanup_keeps_retrying_after_bus_errors);
    RUN_TEST(test_partial_amp_enable_failure_can_recover_and_play_once);
    RUN_TEST(test_amp_failures_before_output_leave_hardware_off);
    RUN_TEST(test_k_and_photo_at_identical_frequency_have_independent_escalation_histories);
    RUN_TEST(test_silent_secondary_cannot_starve_a_measured_row_following_it);
    RUN_TEST(test_missing_secondary_frequency_never_speaks_zero_on_arrival_or_escalation);
    RUN_TEST(test_escalation_honors_band_only_with_direction_and_count_disabled);
    RUN_TEST(test_shutdown_retry_handles_clock_wrap_and_bus_contention);
    RUN_TEST(test_idle_service_does_not_disable_amp_while_worker_owns_playback);
    RUN_TEST(test_amp_timeout_recovers_after_four_transient_errors);
    RUN_TEST(test_amp_timeout_keeps_retry_ownership_after_five_transient_errors);
    RUN_TEST(test_amp_timeout_persistent_failure_remains_pending_without_busy_retry);
    RUN_TEST(test_amp_abort_failure_hands_shutdown_to_periodic_retry);
    RUN_TEST(test_new_playback_resets_shutdown_backoff_and_owns_new_warm_period);
    RUN_TEST(test_unheard_direction_retries_without_repeating_full_priority);
    RUN_TEST(test_pending_worker_does_not_admit_duplicate_announcement);
    RUN_TEST(test_late_cancelled_receipt_cannot_consume_new_episode);
    RUN_TEST(test_missing_asset_receipt_does_not_retry_forever);
    RUN_TEST(test_transient_clip_open_failure_recovers_unheard_live_alert);
    RUN_TEST(test_persistent_clip_open_failure_retries_only_after_current_frame_deadline);
    RUN_TEST(test_zero_and_short_first_clip_reads_recover_without_consuming_voice);
    RUN_TEST(test_unavailable_clip_metadata_remains_retryable);
    RUN_TEST(test_clip_read_failure_after_pcm_does_not_replay_or_emit_following_clip);
    RUN_TEST(test_later_clip_open_failure_does_not_replay_started_speech);
    RUN_TEST(test_asset_failure_never_retries_an_ended_episode);
    RUN_TEST(test_verified_missing_and_empty_optional_clips_preserve_playable_content);
    RUN_TEST(test_empty_only_asset_job_is_terminal_without_pcm);
    RUN_TEST(test_clip_reads_use_independent_size_when_handle_metadata_is_unavailable);
    RUN_TEST(test_unchanged_alert_recovers_after_all_worker_startup_attempts_fail);
    RUN_TEST(test_failed_startup_is_discarded_when_alert_ends);
    RUN_TEST(test_failed_startup_cannot_retry_replaced_priority);
    RUN_TEST(test_partial_pcm_failure_does_not_replay_unchanged_alert);
    RUN_TEST(test_unrelated_test_voice_cannot_overwrite_failed_alert_receipt);
    RUN_TEST(test_failed_mute_is_applied_before_first_pcm_without_another_user_request);
    RUN_TEST(test_failed_volume_raise_is_applied_before_playback);
    RUN_TEST(test_periodic_service_retries_failed_volume_without_an_alert);
    RUN_TEST(test_uncertain_raise_and_failed_remute_block_all_pcm);
    RUN_TEST(test_timeout_after_unmute_requires_fresh_mute_before_pcm);
    RUN_TEST(test_newer_mute_during_an_older_write_remains_pending);
    RUN_TEST(test_failed_mid_clip_mute_is_retried_before_next_pcm_chunk);
    RUN_TEST(test_failed_mid_clip_volume_retry_stops_pcm_without_replaying_clip);
    RUN_TEST(test_pending_volume_failure_exhausts_bounded_startup_without_pcm);
    RUN_TEST(test_one_amp_failure_recovers_the_accepted_announcement_without_duplicate);
    RUN_TEST(test_one_warm_amp_failure_recovers_without_resubmitting_job);
    RUN_TEST(test_one_codec_initialization_failure_recovers_before_pcm);
    RUN_TEST(test_one_i2s_initialization_failure_recovers_before_pcm);
    RUN_TEST(test_permanent_amp_failure_releases_job_after_three_attempts);
    RUN_TEST(test_missing_clip_is_not_retried_or_left_busy);
    RUN_TEST(test_maintenance_stops_pending_and_playing_pcm_and_prevents_amp_reenable);
    RUN_TEST(test_pcm_failure_does_not_retry_an_already_started_announcement);
    const int result = UNITY_END();
    std::filesystem::remove_all(audioRoot);
    return result;
}
