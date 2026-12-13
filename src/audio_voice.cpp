#include "audio_internals.h"
#include "audio_task_utils.h"
#include "storage_manager.h"
#include "storage_path_status.h"
#include "stock_upgrade_audio.generated.h"
#include <Arduino.h>
#include <algorithm>

std::atomic<bool> maintenanceAudioStopped{false};

void audio_stop_for_maintenance() {
    maintenanceAudioStopped.store(true);
    if (audio_playing.load() || amp_is_warm.load()) {
        const auto result = set_speaker_amp(false);
        if (result != AudioI2cResult::Ok) audio_log_i2c_failure("Maintenance amp disable", result);
    }
}

static bool sd_audio_ready = false;
static const char* AUDIO_PATH = "/audio";
static fs::FS* audioFS = nullptr; // Filesystem containing audio files
static StorageManager* audioStorageOwner = nullptr;
static bool audioDiscoveryAttempted = false;
static uint32_t lastAudioDiscoveryMs = 0;
static constexpr uint32_t AUDIO_DISCOVERY_RETRY_MS = 1000;
// The worker owns these while audio_playing; idle service owns them otherwise.
static uint8_t amp_disable_fail_count = 0;
static unsigned long amp_last_disable_attempt_ms = 0;
static constexpr uint8_t AMP_DISABLE_FAST_RETRIES = 5;
static constexpr unsigned long AMP_DISABLE_RETRY_INTERVAL_MS = 1000UL;
static constexpr unsigned long AMP_TIMEOUT_CHECK_INTERVAL_MS = 100UL;

// The main-loop admission/idle owner retries discovery, never the worker.
// A failed open is temporary unavailability, not proof that assets are absent.
static bool discover_audio_assets() {
    if (sd_audio_ready) {
        return true;
    }
    if (!audioStorageOwner || audio_playing.load()) {
        return false;
    }
    const uint32_t now = static_cast<uint32_t>(millis());
    if (audioDiscoveryAttempted &&
        static_cast<uint32_t>(now - lastAudioDiscoveryMs) < AUDIO_DISCOVERY_RETRY_MS) {
        return false;
    }
    audioDiscoveryAttempted = true;
    lastAudioDiscoveryMs = now;
    fs::FS* littlefs = audioStorageOwner->getLittleFS();
    if (!littlefs) {
        return false;
    }
    File directory = littlefs->open(AUDIO_PATH, FILE_READ);
    if (!directory || !directory.isDirectory()) {
        return false;
    }
    directory.close();
    audioFS = littlefs;
    sd_audio_ready = true;
    Serial.println("[AUDIO] Frequency audio initialized (LittleFS)");
    return true;
}

// Clips are bundled in LittleFS, independent of the primary storage device.
void audio_init_sd(StorageManager& storage) {
    // An accepted job retains its filesystem until the worker releases it.
    if (audio_playing.load()) {
        return;
    }
    audioStorageOwner = &storage;
    sd_audio_ready = false;
    audioFS = nullptr;
    audioDiscoveryAttempted = false;
    (void)discover_audio_assets();
}

