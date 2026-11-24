#include "client_scan_grant.h"
namespace {
ClientScanGrant v1;
ClientScanGrant obdLane;
} // namespace
ClientScanGrant& v1ClientGrant() { return v1; }
ClientScanGrant& obdClientGrant() { return obdLane; }

bool clientSlotAdmitsOnHost(ScanToken proposed) {
    const bool forV1 = proposed.owner == RadioOwner::V1 || proposed.owner == RadioOwner::V1Direct;
    return (forV1 ? v1 : obdLane).admits(proposed);
}
