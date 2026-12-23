#include "quiet_coordinator_module.h"

#ifndef UNIT_TEST
#include "../../ble_client.h"
#include "../../packet_parser.h"
#else
#include "../../../test/mocks/ble_client.h"
#include "../../../test/mocks/packet_parser.h"
#endif

namespace {
V1CommandOwner commandOwnerFor(QuietOwner owner) {
    switch (owner) {
    case QuietOwner::SpeedVolume: return V1CommandOwner::SpeedVolume;
    case QuietOwner::VolumeFade: return V1CommandOwner::VolumeFade;
    case QuietOwner::TapGesture: return V1CommandOwner::TapGesture;
    case QuietOwner::WifiCommand: return V1CommandOwner::WifiCommand;
    case QuietOwner::AutoPush: return V1CommandOwner::AutoPush;
    case QuietOwner::InTheBox: return V1CommandOwner::InTheBox;
    default: return V1CommandOwner::Legacy;
    }
}
}

const char* quietOwnerName(const QuietOwner owner) {
    switch (owner) {
    case QuietOwner::None:
        return "none";
    case QuietOwner::SpeedVolume:
        return "speed_volume";
    case QuietOwner::VolumeFade:
        return "volume_fade";
    case QuietOwner::TapGesture:
        return "tap_gesture";
    case QuietOwner::WifiCommand:
        return "wifi_command";
    case QuietOwner::AutoPush:
        return "auto_push";
    case QuietOwner::InTheBox:
        return "in_the_box";
    default:
        return "unknown";
    }
}

void QuietCoordinatorModule::begin(V1BLEClient* bleClient, PacketParser* parser) {
    ble_ = bleClient;
    parser_ = parser;
    volumeProxyEpoch_ = muteProxyEpoch_ = ble_ ? ble_->proxyConnectionEpoch() : 0;
    volumeDetectorAddress_[0] = '\0';
    reset();
}

void QuietCoordinatorModule::reset() {
    inTheBoxMuteInFlight_ = false;
    inTheBoxRecoveryPending_ = false;
    desired_ = QuietDesiredState{};
    committed_ = QuietCommittedState{};
    presentation_ = QuietPresentationState{};

    driverVolumeChosen_ = false;
    resetVolumeState();
    resetInTheBoxSession();

    syncCommittedState();
}

bool QuietCoordinatorModule::phoneConnected() const {
    return ble_ && (ble_->isProxyClientConnected() || ble_->hasActiveProxyPhoneSession());
}

bool QuietCoordinatorModule::phoneTookControl(uint32_t& observedEpoch) const {
    if (!ble_) return false;
    // A complete phone session can fall between two local policy ticks.
    const uint32_t epoch = ble_->proxyConnectionEpoch();
    const bool changed = epoch != observedEpoch;
    observedEpoch = epoch;
    return changed || phoneConnected();
}

void QuietCoordinatorModule::resetVolumeState() {
    if (ble_) {
        if (ble_->commandInFlight(V1CommandOwner::SpeedVolume)) ble_->cancelCommand(V1CommandOwner::SpeedVolume);
        if (ble_->commandInFlight(V1CommandOwner::VolumeFade)) ble_->cancelCommand(V1CommandOwner::VolumeFade);
    }
    desired_.volumeOwner = QuietOwner::None;
    desired_.volumePending = false;
    desired_.volume = 0xFF;
    desired_.muteVolume = 0;
    presentation_.activeVolumeOwner = QuietOwner::None;
    presentation_.speedVolZeroActive = false;

    speedVolActive_ = false;
    awaitingLateRestore_ = false;
    immediateZeroSent_ = false;
    speedVolumeEpisode_.reset();
    speedChoice_ = SpeedVolumeChoice::Automatic;
    speedVolSavedOriginal_ = 0xFF;
    speedVolSavedMuteVol_ = 0;
    speedVolBaselineUpdated_ = false;
    pendingSpeedVolRestoreVol_ = 0xFF;
    pendingSpeedVolRestoreMuteVol_ = 0;
    pendingSpeedVolRestoreLastRetryMs_ = 0;
    speedRestoreSent_ = false;
    immediateRestoreSent_ = false;
    speedRestoreHintInvalidated_ = false;
    speedReleaseWaitMs_.reset();
    speedVolLastRetryMs_ = 0;
    pendingFadeAction_ = false;
    pendingFadeVolume_ = 0;
    pendingFadeMuteVolume_ = 0;
    pendingFadeFrequency_ = 0;
    pendingFadeLaser_ = false;
    pendingFadeLastAttemptMs_ = 0;
    pendingFadeSession_ = 0;
    fadeWriteRevision_ = 0;
    fadeWriteIngress_ = 0;
    fadeAuthorityWriteRevision_ = 0;
    fadeAuthoritySession_ = 0;
    fadeAlertLifetimeKnown_ = false;
    autoPushVolumeTransactionActive_ = false;
}

