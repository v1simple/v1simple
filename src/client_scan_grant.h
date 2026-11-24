#pragma once
#include "scan_host_port.h"
#include <strings.h>

// A lane has one immutable target until both the initiating call returns and
// the vendor reports its terminal edge. Host work performs the HCI operation
// without holding the cross-task lock. A refused post or restore retries.
class ClientScanGrant {
  public:
    enum class Ready { Waiting, Yes, Invalid };
    struct Stamp {
        ScanToken token{};
        uint32_t generation{};
    };
    bool admits(ScanToken proposed) {
        Guard guard(mux_);
        dropReset();
        return phase_ == Phase::Idle || (phase_ == Phase::Direct && token_.matches(proposed));
    }
    bool offer(ScanToken t, const char* address, uint8_t type) {
        Guard guard(mux_);
        dropReset();
        if (!valid(address) || !scanClientOwns(t) || (phase_ != Phase::Idle && phase_ != Phase::Direct))
            return false;
        token_ = t;
        bindAddress(address, type);
        phase_ = Phase::Offered;
        return true;
    }
    Ready prepare(ScanToken& wanted, RadioOwner direct, const char* address, uint8_t type) {
        Guard guard(mux_);
        dropReset();
        if (!valid(address))
            return Ready::Invalid;
        if (!wanted.attempt) {
            if (phase_ != Phase::Idle || !currentHostEpoch())
                return Ready::Waiting;
            if (!++sequence_)
                ++sequence_;
            wanted = {direct, currentHostEpoch(), sequence_};
            token_ = wanted;
            bindAddress(address, type);
            phase_ = Phase::Direct;
            return Ready::Waiting;
        }
        if (!sameAddress(address, type) || !token_.matches(wanted) || wanted.controller != currentHostEpoch())
            return Ready::Invalid;
        if (phase_ == Phase::Direct || phase_ == Phase::Returning)
            return Ready::Waiting;
        return phase_ == Phase::Offered && scanClientOwns(wanted) ? Ready::Yes : Ready::Invalid;
    }
    bool claim(ScanToken t, const void* client, uint32_t generation, const char* address, uint8_t type) {
        Guard guard(mux_);
        if (!client || !generation || !sameAddress(address, type) || phase_ != Phase::Offered || !t.matches(token_) ||
            !scanClientOwns(t))
            return false;
        phase_ = Phase::Calling;
        client_ = client;
        generation_ = generation;
        terminal_ = false;
        return true;
    }
    Stamp capture(const void* client) {
        Guard guard(mux_);
        if (!client || client != client_ || (phase_ != Phase::Calling && phase_ != Phase::Waiting))
            return {};
        return {token_, generation_};
    }
    void terminal(Stamp s) {
        Guard guard(mux_);
        if (!s.generation || !s.token.matches(token_) || s.generation != generation_)
            return;
        if (phase_ == Phase::Calling)
            terminal_ = true;
        if (phase_ == Phase::Waiting)
            phase_ = Phase::Returning;
    }
    void issued(ScanToken t, bool started) {
        Guard guard(mux_);
        if (!token_.matches(t) || phase_ != Phase::Calling)
            return;
        phase_ = started && !terminal_ ? Phase::Waiting : Phase::Returning;
    }
    void abandon(ScanToken t) {
        Guard guard(mux_);
        if (!t.attempt || !t.matches(token_))
            return;
        if (phase_ == Phase::Offered)
            phase_ = Phase::Returning;
        if (phase_ == Phase::Direct)
            phase_ = Phase::CancelDirect;
        // A claimed transport call still requires its real terminal callback.
    }
    ScanToken holdControl() {
        Guard guard(mux_);
        if (phase_ == Phase::Calling || phase_ == Phase::Waiting || phase_ == Phase::Returning) {
            fenced_ = true;
            return token_;
        }
        if (phase_ == Phase::Offered)
            phase_ = Phase::Returning;
        if (phase_ == Phase::Direct)
            phase_ = Phase::CancelDirect;
        return {};
    }
    void controlConfirmed(ScanToken t) {
        Guard guard(mux_);
        if (!fenced_ || !t.matches(token_))
            return;
        fenced_ = false;
        terminal_ = true;
        if (phase_ == Phase::Waiting)
            phase_ = Phase::Returning;
    }
    // A foreground disconnect can take ownership while the host waits for
    // the HCI reply. Publish and retire under the same short lock as that
    // transfer. The supplied operation only updates in-memory grant state.
    template <typename Publish> bool publishReturn(ScanToken token, Publish publish) {
        Guard guard(mux_);
        if (phase_ != Phase::Returning || !token_.matches(token) || fenced_)
            return false;
        if (!publish())
            return false;
        reset();
        return true;
    }
    void pump() {
        Guard guard(mux_);
        dropReset();
        if (posted_ || fenced_ ||
            (phase_ != Phase::Direct && phase_ != Phase::Returning && phase_ != Phase::CancelDirect))
            return;
        auto* q = nimble_port_get_dflt_eventq();
        if (!q || !q->q)
            return;
        ble_npl_event_init(&event_, run, this);
        event_.queued = true;
        auto* e = &event_;
        posted_ = xQueueSend(q->q, &e, 0) == pdTRUE;
        if (!posted_)
            event_.queued = false;
    }

