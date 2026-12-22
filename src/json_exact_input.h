#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <esp_heap_caps.h>

// ArduinoJson accepts a complete root followed by non-whitespace and replaces
// an earlier object member when the same key appears again. Those behaviors
// make CRC and schema validation observe a different document from the bytes
// the operator supplied. This allocation-bounded lexical pass proves one
// complete JSON value, valid UTF-8 strings, and unique object keys before the
// DOM is trusted. Key bookkeeping lives only in PSRAM and fails closed.
namespace ExactJsonInput {

enum class Status : uint8_t {
    Ok = 0,
    Invalid,
    MemoryUnavailable,
};

// Form bytes may be percent-encoded, so decode one scalar at a time without
// allocating an intermediate buffer.
template <typename NextByte>
inline bool readUtf8(NextByte next, uint32_t& codePoint) {
    uint8_t first;
    if (!next(first)) return false;
    if (first < 0x80u) {
        codePoint = first;
        return true;
    }

    uint8_t remaining;
    uint32_t minimum;
    if ((first & 0xe0u) == 0xc0u) {
        remaining = 1;
        codePoint = first & 0x1fu;
        minimum = 0x80u;
    } else if ((first & 0xf0u) == 0xe0u) {
        remaining = 2;
        codePoint = first & 0x0fu;
        minimum = 0x800u;
    } else if ((first & 0xf8u) == 0xf0u) {
        remaining = 3;
        codePoint = first & 0x07u;
        minimum = 0x10000u;
    } else {
        return false;
    }
    for (; remaining > 0; --remaining) {
        uint8_t byte;
        if (!next(byte) || (byte & 0xc0u) != 0x80u) return false;
        codePoint = (codePoint << 6u) | (byte & 0x3fu);
    }
    return codePoint >= minimum && codePoint <= 0x10ffffu &&
           !(codePoint >= 0xd800u && codePoint <= 0xdfffu);
}

template <typename Byte>
inline bool readUtf8(const Byte* data, size_t& cursor, size_t end, uint32_t& codePoint) {
    return readUtf8([&](uint8_t& byte) {
        if (cursor >= end) return false;
        byte = static_cast<uint8_t>(data[cursor++]);
        return true;
    }, codePoint);
}

// The pinned ArduinoJson formatter only escapes these five C0 controls.
inline bool serializableCodePoint(uint32_t value) {
    return value >= 0x20u || value == '\b' || value == '\t' || value == '\n' || value == '\f' || value == '\r';
}

// Keep the last complete character boundary for recovery of legacy display labels.
inline bool validSemanticString(const char* data, size_t length, size_t* validPrefix = nullptr) {
    if (validPrefix) *validPrefix = 0;
    if ((!data && length != 0) || (data && std::strlen(data) != length)) return false;
    size_t position = 0;
    while (position < length) {
        uint32_t codePoint;
        if (!readUtf8(data, position, length, codePoint) || !serializableCodePoint(codePoint)) return false;
        if (validPrefix) *validPrefix = position;
    }
    return true;
}

namespace Detail {

struct KeyRecord {
    uint32_t codePoints;
    uint64_t hash;
    size_t rawStart;
    size_t rawEnd;
};

class Parser {
  public:
    Parser(const uint8_t* data, size_t length) : data_(data), length_(length) {}
    ~Parser() { heap_caps_free(keys_); }

    Status parse() {
        if (!data_ || length_ == 0) return Status::Invalid;
        skipWhitespace();
        if (!parseValue(0)) return status_;
        skipWhitespace();
        return status_ == Status::Ok && position_ == length_ ? Status::Ok : Status::Invalid;
    }

  private:
    static constexpr uint8_t kMaxDepth = 32;
    static constexpr uint64_t kFnvOffset = 1469598103934665603ULL;
    static constexpr uint64_t kFnvPrime = 1099511628211ULL;

    bool parseValue(uint8_t depth) {
        if (depth > kMaxDepth || position_ >= length_) return invalid();
        switch (data_[position_]) {
            case '{': return parseObject(depth);
            case '[': return parseArray(depth);
            case '"': return parseString(nullptr, nullptr);
            case 't': return consumeLiteral("true");
            case 'f': return consumeLiteral("false");
            case 'n': return consumeLiteral("null");
            default: return parseNumber();
        }
    }

