#pragma once
#include "scan_host_port.h"

// One foreground producer per native client. Event storage lives as long as its client.
class ScanCommands {
  public:
    enum class Result : uint8_t { Idle, Pending, Started, Refused };
    using Start = bool (*)(void*, ScanToken, void*, int);
    ScanCommands() = default;
    ScanCommands(const ScanCommands&) = delete;
    bool submit(RadioOwner owner, void* receiver, Start action, void* context = nullptr, int parameter = 0) {
        if (phase_.load() != Result::Idle || stop_.load() != Stop::Idle)
            return false;
        const auto epoch = currentHostEpoch();
        if (!epoch)
            return false;
        if (!initialized_) {
            ble_npl_event_init(&startEvent_, startEvent, this);
            ble_npl_event_init(&cancelEvent_, cancelEvent, this);
            initialized_ = true;
        }
        if (!++attempt_)
            ++attempt_;
        token_ = {owner, epoch, attempt_};
        action_ = action;
        receiver_ = receiver;
        context_ = context;
        parameter_ = parameter;
        canceled_.store(false);
        phase_.store(Result::Pending);
        if (post(startEvent_))
            return true;
        phase_.store(Result::Idle);
        return false;
    }
    uint32_t attempt() const { return token_.attempt; }
    bool inFlight() const { return phase_.load() != Result::Idle; }
    Result take() {
        Result r = phase_.load();
        if (r != Result::Started && r != Result::Refused)
            return r;
        if (canceled_.load() || token_.controller != currentHostEpoch())
            r = Result::Refused;
        phase_.store(Result::Idle);
        return r;
    }
    void cancel() {
        if (!token_.attempt || canceled_.exchange(true))
            return;
        stop_.store(Stop::Needed);
        retryCancel();
    }
    void retryCancel() {
        if (stop_.load() != Stop::Needed)
            return;
        stop_.store(Stop::Posted);
        if (!post(cancelEvent_))
            stop_.store(Stop::Needed);
    }

  private:
    enum class Stop : uint8_t { Idle, Needed, Posted };
    static bool post(ble_npl_event& e) {
        auto* queue = nimble_port_get_dflt_eventq();
        if (!queue || !queue->q)
            return false;
        auto* item = &e;
        e.queued = true;
        if (xQueueSend(queue->q, &item, 0) == pdTRUE)
            return true;
        e.queued = false;
        return false;
    }
    static void startEvent(ble_npl_event* e) {
        auto& self = *static_cast<ScanCommands*>(ble_npl_event_get_arg(e));
        const bool ok = !self.canceled_.load() && self.token_.controller == currentHostEpoch() &&
                        self.action_(self.receiver_, self.token_, self.context_, self.parameter_);
        if (ok) {
            self.bound_ = self.token_;
            if (self.canceled_.load())
                discoveryHost().cancel(self.bound_);
        }
        self.phase_.store(ok ? Result::Started : Result::Refused);
    }
    static void cancelEvent(ble_npl_event* e) {
        auto& self = *static_cast<ScanCommands*>(ble_npl_event_get_arg(e));
        if (self.bound_.controller == self.token_.controller)
            discoveryHost().cancel(self.bound_);
        self.stop_.store(Stop::Idle);
    }
    std::atomic<Result> phase_{Result::Idle};
    std::atomic<Stop> stop_{Stop::Idle};
    std::atomic<bool> canceled_{false};
    bool initialized_{};
    uint32_t attempt_{};
    ScanToken token_{}, bound_{};
    Start action_{};
    void* receiver_{};
    void* context_{};
    int parameter_{};
    ble_npl_event startEvent_{}, cancelEvent_{};
};