// Mu-law decode table (8-bit compressed -> 16-bit linear PCM)
// This is the standard ITU-T G.711 mu-law expansion table
static const int16_t mulaw_decode_table[256] = {
    -32124, -31100, -30076, -29052, -28028, -27004, -25980, -24956, -23932, -22908, -21884, -20860, -19836, -18812,
    -17788, -16764, -15996, -15484, -14972, -14460, -13948, -13436, -12924, -12412, -11900, -11388, -10876, -10364,
    -9852,  -9340,  -8828,  -8316,  -7932,  -7676,  -7420,  -7164,  -6908,  -6652,  -6396,  -6140,  -5884,  -5628,
    -5372,  -5116,  -4860,  -4604,  -4348,  -4092,  -3900,  -3772,  -3644,  -3516,  -3388,  -3260,  -3132,  -3004,
    -2876,  -2748,  -2620,  -2492,  -2364,  -2236,  -2108,  -1980,  -1884,  -1820,  -1756,  -1692,  -1628,  -1564,
    -1500,  -1436,  -1372,  -1308,  -1244,  -1180,  -1116,  -1052,  -988,   -924,   -876,   -844,   -812,   -780,
    -748,   -716,   -684,   -652,   -620,   -588,   -556,   -524,   -492,   -460,   -428,   -396,   -372,   -356,
    -340,   -324,   -308,   -292,   -276,   -260,   -244,   -228,   -212,   -196,   -180,   -164,   -148,   -132,
    -120,   -112,   -104,   -96,    -88,    -80,    -72,    -64,    -56,    -48,    -40,    -32,    -24,    -16,
    -8,     0,      32124,  31100,  30076,  29052,  28028,  27004,  25980,  24956,  23932,  22908,  21884,  20860,
    19836,  18812,  17788,  16764,  15996,  15484,  14972,  14460,  13948,  13436,  12924,  12412,  11900,  11388,
    10876,  10364,  9852,   9340,   8828,   8316,   7932,   7676,   7420,   7164,   6908,   6652,   6396,   6140,
    5884,   5628,   5372,   5116,   4860,   4604,   4348,   4092,   3900,   3772,   3644,   3516,   3388,   3260,
    3132,   3004,   2876,   2748,   2620,   2492,   2364,   2236,   2108,   1980,   1884,   1820,   1756,   1692,
    1628,   1564,   1500,   1436,   1372,   1308,   1244,   1180,   1116,   1052,   988,    924,    876,    844,
    812,    780,    748,    716,    684,    652,    620,    588,    556,    524,    492,    460,    428,    396,
    372,    356,    340,    324,    308,    292,    276,    260,    244,    228,    212,    196,    180,    164,
    148,    132,    120,    112,    104,    96,     88,     80,     72,     64,     56,     48,     40,     32,
    24,     16,     8,      0};

// Failed writes leave the amplifier state uncertain. Keep shutdown ownership
// until a successful disable, slowing persistent errors instead of giving up.
static void disable_speaker_amp(TickType_t timeoutTicks, unsigned long now, const char* context) {
    const AudioI2cResult result = set_speaker_amp(false, timeoutTicks);
    amp_last_disable_attempt_ms = now;
    if (result == AudioI2cResult::Ok) {
        amp_is_warm = false;
        amp_disable_fail_count = 0;
    } else {
        amp_is_warm = true;
        if (result != AudioI2cResult::Busy) {
            audio_log_i2c_failure(context, result);
            if (amp_disable_fail_count < AMP_DISABLE_FAST_RETRIES) {
                ++amp_disable_fail_count;
            }
        }
    }
}

static void sd_audio_playback_task(void* pvParameters);
static TaskHandle_t sdAudioWorkerHandle = nullptr;
// Protected by audio_playing: the caller installs this before notification;
// the worker publishes a terminal receipt before releasing job ownership.
static AudioPlaybackReceipt* sdAudioReceipt = nullptr;

static bool sd_audio_cancel_requested() {
    return maintenanceAudioStopped.load() ||
           (sdAudioReceipt && sdAudioReceipt->state.load() == AudioPlaybackReceipt::State::CancelRequested);
}

// Cancellation and the first PCM submission have one atomic decision. Once
// Started wins, the worker no longer accesses caller-owned receipt storage.
static bool start_sd_audio_pcm() {
    if (maintenanceAudioStopped.load()) return false;
    if (!sdAudioReceipt) return true;
    AudioPlaybackReceipt* receipt = sdAudioReceipt;
    if (!receipt->tryStart()) return false;
    sdAudioReceipt = nullptr;
    return true;
}

