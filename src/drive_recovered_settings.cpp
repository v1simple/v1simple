#include <drive_runtime.h>

#include "audio_beep.h"
#include "settings.h"

void DriveRuntime::syncRecoveredSettings() {
    const uint32_t revision = settings_.recoveryRevision();
    if (revision == observedSettingsRecoveryRevision_) return;
    const V1Settings& recovered = settings_.get();
    // These owners were initialized from provisional defaults when NVS was
    // unavailable. Adopt the recovered configuration before runtime-to-settings
    // synchronization can mistake an empty OBD address for a user change.
    gps_.setEnabled(false);
    gps_.begin(recovered.gpsEnabled, recovered.gpsBaud);
    obd_.begin(&obdBle_, recovered.obdEnabled, recovered.obdSavedAddress.c_str(),
               recovered.obdSavedAddrType, recovered.obdMinRssi);
    obdSettingsSync_.begin(&settings_, &obd_);
    speed_.syncEnabledInputs(recovered.obdEnabled, recovered.gpsEnabled);
    alp_.begin(recovered.alpEnabled);
    const bool applyBrightness = !power_.ownsDisplayPresentation();
    const bool slidersActive = touchUi_.syncRecoveredSliderSettings(applyBrightness);
    if (!slidersActive) audio_set_volume(recovered.voiceVolume);
    display_.updateColorTheme(makeDisplayStyleView(settings_));
    display_.forceNextRedraw();
    if (applyBrightness && !slidersActive) display_.setBrightness(recovered.brightness);
    ble_.setProxyRuntimeEnabled(!parkedDetectorBoot_ && recovered.proxyBLE, recovered.proxyName.c_str());
    connectionCycle_.requestRecoveredSettingsAdmission();
    observedSettingsRecoveryRevision_ = revision;
}
