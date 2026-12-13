#include "wifi_auto_timeout_module.h"

WifiAutoTimeoutResult WifiAutoTimeoutModule::evaluate(const WifiAutoTimeoutInput& input) const {
    WifiAutoTimeoutResult result;
    result.timeoutEnabled = (input.timeoutMins != 0);
    if (!result.timeoutEnabled || !input.setupModeActive) {
        return result;
    }
    if (input.maintenanceBootMode) {
        result.maintenanceSuppressed = true;
        return result;
    }

    result.timeoutMs = static_cast<unsigned long>(input.timeoutMins) * 60UL * 1000UL;
    // Compare elapsed ages on the device's 32-bit clock. A small stamp
    // after wrap is newer than a large one before it. Zero means unseen.
    const auto age = [&input](unsigned long stamp) {
        return static_cast<uint32_t>(input.nowMs - stamp);
    };
    result.lastActivityMs = input.lastClientSeenMs;
    if (input.lastUiActivityMs != 0 &&
        (result.lastActivityMs == 0 || age(input.lastUiActivityMs) < age(result.lastActivityMs))) {
        result.lastActivityMs = input.lastUiActivityMs;
    }
    result.timeoutElapsed = age(input.setupModeStartMs) >= result.timeoutMs;
    const auto anchor = result.lastActivityMs == 0 ? input.setupModeStartMs : result.lastActivityMs;
    result.inactiveEnough = age(anchor) >= input.inactivityGraceMs;
    result.shouldStop = result.timeoutElapsed && result.inactiveEnough && (input.staCount == 0);
    return result;
}

WifiNoClientTimeoutResult WifiAutoTimeoutModule::evaluateNoClient(const WifiNoClientTimeoutInput& input) const {
    WifiNoClientTimeoutResult result;
    if (input.clientPresent || input.staConnectInProgress) {
        result.refreshLastSeen = true;
        return result;
    }
    if (input.maintenanceBootMode) {
        result.refreshLastSeen = true;
        result.maintenanceSuppressed = true;
        return result;
    }
    if (input.lastAnyClientSeenMs == 0) {
        return result;
    }

    result.timeoutMs = input.autoStarted ? input.autoTimeoutMs : input.manualTimeoutMs;
    result.shouldStop = result.timeoutMs > 0 &&
                        static_cast<uint32_t>(input.nowMs - input.lastAnyClientSeenMs) >= result.timeoutMs;
    return result;
}