// Use the returned result: a short clip can finish before the caller samples
// audio_playing, making an accepted job appear to have failed.
static AudioPlaybackResult start_sd_audio_task(const SDAudioTaskParams& localParams,
                                               AudioPlaybackReceipt* receipt = nullptr) {
    if (maintenanceAudioStopped.load()) return AudioPlaybackResult::Unavailable;
    if (audio_playing.exchange(true)) {
        return AudioPlaybackResult::Busy;
    }

    // Copy local params to pre-allocated global (protected by audio_playing flag)
    g_sdAudioTaskParams.numClips = localParams.numClips;
    for (int i = 0; i < localParams.numClips && i < 12; i++) {
        strncpy(g_sdAudioTaskParams.filePaths[i], localParams.filePaths[i], 47);
        g_sdAudioTaskParams.filePaths[i][47] = '\0';
    }

    // Reuse one worker: deleting/recreating a StaticTask_t can race FreeRTOS
    // idle-task cleanup and corrupt scheduler state.
    if (sdAudioWorkerHandle == nullptr) {
        sdAudioWorkerHandle =
            xTaskCreateStaticPinnedToCore(sd_audio_playback_task, "sd_audio", SD_AUDIO_TASK_STACK_SIZE,
                                          nullptr, // Params passed via global struct
                                          1,       // Priority (low)
                                          g_sdAudioTaskStack, &g_sdAudioTaskTCB,
                                          1 // Core 1
            );
        if (sdAudioWorkerHandle == nullptr) {
            Serial.println("[AUDIO] ERROR: Failed to create SD audio worker!");
            audio_playing.store(false);
            return AudioPlaybackResult::Unavailable;
        }
    }

    sdAudioReceipt = receipt;
    if (receipt) receipt->state.store(AudioPlaybackReceipt::State::Pending);
    audioTaskHandle.store(sdAudioWorkerHandle);
    xTaskNotifyGive(sdAudioWorkerHandle);
    return AudioPlaybackResult::Accepted;
}

static void finish_sd_audio_job(AudioPlaybackReceipt::State result) {
    AudioPlaybackReceipt* receipt = sdAudioReceipt;
    sdAudioReceipt = nullptr;
    if (receipt) {
        auto expected = AudioPlaybackReceipt::State::Pending;
        // A late cancellation also wins against an unheard error/missing asset.
        // Do not overwrite it with a terminal result that consumes voice dedup.
        if (!receipt->state.compare_exchange_strong(expected, result) &&
            expected == AudioPlaybackReceipt::State::CancelRequested) {
            if (amp_is_warm.load()) {
                const unsigned long now = millis();
                amp_last_used_ms = now - AMP_WARM_TIMEOUT_MS;
                disable_speaker_amp(pdMS_TO_TICKS(50), now, "sd_audio_playback_task cancelled");
            }
            // Cleanup is complete (or idle service owns a failed shutdown).
            // This store is the last access to the caller's receipt.
            receipt->state.store(AudioPlaybackReceipt::State::CancelledBeforeStart);
        }
    }
    audioResetTaskState(audio_playing, audioTaskHandle);
}

// Retry only startup of this accepted job. Once PCM starts, replaying a failed
// job could repeat a partial or obsolete announcement. Missing clips are not
// retried either. No retry job remains queued after this short bounded window.
static bool prepare_sd_audio_output() {
    constexpr uint8_t maxAttempts = 3;
    bool ampEnableMayHaveChanged = false;
    for (uint8_t attempt = 0; attempt < maxAttempts; ++attempt) {
        if (sd_audio_cancel_requested()) break;
        if (attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(25));
            if (sd_audio_cancel_requested()) break;
        }
        if (!i2s_initialized) {
            i2s_init();
            vTaskDelay(pdMS_TO_TICKS(30));
            if (sd_audio_cancel_requested()) break;
        }
        if (!i2s_initialized || !es8311_init()) {
            continue;
        }
        if (sd_audio_cancel_requested()) break;
        const AudioI2cResult volumeResult = audio_apply_pending_volume();
        if (volumeResult != AudioI2cResult::Ok) {
            audio_log_i2c_failure("sd_audio_playback_task volume", volumeResult);
            continue;
        }
        const bool cold = !amp_is_warm.load();
        // Keep the PCM and receipt lifecycle even at zero. A partial enable
        // still owns cleanup, so never treat it as an untouched cold start.
        if (cold) {
            vTaskDelay(pdMS_TO_TICKS(20)); // ES8311 lock time
        }
        if (sd_audio_cancel_requested()) break;
        if (cold && audio_codec_muted()) {
            if (ampEnableMayHaveChanged) {
                const unsigned long now = millis();
                amp_last_used_ms = now - AMP_WARM_TIMEOUT_MS;
                disable_speaker_amp(pdMS_TO_TICKS(50), now, "Muted after partial amp startup");
                if (amp_is_warm.load()) return false;
            }
            Serial.printf("[AUDIO] amp cold muted ms=%lu\n", millis());
            return true;
        }
        const AudioI2cResult ampEnableResult = set_speaker_amp(true);
        // Once the bus was acquired, a failed register sequence can already
        // have asserted the enable output. Busy never touched the hardware.
        ampEnableMayHaveChanged |= ampEnableResult != AudioI2cResult::Busy;
        if (ampEnableResult != AudioI2cResult::Ok) {
            audio_log_i2c_failure("sd_audio_playback_task amp enable", ampEnableResult);
            continue;
        }
        if (cold) {
            vTaskDelay(pdMS_TO_TICKS(50)); // Amp stabilization
        }
        if (sd_audio_cancel_requested()) break;
        amp_is_warm = true;
        amp_last_used_ms = millis();
        amp_disable_fail_count = 0;
        return true;
    }
    if (ampEnableMayHaveChanged) {
        if (sd_audio_cancel_requested()) {
            // Even a failed enable may have asserted the output. Cancellation
            // completion retains shutdown ownership until the cleanup attempt.
            amp_is_warm = true;
        } else {
            const unsigned long now = millis();
            amp_last_used_ms = now - AMP_WARM_TIMEOUT_MS;
            disable_speaker_amp(pdMS_TO_TICKS(50), now, "sd_audio_playback_task failed startup");
        }
    }
    return false;
}

