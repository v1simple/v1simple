#include "scan_host_port.h"
#include "client_scan_grant.h"
#include "radio_grant.h"
#include <NimBLEDevice.h>

extern "C" int ble_hs_pvcy_set_resolve_enabled(int enable);

namespace {
RadioGrant radio;
RadioGrant::Ticket baseline;
RadioGrant::Ticket scanTicket;
ScanToken operation;
std::atomic<uint32_t> establishedBaselineEpoch{0};
std::atomic<bool> baselineEventPending{false};
uint32_t requestedBaselineEpoch{};
ble_npl_event baselineEvent{};
std::atomic<uint32_t> leaseAttempt[4]{};
std::atomic<uint32_t> leaseEpoch{};

bool idleForAcquisition() {
    auto* scanner = NimBLEDevice::getScan();
    return scanner && !scanner->isScanning() && hostAdvertisingQuiet();
}

bool enableResolution(RadioGrant::Ticket ticket) {
    const uint32_t epoch = currentHostEpoch();
    if (!radio.authorizesRestore(ticket, epoch))
        return false;
    const int rc = ble_hs_pvcy_set_resolve_enabled(1);
    const uint32_t after = currentHostEpoch();
    return radio.restored(ticket, after, rc, after != epoch);
}

bool establishBaseline(uint32_t epoch) {
    if (!epoch || epoch != currentHostEpoch() || !idleForAcquisition())
        return false;
    const auto fresh = radio.synchronized(epoch);
    if (fresh.operation) {
        for (auto& attempt : leaseAttempt)
            attempt.store(0);
        leaseEpoch.store(0);
        baseline = fresh;
    }
    if (baseline.operation) {
        if (!enableResolution(baseline))
            return false;
        baseline = {};
        establishedBaselineEpoch.store(epoch, std::memory_order_release);
    }
    return true;
}

void advertiseAfterSync(ble_npl_event*) {
    establishBaseline(requestedBaselineEpoch);
    baselineEventPending.store(false, std::memory_order_release);
}

bool reserveDiscovery(ScanToken token) {
    if (!clientSlotAdmitsOnHost(token) || !establishBaseline(token.controller))
        return false;
    const auto ticket = radio.reserve(token.controller);
    if (!ticket.operation)
        return false;
    scanTicket = ticket;
    operation = token;
    return true;
}

bool stopOwnedScan() { return NimBLEDevice::getScan()->stop(); }

void giveToClient(ScanToken token) {
    leaseEpoch.store(token.controller);
    leaseAttempt[static_cast<unsigned>(token.owner)].store(token.attempt);
}

bool retireDiscovery(ScanToken token, bool hasTarget) {
    if (!operation.matches(token) || !radio.authorizesRestore(scanTicket, currentHostEpoch()))
        return false;
    if (hasTarget) {
        // The client now owns the operation. Its terminal acknowledgement must
        // precede any successor grant, even if address resolution is ready.
        const int status = ble_hs_pvcy_set_resolve_enabled(1);
        if (status || !radio.authorizesRestore(scanTicket, currentHostEpoch()))
            return false;
        giveToClient(token);
        return true;
    }
    return enableResolution(scanTicket);
}

HostDiscovery transport(reserveDiscovery, stopOwnedScan, retireDiscovery);
} // namespace

uint32_t advertisingGrant(uint32_t epoch) { return radio.grantFor(epoch); }
// Advertising can be the first requester after resync. Post at most one host
// command and let the next normal foreground request retry queue admission.
void requestAdvertisingBaseline(uint32_t epoch) {
    if (!epoch || epoch == establishedBaselineEpoch.load(std::memory_order_acquire) ||
        baselineEventPending.exchange(true, std::memory_order_acq_rel))
        return;
    requestedBaselineEpoch = epoch;
    auto* queue = nimble_port_get_dflt_eventq();
    if (queue && queue->q) {
        ble_npl_event_init(&baselineEvent, advertiseAfterSync, nullptr);
        auto* entry = &baselineEvent;
        baselineEvent.queued = true;
        if (xQueueSend(queue->q, &entry, 0) == pdTRUE)
            return;
        baselineEvent.queued = false;
    }
    baselineEventPending.store(false, std::memory_order_release);
}
HostDiscovery& discoveryHost() { return transport; }

bool reserveDirectClientOnHost(ScanToken token) {
    if (!token.attempt || (token.owner != RadioOwner::V1Direct && token.owner != RadioOwner::ObdDirect))
        return false;
    if (!reserveDiscovery(token))
        return false;
    giveToClient(token);
    return true;
}

bool scanClientOwns(ScanToken token) {
    return token.attempt && token.controller && token.controller == currentHostEpoch() &&
           token.controller == leaseEpoch.load() &&
           leaseAttempt[static_cast<unsigned>(token.owner)].load() == token.attempt &&
           token.controller == currentHostEpoch();
}

bool scanClientTerminalOnHost(ScanToken token) {
    if (!scanClientOwns(token) || !operation.matches(token))
        return false;
    const uint32_t epoch = currentHostEpoch();
    if (!radio.authorizesRestore(scanTicket, epoch))
        return false;
    const int status = ble_hs_pvcy_set_resolve_enabled(1);
    const bool forV1 = token.owner == RadioOwner::V1 || token.owner == RadioOwner::V1Direct;
    auto& client = forV1 ? v1ClientGrant() : obdClientGrant();
    return client.publishReturn(token, [&] {
        const auto now = currentHostEpoch();
        if (!radio.restored(scanTicket, now, status, now != epoch))
            return false;
        leaseAttempt[static_cast<unsigned>(token.owner)].store(0);
        return true;
    });
}