bool QuietCoordinatorModule::hasLiveFadeInput(uint32_t nowMs) const {
    // A display-only laser is authoritative without a radar table.
    return ble_->hasContinuousV1AlertInput() &&
           ((parser_->getDisplayState().activeBands & BAND_LASER) || parser_->hasFreshAlertTable(nowMs));
}

bool QuietCoordinatorModule::fadeOwnerChanged(uint32_t session) const {
    // An old reduction can finish while its restore is waiting for the
    // command slot. Its own receipt must not revoke that restore.
    return fadeAuthoritySession_ == session && fadeAuthorityWriteRevision_ != ble_->volumeWriteRevision() &&
           !ble_->lastVolumeWriteWasWithdrawnFade() && desired_.volumeOwner != QuietOwner::SpeedVolume;
}

bool QuietCoordinatorModule::consumeFadeAlertEnd() {
    const uint32_t lifetime = parser_->alertLifetime();
    const uint32_t session = ble_ ? ble_->sessionGeneration() : 0;
    const uint32_t transitions = lifetime - fadeAlertLifetime_;
    // A single transition ending in alerts is only a start. Two or more
    // transitions include a clear even when the queue's final state is live.
    // Session resets are separate: same-detector reconnects retain recovery.
    const bool ended = fadeAlertLifetimeKnown_ && session == fadeAlertSession_ &&
                       (transitions > 1 || (transitions == 1 && !parser_->hasAlerts()));
    fadeAlertLifetime_ = lifetime;
    fadeAlertSession_ = session;
    fadeAlertLifetimeKnown_ = true;
    return ended;
}

void QuietCoordinatorModule::syncCommittedState() {
    committed_.connected = ble_ ? ble_->isConnected() : false;
    committed_.hasDisplayState = false;
    committed_.muted = false;
    committed_.mainVolume = 0;
    committed_.muteVolume = 0;

    if (parser_) {
        const DisplayState& state = parser_->getDisplayState();
        committed_.hasDisplayState = true;
        committed_.muted = state.muted;
        committed_.mainVolume = state.mainVolume;
        committed_.muteVolume = state.muteVolume;
        presentation_.effectiveMuted = state.muted;
    } else {
        presentation_.effectiveMuted = false;
    }

    refreshPendingState();
}

void QuietCoordinatorModule::refreshPendingState() {
    // Command convergence follows the audio gate; the debounced mute LED
    // remains a separate presentation input.
    if (desired_.mutePending && parser_ && parser_->getDisplayState().softMuted == desired_.mute) {
        desired_.mutePending = false;
    }
    if (desired_.volumePending && committed_.hasDisplayState && committed_.mainVolume == desired_.volume &&
        committed_.muteVolume == desired_.muteVolume) {
        desired_.volumePending = false;
    }
}

QuietCommittedState QuietCoordinatorModule::getCommittedState() {
    syncCommittedState();
    return committed_;
}

bool QuietCoordinatorModule::sendMute(QuietOwner owner, bool muted) {
    return sendMuteResult(owner, muted) == SendResult::SENT;
}

SendResult QuietCoordinatorModule::sendMuteResult(QuietOwner owner, bool muted) {
    if (phoneConnected()) return SendResult::FAILED;
    syncCommittedState();

    desired_.muteOwner = owner;
    desired_.mute = muted;
    desired_.mutePending = parser_ ? (parser_->getDisplayState().softMuted != muted) : true;

    if (!ble_) {
        return SendResult::FAILED;
    }

    V1BLEClient::CommandScope commandScope(*ble_, commandOwnerFor(owner));
    const SendResult result = ble_->setMuteResult(muted);
    if (owner != QuietOwner::InTheBox &&
        (result == SendResult::SENT || (muted && result == SendResult::IN_FLIGHT))) {
        // A deferred manual command has not displaced the automatic write.
        // An admitted manual mute owns the choice; an unmute must complete
        // before it can discharge recovery of a possibly applied old mute.
        inTheBoxMuteInFlight_ = false;
        inTheBoxRecoveryPending_ = false;
    }
    if (result == SendResult::SENT) {
        presentation_.activeMuteOwner = muted ? owner : QuietOwner::None;
        if (owner != QuietOwner::InTheBox) {
            // An explicit local mute/unmute supersedes our pending command.
            // Never release a later manual mute as though it were our own.
            inTheBoxOwnsMute_ = false;
            inTheBoxMuteConfirmed_ = false;
            recordInTheBoxManualOverride(static_cast<uint32_t>(millis()));
            inTheBoxInsidePending_ = false;
            inTheBoxCommandPending_ = false;
            inTheBoxAttempted_ = false;
            inTheBoxSuppressVoice_ = false;
        }
    }
    return result;
}