    bool parseObject(uint8_t depth) {
        // Keep only keys from active objects. A child owns the suffix after
        // this object's keys and releases that suffix before its parent resumes.
        const size_t scopeBegin = keyCount_;
        ++position_;
        skipWhitespace();
        if (consume('}')) {
            keyCount_ = scopeBegin;
            return true;
        }
        while (position_ < length_) {
            uint64_t hash = kFnvOffset;
            uint32_t codePoints = 0;
            size_t rawStart = 0;
            size_t rawEnd = 0;
            if (!parseString(&hash, &codePoints, &rawStart, &rawEnd) ||
                !rememberUniqueKey(scopeBegin, hash, codePoints, rawStart, rawEnd)) return false;
            skipWhitespace();
            if (!consume(':')) return invalid();
            skipWhitespace();
            if (!parseValue(static_cast<uint8_t>(depth + 1u))) return false;
            skipWhitespace();
            if (consume('}')) {
                keyCount_ = scopeBegin;
                return true;
            }
            if (!consume(',')) return invalid();
            skipWhitespace();
        }
        return invalid();
    }

    bool parseArray(uint8_t depth) {
        ++position_;
        skipWhitespace();
        if (consume(']')) return true;
        while (position_ < length_) {
            if (!parseValue(static_cast<uint8_t>(depth + 1u))) return false;
            skipWhitespace();
            if (consume(']')) return true;
            if (!consume(',')) return invalid();
            skipWhitespace();
        }
        return invalid();
    }

    bool parseString(uint64_t* hash, uint32_t* codePoints, size_t* rawStart = nullptr,
                     size_t* rawEnd = nullptr) {
        if (!consume('"')) return invalid();
        if (rawStart) *rawStart = position_;
        while (position_ < length_) {
            uint32_t codePoint = 0;
            if (consume('"')) {
                if (rawEnd) *rawEnd = position_ - 1u;
                return true;
            }
            if (!decodeStringCodePoint(position_, length_, codePoint) || !serializableCodePoint(codePoint))
                return invalid();
            if (hash) {
                // Hash decoded Unicode scalar values, not their source spelling,
                // so `"a"` and `"\u0061"` are the same member name.
                for (uint8_t shift = 0; shift < 4; ++shift) {
                    *hash ^= static_cast<uint8_t>((codePoint >> (shift * 8u)) & 0xffu);
                    *hash *= kFnvPrime;
                }
                ++(*codePoints);
            }
        }
        return invalid();
    }

    bool parseNumber() {
        const size_t start = position_;
        consume('-');
        if (position_ >= length_) return invalid();
        if (consume('0')) {
            if (position_ < length_ && data_[position_] >= '0' && data_[position_] <= '9') return invalid();
        } else {
            if (data_[position_] < '1' || data_[position_] > '9') return invalid();
            while (position_ < length_ && data_[position_] >= '0' && data_[position_] <= '9') ++position_;
        }
        if (consume('.')) {
            if (position_ >= length_ || data_[position_] < '0' || data_[position_] > '9') return invalid();
            while (position_ < length_ && data_[position_] >= '0' && data_[position_] <= '9') ++position_;
        }
        if (position_ < length_ && (data_[position_] == 'e' || data_[position_] == 'E')) {
            ++position_;
            if (position_ < length_ && (data_[position_] == '+' || data_[position_] == '-')) ++position_;
            if (position_ >= length_ || data_[position_] < '0' || data_[position_] > '9') return invalid();
            while (position_ < length_ && data_[position_] >= '0' && data_[position_] <= '9') ++position_;
        }
        return position_ > start;
    }

    bool consumeLiteral(const char* literal) {
        const size_t count = std::strlen(literal);
        if (position_ + count > length_ || std::memcmp(data_ + position_, literal, count) != 0) return invalid();
        position_ += count;
        return true;
    }

    bool decodedKeysEqual(size_t lhs, size_t lhsEnd, size_t rhs, size_t rhsEnd) const {
        while (lhs < lhsEnd && rhs < rhsEnd) {
            uint32_t lhsCodePoint = 0;
            uint32_t rhsCodePoint = 0;
            if (!decodeStringCodePoint(lhs, lhsEnd, lhsCodePoint) ||
                !decodeStringCodePoint(rhs, rhsEnd, rhsCodePoint) || lhsCodePoint != rhsCodePoint) return false;
        }
        return lhs == lhsEnd && rhs == rhsEnd;
    }