// App-only updates preserve the installed LittleFS, including older stock inventories.
struct BundledClip {
    const uint8_t* bytes;
    size_t size;
};

static BundledClip missingStockClip(const char* path) {
    using namespace stock_upgrade_audio;
    if (strcmp(path, "/audio/band_ku.mul") == 0) return {ku, sizeof(ku)};
    if (strcmp(path, "/audio/band_photo.mul") == 0) return {photo, sizeof(photo)};
    return {nullptr, 0};
}

static bool play_sd_audio_samples(const uint8_t* samples, size_t length, AudioPlaybackReceipt::State& result) {
    while (length > 0) {
        if (sd_audio_cancel_requested()) return false;
        const size_t count = std::min(length, static_cast<size_t>(AUDIO_CHUNK_SAMPLES));
        for (size_t j = 0; j < count; ++j) {
            const int16_t sample = mulaw_decode_table[samples[j]];
            g_stereoChunkBuffer[j * 2] = sample;
            g_stereoChunkBuffer[j * 2 + 1] = sample;
        }

        // A phrase started muted can become audible between chunks. Prepare
        // only the output, without rewinding or resubmitting the job.
        if (!amp_is_warm.load() && !audio_codec_muted() && !prepare_sd_audio_output()) {
            result = AudioPlaybackReceipt::State::FailedBeforeStart;
            return false;
        }
        // Volume can change during playback. Stop if we cannot apply it.
        const AudioI2cResult volumeResult = audio_apply_pending_volume();
        if (volumeResult != AudioI2cResult::Ok) {
            audio_log_i2c_failure("sd_audio_playback_task pending volume", volumeResult);
            result = AudioPlaybackReceipt::State::FailedBeforeStart;
            return false;
        }
        // A failing write can emit partial PCM. Commit before submitting it.
        if (!start_sd_audio_pcm()) return false;
        size_t bytesWritten = 0;
        const AudioWriteResult writeResult = audioWriteWithTimeout([&](TickType_t timeoutTicks) {
            return i2s_channel_write(i2s_tx_chan, g_stereoChunkBuffer, count * 2 * sizeof(int16_t),
                                     &bytesWritten, timeoutTicks);
        });
        if (writeResult.status != AudioWriteStatus::Ok) return false;
        samples += count;
        length -= count;
    }
    return true;
}

