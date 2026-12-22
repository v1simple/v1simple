#pragma once

#include <cstddef>
#include <cstdint>

// Reflected IEEE CRC-32 byte update, before the final XOR.
constexpr uint32_t updateCrc32(uint32_t crc, uint8_t byte) {
    crc ^= byte;
    for (unsigned bit = 0; bit < 8; ++bit) {
        crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return crc;
}

// ArduinoJson can stream directly to this writer without a serialized copy.
class Crc32Writer {
  public:
    size_t write(uint8_t byte) {
        crc_ = updateCrc32(crc_, byte);
        return 1;
    }

    size_t write(const uint8_t* data, size_t length) {
        for (size_t i = 0; i < length; ++i) write(data[i]);
        return length;
    }

    uint32_t value() const { return crc_ ^ 0xFFFFFFFFu; }

  private:
    uint32_t crc_ = 0xFFFFFFFFu;
};

inline uint32_t computeCrc32(const uint8_t* data, size_t length) {
    Crc32Writer writer;
    writer.write(data, length);
    return writer.value();
}
