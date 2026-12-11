#pragma once

#include <Arduino.h>
#include <cstring>

// Find the longest whole-code-point UTF-8 prefix that fits in maxBytes.
// Callers use this only after the source has passed the shared UTF-8 validator.
inline size_t utf8PrefixLength(const char* source, size_t length, size_t maxBytes) {
    size_t retained = length;
    if (retained > maxBytes) {
        retained = maxBytes;
        while (retained > 0 &&
               (static_cast<unsigned char>(source[retained]) & 0xC0u) == 0x80u) {
            --retained;
        }
    }
    return retained;
}

inline bool copyUtf8Prefix(const String& source, size_t maxBytes, String& output) {
    const size_t retained = utf8PrefixLength(source.c_str(), source.length(), maxBytes);
    output = source.substring(0, retained);
    return output.length() == retained &&
           (retained == 0 || std::memcmp(output.c_str(), source.c_str(), retained) == 0);
}
