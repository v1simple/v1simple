#include "../../ble_client.h"

V1BLEClient* instancePtr = nullptr;

V1BLEClient::V1BLEClient()
    : pClient_(nullptr), pRemoteService_(nullptr), pDisplayDataChar_(nullptr), pCommandChar_(nullptr),
      pCommandCharLong_(nullptr), pServer_(nullptr), pProxyService_(nullptr), pProxyNotifyChar_(nullptr),
      pProxyNotifyLongChar_(nullptr), pProxyWriteChar_(nullptr), proxyEnabled_(false), proxyServerInitialized_(false),
      proxyServerInitAttempted_(false),
      proxyName_("V1-Proxy"), proxyQueue_(nullptr), phone2v1Queue_(nullptr), proxyQueuesInPsram_(false),
      dataCallback_(nullptr), connectImmediateCallback_(nullptr), sessionOpenedCallback_(nullptr),
      sessionClosedCallback_(nullptr), connectStableCallback_(nullptr),
      targetAddress_(), lastScanStart_(0), pScanCallbacks_(nullptr),
      pClientCallbacks_(nullptr), pProxyServerCallbacks_(nullptr), pProxyWriteCallbacks_(nullptr) {
    instancePtr = this;
}

V1BLEClient::~V1BLEClient() {
    releaseProxyQueues();
    if (instancePtr == this) {
        instancePtr = nullptr;
    }
}

void V1BLEClient::setBLEState(BLEState newState) {
    BLEState oldState = bleState_;
    if (oldState == newState)
        return;

    bleState_ = newState;
    stateEnteredMs_ = static_cast<uint32_t>(millis());
    if (newState == BLEState::SCAN_STOPPING || oldState == BLEState::SCAN_STOPPING) {
        scanStopResultsCleared_ = false;
    }
}
