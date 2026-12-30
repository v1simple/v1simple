#include "voice_playback_coordinator.h"

#include "ble_client.h"
#include "packet_parser.h"
#include "modules/quiet/quiet_coordinator_module.h"
#include "modules/quiet/quiet_coordinator_voice_templates.h"
#include "modules/speed_mute/speed_mute_module.h"

namespace {
constexpr uint32_t kRetryUnheardMs = 100;
constexpr uint32_t kRetryUnavailableMs = 1000;

bool matchesVoiceSource(const VoiceAction& action, const AlertData& alert) {
    const bool isPhoto = alert.band == BAND_K && alert.photoType != 0;
    return isPhoto == action.sourcePhoto && alert.band == action.sourceBand &&
           static_cast<uint16_t>(alert.frequency) == action.freq && alert.direction == action.sourceDirection;
}

// A tail drain can retire one source while another keeps the encounter open.
// Only check for disappearance here. The prepared frame still selects priority.
bool pendingVoiceSourcePresent(const VoiceAction& action, const PacketParser& parser) {
    if (action.sourceBand == BAND_LASER) return matchesVoiceSource(action, parser.getPriorityAlert());
    if (!parser.canPresentRadarTable()) return false;
    const auto& rows = parser.getAllAlerts();
    const size_t count = parser.getAlertCount();
    for (size_t i = 0; i < count; ++i) {
        if (rows[i].isValid && matchesVoiceSource(action, rows[i])) return true;
    }
    return false;
}

bool pendingVoiceActionStillCurrent(const VoiceAction& action, const V1VoiceObservation& alerts) {
    if (action.type == VoiceAction::Type::ANNOUNCE_PRIORITY ||
        action.type == VoiceAction::Type::ANNOUNCE_DIRECTION) {
        return alerts.hasPriority && matchesVoiceSource(action, alerts.priority);
    }
    for (int i = 0; i < alerts.count; ++i) {
        if (matchesVoiceSource(action, alerts.alerts[i])) {
            return true;
        }
    }
    return false;
}

} // namespace

AudioPlaybackResult submitVoicePlayback(const VoiceAction& action, const VoiceSettings& settings,
                                        AudioPlaybackReceipt& receipt) {
    AudioPlaybackResult playbackResult = AudioPlaybackResult::Unavailable;
    switch (action.type) {
    case VoiceAction::Type::ANNOUNCE_PRIORITY:
        playbackResult = try_play_frequency_voice(action.band, action.freq, action.dir,
                                                  settings.voiceAlertMode, settings.voiceDirectionEnabled,
                                                  action.bogeyCount, &receipt);
        break;

    case VoiceAction::Type::ANNOUNCE_DIRECTION:
        playbackResult = try_play_direction_only(action.dir, action.bogeyCount, &receipt);
        break;

    case VoiceAction::Type::ANNOUNCE_SECONDARY:
        playbackResult = try_play_frequency_voice(action.band, action.freq, action.dir,
                                                  settings.voiceAlertMode, settings.voiceDirectionEnabled, 1,
                                                  &receipt);
        break;

    case VoiceAction::Type::ANNOUNCE_ESCALATION:
        playbackResult = try_play_threat_escalation(action.band, action.freq, action.dir,
                                                    action.bogeyCount, action.aheadCount,
                                                    action.behindCount, action.sideCount,
                                                    settings.voiceAlertMode, settings.voiceDirectionEnabled,
                                                    settings.announceBogeyCount, &receipt);
        break;

    case VoiceAction::Type::NONE:
    default:
        break;
    }

    return playbackResult;
}

void VoicePlaybackCoordinator::begin(uint32_t currentEpisode) {
    voiceAlertLifetime_ = currentEpisode;
    awaitingDirectionTable_ = false;
    phase_ = PlaybackPhase::Idle;
}

bool VoicePlaybackCoordinator::settleVoicePlayback(uint32_t nowMs) {
    // Even after an encounter clears, wait for worker cleanup before reusing
    // the receipt. A late completion cannot commit history to a new encounter.
    if (voicePlaybackReceipt_.isOwned()) return false;
    if (phase_ != PlaybackPhase::AwaitingReceipt) return true;

    const auto state = voicePlaybackReceipt_.state.load();
    if (state == AudioPlaybackReceipt::State::FailedBeforeStart) {
        phase_ = PlaybackPhase::RetryAction;
        nextVoiceAttemptMs_ = nowMs + kRetryUnheardMs;
    } else {
        // Started or a confirmed missing clip settles the action. Cancellation
        // leaves it unheard and eligible for selection when suppression lifts.
        if (state != AudioPlaybackReceipt::State::CancelledBeforeStart) {
            voice_->commitAction(pendingVoiceAction_, voiceAcceptedAtMs_);
        }
        phase_ = PlaybackPhase::Idle;
    }
    return true;
}

bool VoicePlaybackCoordinator::retryDue(const V1VoiceObservation& alerts, uint32_t priorityId, uint32_t nowMs) {
    if (phase_ == PlaybackPhase::Idle) return true;
    // Busy/startup failure tracks a particular row. An unavailable submission
    // backs off the priority as a whole. Neither should delay a new priority.
    const bool sameTarget = pendingVoicePriorityId_ == priorityId &&
        (phase_ == PlaybackPhase::RetryPriority || pendingVoiceActionStillCurrent(pendingVoiceAction_, alerts));
    if (sameTarget && static_cast<int32_t>(nowMs - nextVoiceAttemptMs_) < 0) return false;

    // Re-select from the live frame, including current mute, count and direction.
    phase_ = PlaybackPhase::Idle;
    return true;
}

