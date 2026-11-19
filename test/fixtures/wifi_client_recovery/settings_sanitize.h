#pragma once
#include "Arduino.h"
inline constexpr size_t MAX_WIFI_SSID_LEN = 32;
inline String sanitizeWifiClientSsidValue(const String& value) { return value.substring(0, MAX_WIFI_SSID_LEN); }
