// Voice Module - Voice announcement decision logic

#include "voice_module.h"

#include "settings.h"

VoiceModule::VoiceModule() {
    // Dependencies set in begin()
}

void VoiceModule::begin(SettingsManager* settings) {
    settings_ = settings;

    Serial.println("[VoiceModule] Initialized");
}

uint8_t VoiceModule::getAlertBars(const AlertData& a) {
    if (a.direction & DIR_FRONT)
        return a.frontStrength;
    if (a.direction & DIR_REAR)
        return a.rearStrength;
    return (a.frontStrength > a.rearStrength) ? a.frontStrength : a.rearStrength;
}

uint32_t VoiceModule::makeAlertId(Band band, uint16_t freq, bool isPhoto) {
    return (static_cast<uint32_t>(isPhoto) << 24) | (static_cast<uint32_t>(band) << 16) | freq;
}

bool VoiceModule::isBandEnabledForSecondary(Band band, const V1Settings& settings) {
    switch (band) {
    case BAND_LASER:
        return settings.secondaryLaser;
    case BAND_KA:
        return settings.secondaryKa;
    case BAND_K:
        return settings.secondaryK;
    case BAND_KU:
        return settings.secondaryK; // Ku reuses K's secondary toggle.
    case BAND_X:
        return settings.secondaryX;
    default:
        return false;
    }
}

AlertDirection VoiceModule::toAudioDirection(Direction dir) {
    if (dir & DIR_FRONT) {
        return AlertDirection::AHEAD;
    } else if (dir & DIR_REAR) {
        return AlertDirection::BEHIND;
    } else if (dir & DIR_SIDE) {
        return AlertDirection::SIDE;
    }
    return AlertDirection::UNKNOWN;
}

static bool isPhotoPresentation(const AlertData& alert) {
    return alert.band == BAND_K && alert.photoType != 0;
}

static AlertBand toAudioBand(const AlertData& alert) {
    if (isPhotoPresentation(alert))
        return AlertBand::PHOTO;

    const Band band = alert.band;
    switch (band) {
    case BAND_LASER:
        return AlertBand::LASER;
    case BAND_KA:
        return AlertBand::KA;
    case BAND_K:
        return AlertBand::K;
    case BAND_KU:
        return AlertBand::KU;
    case BAND_X:
        return AlertBand::X;
    default:
        return AlertBand::KA;
    }
}

static bool isValidAnnounceBand(Band band) {
    return band == BAND_LASER || band == BAND_KA || band == BAND_K || band == BAND_KU || band == BAND_X;
}

// A frequency-only row can carry no audible information. Keep selecting
// subsequent rows instead of handing a deliberately silent job to the worker.
static bool hasSpokenSecondaryDetail(const AlertData& alert, const V1Settings& settings) {
    return settings.voiceAlertMode != VOICE_MODE_FREQ_ONLY || alert.frequency != 0 ||
           alert.band == BAND_LASER || isPhotoPresentation(alert) ||
           (settings.voiceDirectionEnabled && alert.direction != DIR_NONE);
}

VoiceAction VoiceModule::process(const VoiceContext& ctx) {
    VoiceAction action = prepareAction(ctx);
    if (action.hasAction()) {
        commitAction(action, ctx.now);
    }
    return action;
}

bool VoiceModule::isContextSuppressed(const VoiceContext& ctx) const {
    if (!settings_)
        return true;
    const V1Settings& s = settings_->get();

    if (s.voiceAlertMode == VOICE_MODE_DISABLED)
        return true;

    if (s.muteVoiceIfVolZero && ctx.mainVolume == 0)
        return true;

    // aux0 bit 0 is the V1 audio gate. The visible mute LED is independently
    // debounced and may not match the current audio state.
    if (ctx.isSoftMuted)
        return true;

    if (ctx.isSuppressed)
        return true;

    if (ctx.isProxyConnected)
        return true;

    return false;
}

bool VoiceModule::canAnnounceContext(const VoiceContext& ctx) const {
    return !isContextSuppressed(ctx) && ctx.priority && ctx.priority->band != BAND_NONE;
}

