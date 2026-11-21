#pragma once

#include <Arduino.h>
#include <cstring>

// Copy the longest whole-code-point UTF-8 prefix that fits in maxBytes.
// Callers use this only after the source has passed the shared UTF-8 validator.
inline bool copyUtf8Prefix(const String& source, size_t maxBytes, String& output) {
    size_t retained = source.length();
    if (retained > maxBytes) {
        retained = maxBytes;
        while (retained > 0 &&
               (static_cast<unsigned char>(source[retained]) & 0xC0u) == 0x80u) {
            --retained;
        }
    }
    output = source.substring(0, retained);
    return output.length() == retained &&
           (retained == 0 || std::memcmp(output.c_str(), source.c_str(), retained) == 0);
}