InTheBoxDecision QuietCoordinatorModule::observeInTheBoxTable(uint32_t nowMs) {
    // A newer lamp image can contradict an otherwise recent complete table.
    if (!ble_->hasContinuousV1AlertInput() || !parser_->hasFreshAlertTable(nowMs) ||
        !parser_->canPresentRadarTable()) return {};
    const auto& alerts = parser_->getAllAlerts();
    return inTheBox_.process(inTheBoxSettings_, alerts.data(), static_cast<size_t>(parser_->getAlertCount()),
                             (parser_->getDisplayState().activeBands & BAND_LASER) != 0);
}

void QuietCoordinatorModule::recordInTheBoxManualOverride(uint32_t nowMs) {
    // Capture the target at the decision, even if both the tap and a clear
    // arrive between policy ticks. Matching detail may follow a lamp-only tap.
    inTheBoxManualOverride_ = parser_ && parser_->hasManualMuteTarget();
    if (!inTheBoxManualOverride_) return;
    inTheBoxManualOverrideLifetime_ = parser_->manualMuteLifetime();
    // This table may have arrived after the last policy tick. Remember its
    // encounters without acting on them so the next tick cannot undo a tap
    // or a phone's mute merely because local control resumed.
    const uint32_t lifetime = parser_->alertLifetime();
    if (inTheBoxLifetimeKnown_ && lifetime != inTheBoxLifetime_) inTheBox_.reset();
    inTheBoxLifetime_ = lifetime;
    inTheBoxLifetimeKnown_ = true;
    (void)observeInTheBoxTable(nowMs);
}

void QuietCoordinatorModule::cancelInTheBoxCommand() {
    if (inTheBoxMuteInFlight_ && volumeDetectorAddress_[0] != '\0') inTheBoxRecoveryPending_ = true;
    inTheBoxMuteInFlight_ = false;
    if (ble_ && ble_->commandInFlight(V1CommandOwner::InTheBox)) ble_->cancelCommand(V1CommandOwner::InTheBox);
}

void QuietCoordinatorModule::resetInTheBoxSession() {
    cancelInTheBoxCommand();
    inTheBoxSettings_ = V1InTheBoxSettings{};
    inTheBox_.reset();
    inTheBoxSession_ = 0;
    inTheBoxLifetimeKnown_ = false;
    inTheBoxOwnsMute_ = false;
    inTheBoxManualOverride_ = false;
    inTheBoxInsidePending_ = false;
    inTheBoxCommandPending_ = false;
    inTheBoxCommandSent_ = false;
    inTheBoxMuteConfirmed_ = false;
    inTheBoxAttempted_ = false;
    inTheBoxSuppressVoice_ = false;
    if (presentation_.activeMuteOwner == QuietOwner::InTheBox) {
        presentation_.activeMuteOwner = QuietOwner::None;
    }
}

void QuietCoordinatorModule::setInTheBoxSettings(const V1InTheBoxSettings& settings,
                                                uint32_t sessionGeneration) {
    cancelInTheBoxCommand();
    if (sessionGeneration != inTheBoxSession_) resetInTheBoxSession();
    inTheBoxSettings_ = isValidV1InTheBoxSettings(settings) ? settings : V1InTheBoxSettings{};
    inTheBoxSession_ = sessionGeneration;
    inTheBoxLifetimeKnown_ = false;
    inTheBox_.reset();
    inTheBoxManualOverride_ = false;
    inTheBoxInsidePending_ = false;
    inTheBoxCommandPending_ = false;
    inTheBoxAttempted_ = false;
    // Preserve same-session mute ownership so disabling/changing this policy
    // can release the mute we already sent to that detector.
}

