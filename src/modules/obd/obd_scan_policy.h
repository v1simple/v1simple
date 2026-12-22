#pragma once

#include <cstdint>

namespace obd {

// ── Manual pairing scan ─────────────────────────────────────────
static constexpr uint32_t SCAN_DURATION_MS = 5000;
static constexpr const char* DEVICE_NAME_CX = "OBDLink CX";

// ── Direct-connect (saved address) ──────────────────────────────
static constexpr uint32_t CONNECT_TIMEOUT_MS = 5000;
// Allow a saved adapter to finish powering up during the first automatic connection.
static constexpr uint32_t BOOT_CONNECT_TIMEOUT_MS = 12000;
static constexpr uint8_t MAX_DIRECT_CONNECT_FAILURES = 3;

// ── Post-connect settle (DA14531 BLE 4.2 needs time before GATT) ─
static constexpr uint32_t POST_CONNECT_SETTLE_MS = 500;
static constexpr uint32_t POST_SUBSCRIBE_SETTLE_MS = 150;

// ── Speed polling ───────────────────────────────────────────────
static constexpr uint32_t POLL_INTERVAL_MS = 500;
static constexpr uint32_t POLL_TIMEOUT_MS = 1000;
static constexpr uint32_t SEARCH_EXTENDED_TIMEOUT_MS = 10000;
static constexpr uint8_t POLL_COMMAND_RETRIES = 1;
static constexpr uint32_t SPEED_MAX_AGE_MS = 3000;
static constexpr uint8_t MAX_CONSECUTIVE_ERRORS = 5;
static constexpr uint32_t ERROR_PAUSE_MS = 5000;
static constexpr uint8_t ERRORS_BEFORE_DISCONNECT = 10;

// ── ECU idle detection (car-off / petrol stop) ─────────────────
static constexpr uint8_t ECU_IDLE_BACKOFF_THRESHOLD = 6;      // backoff cycles before entering ECU_IDLE

// ── RSSI ────────────────────────────────────────────────────────
static constexpr int8_t DEFAULT_MIN_RSSI = -80;

// ── AT init sequence ────────────────────────────────────────────
static constexpr const char* COLD_INIT_COMMANDS[] = {
    "ATZ\r", "ATE0\r", "ATL0\r", "ATS0\r", "ATAL\r", "ATH0\r", "ATSP0\r", "ATAT1\r",
};
static constexpr size_t COLD_INIT_COMMAND_COUNT = sizeof(COLD_INIT_COMMANDS) / sizeof(COLD_INIT_COMMANDS[0]);

static constexpr const char* WARM_INIT_COMMANDS[] = {
    "ATE0\r", "ATL0\r", "ATS0\r", "ATAL\r", "ATH0\r", "ATSP0\r", "ATAT1\r",
};
static constexpr size_t WARM_INIT_COMMAND_COUNT = sizeof(WARM_INIT_COMMANDS) / sizeof(WARM_INIT_COMMANDS[0]);
static constexpr uint32_t AT_INIT_RESPONSE_TIMEOUT_MS = 2000;
static constexpr uint8_t AT_INIT_RETRIES = 1;

// ── Speed poll command ──────────────────────────────────────────
static constexpr const char* SPEED_POLL_CMD = "010D\r";

} // namespace obd