static void sd_audio_playback_task(void* pvParameters) {
    (void)pvParameters; // Unused - params are in g_sdAudioTaskParams

    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (!prepare_sd_audio_output()) {
            finish_sd_audio_job(AudioPlaybackReceipt::State::FailedBeforeStart);
            continue;
        }

        if (!audioFS) {
            Serial.println("[AUDIO] ERROR: audioFS is null!");
            // Preserve the normal warm-timeout ownership of amplifier shutdown.
            finish_sd_audio_job(AudioPlaybackReceipt::State::Unavailable);
            continue;
        }

        if (!g_stereoChunkBuffer || !g_mulawBuffer) {
            Serial.println("[AUDIO] ERROR: PSRAM buffers not allocated!");
            finish_sd_audio_job(AudioPlaybackReceipt::State::Unavailable);
            continue;
        }
        bool writeAborted = false;
        auto result = AudioPlaybackReceipt::State::Unavailable;
        // LittleFS can stall longer than the queued PCM. Read the phrase
        // before playback, using the same chunk boundaries on the wire.
        bool buffering = g_mulawBufferBytes > AUDIO_CHUNK_SAMPLES;
        size_t bufferedBytes = 0;
        size_t clipBytes[MAX_AUDIO_CLIPS]{};
        const auto playBuffered = [&] {
            size_t offset = 0;
            for (size_t length : clipBytes) {
                if (!play_sd_audio_samples(g_mulawBuffer + offset, length, result)) return false;
                offset += length;
            }
            return true;
        };
        for (int i = 0; i < g_sdAudioTaskParams.numClips; i++) {
            if (sd_audio_cancel_requested()) {
                writeAborted = true;
                break;
            }
            // A failed read-open is not evidence of a missing optional clip.
            // Use independent metadata so temporary I/O failures remain
            // retryable until PCM starts, including a failed first read.
            struct stat details {};
            const char* path = g_sdAudioTaskParams.filePaths[i];
            const StoragePathStatus status = storagePathStatus(*audioFS, path, &details);
            File audioFile;
            BundledClip fallback{nullptr, 0};
            uint64_t bytesRemaining = 0;
            if (status == StoragePathStatus::Missing) {
                fallback = missingStockClip(path);
                if (!fallback.bytes) continue;
                // A vanished mount or audio directory cannot identify an older inventory.
                struct stat directory {};
                if (storagePathStatus(*audioFS, AUDIO_PATH, &directory) != StoragePathStatus::Present ||
                    !S_ISDIR(directory.st_mode)) {
                    result = AudioPlaybackReceipt::State::FailedBeforeStart;
                    writeAborted = true;
                    break;
                }
                bytesRemaining = fallback.size;
            } else {
                if (status == StoragePathStatus::Present && (!S_ISREG(details.st_mode) || details.st_size == 0)) {
                    continue;
                }
                if (status == StoragePathStatus::Present && details.st_size >= 0) {
                    audioFile = audioFS->open(path, "r");
                }
                if (!audioFile) {
                    result = AudioPlaybackReceipt::State::FailedBeforeStart;
                    writeAborted = true;
                    break;
                }
                bytesRemaining = static_cast<uint64_t>(details.st_size);
            }
            if (buffering && bytesRemaining > g_mulawBufferBytes - bufferedBytes) {
                // Continue streaming larger installed clips without reopening them.
                buffering = false;
                writeAborted = !playBuffered();
                bufferedBytes = 0;
            }
            while (!writeAborted && bytesRemaining > 0) {
                if (sd_audio_cancel_requested()) {
                    writeAborted = true;
                    break;
                }
                const size_t bytesRequested =
                    static_cast<size_t>(std::min<uint64_t>(bytesRemaining, AUDIO_CHUNK_SAMPLES));
                auto* destination = g_mulawBuffer + bufferedBytes;
                size_t bytesRead = bytesRequested;
                if (fallback.bytes) {
                    memcpy(destination, fallback.bytes, bytesRequested);
                    fallback.bytes += bytesRequested;
                } else {
                    bytesRead = audioFile.read(destination, bytesRequested);
                }
                // The pinned VFS uses fread: a short result before the
                // stat-verified end is an incomplete clip, not clean EOF.
                if (bytesRead != bytesRequested) {
                    result = AudioPlaybackReceipt::State::FailedBeforeStart;
                    writeAborted = true;
                    break;
                }
                bytesRemaining -= bytesRead;
                if (buffering) {
                    bufferedBytes += bytesRead;
                    clipBytes[i] += bytesRead;
                } else if (!play_sd_audio_samples(destination, bytesRead, result)) {
                    writeAborted = true;
                }
            }

            audioFile.close();
            if (writeAborted) {
                break;
            }
        }
        // A late read failure still emits just the complete prefix. Pending
        // cancellation can win until the first PCM submission.
        if (bufferedBytes && !playBuffered()) writeAborted = true;

        if (writeAborted && amp_is_warm.load() && !sd_audio_cancel_requested()) {
            const unsigned long now = millis();
            // An aborted job has no reason to keep the amplifier warm. If
            // disabling fails, idle service retries without another warm delay.
            amp_last_used_ms = now - AMP_WARM_TIMEOUT_MS;
            disable_speaker_amp(pdMS_TO_TICKS(50), now, "sd_audio_playback_task amp disable");
        } else if (!writeAborted) {
            // Brief delay for DMA buffer to flush
            vTaskDelay(pdMS_TO_TICKS(30)); // Reduced from 50ms

            // Keep the amplifier warm for subsequent clips; the timeout owns shutdown.
            if (amp_is_warm.load()) amp_last_used_ms = millis();
        }

        // Only verified missing/empty clips are terminal without PCM. Started
        // already detached; unheard errors and cancellation settle after cleanup.
        finish_sd_audio_job(result);
    }
}