void QuietCoordinatorModule::processInTheBox(uint32_t nowMs) {
    inTheBoxSuppressVoice_ = false;
    if (!ble_ || !parser_) return;
    if (!ble_->isConnected() || ble_->sessionGeneration() != inTheBoxSession_) {
        resetInTheBoxSession();
        return;
    }
    if (phoneTookControl(muteProxyEpoch_)) {
        cancelInTheBoxCommand();
        inTheBoxRecoveryPending_ = false;
        // The connected phone owns the detector. Do not queue a command that
        // could unexpectedly take effect when the phone disconnects.
        inTheBoxOwnsMute_ = false;
        inTheBoxInsidePending_ = false;
        inTheBoxCommandPending_ = false;
        recordInTheBoxManualOverride(nowMs);
        inTheBoxAttempted_ = false;
        if (presentation_.activeMuteOwner == QuietOwner::InTheBox)
            presentation_.activeMuteOwner = QuietOwner::None;
        return;
    }

    const auto& state = parser_->getDisplayState();
    const auto& observation = parser_->displayOnObservation();
    if (!observation.available) return;

    if (inTheBoxManualOverride_ && inTheBoxManualOverrideLifetime_ != parser_->manualMuteLifetime()) {
        inTheBoxManualOverride_ = false;
    }
    const uint32_t lifetime = parser_->alertLifetime();
    const bool lifetimeChanged = inTheBoxLifetimeKnown_ && lifetime != inTheBoxLifetime_;
    if (lifetimeChanged) {
        // The queue can deliver a clear and a new encounter in one drain.
        // A detailed-table boundary retires the old inside-seen identity.
        inTheBox_.reset();
        inTheBoxInsidePending_ = false;
        if (ble_->commandInFlight(V1CommandOwner::InTheBox)) {
            cancelInTheBoxCommand();
            inTheBoxCommandPending_ = false;
            inTheBoxAttempted_ = false;
            if (!ble_->isConnected()) return;
        }
    }
    inTheBoxLifetime_ = lifetime;
    inTheBoxLifetimeKnown_ = true;

    // Confirm only from a later canonical display packet, using the actual
    // audio-mute bit (isSoft), rather than the debounced screen icon.
    // Confirmation of an earlier send must not abandon an identical retry.
    // Keep polling it until the command owner has harvested its completion.
    if (inTheBoxCommandPending_ && inTheBoxCommandSent_ &&
        !ble_->commandInFlight(V1CommandOwner::InTheBox) &&
        observation.revision != inTheBoxCommandRevision_ &&
        static_cast<int32_t>(observation.ingressSequence - inTheBoxCommandIngress_) > 0 &&
        state.softMuted == inTheBoxCommandMute_) {
        inTheBoxCommandPending_ = false;
        inTheBoxCommandSent_ = false;
        inTheBoxMuteConfirmed_ = inTheBoxCommandMute_;
        if (!inTheBoxCommandMute_) {
            inTheBoxRecoveryPending_ = false;
            inTheBoxOwnsMute_ = false;
            inTheBoxInsidePending_ = false;
        }
    }
    if (inTheBoxOwnsMute_ && inTheBoxMuteConfirmed_ && !state.softMuted &&
        !inTheBoxCommandPending_ && !lifetimeChanged) {
        // A later detector-side unmute wins too. The protocol cannot tell us
        // whether it came from its button or its own alert logic; re-muting
        // either would override newly observed detector behavior.
        inTheBoxOwnsMute_ = false;
        inTheBoxMuteConfirmed_ = false;
        recordInTheBoxManualOverride(nowMs);
        if (presentation_.activeMuteOwner == QuietOwner::InTheBox)
            presentation_.activeMuteOwner = QuietOwner::None;
    }

    // Missing/stale data may release our mute, but cannot trigger inside-unmute.
    const auto decision = inTheBoxSuspended_ ? InTheBoxDecision{} : observeInTheBoxTable(nowMs);
    inTheBoxInsidePending_ = decision.anyInsideUnmuteEligible &&
                            (inTheBoxInsidePending_ || decision.newInsideUnmute);

    bool haveTarget = false;
    bool targetMute = false;
    const bool inFlight = ble_->commandInFlight(V1CommandOwner::InTheBox);
    const bool ownsOrSendingMute = inTheBoxOwnsMute_ || (inFlight && inTheBoxCommandMute_);
    // A fresh unmuted observation resolves the ambiguity without a write.
    // Otherwise release our possible old mute before admitting policy again.
    if (inTheBoxRecoveryPending_ && !state.softMuted && !inFlight)
        inTheBoxRecoveryPending_ = false;
    if (inTheBoxRecoveryPending_) {
        haveTarget = true;
    } else if (ownsOrSendingMute && !decision.allOutsideMuteEligible) {
        haveTarget = true;
    } else if (inTheBoxInsidePending_) {
        haveTarget = true;
    } else if (decision.allOutsideMuteEligible && !inTheBoxManualOverride_ &&
               (ownsOrSendingMute || !state.softMuted)) {
        haveTarget = true;
        targetMute = true;
    }
    inTheBoxSuppressVoice_ = haveTarget && targetMute;

    if (!haveTarget) {
        if (inFlight) cancelInTheBoxCommand();
        inTheBoxCommandPending_ = false;
        inTheBoxAttempted_ = false;
        return;
    }
    if (!inTheBoxCommandPending_ && targetMute && state.softMuted) return;
    if (!inTheBoxCommandPending_ || targetMute != inTheBoxCommandMute_) {
        // A reversal is immediate, even inside the retry interval. A queued
        // outside-mute must not outlive the arrival of an inside/laser alert.
        if (inFlight) {
            cancelInTheBoxCommand();
            if (!ble_->isConnected()) return;
        }
        inTheBoxCommandPending_ = true;
        inTheBoxCommandMute_ = targetMute;
        inTheBoxCommandSent_ = false;
        inTheBoxAttempted_ = false;
    }
    if (!inTheBoxCommandSent_ && !inFlight && state.softMuted == targetMute && !inTheBoxOwnsMute_) {
        inTheBoxCommandPending_ = false;
        inTheBoxInsidePending_ = false;
        return;
    }
    if (inTheBoxAttempted_ && static_cast<uint32_t>(nowMs - inTheBoxLastAttemptMs_) < IN_THE_BOX_RETRY_MS)
        return;
    inTheBoxAttempted_ = true;
    inTheBoxLastAttemptMs_ = nowMs;
    if (!inFlight) inTheBoxCommandRevision_ = observation.revision;
    const SendResult result = sendMuteResult(QuietOwner::InTheBox, targetMute);
    if (result == SendResult::IN_FLIGHT && targetMute) inTheBoxMuteInFlight_ = true;
    if (result == SendResult::SENT) {
        inTheBoxMuteInFlight_ = false;
        inTheBoxCommandSent_ = true;
        inTheBoxCommandIngress_ = ble_->commandIngressBoundary(V1CommandOwner::InTheBox);
        if (targetMute) inTheBoxOwnsMute_ = true;
    } else if (result == SendResult::FAILED && inTheBoxMuteInFlight_) {
        cancelInTheBoxCommand();
    }
}

