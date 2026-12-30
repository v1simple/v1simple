#include "quiet_coordinator_module.h"
#include "../../v1_firmware_compat.h"
#include <algorithm>

#ifndef UNIT_TEST
#include "../../ble_client.h"
#include "../../packet_parser.h"
#else
#include "../../../test/mocks/ble_client.h"
#include "../../../test/mocks/packet_parser.h"
#endif

namespace {
bool activeVolumeDigit(const PacketParser& parser, uint8_t level, uint32_t boundary) {
    const auto& panel = parser.displayVolumeObservation();
    const auto& display = parser.getDisplayState();
    return panel.available && panel.main == level && (!boundary || static_cast<int32_t>(panel.ingressSequence - boundary) > 0) &&
           display.displayActive && !display.activeBands && !display.signalBars &&
           display.bogeyCounterChar == '0' + level && display.bogeyCounterChar2 == '0' + level;
}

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

    volume_ = {};
    profile_ = applying_ = {};
    driverEpisode_.reset();
    speedEpisode_.reset();
    speedReleaseWaitMs_.reset();
    speedActive_ = false;
    fadeAlertLifetimeKnown_ = false;
    autoPushVolumeTransactionActive_ = false;
}

bool QuietCoordinatorModule::hasLiveFadeInput(uint32_t nowMs) const {
    // A display-only laser is authoritative without a radar table.
    return ble_->hasContinuousV1AlertInput() &&
           ((parser_->getDisplayState().activeBands & BAND_LASER) || parser_->hasFreshAlertTable(nowMs));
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
    committed_ = {};
    committed_.connected = ble_ && ble_->isConnected();
    if (parser_) {
        const DisplayState& state = parser_->getDisplayState();
        committed_.hasDisplayState = true;
        committed_.muted = state.muted;
        committed_.mainVolume = state.mainVolume;
        committed_.muteVolume = state.muteVolume;

        // Confirm mute against the audio gate. The mute LED is debounced.
        if (state.softMuted == desired_.mute) desired_.mutePending = false;
        if (state.mainVolume == desired_.volume && state.muteVolume == desired_.muteVolume)
            desired_.volumePending = false;
    }
    presentation_.effectiveMuted = committed_.muted;
}

QuietCommittedState QuietCoordinatorModule::getCommittedState() {
    syncCommittedState();
    return committed_;
}

bool QuietCoordinatorModule::sendMute(QuietOwner owner, bool muted) {
    return sendMuteResult(owner, muted) == SendResult::SENT;
}

