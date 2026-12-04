/**
 * WiFi HTTP route registration.
 */

#include "wifi_manager_internals.h"
#include "settings.h"
#include "littlefs_mount.h"
#include "storage_manager.h"
#include "modules/event_log/product_event_log.h"
#include "modules/wifi/backup_api_service.h"
#include "modules/wifi/wifi_system_api_service.h"
#include "modules/wifi/wifi_quiet_api_service.h"
#include "modules/wifi/wifi_client_api_service.h"
#include "modules/wifi/wifi_display_colors_api_service.h"
#include "modules/wifi/wifi_portal_api_service.h"
#include "modules/wifi/wifi_settings_api_service.h"
#include "modules/wifi/wifi_status_api_service.h"
#include "modules/wifi/wifi_autopush_api_service.h"
#include "modules/wifi/wifi_audio_api_service.h"
#include "modules/wifi/wifi_maintenance_write_policy.h"
#include "modules/wifi/wifi_split_boot_api_response.h"
#include "modules/wifi/wifi_static_path_guard.h"
#include "modules/wifi/wifi_v1_profile_api_service.h"
#include "modules/wifi/wifi_v1_devices_api_service.h"
#include "modules/speed/speed_source_selector.h"
#include "modules/obd/obd_api_service.h"
#include "modules/obd/obd_runtime_module.h"
#include "modules/gps/gps_api_service.h"
#include "modules/gps/gps_runtime_module.h"
#include "battery_manager.h"
#include "main_internals.h"
#include <LittleFS.h>

const char* WiFiManager::maintenanceApiWriteHeader() {
    return WifiMaintenanceWritePolicy::kRequestShapeHeader;
}

const char* WiFiManager::maintenanceApiWriteHeaderValue() {
    return WifiMaintenanceWritePolicy::kRequestShapeValue;
}

bool WiFiManager::hasMaintenanceWriteRequestShape() const {
    return maintenanceBootMode_ && server_.hasHeader(maintenanceApiWriteHeader()) &&
           server_.header(maintenanceApiWriteHeader()) == maintenanceApiWriteHeaderValue();
}

bool WiFiManager::requireMaintenanceWriteRequestShape() {
    const bool hasValidWriteHeader = hasMaintenanceWriteRequestShape();
    const WifiMaintenanceWritePolicy::Decision decision =
        WifiMaintenanceWritePolicy::evaluate(maintenanceBootMode_, hasValidWriteHeader);

    switch (decision) {
    case WifiMaintenanceWritePolicy::Decision::Allow:
        return true;
    case WifiMaintenanceWritePolicy::Decision::RejectNotMaintenance:
        Serial.printf("[HTTP] REJECT maintenance write outside maintenance boot %s\n", server_.uri().c_str());
        break;
    case WifiMaintenanceWritePolicy::Decision::RejectHeader:
        Serial.printf("[HTTP] REJECT invalid maintenance write request shape %s\n", server_.uri().c_str());
        break;
    }

    server_.send(403, "application/json", "{\"success\":false,\"error\":\"forbidden\"}");
    return false;
}

void WiFiManager::registerMaintenanceFrameworkWriteRoute(const MaintenanceWriteRoutes::Route& route,
                                                         WebServer::THandlerFunction handler) {
    // WifiMaintenanceWebServer admits bounded writes before _parseRequest;
    // accepted requests then use the framework's normal POST parsing path.
    server_.on(route.path, HTTP_POST, [this, handler = std::move(handler)]() mutable {
        WifiMaintenanceWritePolicy::dispatchStorageResolved(
            server_, maintenanceWritePreAdmitted_,
            [this]() { return settings_.resolveStorageTransactionsForMutation(); }, handler);
    });
}