bool QuietCoordinatorModule::sendVolume(QuietOwner owner, uint8_t volume, uint8_t muteVolume) {
    return sendVolumeResult(owner, volume, muteVolume) == SendResult::SENT;
}

SendResult QuietCoordinatorModule::sendVolumeResult(QuietOwner owner, uint8_t volume, uint8_t muteVolume) {
    if (phoneConnected()) return SendResult::FAILED;
    syncCommittedState();

    if (autoPushVolumeTransactionActive_ && owner != QuietOwner::AutoPush) {
        return SendResult::NOT_YET;
    }

    desired_.volumeOwner = owner;
    desired_.volume = volume;
    desired_.muteVolume = muteVolume;
    desired_.volumePending =
        committed_.hasDisplayState ? (committed_.mainVolume != volume || committed_.muteVolume != muteVolume) : true;

    if (!ble_) {
        return SendResult::FAILED;
    }

    V1BLEClient::CommandScope commandScope(*ble_, commandOwnerFor(owner));
    std::optional<uint32_t> fadeThroughMs;
    if (owner == QuietOwner::VolumeFade && pendingFadeAction_) {
        fadeThroughMs = pendingFadeLaser_ ? pendingFadeLastAttemptMs_ + PacketParser::kAlertRowFreshnessMs
                                          : parser_->alertTableFreshThroughMs();
    }
    const SendResult result = ble_->setVolumeResult(volume, muteVolume, 0, fadeThroughMs);
    if (result == SendResult::SENT) {
        presentation_.activeVolumeOwner = owner;
    }
    return result;
}

bool QuietCoordinatorModule::beginAutoPushVolumeTransaction() {
    if (phoneConnected() || autoPushVolumeTransactionActive_ || !canApplyAutoPushVolumeExactly()) return false;
    autoPushVolumeTransactionActive_ = true;
    return true;
}

void QuietCoordinatorModule::endAutoPushVolumeTransaction(bool verified) {
    autoPushVolumeTransactionActive_ = false;
    if (verified) {
        driverVolumeChosen_ = false;
        speedChoice_ = SpeedVolumeChoice::Automatic;
    } else if (driverVolumeChosen_ && desired_.volumeOwner == QuietOwner::AutoPush) {
        // An unverified profile must not replace the driver's restore pair.
        desired_.volumeOwner = QuietOwner::None;
        desired_.volumePending = false;
        if (presentation_.activeVolumeOwner == QuietOwner::AutoPush)
            presentation_.activeVolumeOwner = QuietOwner::None;
    }
}

bool QuietCoordinatorModule::sendAutoPushVolume(uint8_t volume, uint8_t muteVolume) {
    return sendAutoPushVolume(volume, muteVolume, 0);
}

bool QuietCoordinatorModule::sendAutoPushVolume(uint8_t volume, uint8_t muteVolume, uint8_t aux0) {
    return sendAutoPushVolumeResult(volume, muteVolume, aux0) == SendResult::SENT;
}

