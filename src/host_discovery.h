#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "nimble/porting/nimble/include/nimble/nimble_port.h"

// Only pumpFromLoop can run off the BLE host.
// The owning transport keeps this object alive while an event is outstanding.
extern "C" uint32_t currentHostEpoch();
struct CopiedTarget {
    char address[18]{};
    char name[33]{};
    int rssi{};
    uint8_t addressType{};
};
enum class RadioOwner { V1, Obd, V1Direct, ObdDirect };
struct ScanToken {
    RadioOwner owner;
    uint32_t controller;
    uint32_t attempt;
    bool matches(ScanToken other) const {
        return owner == other.owner && controller == other.controller && attempt == other.attempt;
    }
};

class HostDiscovery {
  public:
    using Stop = bool (*)();
    using Reserve = bool (*)(ScanToken);
    using Restore = bool (*)(ScanToken, bool);
    using Publish = void (*)(void*, ScanToken, const CopiedTarget*);
    HostDiscovery(Reserve reserve, Stop stop, Restore restore) : reserve_(reserve), stop_(stop), restore_(restore) {}
    HostDiscovery(const HostDiscovery&) = delete;
    HostDiscovery& operator=(const HostDiscovery&) = delete;

    bool acquire(ScanToken token, void* receiver, Publish publish) {
        if (active_ && token_.controller != currentHostEpoch() && post_.load() == Post::Idle)
            active_ = false;
        if (active_ || token.controller != currentHostEpoch() || !token.controller || !token.attempt || !receiver ||
            !publish)
            return false;
        if (!reserve_(token))
            return false;
        if (!initialized_) {
            ble_npl_event_init(&event_, finish, this);
            initialized_ = true;
        }
        receiver_ = receiver;
        publish_ = publish;
        token_ = token;
        active_ = true;
        invalidated_ = closing_ = stopped_ = hasTarget_ = false;
        return true;
    }
    void offer(ScanToken token, const char* address, uint8_t type, const char* name, int rssi) {
        if (!owns(token) || closing_ || !address || std::strlen(address) != 17)
            return;
        std::memcpy(target_.address, address, sizeof(target_.address));
        std::snprintf(target_.name, sizeof(target_.name), "%s", name ? name : "");
        target_.rssi = rssi;
        target_.addressType = type;
        hasTarget_ = closing_ = true;
        requestReturn();
    }
    void hostLost(ScanToken token) {
        if (!active_ || !token_.matches(token))
            return;
        hasTarget_ = false;
        if (post_.load() == Post::Idle) {
            active_ = false;
            return;
        }
        invalidated_ = true;
    }
    void ended(ScanToken token, bool natural) {
        if (!owns(token))
            return;
        if (!natural)
            hasTarget_ = false;
        stopped_ = closing_ = true;
        requestReturn();
    }
    void cancel(ScanToken token) {
        if (!owns(token))
            return;
        hasTarget_ = false;
        closing_ = true;
        requestReturn();
    }
    // Both ordinary foreground entry points call this. They touch only the
    // atomic submission state, and the winner alone sends the immutable event.
    void pumpFromLoop() {
        auto expected = Post::Needed;
        if (!post_.compare_exchange_strong(expected, Post::Offered, std::memory_order_acq_rel))
            return;
        auto* queue = nimble_port_get_dflt_eventq();
        if (queue && queue->q) {
            auto* item = &event_;
            event_.queued = true;
            if (xQueueSend(queue->q, &item, 0) == pdTRUE)
                return;
            event_.queued = false;
        }
        post_.store(Post::Needed, std::memory_order_release);
    }

  private:
    enum class Post : uint8_t { Idle, Needed, Offered };
    void requestReturn() {
        auto expected = Post::Idle;
        post_.compare_exchange_strong(expected, Post::Needed, std::memory_order_acq_rel);
        pumpFromLoop();
    }
    bool owns(ScanToken token) const {
        return active_ && !invalidated_ && token_.matches(token) && token.controller == currentHostEpoch();
    }
    static void finish(ble_npl_event* event) {
        auto* self = static_cast<HostDiscovery*>(ble_npl_event_get_arg(event));
        self->afterReturn();
    }
    bool discardLostController() {
        if (invalidated_ || token_.controller != currentHostEpoch()) {
            active_ = false;
            post_.store(Post::Idle, std::memory_order_release);
            return true;
        }
        return false;
    }
    void afterReturn() {
        if (discardLostController())
            return;
        if (!stopped_) {
            if (!stop_()) {
                post_.store(Post::Needed, std::memory_order_release);
                return;
            }
            stopped_ = true;
            if (discardLostController())
                return;
        }
        if (!restore_(token_, hasTarget_)) {
            post_.store(Post::Needed, std::memory_order_release);
            return;
        }
        if (discardLostController())
            return;
        const CopiedTarget copy = target_;
        const ScanToken completed = token_;
        const bool deliver = hasTarget_;
        active_ = false;
        post_.store(Post::Idle, std::memory_order_release);
        publish_(receiver_, completed, deliver ? &copy : nullptr);
    }
    Reserve reserve_;
    Stop stop_;
    Restore restore_;
    Publish publish_{};
    void* receiver_{};
    std::atomic<Post> post_{Post::Idle};
    ScanToken token_{};
    CopiedTarget target_{};
    ble_npl_event event_{};
    bool invalidated_{}, active_{}, closing_{}, initialized_{}, stopped_{}, hasTarget_{};
};