void WiFiManager::registerMaintenanceExactBodyWriteRoute(
    const MaintenanceWriteRoutes::Route& route,
    std::function<void(const uint8_t*, size_t, const char*, size_t)> handler) {
    // The fourth WebServer callback selects its fixed-size raw reader instead
    // of the ordinary body-sized malloc + String("plain") path.  The body is
    // accumulated once, explicitly in PSRAM, and exposed with its exact byte
    // length to the service parser.
    server_.on(
        route.path, HTTP_POST,
        [this, handler = std::move(handler)]() mutable {
            const WifiMaintenanceWebServer::ExactBodyStatus status = server_.exactBodyStatus();
            if (status != WifiMaintenanceWebServer::ExactBodyStatus::Ready) {
                maintenanceWritePreAdmitted_ = false;
                if (status == WifiMaintenanceWebServer::ExactBodyStatus::MemoryUnavailable) {
                    server_.send(503, "application/json",
                                 "{\"success\":false,\"error\":\"request body memory unavailable\","
                                 "\"retryable\":true}");
                } else if (status == WifiMaintenanceWebServer::ExactBodyStatus::TooLarge) {
                    server_.send(413, "application/json", "{\"success\":false,\"error\":\"body too large\"}");
                } else {
                    server_.send(400, "application/json", "{\"success\":false,\"error\":\"invalid request body\"}");
                }
                server_.releaseExactBody();
                return;
            }
            const uint8_t* body = server_.exactBodyData();
            const size_t bodySize = server_.exactBodySize();
            const char* multipartBoundary = server_.exactMultipartBoundaryData();
            const size_t multipartBoundarySize = server_.exactMultipartBoundarySize();
            WifiMaintenanceWritePolicy::dispatchStorageResolved(
                server_, maintenanceWritePreAdmitted_,
                [this]() { return settings_.resolveStorageTransactionsForMutation(); },
                [&handler, body, bodySize, multipartBoundary, multipartBoundarySize]() {
                    handler(body, bodySize, multipartBoundary, multipartBoundarySize);
                });
            // dispatchStorageResolved and every service handler are
            // synchronous. Release the one full request allocation before
            // returning to WebServer, including service and storage errors.
            server_.releaseExactBody();
        },
        [this, maxBytes = route.maxBytes]() { server_.captureExactBody(server_.raw(), maxBytes); });
}

