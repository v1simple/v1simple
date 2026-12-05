#pragma once

#include <Preferences.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

namespace legacy_capture_fixture {

constexpr char captureTarget[] = "AA:BB:CC:DD:EE:FF";

inline void installLegacyCapture(bool completed, bool returning) {
    // Installed v1 capture #3, with an empty profile-name payload and pinned CRCs.
    std::vector<uint8_t> record(124, 0);
    const uint8_t prefix[] = {0x42, 0x4A, 0x31, 0x56, 1, 0, 4, 1, 1, 0, 0xFF, 1, 3};
    std::copy(std::begin(prefix), std::end(prefix), record.begin());
    std::copy(std::begin(captureTarget), std::end(captureTarget), record.begin() + 20);
    record[8] = completed ? 6 : 1;
    record[11] = returning ? 1 : 0;
    record[16] = completed ? 42 : 0;
    const uint32_t crc = !completed ? 0xBA8A6C63u : returning ? 0x1F40618Du : 0xDA3C10F3u;
    std::memcpy(record.data() + 120, &crc, sizeof(crc));
    auto& entry = mock_preferences::ensureNamespace("v1setjob")["capture"];
    entry.type = PT_BLOB;
    entry.value = std::move(record);
}

} // namespace legacy_capture_fixture
