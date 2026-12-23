#pragma once

#include "quiet_coordinator_module.h"

#include <cstring>

template <typename VolumeFadeLike>
void QuietCoordinatorModule::beginDetectorVolumeSession(const char* canonicalAddress, VolumeFadeLike* volumeFade) {
    const bool known = canonicalAddress && std::strlen(canonicalAddress) == 17;
    // Same-detector reconnects retain recovery. A different/unknown target may
    // never receive the old detector's baseline or deferred volume command.
    if (!known || std::strcmp(volumeDetectorAddress_, canonicalAddress) != 0) {
        driverVolumeChosen_ = false;
        inTheBoxMuteInFlight_ = false;
        inTheBoxRecoveryPending_ = false;
        resetVolumeState();
        if (volumeFade) volumeFade->reset();
    } else if (speedVolActive_) {
        // Same speed episode. The parser clears the previous pair at open,
        // so wait for this connection's report before retrying or restoring.
        speedDropIngress_ = ble_->latestV1NotificationIngressSequence();
    }
    if (known) std::memcpy(volumeDetectorAddress_, canonicalAddress, sizeof(volumeDetectorAddress_));
    else volumeDetectorAddress_[0] = '\0';
}

template <typename VolumeFadeLike>
bool QuietCoordinatorModule::syncProxyVolumeOwnership(VolumeFadeLike* volumeFade) {
    if (!phoneTookControl(volumeProxyEpoch_)) return false;
    // The phone owns volume, including any later restoration. Do not retain a
    // rejected local drop or an older override to replay after it disconnects.
    resetVolumeState();
    if (volumeFade) volumeFade->reset();
    return true;
}

template <typename SpeedMuteLike>
void QuietCoordinatorModule::updateSpeedVolPresentation(const SpeedMuteLike* speedMute) {
    presentation_.speedVolZeroActive = speedVolActive_ && speedMute && speedMute->getSettings().v1Volume == 0;
    if (speedVolActive_ || pendingSpeedVolRestoreVol_ != 0xFF) {
        presentation_.activeVolumeOwner = QuietOwner::SpeedVolume;
    } else if (presentation_.activeVolumeOwner == QuietOwner::SpeedVolume) {
        presentation_.activeVolumeOwner = QuietOwner::None;
    }
}

