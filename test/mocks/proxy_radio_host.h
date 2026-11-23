#pragma once

#include <cstdint>
#include "nimble/porting/nimble/include/nimble/nimble_port.h"

// Proxy-only suites substitute the radio owner's grant and explicitly dispatch
// host events when the test's controller receives them.
inline uint32_t mockProxyController = 1;
inline uint32_t mockProxyGrant = 1;
extern "C" inline uint32_t currentHostEpoch() { return mockProxyController; }
inline uint32_t advertisingGrant(uint32_t controller) {
    return controller && controller == mockProxyController ? mockProxyGrant : 0;
}

inline void requestAdvertisingBaseline(uint32_t) {}

inline void resetProxyHost() {
    auto* q = nimble_port_get_dflt_eventq();
    if (q->q) vQueueDelete(q->q);
    q->q = xQueueCreate(1, sizeof(ble_npl_event*));
    ++mockProxyController;
    mockProxyGrant = 1;
}

inline void drainProxyHost() {
    auto* q = nimble_port_get_dflt_eventq();
    ble_npl_event* event = nullptr;
    while (xQueueReceive(q->q, &event, 0) == pdTRUE) {
        event->queued = false;
        event->fn(event);
    }
}