int getGHz(AlertBand band, uint16_t freqMHz) {
    switch (band) {
    case AlertBand::KA:
    case AlertBand::K:
    case AlertBand::KU:
    case AlertBand::X:
        return freqMHz / 1000;
    default:
        return 0; // Laser and semantic Photo announcements have no spoken frequency
    }
}

static const char* getBandClipFile(AlertBand band) {
    switch (band) {
    case AlertBand::LASER:
        return "band_laser.mul";
    case AlertBand::KA:
        return "band_ka.mul";
    case AlertBand::K:
        return "band_k.mul";
    case AlertBand::X:
        return "band_x.mul";
    case AlertBand::KU:
        return "band_ku.mul";
    case AlertBand::PHOTO:
        return "band_photo.mul";
    }
    return nullptr;
}

static const char* getDirectionClipFile(AlertDirection direction) {
    switch (direction) {
    case AlertDirection::AHEAD:
        return "dir_ahead.mul";
    case AlertDirection::BEHIND:
        return "dir_behind.mul";
    case AlertDirection::SIDE:
        return "dir_side.mul";
    case AlertDirection::UNKNOWN:
        return nullptr;
    }
    return nullptr;
}

static bool appendAudioClip(SDAudioTaskParams& params, const char* clipFile) {
    if (!clipFile || params.numClips >= MAX_AUDIO_CLIPS) {
        return false;
    }
    snprintf(params.filePaths[params.numClips++], 48, "%s/%s", AUDIO_PATH, clipFile);
    return true;
}

// Radar table counts occupy four bits. A separate laser can accompany a full table.
static constexpr uint8_t MAX_RADAR_COUNT = 15;

// Keep each number/noun pair atomic when space in the clip queue runs short.
static void appendCountPhrase(SDAudioTaskParams& params, uint8_t count, const char* suffix,
                              uint8_t maxCount = MAX_RADAR_COUNT) {
    if (count == 0 || count > maxCount || params.numClips > MAX_AUDIO_CLIPS - 2) {
        return;
    }
    if (count >= 10) {
        snprintf(params.filePaths[params.numClips++], 48, "%s/tens_%02u.mul", AUDIO_PATH,
                 static_cast<unsigned>(count));
    } else {
        snprintf(params.filePaths[params.numClips++], 48, "%s/digit_%u.mul", AUDIO_PATH,
                 static_cast<unsigned>(count));
    }
    appendAudioClip(params, suffix);
}

void play_alert_voice(AlertBand band, AlertDirection direction) {

    if (audio_playing.load()) {
        return;
    }

    if (!discover_audio_assets()) {
        return;
    }

    SDAudioTaskParams params;
    params.numClips = 0;
    const char* bandFile = getBandClipFile(band);
    const char* dirFile = getDirectionClipFile(direction);
    if (!bandFile) {
        return;
    }
    appendAudioClip(params, bandFile);
    appendAudioClip(params, dirFile);

    if (params.numClips == 0) {
        return;
    }

    start_sd_audio_task(params);
}

// Play test voice for volume adjustment (short "Ka ahead" composed clip)
void play_test_voice() {
    play_alert_voice(AlertBand::KA, AlertDirection::AHEAD);
}

