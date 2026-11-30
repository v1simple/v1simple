#pragma once

#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>

// Session-scoped implementation of ESP 3.015 V1 request flow control.
// InfV1Busy replaces the current set of request IDs owned by the V1. A busy
// set, and any respRequestNotProcessed retry, remains blocked through the
// display immediately following the busy information. The next display with
// no preceding InfV1Busy releases the IDs.
class V1RequestFlowControl {
  public:
    explicit V1RequestFlowControl(bool timeSliceHoldoff = false) { reset(timeSliceHoldoff); }

    void reset(bool timeSliceHoldoff = false) {
        timeSliceHoldoff_ = timeSliceHoldoff;
        busy_.reset();
        rejected_.reset();
        releasedRetries_.reset();
        busySinceLastDisplay_ = false;
        publishHolds();
    }

    void onBusy(const uint8_t* packetIds, size_t count) {
        busy_.reset();
        if (packetIds) {
            for (size_t i = 0; i < count; ++i) busy_.set(packetIds[i]);
        }
        busySinceLastDisplay_ = true;
        publishHolds();
    }

    void onRequestNotProcessed(uint8_t packetId) {
        rejected_.set(packetId);
        releasedRetries_.reset(packetId);
        publishHolds();
    }

    void onDisplay(bool timeSliceHoldoff = false) {
        timeSliceHoldoff_ = timeSliceHoldoff;
        if (busySinceLastDisplay_) {
            busySinceLastDisplay_ = false;
            publishHolds();
            return;
        }
        busy_.reset();
        releasedRetries_ |= rejected_;
        rejected_.reset();
        publishHolds();
    }

    bool timeSliceHeldOff() const { return publishedTimeSlice_.load(std::memory_order_acquire); }

    bool holds(uint8_t packetId) const {
        return (publishedHolds_[packetId / 32u].load(std::memory_order_acquire) &
                (uint32_t{1} << (packetId % 32u))) != 0;
    }

    bool consumeReleasedRetry(uint8_t packetId) {
        if (!releasedRetries_.test(packetId)) return false;
        releasedRetries_.reset(packetId);
        return true;
    }

    void clearReleasedRetries() { releasedRetries_.reset(); }

  private:
    // The bitsets and retry receipts remain main-loop-owned. Only this bounded
    // projection is read by the acknowledged-command worker before a wire write.
    // Include TS in every ID's word: separate TS/Busy loads could combine a
    // former TS grant with a later Busy release during a Busy-to-TS handoff.
    void publishHolds() {
        publishedTimeSlice_.store(timeSliceHoldoff_, std::memory_order_release);
        for (size_t word = 0; word < publishedHolds_.size(); ++word) {
            uint32_t value = timeSliceHoldoff_ ? UINT32_MAX : 0;
            for (size_t bit = 0; !timeSliceHoldoff_ && bit < 32; ++bit) {
                const size_t id = word * 32 + bit;
                if (busy_.test(id) || rejected_.test(id)) value |= uint32_t{1} << bit;
            }
            publishedHolds_[word].store(value, std::memory_order_release);
        }
    }
    std::array<std::atomic<uint32_t>, 8> publishedHolds_{};
    std::atomic<bool> publishedTimeSlice_{false};
    bool timeSliceHoldoff_ = false;
    std::bitset<256> busy_;
    std::bitset<256> rejected_;
    std::bitset<256> releasedRetries_;
    bool busySinceLastDisplay_ = false;
};
