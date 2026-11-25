#pragma once
#include <atomic>
#include <cstdint>

// One serialized BLE host owner writes this state. Other tasks can sample
// admission, and the host rechecks a captured grant before issuing a command.
class RadioGrant {
  public:
    struct Ticket {
        uint32_t epoch{};
        uint32_t operation{};
    };

    // Each new synchronized host must establish its own controller baseline.
    // Its initial ticket authorizes an enable command while the radio is idle.
    Ticket synchronized(uint32_t epoch) {
        if (!epoch || epoch == epoch_.load(std::memory_order_relaxed))
            return {};
        visible_.store(0, std::memory_order_release);
        epoch_.store(epoch, std::memory_order_release);
        awaitingSync_ = false;
        return newTicket(epoch);
    }

    // Call this before starting an incompatible procedure. Keep the ticket
    // until that procedure and its controller restoration have completed.
    Ticket reserve(uint32_t epoch) {
        if (!grantFor(epoch))
            return {};
        visible_.store(0, std::memory_order_release);
        return newTicket(epoch);
    }

    // Pass the current host epoch at consumption, as well as the ticket
    // retained when the HCI enable was issued. Explicit refusals may retry.
    bool restored(Ticket ticket, uint32_t currentEpoch, int status, bool resetScheduled) {
        if (!authorizesRestore(ticket, currentEpoch))
            return false;
        if (resetScheduled)
            awaitingSync_ = true;
        if (status || awaitingSync_)
            return false;
        pending_ = 0;
        visible_.store(ticket.operation, std::memory_order_release);
        return true;
    }

    bool authorizesRestore(Ticket ticket, uint32_t currentEpoch) const {
        return !awaitingSync_ && ticket.operation && pending_ == ticket.operation && ticket.epoch == currentEpoch &&
               currentEpoch == epoch_.load(std::memory_order_relaxed);
    }

    uint32_t grantFor(uint32_t currentEpoch) const {
        if (!currentEpoch || epoch_.load(std::memory_order_acquire) != currentEpoch)
            return 0;
        const uint32_t id = visible_.load(std::memory_order_acquire);
        return epoch_.load(std::memory_order_acquire) == currentEpoch ? id : 0;
    }

  private:
    Ticket newTicket(uint32_t epoch) {
        if (!++sequence_)
            ++sequence_;
        pending_ = sequence_;
        return {epoch, pending_};
    }
    std::atomic<uint32_t> epoch_{0};
    std::atomic<uint32_t> visible_{0};
    uint32_t sequence_{};
    uint32_t pending_{};
    bool awaitingSync_{};
};
