#pragma once

#include "NimBLEDevice.h"
#include "proxy_radio_host.h"
#include "../../src/client_scan_grant.h"

// Hardware ports for the real scan and client grant owners in native suites.
inline ScanToken testClientLease{};

inline bool scanClientOwns(ScanToken token) {
    return token.attempt && token.controller == currentHostEpoch() && testClientLease.matches(token);
}

inline bool canReserveTestRadio(ScanToken token) {
    if (!token.attempt || token.controller != currentHostEpoch() ||
        (testClientLease.attempt && testClientLease.controller == currentHostEpoch()) ||
        NimBLEDevice::getScan()->isScanning()) return false;
    return true;
}

inline bool reserveDirectClientOnHost(ScanToken token) {
    if (!canReserveTestRadio(token)) return false;
    testClientLease = token;
    return true;
}

inline bool scanClientTerminalOnHost(ScanToken token) {
    if (!scanClientOwns(token)) return false;
    testClientLease = {};
    return true;
}


// Run the actual discovery owner and its posted retirements. Only the idle
// scanner, controller restore result and scan cancellation are test ports.
inline HostDiscovery& discoveryHost() {
    static HostDiscovery host(
        canReserveTestRadio,
        [] { return NimBLEDevice::getScan()->stop(); },
        [](ScanToken token, bool hasTarget) {
            if (token.controller != currentHostEpoch()) return false;
            if (hasTarget) testClientLease = token;
            return true;
        });
    return host;
}
