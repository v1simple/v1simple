#pragma once

#include "quiet_coordinator_module.h"
#include <cstring>

template <typename VolumeFadeLike>
void QuietCoordinatorModule::beginDetectorVolumeSession(const char* address, VolumeFadeLike* fade) {
    const bool known = address && std::strlen(address) == 17;
    if (!known || std::strcmp(volumeDetectorAddress_, address) != 0) {
        driverVolumeChosen_ = false;
        inTheBoxMuteInFlight_ = false;
        inTheBoxRecoveryPending_ = false;
        resetVolumeState();
        if (fade) fade->reset();
    }
    if (known) std::memcpy(volumeDetectorAddress_, address, sizeof(volumeDetectorAddress_));
    else volumeDetectorAddress_[0] = 0;
}

template <typename VolumeFadeLike>
bool QuietCoordinatorModule::syncProxyVolumeOwnership(VolumeFadeLike* fade) {
    if (!phoneTookControl(volumeProxyEpoch_)) return false;
    resetVolumeState();
    if (fade) fade->reset();
    return true;
}

template <typename SpeedMuteLike, typename VolumeFadeLike>
bool QuietCoordinatorModule::processSpeedVolume(uint32_t now, const SpeedMuteLike& speed, VolumeFadeLike* fade) {
    if (syncProxyVolumeOwnership(fade) || !volumeSupported() || autoPushVolumeTransactionActive_) return false;
    const auto& state = speed.getState();
    const bool newLow = state.muteActive && speedEpisode_ != state.volumeEpisode;
    if (state.volumeEpisodeOpen || state.muteActive) speedEpisode_ = state.volumeEpisode;
    else speedEpisode_.reset();
    if (speedEpisode_ != driverEpisode_) driverEpisode_.reset();
    auto& v = volume_;
    if (v.phase == Phase::Idle && v.verifyRelease && (!state.muteActive || newLow)) {
        const auto& current = parser_->getDisplayState();
        if (newLow || v.session != ble_->sessionGeneration() || v.revision != ble_->volumeWriteRevision() ||
            !current.hasVolumeData || !v.reduced.matches(current.mainVolume, current.muteVolume)) {
            v = {};
        } else {
            v.owner = QuietOwner::SpeedVolume;
            v.phase = Phase::Read;
            v.target = v.reduced;
            v.ingress = ble_->latestV1NotificationIngressSequence();
        }
    }
    const bool busy = speedActive_ || (volumeBusy() && volume_.owner == QuietOwner::SpeedVolume);
    if (!parser_->getDisplayState().hasVolumeData) return busy;
    const bool apply = state.muteActive && !driverEpisode_;
    if (!apply && !busy) {
        if ((!fade || !fade->hasActiveVolumeOverride()) &&
            (volume_.phase == Phase::Watch || (volume_.phase == Phase::Idle && profile_.main != NoLimit)))
            observeVolume(now);
        return false;
    }
    speedReleaseWaitMs_.reset();
    const bool action = processVolume(now, fade, apply ? speed.getSettings().v1Volume : NoLimit, newLow);
    return action || speedActive_ || (volumeBusy() && volume_.owner == QuietOwner::SpeedVolume);
}

template <typename VolumeFadeLike>
bool QuietCoordinatorModule::fadeNeedsServiceWithoutPacket(uint32_t now, const VolumeFadeLike& fade) const {
    if (!volumeSupported() || speedActive_) return false;
    return ble_->commandInFlight(V1CommandOwner::VolumeFade) ||
           fade.needsServiceWithoutPacket(hasLiveFadeInput(now)) ||
           volume_.phase == Phase::Read || (volume_.phase == Phase::Restore && !volume_.sent);
}

template <typename VolumeFadeLike>
bool QuietCoordinatorModule::executeVolumeFade(uint32_t now, VolumeFadeLike* fade) {
    if (syncProxyVolumeOwnership(fade) || !fade || !volumeSupported() || autoPushVolumeTransactionActive_ ||
        !parser_->getDisplayState().hasVolumeData || speedActive_) return false;
    return processVolume(now, fade, NoLimit);
}

template <typename VolumeFadeLike>
bool QuietCoordinatorModule::processVolume(uint32_t now, VolumeFadeLike* fade, uint8_t speed, bool newLow) {
    const bool restoring = volume_.phase == Phase::Restore || volume_.phase == Phase::Read;
    const bool wasActive = speedActive_ || (fade && fade->hasActiveVolumeOverride());
    const auto previous = committed_;
    bool changed = observeVolume(now);
    if (!changed && wasActive && volume_.phase == Phase::Idle && !desired_.volumePending &&
        (committed_.mainVolume != previous.mainVolume || committed_.muteVolume != previous.muteVolume)) {
        // A turn during the alert delay also takes precedence over the timer.
        driverChoice();
        changed = true;
    }
    if (fade && !fade->enabled() && volume_.owner == QuietOwner::VolumeFade &&
        volume_.phase == Phase::Lower && volume_.sent && ble_->volumeWriteRejected(volume_.revision)) {
        volume_ = {};
        desired_.volumePending = false;
    }
    VolumeFadeContext c;
    c.hasAlert = parser_->hasCurrentAlertDetails();
    c.alertEpisodeEnded = consumeFadeAlertEnd();
    c.currentVolume = committed_.mainVolume;
    c.volumeOwnerChanged = changed && wasActive;
    c.restoring = volume_.phase == Phase::Restore || (volume_.phase == Phase::Read && volume_.limit == NoLimit);
    // During the read, target can still be the old reduced pair. That
    // time does not count toward the new priority's full-volume delay.
    c.waitingForSound = c.restoring && !c.alertEpisodeEnded &&
                        (volume_.phase == Phase::Read || c.currentVolume < volume_.target.main);
    c.reducedBySpeed = speed != NoLimit;
    c.now = now;
    if (c.hasAlert) {
        const bool soft = parser_->getDisplayState().softMuted;
        c.alertMuted = soft || committed_.muted;
        c.alertSuppressed = !hasLiveFadeInput(now) || (soft && volume_.phase == Phase::Lower);
        AlertData priority;
        if (parser_->getRenderablePriorityAlert(priority)) {
            c.currentFrequency = static_cast<uint16_t>(priority.frequency);
            c.priorityIsLaser = priority.band == BAND_LASER;
        }
    }
    if (fade && restoring && !c.restoring) fade->restored(now);
    const uint8_t fadeLimit = fade ? fade->process(c) : NoLimit;
    if (changed && !newLow) return false;
    // A choice observed before entry supersedes the prior alert or restore.
    // Only a new low-speed episode may reduce that new choice.
    if (changed) driverEpisode_.reset();
    const bool action = serviceVolume(now, speed, fadeLimit, c.priorityIsLaser);
    if (fade && volume_.phase == Phase::Watch && action) fade->restored(now);
    if (fade && restoring && volume_.phase == Phase::Idle && driverVolumeChosen_) {
        // A restore read can establish a driver choice after the first fade
        // pass. Protect this alert just as for a turn observed before it.
        c.volumeOwnerChanged = true;
        fade->process(c);
    }
    if (!volumeBusy() && fade) {
        presentation_.activeVolumeOwner = fade->hasActiveVolumeOverride() ? QuietOwner::VolumeFade : QuietOwner::None;
    }
    return action;
}
