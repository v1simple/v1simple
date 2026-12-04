/**
 * Shared input-sanitization helpers used by both settings.cpp and wifi_manager.cpp.
 *
 * All functions are inline so including this header adds no linkage overhead.
 * Keep only truly-shared logic here; file-specific sanitizers stay in their
 * respective .cpp files.
 */

#pragma once

#include <Arduino.h>
#include <algorithm>
#include <cstring>
#include "settings_types.h" // V1Mode enum
#include "profile_name.h"

// ── Length limits ────────────────────────────────────────────────────────────

inline constexpr size_t MAX_WIFI_SSID_LEN = 32;
inline constexpr size_t MAX_WIFI_PASSWORD_LEN = 63;
inline constexpr size_t MAX_WIFI_STA_LABEL_LEN = 32;
inline constexpr size_t MAX_AP_PASSWORD_LEN = 63;
inline constexpr size_t MIN_AP_PASSWORD_LEN = 8;
inline constexpr size_t MAX_PROXY_NAME_LEN = 32;
inline constexpr size_t MAX_SLOT_NAME_LEN = 20;

// ── Numeric clamps ──────────────────────────────────────────────────────────

inline uint8_t clampU8(int value, int minVal, int maxVal) {
    return static_cast<uint8_t>(std::max(minVal, std::min(value, maxVal)));
}

inline uint32_t clampU32(int64_t value, uint32_t minVal, uint32_t maxVal) {
    if (value < static_cast<int64_t>(minVal)) {
        return minVal;
    }
    if (value > static_cast<int64_t>(maxVal)) {
        return maxVal;
    }
    return static_cast<uint32_t>(value);
}

inline uint8_t clampSlotVolumeValue(int value) {
    // 0xFF means "no change"; otherwise valid range is 0..9.
    if (value == 0xFF) {
        return 0xFF;
    }
    return clampU8(value, 0, 9);
}

inline bool isConfiguredSlotVolumePair(uint8_t volume, uint8_t muteVolume) {
    return volume <= 9 && muteVolume <= 9;
}

inline void sanitizeSlotVolumePair(uint8_t& volume, uint8_t& muteVolume) {
    volume = clampSlotVolumeValue(volume);
    muteVolume = clampSlotVolumeValue(muteVolume);

    // REQWRITEVOLUME always writes both values. A legacy one-sided pair cannot
    // be applied safely without first reading an authoritative companion value,
    // so migrate it to the atomic "do not change" state.
    if (!isConfiguredSlotVolumePair(volume, muteVolume)) {
        volume = 0xFF;
        muteVolume = 0xFF;
    }
}

inline uint8_t clampApTimeoutValue(int value) {
    // 0 means always-on, otherwise enforce 5..60 minutes.
    if (value == 0) {
        return 0;
    }
    return clampU8(value, 5, 60);
}

inline uint32_t clampConnectionCycleObdScanWindowMsValue(int64_t value) {
    return clampU32(value, kConnectionCycleObdScanWindowMsMin, kConnectionCycleObdScanWindowMsMax);
}

inline uint32_t clampConnectionCycleObdRetryIntervalMsValue(int64_t value) {
    return clampU32(value, kConnectionCycleObdRetryIntervalMsMin, kConnectionCycleObdRetryIntervalMsMax);
}

inline uint32_t clampConnectionCycleProxyOpenWindowMsValue(int64_t value) {
    return clampU32(value, kConnectionCycleProxyOpenWindowMsMin, kConnectionCycleProxyOpenWindowMsMax);
}

inline uint32_t clampConnectionCycleV1SettleQuietMsValue(int64_t value) {
    return clampU32(value, kConnectionCycleV1SettleQuietMsMin, kConnectionCycleV1SettleQuietMsMax);
}

inline uint32_t clampConnectionCycleV1SettleFallbackMsValue(int64_t value) {
    return clampU32(value, kConnectionCycleV1SettleFallbackMsMin, kConnectionCycleV1SettleFallbackMsMax);
}

inline uint32_t clampConnectionCycleTeardownAckTimeoutMsValue(int64_t value) {
    return clampU32(value, kConnectionCycleTeardownAckTimeoutMsMin, kConnectionCycleTeardownAckTimeoutMsMax);
}

inline uint32_t sanitizeGpsBaudValue(uint32_t raw) {
    // Allowed UART baud rates for GPS module.
    if (raw == 9600 || raw == 38400 || raw == 115200) {
        return raw;
    }
    return 9600; // Default to standard GPS baud on invalid value.
}

inline V1Mode normalizeV1ModeValue(int raw) {
    switch (raw) {
    case V1_MODE_UNKNOWN:
    case V1_MODE_ALL_BOGEYS:
    case V1_MODE_LOGIC:
    case V1_MODE_ADVANCED_LOGIC:
        return static_cast<V1Mode>(raw);
    default:
        return V1_MODE_UNKNOWN;
    }
}

