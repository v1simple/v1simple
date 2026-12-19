#pragma once

#include <cstdint>

enum class ProfileStorageStatus : uint8_t {
    Success = 0,
    NotFound,
    Busy,
    IoError,
    Corrupt,
    InvalidName,
};
