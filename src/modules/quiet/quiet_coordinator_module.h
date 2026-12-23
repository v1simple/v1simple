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
    // Apply an AutoPush baseline pair without lifting an active speed-volume override.
    bool sendAutoPushVolume(uint8_t volume, uint8_t muteVolume);
    bool sendAutoPushVolume(uint8_t volume, uint8_t muteVolume, uint8_t aux0);
    SendResult sendAutoPushVolumeResult(uint8_t volume, uint8_t muteVolume, uint8_t aux0);
    // A settings transaction may only promise exact volume readback when the
    // coordinator will send the requested pair immediately. During an active
    // speed-volume override AutoPush updates a later restore baseline instead.
    bool canApplyAutoPushVolumeExactly() const {
        return !speedVolActive_ && pendingSpeedVolRestoreVol_ == 0xFF && !pendingFadeAction_ &&
               presentation_.activeVolumeOwner != QuietOwner::VolumeFade;
    }
    bool hasDriverVolume() const { return driverVolumeChosen_; }
    // Hold competing volume writes between the profile write and its canonical
    // 0x3D all-volume readback. Other owners receive NOT_YET and retain their existing
    // retry behavior rather than overwriting the value being verified.
    bool beginAutoPushVolumeTransaction();
    void endAutoPushVolumeTransaction(bool verified);

    bool speedRestoreDueWithoutPacket(uint32_t nowMs, bool wantsMute);
    bool retryPendingSpeedVolRestore(uint32_t nowMs);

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
    void refreshPendingState();
    void resetInTheBoxSession();
    void cancelInTheBoxCommand();
    void recordInTheBoxManualOverride(uint32_t nowMs);
    InTheBoxDecision observeInTheBoxTable(uint32_t nowMs);
    bool consumeFadeAlertEnd();
    bool hasLiveFadeInput(uint32_t nowMs) const;
    bool fadeOwnerChanged(uint32_t session) const;
    void beginSpeedDropObservation(uint32_t ingress);
    bool speedRestoreWriteCurrent() const;
    bool speedVolumeChangedByDriver(uint32_t nowMs);
    void submitSpeedDrop(uint32_t nowMs, uint8_t volume);
    bool speedDropDue(uint32_t nowMs) const;
    bool changedAfterSpeedRestore();
    void setPendingSpeedRestore(uint8_t volume, uint8_t muteVolume);
    void noteSpeedRestoreSent(uint32_t sessionGeneration, uint32_t ingressBoundary);
    void submitPendingSpeedRestore(uint32_t nowMs);
    void reconcilePendingSpeedRestore(bool allowConfirmation = true);

    template <typename SpeedMuteLike> void updateSpeedVolPresentation(const SpeedMuteLike* speedMute);

    V1BLEClient* ble_ = nullptr;
    PacketParser* parser_ = nullptr;

    QuietDesiredState desired_{};
    QuietCommittedState committed_{};
    QuietPresentationState presentation_{};
    char volumeDetectorAddress_[18] = {};
    // Volume and mute policy run independently and must each observe a takeover.
    uint32_t volumeProxyEpoch_ = 0;
    uint32_t muteProxyEpoch_ = 0;

    bool speedVolActive_ = false;
    bool driverVolumeChosen_ = false;
    enum class SpeedVolumeChoice : uint8_t { Automatic, Restored, Driver };
    SpeedVolumeChoice speedChoice_ = SpeedVolumeChoice::Automatic;
    std::optional<uint32_t> speedVolumeEpisode_;
    uint8_t restoredMainVolume_ = 0;
    uint8_t restoredMuteVolume_ = 0;
    uint32_t speedDropIngress_ = 0;
    uint8_t speedDropPriorVolume_ = 0xFF;
    uint8_t speedDropPriorMuteVolume_ = 0;
    bool awaitingLateRestore_ = false;
    bool immediateZeroSent_ = false;
    uint32_t speedDropSession_ = 0;
    uint32_t speedDropWriteRevision_ = 0;
    uint8_t speedVolSavedOriginal_ = 0xFF;
    uint8_t speedVolSavedMuteVol_ = 0;
    bool speedVolBaselineUpdated_ = false; // A newer AutoPush pair supersedes the captured fade baseline.
    uint8_t pendingSpeedVolRestoreVol_ = 0xFF;
    uint8_t pendingSpeedVolRestoreMuteVol_ = 0;
    uint32_t pendingSpeedVolRestoreLastRetryMs_ = 0;
    bool speedRestoreSent_ = false;
    bool immediateRestoreSent_ = false;
    uint32_t speedRestoreSentSession_ = 0;
    uint32_t speedRestoreSentIngress_ = 0;
    uint32_t speedRestoreObservationSession_ = 0;
    uint32_t speedRestoreObservationIngress_ = 0;
    uint32_t speedRestoreWriteRevision_ = 0;
    uint8_t speedRestoreReducedVolume_ = 0;
    uint8_t speedRestoreReducedMuteVolume_ = 0;
    uint8_t speedRestorePreviousVolume_ = 0xFF;
    uint8_t speedRestorePreviousMuteVolume_ = 0;
    bool speedRestoreHintInvalidated_ = false;
    std::optional<uint32_t> speedReleaseWaitMs_;
    uint32_t speedVolLastRetryMs_ = 0;
    bool pendingFadeAction_ = false;
    uint8_t pendingFadeVolume_ = 0;
    uint8_t pendingFadeMuteVolume_ = 0;
    uint16_t pendingFadeFrequency_ = 0;
    bool pendingFadeLaser_ = false;
    uint32_t pendingFadeLastAttemptMs_ = 0;
    uint32_t pendingFadeSession_ = 0;
    uint32_t fadeWriteRevision_ = 0;
    uint32_t fadeWriteIngress_ = 0;
    // Restoration authority outlives delivery/confirmation of the reduction.
    uint32_t fadeAuthorityWriteRevision_ = 0;
    uint32_t fadeAuthoritySession_ = 0;
    uint8_t fadeWriteBaselineVolume_ = 0;
    uint8_t fadeWriteBaselineMuteVolume_ = 0;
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
};
