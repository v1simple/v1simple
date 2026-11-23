#pragma once

#include <freertos/FreeRTOS.h>

struct ble_npl_event {
    bool queued = false;
    void (*fn)(ble_npl_event*) = nullptr;
    void* arg = nullptr;
};
struct ble_npl_eventq {
    QueueHandle_t q = nullptr;
};

inline ble_npl_eventq* nimble_port_get_dflt_eventq() {
    static ble_npl_eventq queue{};
    return &queue;
}

inline void ble_npl_event_init(ble_npl_event* event, void (*fn)(ble_npl_event*), void* arg) {
    *event = {false, fn, arg};
}

inline void* ble_npl_event_get_arg(ble_npl_event* event) { return event->arg; }
