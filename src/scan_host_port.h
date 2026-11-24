#pragma once
#include "host_discovery.h"
HostDiscovery& discoveryHost();
bool reserveDirectClientOnHost(ScanToken token);
bool scanClientOwns(ScanToken token);
bool scanClientTerminalOnHost(ScanToken token);
uint32_t advertisingGrant(uint32_t epoch);
bool hostAdvertisingQuiet();
