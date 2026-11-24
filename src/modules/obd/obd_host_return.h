#pragma once
#include <atomic>
#include <cstdint>
#include "nimble/porting/nimble/include/nimble/nimble_port.h"

// Single transport-task writer. Keep this object alive until the host has drained.
// The host publishes completion only when it reaches this event in its normal loop.
class ObdHostReturn {
  public:
    bool passed(uint32_t generation) {
        if (submitted_) {
            if (!completed_.load(std::memory_order_acquire)) {
                return false;
            }
            if (generation == generation_) {
                return true;
            }
            submitted_ = false;
        }
        auto* queue = nimble_port_get_dflt_eventq();
        if (!queue || !queue->q) {
            return false;
        }
        generation_ = generation;
        completed_.store(false, std::memory_order_relaxed);
        ble_npl_event_init(&event_, onReturn, this);
        // The pinned ESP port uses a bounded FreeRTOS queue. Its ordinary put
        // waits indefinitely when full. Try once, so the control worker can
        // still report its normal deadline and retry on its next pass.
        event_.queued = true;
        auto* entry = &event_;
        if (xQueueSend(queue->q, &entry, 0) != pdTRUE) {
            event_.queued = false;
            return false;
        }
        submitted_ = true;
        return false;
    }

  private:
    static void onReturn(ble_npl_event* event) {
        auto* self = static_cast<ObdHostReturn*>(ble_npl_event_get_arg(event));
        self->completed_.store(true, std::memory_order_release);
    }
    ble_npl_event event_{};
    std::atomic<bool> completed_{false};
    uint32_t generation_ = 0;
    bool submitted_ = false;
};
