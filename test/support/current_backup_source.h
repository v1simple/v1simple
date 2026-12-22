#pragma once

#include "../../src/settings_types.h"
#include "../../src/v1_profiles.h"

// Model settings after profile migration, with no legacy slot commands.
inline void prepareCurrentBackupSource(V1Settings& value) {
    value.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
    value.slot0_default.mode = V1_MODE_UNKNOWN;
    value.slot1_highway.mode = V1_MODE_UNKNOWN;
    value.slot2_comfort.mode = V1_MODE_UNKNOWN;
    value.slot0Volume = 0xFF;
    value.slot0MuteVolume = 0xFF;
    value.slot1Volume = 0xFF;
    value.slot1MuteVolume = 0xFF;
    value.slot2Volume = 0xFF;
    value.slot2MuteVolume = 0xFF;
    value.slot0DarkMode = false;
    value.slot1DarkMode = false;
    value.slot2DarkMode = false;
    value.slot0MuteToZero = false;
    value.slot1MuteToZero = false;
    value.slot2MuteToZero = false;
}