// All supported radar bands use GHz plus three fractional digits. A zero
// reading carries band/direction information only. Photo and laser speak names.
static void appendRadarIdentification(SDAudioTaskParams& params, AlertBand band, uint16_t freqMHz,
                                      VoiceAlertMode mode) {
    if (band == AlertBand::PHOTO || mode == VOICE_MODE_BAND_ONLY || mode == VOICE_MODE_BAND_FREQ) {
        appendAudioClip(params, getBandClipFile(band));
    }
    if (freqMHz == 0 || band == AlertBand::PHOTO ||
        (mode != VOICE_MODE_FREQ_ONLY && mode != VOICE_MODE_BAND_FREQ)) return;

    const int ghz = getGHz(band, freqMHz);
    if (ghz > 0) {
        snprintf(params.filePaths[params.numClips++], 48, "%s/tens_%02d.mul", AUDIO_PATH, ghz);
    }
    const int mhz = freqMHz % 1000;
    snprintf(params.filePaths[params.numClips++], 48, "%s/digit_%d.mul", AUDIO_PATH, mhz / 100);
    snprintf(params.filePaths[params.numClips++], 48, "%s/tens_%02d.mul", AUDIO_PATH, mhz % 100);
}

// Every enabled mode speaks "Photo" without its underlying K-band frequency.
static AudioPlaybackResult play_frequency_voice_impl(AlertBand band, uint16_t freqMHz, AlertDirection direction,
                                                      VoiceAlertMode mode, bool includeDirection,
                                                      uint8_t bogeyCount, AudioPlaybackReceipt* receipt = nullptr) {
    if (audio_playing.load()) {
        return AudioPlaybackResult::Busy;
    }

    if (mode == VOICE_MODE_DISABLED) {
        return AudioPlaybackResult::Unavailable;
    }

    if (!discover_audio_assets()) {
        return AudioPlaybackResult::Unavailable;
    }

    SDAudioTaskParams params;
    params.numClips = 0;

    if (band == AlertBand::LASER) {
        appendAudioClip(params, getBandClipFile(band));
    } else {
        appendRadarIdentification(params, band, freqMHz, mode);
    }
    if (includeDirection) appendAudioClip(params, getDirectionClipFile(direction));

    if (bogeyCount > 1) {
        const uint8_t maxCount = band == AlertBand::LASER ? MAX_RADAR_COUNT + 1 : MAX_RADAR_COUNT;
        appendCountPhrase(params, bogeyCount, "bogeys.mul", maxCount);
    }

    return params.numClips > 0 ? start_sd_audio_task(params, receipt) : AudioPlaybackResult::Unavailable;
}

void play_frequency_voice(AlertBand band, uint16_t freqMHz, AlertDirection direction, VoiceAlertMode mode,
                          bool includeDirection, uint8_t bogeyCount) {
    (void)play_frequency_voice_impl(band, freqMHz, direction, mode, includeDirection, bogeyCount);
}

void play_band_only(AlertBand band) {
    if (audio_playing.load()) {
        return;
    }

    if (!discover_audio_assets()) {
        return;
    }

    SDAudioTaskParams params;
    params.numClips = 0;

    if (!appendAudioClip(params, getBandClipFile(band))) {
        return;
    }

    start_sd_audio_task(params);
}

static AudioPlaybackResult play_direction_only_impl(AlertDirection direction, uint8_t bogeyCount,
                                                         AudioPlaybackReceipt* receipt = nullptr) {
    if (audio_playing.load()) {
        return AudioPlaybackResult::Busy;
    }

    if (!discover_audio_assets()) {
        return AudioPlaybackResult::Unavailable;
    }

    SDAudioTaskParams params;
    params.numClips = 0;

    const char* dirFile = getDirectionClipFile(direction);
    if (dirFile) {
        snprintf(params.filePaths[params.numClips++], 48, "%s/%s", AUDIO_PATH, dirFile);
    }

    if (bogeyCount > 1) {
        appendCountPhrase(params, bogeyCount, "bogeys.mul");
    }

    if (params.numClips == 0) {
        return AudioPlaybackResult::Unavailable;
    }

    return start_sd_audio_task(params, receipt);
}

void play_direction_only(AlertDirection direction, uint8_t bogeyCount) {
    (void)play_direction_only_impl(direction, bogeyCount);
}