SendResult QuietCoordinatorModule::sendAutoPushVolumeResult(uint8_t volume, uint8_t muteVolume, uint8_t aux0) {
    if (phoneConnected()) return SendResult::FAILED;
    if (volume > 9 || muteVolume > 9) {
        return SendResult::FAILED;
    }

    syncCommittedState();
    if (!ble_) return SendResult::FAILED;
    V1BLEClient::CommandScope commandScope(*ble_, V1CommandOwner::AutoPush);
    if (!speedVolActive_) {
        const uint32_t session = ble_->sessionGeneration();
        const SendResult result = ble_->setVolumeResult(volume, muteVolume, aux0);
        if (result != SendResult::SENT) return result;
        const uint32_t ingress = ble_->commandIngressBoundary(V1CommandOwner::AutoPush);
        // A deferred or failed Apply did not change the detector. Preserve
        // its baseline so later speed-volume restoration cannot apply a pair
        // that this transaction never transmitted.
        if (pendingSpeedVolRestoreVol_ != 0xFF) {
            setPendingSpeedRestore(volume, muteVolume);
            // This successful app write is newer than any already queued
            // canonical observation. Only subsequent choices may retire it.
            speedRestoreObservationSession_ = session;
            speedRestoreObservationIngress_ = ingress;
            immediateRestoreSent_ = false;
            noteSpeedRestoreSent(session, ingress);
            speedVolBaselineUpdated_ = true;
        }
        if (!autoPushVolumeTransactionActive_) {
            driverVolumeChosen_ = false;
            speedChoice_ = SpeedVolumeChoice::Automatic;
        }
        desired_.volumeOwner = QuietOwner::AutoPush;
        desired_.volume = volume;
        desired_.muteVolume = muteVolume;
        desired_.volumePending = true;
        presentation_.activeVolumeOwner = QuietOwner::AutoPush;
        return SendResult::SENT;
    }

    // REQWRITEVOLUME is atomic. Keep the temporary speed-mute main volume on
    // the detector while replacing the baseline pair that will be restored.
    const uint8_t temporaryVolume = desired_.volume <= 9 ? desired_.volume : committed_.mainVolume;
    const SendResult result = ble_->setVolumeResult(temporaryVolume, muteVolume, aux0);
    if (result != SendResult::SENT) {
        return result;
    }

    beginSpeedDropObservation(ble_->commandIngressBoundary(V1CommandOwner::AutoPush));
    speedVolSavedOriginal_ = volume;
    speedVolSavedMuteVol_ = muteVolume;
    speedVolBaselineUpdated_ = true;
    desired_.volumeOwner = QuietOwner::SpeedVolume;
    desired_.volume = temporaryVolume;
    desired_.muteVolume = muteVolume;
    desired_.volumePending =
        !committed_.hasDisplayState || committed_.mainVolume != temporaryVolume || committed_.muteVolume != muteVolume;
    presentation_.activeVolumeOwner = QuietOwner::SpeedVolume;
    return SendResult::SENT;
}

void QuietCoordinatorModule::beginSpeedDropObservation(uint32_t ingress) {
    awaitingLateRestore_ = false;
    immediateZeroSent_ = false;
    speedDropIngress_ = ingress;
    speedDropPriorVolume_ = committed_.mainVolume;
    speedDropPriorMuteVolume_ = committed_.muteVolume;
}

void QuietCoordinatorModule::submitSpeedDrop(uint32_t nowMs, uint8_t volume) {
    speedVolLastRetryMs_ = nowMs;
    awaitingLateRestore_ = false;
    const bool harvesting = ble_->commandInFlight(V1CommandOwner::SpeedVolume);
    speedDropSession_ = ble_->sessionGeneration();
    const bool sent = sendVolume(QuietOwner::SpeedVolume, volume, speedVolSavedMuteVol_);
    immediateZeroSent_ = sent && !harvesting && volume == 0;
    speedDropWriteRevision_ = ble_->volumeWriteRevision();
}

bool QuietCoordinatorModule::speedDropDue(uint32_t nowMs) const {
    // Only a successful immediate zero needs extra time for the next panel.
    const bool awaitingPanel = immediateZeroSent_ && speedDropSession_ == ble_->sessionGeneration() &&
        speedDropWriteRevision_ == ble_->volumeWriteRevision() && !ble_->volumeWriteRejected(speedDropWriteRevision_);
    return nowMs - speedVolLastRetryMs_ >= (awaitingPanel ? SPEED_VOL_FEEDBACK_MS : SPEED_VOL_RETRY_INTERVAL_MS);
}

bool QuietCoordinatorModule::speedRestoreWriteCurrent() const {
    return speedRestoreSentSession_ == ble_->sessionGeneration() &&
        speedRestoreWriteRevision_ == ble_->volumeWriteRevision() && !ble_->volumeWriteRejected(speedRestoreWriteRevision_);
}

bool QuietCoordinatorModule::speedVolumeChangedByDriver(uint32_t nowMs) {
    if (awaitingLateRestore_ && !speedRestoreWriteCurrent()) {
        awaitingLateRestore_ = false;
        speedDropPriorVolume_ = 0xFF;
    }
    uint8_t main = 0, muted = 0;
    uint32_t ingress = 0;
    if (!parser_->copyLatestCanonicalCurrentVolume(main, muted, &ingress) ||
        static_cast<int32_t>(ingress - speedDropIngress_) <= 0) return false;

    // Until the reduction is observed, repeated reports of the starting pair
    // can be delayed feedback. Afterward even a turn back to that pair wins.
    if (main == desired_.volume && muted == desired_.muteVolume) {
        // On re-entry these may still be panels from the preceding drop.
        if (nowMs - speedVolLastRetryMs_ >= SPEED_VOL_FEEDBACK_MS) awaitingLateRestore_ = false;
        if (!awaitingLateRestore_) speedDropPriorVolume_ = 0xFF;
    } else if (main != speedDropPriorVolume_ || muted != speedDropPriorMuteVolume_) {
        return true;
    }
    speedDropIngress_ = ingress;
    return false;
}

