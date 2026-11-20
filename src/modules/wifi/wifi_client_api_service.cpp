#include "wifi_client_api_service.h"

#include <ArduinoJson.h>
#include <algorithm>
#include <cstring>
#include <utility>

#include "json_exact_input.h"
#include "settings_sanitize.h"
#include "wifi_api_response.h"
#include "wifi_json_document.h"

namespace WifiClientApiService {

namespace {

constexpr size_t SAVED_NETWORK_SLOT_COUNT = 4;

enum class JsonRequestStatus : uint8_t {
    Ok,
    Invalid,
    MemoryUnavailable,
};

static JsonRequestStatus deserializeExactJsonRequest(WebServer& server, WifiJson::Document& doc,
                                                     const char*& errorMessageOut) {
    errorMessageOut = nullptr;
    if (!server.hasArg("plain")) {
        errorMessageOut = "Missing request body";
        return JsonRequestStatus::Invalid;
    }

    const String requestBody = server.arg("plain");
    const ExactJsonInput::Status exact = ExactJsonInput::validate(requestBody.c_str(), requestBody.length());
    if (exact == ExactJsonInput::Status::MemoryUnavailable) {
        errorMessageOut = "JSON validation memory unavailable";
        return JsonRequestStatus::MemoryUnavailable;
    }
    if (exact != ExactJsonInput::Status::Ok) {
        errorMessageOut = "Invalid JSON";
        return JsonRequestStatus::Invalid;
    }

    const DeserializationError error = deserializeJson(doc, requestBody.c_str());
    if (error == DeserializationError::NoMemory || doc.overflowed()) {
        errorMessageOut = "JSON validation memory unavailable";
        return JsonRequestStatus::MemoryUnavailable;
    }
    if (error) {
        errorMessageOut = "Invalid JSON";
        return JsonRequestStatus::Invalid;
    }
    return JsonRequestStatus::Ok;
}

static void sendStatus(WebServer& server, const StatusPayload& payload) {
    WifiJson::Document doc;
    doc["enabled"] = payload.enabled;
    doc["savedSSID"] = payload.savedSsid;
    if (payload.pendingSsid.length() != 0) {
        doc["pendingSSID"] = payload.pendingSsid;
        if (payload.pendingSlotIndex >= 0) doc["pendingSlotIndex"] = payload.pendingSlotIndex;
    }
    doc["state"] = payload.state;

    if (payload.includeConnectedFields) {
        doc["connectedSSID"] = payload.connectedSsid;
        if (payload.connectedSlotIndex >= 0) {
            doc["connectedSlotIndex"] = payload.connectedSlotIndex;
        }
        doc["ip"] = payload.ip;
        doc["rssi"] = payload.rssi;
    }

    doc["scanRunning"] = payload.scanRunning;
    WifiApiResponse::sendJsonDocument(server, 200, doc);
}

static void sendScanInProgress(WebServer& server) {
    server.send(200, "application/json", "{\"scanning\":true,\"networks\":[]}");
}

static void sendScanIdle(WebServer& server) {
    server.send(200, "application/json", "{\"scanning\":false,\"networks\":[]}");
}

static void sendScanResults(WebServer& server, const std::vector<ScannedNetworkPayload>& networks) {
    WifiJson::Document doc;
    doc["scanning"] = false;
    JsonArray arr = doc["networks"].to<JsonArray>();

    for (const auto& net : networks) {
        JsonObject obj = arr.add<JsonObject>();
        obj["ssid"] = net.ssid;
        obj["rssi"] = net.rssi;
        obj["secure"] = net.secure;
    }

    WifiApiResponse::sendJsonDocument(server, 200, doc);
}

static void sendScanStartFailed(WebServer& server) {
    server.send(500, "application/json", "{\"success\":false,\"message\":\"Failed to start scan\"}");
}

static void sendRuntimeUnavailable(WebServer& server) {
    server.send(500, "application/json", "{\"success\":false,\"message\":\"Runtime unavailable\"}");
}

static void sendMaintenanceRequired(WebServer& server) {
    WifiJson::Document doc;
    doc["success"] = false;
    doc["error"] = "maintenance_required";
    doc["message"] = "WiFi network management is available only in maintenance mode";
    WifiApiResponse::sendJsonDocument(server, 409, doc);
}

static JsonRequestStatus parseEnableRequest(WebServer& server, bool& enabledOut) {
    enabledOut = false;
    WifiJson::Document doc;
    const char* errorMessage = nullptr;
    const JsonRequestStatus status = deserializeExactJsonRequest(server, doc, errorMessage);
    if (status != JsonRequestStatus::Ok) {
        return status;
    }
    if (!doc["enabled"].is<bool>()) {
        return JsonRequestStatus::Invalid;
    }
    enabledOut = doc["enabled"].as<bool>();
    return JsonRequestStatus::Ok;
}

static void sendEnableParseError(WebServer& server) {
    WifiJson::Document doc;
    doc["success"] = false;
    WifiApiResponse::setErrorAndMessage(doc, "Missing enabled field");
    WifiApiResponse::sendJsonDocument(server, 400, doc);
}

static void sendJsonValidationMemoryUnavailable(WebServer& server) {
    WifiJson::Document doc;
    doc["success"] = false;
    WifiApiResponse::setErrorAndMessage(doc, "JSON validation memory unavailable");
    WifiApiResponse::sendJsonDocument(server, 503, doc);
}

static void sendEnableResult(WebServer& server, bool enabled) {
    if (enabled) {
        server.send(200, "application/json", "{\"success\":true,\"message\":\"WiFi client enabled\"}");
        return;
    }
    server.send(200, "application/json", "{\"success\":true,\"message\":\"WiFi client disabled\"}");
}

static void sendEnableConnectFailed(WebServer& server) {
    server.send(500, "application/json", "{\"success\":false,\"message\":\"Failed to start connection\"}");
}

static void sendDisconnected(WebServer& server) {
    server.send(200, "application/json", "{\"success\":true,\"message\":\"Disconnected\"}");
}

static void sendForgotten(WebServer& server) {
    server.send(200, "application/json", "{\"success\":true,\"message\":\"WiFi credentials forgotten\"}");
}

static void sendSavedNetworks(WebServer& server, const std::vector<SavedNetworkSlotPayload>& slots) {
    WifiJson::Document doc;
    JsonArray arr = doc["slots"].to<JsonArray>();
    for (const SavedNetworkSlotPayload& slot : slots) {
        JsonObject obj = arr.add<JsonObject>();
        obj["index"] = slot.index;
        obj["ssid"] = slot.ssid;
        obj["label"] = slot.label;
        obj["priority"] = slot.priority;
        obj["hasPassword"] = slot.hasPassword;
        // lastConnectedOrder is the truthful name for new clients. Preserve
        // the historical key for clients that already consume this payload.
        obj["lastConnectedOrder"] = slot.lastConnectedAtSec;
        obj["lastConnectedAtSec"] = slot.lastConnectedAtSec;
        obj["configured"] = slot.configured;
    }
    WifiApiResponse::sendJsonDocument(server, 200, doc);
}

static bool parseIndexValue(JsonVariantConst value, size_t& indexOut) {
    if (!value.is<int>()) {
        return false;
    }
    const int parsed = value.as<int>();
    if (parsed < 0 || parsed >= static_cast<int>(SAVED_NETWORK_SLOT_COUNT)) {
        return false;
    }
    indexOut = static_cast<size_t>(parsed);
    return true;
}

static JsonRequestStatus readNetworkString(JsonVariantConst field, size_t minBytes, size_t maxBytes, String& out,
                                           const char* invalidMessage, const char*& errorMessageOut) {
    const JsonString value = field.as<JsonString>();
    if (value.isNull() || value.size() < minBytes || value.size() > maxBytes ||
        std::strlen(value.c_str()) != value.size()) {
        errorMessageOut = invalidMessage;
        return JsonRequestStatus::Invalid;
    }
    out = value.c_str();
    if (out.length() != value.size()) {
        errorMessageOut = "WiFi request memory unavailable";
        return JsonRequestStatus::MemoryUnavailable;
    }
    return JsonRequestStatus::Ok;
}

static JsonRequestStatus parseSsid(JsonVariantConst field, bool allowEmpty, String& ssid,
                                   const char*& errorMessageOut,
                                   const char* invalidMessage = "Invalid expected slot SSID") {
    return readNetworkString(field, allowEmpty ? 0 : 1, MAX_WIFI_SSID_LEN, ssid, invalidMessage, errorMessageOut);
}

static JsonRequestStatus parseNetworksSaveRequest(WebServer& server, SavedNetworkUpsertPayload& request,
                                                  const char*& errorMessageOut) {
    request = SavedNetworkUpsertPayload();

    WifiJson::Document doc;
    const JsonRequestStatus status = deserializeExactJsonRequest(server, doc, errorMessageOut);
    if (status != JsonRequestStatus::Ok) {
        return status;
    }

    if (!doc["index"].isNull()) {
        request.hasIndex = true;
        if (!parseIndexValue(doc["index"], request.index)) {
            errorMessageOut = "Invalid slot index";
            return JsonRequestStatus::Invalid;
        }
    }

    const JsonVariantConst expectedSsid = doc["expectedSsid"];
    if (request.hasIndex) {
        const JsonRequestStatus identity = parseSsid(expectedSsid, true, request.expectedSsid, errorMessageOut);
        if (identity != JsonRequestStatus::Ok) return identity;
        request.hasExpectedSsid = true;
    } else if (!expectedSsid.isUnbound()) {
        errorMessageOut = "Invalid expected slot SSID";
        return JsonRequestStatus::Invalid;
    }

    const JsonRequestStatus name = parseSsid(doc["ssid"], false, request.ssid, errorMessageOut,
                                             "SSID must contain 1 to 32 bytes and no null characters");
    if (name != JsonRequestStatus::Ok) return name;

    if (!doc["password"].isUnbound()) {
        const auto result = readNetworkString(doc["password"], 0, MAX_WIFI_PASSWORD_LEN, request.password,
                                              "Invalid WiFi password", errorMessageOut);
        if (result != JsonRequestStatus::Ok) return result;
        request.hasPassword = true;
    }

    if (!doc["label"].isUnbound()) {
        const auto result = readNetworkString(doc["label"], 0, MAX_WIFI_STA_LABEL_LEN, request.label,
                                              "Label must be at most 32 bytes and contain no null characters", errorMessageOut);
        if (result != JsonRequestStatus::Ok) return result;
        request.hasLabel = true;
    }
    if (!doc["expectedLabel"].isUnbound()) {
        if (!request.hasLabel || !request.hasIndex || request.expectedSsid.isEmpty()) {
            errorMessageOut = "Expected label requires an existing slot and a label edit";
            return JsonRequestStatus::Invalid;
        }
        const auto result = readNetworkString(doc["expectedLabel"], 0, MAX_WIFI_STA_LABEL_LEN, request.expectedLabel,
                                              "Invalid expected label", errorMessageOut);
        if (result != JsonRequestStatus::Ok) return result;
        request.hasExpectedLabel = true;
    }

    if (doc["priority"].is<int>()) {
        const int parsedPriority = doc["priority"].as<int>();
        if (parsedPriority < 0 || parsedPriority > 255) {
            errorMessageOut = "Invalid priority";
            return JsonRequestStatus::Invalid;
        }
        request.hasPriority = true;
        request.priority = static_cast<uint8_t>(parsedPriority);
    }

    return JsonRequestStatus::Ok;
}

static JsonRequestStatus parseSlotActionRequest(WebServer& server, SavedNetworkSlotRequest& request,
                                                const char*& errorMessageOut) {
    WifiJson::Document doc;
    const JsonRequestStatus status = deserializeExactJsonRequest(server, doc, errorMessageOut);
    if (status != JsonRequestStatus::Ok) {
        return status;
    }

    if (!parseIndexValue(doc["index"], request.index)) {
        errorMessageOut = "Invalid slot index";
        return JsonRequestStatus::Invalid;
    }
    return parseSsid(doc["expectedSsid"], false, request.expectedSsid, errorMessageOut);
}

static JsonRequestStatus parsePriorityUpdatesRequest(WebServer& server,
                                                     std::vector<SavedNetworkPriorityUpdate>& updatesOut,
                                                     const char*& errorMessageOut) {
    updatesOut.clear();

    WifiJson::Document doc;
    const JsonRequestStatus status = deserializeExactJsonRequest(server, doc, errorMessageOut);
    if (status != JsonRequestStatus::Ok) {
        return status;
    }
    if (!doc.is<JsonObjectConst>() || !doc["updates"].is<JsonArrayConst>()) {
        errorMessageOut = "Invalid priority updates";
        return JsonRequestStatus::Invalid;
    }

    const JsonArrayConst updates = doc["updates"].as<JsonArrayConst>();
    if (updates.size() == 0 || updates.size() > SAVED_NETWORK_SLOT_COUNT) {
        errorMessageOut = "Priority updates must contain 1 to 4 entries";
        return JsonRequestStatus::Invalid;
    }

    bool seenIndices[SAVED_NETWORK_SLOT_COUNT] = {};
    bool seenPriorities[SAVED_NETWORK_SLOT_COUNT] = {};
    for (JsonVariantConst value : updates) {
        if (!value.is<JsonObjectConst>()) {
            errorMessageOut = "Each priority update must be an object";
            return JsonRequestStatus::Invalid;
        }
        const JsonObjectConst item = value.as<JsonObjectConst>();
        SavedNetworkPriorityUpdate update;
        if (!parseIndexValue(item["index"], update.index) || !item["priority"].is<int>() ||
            !item["expectedPriority"].is<uint8_t>()) {
            errorMessageOut = "Invalid priority index or value";
            return JsonRequestStatus::Invalid;
        }
        const int priority = item["priority"].as<int>();
        if (priority < 0 || priority >= static_cast<int>(SAVED_NETWORK_SLOT_COUNT) || seenIndices[update.index] ||
            seenPriorities[priority]) {
            errorMessageOut = "Invalid or duplicate priority update";
            return JsonRequestStatus::Invalid;
        }
        const JsonRequestStatus identity = parseSsid(item["expectedSsid"], false, update.expectedSsid,
                                                            errorMessageOut);
        if (identity != JsonRequestStatus::Ok) return identity;
        update.expectedPriority = item["expectedPriority"].as<uint8_t>();
        update.priority = static_cast<uint8_t>(priority);
        seenIndices[update.index] = true;
        seenPriorities[priority] = true;
        updatesOut.push_back(std::move(update));
    }
    return JsonRequestStatus::Ok;
}

static void sendRequestParseError(WebServer& server, const char* message) {
    WifiJson::Document doc;
    doc["success"] = false;
    WifiApiResponse::setErrorAndMessage(doc, message ? message : "Invalid request");
    WifiApiResponse::sendJsonDocument(server, 400, doc);
}

static void sendRequestParseFailure(WebServer& server, JsonRequestStatus status, const char* message) {
    if (status == JsonRequestStatus::MemoryUnavailable) {
        sendJsonValidationMemoryUnavailable(server);
        return;
    }
    sendRequestParseError(server, message);
}

static void sendNetworkSaved(WebServer& server, const SavedNetworkCommit& saved) {
    WifiJson::Document doc;
    doc["success"] = true;
    doc["index"] = saved.index;
    doc["label"] = saved.label;
    doc["message"] = "WiFi network saved";
    WifiApiResponse::sendJsonDocument(server, 200, doc);
}

static void sendNetworkSaveFailed(WebServer& server) {
    WifiJson::Document doc;
    doc["success"] = false;
    doc["error"] = "network_save_failed";
    doc["message"] = "Failed to save WiFi network";
    WifiApiResponse::sendJsonDocument(server, 409, doc);
}

static void sendNetworkDeleted(WebServer& server, size_t index) {
    WifiJson::Document doc;
    doc["success"] = true;
    doc["index"] = index;
    doc["message"] = "WiFi network deleted";
    WifiApiResponse::sendJsonDocument(server, 200, doc);
}

static void sendNetworkDeleteFailed(WebServer& server) {
    WifiJson::Document doc;
    doc["success"] = false;
    doc["error"] = "network_delete_failed";
    doc["message"] = "Failed to delete WiFi network";
    WifiApiResponse::sendJsonDocument(server, 404, doc);
}

static void sendNetworkTestStarted(WebServer& server, size_t index) {
    WifiJson::Document doc;
    doc["success"] = true;
    doc["index"] = index;
    doc["message"] = "Connecting...";
    WifiApiResponse::sendJsonDocument(server, 200, doc);
}

static void sendNetworkTestFailed(WebServer& server) {
    WifiJson::Document doc;
    doc["success"] = false;
    doc["error"] = "network_test_failed";
    doc["message"] = "Failed to start saved network connection test";
    WifiApiResponse::sendJsonDocument(server, 404, doc);
}

static void sendNetworkSlotChanged(WebServer& server) {
    server.send(409, "application/json", "{\"success\":false,\"error\":\"network_slot_changed\"}");
}

static void sendPriorityUpdateResult(WebServer& server, PriorityUpdateStatus status) {
    if (status == PriorityUpdateStatus::Success) {
        server.send(200, "application/json", "{\"success\":true}");
        return;
    }
    if (status == PriorityUpdateStatus::Invalid) {
        server.send(400, "application/json", "{\"success\":false,\"error\":\"invalid_priority_updates\"}");
        return;
    }
    if (status == PriorityUpdateStatus::Conflict) {
        server.send(409, "application/json", "{\"success\":false,\"error\":\"priority_conflict\"}");
        return;
    }
    server.send(500, "application/json", "{\"success\":false,\"error\":\"settings_persist_failed\"}");
}

} // namespace

static void handleStatusImpl(WebServer& server, const Runtime& runtime) {
    if (!runtime.isEnabled || !runtime.getSavedSsid || !runtime.getStateName || !runtime.isScanRunning ||
        !runtime.isConnected) {
        sendRuntimeUnavailable(server);
        return;
    }

    StatusPayload payload;
    payload.enabled = runtime.isEnabled(runtime.isEnabledCtx);
    payload.savedSsid = runtime.getSavedSsid(runtime.getSavedSsidCtx);
    payload.state = runtime.getStateName(runtime.getStateNameCtx);
    if (runtime.getPendingNetwork) {
        runtime.getPendingNetwork(payload.pendingSsid, payload.pendingSlotIndex, runtime.getPendingNetworkCtx);
    }
    payload.scanRunning = runtime.isScanRunning(runtime.isScanRunningCtx);

    if (runtime.isConnected(runtime.isConnectedCtx) && runtime.getConnectedNetwork) {
        const ConnectedNetworkPayload connected = runtime.getConnectedNetwork(runtime.getConnectedNetworkCtx);
        payload.includeConnectedFields = true;
        payload.connectedSsid = connected.ssid;
        payload.connectedSlotIndex = connected.connectedSlotIndex;
        payload.ip = connected.ip;
        payload.rssi = connected.rssi;
    }

    sendStatus(server, payload);
}

static void handleScanImpl(WebServer& server, const Runtime& runtime, bool startIfIdle) {
    if (!runtime.isScanRunning || !runtime.isScanInProgress || !runtime.hasCompletedScanResults ||
        !runtime.getScannedNetworks || (startIfIdle && !runtime.startScan)) {
        sendRuntimeUnavailable(server);
        return;
    }

    Serial.printf("[HTTP] %s /api/wifi/scan\n", startIfIdle ? "POST" : "GET");

    const bool activeUiScan = runtime.isScanRunning(runtime.isScanRunningCtx);
    if (activeUiScan) {
        if (runtime.isScanInProgress(runtime.isScanInProgressCtx)) {
            sendScanInProgress(server);
            return;
        }
        if (runtime.hasCompletedScanResults(runtime.hasCompletedScanResultsCtx)) {
            sendScanResults(server, runtime.getScannedNetworks(runtime.getScannedNetworksCtx));
            return;
        }
    }

    if (startIfIdle) {
        if (runtime.startScan(runtime.startScanCtx)) {
            sendScanInProgress(server);
            return;
        }
        sendScanStartFailed(server);
        return;
    }

    if (runtime.hasCompletedScanResults(runtime.hasCompletedScanResultsCtx)) {
        sendScanResults(server, runtime.getScannedNetworks(runtime.getScannedNetworksCtx));
        return;
    }

    if (runtime.takeScanFailure && runtime.takeScanFailure(runtime.takeScanFailureCtx)) {
        server.send(503, "application/json", "{\"success\":false,\"error\":\"scan_failed\"}");
        return;
    }
    sendScanIdle(server);
}

static void handleDisconnectImpl(WebServer& server, const Runtime& runtime) {
    if (!runtime.disconnectFromNetwork) {
        sendRuntimeUnavailable(server);
        return;
    }

    Serial.println("[HTTP] POST /api/wifi/disconnect");

    runtime.disconnectFromNetwork(runtime.disconnectFromNetworkCtx);
    sendDisconnected(server);
}

static void handleForgetImpl(WebServer& server, const Runtime& runtime) {
    if (!runtime.forgetClient) {
        sendRuntimeUnavailable(server);
        return;
    }

    Serial.println("[HTTP] POST /api/wifi/forget");
    if (!runtime.forgetClient(runtime.forgetClientCtx)) {
        server.send(500, "application/json", "{\"success\":false,\"error\":\"settings_persist_failed\"}");
        return;
    }
    sendForgotten(server);
}

static void handleEnableImpl(WebServer& server, const Runtime& runtime) {
    if (!runtime.enableWithSavedNetwork || !runtime.disableClient) {
        sendRuntimeUnavailable(server);
        return;
    }

    bool enable = false;
    const JsonRequestStatus parseStatus = parseEnableRequest(server, enable);
    if (parseStatus != JsonRequestStatus::Ok) {
        if (parseStatus == JsonRequestStatus::MemoryUnavailable) {
            sendJsonValidationMemoryUnavailable(server);
            return;
        }
        sendEnableParseError(server);
        return;
    }

    Serial.printf("[HTTP] POST /api/wifi/enable: %s\n", enable ? "true" : "false");
    if (enable) {
        if (!runtime.enableWithSavedNetwork(runtime.enableWithSavedNetworkCtx)) {
            sendEnableConnectFailed(server);
            return;
        }
        sendEnableResult(server, true);
        return;
    }

    if (!runtime.disableClient(runtime.disableClientCtx)) {
        server.send(500, "application/json", "{\"success\":false,\"error\":\"settings_persist_failed\"}");
        return;
    }
    sendEnableResult(server, false);
}

static void handleNetworksImpl(WebServer& server, const Runtime& runtime) {
    if (!runtime.maintenanceBootActive) {
        sendMaintenanceRequired(server);
        return;
    }
    if (!runtime.getSavedNetworks) {
        sendRuntimeUnavailable(server);
        return;
    }

    sendSavedNetworks(server, runtime.getSavedNetworks(runtime.getSavedNetworksCtx));
}

static void handleNetworksSaveImpl(WebServer& server, const Runtime& runtime) {
    if (!runtime.maintenanceBootActive) {
        sendMaintenanceRequired(server);
        return;
    }
    if (!runtime.upsertSavedNetwork) {
        sendRuntimeUnavailable(server);
        return;
    }

    SavedNetworkUpsertPayload request;
    const char* errorMessage = nullptr;
    const JsonRequestStatus parseStatus = parseNetworksSaveRequest(server, request, errorMessage);
    if (parseStatus != JsonRequestStatus::Ok) {
        sendRequestParseFailure(server, parseStatus, errorMessage);
        return;
    }

    SavedNetworkCommit saved;
    const auto result = runtime.upsertSavedNetwork(request, saved, runtime.upsertSavedNetworkCtx);
    if (result == SlotActionStatus::LabelChanged) {
        server.send(409, "application/json", "{\"success\":false,\"error\":\"network_label_changed\"}");
        return;
    }
    if (result == SlotActionStatus::Conflict) {
        sendNetworkSlotChanged(server);
        return;
    }
    if (result != SlotActionStatus::Success) {
        sendNetworkSaveFailed(server);
        return;
    }

    sendNetworkSaved(server, saved);
}

static void handleNetworksDeleteImpl(WebServer& server, const Runtime& runtime) {
    if (!runtime.maintenanceBootActive) {
        sendMaintenanceRequired(server);
        return;
    }
    if (!runtime.deleteSavedNetwork) {
        sendRuntimeUnavailable(server);
        return;
    }

    SavedNetworkSlotRequest request;
    const char* errorMessage = nullptr;
    const JsonRequestStatus parseStatus = parseSlotActionRequest(server, request, errorMessage);
    if (parseStatus != JsonRequestStatus::Ok) {
        sendRequestParseFailure(server, parseStatus, errorMessage);
        return;
    }

    const auto result = runtime.deleteSavedNetwork(request, runtime.deleteSavedNetworkCtx);
    if (result == SlotActionStatus::Conflict) {
        sendNetworkSlotChanged(server);
        return;
    }
    if (result != SlotActionStatus::Success) {
        sendNetworkDeleteFailed(server);
        return;
    }

    sendNetworkDeleted(server, request.index);
}

static void handleNetworksPrioritiesImpl(WebServer& server, const Runtime& runtime) {
    if (!runtime.maintenanceBootActive) {
        sendMaintenanceRequired(server);
        return;
    }
    if (!runtime.updateSavedNetworkPriorities) {
        sendRuntimeUnavailable(server);
        return;
    }

    std::vector<SavedNetworkPriorityUpdate> updates;
    const char* errorMessage = nullptr;
    const JsonRequestStatus parseStatus = parsePriorityUpdatesRequest(server, updates, errorMessage);
    if (parseStatus != JsonRequestStatus::Ok) {
        sendRequestParseFailure(server, parseStatus, errorMessage);
        return;
    }
    sendPriorityUpdateResult(
        server, runtime.updateSavedNetworkPriorities(updates, runtime.updateSavedNetworkPrioritiesCtx));
}

static void handleNetworksTestImpl(WebServer& server, const Runtime& runtime) {
    if (!runtime.maintenanceBootActive) {
        sendMaintenanceRequired(server);
        return;
    }
    if (!runtime.testSavedNetwork) {
        sendRuntimeUnavailable(server);
        return;
    }

    SavedNetworkSlotRequest request;
    const char* errorMessage = nullptr;
    const JsonRequestStatus parseStatus = parseSlotActionRequest(server, request, errorMessage);
    if (parseStatus != JsonRequestStatus::Ok) {
        sendRequestParseFailure(server, parseStatus, errorMessage);
        return;
    }

    const auto result = runtime.testSavedNetwork(request, runtime.testSavedNetworkCtx);
    if (result == SlotActionStatus::Conflict) {
        sendNetworkSlotChanged(server);
        return;
    }
    if (result != SlotActionStatus::Success) {
        sendNetworkTestFailed(server);
        return;
    }

    sendNetworkTestStarted(server, request.index);
}

void handleApiStatus(WebServer& server, const Runtime& runtime, void (*markUiActivity)(void* ctx),
                     void* uiActivityCtx) {
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleStatusImpl(server, runtime);
}

void handleApiScan(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx), void* rateLimitCtx,
                   void (*markUiActivity)(void* ctx), void* uiActivityCtx) {
    if (checkRateLimit && !checkRateLimit(rateLimitCtx))
        return;
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleScanImpl(server, runtime, true);
}

