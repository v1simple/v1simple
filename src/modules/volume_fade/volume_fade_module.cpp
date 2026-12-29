#include "volume_fade_module.h"
#include "settings.h"

bool VolumeFadeModule::enabled() const {
    return settings_ && settings_->get().alertVolumeFadeEnabled;
}

void VolumeFadeModule::reset() {
    auto* settings = settings_;
    *this = {};
    settings_ = settings;
}

bool VolumeFadeModule::remember(uint16_t frequency, bool laser) {
    if (laser) {
        const bool first = !seenLaser_;
        seenLaser_ = true;
        return first;
    }
    if (!frequency) return false;
    for (auto seen : seen_) if (seen == frequency) return false;
    seen_[next_] = frequency;
    next_ = (next_ + 1) % Capacity;
    return true;
}

void VolumeFadeModule::restored(uint32_t now) {
    // A new alert can start while speed volume is being restored, without
    // a prior fade to release. Keep an uninterrupted active fade in place.
    if (tracking_ && limit_ == NoLimit &&
        (!releasing_ || delayed_ || now - start_ >= settings_->get().alertVolumeFadeDelaySec * 1000u))
        start_ = now;
    releasing_ = delayed_ = false;
}

uint8_t VolumeFadeModule::process(const VolumeFadeContext& c) {
    if (!enabled()) {
        reset();
        return NoLimit;
    }
    if (c.volumeOwnerChanged) {
        reset();
        manual_ = c.hasAlert;
        manualFrequency_ = c.currentFrequency;
        manualLaser_ = c.priorityIsLaser;
        return NoLimit;
    }
    if (manual_) {
        if (c.hasAlert && !c.alertEpisodeEnded && manualFrequency_ == c.currentFrequency &&
            manualLaser_ == c.priorityIsLaser) return NoLimit;
        reset();
    }
    if (c.alertEpisodeEnded || !c.hasAlert || c.alertSuppressed || (c.alertMuted && limit_ == NoLimit)) {
        const bool release = releasing_ || limit_ != NoLimit;
        reset();
        releasing_ = release;
        if (!c.hasAlert || c.alertSuppressed || c.alertMuted) return NoLimit;
    }
    if (!tracking_) {
        tracking_ = true;
        start_ = c.now;
        remember(c.currentFrequency, c.priorityIsLaser);
    }
    if (limit_ != NoLimit && remember(c.currentFrequency, c.priorityIsLaser)) {
        limit_ = NoLimit;
        releasing_ = true;
        start_ = c.now;
    }
    if (c.restoring || releasing_) {
        if (c.waitingForSound || c.reducedBySpeed) delayed_ = true;
        return NoLimit;
    }
    const auto& s = settings_->get();
    if (limit_ == NoLimit && c.now - start_ >= s.alertVolumeFadeDelaySec * 1000u) {
        // A zero fade would trigger the detector's mute indicator.
        const uint8_t level = s.alertVolumeFadeVolume ? s.alertVolumeFadeVolume : 1;
        if (c.currentVolume > level || c.reducedBySpeed) {
            remember(c.currentFrequency, c.priorityIsLaser);
            limit_ = level;
        }
    }
    return limit_;
}
