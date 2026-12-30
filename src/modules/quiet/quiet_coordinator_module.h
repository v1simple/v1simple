#pragma once

#include <Arduino.h>
#include <stdint.h>
#include <optional>
#include "modules/in_the_box/in_the_box_module.h"

class V1BLEClient;
class PacketParser;
struct VoiceContext;
enum class SendResult;

enum class QuietOwner : uint8_t {
    None = 0,
    SpeedVolume,
    VolumeFade,
    TapGesture,
    WifiCommand,
    AutoPush,
    InTheBox,
};

const char* quietOwnerName(QuietOwner owner);

struct QuietDesiredState {
    QuietOwner muteOwner = QuietOwner::None;
    bool mutePending = false;
    bool mute = false;

    QuietOwner volumeOwner = QuietOwner::None;
    bool volumePending = false;
    uint8_t volume = 0xFF;
    uint8_t muteVolume = 0;
};

struct QuietCommittedState {
    bool connected = false;
    bool hasDisplayState = false;
    bool muted = false;
    uint8_t mainVolume = 0;
    uint8_t muteVolume = 0;
};

struct QuietPresentationState {
    QuietOwner activeMuteOwner = QuietOwner::None;
    QuietOwner activeVolumeOwner = QuietOwner::None;
    bool speedVolZeroActive = false;
    bool voiceSuppressed = false;
    bool voiceAllowVolZeroBypass = false;
    bool effectiveMuted = false;
};

class QuietCoordinatorModule {
  public:
    void begin(V1BLEClient* bleClient, PacketParser* parser);

    template <typename VolumeFadeLike>
    void beginDetectorVolumeSession(const char* canonicalAddress, VolumeFadeLike* volumeFade);
    template <typename VolumeFadeLike>
    bool syncProxyVolumeOwnership(VolumeFadeLike* volumeFade);

    // The applied configuration belongs to one detector session. Persistence
    // and profile activation are owned by the runtime, not the audio loop.
    void setInTheBoxSettings(const V1InTheBoxSettings& settings, uint32_t sessionGeneration);
    void processInTheBox(uint32_t nowMs);
    void setInTheBoxSuspended(bool suspended) { inTheBoxSuspended_ = suspended; }
    const V1InTheBoxSettings& inTheBoxSettings() const { return inTheBoxSettings_; }
    bool inTheBoxMuteActive() const { return inTheBoxOwnsMute_; }

    bool sendMute(QuietOwner owner, bool muted);
    SendResult sendMuteResult(QuietOwner owner, bool muted);
    bool sendVolume(QuietOwner owner, uint8_t volume, uint8_t muteVolume);
    SendResult sendVolumeResult(QuietOwner owner, uint8_t volume, uint8_t muteVolume);
    // Apply an AutoPush profile pair without lifting an active speed-volume override.
    bool sendAutoPushVolume(uint8_t volume, uint8_t muteVolume, uint8_t aux0 = 0);
    SendResult sendAutoPushVolumeResult(uint8_t volume, uint8_t muteVolume, uint8_t aux0);
    bool canApplyAutoPushVolumeExactly() const {
        return !volumeBusy() && presentation_.activeVolumeOwner != QuietOwner::VolumeFade;
    }
    bool hasDriverVolume() const { return driverVolumeChosen_; }
    // Hold competing volume writes between the profile write and its canonical
    // 0x3D all-volume readback. Other owners receive NOT_YET and retain their existing
    // retry behavior rather than overwriting the value being verified.
    bool beginAutoPushVolumeTransaction();
    void endAutoPushVolumeTransaction(bool verified);

    bool speedRestoreDueWithoutPacket(uint32_t nowMs, bool wantsMute);

    template <typename SpeedMuteLike, typename VolumeFadeLike>
    bool processSpeedVolume(uint32_t nowMs, const SpeedMuteLike& speedMute, VolumeFadeLike* volumeFade);

    template <typename VolumeFadeLike> bool executeVolumeFade(uint32_t nowMs, VolumeFadeLike* volumeFade);
    template <typename VolumeFadeLike>
    bool fadeNeedsServiceWithoutPacket(uint32_t nowMs, const VolumeFadeLike& volumeFade) const;

    template <typename SpeedMuteLike>
    void applyVoicePresentation(VoiceContext& voiceCtx, const SpeedMuteLike* speedMute, bool hasAlert);

    const QuietDesiredState& getDesiredState() const { return desired_; }
    QuietCommittedState getCommittedState();
    const QuietPresentationState& getPresentationState() const { return presentation_; }

