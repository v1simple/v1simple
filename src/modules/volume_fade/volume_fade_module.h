#pragma once

#include <stdint.h>

class SettingsManager;

struct VolumeFadeContext {
    bool hasAlert = false;
    bool alertEpisodeEnded = false;
    bool alertMuted = false;
    bool alertSuppressed = false;
    bool volumeOwnerChanged = false;
    bool restoring = false;
    bool waitingForSound = false;
    bool reducedBySpeed = false;
    uint8_t currentVolume = 0;
    uint16_t currentFrequency = 0;
    bool priorityIsLaser = false;
    uint32_t now = 0;
};

// Fade owns the alert timer and priority history. The quiet coordinator
// arbitrates the two requested levels and owns all detector transactions.
class VolumeFadeModule {
  public:
    static constexpr uint8_t NoLimit = 0xFF;
    void begin(SettingsManager* settings) { settings_ = settings; }
    void reset();
    bool enabled() const;
    uint8_t process(const VolumeFadeContext& ctx);
    bool hasActiveVolumeOverride() const { return tracking_ || releasing_; }
    bool needsServiceWithoutPacket(bool liveInput) const { return tracking_ && !liveInput; }
    void restored(uint32_t now);

  private:
    SettingsManager* settings_ = nullptr;
    uint32_t start_ = 0;
    bool tracking_ = false;
    bool releasing_ = false;
    bool delayed_ = false;
    bool manual_ = false;
    uint16_t manualFrequency_ = 0;
    bool manualLaser_ = false;
    uint8_t limit_ = NoLimit;
    bool seenLaser_ = false;
    static constexpr unsigned Capacity = 15;
    uint16_t seen_[Capacity] = {};
    unsigned next_ = 0;
    bool remember(uint16_t frequency, bool laser);
};