bool QuietCoordinatorModule::changedAfterSpeedRestore() {
    if (speedChoice_ != SpeedVolumeChoice::Restored) return false;
    // After a confirmed restore, listen only to this detector and this write.
    // A new app or fade command is not evidence of a knob turn.
    if (ble_->sessionGeneration() != speedRestoreObservationSession_ ||
        ble_->volumeWriteRevision() != speedRestoreWriteRevision_ ||
        ble_->volumeWriteRejected(speedRestoreWriteRevision_)) {
        speedChoice_ = SpeedVolumeChoice::Automatic;
        return false;
    }
    uint8_t main = 0, muted = 0;
    uint32_t ingress = 0;
    return parser_->copyLatestCanonicalCurrentVolume(main, muted, &ingress) &&
           static_cast<int32_t>(ingress - speedRestoreObservationIngress_) > 0 &&
           (main != restoredMainVolume_ || muted != restoredMuteVolume_);
}

bool QuietCoordinatorModule::speedRestoreDueWithoutPacket(uint32_t nowMs, bool wantsMute) {
    if (wantsMute || !speedVolActive_) {
        speedReleaseWaitMs_.reset();
        return !wantsMute && pendingSpeedVolRestoreVol_ != 0xFF;
    }
    // Give the next parsed pair one normal retry interval to arrive before
    // releasing a speed override during a gap in detector traffic.
    if (!speedReleaseWaitMs_) speedReleaseWaitMs_ = nowMs;
    return nowMs - *speedReleaseWaitMs_ >= SPEED_VOL_RETRY_INTERVAL_MS;
}

bool QuietCoordinatorModule::retryPendingSpeedVolRestore(const uint32_t nowMs) {
    syncCommittedState();
    reconcilePendingSpeedRestore();
    if (pendingSpeedVolRestoreVol_ == 0xFF || !ble_ || !parser_) {
        return false;
    }

    // A deferred or accepted write is still owed until the canonical pair
    // converges. Time spent in protocol holdoff cannot release that ownership.
    if (!parser_->getDisplayState().hasVolumeData || !committed_.connected) return true;
    // A short write without response can finish before the next panel arrives.
    // Keep the normal cadence for worker completion, rejection and failed sends.
    const bool awaitingPanel = immediateRestoreSent_ && speedRestoreSent_ && speedRestoreWriteCurrent();
    const uint32_t interval = awaitingPanel ? SPEED_VOL_FEEDBACK_MS : SPEED_VOL_RETRY_INTERVAL_MS;
    if (nowMs - pendingSpeedVolRestoreLastRetryMs_ >= interval) submitPendingSpeedRestore(nowMs);
    return true;
}

void QuietCoordinatorModule::submitPendingSpeedRestore(uint32_t nowMs) {
    pendingSpeedVolRestoreLastRetryMs_ = nowMs;
    const uint32_t session = ble_->sessionGeneration();
    const bool harvesting = ble_->commandInFlight(V1CommandOwner::SpeedVolume);
    const bool sent = sendVolume(QuietOwner::SpeedVolume, pendingSpeedVolRestoreVol_, pendingSpeedVolRestoreMuteVol_);
    immediateRestoreSent_ = sent && !harvesting;
    if (sent) noteSpeedRestoreSent(session, ble_->commandIngressBoundary(V1CommandOwner::SpeedVolume));
}

void QuietCoordinatorModule::setPendingSpeedRestore(uint8_t volume, uint8_t muteVolume) {
    if (pendingSpeedVolRestoreVol_ == 0xFF && ble_) {
        // Preserve the temporary pair separately from the baseline. Delayed
        // reduction feedback still permits a retry; a later different atomic
        // pair belongs to the driver, even when restoration was deferred.
        speedRestoreReducedVolume_ = desired_.volume;
        speedRestoreReducedMuteVolume_ = desired_.muteVolume;
        speedRestorePreviousVolume_ = awaitingLateRestore_ ? speedDropPriorVolume_ : 0xFF;
        speedRestorePreviousMuteVolume_ = speedDropPriorMuteVolume_;
        awaitingLateRestore_ = false;
        speedRestoreObservationSession_ = ble_->sessionGeneration();
        speedRestoreObservationIngress_ = ble_->latestV1NotificationIngressSequence();
    }
    if (ble_) speedRestoreWriteRevision_ = ble_->volumeWriteRevision();
    if (pendingSpeedVolRestoreVol_ != volume || pendingSpeedVolRestoreMuteVol_ != muteVolume) {
        if (ble_ && ble_->commandInFlight(V1CommandOwner::SpeedVolume))
            ble_->cancelCommand(V1CommandOwner::SpeedVolume);
        if (speedRestoreSent_) {
            // Fade clear or a newer app pair can replace an accepted restore.
            // Its late echo is still our own write, not a manual choice.
            speedRestorePreviousVolume_ = pendingSpeedVolRestoreVol_;
            speedRestorePreviousMuteVolume_ = pendingSpeedVolRestoreMuteVol_;
        }
        speedRestoreSent_ = false;
    }
    pendingSpeedVolRestoreVol_ = volume;
    pendingSpeedVolRestoreMuteVol_ = muteVolume;
}

