#pragma once

#include <Arduino.h>
#include <WebServer.h>

#include <cstdint>
#include <vector>

namespace WifiClientApiService {

struct StatusPayload {
    bool enabled = false;
    String savedSsid;
    const char* state = "unknown";
    bool scanRunning = false;
    String pendingSsid;
    int pendingSlotIndex = -1;
    bool includeConnectedFields = false;
    String connectedSsid;
    int connectedSlotIndex = -1;
    String ip;
    int32_t rssi = 0;
};

struct ScannedNetworkPayload {
    String ssid;
    int32_t rssi = 0;
    bool secure = true;
};

struct ConnectedNetworkPayload {
    String ssid;
    int connectedSlotIndex = -1;
    String ip;
    int32_t rssi = 0;
};

struct SavedNetworkSlotPayload {
    size_t index = 0;
    String ssid;
    String label;
    uint8_t priority = 0;
    uint32_t lastConnectedAtSec = 0;
    bool configured = false;
    bool hasPassword = false;
};

struct SavedNetworkCommit {
    size_t index = 0;
    // The saved settings own this text through the synchronous HTTP response.
    const char* label = nullptr;
};

struct SavedNetworkUpsertPayload {
    bool hasIndex = false;
    size_t index = 0;
    bool hasExpectedSsid = false;
    String expectedSsid;
    String ssid;
    bool hasPassword = false;
    String password;
    bool hasLabel = false;
    String label;
    bool hasExpectedLabel = false;
    String expectedLabel;
    bool hasPriority = false;
    uint8_t priority = 0;
};

struct SavedNetworkSlotRequest {
    size_t index = 0;
    String expectedSsid;
};

struct SavedNetworkPriorityUpdate {
    size_t index = 0;
    String expectedSsid;
    uint8_t expectedPriority = 0;
    uint8_t priority = 0;
};

enum class SlotActionStatus : uint8_t {
    Success,
    Conflict,
    LabelChanged,
    Failed,
};

enum class PriorityUpdateStatus : uint8_t {
    Success,
    Invalid,
    Conflict,
    PersistFailed,
};

struct Runtime {
    bool (*isEnabled)(void* ctx) = nullptr;
    void* isEnabledCtx = nullptr;
    String (*getSavedSsid)(void* ctx) = nullptr;
    void* getSavedSsidCtx = nullptr;
    const char* (*getStateName)(void* ctx) = nullptr;
    void* getStateNameCtx = nullptr;
    bool (*isScanRunning)(void* ctx) = nullptr;
    void* isScanRunningCtx = nullptr;
    bool (*isConnected)(void* ctx) = nullptr;
    void* isConnectedCtx = nullptr;
    ConnectedNetworkPayload (*getConnectedNetwork)(void* ctx) = nullptr;
    void* getConnectedNetworkCtx = nullptr;

    bool (*isScanInProgress)(void* ctx) = nullptr;
    void* isScanInProgressCtx = nullptr;
    bool (*hasCompletedScanResults)(void* ctx) = nullptr;
    void* hasCompletedScanResultsCtx = nullptr;
    std::vector<ScannedNetworkPayload> (*getScannedNetworks)(void* ctx) = nullptr;
    void* getScannedNetworksCtx = nullptr;
    bool (*startScan)(void* ctx) = nullptr;
    void* startScanCtx = nullptr;

    void (*disconnectFromNetwork)(void* ctx) = nullptr;
    void* disconnectFromNetworkCtx = nullptr;
    bool (*forgetClient)(void* ctx) = nullptr;
    void* forgetClientCtx = nullptr;
    bool (*enableWithSavedNetwork)(void* ctx) = nullptr;
    void* enableWithSavedNetworkCtx = nullptr;
    bool (*disableClient)(void* ctx) = nullptr;
    void* disableClientCtx = nullptr;

    bool maintenanceBootActive = false;

    std::vector<SavedNetworkSlotPayload> (*getSavedNetworks)(void* ctx) = nullptr;
    void* getSavedNetworksCtx = nullptr;
    SlotActionStatus (*upsertSavedNetwork)(const SavedNetworkUpsertPayload& request, SavedNetworkCommit& saved,
                                           void* ctx) = nullptr;
    void* upsertSavedNetworkCtx = nullptr;
    SlotActionStatus (*deleteSavedNetwork)(const SavedNetworkSlotRequest& request, void* ctx) = nullptr;
    void* deleteSavedNetworkCtx = nullptr;
    PriorityUpdateStatus (*updateSavedNetworkPriorities)(const std::vector<SavedNetworkPriorityUpdate>& updates,
                                                         void* ctx) = nullptr;
    void* updateSavedNetworkPrioritiesCtx = nullptr;
    SlotActionStatus (*testSavedNetwork)(const SavedNetworkSlotRequest& request, void* ctx) = nullptr;
    void* testSavedNetworkCtx = nullptr;
    bool (*takeScanFailure)(void* ctx) = nullptr;
    void* takeScanFailureCtx = nullptr;
    void (*getPendingNetwork)(String& ssid, int& slot, void* ctx) = nullptr;
    void* getPendingNetworkCtx = nullptr;
};

void handleApiStatus(WebServer& server, const Runtime& runtime, void (*markUiActivity)(void* ctx), void* uiActivityCtx);

void handleApiScan(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx), void* rateLimitCtx,
                   void (*markUiActivity)(void* ctx), void* uiActivityCtx);

void handleApiScanStatus(WebServer& server, const Runtime& runtime, void (*markUiActivity)(void* ctx),
                         void* uiActivityCtx);

void handleApiDisconnect(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                         void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx);

void handleApiForget(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx), void* rateLimitCtx,
                     void (*markUiActivity)(void* ctx), void* uiActivityCtx);

void handleApiEnable(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx), void* rateLimitCtx,
                     void (*markUiActivity)(void* ctx), void* uiActivityCtx);

void handleApiNetworks(WebServer& server, const Runtime& runtime, void (*markUiActivity)(void* ctx),
                       void* uiActivityCtx);

void handleApiNetworksSave(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                           void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx);

void handleApiNetworksDelete(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                             void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx);

void handleApiNetworksPriorities(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                                 void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx);

void handleApiNetworksTest(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                           void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx);

} // namespace WifiClientApiService