// Check amp inactivity at most 10 Hz.
void audio_process_amp_timeout() {
    static unsigned long lastAmpTimeoutCheckMs = 0;
    const unsigned long now = millis();
    if (now - lastAmpTimeoutCheckMs < AMP_TIMEOUT_CHECK_INTERVAL_MS) {
        return;
    }
    lastAmpTimeoutCheckMs = now;

    (void)discover_audio_assets();

    // Retry a failed user volume change even when there is no next alert. Use
    // a nonblocking bus attempt; the worker also checks before every PCM chunk.
    if (es8311_initialized.load()) {
        const AudioI2cResult result = audio_apply_pending_volume(0);
        if (result != AudioI2cResult::Ok && result != AudioI2cResult::Busy) {
            audio_log_i2c_failure("audio_process_amp_timeout volume", result);
        }
    }
    if (!amp_is_warm || audio_playing) {
        return;
    }

    if (now - amp_last_used_ms >= AMP_WARM_TIMEOUT_MS &&
        (amp_disable_fail_count < AMP_DISABLE_FAST_RETRIES ||
         now - amp_last_disable_attempt_ms >= AMP_DISABLE_RETRY_INTERVAL_MS)) {
        disable_speaker_amp(0, now, "audio_process_amp_timeout");
    }
}

static AudioPlaybackResult play_threat_escalation_impl(AlertBand band, uint16_t freqMHz, AlertDirection direction,
                                                       uint8_t total, uint8_t ahead, uint8_t behind, uint8_t side,
                                                       VoiceAlertMode mode, bool includeDirection,
                                                       bool announceBogeyCount, AudioPlaybackReceipt* receipt = nullptr) {
    if (audio_playing.load()) {
        return AudioPlaybackResult::Busy;
    }

    if (!discover_audio_assets()) {
        return AudioPlaybackResult::Unavailable;
    }

    if (band == AlertBand::LASER || mode == VOICE_MODE_DISABLED) {
        return AudioPlaybackResult::Unavailable;
    }

    SDAudioTaskParams params;
    params.numClips = 0;

    appendRadarIdentification(params, band, freqMHz, mode);
    if (includeDirection) appendAudioClip(params, getDirectionClipFile(direction));

    if (announceBogeyCount && total >= 2) {
        appendCountPhrase(params, total, "bogeys.mul");
    }

    if (announceBogeyCount && includeDirection) {
        appendCountPhrase(params, ahead, "dir_ahead.mul");
    }

    if (announceBogeyCount && includeDirection) {
        appendCountPhrase(params, behind, "dir_behind.mul");
    }

    // Omit the side count if earlier clips exhausted capacity.
    if (announceBogeyCount && includeDirection) {
        appendCountPhrase(params, side, "dir_side.mul");
    }

    return params.numClips > 0 ? start_sd_audio_task(params, receipt) : AudioPlaybackResult::Unavailable;
}

void play_threat_escalation(AlertBand band, uint16_t freqMHz, AlertDirection direction, uint8_t total, uint8_t ahead,
                            uint8_t behind, uint8_t side) {
    (void)play_threat_escalation_impl(band, freqMHz, direction, total, ahead, behind, side,
                                       VOICE_MODE_BAND_FREQ, true, true);
}

AudioPlaybackResult try_play_frequency_voice(AlertBand band, uint16_t freqMHz, AlertDirection direction,
                                             VoiceAlertMode mode, bool includeDirection, uint8_t bogeyCount,
                                             AudioPlaybackReceipt* receipt) {
    return play_frequency_voice_impl(band, freqMHz, direction, mode, includeDirection, bogeyCount, receipt);
}

AudioPlaybackResult try_play_direction_only(AlertDirection direction, uint8_t bogeyCount,
                                            AudioPlaybackReceipt* receipt) {
    return play_direction_only_impl(direction, bogeyCount, receipt);
}

AudioPlaybackResult try_play_threat_escalation(AlertBand band, uint16_t freqMHz, AlertDirection direction,
                                               uint8_t total, uint8_t ahead, uint8_t behind, uint8_t side,
                                               VoiceAlertMode mode, bool includeDirection, bool announceBogeyCount,
                                               AudioPlaybackReceipt* receipt) {
    return play_threat_escalation_impl(band, freqMHz, direction, total, ahead, behind, side,
                                       mode, includeDirection, announceBogeyCount, receipt);
}
