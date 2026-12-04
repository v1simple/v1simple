#include "wifi_settings_api_service.h"

#include <cerrno>
#include <climits>
#include <cstring>
#include <cstdlib>

#include "../../settings_sanitize.h"
#include "exact_urlencoded_form.h"
#include "wifi_api_response.h"
#include "wifi_json_document.h"

namespace WifiSettingsApiService {

namespace {

constexpr char kMaskedApPassword[] = "********";

bool copyApField(const String& source, String& destination) {
    destination = source;
    return destination.length() == source.length() &&
        (source.length() == 0 || std::memcmp(destination.c_str(), source.c_str(), source.length()) == 0);
}

bool exactBool(const ExactUrlEncodedForm& form, const char* key, bool& value) {
    String raw;
    if (!form.read(key, raw)) return false;
    if (raw == "true" || raw == "1") value = true;
    else if (raw == "false" || raw == "0") value = false;
    else return false;
    return true;
}

bool exactInt(const ExactUrlEncodedForm& form, const char* key, int& value) {
    String raw;
    if (!form.read(key, raw)) return false;
    errno = 0;
    char* end = nullptr;
    const long parsed = std::strtol(raw.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0' || parsed < INT_MIN || parsed > INT_MAX) return false;
    value = static_cast<int>(parsed);
    return true;
}

void sendSettingsUnavailable(WebServer& server) {
    server.send(500, "application/json", "{\"error\":\"Settings unavailable\"}");
}

} // namespace

bool admitSettingsReadback(WebServer& server, const SettingsManager& settings) {
    if (!settings.recoveryPending()) return true;
    server.send(503, "application/json", R"({"error":"Settings recovery in progress","retryable":true})");
    return false;
}

void handleApiDeviceSettingsGet(WebServer& server, const SettingsManager& manager) {
    if (!admitSettingsReadback(server, manager)) return;
    const V1Settings& settings = manager.get();

    WifiJson::Document doc;
    doc["ap_ssid"] = settings.apSSID;
    doc["ap_password"] = kMaskedApPassword;
    doc["isDefaultPassword"] = (settings.apPassword == "setupv1simple");
    doc["proxy_ble"] = settings.proxyBLE;
    doc["proxy_name"] = settings.proxyName;
    doc["proxy_display_label"] = settings.proxyDisplayLabel;
    doc["autoPowerOffMinutes"] = settings.autoPowerOffMinutes;
    doc["apTimeoutMinutes"] = settings.apTimeoutMinutes;
    doc["alpEnabled"] = settings.alpEnabled;
    doc["alpAlertPersistSec"] = settings.alpAlertPersistSec;
    doc["alpDisableV1LaserOnPush"] = settings.alpDisableV1LaserOnPush;

    // Current flash readback, separate from the in-memory settings above.
    const auto diag = manager.getNvsDiagnostic();
    if (diag.available) {
        JsonObject nvs = doc["nvsDiag"].to<JsonObject>();
        nvs["ns"] = diag.activeNamespace;
        nvs["valid"] = diag.nvsValidMarker;
        nvs["ver"] = diag.settingsVersion;
        nvs["bright"] = diag.nvsBrightness;
        nvs["proxy"] = diag.nvsProxyBle;
        nvs["autoPush"] = diag.nvsAutoPush;
        nvs["healthy"] = diag.healthy;
    }

    WifiApiResponse::sendJsonDocument(server, 200, doc);
}

void handleApiDeviceSettingsSaveBody(WebServer& server, const Runtime& runtime,
                                     const uint8_t* body, size_t bodySize,
                                     const char* multipartBoundary,
                                     size_t multipartBoundarySize) {
    if (runtime.checkRateLimit && !runtime.checkRateLimit(runtime.ctx)) return;
    if (!runtime.getSettings || !runtime.applySettingsUpdate) {
        sendSettingsUnavailable(server);
        return;
    }
    const ExactUrlEncodedForm form = multipartBoundarySize == 0
        ? ExactUrlEncodedForm(body, bodySize)
        : ExactUrlEncodedForm(body, bodySize, multipartBoundary, multipartBoundarySize);
    if (!form.valid()) {
        server.send(400, "application/json", "{\"error\":\"Invalid form body\"}");
        return;
    }
    static constexpr const char* kAllowedFields[] = {
        "ap_ssid", "ap_password", "ap_password_action", "proxy_ble", "proxy_name", "proxy_display_label",
        "autoPowerOffMinutes",
        "apTimeoutMinutes", "alpEnabled", "alpAlertPersistSec", "alpDisableV1LaserOnPush",
    };
    const bool hasApSsid = form.has("ap_ssid");
    const bool hasApPassword = form.has("ap_password");
    const bool legacyApForm = !form.has("ap_password_action");
    String passwordAction;
    if (!legacyApForm && !form.read("ap_password_action", passwordAction, true)) {
        server.send(503, "application/json", "{\"error\":\"Settings parameter unavailable\"}");
        return;
    }
    const bool validApFields = legacyApForm
        ? (hasApSsid == hasApPassword)
        : (passwordAction == "keep" && hasApSsid && !hasApPassword) ||
          (passwordAction == "replace" && hasApPassword);
    if (!form.hasOnly(kAllowedFields, sizeof(kAllowedFields) / sizeof(kAllowedFields[0])) || !validApFields) {
        server.send(400, "application/json", "{\"error\":\"Unknown or incomplete settings field\"}");
        return;
    }

    DeviceSettingsUpdate update;
    if (hasApSsid || hasApPassword) {
        String apSsid;
        String apPass;
        if ((hasApSsid && !form.read("ap_ssid", apSsid)) ||
            (hasApPassword && !form.read("ap_password", apPass, true))) {
            server.send(503, "application/json", "{\"error\":\"Settings parameter unavailable\"}");
            return;
        }
        if (apSsid.length() > MAX_WIFI_SSID_LEN || apPass.length() > MAX_AP_PASSWORD_LEN) {
            server.send(400, "application/json", "{\"error\":\"Settings text exceeds byte limit\"}");
            return;
        }
        // The legacy form used the GET mask as its keep signal. Explicit
        // replacements may contain that same text as the actual password.
        const V1Settings& currentSettings = runtime.getSettings(runtime.ctx);
        const bool keepPassword = !hasApPassword || (legacyApForm && apPass == kMaskedApPassword);
        if ((!hasApSsid && !copyApField(currentSettings.apSSID, apSsid)) ||
            (keepPassword && !copyApField(currentSettings.apPassword, apPass))) {
            server.send(503, "application/json", "{\"error\":\"Settings memory unavailable\"}");
            return;
        }
        if (apSsid.length() == 0 || apPass.length() < MIN_AP_PASSWORD_LEN) {
            server.send(400, "application/json",
                        "{\"error\":\"AP SSID required and password must be at least 8 characters\"}");
            return;
        }
        update.hasApCredentials = true;
        update.apSSID = std::move(apSsid);
        update.apPassword = std::move(apPass);
    }

    if (form.has("proxy_ble")) {
        update.hasProxyBLE = true;
        if (!exactBool(form, "proxy_ble", update.proxyBLE)) {
            server.send(400, "application/json", "{\"error\":\"Invalid proxy setting\"}");
            return;
        }
    }
    if (form.has("proxy_name")) {
        update.hasProxyName = true;
        if (!form.read("proxy_name", update.proxyName, true)) {
            server.send(503, "application/json", "{\"error\":\"Settings parameter unavailable\"}");
            return;
        }
        if (update.proxyName.length() > MAX_PROXY_NAME_LEN) {
            server.send(400, "application/json", "{\"error\":\"Proxy name exceeds byte limit\"}");
            return;
        }
    }
    if (form.has("proxy_display_label")) {
        if (!form.read("proxy_display_label", update.proxyDisplayLabel, true)) {
            server.send(503, "application/json", R"({"error":"Settings parameter unavailable"})");
            return;
        }
        char label[kMaxProxyDisplayLabelLength + 1];
        if (!normalizeProxyDisplayLabel(update.proxyDisplayLabel.c_str(), update.proxyDisplayLabel.length(), label)) {
            server.send(400, "application/json", R"({"error":"Proxy display label must fit 8 printable ASCII characters"})");
            return;
        }
        update.hasProxyDisplayLabel = true;
    }
    int parsed = 0;
    if (form.has("autoPowerOffMinutes")) {
        if (!exactInt(form, "autoPowerOffMinutes", parsed)) {
            server.send(400, "application/json", "{\"error\":\"Invalid power-off setting\"}");
            return;
        }
        update.hasAutoPowerOffMinutes = true;
        if (parsed < 0 || parsed > 60) {
            server.send(400, "application/json", "{\"error\":\"Invalid power-off setting\"}");
            return;
        }
        update.autoPowerOffMinutes = static_cast<uint8_t>(parsed);
    }
    if (form.has("apTimeoutMinutes")) {
        if (!exactInt(form, "apTimeoutMinutes", parsed)) {
            server.send(400, "application/json", "{\"error\":\"Invalid AP timeout\"}");
            return;
        }
        if (parsed != 0 && (parsed < 5 || parsed > 60)) {
            server.send(400, "application/json", "{\"error\":\"Invalid AP timeout\"}");
            return;
        }
        update.hasApTimeoutMinutes = true;
        update.apTimeoutMinutes = static_cast<uint8_t>(parsed);
    }
    if (form.has("alpEnabled")) {
        update.hasAlpEnabled = true;
        if (!exactBool(form, "alpEnabled", update.alpEnabled)) {
            server.send(400, "application/json", "{\"error\":\"Invalid ALP setting\"}");
            return;
        }
    }
    if (form.has("alpAlertPersistSec")) {
        if (!exactInt(form, "alpAlertPersistSec", parsed)) {
            server.send(400, "application/json", "{\"error\":\"Invalid ALP persistence\"}");
            return;
        }
        update.hasAlpAlertPersistSec = true;
        if (parsed < 0 || parsed > 5) {
            server.send(400, "application/json", "{\"error\":\"Invalid ALP persistence\"}");
            return;
        }
        update.alpAlertPersistSec = static_cast<uint8_t>(parsed);
    }
    if (form.has("alpDisableV1LaserOnPush")) {
        update.hasAlpDisableV1LaserOnPush = true;
        if (!exactBool(form, "alpDisableV1LaserOnPush", update.alpDisableV1LaserOnPush)) {
            server.send(400, "application/json", "{\"error\":\"Invalid ALP laser setting\"}");
            return;
        }
    }
    const SettingsPersistResult result = runtime.applySettingsUpdate(update, runtime.ctx);
    if (!result.success) {
        server.send(500, "application/json", "{\"success\":false,\"error\":\"settings_persist_failed\"}");
        return;
    }
    server.send(200, "application/json", "{\"success\":true}");
}
} // namespace WifiSettingsApiService