VoiceAction VoiceModule::prepareAction(const VoiceContext& ctx) {
    observeAlerts(ctx);
    return selectObservedAction(ctx);
}

VoiceAction VoiceModule::selectObservedAction(const VoiceContext& ctx) {
    VoiceAction action; // Default = NONE
    if (!canAnnounceContext(ctx))
        return action;
    const V1Settings& s = settings_->get();

    // --- Priority Alert Logic ---

    const AlertData& priority = *ctx.priority;
    uint16_t currentFreq = (uint16_t)priority.frequency;
    const bool priorityIsPhoto = isPhotoPresentation(priority);

    // Query current state
    bool alertChanged = hasAlertChanged(priority.band, currentFreq, priorityIsPhoto);
    bool directionChanged = hasDirectionChanged(priority.direction);
    bool directionKnown = (priority.direction != DIR_NONE);
    bool cooldownPassed = hasCooldownPassed(ctx.now);

    const bool countStable = (ctx.now - lastCountStableSinceMs_) >= STABLE_COUNT_MS;

    // Convert direction for audio
    AlertDirection audioDir = toAudioDirection(priority.direction);

    // Case 1: New Alert (band or frequency changed)
    if (alertChanged && cooldownPassed) {
        if (!isValidAnnounceBand(priority.band))
            return action;

        action.type = VoiceAction::Type::ANNOUNCE_PRIORITY;
        action.band = toAudioBand(priority);
        action.freq = currentFreq;
        action.dir = audioDir;
        action.bogeyCount = s.announceBogeyCount ? (uint8_t)ctx.alertCount : 1;
        action.sourceBand = priority.band;
        action.sourcePhoto = priorityIsPhoto;
        action.sourceDirection = priority.direction;
        action.sourceAlertCount = static_cast<uint8_t>(ctx.alertCount);

        return action;
    }

    // Ignore transient DIR_NONE and count flutter before announcing direction.
    if (!alertChanged && directionChanged && cooldownPassed && s.voiceDirectionEnabled && directionKnown &&
        countStable) {
        bool throttled = shouldThrottleDirectionChange(ctx.now);
        if (throttled) {
            updateLastAnnouncedDirection(priority.direction);
            return action;
        }

        action.type = VoiceAction::Type::ANNOUNCE_DIRECTION;
        action.freq = currentFreq; // Identity is required if playback must be retried.
        action.dir = audioDir;
        // C: never speak bogey-count on direction-only updates — display owns
        // the count; voice is just the directional cue.
        action.bogeyCount = 0;
        action.sourceBand = priority.band;
        action.sourcePhoto = priorityIsPhoto;
        action.sourceDirection = priority.direction;
        action.sourceAlertCount = static_cast<uint8_t>(ctx.alertCount);

        return action;
    }

    // Announce count only with a new alert; the display owns subsequent count changes.

    // A distinct priority waiting for the normal voice cooldown still owns
    // the next announcement. A secondary must not restart that cooldown.
    if (alertChanged)
        return action;

    // --- Secondary Alert Logic ---

    if (s.announceSecondaryAlerts && ctx.alertCount > 1 && canAnnounceSecondary(ctx.now)) {
        for (int i = 0; i < ctx.alertCount; i++) {
            const AlertData& alert = ctx.alerts[i];
            if (!alert.isValid || alert.band == BAND_NONE)
                continue;
            uint16_t alertFreq = (uint16_t)alert.frequency;
            const bool alertIsPhoto = isPhotoPresentation(alert);

            // Skip priority alert
            if (alert.band == priority.band && alertFreq == currentFreq && alertIsPhoto == priorityIsPhoto)
                continue;

            // Skip if already announced
            if (isAlertAnnounced(alert.band, alertFreq, alertIsPhoto))
                continue;

            // Check band filter
            if (!isBandEnabledForSecondary(alert.band, s))
                continue;

            if (!isValidAnnounceBand(alert.band) || !hasSpokenSecondaryDetail(alert, s))
                continue;

            action.type = VoiceAction::Type::ANNOUNCE_SECONDARY;
            action.band = toAudioBand(alert);
            action.freq = alertFreq;
            action.dir = toAudioDirection(alert.direction);
            action.bogeyCount = 1;
            action.sourceBand = alert.band;
            action.sourcePhoto = alertIsPhoto;
            action.sourceDirection = alert.direction;
            action.sourceAlertCount = static_cast<uint8_t>(ctx.alertCount);

            return action;
        }
    }

    // --- Smart Threat Escalation ---

    if (s.announceSecondaryAlerts && ctx.alertCount > 1) {
        // Check for escalation triggers
        if (hasBogeyCountCooldownPassed(ctx.now)) {
            for (int i = 0; i < ctx.alertCount; i++) {
                const AlertData& alert = ctx.alerts[i];
                if (!alert.isValid || alert.band == BAND_NONE)
                    continue;
                if (alert.band == BAND_LASER)
                    continue;

                uint16_t alertFreq = (uint16_t)alert.frequency;
                const bool alertIsPhoto = isPhotoPresentation(alert);

                // Skip priority alert
                if (alert.band == priority.band && alertFreq == currentFreq && alertIsPhoto == priorityIsPhoto)
                    continue;
                if (ctx.isSoftMuted)
                    continue;
                if (!isBandEnabledForSecondary(alert.band, s))
                    continue;

                if (shouldAnnounceThreatEscalation(makeAlertId(alert.band, alertFreq, alertIsPhoto), (uint8_t)ctx.alertCount, ctx.now)) {
                    if (!isValidAnnounceBand(alert.band))
                        continue;

                    // Count direction breakdown
                    uint8_t aheadCount = 0, behindCount = 0, sideCount = 0, total = 0;
                    for (int j = 0; j < ctx.alertCount; j++) {
                        const AlertData& a = ctx.alerts[j];
                        if (!a.isValid || a.band == BAND_NONE)
                            continue;
                        total++;

                        if (a.direction & DIR_FRONT)
                            aheadCount++;
                        else if (a.direction & DIR_REAR)
                            behindCount++;
                        else if (a.direction & DIR_SIDE)
                            sideCount++;
                    }

                    if (!hasSpokenSecondaryDetail(alert, s) && !(s.announceBogeyCount && total >= 2))
                        continue;

                    action.type = VoiceAction::Type::ANNOUNCE_ESCALATION;
                    action.band = toAudioBand(alert);
                    action.freq = alertFreq;
                    action.dir = toAudioDirection(alert.direction);
                    action.bogeyCount = total;
                    action.aheadCount = aheadCount;
                    action.behindCount = behindCount;
                    action.sideCount = sideCount;
                    action.sourceBand = alert.band;
                    action.sourcePhoto = alertIsPhoto;
                    action.sourceDirection = alert.direction;
                    action.sourceAlertCount = static_cast<uint8_t>(ctx.alertCount);

                    return action;
                }
            }
        }
    }

    return action; // NONE
}