void QuietCoordinatorModule::noteSpeedRestoreSent(uint32_t sessionGeneration, uint32_t ingressBoundary) {
    speedRestoreWriteRevision_ = ble_->volumeWriteRevision();
    if (!speedRestoreSent_ || speedRestoreSentSession_ != sessionGeneration) {
        speedRestoreSent_ = true;
        speedRestoreSentSession_ = sessionGeneration;
        speedRestoreSentIngress_ = ingressBoundary;
    }
}

void QuietCoordinatorModule::reconcilePendingSpeedRestore(bool allowConfirmation) {
    if (pendingSpeedVolRestoreVol_ == 0xFF || !ble_ || !parser_ || !committed_.connected) return;

    const uint32_t session = ble_->sessionGeneration();
    // Same-detector reconnects retain the obligation but require observations
    // from their new session. The parser invalidates its pair at session open.
    const bool newSession = session != speedRestoreObservationSession_;
    const bool newerWriter = !newSession && ble_->volumeWriteRevision() != speedRestoreWriteRevision_;
    uint8_t mainVolume = 0, muteVolume = 0;
    uint32_t ingress = 0;
    const bool fresh = parser_->copyLatestCanonicalCurrentVolume(mainVolume, muteVolume, &ingress) &&
        (newSession || static_cast<int32_t>(ingress - speedRestoreObservationIngress_) > 0);
    const bool atTarget = mainVolume == pendingSpeedVolRestoreVol_ && muteVolume == pendingSpeedVolRestoreMuteVol_;
    const bool atReduction = mainVolume == speedRestoreReducedVolume_ && muteVolume == speedRestoreReducedMuteVolume_;
    const bool atPrevious = mainVolume == speedRestorePreviousVolume_ && muteVolume == speedRestorePreviousMuteVolume_;
    const bool manualPair = fresh && !atTarget && !atReduction && !atPrevious;
    // Feedback for an earlier successful restore can overlap an identical
    // retry. Harvest that retry before retiring ownership: cancelling it would
    // close the detector session even though the requested pair was restored.
    const bool confirmed = allowConfirmation && !ble_->commandInFlight(V1CommandOwner::SpeedVolume) &&
        fresh && atTarget && speedRestoreSent_ && speedRestoreSentSession_ == session &&
        static_cast<int32_t>(ingress - speedRestoreSentIngress_) > 0;
    if (!newerWriter && !manualPair && !confirmed) {
        if (newSession && fresh) {
            speedRestoreObservationSession_ = session;
            speedRestoreObservationIngress_ = ingress;
            speedRestoreWriteRevision_ = ble_->volumeWriteRevision();
        }
        return;
    }
    if (ble_->commandInFlight(V1CommandOwner::SpeedVolume)) ble_->cancelCommand(V1CommandOwner::SpeedVolume);
    pendingSpeedVolRestoreVol_ = 0xFF;
    speedRestoreSent_ = false;
    if (manualPair && !newerWriter) {
        driverVolumeChosen_ = true;
        speedChoice_ = SpeedVolumeChoice::Driver;
    } else if (confirmed && !newerWriter) {
        speedChoice_ = SpeedVolumeChoice::Restored;
        restoredMainVolume_ = mainVolume;
        restoredMuteVolume_ = muteVolume;
        speedRestoreObservationSession_ = session;
        speedRestoreObservationIngress_ = ingress;
    }
    speedRestoreHintInvalidated_ = newerWriter || manualPair;
    if ((newerWriter || manualPair) && (desired_.volumeOwner == QuietOwner::SpeedVolume ||
        (!newerWriter && desired_.volumeOwner == QuietOwner::AutoPush))) {
        desired_.volumeOwner = QuietOwner::None;
        desired_.volumePending = false;
    }
    if (presentation_.activeVolumeOwner == QuietOwner::SpeedVolume)
        presentation_.activeVolumeOwner = QuietOwner::None;
    presentation_.speedVolZeroActive = false;
}
