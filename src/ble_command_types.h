#pragma once

#include <stdint.h>

enum class SendResult {
    SENT,      // Transport completed, including any required ACK.
    NOT_YET,   // Retry with a fresh observation boundary.
    IN_FLIGHT, // Keep the original request and poll for completion.
    FAILED     // Transport or admission failed.
};

// Each owner has a separate completion boundary for asynchronous commands.
enum class V1CommandOwner : uint8_t {
    Legacy, ConnectedFollowup, AutoPush, FactoryReset, PhoneProxy, AlertStreamRecovery,
    TapGesture, InTheBox, SpeedVolume, VolumeFade, WifiCommand, Count
};
