#include "wifi_maintenance_recovery_module.h"

void WifiMaintenanceRecoveryModule::reset() {
    downObserved_ = false;
    retryAnchorMs_ = 0;
    attempts_ = 0;
}

WifiMaintenanceRecoveryResult WifiMaintenanceRecoveryModule::evaluate(const WifiMaintenanceRecoveryInput& input) {
    WifiMaintenanceRecoveryResult result;
    if (!input.maintenanceBootActive || input.wifiServiceReachable) {
        reset();
        return result;
    }

    if (!downObserved_) {
        // First observation of the service being down: anchor the schedule.
        // Track anchoring separately so millis()==0 and repeated evaluations
        // during that first tick cannot look like an elapsed rollover.
        downObserved_ = true;
        retryAnchorMs_ = input.nowMs;
        return result;
    }

    const auto delayMs = attempts_ == 0 ? kFirstRetryDelayMs : kRetryIntervalMs;
    if (input.nowMs - retryAnchorMs_ >= delayMs) {
        retryAnchorMs_ = input.nowMs;
        result.attemptRestart = true;
        result.attemptNumber = ++attempts_;
    }
    return result;
}