void VoiceModule::commitAction(const VoiceAction& action, const unsigned long acceptedAtMs) {
    switch (action.type) {
    case VoiceAction::Type::ANNOUNCE_PRIORITY:
        resetDirectionThrottle(acceptedAtMs);
        updateLastAnnounced(action.sourceBand, action.sourcePhoto, action.sourceDirection, action.freq,
                            acceptedAtMs);
        markPriorityAnnounced(acceptedAtMs);
        markAlertAnnounced(action.sourceBand, action.freq, action.sourcePhoto);
        break;
    case VoiceAction::Type::ANNOUNCE_DIRECTION:
        recordDirectionChange(acceptedAtMs);
        updateLastAnnouncedDirection(action.sourceDirection);
        updateLastAnnouncedTime(acceptedAtMs);
        markPriorityAnnounced(acceptedAtMs);
        break;
    case VoiceAction::Type::ANNOUNCE_SECONDARY:
        markAlertAnnounced(action.sourceBand, action.freq, action.sourcePhoto);
        updateLastAnnouncedTime(acceptedAtMs);
        break;
    case VoiceAction::Type::ANNOUNCE_ESCALATION:
        markThreatEscalationAnnounced(makeAlertId(action.sourceBand, action.freq, action.sourcePhoto));
        updateLastAnnouncedTime(acceptedAtMs);
        break;
    case VoiceAction::Type::NONE:
        break;
    }
}