bool WiFiManager::setupWebServer() {
    // Cache the AP address before starting the listener. Only AP or live STA
    // destinations reach the bounded request preflight.
    server_.setMaintenanceApIp(WiFi.softAPIP());
    // Consult STA's address at acceptance time. If DHCP assigns the AP's
    // address, localIP alone cannot distinguish interfaces and ingress fails
    // closed until the lifecycle disconnects that STA.
    server_.setLiveStaIp([]() {
        return WiFi.status() == WL_CONNECTED ? static_cast<uint32_t>(WiFi.localIP()) : 0U;
    });
    server_.setMaintenanceBootMode(maintenanceBootMode_);
    server_.setWriteAdmission([this]() { return admitMaintenanceWriteBeforeBody(); });

    // Audio and maintenance persistence still require the existing filesystem.
    if (!fsmount::mountStorage()) {
        return false;
    }

    // WebServer::stop() only closes the listening socket; registered handlers
    // persist on the server instance across WiFi restarts.
    if (webRoutesInitialized_) {
        return true;
    }

    const auto settingsGet = [this](const char* path, auto handle) {
        server_.on(path, HTTP_GET, [this, handle]() {
            if (WifiSettingsApiService::admitSettingsReadback(server_, settings_)) handle();
        });
    };

    // Serve the firmware's UI assets from the _app directory.
    server_.on("/_app/env.js", HTTP_GET, [this]() {
        if (!serveLittleFSFile("/_app/env.js", "application/javascript")) {
            server_.send(404, "text/plain", "Not found");
        }
    });
    server_.on("/_app/version.json", HTTP_GET, [this]() {
        if (!serveLittleFSFile("/_app/version.json", "application/json")) {
            server_.send(404, "text/plain", "Not found");
        }
    });

    // Root serves /index.html (Svelte app)
    server_.on("/", HTTP_GET, [this]() {
        markUiActivity(); // Track UI activity
        if (serveLittleFSFile("/index.html", "text/html")) {
            return;
        }
        Serial.println("[HTTP] 500 / -> embedded web UI missing");
        server_.send(500, "application/json",
                     "{\"success\":false,\"error\":\"Web UI not found. Please reinstall the firmware update.\"}");
    });

    // Catch-all for the firmware's _app/immutable/* files.
    server_.onNotFound([this]() {
        markUiActivity(); // Track UI activity
        String uri = server_.uri();

        if (!WifiStaticPathGuard::isAllowedServedPath(uri.c_str())) {
            if (!WifiStaticPathGuard::isSafe(uri.c_str())) {
                Serial.printf("[HTTP] REJECT unsafe path %s\n", uri.c_str());
            } else {
                Serial.printf("[HTTP] REJECT unlisted static path %s\n", uri.c_str());
            }
            server_.send(404, "application/json", "{\"success\":false,\"error\":\"Not found\"}");
            return;
        }

        // Serve _app files from firmware.
        if (uri.startsWith("/_app/")) {
            String contentType = "application/octet-stream";
            if (uri.endsWith(".js"))
                contentType = "application/javascript";
            else if (uri.endsWith(".css"))
                contentType = "text/css";
            else if (uri.endsWith(".json"))
                contentType = "application/json";

            if (serveLittleFSFile(uri.c_str(), contentType.c_str())) {
                return;
            }
        }

        // Fall through to original not found handler
        handleNotFound();
    });

    // Device API routes.
    settingsGet("/api/status", [this]() {
        WifiStatusApiService::handleApiStatus(
            server_, makeStatusRuntime(), cachedStatusJson_, lastStatusJsonTime_, STATUS_CACHE_TTL_MS,
            [](void* /*ctx*/) -> unsigned long { return millis(); }, nullptr,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });

    server_.on("/api/device/settings", HTTP_GET,
               [this]() { WifiSettingsApiService::handleApiDeviceSettingsGet(server_, settings_); });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::DeviceSettings>([this](const uint8_t* body, size_t bodySize,
                                                  const char* boundary, size_t boundarySize) {
        if (!requireMaintenanceWriteRequestShape()) return;
        WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
            server_, makeSettingsRuntime(), body, bodySize, boundary, boundarySize);
    });

    // Lightweight health and captive-portal helpers
    server_.on("/ping", HTTP_GET, [this]() {
        WifiPortalApiService::handleApiPing(
            server_, [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    // Android/ChromeOS captive portal probes
    server_.on("/generate_204", HTTP_GET, [this]() {
        WifiPortalApiService::handleApiGenerate204(
            server_, [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    server_.on("/gen_204", HTTP_GET, [this]() {
        WifiPortalApiService::handleApiGen204(
            server_, [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    // iOS/macOS captive portal
    server_.on("/hotspot-detect.html", HTTP_GET, [this]() {
        WifiPortalApiService::handleApiHotspotDetect(
            server_, [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    // Windows captive portal variants
    server_.on("/fwlink", HTTP_GET, [this]() { WifiPortalApiService::handleApiFwlink(server_); });
    server_.on("/ncsi.txt", HTTP_GET, [this]() { WifiPortalApiService::handleApiNcsiTxt(server_); });

    // V1 Settings/Profiles routes
    server_.on("/api/v1/profiles", HTTP_GET, [this]() {
        WifiV1ProfileApiService::handleApiProfilesListQuery(
            server_, makeV1ProfileRuntime(), server_.exactQueryData(), server_.exactQuerySize());
    });
    server_.on("/api/v1/profile", HTTP_GET, [this]() {
        WifiV1ProfileApiService::handleApiProfileGetQuery(
            server_, makeV1ProfileRuntime(), server_.exactQueryData(), server_.exactQuerySize());
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1Profile>([this](const uint8_t* body, size_t bodySize,
                                                  const char*, size_t) {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiV1ProfileApiService::handleApiProfileSaveBody(
            server_, makeV1ProfileRuntime(), body, bodySize,
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1ProfileDelete>([this](const uint8_t* body, size_t bodySize,
                                                  const char*, size_t) {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiV1ProfileApiService::handleApiProfileDeleteBody(
            server_, makeV1ProfileRuntime(), body, bodySize,
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1Pull>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        if (!checkRateLimit())
            return;
        WifiSplitBootApiResponse::sendUnavailable(server_, WifiSplitBootApiResponse::Operation::V1_PUSH_PULL);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1Push>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        if (!checkRateLimit())
            return;
        WifiSplitBootApiResponse::sendUnavailable(server_, WifiSplitBootApiResponse::Operation::V1_PUSH_PULL);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1Apply>([this](const uint8_t* body, size_t bodySize,
                                                  const char*, size_t) {
        if (!requireMaintenanceWriteRequestShape()) return;
        if (!checkRateLimit()) return;
        WifiAutoPushApiService::handleApiApplyProfileBody(
            server_, makeAutoPushRuntime(), body, bodySize);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1FactoryReset>([this](const uint8_t* body, size_t bodySize,
                                                  const char*, size_t) {
        if (!requireMaintenanceWriteRequestShape()) return;
        if (!checkRateLimit()) return;
        WifiAutoPushApiService::handleApiFactoryResetBody(
            server_, makeAutoPushRuntime(), body, bodySize);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1Capture>([this](const uint8_t* body, size_t bodySize,
                                                  const char*, size_t) {
        if (!requireMaintenanceWriteRequestShape()) return;
        if (!checkRateLimit()) return;
        WifiAutoPushApiService::handleApiCaptureProfileBody(server_, makeAutoPushRuntime(), body, bodySize);
    });
    server_.on("/api/v1/capture", HTTP_GET, [this]() {
        WifiV1ProfileApiService::handleApiCaptureResultQuery(
            server_, makeV1ProfileRuntime(), server_.exactQueryData(), server_.exactQuerySize());
    });
    server_.on("/api/v1/current", HTTP_GET,
               [this]() { WifiV1ProfileApiService::handleApiCurrentSettings(server_, makeV1ProfileRuntime()); });
    server_.on("/api/v1/snapshot", HTTP_GET,
               [this]() { WifiV1ProfileApiService::handleApiCurrentSettings(server_, makeV1ProfileRuntime()); });
    server_.on("/api/v1/devices", HTTP_GET,
               [this]() { WifiV1DevicesApiService::handleApiDevicesList(server_, makeV1DevicesRuntime()); });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1DevicesName>([this](const uint8_t* body, size_t bodySize,
                                                  const char* boundary, size_t boundarySize) {
        if (!requireMaintenanceWriteRequestShape()) return;
        WifiV1DevicesApiService::handleApiDeviceNameSaveBody(
            server_, makeV1DevicesRuntime(), body, bodySize,
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            boundary, boundarySize);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1DevicesProfile>([this](const uint8_t* body, size_t bodySize,
                                                  const char* boundary, size_t boundarySize) {
        if (!requireMaintenanceWriteRequestShape()) return;
        WifiV1DevicesApiService::handleApiDeviceProfileSaveBody(
            server_, makeV1DevicesRuntime(), body, bodySize,
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            boundary, boundarySize);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::V1DevicesDelete>([this](const uint8_t* body, size_t bodySize,
                                                  const char* boundary, size_t boundarySize) {
        if (!requireMaintenanceWriteRequestShape()) return;
        WifiV1DevicesApiService::handleApiDeviceDeleteBody(
            server_, makeV1DevicesRuntime(), body, bodySize,
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            boundary, boundarySize);
    });

    // Auto-Push routes
    settingsGet("/api/autopush/slots",
               [this]() { WifiAutoPushApiService::handleApiSlots(server_, makeAutoPushRuntime()); });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::AutopushSlot>([this](const uint8_t* body, size_t bodySize,
                                                  const char* boundary, size_t boundarySize) {
        if (!requireMaintenanceWriteRequestShape()) return;
        WifiAutoPushApiService::handleApiSlotSaveBody(
            server_, makeAutoPushRuntime(), body, bodySize,
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            boundary, boundarySize);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::AutopushActivate>([this](const uint8_t* body, size_t bodySize,
                                                  const char* boundary, size_t boundarySize) {
        if (!requireMaintenanceWriteRequestShape()) return;
        WifiAutoPushApiService::handleApiActivateBody(
            server_, makeAutoPushRuntime(), body, bodySize,
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            boundary, boundarySize);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::AutopushPush>([this](const uint8_t* body, size_t bodySize,
                                                  const char*, size_t) {
        if (!requireMaintenanceWriteRequestShape()) return;
        if (!checkRateLimit()) return;
        WifiAutoPushApiService::handleApiApplySlotBody(
            server_, makeAutoPushRuntime(), body, bodySize);
    });
    server_.on("/api/autopush/status", HTTP_GET,
               [this]() { WifiAutoPushApiService::handleApiStatusQuery(
                   server_, makeAutoPushRuntime(), server_.exactQueryData(), server_.exactQuerySize()); });

    // Display settings routes
    settingsGet("/api/display/settings",
               [this]() { WifiDisplayColorsApiService::handleApiGet(server_, makeDisplayColorsRuntime()); });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::DisplaySettings>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiDisplayColorsApiService::handleApiSave(
            server_, makeDisplayColorsRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::DisplaySettingsReset>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiDisplayColorsApiService::handleApiReset(
            server_, makeDisplayColorsRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::DisplayPreview>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiDisplayColorsApiService::handleApiPreview(
            server_, makeDisplayColorsRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::DisplayPreviewClear>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiDisplayColorsApiService::handleApiClear(
            server_, makeDisplayColorsRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this);
    });

    // Audio settings routes
    settingsGet("/api/audio/settings",
               [this]() { WifiAudioApiService::handleApiGet(server_, makeAudioRuntime()); });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::AudioSettings>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiAudioApiService::handleApiSave(server_, makeAudioRuntime());
    });

    // Quiet-driving settings routes
    settingsGet("/api/quiet/settings",
               [this]() { WifiQuietApiService::handleApiGet(server_, makeAudioRuntime()); });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::QuietSettings>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiQuietApiService::handleApiSave(server_, makeAudioRuntime());
    });

    // Settings backup/restore API routes
    server_.on("/api/settings/recovery", HTTP_GET, [this]() {
        markUiActivity();
        BackupApiService::handleApiRecoveryStatus(server_, makeBackupRuntime());
    });
    settingsGet("/api/settings/backup", [this]() {
        const auto localControls = server_.pollReadOnlyDownload(maintenanceBootMode_);
        BackupApiService::handleApiBackup(
            server_, cachedBackupSnapshot_, makeBackupRuntime(),
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this,
            [](void* /*ctx*/) { return static_cast<uint32_t>(millis()); }, nullptr);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::SettingsBackupNow>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        BackupApiService::handleApiBackupNow(
            server_, makeBackupRuntime(), [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); },
            this, [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::SettingsRestore>([this](const uint8_t* body, size_t bodySize,
                                                  const char*, size_t) {
        if (!requireMaintenanceWriteRequestShape())
            return;
        BackupApiService::handleApiRestoreBody(
            server_, makeBackupRuntime(), body, bodySize,
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });

    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::SystemRebootNormal>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        if (!acknowledgeDeliveredSettingsOperationReturn()) {
            server_.send(503, "application/json",
                         "{\"success\":false,\"error\":\"operation_return_ack_unavailable\",\"retryable\":true}");
            return;
        }
        WifiSystemApiService::RebootRuntime runtime;
        runtime.maintenanceBootActive = maintenanceBootMode_;
        runtime.prepareCleanRestart = [](void* ctx) {
            auto& self = *static_cast<WiFiManager*>(ctx);
            return self.productEvents_ && self.health_ &&
                   stopEventWriterForRestart(*self.productEvents_);
        };
        runtime.persistSettings = [](void* ctx) {
            if (!static_cast<WiFiManager*>(ctx)->settings_.save()) {
                return false;
            }
            finishCleanShutdown(*static_cast<WiFiManager*>(ctx)->health_);
            return true;
        };
        runtime.resumeAfterFailedSave = [](void* ctx) {
            auto* events = static_cast<WiFiManager*>(ctx)->productEvents_;
            return events && (!events->enabled() || events->resumeAfterAbortedShutdown(750));
        };
        runtime.delayBeforeRestart = [](uint32_t delayMs, void*) { delay(delayMs); };
        runtime.restart = [](void*) { ESP.restart(); };
        runtime.markUiActivity = [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); };
        runtime.ctx = this;
        WifiSystemApiService::handleApiRebootNormal(server_, runtime);
    });

    // WiFi client (STA) API routes - connect to external network
    settingsGet("/api/wifi/status", [this]() {
        WifiClientApiService::handleApiStatus(
            server_, makeWifiClientRuntime(), [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); },
            this);
    });
    server_.on("/api/wifi/scan", HTTP_GET, [this]() {
        WifiClientApiService::handleApiScanStatus(
            server_, makeWifiClientRuntime(), [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); },
            this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::WifiScan>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiClientApiService::handleApiScan(
            server_, makeWifiClientRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::WifiDisconnect>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiClientApiService::handleApiDisconnect(
            server_, makeWifiClientRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::WifiForget>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiClientApiService::handleApiForget(
            server_, makeWifiClientRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::WifiEnable>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiClientApiService::handleApiEnable(
            server_, makeWifiClientRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    settingsGet("/api/wifi/networks", [this]() {
        WifiClientApiService::handleApiNetworks(
            server_, makeWifiClientRuntime(), [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); },
            this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::WifiNetworks>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiClientApiService::handleApiNetworksSave(
            server_, makeWifiClientRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::WifiNetworksPriorities>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiClientApiService::handleApiNetworksPriorities(
            server_, makeWifiClientRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::WifiNetworksDelete>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiClientApiService::handleApiNetworksDelete(
            server_, makeWifiClientRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::WifiNetworksTest>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        WifiClientApiService::handleApiNetworksTest(
            server_, makeWifiClientRuntime(),
            [](void* ctx) { return static_cast<WiFiManager*>(ctx)->checkRateLimit(); }, this,
            [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); }, this);
    });
    // OBD API routes
    server_.on("/api/obd/status", HTTP_GET, [this]() {
        markUiActivity();
        WifiSplitBootApiResponse::sendUnavailable(server_, WifiSplitBootApiResponse::Operation::OBD_RUNTIME);
    });
    settingsGet("/api/obd/devices", [this]() {
        ObdApiService::handleApiDevicesList(server_, obdRuntime_, settings_, makeObdRuntime());
    });
    settingsGet("/api/obd/config",
               [this]() { ObdApiService::handleApiConfigGet(server_, settings_, makeObdRuntime()); });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::ObdDevicesName>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        ObdApiService::handleApiDeviceNameSave(server_, settings_, makeObdRuntime());
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::ObdScan>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        markUiActivity();
        if (!checkRateLimit())
            return;
        WifiSplitBootApiResponse::sendUnavailable(server_, WifiSplitBootApiResponse::Operation::OBD_RUNTIME);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::ObdForget>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        ObdApiService::handleApiForget(server_, obdRuntime_, settings_, makeObdRuntime());
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::ObdConfig>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        ObdApiService::handleApiConfig(server_, obdRuntime_, settings_, makeObdRuntime());
    });

    // ALP API routes — runtime status snapshot for diagnostics/UI
    server_.on("/api/alp/status", HTTP_GET, [this]() {
        markUiActivity();
        WifiSplitBootApiResponse::sendUnavailable(server_, WifiSplitBootApiResponse::Operation::ALP_STATUS);
    });

    // GPS API routes — config + status
    settingsGet("/api/gps/config", [this]() {
        GpsApiService::Runtime r;
        r.ctx = this;
        r.markUiActivity = [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); };
        GpsApiService::handleApiConfigGet(server_, settings_, r);
    });
    registerMaintenanceWriteRoute<MaintenanceWriteRoutes::Id::GpsConfig>([this]() {
        if (!requireMaintenanceWriteRequestShape())
            return;
        GpsApiService::Runtime r;
        r.ctx = this;
        r.markUiActivity = [](void* ctx) { static_cast<WiFiManager*>(ctx)->markUiActivity(); };
        r.maintenanceBootActive = maintenanceBootMode_;
        GpsApiService::handleApiConfigSave(server_, settings_, gpsRuntime_, r);
    });
    server_.on("/api/gps/status", HTTP_GET, [this]() {
        markUiActivity();
        WifiSplitBootApiResponse::sendUnavailable(server_, WifiSplitBootApiResponse::Operation::GPS_STATUS);
    });

    // onNotFound is registered earlier for the remaining LittleFS assets.

    webRoutesInitialized_ = true;
    return true;
}
