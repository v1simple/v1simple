#pragma once

#include <cstdint>

enum class ShutdownEvidence : uint8_t { Unknown, Unclean, Clean };

inline const char* shutdownEvidenceName(ShutdownEvidence evidence) {
    switch (evidence) {
    case ShutdownEvidence::Clean: return "CLEAN";
    case ShutdownEvidence::Unclean: return "UNCLEAN";
    default: return "UNKNOWN";
    }
}