    // Use the same decoder when reading a string and comparing two key spellings.
    bool decodeStringCodePoint(size_t& cursor, size_t end, uint32_t& codePoint) const {
        if (cursor >= end || data_[cursor] < 0x20u) return false;
        if (data_[cursor] != '\\') return readUtf8(data_, cursor, end, codePoint);
        ++cursor;
        if (cursor >= end) return false;
        switch (data_[cursor++]) {
            case '"': codePoint = '"'; return true;
            case '\\': codePoint = '\\'; return true;
            case '/': codePoint = '/'; return true;
            case 'b': codePoint = '\b'; return true;
            case 'f': codePoint = '\f'; return true;
            case 'n': codePoint = '\n'; return true;
            case 'r': codePoint = '\r'; return true;
            case 't': codePoint = '\t'; return true;
            case 'u': break;
            default: return false;
        }

        if (!decodeHex4(cursor, end, codePoint)) return false;
        if (codePoint < 0xd800u || codePoint > 0xdfffu) return true;
        if (codePoint > 0xdbffu || end - cursor < 2u || data_[cursor] != '\\' || data_[cursor + 1u] != 'u')
            return false;
        cursor += 2u;
        uint32_t low;
        if (!decodeHex4(cursor, end, low) || low < 0xdc00u || low > 0xdfffu) return false;
        codePoint = 0x10000u + ((codePoint - 0xd800u) << 10u) + (low - 0xdc00u);
        return true;
    }

    bool decodeHex4(size_t& cursor, size_t end, uint32_t& value) const {
        if (end - cursor < 4u) return false;
        value = 0;
        for (uint8_t index = 0; index < 4; ++index) {
            const uint8_t byte = data_[cursor++];
            uint8_t digit = 0;
            if (byte >= '0' && byte <= '9') digit = byte - '0';
            else if (byte >= 'a' && byte <= 'f') digit = static_cast<uint8_t>(byte - 'a' + 10u);
            else if (byte >= 'A' && byte <= 'F') digit = static_cast<uint8_t>(byte - 'A' + 10u);
            else return false;
            value = (value << 4u) | digit;
        }
        return true;
    }

    bool rememberUniqueKey(size_t scopeBegin, uint64_t hash, uint32_t codePoints,
                           size_t rawStart, size_t rawEnd) {
        for (size_t index = scopeBegin; index < keyCount_; ++index) {
            if (keys_[index].hash == hash &&
                keys_[index].codePoints == codePoints &&
                decodedKeysEqual(keys_[index].rawStart, keys_[index].rawEnd, rawStart, rawEnd)) {
                return invalid();
            }
        }
        if (keyCount_ == keyCapacity_) {
            const size_t nextCapacity = keyCapacity_ == 0 ? 32u : keyCapacity_ * 2u;
            if (nextCapacity < keyCapacity_ || nextCapacity > SIZE_MAX / sizeof(KeyRecord)) return invalid();
            void* resized = heap_caps_realloc(keys_, nextCapacity * sizeof(KeyRecord),
                                              MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
            if (!resized) {
                status_ = Status::MemoryUnavailable;
                return false;
            }
            keys_ = static_cast<KeyRecord*>(resized);
            keyCapacity_ = nextCapacity;
        }
        keys_[keyCount_++] = KeyRecord{codePoints, hash, rawStart, rawEnd};
        return true;
    }

    void skipWhitespace() {
        while (position_ < length_ &&
               (data_[position_] == ' ' || data_[position_] == '\t' || data_[position_] == '\r' ||
                data_[position_] == '\n')) {
            ++position_;
        }
    }

    bool consume(uint8_t byte) {
        if (position_ < length_ && data_[position_] == byte) {
            ++position_;
            return true;
        }
        return false;
    }

    bool invalid() {
        if (status_ == Status::Ok) status_ = Status::Invalid;
        return false;
    }

    const uint8_t* data_ = nullptr;
    size_t length_ = 0;
    size_t position_ = 0;
    KeyRecord* keys_ = nullptr;
    size_t keyCount_ = 0;
    size_t keyCapacity_ = 0;
    Status status_ = Status::Ok;
};

} // namespace Detail

inline Status validate(const uint8_t* data, size_t length) {
    Detail::Parser parser(data, length);
    return parser.parse();
}

inline Status validate(const char* data, size_t length) {
    return validate(reinterpret_cast<const uint8_t*>(data), length);
}

} // namespace ExactJsonInput