void VoiceModule::clearAllState() {
    clearAnnouncedAlerts();
    clearAlertHistories();
    resetLastAnnounced();
    resetPriorityStability();
}

bool VoiceModule::isAlertAnnounced(Band band, uint16_t freq, bool isPhoto) {
    uint32_t id = makeAlertId(band, freq, isPhoto);
    for (int i = 0; i < announcedAlertCount_; i++) {
        if (announcedAlertIds_[i] == id)
            return true;
    }
    return false;
}

void VoiceModule::markAlertAnnounced(Band band, uint16_t freq, bool isPhoto) {
    uint32_t id = makeAlertId(band, freq, isPhoto);
    if (isAlertAnnounced(band, freq, isPhoto)) {
        return;
    }

    // Keep a FIFO window of recent IDs. Refusing new IDs when full would
    // repeatedly announce later bogeys. Eviction rearms the oldest; the
    // bounded shift runs only once per accepted announcement.
    if (announcedAlertCount_ >= MAX_ANNOUNCED_ALERTS) {
        memmove(&announcedAlertIds_[0], &announcedAlertIds_[1],
                sizeof(announcedAlertIds_[0]) * (MAX_ANNOUNCED_ALERTS - 1));
        announcedAlertCount_ = MAX_ANNOUNCED_ALERTS - 1;
    }
    announcedAlertIds_[announcedAlertCount_++] = id;
}

void VoiceModule::clearAnnouncedAlerts() {
    announcedAlertCount_ = 0;
    memset(announcedAlertIds_, 0, sizeof(announcedAlertIds_));
}

VoiceModule::AlertHistory* VoiceModule::findAlertHistory(uint32_t alertId) {
    for (int i = 0; i < alertHistoryCount_; i++) {
        if (alertHistories_[i].alertId == alertId) {
            return &alertHistories_[i];
        }
    }
    return nullptr;
}

VoiceModule::AlertHistory* VoiceModule::getOrCreateAlertHistory(uint32_t alertId, unsigned long now) {
    AlertHistory* h = findAlertHistory(alertId);
    if (h)
        return h;

    if (alertHistoryCount_ < MAX_ALERT_HISTORIES) {
        h = &alertHistories_[alertHistoryCount_++];
        h->alertId = alertId;
        h->currentBars = 0;
        h->lastUpdateMs = now;
        h->strongSinceMs = 0;
        h->wasWeak = false;
        h->escalationAnnounced = false;
        return h;
    }

    // Recycle oldest (by elapsed time, handles millis() wraparound)
    unsigned long oldestElapsed = 0;
    int oldestIdx = -1;
    for (int i = 0; i < alertHistoryCount_; i++) {
        unsigned long elapsed = now - alertHistories_[i].lastUpdateMs;
        if (elapsed > oldestElapsed) {
            oldestElapsed = elapsed;
            oldestIdx = i;
        }
    }
    if (oldestIdx >= 0) {
        h = &alertHistories_[oldestIdx];
        h->alertId = alertId;
        h->currentBars = 0;
        h->lastUpdateMs = now;
        h->strongSinceMs = 0;
        h->wasWeak = false;
        h->escalationAnnounced = false;
        return h;
    }

    return nullptr;
}

