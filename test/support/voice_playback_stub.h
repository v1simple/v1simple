#pragma once

// Model an immediate worker start only for an accepted submission.
// Rejected attempts are observable but leave the caller's receipt alone.
static AudioPlaybackResult g_voicePlaybackResult = AudioPlaybackResult::Accepted;
static int g_voicePlaybackAttempts = 0;
static int g_escalationPlaybackAttempts = 0;
static uint16_t g_lastVoiceFrequency = 0;
static AlertBand g_lastVoiceBand = AlertBand::KA;

static void resetVoicePlayback() {
    g_voicePlaybackResult = AudioPlaybackResult::Accepted;
    g_voicePlaybackAttempts = 0;
    g_escalationPlaybackAttempts = 0;
    g_lastVoiceFrequency = 0;
    g_lastVoiceBand = AlertBand::KA;
}

static AudioPlaybackResult recordVoiceAttempt(AudioPlaybackReceipt* receipt) {
    ++g_voicePlaybackAttempts;
    if (receipt && g_voicePlaybackResult == AudioPlaybackResult::Accepted) {
        receipt->state.store(AudioPlaybackReceipt::State::Started);
    }
    return g_voicePlaybackResult;
}

void play_frequency_voice(AlertBand,
                          uint16_t,
                          AlertDirection,
                          VoiceAlertMode,
                          bool,
                          uint8_t) {}
void play_direction_only(AlertDirection, uint8_t) {}
void play_threat_escalation(AlertBand, uint16_t, AlertDirection, uint8_t, uint8_t, uint8_t, uint8_t) {}
AudioPlaybackResult try_play_frequency_voice(AlertBand band, uint16_t freq, AlertDirection, VoiceAlertMode, bool,
                                             uint8_t, AudioPlaybackReceipt* receipt) {
    g_lastVoiceBand = band;
    g_lastVoiceFrequency = freq;
    return recordVoiceAttempt(receipt);
}
AudioPlaybackResult try_play_direction_only(AlertDirection, uint8_t, AudioPlaybackReceipt* receipt) {
    return recordVoiceAttempt(receipt);
}
AudioPlaybackResult try_play_threat_escalation(AlertBand band, uint16_t freq, AlertDirection, uint8_t, uint8_t, uint8_t,
                                               uint8_t, VoiceAlertMode, bool, bool, AudioPlaybackReceipt* receipt) {
    ++g_escalationPlaybackAttempts;
    g_lastVoiceBand = band;
    g_lastVoiceFrequency = freq;
    return recordVoiceAttempt(receipt);
}