  private:
    void reset();
    bool phoneConnected() const;
    bool phoneTookControl(uint32_t& observedEpoch) const;
    void resetVolumeState();
    void syncCommittedState();
    void resetInTheBoxSession();
    void cancelInTheBoxCommand();
    void recordInTheBoxManualOverride(uint32_t nowMs);
    InTheBoxDecision observeInTheBoxTable(uint32_t nowMs);
    bool consumeFadeAlertEnd();
    bool hasLiveFadeInput(uint32_t nowMs) const;
    bool volumeSupported() const;
    bool volumeBusy() const;
    void cancelVolumeCommand();
    bool observeVolume(uint32_t now);
    bool serviceVolume(uint32_t now, uint8_t speedLimit, uint8_t fadeLimit, bool laser);
    bool deliverVolume(uint32_t now);
    bool readRestorePair(uint32_t now);
    void driverChoice();
    void applyProfile();

    template <typename VolumeFadeLike>
    bool processVolume(uint32_t now, VolumeFadeLike* fade, uint8_t speedLimit, bool newLow = false);

    V1BLEClient* ble_ = nullptr;
    PacketParser* parser_ = nullptr;

    QuietDesiredState desired_{};
    QuietCommittedState committed_{};
    QuietPresentationState presentation_{};
    char volumeDetectorAddress_[18] = {};
    // Volume and mute policy run independently and must each observe a takeover.
    uint32_t volumeProxyEpoch_ = 0;
    uint32_t muteProxyEpoch_ = 0;

    static constexpr uint8_t NoLimit = 0xFF;
    struct Pair {
        uint8_t main = NoLimit;
        uint8_t muted = 0;
        bool matches(uint8_t m, uint8_t u) const { return main == m && muted == u; }
    };
    // Exactly one transaction, regardless of how many limits are active.
    enum class Phase : uint8_t { Idle, Lower, Held, Read, Restore, Watch };
    struct Volume {
        Phase phase = Phase::Idle;
        QuietOwner owner = QuietOwner::None;
        uint8_t limit = NoLimit;
        Pair reduced;
        Pair target;
        uint32_t session = 0;
        uint32_t ingress = 0;
        uint32_t revision = 0;
        uint32_t at = 0;
        uint32_t interval = 0;
        bool sent = false;
        bool laser = false;
        bool verifyRelease = false;
        bool recheckRestore = false;
        uint32_t checkedZeroPanel = 0;

        bool restoring() const { return phase == Phase::Read || phase == Phase::Restore; }

        void prepareRestore(Pair pair, uint32_t boundary) {
            target = pair;
            ingress = boundary;
            phase = Phase::Restore;
            sent = false;
            interval = 0;
        }
    } volume_;
    Pair profile_, applying_;
    bool driverVolumeChosen_ = false;
    std::optional<uint32_t> driverEpisode_;
    std::optional<uint32_t> speedEpisode_;
    std::optional<uint32_t> speedReleaseWaitMs_;
    bool speedActive_ = false;
    uint32_t fadeAlertLifetime_ = 0;
    uint32_t fadeAlertSession_ = 0;
    bool fadeAlertLifetimeKnown_ = false;
    bool autoPushVolumeTransactionActive_ = false;
    V1InTheBoxSettings inTheBoxSettings_{};
    InTheBoxModule inTheBox_;
    uint32_t inTheBoxSession_ = 0;
    uint32_t inTheBoxLifetime_ = 0;
    bool inTheBoxLifetimeKnown_ = false;
    bool inTheBoxOwnsMute_ = false;
    bool inTheBoxManualOverride_ = false;
    uint32_t inTheBoxManualOverrideLifetime_ = 0;
    bool inTheBoxInsidePending_ = false;
    bool inTheBoxCommandPending_ = false;
    bool inTheBoxCommandMute_ = false;
    bool inTheBoxCommandSent_ = false;
    // Cancelling transport cannot undo a mute already
    // applied by the detector. Retain that obligation only for the same V1.
    bool inTheBoxMuteInFlight_ = false;
    bool inTheBoxRecoveryPending_ = false;
    bool inTheBoxMuteConfirmed_ = false;
    uint32_t inTheBoxCommandRevision_ = 0;
    uint32_t inTheBoxCommandIngress_ = 0;
    uint32_t inTheBoxLastAttemptMs_ = 0;
    bool inTheBoxAttempted_ = false;
    bool inTheBoxSuppressVoice_ = false;
    bool inTheBoxSuspended_ = false;
    static constexpr uint32_t IN_THE_BOX_RETRY_MS = 100;
    static constexpr uint32_t FADE_RETRY_INTERVAL_MS = 25;
    static constexpr uint32_t SPEED_VOL_RETRY_INTERVAL_MS = 75;
    static constexpr uint32_t SPEED_VOL_FEEDBACK_MS = 100;
    // A restore can take over 200 ms to reach the display. Allow for
    // notification latency before asking whether the reduction persists.
    static constexpr uint32_t SPEED_RESTORE_RECHECK_MS = 300;
};