void VoiceModule::updateAlertHistory(uint32_t alertId, uint8_t bars, unsigned long now) {
    AlertHistory* h = getOrCreateAlertHistory(alertId, now);
    if (!h)
        return;

    if (static_cast<uint32_t>(now - h->lastUpdateMs) > HISTORY_STALE_MS) {
        h->wasWeak = false;
        h->currentBars = 0;
        h->escalationAnnounced = false;
    }
    h->observed = true;
    if (bars <= WEAK_THRESHOLD)
        h->wasWeak = true;

    if (bars >= STRONG_THRESHOLD) {
        if (h->currentBars < STRONG_THRESHOLD)
            h->strongSinceMs = now;
    } else {
        h->strongSinceMs = 0;
    }

    h->currentBars = bars;
    h->lastUpdateMs = now;
}

void VoiceModule::observeAlerts(const VoiceContext& ctx) {
    // A direction-only cue waits for a stable count, including count changes
    // observed while the detector is muted or the audio worker is occupied.
    const auto count = static_cast<uint8_t>(ctx.alertCount);
    if (!countStableTracked_ || count != prevAlertCount_) {
        prevAlertCount_ = count;
        lastCountStableSinceMs_ = ctx.now;
        countStableTracked_ = true;
    }
    // A mute or occupied worker may defer speech while the primary changes.
    // The secondary's stability window belongs to the observed primary.
    if (ctx.priority && ctx.priority->band != BAND_NONE) {
        const AlertData& primary = *ctx.priority;
        updatePriorityStability(makeAlertId(primary.band, static_cast<uint16_t>(primary.frequency),
                                            isPhotoPresentation(primary)), ctx.now);
    } else {
        resetPriorityStability();
    }
    if (!settings_ || !settings_->get().announceSecondaryAlerts || !ctx.priority ||
        !ctx.alerts || ctx.alertCount < 2) {
        alertHistoryCount_ = 0;
        return;
    }
    for (int i = 0; i < alertHistoryCount_; ++i) alertHistories_[i].observed = false;
    for (int i = 0; i < ctx.alertCount; ++i) {
        const AlertData& row = ctx.alerts[i];
        if (!row.isValid || row.band == BAND_NONE || row.band == BAND_LASER ||
            (row.band == ctx.priority->band && row.frequency == ctx.priority->frequency &&
             isPhotoPresentation(row) == isPhotoPresentation(*ctx.priority))) continue;
        const uint16_t frequency = static_cast<uint16_t>(row.frequency);
        const uint8_t bars = getAlertBars(row);
        const bool photo = isPhotoPresentation(row);
        updateAlertHistory(makeAlertId(row.band, frequency, photo), bars, ctx.now);
        if (row.band == BAND_K && bars >= STRONG_THRESHOLD) {
            // A brief K/Photo relabel can interrupt delivery of an already
            // earned rise. Keep it with its original label while this physical
            // row stays strong. Time under the other label cannot earn a rise.
            AlertHistory* other = findAlertHistory(makeAlertId(BAND_K, frequency, !photo));
            if (other && static_cast<uint32_t>(ctx.now - other->lastUpdateMs) <= HISTORY_STALE_MS &&
                other->hasUnheardSustainedRise(other->lastUpdateMs)) {
                other->observed = true;
            }
        }
    }
    // An absent secondary lost continuity even when it returns at the same
    // millisecond, or when another clip prevented selection on this frame.
    for (int i = alertHistoryCount_ - 1; i >= 0; --i) {
        if (!alertHistories_[i].observed) alertHistories_[i] = alertHistories_[--alertHistoryCount_];
    }
}

bool VoiceModule::shouldAnnounceThreatEscalation(uint32_t alertId, uint8_t totalBogeys, unsigned long now) {
    AlertHistory* h = findAlertHistory(alertId);
    if (!h)
        return false;

    return totalBogeys <= MAX_BOGEYS_FOR_ESCALATION && h->hasUnheardSustainedRise(now);
}

void VoiceModule::markThreatEscalationAnnounced(uint32_t alertId) {
    AlertHistory* h = findAlertHistory(alertId);
    if (h)
        h->escalationAnnounced = true;
}

void VoiceModule::clearAlertHistories() {
    alertHistoryCount_ = 0;
    memset(alertHistories_, 0, sizeof(alertHistories_));
}