SendResult QuietCoordinatorModule::sendMuteResult(QuietOwner owner, bool muted) {
    // The app replaces automatic muting. A tap is still the driver's choice.
    if (owner != QuietOwner::TapGesture && phoneConnected()) return SendResult::FAILED;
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

    const bool inFlight = ble_->commandInFlight(V1CommandOwner::InTheBox);
    const bool ownsOrSendingMute = inTheBoxOwnsMute_ || (inFlight && inTheBoxCommandMute_);
    // A fresh unmuted observation resolves the ambiguity without a write.
    // Otherwise release our possible old mute before admitting policy again.
    if (inTheBoxRecoveryPending_ && !state.softMuted && !inFlight)
        inTheBoxRecoveryPending_ = false;
    const bool release = inTheBoxRecoveryPending_ || inTheBoxInsidePending_ ||
                         (ownsOrSendingMute && !decision.allOutsideMuteEligible);
    const bool targetMute = !release && decision.allOutsideMuteEligible && !inTheBoxManualOverride_ &&
                            (ownsOrSendingMute || !state.softMuted);
    inTheBoxSuppressVoice_ = targetMute;

    if (!release && !targetMute) {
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
    if (owner == QuietOwner::VolumeFade && volume_.phase == Phase::Lower) {
        fadeThroughMs = volume_.laser ? volume_.at + PacketParser::kAlertRowFreshnessMs
                                      : parser_->alertTableFreshThroughMs();
    }
    const auto result = ble_->setVolumeResult(volume, muteVolume, 0, fadeThroughMs);
    if (result == SendResult::SENT) presentation_.activeVolumeOwner = owner;
    return result;
}

bool QuietCoordinatorModule::volumeSupported() const {
    return ble_ && parser_ && ble_->isConnected() &&
           V1FirmwareCompat::capabilities(ble_->v1FirmwareVersion()).savedVolume;
}

bool QuietCoordinatorModule::volumeBusy() const {
    return volume_.phase != Phase::Idle && volume_.phase != Phase::Watch;
}

void QuietCoordinatorModule::cancelVolumeCommand() {
    if (volume_.owner == QuietOwner::None) return;
    const auto owner = commandOwnerFor(volume_.owner);
    if (ble_->commandInFlight(owner)) ble_->cancelCommand(owner);
}

bool QuietCoordinatorModule::beginAutoPushVolumeTransaction() {
    if (phoneConnected() || autoPushVolumeTransactionActive_ || !canApplyAutoPushVolumeExactly()) return false;
    autoPushVolumeTransactionActive_ = true;
    applying_ = {};
    return true;
}

void QuietCoordinatorModule::applyProfile() {
    profile_ = applying_;
    driverVolumeChosen_ = false;
    driverEpisode_.reset();
}

void QuietCoordinatorModule::endAutoPushVolumeTransaction(bool verified) {
    if (verified && autoPushVolumeTransactionActive_) {
        applyProfile();
        desired_.volumePending = false;
    } else if (desired_.volumeOwner == QuietOwner::AutoPush) {
        desired_.volumeOwner = presentation_.activeVolumeOwner = QuietOwner::None;
        desired_.volumePending = false;
    }
    autoPushVolumeTransactionActive_ = false;
    applying_ = {};
}

bool QuietCoordinatorModule::sendAutoPushVolume(uint8_t volume, uint8_t muted, uint8_t aux) {
    return sendAutoPushVolumeResult(volume, muted, aux) == SendResult::SENT;
}

SendResult QuietCoordinatorModule::sendAutoPushVolumeResult(uint8_t main, uint8_t muted, uint8_t aux) {
    if (!ble_ || phoneConnected() || main > 9 || muted > 9) return SendResult::FAILED;
    if (speedActive_ && (aux & 4)) return SendResult::NOT_YET;
    V1BLEClient::CommandScope scope(*ble_, V1CommandOwner::AutoPush);
    const uint8_t level = speedActive_ ? std::min(main, volume_.reduced.main) : main;
    const auto result = ble_->setVolumeResult(level, muted, aux);
    if (result != SendResult::SENT) return result;
    applying_ = (aux & 4) ? Pair{} : Pair{main, muted};
    if (!autoPushVolumeTransactionActive_) applyProfile();
    desired_.volumeOwner = speedActive_ ? QuietOwner::SpeedVolume : QuietOwner::AutoPush;
    desired_.volume = level;
    desired_.muteVolume = muted;
    desired_.volumePending = true;
    presentation_.activeVolumeOwner = desired_.volumeOwner;
    if (speedActive_ || volume_.phase == Phase::Restore || volume_.phase == Phase::Read) {
        volume_.recheckRestore = false;
        volume_.target = {level, muted};
        if (speedActive_) volume_.reduced = volume_.target;
        volume_.phase = speedActive_ ? Phase::Lower : Phase::Restore;
        volume_.revision = ble_->volumeWriteRevision();
        volume_.ingress = ble_->commandIngressBoundary(V1CommandOwner::AutoPush);
        volume_.sent = true;
    }
    return result;
}

void QuietCoordinatorModule::driverChoice() {
    cancelVolumeCommand();
    volume_ = {};
    profile_ = {};
    driverVolumeChosen_ = true;
    driverEpisode_ = speedEpisode_;
    speedActive_ = false;
    presentation_.speedVolZeroActive = false;
    desired_.volumeOwner = presentation_.activeVolumeOwner = QuietOwner::None;
    desired_.volumePending = false;
}

bool QuietCoordinatorModule::speedRestoreDueWithoutPacket(uint32_t now, bool wantsMute) {
    if (wantsMute && speedActive_ &&
        (ble_->commandInFlight(commandOwnerFor(volume_.owner)) || volume_.phase == Phase::Read ||
         (volume_.owner == QuietOwner::VolumeFade && !hasLiveFadeInput(now)))) return true;
    if (wantsMute || !speedActive_) {
        speedReleaseWaitMs_.reset();
        return !wantsMute && volume_.owner == QuietOwner::SpeedVolume && volumeBusy();
    }
    if (!speedReleaseWaitMs_) speedReleaseWaitMs_ = now;
    return now - *speedReleaseWaitMs_ >= SPEED_VOL_RETRY_INTERVAL_MS;
}

// A command receipt is not a detector observation. Only canonical feedback
// after the write boundary can complete a transaction or establish a new owner.
bool QuietCoordinatorModule::observeVolume(uint32_t now) {
    auto& v = volume_;
    const auto previous = committed_;
    syncCommittedState();
    if (v.phase == Phase::Idle) {
        if (profile_.main != NoLimit && !desired_.volumePending &&
            !profile_.matches(committed_.mainVolume, committed_.muteVolume)) {
            driverChoice();
            return true;
        }
        return false;
    }
    const auto owner = commandOwnerFor(v.owner);
    const auto session = ble_->sessionGeneration();
    if (v.session != session) {
        if (v.verifyRelease) {
            driverChoice();
            return true;
        }
        v.session = session;
        v.recheckRestore = false;
        v.checkedZeroPanel = 0;
        v.ingress = 0;
        v.revision = ble_->volumeWriteRevision();
        if (v.phase == Phase::Read || v.phase == Phase::Restore) {
            v.phase = Phase::Read;
            v.sent = false;
            v.interval = SPEED_VOL_RETRY_INTERVAL_MS;
        } else if (v.phase == Phase::Lower) {
            v.phase = Phase::Held;
        }
    } else if (v.revision != ble_->volumeWriteRevision() && !ble_->lastVolumeWriteWasWithdrawnFade()) {
        const bool wasBusy = volumeBusy();
        v = {};
        if (desired_.volumeOwner != QuietOwner::AutoPush) profile_ = {};
        speedActive_ = presentation_.speedVolZeroActive = false;
        if (wasBusy) presentation_.activeVolumeOwner = QuietOwner::None;
        return wasBusy;
    }
    uint8_t main, muted;
    uint32_t ingress;
    if (!parser_->copyLatestCanonicalCurrentVolume(main, muted, &ingress) ||
        static_cast<int32_t>(ingress - v.ingress) <= 0) return false;
    const bool target = v.target.matches(main, muted);
    const bool reduced = v.reduced.matches(main, muted);
    const bool inFlight = ble_->commandInFlight(owner);
    // A reply can be parsed before the request worker returns. Harvest it
    // first so eligibility is checked against the actual radio boundary.
    if (v.phase == Phase::Read && (v.sent || inFlight)) return false;
    if (v.phase == Phase::Held && !v.reduced.matches(v.target.main, v.target.muted)) {
        // Re-entered low speed with one release command still outstanding.
        const auto& all = parser_->allVolumeObservation();
        const bool temporary = all.available && all.ingressSequence == ingress &&
                               (main != all.savedMain || muted != all.savedMuted);
        if (reduced) {
            if (now - v.at >= SPEED_VOL_FEEDBACK_MS) v.target = v.reduced;
            v.ingress = ingress;
            return false;
        }
        if (target || temporary) {
            v.phase = Phase::Lower;
            v.target = v.reduced;
            v.ingress = ingress;
            v.sent = false;
            v.interval = 0;
            return false;
        }
    }
    if (target && v.sent && !inFlight && v.phase != Phase::Read) {
        if (v.phase == Phase::Restore) {
            // A restore already on the radio can cross a button press. A
            // numeric echo alone cannot tell us whether the saved pair changed.
            if (v.owner == QuietOwner::SpeedVolume && profile_.main == NoLimit && v.reduced.main == 0 &&
                main != 0 && activeVolumeDigit(*parser_, main, v.ingress)) {
                v.phase = Phase::Read;
                v.recheckRestore = true;
                v.sent = false;
                v.at = now;
                v.interval = SPEED_RESTORE_RECHECK_MS;
                v.ingress = ingress;
                return false;
            }
            v.phase = Phase::Watch;
            presentation_.activeVolumeOwner = QuietOwner::None;
        } else if (v.phase == Phase::Lower) v.phase = Phase::Held;
        v.ingress = ingress;
        return false;
    }
    // A second read can confirm that the driver saved the reduced pair
    // while restoration was pending. A panel alone cannot establish this.
    if (v.phase == Phase::Restore && reduced && !target && profile_.main == NoLimit) {
        const auto& all = parser_->allVolumeObservation();
        if (all.available && static_cast<int32_t>(all.ingressSequence - v.ingress) > 0 &&
            v.reduced.matches(all.currentMain, all.currentMuted) && v.reduced.matches(all.savedMain, all.savedMuted)) {
            // Let delivery collect an already started write before retiring the retry.
            if (inFlight && ble_->commandIngressBoundary(owner)) return false;
            driverChoice();
            return true;
        }
    }
    if (target || (reduced && v.phase != Phase::Watch)) return false;
    if (v.phase == Phase::Lower && main == previous.mainVolume && muted == previous.muteVolume) return false;
    if (v.phase == Phase::Lower && inFlight && ble_->commandIngressBoundary(owner)) {
        if (sendVolumeResult(v.owner, v.target.main, v.target.muted) == SendResult::IN_FLIGHT) return true;
    }
    // A startup snapshot can arrive after the detector has echoed our zero.
    // Yield to the apparent button press immediately. Keep only enough evidence
    // to check for our temporary zero if it reappears at speed release.
    const bool checkZero = v.owner == QuietOwner::SpeedVolume && v.phase == Phase::Held &&
                           v.reduced.main == 0 && profile_.main == NoLimit && main != 0;
    const Pair reducedPair = v.reduced;
    driverChoice();
    if (checkZero) {
        v.verifyRelease = true;
        v.reduced = reducedPair;
        v.session = session;
        v.revision = ble_->volumeWriteRevision();
    }
    return true;
}

bool QuietCoordinatorModule::readRestorePair(uint32_t now) {
    auto& v = volume_;
    const auto owner = commandOwnerFor(v.owner);
    const auto& reply = parser_->allVolumeObservation();
    const auto fresh = [&] {
        return reply.available && static_cast<int32_t>(reply.ingressSequence - v.ingress) > 0;
    };
    // Retries ask the same question. A reply already queued or split across
    // notifications still belongs to the first successful read of this release.
    const bool collecting = ble_->commandInFlight(owner);
    if (collecting || ((!v.sent || !fresh()) && now - v.at >= v.interval)) {
        V1BLEClient::CommandScope scope(*ble_, owner);
        const auto result = ble_->requestAllVolumeResult();
        v.at = now;
        if (result != SendResult::SENT) {
            v.interval = result == SendResult::IN_FLIGHT ? 0 : FADE_RETRY_INTERVAL_MS;
            return false;
        }
        if (!v.sent) v.ingress = ble_->commandIngressBoundary(owner);
        v.sent = true;
        v.interval = 500;
    }
    if (!v.sent) return false;
    // A panel or current-volume reply can confirm the drop during the read.
    // Keep that evidence even if the saved pair arrives in the same loop.
    if (v.owner == QuietOwner::SpeedVolume && v.target.main == NoLimit) {
        const auto confirmsDrop = [&](const auto& observation) {
            return observation.available && static_cast<int32_t>(observation.ingressSequence - v.ingress) > 0 &&
                   v.reduced.matches(observation.main, observation.muted);
        };
        if (confirmsDrop(parser_->displayVolumeObservation()) || confirmsDrop(parser_->currentVolumeObservation()))
            v.target = v.reduced;
    }
    if (!fresh()) return false;
    // During a button hold the main level can still equal our speed limit.
    // A steady zero on an otherwise clear active display is ambiguous. Never
    // infer a saved choice from that digit. Ask again before raising volume.
    if (v.owner == QuietOwner::SpeedVolume && v.limit == NoLimit && profile_.main == NoLimit &&
        v.reduced.main == 0 && v.reduced.matches(reply.currentMain, reply.currentMuted)) {
        if (v.reduced.matches(reply.savedMain, reply.savedMuted)) {
            driverChoice();
            return false;
        }
        // A press can start just before the read. Each new zero image
        // defers the lift once, so a frozen display cannot block recovery.
        if (activeVolumeDigit(*parser_, 0, v.checkedZeroPanel)) {
            v.checkedZeroPanel = parser_->displayVolumeObservation().ingressSequence;
            v.sent = false;
            v.at = now;
            v.interval = SPEED_RESTORE_RECHECK_MS;
            return false;
        }
    }
    if (v.recheckRestore) {
        v.recheckRestore = false;
        // Undo only our exact temporary lift over a newly saved zero.
        // Later panel feedback or a different saved pair takes precedence.
        uint8_t main, muted;
        if (v.reduced.main == 0 && v.target.main > 0 && v.target.muted == v.reduced.muted &&
            v.reduced.matches(reply.savedMain, reply.savedMuted) &&
            v.target.matches(reply.currentMain, reply.currentMuted) &&
            parser_->copyLatestCanonicalCurrentVolume(main, muted) && v.target.matches(main, muted)) {
            v.target = v.reduced;
            v.phase = Phase::Restore;
            v.sent = false;
            v.interval = 0;
            v.ingress = reply.ingressSequence;
            return true;
        }
        if (!v.target.matches(reply.savedMain, reply.savedMuted)) {
            driverChoice();
            return false;
        }
        if (v.target.matches(reply.currentMain, reply.currentMuted)) {
            v.phase = Phase::Watch;
            v.ingress = reply.ingressSequence;
            presentation_.activeVolumeOwner = QuietOwner::None;
            observeVolume(now);
            return false;
        }
        if (!v.reduced.matches(reply.currentMain, reply.currentMuted)) {
            driverChoice();
            return false;
        }
    }
    if (v.verifyRelease) {
        // Only a fresh temporary reduction warrants a write. A saved zero,
        // a new button choice or a changed muted level belongs to the driver.
        if (!v.reduced.matches(reply.currentMain, reply.currentMuted) || reply.savedMain == 0) {
            driverChoice();
            return false;
        }
        v.verifyRelease = false;
    }
    // A knob turn can be reported in the reply itself, or by a panel
    // notification queued behind it. Neither permits a restore over it.
    if (v.target.main != NoLimit && !v.reduced.matches(reply.currentMain, reply.currentMuted) &&
        reply.currentMain == reply.savedMain && reply.currentMuted == reply.savedMuted) {
        driverChoice();
        return false;
    }
    uint8_t main, muted;
    // The reply itself is a candidate. A different latest pair supersedes
    // it even when the two packets shared a notification.
    if (parser_->copyLatestCanonicalCurrentVolume(main, muted) &&
        (main != reply.currentMain || muted != reply.currentMuted)) {
        driverChoice();
        return false;
    }
    v.target = {reply.savedMain, reply.savedMuted};
    v.phase = Phase::Restore;
    v.sent = false;
    v.interval = 0;
    v.ingress = reply.ingressSequence;
    return true;
}

bool QuietCoordinatorModule::deliverVolume(uint32_t now) {
    auto& v = volume_;
    if (v.phase == Phase::Read && !readRestorePair(now)) return volumeBusy();
    if (v.phase != Phase::Lower && v.phase != Phase::Restore) return false;
    const bool fading = v.owner == QuietOwner::VolumeFade && v.phase == Phase::Lower;
    const bool rejected = v.sent && ble_->volumeWriteRejected(v.revision);
    if (fading && v.sent && !rejected) return false;
    const auto owner = commandOwnerFor(v.owner);
    const bool collecting = ble_->commandInFlight(owner);
    const auto wait = rejected && !fading ? SPEED_VOL_RETRY_INTERVAL_MS : v.interval;
    if (now - v.at < wait) return !v.sent;
    // After a restore, a new panel at the reduced level can also be a
    // deliberate button change. Recheck the saved pair before writing again.
    if (v.phase == Phase::Restore && v.owner == QuietOwner::SpeedVolume && v.sent &&
        profile_.main == NoLimit && !rejected && !collecting) {
        const auto& panel = parser_->displayVolumeObservation();
        if (panel.available && static_cast<int32_t>(panel.ingressSequence - v.ingress) > 0 &&
            v.reduced.matches(panel.main, panel.muted)) {
            if (now - v.at < SPEED_RESTORE_RECHECK_MS) return false;
            v.phase = Phase::Read;
            v.recheckRestore = true;
            v.sent = false;
            v.interval = 0;
            readRestorePair(now);
            return volumeBusy();
        }
    }
    v.at = now;
    const auto result = sendVolumeResult(v.owner, v.target.main, v.target.muted);
    v.interval = fading ? FADE_RETRY_INTERVAL_MS : SPEED_VOL_RETRY_INTERVAL_MS;
    if (result == SendResult::SENT) {
        if (!v.sent) v.ingress = ble_->commandIngressBoundary(owner);
        v.sent = true;
        v.revision = ble_->volumeWriteRevision();
        if (!collecting && v.owner == QuietOwner::SpeedVolume &&
            (v.phase == Phase::Restore || v.target.main == 0)) v.interval = SPEED_VOL_FEEDBACK_MS;
        if (v.phase == Phase::Restore) observeVolume(now);
    }
    return true;
}

bool QuietCoordinatorModule::serviceVolume(uint32_t now, uint8_t speed, uint8_t fade, bool laser) {
    auto& v = volume_;
    const uint8_t limit = std::min(speed, fade);
    speedActive_ = speed != NoLimit;
    presentation_.speedVolZeroActive = speed == 0;
    const auto owner = speed <= fade ? QuietOwner::SpeedVolume : QuietOwner::VolumeFade;
    const uint8_t muted = profile_.main != NoLimit ? profile_.muted : committed_.muteVolume;
    if (!volumeBusy() && (limit == NoLimit || limit > committed_.mainVolume)) return false;

    // A speed drop can reach the detector just before speed expires. Collect
    // that write before requesting the saved pair. Never start a stale drop.
    const bool releasingDrop = v.phase == Phase::Lower && v.owner == QuietOwner::SpeedVolume &&
                               limit > v.limit && ble_->commandIngressBoundary(V1CommandOwner::SpeedVolume);
    if ((releasingDrop || (limit != NoLimit && v.phase == Phase::Restore)) &&
        ble_->commandInFlight(commandOwnerFor(v.owner))) {
        v.interval = 0;
        deliverVolume(now);
        if (ble_->commandInFlight(commandOwnerFor(v.owner))) return true;
        // An echo received before collection can now confirm the drop.
        // Keep that evidence to recognize a later turn in the saved pair.
        if (releasingDrop && v.sent && observeVolume(now)) return false;
    }
    if (limit != NoLimit && (v.phase == Phase::Lower || v.phase == Phase::Held) && v.limit == limit)
        return v.phase == Phase::Lower && deliverVolume(now);

    if (limit != NoLimit && v.sent && (v.phase == Phase::Restore || v.phase == Phase::Lower) &&
        v.target.main > limit && committed_.mainVolume == limit && committed_.muteVolume == muted) {
        v.phase = Phase::Held;
        v.reduced = {limit, muted};
        v.limit = limit;
        v.owner = owner;
        v.ingress = ble_->latestV1NotificationIngressSequence();
        v.at = now;
        return false;
    }

    // A partial release is also bounded by the driver's chosen volume.
    // Read it on each lift, including the handoff to the remaining feature.
    Pair next{limit, muted};
    if (limit == NoLimit || (volumeBusy() && limit > v.reduced.main && v.phase != Phase::Restore)) {
        if (v.phase != Phase::Read && v.phase != Phase::Restore) {
            cancelVolumeCommand();
            v.ingress = ble_->latestV1NotificationIngressSequence();
            v.target = v.phase == Phase::Held ? v.reduced : Pair{};
            v.phase = profile_.main == NoLimit ? Phase::Read : Phase::Restore;
            if (v.phase == Phase::Restore) v.target = profile_;
            v.sent = false;
            v.interval = 0;
        }
        v.limit = limit;
        if (limit == NoLimit) return deliverVolume(now);
        if (v.phase == Phase::Read && !readRestorePair(now)) return volumeBusy();
        next = {std::min(limit, v.target.main), v.target.muted};
    } else {
        cancelVolumeCommand();
    }
    v = {};
    v.phase = Phase::Lower;
    v.owner = owner;
    v.laser = laser;
    v.limit = limit;
    v.reduced = v.target = next;
    v.session = ble_->sessionGeneration();
    v.ingress = ble_->latestV1NotificationIngressSequence();
    v.revision = ble_->volumeWriteRevision();
    presentation_.activeVolumeOwner = owner;
    return deliverVolume(now);
}

bool QuietCoordinatorModule::retryPendingSpeedVolRestore(uint32_t now) {
    if (!volumeSupported() || phoneConnected() || !parser_->getDisplayState().hasVolumeData ||
        volume_.owner != QuietOwner::SpeedVolume) return false;
    if (observeVolume(now) || !volumeBusy()) return false;
    deliverVolume(now);
    return volumeBusy();
}
