/**
 * Shared BLE synchronization, UUID, logging, and runtime utilities.
 */

#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <array>
#include <cstring>
#include "ble_client.h"
#include "config.h"

inline uint8_t calcV1Checksum(const uint8_t* data, size_t length) {
    uint8_t sum = 0;
    for (size_t i = 0; i < length; ++i) sum += data[i];
    return sum;
}

// The V1 length byte counts the payload and checksum, even for empty reads.
template <typename... Bytes>
auto makeV1Command(uint8_t packetId, Bytes... payload) {
    std::array<uint8_t, 7 + sizeof...(payload)> packet{
        ESP_PACKET_START, 0xD0 + ESP_PACKET_DEST_V1, 0xE0 + ESP_PACKET_REMOTE, packetId,
        1 + sizeof...(payload), static_cast<uint8_t>(payload)..., 0, ESP_PACKET_END};
    packet[packet.size() - 2] = calcV1Checksum(packet.data(), packet.size() - 2);
    return packet;
}

inline SendResult sendEmptyV1Request(V1BLEClient& client, uint8_t packetId) {
    const auto packet = makeV1Command(packetId);
    return client.sendCommandWithResult(packet.data(), packet.size());
}

inline constexpr uint8_t kV1AlertStopRequest[] = {
    ESP_PACKET_START, 0xDA, 0xE6, PACKET_ID_REQ_STOP_ALERT, 1, 0xAD, ESP_PACKET_END};
inline constexpr uint8_t kV1AlertStartRequest[] = {
    ESP_PACKET_START, 0xDA, 0xE6, PACKET_ID_REQ_START_ALERT, 1, 0xAC, ESP_PACKET_END};

inline uint8_t v1AlertRequestId(const uint8_t* data, size_t length) {
    if (length != sizeof(kV1AlertStopRequest)) return 0;
    if (std::memcmp(data, kV1AlertStopRequest, length) == 0) return PACKET_ID_REQ_STOP_ALERT;
    if (std::memcmp(data, kV1AlertStartRequest, length) == 0) return PACKET_ID_REQ_START_ALERT;
    return 0;
}

// The default is a non-blocking try-lock. Callers that may wait must provide a
// bounded timeout explicitly; BLE paths never use portMAX_DELAY.
class SemaphoreGuard {
  public:
    // timeout=0 performs a try-lock; positive values specify a bounded wait.
    explicit SemaphoreGuard(SemaphoreHandle_t sem, TickType_t timeout = 0) : sem_(sem), locked_(false) {
        if (sem_) {
            locked_ = xSemaphoreTake(sem_, timeout) == pdTRUE;
        }
    }
    ~SemaphoreGuard() {
        if (sem_ && locked_) {
            xSemaphoreGive(sem_);
        }
    }
    bool locked() const { return locked_; }

  private:
    SemaphoreHandle_t sem_;
    bool locked_;
};

// Extract 16-bit short UUID from V1's 128-bit custom UUID
inline bool extractV1ShortUuidFrom128(const NimBLEUUID& uuid, uint16_t& out) {
    if (uuid.bitSize() != BLE_UUID_TYPE_128) {
        return false;
    }
    const uint8_t* raw = uuid.getValue();
    if (!raw) {
        return false;
    }

    // NimBLE stores UUID128 in little-endian form.
    // V1 base UUID suffix is "-9E05-11E2-AA59-F23C91AEC05E" => first 12 bytes below.
    static constexpr uint8_t kV1UuidBaseLePrefix[12] = {0x5E, 0xC0, 0xAE, 0x91, 0x3C, 0xF2,
                                                        0x59, 0xAA, 0xE2, 0x11, 0x05, 0x9E};
    if (memcmp(raw, kV1UuidBaseLePrefix, sizeof(kV1UuidBaseLePrefix)) != 0) {
        return false;
    }

    // 16-bit short UUID lives in bytes [12..13] (little-endian) for this custom base.
    out = static_cast<uint16_t>((static_cast<uint16_t>(raw[13]) << 8) | raw[12]);
    return true;
}

// Get the 16-bit short UUID from a NimBLE UUID (tries native conversion, then V1 fallback)
inline uint16_t shortUuid(const NimBLEUUID& uuid) {
    NimBLEUUID uuid16 = uuid;
    uuid16.to16();
    if (uuid16.bitSize() == BLE_UUID_TYPE_16) {
        const uint8_t* val = uuid16.getValue();
        if (val) {
            uint16_t out = 0;
            memcpy(&out, val, sizeof(out));
            return out;
        }
    }

    uint16_t v1Short = 0;
    if (extractV1ShortUuidFrom128(uuid, v1Short)) {
        return v1Short;
    }
    return 0;
}

constexpr uint8_t V1_BLE_MAX_BACKOFF_FAILURES = 5;
// Failed V1 connection sequences tolerated before a hard reset.

inline bool hitsV1BleHardResetThreshold(uint8_t consecutiveFailures) {
    return consecutiveFailures >= V1_BLE_MAX_BACKOFF_FAILURES;
}

// Keep NimBLE clients alive across reconnects: fixed slots and callbacks share
// their lifetime. Runtime deleteClient() and deinit() are prohibited.
// deleteAllBonds() is restricted to fresh-flash recovery in ble_client.cpp.

// Spinlock for deferring settings writes from BLE scan callbacks
extern portMUX_TYPE pendingAddrMux;
extern V1BLEClient* instancePtr;