// ── String sanitizers ───────────────────────────────────────────────────────

// Normalize ASCII spaces only. Tabs, control characters and non-ASCII bytes
// are invalid even at the edges. A blank edit restores the factory label.
inline bool normalizeProxyDisplayLabel(const char* bytes, size_t length,
                                       char (&label)[kMaxProxyDisplayLabelLength + 1]) {
    if (!bytes) return false;
    while (length && *bytes == ' ') { ++bytes; --length; }
    while (length && bytes[length - 1] == ' ') --length;
    if (length == 0) {
        std::memcpy(label, kDefaultProxyDisplayLabel, sizeof(kDefaultProxyDisplayLabel));
        return true;
    }
    if (length > kMaxProxyDisplayLabelLength) return false;
    for (size_t i = 0; i < length; ++i) {
        const auto byte = static_cast<uint8_t>(bytes[i]);
        if (byte < 0x20 || byte > 0x7e) return false;
    }
    std::memcpy(label, bytes, length);
    label[length] = '\0';
    return true;
}

inline bool isCanonicalProxyDisplayLabel(const char* bytes, size_t length) {
    char normalized[kMaxProxyDisplayLabelLength + 1];
    return normalizeProxyDisplayLabel(bytes, length, normalized) && std::strlen(normalized) == length &&
           std::memcmp(normalized, bytes, length) == 0;
}

inline String clampStringLength(const String& value, size_t maxLen) {
    if (value.length() <= maxLen) {
        return value;
    }
    return value.substring(0, maxLen);
}

inline String sanitizeWifiClientSsidValue(const String& raw) {
    return clampStringLength(raw, MAX_WIFI_SSID_LEN);
}

inline String sanitizeSlotNameValue(const String& raw) {
    String value = clampStringLength(raw, MAX_SLOT_NAME_LEN);
    value.toUpperCase();
    return value;
}

// Current exact backups and exact mutation APIs carry the already-sanitized
// persisted representation.  Validate that representation without allocating
// so lowercase text cannot be accepted and then changed on restore/reboot.
inline bool isCanonicalSlotNameBytes(const char* value, size_t length) {
    if ((value == nullptr && length != 0) || length > MAX_SLOT_NAME_LEN) return false;
    for (size_t index = 0; index < length; ++index) {
        const uint8_t byte = static_cast<uint8_t>(value[index]);
        if (byte >= static_cast<uint8_t>('a') && byte <= static_cast<uint8_t>('z')) return false;
    }
    return true;
}

inline bool isCanonicalSlotNameValue(const String& value) {
    return isCanonicalSlotNameBytes(value.c_str(), value.length());
}

inline String sanitizeProfileNameValue(const String& raw) {
    String canonical;
    return canonicalizeProfileName(raw, canonical) == ProfileNameStatus::Valid ? canonical : String("");
}

// ── BLE address validation ──────────────────────────────────────────────────

/**
 * Validate a BLE MAC address string format.
 *
 * Accepts either empty string (meaning "no saved device") or the standard
 * 17-character format AA:BB:CC:DD:EE:FF (uppercase hex with colons).
 * Does NOT normalize — use this as a gate, not a transform.
 *
 * @param address The address string to validate
 * @return true if empty or valid AA:BB:CC:DD:EE:FF format
 */
inline bool isValidBleAddress(const String& address) {
    if (address.length() == 0) {
        return true; // Empty means "no saved device" — valid state
    }
    if (address.length() != 17) {
        return false;
    }
    for (int i = 0; i < 17; ++i) {
        const char c = address[i];
        if ((i + 1) % 3 == 0) {
            if (c != ':')
                return false;
        } else {
            if (!isxdigit(static_cast<unsigned char>(c)))
                return false;
        }
    }
    return true;
}

// ── Color validation ────────────────────────────────────────────────────────

/**
 * Sanitize RGB565 color values loaded from NVS.
 *
 * Ensures color values are valid RGB565 16-bit colors with fallback defaults.
 * Also detects corrupted colors (e.g., 0x0000 black when they shouldn't be)
 * and prevents completely dark displays.
 *
 * @param raw The color value from NVS (may be corrupted)
 * @param defaultColor The fallback color if validation fails
 * @return Valid RGB565 color or defaultColor
 */
inline uint16_t sanitizeRgb565Color(uint16_t raw, uint16_t defaultColor) {
    // Mask to ensure valid RGB565 range (16-bit)
    // This is primarily defensive - should already be uint16_t.
    uint16_t masked = raw & 0xFFFF;

    // If completely black (0x0000), it's likely NVS corruption
    // since it's rarely a valid choice. Return default to prevent unreadable display.
    if (masked == 0x0000) {
        return defaultColor;
    }

    return masked;
}