void VoiceModule::resetDirectionThrottle(unsigned long now) {
    directionChangeCount_ = 0;
    directionChangeWindowStart_ = now;
}

bool VoiceModule::shouldThrottleDirectionChange(unsigned long now) {
    if (now - directionChangeWindowStart_ > DIRECTION_THROTTLE_WINDOW_MS) {
        return false;
    }
    return static_cast<uint8_t>(directionChangeCount_ + 1u) > DIRECTION_CHANGE_LIMIT;
}

void VoiceModule::recordDirectionChange(unsigned long now) {
    if (now - directionChangeWindowStart_ > DIRECTION_THROTTLE_WINDOW_MS) {
        directionChangeCount_ = 0;
        directionChangeWindowStart_ = now;
    }
    directionChangeCount_++;
}

void VoiceModule::updatePriorityStability(uint32_t currentAlertId, unsigned long now) {
    if (currentAlertId != lastPriorityAlertId_) {
        lastPriorityAlertId_ = currentAlertId;
        priorityStableSince_ = now;
        priorityStabilityTracked_ = true;
    }
}

void VoiceModule::markPriorityAnnounced(unsigned long now) {
    lastPriorityAnnouncementTime_ = now;
}

void VoiceModule::resetPriorityStability() {
    priorityStableSince_ = 0;
    priorityStabilityTracked_ = false;
    lastPriorityAlertId_ = 0xFFFFFFFF;
}

bool VoiceModule::canAnnounceSecondary(unsigned long now) const {
    return priorityStabilityTracked_ && (now - priorityStableSince_ >= PRIORITY_STABILITY_MS) &&
           (now - lastPriorityAnnouncementTime_ >= POST_PRIORITY_GAP_MS);
}

bool VoiceModule::hasAlertChanged(Band band, uint16_t freq, bool isPhoto) const {
    return (band != lastVoiceAlertBand_) || (freq != lastVoiceAlertFrequency_) ||
           (isPhoto != lastVoiceAlertWasPhoto_);
}

bool VoiceModule::hasDirectionChanged(Direction dir) const {
    return dir != lastVoiceAlertDirection_;
}

bool VoiceModule::hasCooldownPassed(unsigned long now) const {
    // Before the first announcement there is nothing to cool down from — the
    // 0-initialized timestamp must not suppress the boot-window announcement.
    if (!hasAnnouncedOnce_)
        return true;
    return (now - lastVoiceAlertTime_ >= VOICE_ALERT_COOLDOWN_MS);
}

bool VoiceModule::hasBogeyCountCooldownPassed(unsigned long now) const {
    if (!hasAnnouncedOnce_)
        return true;
    return (now - lastVoiceAlertTime_ >= BOGEY_COUNT_COOLDOWN_MS);
}

void VoiceModule::updateLastAnnounced(Band band, bool isPhoto, Direction dir, uint16_t freq, unsigned long now) {
    lastVoiceAlertBand_ = band;
    lastVoiceAlertWasPhoto_ = isPhoto;
    lastVoiceAlertDirection_ = dir;
    lastVoiceAlertFrequency_ = freq;
    lastVoiceAlertTime_ = now;
    hasAnnouncedOnce_ = true;
}

void VoiceModule::updateLastAnnouncedDirection(Direction dir) {
    lastVoiceAlertDirection_ = dir;
}

void VoiceModule::updateLastAnnouncedTime(unsigned long now) {
    lastVoiceAlertTime_ = now;
    hasAnnouncedOnce_ = true;
}

void VoiceModule::resetLastAnnounced() {
    lastVoiceAlertBand_ = BAND_NONE;
    lastVoiceAlertWasPhoto_ = false;
    lastVoiceAlertDirection_ = DIR_NONE;
    lastVoiceAlertFrequency_ = 0xFFFF;
    lastVoiceAlertTime_ = 0;
    hasAnnouncedOnce_ = false;
    prevAlertCount_ = 0;
    lastCountStableSinceMs_ = 0;
    countStableTracked_ = false;
}
