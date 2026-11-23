#include <atomic>
#include <cstdint>

namespace {
// Odd values identify a synchronized host. Even values close admission.
std::atomic<uint32_t> epoch{0};
} // namespace

extern "C" uint32_t currentHostEpoch() {
    const uint32_t value = epoch.load(std::memory_order_acquire);
    return value & 1u ? value : 0;
}

extern "C" void recordHostReset() {
    uint32_t value = epoch.load(std::memory_order_acquire);
    while ((value & 1u) && !epoch.compare_exchange_weak(value, value + 1u, std::memory_order_acq_rel)) {
    }
}

extern "C" void recordHostSync() {
    uint32_t value = epoch.load(std::memory_order_acquire);
    while (!(value & 1u) && !epoch.compare_exchange_weak(value, value + 1u, std::memory_order_acq_rel)) {
    }
}
