#pragma once

#include "quiet_coordinator_module.h"

template <typename SpeedMuteLike>
void QuietCoordinatorModule::applyVoicePresentation(VoiceContext& voiceCtx, const SpeedMuteLike* speedMute,
                                                    bool hasAlert) {
    syncCommittedState();
    // Speed suppression applies to every band, including an accepted job
    // whose original alert has already cleared from the display.
    const bool speedSuppressed = hasAlert && speedMute && speedMute->getSettings().voice &&
                                 speedMute->getState().muteActive;
    voiceCtx.isSuppressed = inTheBoxSuppressVoice_ || speedSuppressed;
    presentation_.voiceSuppressed = voiceCtx.isSuppressed;
    presentation_.voiceAllowVolZeroBypass = false;
}