void handleApiScanStatus(WebServer& server, const Runtime& runtime, void (*markUiActivity)(void* ctx),
                         void* uiActivityCtx) {
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleScanImpl(server, runtime, false);
}

void handleApiDisconnect(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                         void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx) {
    if (checkRateLimit && !checkRateLimit(rateLimitCtx))
        return;
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleDisconnectImpl(server, runtime);
}

void handleApiForget(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx), void* rateLimitCtx,
                     void (*markUiActivity)(void* ctx), void* uiActivityCtx) {
    if (checkRateLimit && !checkRateLimit(rateLimitCtx))
        return;
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleForgetImpl(server, runtime);
}

void handleApiEnable(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx), void* rateLimitCtx,
                     void (*markUiActivity)(void* ctx), void* uiActivityCtx) {
    if (checkRateLimit && !checkRateLimit(rateLimitCtx))
        return;
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleEnableImpl(server, runtime);
}

void handleApiNetworks(WebServer& server, const Runtime& runtime, void (*markUiActivity)(void* ctx),
                       void* uiActivityCtx) {
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleNetworksImpl(server, runtime);
}

void handleApiNetworksSave(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                           void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx) {
    if (checkRateLimit && !checkRateLimit(rateLimitCtx))
        return;
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleNetworksSaveImpl(server, runtime);
}

void handleApiNetworksDelete(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                             void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx) {
    if (checkRateLimit && !checkRateLimit(rateLimitCtx))
        return;
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleNetworksDeleteImpl(server, runtime);
}

void handleApiNetworksPriorities(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                                 void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx) {
    if (checkRateLimit && !checkRateLimit(rateLimitCtx))
        return;
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleNetworksPrioritiesImpl(server, runtime);
}

void handleApiNetworksTest(WebServer& server, const Runtime& runtime, bool (*checkRateLimit)(void* ctx),
                           void* rateLimitCtx, void (*markUiActivity)(void* ctx), void* uiActivityCtx) {
    if (checkRateLimit && !checkRateLimit(rateLimitCtx))
        return;
    if (markUiActivity) {
        markUiActivity(uiActivityCtx);
    }
    handleNetworksTestImpl(server, runtime);
}

} // namespace WifiClientApiService
