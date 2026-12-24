#pragma once

#include "audio_playback_receipt.h"

#include <stdint.h>
#include "settings_types.h"

// Audio presentation labels. PHOTO remains a physical K-band alert in the
// protocol model; this value only selects the spoken label.
enum class AlertBand : uint8_t { LASER = 0, KA = 1, K = 2, X = 3, KU = 4, PHOTO = 5 };

enum class AlertDirection : uint8_t { AHEAD = 0, BEHIND = 1, SIDE = 2, UNKNOWN = 3 };

enum class AudioPlaybackResult : uint8_t {
    Accepted,
    Busy,
    Unavailable,
};

// Set audio volume (0-100%)
void audio_set_volume(uint8_t volumePercent);

// Retire queued and playing sound before the Maintenance save/restart boundary.
void audio_stop_for_maintenance();

// Play "Ka ahead" to confirm the volume adjustment.
void play_test_voice();

// Announce the configured band and/or frequency, then optional direction and count.
// A zero frequency omits the number. Photo and laser always use their names.
AudioPlaybackResult try_play_frequency_voice(AlertBand band, uint16_t freqMHz, AlertDirection direction,
                                             VoiceAlertMode mode, bool includeDirection, uint8_t bogeyCount = 1,
                                             AudioPlaybackReceipt* receipt = nullptr);

// Announce a direction change for the same alert, with an optional bogey count.
AudioPlaybackResult try_play_direction_only(AlertDirection direction, uint8_t bogeyCount = 0,
                                            AudioPlaybackReceipt* receipt = nullptr);

// Announce a secondary alert that has grown from weak to strong.
// Directional counts require both direction and bogey-count announcements.
AudioPlaybackResult try_play_threat_escalation(AlertBand band, uint16_t freqMHz, AlertDirection direction,
                                               uint8_t total, uint8_t ahead, uint8_t behind, uint8_t side,
                                               VoiceAlertMode mode = VOICE_MODE_BAND_FREQ,
                                               bool includeDirection = true, bool announceBogeyCount = true,
                                               AudioPlaybackReceipt* receipt = nullptr);

// Initialize SD audio (call after storage manager is ready)
class StorageManager;
void audio_init_sd(StorageManager& storage);

// Allocate audio decode buffers in PSRAM (call once from setup, before audio_init_sd).
// Frees ~5 KiB of internal .bss to preserve contiguous DMA headroom.
void audio_init_buffers();

// Called from the main loop; disables the amp after three seconds of inactivity.
void audio_process_amp_timeout();

// Cumulative observations survive a dropped USB line or a job shorter than the log period.
struct AudioOutputLog {
    uint32_t jobs;
    uint32_t pcmJobs;
    bool busy;
    bool ampWarm;
};
AudioOutputLog audio_output_log();