template <typename SpeedMuteLike, typename VolumeFadeLike>
bool QuietCoordinatorModule::processSpeedVolume(const uint32_t nowMs, const SpeedMuteLike& speedMute,
                                                VolumeFadeLike* volumeFade) {
    if (syncProxyVolumeOwnership(volumeFade)) return false;
    syncCommittedState();
    if (!ble_ || !parser_) return false;

    // Apply owns the exact pair through deferred sends and readback. Do not
    // capture a speed restore baseline or enter an override until it releases
    // that lease; the speed owner retains its current desired state meanwhile.
    if (autoPushVolumeTransactionActive_) return false;

    // A confirmed profile write no longer owns a later knob change.
    if (desired_.volumeOwner == QuietOwner::AutoPush && !desired_.volumePending &&
        parser_->getDisplayState().hasVolumeData &&
        (committed_.mainVolume != desired_.volume || committed_.muteVolume != desired_.muteVolume)) {
        driverVolumeChosen_ = true;
    }

    // Retire a superseded restore before a new low-speed episode can inherit
    // its baseline, and before fade can consume its old pre-echo hint.
    // A confirmed speed target may still be fade's reduced pair. Let the
    // alert-end handoff below replace that target before completing it.
    reconcilePendingSpeedRestore(false);
    const auto& smSettings = speedMute.getSettings();
    const auto& smState = speedMute.getState();
    const bool episodeOpen = smState.volumeEpisodeOpen || smState.muteActive;
    if (!episodeOpen || speedVolumeEpisode_ != smState.volumeEpisode) {
        speedChoice_ = SpeedVolumeChoice::Automatic;
        speedVolumeEpisode_.reset();
    }

    const bool driverTookRestore = speedRestoreHintInvalidated_ && speedChoice_ == SpeedVolumeChoice::Driver;
    if (speedRestoreHintInvalidated_ && volumeFade) {
        volumeFade->setBaselineHint(0xFF, 0, nowMs);
        speedRestoreHintInvalidated_ = false;
    }

    speedReleaseWaitMs_.reset();
    const bool wantsActive = smState.muteActive;
    if (speedVolActive_ && !parser_->getDisplayState().hasVolumeData) return true;

    // Resolve the knob before either a retry or a same-frame speed release.
    // The detector already has the driver's pair. Retire both old restores
    // and let the next low-speed episode capture the then-current pair.
    if (driverTookRestore || changedAfterSpeedRestore() || (speedVolActive_ && speedVolumeChangedByDriver(nowMs))) {
        // Poll an already-started drop with its original arguments. Cancelling
        // a completed write before collecting its result closes the link.
        if (ble_->commandInFlight(V1CommandOwner::SpeedVolume) &&
            ble_->commandIngressBoundary(V1CommandOwner::SpeedVolume) != 0 &&
            sendVolumeResult(QuietOwner::SpeedVolume, desired_.volume, desired_.muteVolume) == SendResult::IN_FLIGHT)
            return true;
        resetVolumeState();
        driverVolumeChosen_ = true;
        if (episodeOpen) {
            speedVolumeEpisode_ = smState.volumeEpisode;
            speedChoice_ = SpeedVolumeChoice::Driver;
        }
        if (volumeFade) {
            // Retire the old fade for this alert only. Subsequent alerts
            // still need to run their own fade and restore the driver's pair.
            VolumeFadeContext choice;
            choice.volumeOwnerChanged = true;
            choice.hasAlert = parser_->hasCurrentAlertDetails();
            AlertData priority;
            if (choice.hasAlert && parser_->getRenderablePriorityAlert(priority)) {
                choice.currentFrequency = static_cast<uint16_t>(priority.frequency);
                choice.priorityIsLaser = priority.band == BAND_LASER;
            }
            volumeFade->observeVolumeOwnership(choice);
        }
    }
    if (speedChoice_ == SpeedVolumeChoice::Driver) return false;

    bool startingSpeedVolume = false;

    if (wantsActive && !speedVolActive_) {
        const DisplayState& ds = parser_->getDisplayState();
        // Wait for hasVolumeData before DROP. Default zeroes are not a valid
        // restore baseline; saving them would later restore the detector to VOL 0.
        if (!ds.hasVolumeData) {
            updateSpeedVolPresentation(&speedMute);
            return false;
        }
        const bool restoring = pendingSpeedVolRestoreVol_ != 0xFF;
        if (restoring && ble_->commandInFlight(V1CommandOwner::SpeedVolume)) {
            // Collect the outstanding restore with its original arguments.
            // Cancelling it or polling with the low pair closes the link.
            submitPendingSpeedRestore(nowMs);
            if (ble_->commandInFlight(V1CommandOwner::SpeedVolume)) return true;
        }
        if (!restoring && volumeFade && volumeFade->hasActiveVolumeOverride()) {
            // A manual pair and clear can arrive in the same parsed frame that
            // enters low speed. Retire stale fade authority before handing a
            // restore pair to speed; otherwise speed would revive it later.
            VolumeFadeContext ownership;
            ownership.hasAlert = parser_->hasCurrentAlertDetails();
            ownership.sessionGeneration = ble_->sessionGeneration();
            ownership.hasVolumeObservation = parser_->copyLatestCanonicalCurrentVolume(
                ownership.currentVolume, ownership.currentMuteVolume, &ownership.volumeObservationIngress);
            ownership.volumeOwnerChanged = fadeOwnerChanged(ownership.sessionGeneration);
            AlertData priority;
            if (parser_->getRenderablePriorityAlert(priority)) {
                ownership.currentFrequency = static_cast<uint16_t>(priority.frequency);
                ownership.priorityIsLaser = priority.band == BAND_LASER;
            }
            volumeFade->observeVolumeOwnership(ownership);
        }
        if (!restoring) speedVolBaselineUpdated_ = desired_.volumeOwner == QuietOwner::AutoPush;
        // An accepted AutoPush may precede its detector echo. Carry that
        // pending pair; after confirmation, later observed volume is authoritative.
        const bool pendingAutoPush = speedVolBaselineUpdated_ && desired_.volumePending;
        // Re-entering low speed before restoration completes must not capture
        // the still-reduced detector pair as the user's new baseline.
        speedVolSavedOriginal_ = restoring ? pendingSpeedVolRestoreVol_ :
                                  pendingAutoPush ? desired_.volume : ds.mainVolume;
        speedVolSavedMuteVol_ = restoring ? pendingSpeedVolRestoreMuteVol_ :
                                 pendingAutoPush ? desired_.muteVolume : ds.muteVolume;
        beginSpeedDropObservation(ble_->latestV1NotificationIngressSequence());
        const uint8_t lastMain = speedRestoreSent_ ? pendingSpeedVolRestoreVol_ : speedRestorePreviousVolume_;
        const uint8_t lastMuted = speedRestoreSent_ ? pendingSpeedVolRestoreMuteVol_ : speedRestorePreviousMuteVolume_;
        if (restoring && lastMain != 0xFF && speedRestoreWriteCurrent() &&
            ds.mainVolume == smSettings.v1Volume && ds.muteVolume == speedVolSavedMuteVol_ &&
            (ds.mainVolume != lastMain || ds.muteVolume != lastMuted)) {
            // Still reduced. Keep the exact outstanding pair separate from
            // the underlying baseline, which alert clear can replace below.
            awaitingLateRestore_ = true;
            speedVolLastRetryMs_ = nowMs;
            speedDropPriorVolume_ = lastMain;
            speedDropPriorMuteVolume_ = lastMuted;
        }
        if (ble_->commandInFlight(V1CommandOwner::VolumeFade)) ble_->cancelCommand(V1CommandOwner::VolumeFade);
        pendingSpeedVolRestoreVol_ = 0xFF;
        speedRestoreSent_ = false;
        speedVolumeEpisode_ = smState.volumeEpisode;
        speedChoice_ = SpeedVolumeChoice::Automatic;
        speedVolActive_ = true;
        startingSpeedVolume = true;
    }

    // Speed owns all volume writes, but must not hide the end of an alert
    // episode from fade. Carry the underlying restore pair without lifting
    // the speed override, and discard any unsent fade from the old episode.
    if (volumeFade && parser_ && (speedVolActive_ || pendingSpeedVolRestoreVol_ != 0xFF)) {
        const bool alertEnded = consumeFadeAlertEnd();
        const bool clearedAlert = alertEnded || !parser_->hasCurrentAlertDetails() || !hasLiveFadeInput(nowMs);
        // On release, a new priority must get the driver's pair immediately.
        // Do not first send (and wait for) the previous priority's fade level.
        AlertData priority;
        if (clearedAlert || (!wantsActive && parser_->getRenderablePriorityAlert(priority) &&
                             volumeFade->releasesForPriority(priority.frequency, priority.band == BAND_LASER))) {
            const VolumeFadeAction cleared = volumeFade->releaseToSpeed(clearedAlert);
            if (ble_->commandInFlight(V1CommandOwner::VolumeFade)) ble_->cancelCommand(V1CommandOwner::VolumeFade);
            pendingFadeAction_ = false;
            fadeWriteRevision_ = 0;
            if (cleared.type == VolumeFadeAction::Type::RESTORE && !speedVolBaselineUpdated_) {
                if (speedVolActive_) {
                    speedVolSavedOriginal_ = cleared.restoreVolume;
                    speedVolSavedMuteVol_ = cleared.restoreMuteVolume;
                } else {
                    setPendingSpeedRestore(cleared.restoreVolume, cleared.restoreMuteVolume);
                    volumeFade->setBaselineHint(cleared.restoreVolume, cleared.restoreMuteVolume, nowMs);
                }
            }
        }
    }

    if (startingSpeedVolume) {
        if (awaitingLateRestore_) {
            desired_.volumeOwner = QuietOwner::SpeedVolume;
            desired_.volume = smSettings.v1Volume;
            desired_.muteVolume = speedVolSavedMuteVol_;
            desired_.volumePending = false;
        } else {
            submitSpeedDrop(nowMs, smSettings.v1Volume);
        }
        Serial.printf("[SpeedVol] DROP: %d -> %d\n", speedVolSavedOriginal_, smSettings.v1Volume);
        updateSpeedVolPresentation(&speedMute);
        return true;
    }

    if (!wantsActive && speedVolActive_) {
        setPendingSpeedRestore(speedVolSavedOriginal_, speedVolSavedMuteVol_);
        submitPendingSpeedRestore(nowMs);
        if (volumeFade) {
            volumeFade->setBaselineHint(speedVolSavedOriginal_, speedVolSavedMuteVol_, nowMs);
        }
        Serial.printf("[SpeedVol] RESTORE: -> %d\n", speedVolSavedOriginal_);
        speedVolActive_ = false;
        speedVolSavedOriginal_ = 0xFF;
        updateSpeedVolPresentation(&speedMute);
        return retryPendingSpeedVolRestore(nowMs);
    }

    if (speedVolActive_) {
        if (committed_.mainVolume == smSettings.v1Volume && committed_.muteVolume == speedVolSavedMuteVol_ &&
            !ble_->commandInFlight(V1CommandOwner::SpeedVolume)) {
            updateSpeedVolPresentation(&speedMute);
            return true;
        }
        if (awaitingLateRestore_ || speedDropDue(nowMs)) submitSpeedDrop(nowMs, smSettings.v1Volume);
        updateSpeedVolPresentation(&speedMute);
        return true;
    }

    updateSpeedVolPresentation(&speedMute);
    return retryPendingSpeedVolRestore(nowMs);
}