void VoicePlaybackCoordinator::submit(const VoiceAction& action, const VoiceSettings& settings,
                                      uint32_t priorityId, uint32_t nowMs) {
    pendingVoicePriorityId_ = priorityId;
    switch (playback_.submit(action, settings, voicePlaybackReceipt_)) {
    case AudioPlaybackResult::Accepted:
        pendingVoiceAction_ = action;
        phase_ = PlaybackPhase::AwaitingReceipt;
        voiceAcceptedAtMs_ = nowMs;
        voiceAcceptedLifetime_ = voiceAlertLifetime_;
        (void)settleVoicePlayback(nowMs); // The worker may already have finished.
        break;
    case AudioPlaybackResult::Busy:
        pendingVoiceAction_ = action;
        phase_ = PlaybackPhase::RetryAction;
        nextVoiceAttemptMs_ = nowMs + kRetryUnheardMs;
        break;
    case AudioPlaybackResult::Unavailable:
        phase_ = PlaybackPhase::RetryPriority;
        nextVoiceAttemptMs_ = nowMs + kRetryUnavailableMs;
        break;
    }
}

void VoicePlaybackCoordinator::servicePendingCancellation() {
    if (!hasPendingPlayback() || !parser_ || !voice_ || !ble_) return;
    if (parser_->alertLifetime() != voiceAcceptedLifetime_ ||
        !pendingVoiceSourcePresent(pendingVoiceAction_, *parser_)) {
        // The alert cleared or was replaced before its speech started.
        (void)voicePlaybackReceipt_.requestCancellation();
        return;
    }
    const DisplayState& state = parser_->getDisplayState();
    VoiceContext ctx;
    ctx.isMuted = state.muted;
    ctx.isSoftMuted = state.softMuted;
    ctx.mainVolume = state.mainVolume;
    ctx.isProxyConnected = ble_->isProxyClientConnected();
    if (quiet_) {
        // The accepted job itself supplies alert content for speed suppression.
        quiet_->applyVoicePresentation(ctx, speedMute_, /*hasAlert=*/true);
    }
    if (voice_->isContextSuppressed(ctx)) {
        (void)voicePlaybackReceipt_.requestCancellation();
    }
}

void VoicePlaybackCoordinator::onParsedPresentation(const V1VoiceObservation& observation,
                                                    const VoiceSettings& settings, uint32_t nowMs) {
    servicePendingCancellation();
    // A different live target can keep the encounter open after this
    // announcement becomes obsolete. Never reuse the receipt until the
    // worker acknowledges cancellation. A first PCM commit wins the race.
    if (hasPendingPlayback() && !pendingVoiceActionStillCurrent(pendingVoiceAction_, observation)) {
        (void)voicePlaybackReceipt_.requestCancellation();
    }
    // A queue drain can clear and reopen an encounter before we see its idle
    // frame. Re-arm voice from the parser's episode boundary, including an
    // identical frequency, without resetting cooldown on ordinary row updates.
    const uint32_t lifetime = observation.episode;
    const bool episodeChanged = lifetime != voiceAlertLifetime_;
    voiceAlertLifetime_ = lifetime;
    if (episodeChanged || observation.count == 0) {
        awaitingDirectionTable_ = false;
        phase_ = PlaybackPhase::Idle;
        voice_->clearAllState();
    }
    if (observation.count == 0) {
        return;
    }

    // Audio may reopen between radar rows. A direction from the retained
    // table would spend the voice cooldown before the new priority arrives.
    if (observation.softMuted) {
        mutedTableRevision_ = parser_->alertTableRevision();
        awaitingDirectionTable_ = true;
    } else if (awaitingDirectionTable_ && parser_->alertTableRevision() != mutedTableRevision_) {
        awaitingDirectionTable_ = false;
    }

    VoiceContext voiceCtx;
    voiceCtx.alerts = observation.alerts.data();
    voiceCtx.alertCount = observation.count;
    voiceCtx.priority = observation.hasPriority ? &observation.priority : nullptr;
    voiceCtx.isMuted = observation.muted;
    voiceCtx.isSoftMuted = observation.softMuted;
    voiceCtx.isProxyConnected = observation.proxyConnected;
    voiceCtx.mainVolume = observation.mainVolume;
    voiceCtx.isSuppressed = false;
    voiceCtx.now = nowMs;

    voice_->observeAlerts(voiceCtx);
    if (!settleVoicePlayback(nowMs)) return;

    if (quiet_) {
        quiet_->applyVoicePresentation(voiceCtx, speedMute_, observation.hasPriority);
    }

    const auto& priority = observation.priority;
    const uint32_t priorityId = observation.hasPriority
        ? VoiceModule::makeAlertId(priority.band, static_cast<uint16_t>(priority.frequency),
                                   priority.band == BAND_K && priority.photoType != 0)
        : 0;
    if (!retryDue(observation, priorityId, nowMs)) return;

    const VoiceAction action = voice_->selectObservedAction(voiceCtx);
    if (!action.hasAction()) return;
    if (awaitingDirectionTable_ && action.type == VoiceAction::Type::ANNOUNCE_DIRECTION) return;
    submit(action, settings, priorityId, nowMs);
}
