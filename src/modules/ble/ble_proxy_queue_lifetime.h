#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

// A single published value describes both admission and release. The main
// loop owns allocation and freeing; callbacks only capture an epoch and hold
// a lease while they might access the queues.
class BleProxyQueueLifetime {
  public:
    class CallbackLease {
      public:
        explicit CallbackLease(BleProxyQueueLifetime& owner) noexcept : owner_(owner) {
            owner_.activeCallbacks_.fetch_add(1);
        }

        CallbackLease(const CallbackLease&) = delete;
        CallbackLease& operator=(const CallbackLease&) = delete;

        ~CallbackLease() { owner_.activeCallbacks_.fetch_sub(1); }

      private:
        BleProxyQueueLifetime& owner_;
    };

    static constexpr std::size_t kMaxPhoneCommandSize = 32;

    // Only the main-loop sender uses this retained copy. Callback teardown
    // requests a reset without touching bytes the sender may still use.
    struct PendingPhoneCommand {
        uint8_t data[kMaxPhoneCommandSize] = {};
        std::size_t length = 0;
        uint16_t charUUID = 0;
        uint32_t detectorGeneration = 0;
        uint32_t phoneGeneration = 0;

        void retain(const uint8_t* bytes, std::size_t size, uint16_t characteristic, uint32_t detector,
                    uint32_t phone) noexcept {
            std::memcpy(data, bytes, size);
            length = size;
            charUUID = characteristic;
            detectorGeneration = detector;
            phoneGeneration = phone;
        }
    };

    uint32_t currentEpoch() const noexcept {
        const uint32_t state = admission_.load();
        return state == kRetiring ? 0 : state;
    }

    bool accepts(uint32_t epoch) const noexcept { return epoch != 0 && currentEpoch() == epoch; }
    bool isOpen() const noexcept { return currentEpoch() != 0; }

    // Publish only after both initialized rings are in place. Zero is closed
    // and kRetiring reserves the release state, so neither can become an epoch.
    void open() noexcept {
        if (++lastEpoch_ == kRetiring) lastEpoch_ = 1;
        admission_.store(lastEpoch_);
    }

    void requestRelease() noexcept {
        admission_.store(kRetiring);
        requestPhoneCommandReset();
    }

    bool releasePending() const noexcept { return admission_.load() == kRetiring; }
    void finishRelease() noexcept { admission_.store(0); }

    bool hasActiveCallbacks() const noexcept { return activeCallbacks_.load() != 0; }

    void requestPhoneCommandReset() noexcept {
        phoneCommandReset_.store(true, std::memory_order_release);
    }

    bool takePhoneCommandReset() noexcept {
        return phoneCommandReset_.exchange(false, std::memory_order_acq_rel);
    }

    PendingPhoneCommand& pendingPhoneCommand() noexcept { return pendingPhoneCommand_; }

  private:
    static constexpr uint32_t kRetiring = UINT32_MAX;
    // The ingress epoch snapshot grants no access on its own. Sequential
    // ordering ensures a producer's admission check, performed with a lease,
    // cannot pass while retirement observes an empty lease count.
    std::atomic<uint32_t> admission_{0};
    std::atomic<uint32_t> activeCallbacks_{0};
    uint32_t lastEpoch_ = 0;
    std::atomic<bool> phoneCommandReset_{false};
    PendingPhoneCommand pendingPhoneCommand_{};
};