  private:
    struct Guard {
        portMUX_TYPE& mux;
        explicit Guard(portMUX_TYPE& m) : mux(m) { portENTER_CRITICAL(&mux); }
        ~Guard() { portEXIT_CRITICAL(&mux); }
    };
    enum class Phase { Idle, Direct, CancelDirect, Offered, Calling, Waiting, Returning };
    static bool valid(const char* address) { return address && std::strlen(address) == 17; }
    void bindAddress(const char* address, uint8_t type) {
        std::memcpy(address_, address, sizeof(address_));
        type_ = type;
    }
    bool sameAddress(const char* address, uint8_t type) const {
        return valid(address) && type_ == type && strcasecmp(address_, address) == 0;
    }
    char address_[18]{};
    uint8_t type_{};
    void reset() {
        phase_ = Phase::Idle;
        client_ = nullptr;
        generation_ = 0;
        terminal_ = fenced_ = false;
        token_ = {};
    }
    void dropReset() {
        if (!posted_ && !fenced_ && phase_ != Phase::Calling && phase_ != Phase::Waiting && token_.attempt &&
            token_.controller != currentHostEpoch())
            reset();
    }
    static void run(ble_npl_event* e) {
        auto& self = *static_cast<ClientScanGrant*>(ble_npl_event_get_arg(e));
        Phase action;
        ScanToken t;
        {
            Guard guard(self.mux_);
            if (self.fenced_) {
                self.posted_ = false;
                return;
            }
            action = self.phase_;
            t = self.token_;
        }
        bool reserved = false, released = false;
        if (t.controller == currentHostEpoch()) {
            if (action == Phase::Direct)
                reserved = reserveDirectClientOnHost(t);
            if (action == Phase::Returning)
                released = scanClientTerminalOnHost(t);
        }
        Guard guard(self.mux_);
        self.posted_ = false;
        if (!self.token_.matches(t))
            return;
        if (t.controller != currentHostEpoch()) {
            self.dropReset();
            return;
        }
        if (self.phase_ == Phase::CancelDirect) {
            if (reserved)
                self.phase_ = Phase::Returning;
            else
                self.reset();
        } else if (action == Phase::Direct && reserved)
            self.phase_ = Phase::Offered;
        else if (action == Phase::Returning && released)
            self.reset();
    }
    portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;
    Phase phase_ = Phase::Idle;
    ScanToken token_{};
    const void* client_{};
    uint32_t generation_{}, sequence_{};
    bool posted_{}, terminal_{}, fenced_{};
    ble_npl_event event_{};
};

ClientScanGrant& v1ClientGrant();
ClientScanGrant& obdClientGrant();

bool clientSlotAdmitsOnHost(ScanToken proposed);
