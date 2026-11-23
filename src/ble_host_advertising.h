#pragma once

#include <atomic>
#include <cstdint>
#include "nimble/porting/nimble/include/nimble/nimble_port.h"

class V1BLEClient;

// The main loop publishes intent; one firmware-lifetime event executes it on
// the BLE host. The host alone changes advertising state after boot registration.
class HostAdvertising {
  public:
    enum class Action { Start, Retune, Stop };
    void allow(bool allowed);
    void request(V1BLEClient& client, Action action, bool fast = false);
    bool pending() const { return pending_.load(std::memory_order_acquire); }

  private:
    struct Command {
        V1BLEClient* client;
        Action action;
        bool fast;
        uint32_t controller, grant, policy, activeId;
    } command_{};
    static void dispatch(ble_npl_event* event);
    void apply(const Command& command);
    bool mayStart(const Command& command) const;
    std::atomic<bool> pending_{false};
    std::atomic<uint32_t> policy_{0};
    bool allowed_ = false;
    ble_npl_event event_{};
    uint32_t ownerEpoch_ = 0, activeId_ = 0, sequence_ = 0;
    uint64_t retryStopAt_ = 0;
};

// Scanner and connection admission call this only after revoking the proxy grant.
bool hostAdvertisingQuiet();
