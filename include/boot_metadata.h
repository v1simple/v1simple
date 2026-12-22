#pragma once

#include "boot_shutdown_evidence.h"
#include "../src/settings_keys.h"
#include "settings_nvs_reader.h"

namespace BootMetadata {

enum class BootRequest { Unavailable, Normal, Maintenance };

inline BootRequest consumeMaintenanceRequest() {
    Preferences writer;
    if (!writer.begin("v1boot", false)) return BootRequest::Unavailable;
    SettingsNvsReader reader("v1boot");
    const bool requested = reader.getBool(kNvsMaintenanceBootReq);
    if (!reader.good()) return BootRequest::Unavailable;
    if (!requested) return BootRequest::Normal;
    return writer.putBool(kNvsMaintenanceBootReq, false) == 1 ? BootRequest::Maintenance :
                                                               BootRequest::Unavailable;
}

inline uint32_t reserveBootId() {
    Preferences writer;
    if (!writer.begin("v1boot", false)) return 0;
    SettingsNvsReader reader("v1boot");
    const uint32_t previous = reader.getUInt(kNvsBootId);
    const bool legacyClean = reader.getBool(kNvsCleanShutdn);
    if (!reader.good() || previous == UINT32_MAX) return 0;
    if (legacyClean && writer.putBool(kNvsCleanShutdn, false) != 1) return 0;
    const uint32_t next = previous + 1;
    return writer.putUInt(kNvsBootId, next) == sizeof(next) ? next : 0;
}

// A running boot that could not reserve an ID breaks the chain of recorded
// predecessors. Keep that uncertainty if flash accepts either independent key.
inline bool recordUnidentifiedBoot() {
    Preferences writer;
    return writer.begin("v1boot", false) &&
           (writer.putUInt(kNvsLastCleanBoot, UINT32_MAX) == sizeof(uint32_t) ||
            writer.putUInt(kNvsAbortedBoot, UINT32_MAX) == sizeof(uint32_t));
}

// The old unscoped boolean cannot identify which boot completed. A new
// record names the specific reserved boot, even when power is lost before
// the following boot can initialize storage for its own shutdown marker.
inline ShutdownEvidence previousShutdown(uint32_t currentBootId) {
    if (currentBootId == 0) return ShutdownEvidence::Unknown;
    SettingsNvsReader reader("v1boot");
    const bool present = reader.isKey(kNvsLastCleanBoot);
    const uint32_t lastClean = reader.getUInt(kNvsLastCleanBoot);
    const uint32_t aborted = reader.getUInt(kNvsAbortedBoot);
    if (!reader.good() || !present || lastClean == UINT32_MAX || aborted == UINT32_MAX)
        return ShutdownEvidence::Unknown;
    const uint32_t previous = currentBootId - 1;
    return previous && lastClean == previous && aborted != previous ? ShutdownEvidence::Clean :
                                                                      ShutdownEvidence::Unclean;
}

inline bool writeShutdownEvidence(uint32_t bootId, bool clean) {
    if (bootId == 0) return false;
    Preferences writer;
    if (!writer.begin("v1boot", false)) return false;
    if (!clean) {
        // If replacing the prepared clean receipt fails, an independent abort
        // receipt for this boot can still veto it after unexpected power loss.
        return writer.putUInt(kNvsLastCleanBoot, 0) == sizeof(uint32_t) ||
               writer.putUInt(kNvsAbortedBoot, bootId) == sizeof(uint32_t);
    }
    SettingsNvsReader reader("v1boot");
    const uint32_t aborted = reader.getUInt(kNvsAbortedBoot);
    if (!reader.good() || writer.putUInt(kNvsLastCleanBoot, bootId) != sizeof(uint32_t)) return false;
    return (aborted != bootId && aborted != UINT32_MAX) || writer.putUInt(kNvsAbortedBoot, 0) == sizeof(uint32_t);
}

} // namespace BootMetadata