template <typename VolumeFadeLike>
bool QuietCoordinatorModule::fadeNeedsServiceWithoutPacket(uint32_t nowMs, const VolumeFadeLike& volumeFade) const {
    if (!ble_ || !parser_ || presentation_.activeVolumeOwner != QuietOwner::VolumeFade ||
        speedVolActive_ || pendingSpeedVolRestoreVol_ != 0xFF || !ble_->isConnected()) return false;
    // A worker can finish after the final notification. Collect it even
    // while the parser has no new frame to dispatch.
    return ble_->commandInFlight(V1CommandOwner::VolumeFade) ||
           volumeFade.needsServiceWithoutPacket(hasLiveFadeInput(nowMs));
}

template <typename VolumeFadeLike>
bool QuietCoordinatorModule::executeVolumeFade(const uint32_t nowMs, VolumeFadeLike* volumeFade) {
    if (syncProxyVolumeOwnership(volumeFade)) return false;
    syncCommittedState();
    if (!ble_ || !volumeFade || !parser_) {
        return false;
    }
    // Do not even advance fade's state machine while Apply is waiting for the
    // focused 0x38 readback. Processing here could capture the old pair as a
    // restore baseline and undo the verified profile immediately afterward.
    if (autoPushVolumeTransactionActive_) {
        return false;
    }
    // An alert may arrive before the first volume-bearing packet. Do not
    // capture the default 0/0 pair as a restore baseline; a received zero
    // remains a valid user volume, as it does for the speed-volume owner.
    if (!parser_->getDisplayState().hasVolumeData) {
        return false;
    }

    const bool hasAlerts = parser_->hasCurrentAlertDetails();
    AlertData priority;
    const bool hasRenderablePriority = hasAlerts && parser_->getRenderablePriorityAlert(priority);

    VolumeFadeContext fadeCtx;
    fadeCtx.hasAlert = hasAlerts;
    fadeCtx.alertEpisodeEnded = consumeFadeAlertEnd();
    fadeCtx.currentVolume = committed_.mainVolume;
    fadeCtx.currentMuteVolume = committed_.muteVolume;
    fadeCtx.hasVolumeObservation = parser_->copyLatestCanonicalCurrentVolume(
        fadeCtx.currentVolume, fadeCtx.currentMuteVolume, &fadeCtx.volumeObservationIngress);
    fadeCtx.sessionGeneration = ble_ ? ble_->sessionGeneration() : 0;
    // A matching observation can arrive while an identical restore retry is
    // still running or awaiting harvest. Retain its owner until it completes.
    fadeCtx.restoreCommandInFlight = ble_->commandInFlight(V1CommandOwner::VolumeFade);
    // Speed volume intentionally overlays fade and hands its baseline back.
    // All other successful writers supersede fade's old restoration authority,
    // even after the reduction receipt itself was retired on confirmation.
    fadeCtx.volumeOwnerChanged = volumeFade->hasActiveVolumeOverride() && fadeOwnerChanged(fadeCtx.sessionGeneration);
    fadeAuthorityWriteRevision_ = ble_->volumeWriteRevision();
    fadeAuthoritySession_ = fadeCtx.sessionGeneration;
    fadeCtx.now = nowMs;
    if (hasAlerts) {
        const bool softMuted = parser_->getDisplayState().softMuted;
        fadeCtx.alertMuted = softMuted || committed_.muted;
        fadeCtx.alertSuppressed = !hasLiveFadeInput(nowMs) || (softMuted && pendingFadeAction_);
        fadeCtx.currentFrequency = hasRenderablePriority ? static_cast<uint16_t>(priority.frequency) : 0;
        // Laser has no frequency; flag it so a laser arriving mid-fade counts
        // as a new distinct alert and releases the fade (screen/speaker
        // contract: new threat, new sound).
        fadeCtx.priorityIsLaser = hasRenderablePriority && priority.band == BAND_LASER;
    }

    const bool staleFadeDown = !fadeCtx.hasAlert || fadeCtx.alertEpisodeEnded || fadeCtx.alertMuted ||
                               fadeCtx.alertSuppressed || fadeCtx.sessionGeneration != pendingFadeSession_ ||
                               fadeCtx.currentFrequency != pendingFadeFrequency_ ||
                               fadeCtx.priorityIsLaser != pendingFadeLaser_;
    if (staleFadeDown) {
        if (pendingFadeAction_ && ble_->commandInFlight(V1CommandOwner::VolumeFade))
            ble_->cancelCommand(V1CommandOwner::VolumeFade);
        pendingFadeAction_ = false;
        fadeWriteRevision_ = 0;
    }
    if (fadeWriteRevision_ != 0) {
        const bool newerWriter = ble_->volumeWriteRevision() != fadeWriteRevision_ ||
                                 desired_.volumeOwner != QuietOwner::VolumeFade;
        const bool freshVolume = fadeCtx.hasVolumeObservation &&
            static_cast<int32_t>(fadeCtx.volumeObservationIngress - fadeWriteIngress_) > 0;
        const bool atTarget = freshVolume && fadeCtx.currentVolume == pendingFadeVolume_ &&
                              fadeCtx.currentMuteVolume == pendingFadeMuteVolume_;
        const bool changedPair = freshVolume &&
            (fadeCtx.currentVolume != fadeWriteBaselineVolume_ ||
             fadeCtx.currentMuteVolume != fadeWriteBaselineMuteVolume_);
        if (newerWriter || atTarget || changedPair) {
            // A confirmed fade or a later manual/profile/phone choice is final.
            pendingFadeAction_ = false;
            fadeWriteRevision_ = 0;
        } else if (ble_->volumeWriteRejected(fadeWriteRevision_)) {
            // Only explicit rejection reopens delivery. The ordinary send path
            // still enforces busy/time-slice holdoff and the retry cadence below.
            pendingFadeAction_ = true;
        }
    }

    const VolumeFadeAction fadeAction = volumeFade->process(fadeCtx);
    // VolumeFade owns the detector pair for as long as it retains a captured
    // baseline or a pending restore. Mirror that internal state even when the
    // attempted fade-down did not reach the transport: a later restore could
    // otherwise overwrite a profile Apply that was admitted in between.
    if (volumeFade->hasActiveVolumeOverride()) {
        presentation_.activeVolumeOwner = QuietOwner::VolumeFade;
    } else if (presentation_.activeVolumeOwner == QuietOwner::VolumeFade) {
        presentation_.activeVolumeOwner = QuietOwner::None;
    }
    if (!volumeFade->hasActiveVolumeOverride()) {
        if (ble_->commandInFlight(V1CommandOwner::VolumeFade)) ble_->cancelCommand(V1CommandOwner::VolumeFade);
        pendingFadeAction_ = false;
        fadeWriteRevision_ = 0;
    }
    const bool newFade = fadeAction.type == VolumeFadeAction::Type::FADE_DOWN;
    if (newFade) {
        pendingFadeAction_ = true;
        pendingFadeVolume_ = fadeAction.targetVolume;
        pendingFadeMuteVolume_ = fadeAction.targetMuteVolume;
        pendingFadeFrequency_ = fadeCtx.currentFrequency;
        pendingFadeLaser_ = fadeCtx.priorityIsLaser;
        pendingFadeSession_ = fadeCtx.sessionGeneration;
        fadeWriteBaselineVolume_ = fadeCtx.currentVolume;
        fadeWriteBaselineMuteVolume_ = fadeCtx.currentMuteVolume;
    }
    if (pendingFadeAction_ && fadeAction.type != VolumeFadeAction::Type::RESTORE) {
        if (!newFade && static_cast<uint32_t>(nowMs - pendingFadeLastAttemptMs_) < FADE_RETRY_INTERVAL_MS)
            return true;
        pendingFadeLastAttemptMs_ = nowMs;
        const SendResult result = sendVolumeResult(QuietOwner::VolumeFade, pendingFadeVolume_, pendingFadeMuteVolume_);
        pendingFadeAction_ = result == SendResult::NOT_YET || result == SendResult::IN_FLIGHT;
        if (result == SendResult::SENT) {
            fadeWriteRevision_ = ble_->volumeWriteRevision();
            fadeAuthorityWriteRevision_ = fadeWriteRevision_;
            fadeWriteIngress_ = ble_->commandIngressBoundary(V1CommandOwner::VolumeFade);
        } else if (result == SendResult::FAILED) {
            fadeWriteRevision_ = 0;
        }
        return newFade || result != SendResult::FAILED;
    }
    if (fadeAction.type == VolumeFadeAction::Type::RESTORE) {
        pendingFadeAction_ = false;
        fadeWriteRevision_ = 0;
        // Fade owns restore retries through canonical convergence, including
        // SENT-but-unapplied writes. Do not create a second retry clock here.
        const uint32_t session = ble_->sessionGeneration();
        if (sendVolumeResult(QuietOwner::VolumeFade, fadeAction.restoreVolume, fadeAction.restoreMuteVolume) ==
            SendResult::SENT) {
            volumeFade->noteRestoreSent(session, ble_->commandIngressBoundary(V1CommandOwner::VolumeFade));
            fadeAuthorityWriteRevision_ = ble_->volumeWriteRevision();
        }
        return true;
    }
    return false;
}
