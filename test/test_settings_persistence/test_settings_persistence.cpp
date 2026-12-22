#include "display_visual_contract.h"
#include "display_nvs_persistence_tests.h"
#include <unity.h>

#include <algorithm>
#include <filesystem>
#include <random>
#include <fstream>
#include <string>
#include <vector>

#include <ArduinoJson.h>

#include "../mocks/Arduino.h"
#include "../mocks/Preferences.h"
#include "../mocks/mock_heap_caps_state.h"
#include "../mocks/nvs.h"
#include "../mocks/storage_manager.h"
#include "../../src/settings.h"
#include "../../src/v1_profiles.h"
#include "../../src/modules/wifi/wifi_client_api_service.h"
#include "../../src/modules/wifi/wifi_settings_api_service.h"
#include "../../src/modules/wifi/wifi_audio_api_service.h"
#include "../../src/modules/wifi/wifi_quiet_api_service.h"
#include "../../src/modules/wifi/wifi_display_colors_api_service.h"
#include "../../src/modules/gps/gps_api_service.h"
#include "../../src/modules/gps/gps_runtime_module.h"
#include "../../src/modules/obd/obd_api_service.h"
#include "../../src/modules/obd/obd_runtime_module.h"
#include "../../src/modules/obd/obd_settings_sync_module.h"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

namespace ArduinoJson {

inline void convertFromJson(JsonVariantConst src, ::String& dst) {
    const char* raw = src.as<const char*>();
    dst = ::String(raw ? raw : "");
}

inline bool canConvertFromJson(JsonVariantConst src, const ::String&) {
    return src.is<const char*>();
}

}  // namespace ArduinoJson

V1ProfileManager profiles;
SettingsManager settings(storage, profiles);

void GpsRuntimeModule::setEnabled(bool enabled) { enabled_ = enabled; }
void GpsRuntimeModule::setBaud(uint32_t baud) { baud_ = baud; }
ObdRuntimeStatus ObdRuntimeModule::snapshot(uint32_t) const { return {}; }
void ObdRuntimeModule::forgetDevice() {}
// Supply the learned runtime address at the transport boundary; exercise the
// real synchronizer, touch gesture, settings owner and NVS persistence below.
void ObdRuntimeModule::begin(ObdBleClient*, bool enabled, const char* savedAddress, uint8_t savedAddrType,
                             int8_t) {
    enabled_ = enabled;
    strncpy(savedAddress_, savedAddress, sizeof(savedAddress_) - 1);
    savedAddress_[sizeof(savedAddress_) - 1] = '\0';
    savedAddrType_ = savedAddrType;
}

#include "../../src/v1_profiles.cpp"
#include "../../src/backup_payload_builder.cpp"
#include "../../src/psram_freertos_alloc.cpp"
#include "../../src/settings.cpp"
#include "../../src/settings_setters.cpp"
#include "../../src/settings_nvs.cpp"
#include "../../src/settings_backup.cpp"
#include "../../src/settings_backup_doc.cpp"
#include "../../src/settings_restore.cpp"

bool wifiCredentialJournalPresent() {
    return readWifiCredentialJournalStatus() != WifiCredentialJournalStatus::Absent;
}

#include "../../src/usb_profile_document.cpp"
#include "../../src/modules/wifi/wifi_client_api_service.cpp"
#include "../../src/modules/wifi/wifi_settings_api_service.cpp"
#include "../../src/modules/wifi/wifi_audio_api_service.cpp"
#include "../../src/modules/wifi/wifi_quiet_api_service.cpp"
#include "../../src/modules/wifi/wifi_display_colors_api_service.cpp"
#include "../../src/modules/gps/gps_api_service.cpp"
#include "../../src/modules/obd/obd_api_service.cpp"
#include "../../src/modules/obd/obd_settings_sync_module.cpp"
#include "../../src/modules/wifi/backup_snapshot_cache.cpp"
#include "../../src/modules/wifi/backup_api_service.cpp"
#include "../mocks/ble_client.h"
#include "../mocks/display.h"
#include "../../src/packet_parser.cpp"
#include "../../src/packet_parser_alerts.cpp"
#include "../../src/touch_handler.cpp"
#include "../../src/modules/quiet/quiet_coordinator_module.cpp"
#include "../../src/modules/auto_push/auto_push_module.cpp"
#include "../../src/modules/alert_persistence/alert_persistence_module.cpp"
#include "../../src/modules/touch/tap_gesture_module.cpp"

namespace {

std::filesystem::path g_tempRoot;
int g_tempRootIndex = 0;

class SimulatedResetHeapScope {
public:
    SimulatedResetHeapScope() {
        active_ = this;
        g_mock_heap_caps_allocation_observer = observe;
    }

    ~SimulatedResetHeapScope() {
        g_mock_heap_caps_allocation_observer = nullptr;
        active_ = nullptr;
        // Ordinary success/error returns retain leak detection: discard the
        // pointer list without freeing anything the operation left behind.
    }

    size_t reclaimAfterReset() {
        const size_t count = allocations_.size();
        while (!allocations_.empty()) heap_caps_free(allocations_.back());
        return count;
    }

private:
    static void observe(void* pointer, bool allocated) {
        auto& allocations = active_->allocations_;
        if (allocated) allocations.push_back(pointer);
        else allocations.erase(std::remove(allocations.begin(), allocations.end(), pointer), allocations.end());
    }

    inline static SimulatedResetHeapScope* active_ = nullptr;
    std::vector<void*> allocations_;
};

std::filesystem::path nextTempRoot() {
    // Concurrent native and sanitizer runs must never clean each other's files.
    static const auto runId = std::to_string(std::random_device{}());
    return std::filesystem::temp_directory_path() /
           ("settings_persistence_" + runId + "_" + std::to_string(++g_tempRootIndex));
}

void resetRuntimeState() {
    mock_preferences::reset();
    mock_nvs::reset();
    storage.reset();
    StorageManager::resetMockSdLockState();
    profiles = V1ProfileManager();
    settings = SettingsManager(storage, profiles);
    resetDeferredSettingsBackupStateForTest();
    mockMillis = 1000;
    mockMicros = 1000000;
}

void makeCurrentV21Source(V1Settings& value) {
    value.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
    value.slot0_default.mode = V1_MODE_UNKNOWN;
    value.slot1_highway.mode = V1_MODE_UNKNOWN;
    value.slot2_comfort.mode = V1_MODE_UNKNOWN;
    value.slot0Volume = 0xFF;
    value.slot0MuteVolume = 0xFF;
    value.slot1Volume = 0xFF;
    value.slot1MuteVolume = 0xFF;
    value.slot2Volume = 0xFF;
    value.slot2MuteVolume = 0xFF;
    value.slot0DarkMode = false;
    value.slot1DarkMode = false;
    value.slot2DarkMode = false;
    value.slot0MuteToZero = false;
    value.slot1MuteToZero = false;
    value.slot2MuteToZero = false;
}

String activeNamespaceOrEmpty() {
    return mock_preferences::getString(SETTINGS_NS_META, "active", "");
}

String stagingNamespaceFor(const String& active) {
    return active == SETTINGS_NS_A ? String(SETTINGS_NS_B) : String(SETTINGS_NS_A);
}

void writeHealthySettingsCopy(const char* ns, uint8_t brightness, int version) {
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(ns, false));
    TEST_ASSERT_TRUE(prefs.clear());
    TEST_ASSERT_GREATER_THAN(0, prefs.putInt(kNvsSettingsVer, version));
    TEST_ASSERT_GREATER_THAN(0, prefs.putBool(kNvsProxyBle, false));
    TEST_ASSERT_GREATER_THAN(0, prefs.putString(kNvsProxyName, "Fixture"));
    TEST_ASSERT_GREATER_THAN(0, prefs.putUChar(kNvsBrightness, brightness));
    TEST_ASSERT_GREATER_THAN(0, prefs.putBool(kNvsAutoPush, false));
    TEST_ASSERT_GREATER_THAN(0, prefs.putInt(kNvsValid, version));
    prefs.end();
}

bool loadJsonFile(fs::FS& fs, const char* path, JsonDocument& doc) {
    File file = fs.open(path, FILE_READ);
    if (!file) {
        return false;
    }
    const DeserializationError err = deserializeJson(doc, file);
    file.close();
    return !err;
}

std::string readFileToString(fs::FS& fs, const char* path) {
    File file = fs.open(path, FILE_READ);
    if (!file) {
        return {};
    }

    std::string output;
    while (file.available()) {
        output.push_back(static_cast<char>(file.read()));
    }
    file.close();
    return output;
}

void writeFileFromString(fs::FS& fs, const char* path, const String& contents) {
    File file = fs.open(path, FILE_WRITE);
    TEST_ASSERT_TRUE(file);
    TEST_ASSERT_EQUAL_UINT(contents.length(), file.print(contents.c_str()));
    file.close();
}

void writeJsonFile(fs::FS& fs, const char* path, const JsonDocument& doc) {
    String serialized;
    serializeJson(doc, serialized);
    writeFileFromString(fs, path, serialized);
}

void assertSettingsEqual(const V1Settings& expected, const V1Settings& actual) {
#define ASSERT_BOOL_FIELD(field) TEST_ASSERT_EQUAL_MESSAGE(expected.field, actual.field, #field)
#define ASSERT_INT_FIELD(field)                                                                                        \
    TEST_ASSERT_EQUAL_INT_MESSAGE(static_cast<int>(expected.field), static_cast<int>(actual.field), #field)
#define ASSERT_UINT8_FIELD(field) TEST_ASSERT_EQUAL_UINT8_MESSAGE(expected.field, actual.field, #field)
#define ASSERT_INT8_FIELD(field) TEST_ASSERT_EQUAL_INT8_MESSAGE(expected.field, actual.field, #field)
#define ASSERT_UINT16_FIELD(field) TEST_ASSERT_EQUAL_UINT16_MESSAGE(expected.field, actual.field, #field)
#define ASSERT_UINT32_FIELD(field) TEST_ASSERT_EQUAL_UINT32_MESSAGE(expected.field, actual.field, #field)
#define ASSERT_STRING_FIELD(field)                                                                                     \
    TEST_ASSERT_EQUAL_STRING_MESSAGE(expected.field.c_str(), actual.field.c_str(), #field)

    ASSERT_STRING_FIELD(apSSID);
    ASSERT_STRING_FIELD(apPassword);
    ASSERT_BOOL_FIELD(wifiClientEnabled);
    for (size_t i = 0; i < kWifiStaSlotCount; ++i) {
        TEST_ASSERT_EQUAL_STRING_MESSAGE(expected.wifiStaSlots[i].ssid.c_str(), actual.wifiStaSlots[i].ssid.c_str(),
                                         "wifiStaSlots.ssid");
        TEST_ASSERT_EQUAL_STRING_MESSAGE(expected.wifiStaSlots[i].label.c_str(), actual.wifiStaSlots[i].label.c_str(),
                                         "wifiStaSlots.label");
        TEST_ASSERT_EQUAL_UINT8_MESSAGE(expected.wifiStaSlots[i].priority, actual.wifiStaSlots[i].priority,
                                        "wifiStaSlots.priority");
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(expected.wifiStaSlots[i].lastConnectedAtSec,
                                         actual.wifiStaSlots[i].lastConnectedAtSec, "wifiStaSlots.lastConnectedAtSec");
    }
    ASSERT_STRING_FIELD(wifiClientSSID);
    ASSERT_BOOL_FIELD(proxyBLE);
    ASSERT_STRING_FIELD(proxyName);
    ASSERT_STRING_FIELD(proxyDisplayLabel);
    ASSERT_UINT8_FIELD(brightness);
    ASSERT_UINT16_FIELD(colorBogey);
    ASSERT_UINT16_FIELD(colorFrequency);
    ASSERT_UINT16_FIELD(colorArrowFront);
    ASSERT_UINT16_FIELD(colorArrowSide);
    ASSERT_UINT16_FIELD(colorArrowRear);
    ASSERT_UINT16_FIELD(colorBandL);
    ASSERT_UINT16_FIELD(colorBandKa);
    ASSERT_UINT16_FIELD(colorBandK);
    ASSERT_UINT16_FIELD(colorBandX);
    ASSERT_UINT16_FIELD(colorBandPhoto);
    ASSERT_UINT16_FIELD(colorWiFiConnected);
    ASSERT_UINT16_FIELD(colorBleConnected);
    ASSERT_UINT16_FIELD(colorBleDisconnected);
    for (int i = 0; i < SIGNAL_BAR_COLOR_COUNT; ++i) {
        TEST_ASSERT_EQUAL_UINT16_MESSAGE(expected.colorBars[i], actual.colorBars[i], "colorBars");
    }
    ASSERT_UINT16_FIELD(colorMuted);
    ASSERT_UINT16_FIELD(colorPersisted);
    ASSERT_UINT16_FIELD(colorVolumeMain);
    ASSERT_UINT16_FIELD(colorVolumeMute);
    ASSERT_UINT16_FIELD(colorRssiV1);
    ASSERT_UINT16_FIELD(colorRssiProxy);
    ASSERT_UINT16_FIELD(colorObd);
    ASSERT_UINT16_FIELD(colorAlpConnected);
    ASSERT_UINT16_FIELD(colorAlpDli);
    ASSERT_UINT16_FIELD(colorAlpLidActive);
    ASSERT_UINT16_FIELD(colorAlpAlert);
    ASSERT_BOOL_FIELD(freqUseBandColor);
    ASSERT_BOOL_FIELD(hideWifiIcon);
    ASSERT_BOOL_FIELD(hideProfileIndicator);
    ASSERT_BOOL_FIELD(hideBatteryIcon);
    ASSERT_BOOL_FIELD(showBatteryPercent);
    ASSERT_BOOL_FIELD(hideBleIcon);
    ASSERT_BOOL_FIELD(hideVolumeIndicator);
    ASSERT_BOOL_FIELD(hideRssiIndicator);
    ASSERT_INT_FIELD(voiceAlertMode);
    ASSERT_BOOL_FIELD(voiceDirectionEnabled);
    ASSERT_BOOL_FIELD(announceBogeyCount);
    ASSERT_BOOL_FIELD(muteVoiceIfVolZero);
    ASSERT_UINT8_FIELD(voiceVolume);
    ASSERT_BOOL_FIELD(announceSecondaryAlerts);
    ASSERT_BOOL_FIELD(secondaryLaser);
    ASSERT_BOOL_FIELD(secondaryKa);
    ASSERT_BOOL_FIELD(secondaryK);
    ASSERT_BOOL_FIELD(secondaryX);
    ASSERT_BOOL_FIELD(alertVolumeFadeEnabled);
    ASSERT_UINT8_FIELD(alertVolumeFadeDelaySec);
    ASSERT_UINT8_FIELD(alertVolumeFadeVolume);
    ASSERT_BOOL_FIELD(speedMuteEnabled);
    ASSERT_UINT8_FIELD(speedMuteThresholdMph);
    ASSERT_UINT8_FIELD(speedMuteHysteresisMph);
    ASSERT_UINT8_FIELD(speedMuteVolume);
    ASSERT_BOOL_FIELD(speedMuteVoice);
    ASSERT_BOOL_FIELD(stealthEnabled);
    ASSERT_BOOL_FIELD(autoPushEnabled);
    ASSERT_INT_FIELD(activeSlot);
    ASSERT_STRING_FIELD(slot0Name);
    ASSERT_STRING_FIELD(slot1Name);
    ASSERT_STRING_FIELD(slot2Name);
    ASSERT_UINT16_FIELD(slot0Color);
    ASSERT_UINT16_FIELD(slot1Color);
    ASSERT_UINT16_FIELD(slot2Color);
    ASSERT_UINT8_FIELD(slot0Volume);
    ASSERT_UINT8_FIELD(slot1Volume);
    ASSERT_UINT8_FIELD(slot2Volume);
    ASSERT_UINT8_FIELD(slot0MuteVolume);
    ASSERT_UINT8_FIELD(slot1MuteVolume);
    ASSERT_UINT8_FIELD(slot2MuteVolume);
    ASSERT_BOOL_FIELD(slot0DarkMode);
    ASSERT_BOOL_FIELD(slot1DarkMode);
    ASSERT_BOOL_FIELD(slot2DarkMode);
    ASSERT_BOOL_FIELD(slot0MuteToZero);
    ASSERT_BOOL_FIELD(slot1MuteToZero);
    ASSERT_BOOL_FIELD(slot2MuteToZero);
    ASSERT_UINT8_FIELD(slot0AlertPersist);
    ASSERT_UINT8_FIELD(slot1AlertPersist);
    ASSERT_UINT8_FIELD(slot2AlertPersist);
    ASSERT_BOOL_FIELD(slot0PriorityArrow);
    ASSERT_BOOL_FIELD(slot1PriorityArrow);
    ASSERT_BOOL_FIELD(slot2PriorityArrow);
    TEST_ASSERT_EQUAL_STRING_MESSAGE(expected.slot0_default.profileName.c_str(),
                                     actual.slot0_default.profileName.c_str(), "slot0_default.profileName");
    TEST_ASSERT_EQUAL_INT_MESSAGE(expected.slot0_default.mode, actual.slot0_default.mode, "slot0_default.mode");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(expected.slot1_highway.profileName.c_str(),
                                     actual.slot1_highway.profileName.c_str(), "slot1_highway.profileName");
    TEST_ASSERT_EQUAL_INT_MESSAGE(expected.slot1_highway.mode, actual.slot1_highway.mode, "slot1_highway.mode");
    TEST_ASSERT_EQUAL_STRING_MESSAGE(expected.slot2_comfort.profileName.c_str(),
                                     actual.slot2_comfort.profileName.c_str(), "slot2_comfort.profileName");
    TEST_ASSERT_EQUAL_INT_MESSAGE(expected.slot2_comfort.mode, actual.slot2_comfort.mode, "slot2_comfort.mode");
    ASSERT_STRING_FIELD(lastV1Address);
    ASSERT_UINT8_FIELD(autoPowerOffMinutes);
    ASSERT_UINT8_FIELD(apTimeoutMinutes);
    ASSERT_BOOL_FIELD(obdEnabled);
    ASSERT_STRING_FIELD(obdSavedAddress);
    ASSERT_STRING_FIELD(obdSavedName);
    ASSERT_UINT8_FIELD(obdSavedAddrType);
    ASSERT_INT8_FIELD(obdMinRssi);
    ASSERT_UINT32_FIELD(obdScanWindowMs);
    ASSERT_UINT32_FIELD(obdRetryIntervalMs);
    ASSERT_UINT32_FIELD(proxyOpenWindowMs);
    ASSERT_UINT32_FIELD(v1SettleQuietMs);
    ASSERT_UINT32_FIELD(v1SettleFallbackMs);
    ASSERT_UINT32_FIELD(cycleTeardownAckTimeoutMs);
    ASSERT_BOOL_FIELD(alpEnabled);
    ASSERT_UINT8_FIELD(alpAlertPersistSec);
    ASSERT_BOOL_FIELD(alpDisableV1LaserOnPush);
    ASSERT_BOOL_FIELD(gpsEnabled);
    ASSERT_UINT32_FIELD(gpsBaud);

#undef ASSERT_BOOL_FIELD
#undef ASSERT_INT_FIELD
#undef ASSERT_UINT8_FIELD
#undef ASSERT_INT8_FIELD
#undef ASSERT_UINT16_FIELD
#undef ASSERT_UINT32_FIELD
#undef ASSERT_STRING_FIELD
}

}  // namespace

void setUp() {
    g_tempRoot = nextTempRoot();
    std::filesystem::remove_all(g_tempRoot);
    std::filesystem::create_directories(g_tempRoot);
    resetRuntimeState();
    fs::mock_reset_fs_write_budget();
    fs::mock_reset_fs_rename_state();
    fs::mock_reset_fs_open_state();
    fs::mock_reset_fs_remove_state();
    mock_reset_heap_caps();
    g_mock_heap_caps_free_observer = nullptr;
}

void tearDown() {
    g_mock_heap_caps_free_observer = nullptr;
    mock_reset_heap_caps();
    std::filesystem::remove_all(g_tempRoot);
}

void test_fresh_nvs_load_matches_authoritative_constructor_defaults() {
    const V1Settings expected;
    SettingsManager manager(storage, profiles);

    manager.load();

    assertSettingsEqual(expected, manager.get());
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::missingStringReadCount(kNvsWifiClientSsid));
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::missingStringReadCount(kNvsLastV1Address));

    TEST_ASSERT_EQUAL_STRING("", manager.loadLastV1AddressFallback().c_str());
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::missingStringReadCount(kNvsLastConnectedV1Address));
}

void test_maintenance_ap_waits_for_checked_settings_and_recovers_owner_credentials() {
    fs::FS internal(g_tempRoot);
    storage.setFilesystem(&internal, false);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager source(storage, profiles);
    source.mutableSettings().apSSID = "Owner";
    source.mutableSettings().apPassword = "owner-fixture";
    TEST_ASSERT_TRUE(source.save());
    const String active = activeNamespaceOrEmpty();

    SettingsManager boot(storage, profiles);
    TEST_ASSERT_FALSE(boot.maintenanceApSettingsReady());
    mock_nvs::set_read_result(active.c_str(), kNvsApPassword, ESP_FAIL, mock_nvs::ReadStage::StringValue);
    boot.begin();
    TEST_ASSERT_FALSE(boot.maintenanceApSettingsReady());
    boot.serviceDeferredPersist(2000);
    TEST_ASSERT_FALSE(boot.maintenanceApSettingsReady());
    mock_nvs::set_read_result(active.c_str(), kNvsApPassword, ESP_OK, mock_nvs::ReadStage::StringValue);
    boot.serviceDeferredPersist(5000);
    TEST_ASSERT_TRUE(boot.maintenanceApSettingsReady());
    TEST_ASSERT_EQUAL_STRING("Owner", boot.get().apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("owner-fixture", boot.get().apPassword.c_str());
}

void test_maintenance_ap_preserves_confirmed_first_setup_across_cardless_reboots() {
    fs::FS internal(g_tempRoot);
    storage.setFilesystem(&internal, false);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager fresh(storage, profiles);
    fresh.begin();
    TEST_ASSERT_TRUE(fresh.maintenanceApSettingsReady());
    TEST_ASSERT_EQUAL_STRING("V1-Simple", fresh.get().apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("setupv1simple", fresh.get().apPassword.c_str());
    TEST_ASSERT_TRUE(fresh.save());

    SettingsManager reboot(storage, profiles);
    reboot.begin();
    TEST_ASSERT_TRUE(reboot.maintenanceApSettingsReady());
    TEST_ASSERT_TRUE(reboot.recoveryStatus().restorePending);
}

void test_maintenance_ap_defers_existing_provisional_flash_until_authoritative_card_is_mounted() {
    fs::FS card(g_tempRoot / "card");
    fs::FS internal(g_tempRoot / "internal");
    storage.setFilesystem(&card, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.mutableSettings().apSSID = "Owner";
    source.mutableSettings().apPassword = "restored-fixture";
    TEST_ASSERT_TRUE(source.save());
    mock_preferences::reset();
    storage.reset();
    profiles = V1ProfileManager();

    SettingsManager placeholder(storage, profiles);
    placeholder.begin();
    TEST_ASSERT_FALSE(placeholder.maintenanceApSettingsReady());
    TEST_ASSERT_TRUE(placeholder.save());

    storage.setFilesystem(&internal, false);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager boot(storage, profiles);
    boot.begin();
    TEST_ASSERT_FALSE(boot.maintenanceApSettingsReady());
    storage.setFilesystem(&card, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    const auto backup = g_tempRoot / "card" / (SETTINGS_BACKUP_PATH + 1);
    fs::mock_fail_read_opens_for_full_path(backup.c_str());
    TEST_ASSERT_FALSE(boot.checkAndRestoreFromSD());
    TEST_ASSERT_FALSE(boot.maintenanceApSettingsReady());
    fs::mock_reset_fs_open_state();
    boot.serviceDeferredPersist(5000);
    TEST_ASSERT_TRUE(boot.maintenanceApSettingsReady());
    TEST_ASSERT_EQUAL_STRING("Owner", boot.get().apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("restored-fixture", boot.get().apPassword.c_str());
}

void test_maintenance_ap_rejects_corrupt_or_missing_installed_credentials_and_reads_legacy() {
    fs::FS internal(g_tempRoot);
    storage.setFilesystem(&internal, false);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 78, 1);
    Preferences writer;
    TEST_ASSERT_TRUE(writer.begin(SETTINGS_NS_LEGACY, false));
    TEST_ASSERT_GREATER_THAN(0, writer.putString(kNvsApSsid, "Legacy"));
    for (const char* stored : {"", "short", "legacy-plaintext", "hex:19fg", "hex:01", "hex:"}) {
        const bool legacyPlaintext = std::strcmp(stored, "legacy-plaintext") == 0;
        if (*stored) writer.putString(kNvsApPassword, stored);
        writer.putInt(kNvsSettingsVer, legacyPlaintext ? 1 : 2);
        SettingsManager boot(storage, profiles);
        boot.begin();
        TEST_ASSERT_EQUAL(legacyPlaintext, boot.maintenanceApSettingsReady());
        if (legacyPlaintext) TEST_ASSERT_EQUAL_STRING(stored, boot.get().apPassword.c_str());
    }
    writer.putString(kNvsApPassword, xorObfuscate("legacy-raw"));
    SettingsManager legacy(storage, profiles);
    legacy.begin();
    TEST_ASSERT_TRUE(legacy.maintenanceApSettingsReady());
    TEST_ASSERT_EQUAL_STRING("legacy-raw", legacy.get().apPassword.c_str());
    writer.end();
}

void test_settings_discovery_quietly_skips_not_found_candidates_without_changing_selection() {
    writeHealthySettingsCopy(SETTINGS_NS_A, 73, SETTINGS_VERSION);
    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, SETTINGS_NS_A));
    meta.end();
    mock_nvs::set_namespace_open_result(SETTINGS_NS_B, ESP_ERR_NVS_NOT_FOUND);
    mock_nvs::set_namespace_open_result(SETTINGS_NS_LEGACY, ESP_ERR_NVS_NOT_FOUND);
    const size_t probeErrorsBefore = g_settingsNvsProbeErrorCountForTest;

    SettingsManager manager(storage, profiles);
    manager.load();

    TEST_ASSERT_EQUAL_UINT8(73, manager.get().brightness);
    TEST_ASSERT_EQUAL_STRING(SETTINGS_NS_A, activeNamespaceOrEmpty().c_str());
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::readOnlyBeginCount(SETTINGS_NS_B));
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::readOnlyBeginCount(SETTINGS_NS_LEGACY));
    TEST_ASSERT_EQUAL_UINT(probeErrorsBefore, g_settingsNvsProbeErrorCountForTest);
}

void test_settings_discovery_quietly_skips_not_found_optional_proxy_name() {
    writeHealthySettingsCopy(SETTINGS_NS_A, 73, SETTINGS_VERSION);
    Preferences active;
    TEST_ASSERT_TRUE(active.begin(SETTINGS_NS_A, false));
    TEST_ASSERT_TRUE(active.remove(kNvsProxyName));
    active.end();
    mock_nvs::set_string_probe_result(
        SETTINGS_NS_A, kNvsProxyName, ESP_ERR_NVS_NOT_FOUND);
    const size_t probeErrorsBefore = g_settingsNvsProbeErrorCountForTest;

    TEST_ASSERT_GREATER_THAN(1000, namespaceHealthScore(SETTINGS_NS_A));
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::stringReadCount(kNvsProxyName));
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::missingStringReadCount(kNvsProxyName));
    TEST_ASSERT_EQUAL_UINT(probeErrorsBefore, g_settingsNvsProbeErrorCountForTest);
}

void test_settings_discovery_quietly_skips_not_found_meta_selector() {
    writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 81, SETTINGS_VERSION);
    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_TRUE(meta.clear());
    meta.end();
    mock_nvs::set_namespace_open_result(SETTINGS_NS_A, ESP_ERR_NVS_NOT_FOUND);
    mock_nvs::set_namespace_open_result(SETTINGS_NS_B, ESP_ERR_NVS_NOT_FOUND);
    mock_nvs::set_string_probe_result(
        SETTINGS_NS_META, kNvsMetaActive, ESP_ERR_NVS_NOT_FOUND);
    const size_t probeErrorsBefore = g_settingsNvsProbeErrorCountForTest;

    SettingsManager manager(storage, profiles);
    const SettingsManager::NvsDiagnostic diagnostic = manager.getNvsDiagnostic();
    TEST_ASSERT_EQUAL_STRING(SETTINGS_NS_LEGACY, diagnostic.activeNamespace.c_str());
    TEST_ASSERT_TRUE(diagnostic.healthy);
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::stringReadCount(kNvsMetaActive));
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::missingStringReadCount(kNvsMetaActive));
    TEST_ASSERT_EQUAL_UINT(probeErrorsBefore, g_settingsNvsProbeErrorCountForTest);
}

void test_settings_discovery_reports_transient_namespace_probe_error_and_preserves_value() {
    writeHealthySettingsCopy(SETTINGS_NS_A, 67, SETTINGS_VERSION);
    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, SETTINGS_NS_A));
    meta.end();
    mock_nvs::set_namespace_open_result(SETTINGS_NS_B, ESP_ERR_NVS_NOT_FOUND);
    mock_nvs::set_namespace_open_result(SETTINGS_NS_LEGACY, ESP_ERR_NVS_NOT_FOUND);
    mock_nvs::set_next_namespace_open_result(SETTINGS_NS_A, -77);
    const size_t probeErrorsBefore = g_settingsNvsProbeErrorCountForTest;

    SettingsManager manager(storage, profiles);
    manager.load();

    TEST_ASSERT_EQUAL_UINT8(V1Settings{}.brightness, manager.get().brightness);
    TEST_ASSERT_EQUAL_STRING(SETTINGS_NS_A, activeNamespaceOrEmpty().c_str());
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::readOnlyBeginCount(SETTINGS_NS_A));
    TEST_ASSERT_EQUAL_UINT(probeErrorsBefore + 1u, g_settingsNvsProbeErrorCountForTest);
    // An explicit mutation retries loading before it snapshots any defaults.
    TEST_ASSERT_TRUE(manager.setStealthEnabled(true).success);
    TEST_ASSERT_EQUAL_UINT8(67, manager.get().brightness);
}

void test_settings_discovery_reports_persistent_namespace_open_failure() {
    mock_nvs::set_namespace_open_result(SETTINGS_NS_B, -78);
    mock_preferences::set_fail_begin_for_namespace(SETTINGS_NS_B);
    const size_t probeErrorsBefore = g_settingsNvsProbeErrorCountForTest;

    TEST_ASSERT_EQUAL_INT(-1, namespaceHealthScore(SETTINGS_NS_B));
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::readOnlyBeginCount(SETTINGS_NS_B));
    TEST_ASSERT_EQUAL_UINT(probeErrorsBefore + 1u, g_settingsNvsProbeErrorCountForTest);
}

void test_settings_discovery_defers_on_string_probe_error() {
    writeHealthySettingsCopy(SETTINGS_NS_A, 59, SETTINGS_VERSION);
    mock_nvs::set_next_string_probe_result(SETTINGS_NS_A, kNvsProxyName, -79);
    const size_t probeErrorsBefore = g_settingsNvsProbeErrorCountForTest;

    TEST_ASSERT_EQUAL_INT(-1, namespaceHealthScore(SETTINGS_NS_A));
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::stringReadCount(kNvsProxyName));
    TEST_ASSERT_EQUAL_UINT(probeErrorsBefore + 1u, g_settingsNvsProbeErrorCountForTest);
}

void exercise_unavailable_newest_settings_copy(bool withSd, bool probeFailure) {
    fs::FS filesystem(g_tempRoot);
    if (withSd) {
        storage.setFilesystem(&filesystem, true);
        TEST_ASSERT_TRUE(profiles.begin(storage));
        makeCurrentV21Source(settings.mutableSettings());
    }
    DisplaySettingsUpdate update;
    update.hasBrightness = true;
    update.brightness = 40;
    TEST_ASSERT_TRUE(settings.applyDisplaySettingsUpdate(update).success);
    update.brightness = 80;
    TEST_ASSERT_TRUE(settings.applyDisplaySettingsUpdate(update).success);
    const String newest = activeNamespaceOrEmpty();
    const auto nvsBefore = mock_preferences::store();
    if (withSd) {
        JsonDocument backup;
        TEST_ASSERT_TRUE(loadJsonFile(filesystem, SETTINGS_BACKUP_PATH, backup));
        TEST_ASSERT_EQUAL_UINT8(80, backup["brightness"].as<uint8_t>());
    }

    storage.reset();
    profiles = V1ProfileManager();
    if (probeFailure) mock_nvs::set_namespace_open_result(newest.c_str(), -77);
    else mock_preferences::set_fail_begin_for_namespace(newest.c_str());
    SettingsManager boot(storage, profiles);
    boot.begin();
    TEST_ASSERT_EQUAL_STRING(newest.c_str(), activeNamespaceOrEmpty().c_str());
    TEST_ASSERT_EQUAL_UINT8(V1Settings{}.brightness, boot.get().brightness);
    if (withSd) {
        storage.setFilesystem(&filesystem, true);
        TEST_ASSERT_TRUE(profiles.begin(storage));
    }
    TEST_ASSERT_FALSE(boot.checkAndRestoreFromSD());
    TEST_ASSERT_FALSE(boot.save());
    TEST_ASSERT_FALSE(boot.saveDeferredBackup());
    TEST_ASSERT_FALSE(boot.backupToSD());
    TEST_ASSERT_FALSE(boot.setStealthEnabled(true).success);
    TEST_ASSERT_FALSE(boot.applyDisplaySettingsUpdate(update, SettingsPersistMode::Deferred).success);
    TEST_ASSERT_FALSE(boot.deferredPersistPending());
    boot.serviceDeferredPersist(1000);
    boot.serviceDeferredBackup(1000);
    if (withSd) {
        JsonDocument backup;
        TEST_ASSERT_TRUE(loadJsonFile(filesystem, SETTINGS_BACKUP_PATH, backup));
        TEST_ASSERT_EQUAL_UINT8(80, backup["brightness"].as<uint8_t>());
    }
    // Neither failed discovery nor a blocked save may rotate either A/B copy.
    for (const char* ns : {SETTINGS_NS_A, SETTINGS_NS_B}) {
        const auto& before = nvsBefore.at(ns);
        const auto& after = mock_preferences::store().at(ns);
        TEST_ASSERT_EQUAL_UINT(before.size(), after.size());
        for (const auto& entry : before) {
            TEST_ASSERT_EQUAL_INT(entry.second.type, after.at(entry.first).type);
            TEST_ASSERT_TRUE(entry.second.value == after.at(entry.first).value);
        }
    }

    mock_nvs::reset();
    mock_preferences::set_fail_begin_for_namespace(nullptr);
    if (withSd) {
        // Resume through the actual post-mount boot sequence.
        boot.checkAndRestoreFromSD();
        boot.migrateAutoPushProfilesToV2();
        boot.validateProfileReferences(profiles);
        TEST_ASSERT_EQUAL_UINT8(80, boot.get().brightness);
        JsonDocument backup;
        TEST_ASSERT_TRUE(loadJsonFile(filesystem, SETTINGS_BACKUP_PATH, backup));
        TEST_ASSERT_EQUAL_UINT8(80, backup["brightness"].as<uint8_t>());
    }
    TEST_ASSERT_TRUE(boot.setStealthEnabled(true).success);
    TEST_ASSERT_EQUAL_UINT8(80, boot.get().brightness);
    SettingsManager reboot(storage, profiles);
    reboot.begin();
    TEST_ASSERT_EQUAL_UINT8(80, reboot.get().brightness);
    TEST_ASSERT_TRUE(reboot.get().stealthEnabled);
}

void test_unavailable_newest_nvs_copy_blocks_writes_then_reloads_before_mutation() {
    exercise_unavailable_newest_settings_copy(false, false);
}
void test_unavailable_newest_nvs_copy_preserves_sd_backup_then_resumes_boot() {
    exercise_unavailable_newest_settings_copy(true, false);
}
void test_unavailable_newest_nvs_probe_preserves_sd_backup_then_resumes_boot() {
    exercise_unavailable_newest_settings_copy(true, true);
}

void test_pending_nvs_load_recovers_from_runtime_service_without_user_mutation() {
    settings.mutableSettings().brightness = 80;
    TEST_ASSERT_TRUE(settings.save());
    const String newest = activeNamespaceOrEmpty();
    mock_preferences::set_fail_begin_for_namespace(newest.c_str());
    SettingsManager boot(storage, profiles);
    boot.begin();
    boot.serviceDeferredPersist(1000);
    mock_preferences::set_fail_begin_for_namespace(nullptr);
    boot.serviceDeferredPersist(1500);
    TEST_ASSERT_EQUAL_UINT8(V1Settings{}.brightness, boot.get().brightness);
    boot.serviceDeferredPersist(2000);
    TEST_ASSERT_EQUAL_UINT8(80, boot.get().brightness);
    TEST_ASSERT_TRUE(boot.setStealthEnabled(true).success);
    SettingsManager reboot(storage, profiles);
    reboot.load();
    TEST_ASSERT_EQUAL_UINT8(80, reboot.get().brightness);
}

void test_runtime_discovery_failure_preserves_already_validated_deferred_edit() {
    settings.mutableSettings().brightness = 40;
    TEST_ASSERT_TRUE(settings.save());
    SettingsManager manager(storage, profiles);
    manager.begin();
    DisplaySettingsUpdate update;
    update.hasBrightness = true;
    update.brightness = 80;
    TEST_ASSERT_TRUE(manager.applyDisplaySettingsUpdate(update, SettingsPersistMode::Deferred).success);
    const String active = activeNamespaceOrEmpty();
    mock_preferences::set_fail_begin_for_namespace(active.c_str());
    TEST_ASSERT_FALSE(manager.checkAndRestoreFromSD());
    manager.serviceDeferredPersist(2000);
    TEST_ASSERT_TRUE(manager.deferredPersistPending());
    TEST_ASSERT_EQUAL_UINT8(80, manager.get().brightness);
    mock_preferences::set_fail_begin_for_namespace(nullptr);
    manager.serviceDeferredPersist(3000);
    TEST_ASSERT_FALSE(manager.deferredPersistPending());
    SettingsManager reboot(storage, profiles);
    reboot.load();
    TEST_ASSERT_EQUAL_UINT8(80, reboot.get().brightness);
}

void test_proven_missing_nvs_allows_first_boot_initialization() {
    mock_preferences::set_require_existing_namespace_for_read(true);
    for (const char* ns : {SETTINGS_NS_A, SETTINGS_NS_B, SETTINGS_NS_LEGACY}) {
        mock_nvs::set_namespace_open_result(ns, ESP_ERR_NVS_NOT_FOUND);
    }
    SettingsManager boot(storage, profiles);
    boot.begin();
    assertSettingsEqual(V1Settings{}, boot.get());
    TEST_ASSERT_TRUE(boot.setStealthEnabled(true).success);
    mock_nvs::reset();
    mock_preferences::set_require_existing_namespace_for_read(false);
    SettingsManager reboot(storage, profiles);
    reboot.load();
    TEST_ASSERT_TRUE(reboot.get().stealthEnabled);
}

void test_clearing_absent_wifi_slot_secrets_is_idempotent() {
    clearWifiStaSlotPasswordsForRestore(storage, false);
    for (size_t i = 0; i < kWifiStaSlotCount; ++i) {
        TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::missingRemoveCount(kNvsWifiStaSlotPassword[i]));
    }
    TEST_ASSERT_EQUAL_UINT(0u, mock_preferences::missingRemoveCount(kNvsWifiPassword));
}

void test_configured_wifi_slot_missing_priority_uses_slot_index() {
    Preferences active;
    TEST_ASSERT_TRUE(active.begin(SETTINGS_NS_A, false));
    TEST_ASSERT_TRUE(active.clear());
    TEST_ASSERT_GREATER_THAN(0, active.putInt(kNvsValid, SETTINGS_VERSION));
    TEST_ASSERT_GREATER_THAN(0, active.putInt(kNvsSettingsVer, SETTINGS_VERSION));
    TEST_ASSERT_GREATER_THAN(0, active.putString(kNvsWifiStaSlotSsid[2], "PhoneHotspot"));
    TEST_ASSERT_FALSE(active.isKey(kNvsWifiStaSlotPriority[2]));
    active.end();

    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, SETTINGS_NS_A));
    meta.end();

    SettingsManager manager(storage, profiles);
    manager.load();

    TEST_ASSERT_EQUAL_STRING("PhoneHotspot", manager.get().wifiStaSlots[2].ssid.c_str());
    TEST_ASSERT_EQUAL_UINT8(2, manager.get().wifiStaSlots[2].priority);
    TEST_ASSERT_EQUAL_INT(2, manager.get().primaryWifiStaSlotIndex());
}

void test_absent_auto_push_key_uses_authoritative_default() {
    Preferences active;
    TEST_ASSERT_TRUE(active.begin(SETTINGS_NS_A, false));
    TEST_ASSERT_TRUE(active.clear());
    TEST_ASSERT_GREATER_THAN(0, active.putInt(kNvsValid, SETTINGS_VERSION));
    TEST_ASSERT_GREATER_THAN(0, active.putInt(kNvsSettingsVer, SETTINGS_VERSION));
    TEST_ASSERT_FALSE(active.isKey(kNvsAutoPush));
    active.end();

    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, SETTINGS_NS_A));
    meta.end();

    SettingsManager manager(storage, profiles);
    manager.load();

    TEST_ASSERT_EQUAL(kDefaultAutoPushEnabled, manager.get().autoPushEnabled);

    const SettingsManager::NvsDiagnostic diag = manager.getNvsDiagnostic();
    TEST_ASSERT_EQUAL_STRING(SETTINGS_NS_A, diag.activeNamespace.c_str());
    TEST_ASSERT_EQUAL(kDefaultAutoPushEnabled, diag.nvsAutoPush);
    TEST_ASSERT_TRUE(diag.healthy);
}

void test_wifi_client_enabled_setter_updates_enabled_state() {
    SettingsManager manager(storage, profiles);

    manager.setWifiClientEnabled(true);
    TEST_ASSERT_TRUE(manager.get().wifiClientEnabled);

    manager.setWifiClientEnabled(false);
    TEST_ASSERT_FALSE(manager.get().wifiClientEnabled);
}

void test_legacy_wifi_icon_backup_maps_to_active_wifi_color() {
    SettingsManager manager(storage, profiles);

    JsonDocument legacyDoc;
    legacyDoc["colorWiFiIcon"] = 0xBCDE;
    TEST_ASSERT_TRUE(manager.applyBackupDocument(legacyDoc, false).success);
    TEST_ASSERT_EQUAL_HEX16(0xBCDE, manager.get().colorWiFiConnected);

    JsonDocument authoritativeDoc;
    authoritativeDoc["colorWiFiIcon"] = 0x1111;
    authoritativeDoc["colorWiFiConnected"] = 0x2222;
    TEST_ASSERT_TRUE(manager.applyBackupDocument(authoritativeDoc, false).success);
    TEST_ASSERT_EQUAL_HEX16(0x2222, manager.get().colorWiFiConnected);
}

void test_password_obfuscation_round_trip_uses_production_encoding() {
    const String plainText = "unit-test-password";
    const String encoded = encodeObfuscatedForStorage(plainText);

    TEST_ASSERT_TRUE(encoded.startsWith(OBFUSCATION_HEX_PREFIX));
    TEST_ASSERT_TRUE(encoded != plainText);
    TEST_ASSERT_EQUAL_STRING(plainText.c_str(), decodeObfuscatedFromStorage(encoded).c_str());
}

void test_load_migrates_legacy_one_sided_slot_volume_to_no_change() {
    Preferences active;
    TEST_ASSERT_TRUE(active.begin(SETTINGS_NS_A, false));
    TEST_ASSERT_TRUE(active.clear());
    TEST_ASSERT_GREATER_THAN(0, active.putInt(kNvsValid, SETTINGS_VERSION));
    TEST_ASSERT_GREATER_THAN(0, active.putInt(kNvsSettingsVer, SETTINGS_VERSION));
    TEST_ASSERT_GREATER_THAN(0, active.putUChar(kNvsSlot0Volume, 7));
    TEST_ASSERT_GREATER_THAN(0, active.putUChar(kNvsSlot0MuteVolume, 0xFF));
    TEST_ASSERT_GREATER_THAN(0, active.putUChar(kNvsSlot1Volume, 6));
    TEST_ASSERT_GREATER_THAN(0, active.putUChar(kNvsSlot1MuteVolume, 2));
    active.end();

    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, SETTINGS_NS_A));
    meta.end();

    SettingsManager manager(storage, profiles);
    manager.load();

    TEST_ASSERT_EQUAL_UINT8(0xFF, manager.get().slot0Volume);
    TEST_ASSERT_EQUAL_UINT8(0xFF, manager.get().slot0MuteVolume);
    TEST_ASSERT_EQUAL_UINT8(6, manager.get().slot1Volume);
    TEST_ASSERT_EQUAL_UINT8(2, manager.get().slot1MuteVolume);
}

void test_save_load_and_backup_round_trip_current_shape_fields() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager original(storage, profiles);
    V1Settings& settings = original.mutableSettings();
    settings.apSSID = "RoadRig";
    settings.apPassword = "unit-test-pass";
    settings.wifiClientEnabled = true;
    settings.wifiClientSSID = "GarageNet";
    settings.proxyBLE = false;
    settings.proxyName = "Proxy-Rig";
    settings.brightness = 123;
    settings.colorBogey = 0x1234;
    settings.colorObd = 0x6789;
    const uint16_t signalBarColors[6] = {0x1001, 0x2002, 0x3003, 0x4004, 0x5005, 0x6006};
    for (int i = 0; i < 6; ++i) {
        settings.colorBars[i] = signalBarColors[i];
    }
    settings.hideWifiIcon = true;
    settings.alertVolumeFadeEnabled = true;
    settings.alertVolumeFadeDelaySec = 4;
    settings.alertVolumeFadeVolume = 2;
    settings.autoPushEnabled = true;
    settings.activeSlot = 2;
    settings.slot0Name = "DEFAULT";
    settings.slot1Name = "HIGHWAY";
    settings.slot2Name = "QUIET";
    settings.slot0Color = 0x1111;
    settings.slot1Color = 0x2222;
    settings.slot2Color = 0x3333;
    settings.slot0Volume = 4;
    settings.slot0MuteVolume = 1;
    settings.slot1Volume = 6;
    settings.slot1MuteVolume = 2;
    settings.slot2DarkMode = true;
    settings.slot0MuteToZero = true;
    settings.slot1AlertPersist = 5;
    settings.slot2PriorityArrow = true;
    settings.slot0_default = AutoPushSlot("City", V1_MODE_LOGIC);
    settings.slot1_highway = AutoPushSlot("Highway", V1_MODE_ALL_BOGEYS);
    settings.slot2_comfort = AutoPushSlot("Quiet", V1_MODE_ADVANCED_LOGIC);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("City")).success);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Highway")).success);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Quiet")).success);
    settings.lastV1Address = "AA:BB:CC:DD:EE:FF";
    settings.autoPowerOffMinutes = 7;
    settings.apTimeoutMinutes = 15;
    settings.obdEnabled = true;
    settings.obdSavedAddress = "11:22:33:44:55:66";
    settings.obdSavedName = "Truck Adapter";
    settings.obdMinRssi = -65;
    settings.obdScanWindowMs = 18000;
    settings.obdRetryIntervalMs = 90000;
    settings.proxyOpenWindowMs = 45000;
    settings.v1SettleQuietMs = 700;
    settings.v1SettleFallbackMs = 2200;
    settings.cycleTeardownAckTimeoutMs = 150;
    settings.alpEnabled = true;
    settings.alpAlertPersistSec = 4;
    settings.alpDisableV1LaserOnPush = false;
    makeCurrentV21Source(settings);

    original.save();

    TEST_ASSERT_EQUAL_UINT32(2u, original.backupRevision());

    const String activeNs = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(activeNs.length() > 0);
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(activeNs.c_str(), "apSSID"));
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(activeNs.c_str(), "enableWifi"));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(activeNs.c_str(), "volFadeEn"));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(activeNs.c_str(), "obdMinRssi"));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(activeNs.c_str(), "obdName"));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(activeNs.c_str(), "alpNoV1Laser"));
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(activeNs.c_str(), "obdVin11"));
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(activeNs.c_str(), "obdEotPid"));
    TEST_ASSERT_TRUE(
        mock_preferences::getString(activeNs.c_str(), "apPassword", "").startsWith(OBFUSCATION_HEX_PREFIX));

    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    const V1Settings& loaded = reloaded.get();

    TEST_ASSERT_EQUAL_STRING("RoadRig", loaded.apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("unit-test-pass", loaded.apPassword.c_str());
    TEST_ASSERT_TRUE(loaded.wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("GarageNet", loaded.wifiClientSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("GarageNet", loaded.wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Saved", loaded.wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_UINT8(0, loaded.wifiStaSlots[0].priority);
    TEST_ASSERT_FALSE(loaded.proxyBLE);
    TEST_ASSERT_EQUAL_STRING("Proxy-Rig", loaded.proxyName.c_str());
    TEST_ASSERT_EQUAL_UINT8(123, loaded.brightness);
    TEST_ASSERT_EQUAL_HEX16(0x1234, loaded.colorBogey);
    TEST_ASSERT_EQUAL_HEX16(0x6789, loaded.colorObd);
    for (int i = 0; i < 6; ++i) {
        TEST_ASSERT_EQUAL_HEX16(signalBarColors[i], loaded.colorBars[i]);
    }
    TEST_ASSERT_TRUE(loaded.hideWifiIcon);
    TEST_ASSERT_TRUE(loaded.alertVolumeFadeEnabled);
    TEST_ASSERT_EQUAL_UINT8(4, loaded.alertVolumeFadeDelaySec);
    TEST_ASSERT_EQUAL_UINT8(2, loaded.alertVolumeFadeVolume);
    TEST_ASSERT_TRUE(loaded.autoPushEnabled);
    TEST_ASSERT_EQUAL_INT(2, loaded.activeSlot);
    TEST_ASSERT_EQUAL_STRING("QUIET", loaded.slot2Name.c_str());
    TEST_ASSERT_EQUAL_HEX16(0x1111, loaded.slot0Color);
    TEST_ASSERT_EQUAL_HEX16(0x2222, loaded.slot1Color);
    TEST_ASSERT_EQUAL_HEX16(0x3333, loaded.slot2Color);
    TEST_ASSERT_EQUAL_UINT8(0xFF, loaded.slot0Volume);
    TEST_ASSERT_EQUAL_UINT8(0xFF, loaded.slot0MuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0xFF, loaded.slot1Volume);
    TEST_ASSERT_EQUAL_UINT8(0xFF, loaded.slot1MuteVolume);
    TEST_ASSERT_FALSE(loaded.slot2DarkMode);
    TEST_ASSERT_FALSE(loaded.slot0MuteToZero);
    TEST_ASSERT_EQUAL_UINT8(5, loaded.slot1AlertPersist);
    TEST_ASSERT_TRUE(loaded.slot2PriorityArrow);
    TEST_ASSERT_EQUAL_STRING("City", loaded.slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_INT(V1_MODE_UNKNOWN, loaded.slot0_default.mode);
    TEST_ASSERT_EQUAL_STRING("Quiet", loaded.slot2_comfort.profileName.c_str());
    TEST_ASSERT_EQUAL_INT(V1_MODE_UNKNOWN, loaded.slot2_comfort.mode);
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", loaded.lastV1Address.c_str());
    TEST_ASSERT_EQUAL_UINT8(7, loaded.autoPowerOffMinutes);
    TEST_ASSERT_EQUAL_UINT8(15, loaded.apTimeoutMinutes);
    TEST_ASSERT_TRUE(loaded.obdEnabled);
    TEST_ASSERT_EQUAL_STRING("11:22:33:44:55:66", loaded.obdSavedAddress.c_str());
    TEST_ASSERT_EQUAL_STRING("Truck Adapter", loaded.obdSavedName.c_str());
    TEST_ASSERT_EQUAL_INT8(-65, loaded.obdMinRssi);
    TEST_ASSERT_EQUAL_UINT32(18000u, loaded.obdScanWindowMs);
    TEST_ASSERT_EQUAL_UINT32(90000u, loaded.obdRetryIntervalMs);
    TEST_ASSERT_EQUAL_UINT32(45000u, loaded.proxyOpenWindowMs);
    TEST_ASSERT_EQUAL_UINT32(700u, loaded.v1SettleQuietMs);
    TEST_ASSERT_EQUAL_UINT32(2200u, loaded.v1SettleFallbackMs);
    TEST_ASSERT_EQUAL_UINT32(150u, loaded.cycleTeardownAckTimeoutMs);
    TEST_ASSERT_TRUE(loaded.alpEnabled);
    TEST_ASSERT_EQUAL_UINT8(4, loaded.alpAlertPersistSec);
    TEST_ASSERT_FALSE(loaded.alpDisableV1LaserOnPush);

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_STRING("v1simple_sd_backup", backupDoc["_type"].as<const char*>());
    TEST_ASSERT_EQUAL_UINT32(1000u, backupDoc["_timestamp"].as<uint32_t>());
    TEST_ASSERT_TRUE(backupDoc["enableWifi"].isNull());
    TEST_ASSERT_EQUAL_STRING("RoadRig", backupDoc["apSSID"].as<const char*>());
    TEST_ASSERT_TRUE(backupDoc["wifiClientEnabled"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("GarageNet", backupDoc["wifiClientSSID"].as<const char*>());
    TEST_ASSERT_TRUE(backupDoc["wifiStaSlots"].is<JsonArrayConst>());
    JsonArrayConst backupStaSlots = backupDoc["wifiStaSlots"].as<JsonArrayConst>();
    TEST_ASSERT_EQUAL_UINT(1u, backupStaSlots.size());
    TEST_ASSERT_EQUAL_INT(0, backupStaSlots[0]["index"].as<int>());
    TEST_ASSERT_EQUAL_STRING("GarageNet", backupStaSlots[0]["ssid"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("Saved", backupStaSlots[0]["label"].as<const char*>());
    TEST_ASSERT_TRUE(backupDoc["cameraAlertsEnabled"].isNull());
    TEST_ASSERT_TRUE(backupDoc["cameraAlertRangeCm"].isNull());
    TEST_ASSERT_EQUAL_INT(123, backupDoc["brightness"].as<int>());
    TEST_ASSERT_EQUAL_INT(0x6789, backupDoc["colorObd"].as<int>());
    TEST_ASSERT_EQUAL_INT(SD_BACKUP_VERSION, backupDoc["_version"].as<int>());
    uint16_t compatibilitySegments[8];
    DisplayVisualContract::expandSixBarColorsToEight(signalBarColors, compatibilitySegments);
    for (int i = 0; i < 6; ++i) {
        char key[16];
        std::snprintf(key, sizeof(key), "colorBar%d", i + 1);
        TEST_ASSERT_EQUAL_UINT16(signalBarColors[i], backupDoc[key].as<uint16_t>());
    }
    for (int i = 0; i < 8; ++i) {
        char key[16];
        std::snprintf(key, sizeof(key), "colorBarS%d", i + 1);
        TEST_ASSERT_EQUAL_UINT16(compatibilitySegments[i], backupDoc[key].as<uint16_t>());
    }
    TEST_ASSERT_TRUE(backupDoc["autoPushEnabled"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("Quiet", backupDoc["slot2ProfileName"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("Truck Adapter", backupDoc["obdSavedName"].as<const char*>());
    TEST_ASSERT_EQUAL_INT(-65, backupDoc["obdMinRssi"].as<int>());
    TEST_ASSERT_EQUAL_INT(18000, backupDoc["obdScanWindowMs"].as<int>());
    TEST_ASSERT_EQUAL_INT(90000, backupDoc["obdRetryIntervalMs"].as<int>());
    TEST_ASSERT_EQUAL_INT(45000, backupDoc["proxyOpenWindowMs"].as<int>());
    TEST_ASSERT_TRUE(backupDoc["wifiOpenTimeoutMs"].isNull());
    TEST_ASSERT_EQUAL_INT(700, backupDoc["v1SettleQuietMs"].as<int>());
    TEST_ASSERT_EQUAL_INT(2200, backupDoc["v1SettleFallbackMs"].as<int>());
    TEST_ASSERT_EQUAL_INT(150, backupDoc["cycleTeardownAckTimeoutMs"].as<int>());
    TEST_ASSERT_TRUE(backupDoc["alpEnabled"].as<bool>());
    TEST_ASSERT_EQUAL_INT(4, backupDoc["alpAlertPersistSec"].as<int>());
    TEST_ASSERT_FALSE(backupDoc["alpDisableV1LaserOnPush"].as<bool>());
    TEST_ASSERT_TRUE(backupDoc["obdCachedVinPrefix11"].isNull());
    TEST_ASSERT_TRUE(backupDoc["obdCachedEotProfileId"].isNull());
    // apPassword must be present in the backup doc, obfuscated (not plain-text).
    TEST_ASSERT_TRUE(backupDoc["apPassword"].is<const char*>());
    TEST_ASSERT_TRUE(
        String(backupDoc["apPassword"].as<const char*>()).startsWith(OBFUSCATION_HEX_PREFIX));
}

void test_legacy_wifi_master_backup_field_is_ignored_and_not_reexported() {
    SettingsManager manager(storage, profiles);

    JsonDocument legacyDoc;
    legacyDoc["_type"] = "v1simple_backup";
    legacyDoc["enableWifi"] = false;
    legacyDoc["apSSID"] = "LegacyRig";

    const SettingsBackupApplyResult result = manager.applyBackupDocument(legacyDoc, false);
    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_EQUAL_STRING("LegacyRig", manager.get().apSSID.c_str());

    const String activeNs = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(activeNs.length() > 0);
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(activeNs.c_str(), "enableWifi"));

    JsonDocument currentDoc;
    BackupPayloadBuilder::buildBackupDocument(
        currentDoc,
        manager.get(),
        profiles,
        BackupPayloadBuilder::BackupTransport::HttpDownload,
        2000);
    TEST_ASSERT_TRUE(currentDoc["enableWifi"].isNull());
}

void test_ap_password_restored_from_backup_when_key_present() {
    // Simulate a clean-flash: NVS is empty, so apPassword defaults to "setupv1simple".
    // SD backup contains a user-set password.  After applyBackupDocument the
    // custom password must be restored.
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    // Build a backup document containing an obfuscated apPassword.
    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.mutableSettings().apPassword = "RoadRig2026";
    JsonDocument backupDoc;
    BackupPayloadBuilder::buildBackupDocument(
        backupDoc,
        source.get(),
        profiles,
        BackupPayloadBuilder::BackupTransport::SdBackup,
        1000);
    TEST_ASSERT_TRUE(backupDoc["apPassword"].is<const char*>());

    // Apply to a fresh manager with empty NVS — password should be default.
    SettingsManager target(storage, profiles);
    TEST_ASSERT_EQUAL_STRING("setupv1simple", target.get().apPassword.c_str());

    const SettingsBackupApplyResult result = target.applyBackupDocument(backupDoc, true);
    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_EQUAL_STRING("RoadRig2026", target.get().apPassword.c_str());
}

void test_ap_password_preserved_when_backup_lacks_key() {
    // When the backup doc has NO apPassword key (e.g. an older backup written
    // before Gap B was fixed), the existing in-memory password must be kept.
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().apPassword = "ExistingPass123";

    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    doc["apSSID"] = "SomeSSID";
    // Intentionally no "apPassword" key

    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);
    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_EQUAL_STRING("ExistingPass123", manager.get().apPassword.c_str());
}

void test_http_backup_omits_all_wifi_credentials() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    manager.setWifiClientCredentials("GarageNet", "garage-secret-2026");

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_TRUE(backupDoc["wifiClientPasswordObf"].isNull());
    JsonArrayConst backupStaSlots = backupDoc["wifiStaSlots"].as<JsonArrayConst>();
    TEST_ASSERT_EQUAL_UINT(1u, backupStaSlots.size());
    TEST_ASSERT_TRUE(backupStaSlots[0]["passwordObf"].isNull());

    manager.mutableSettings().apPassword = "private-ap-secret";

    JsonDocument exportDoc;
    BackupPayloadBuilder::buildBackupDocument(
        exportDoc,
        manager.get(),
        profiles,
        BackupPayloadBuilder::BackupTransport::HttpDownload,
        2000);

    JsonArrayConst exportStaSlots = exportDoc["wifiStaSlots"].as<JsonArrayConst>();
    TEST_ASSERT_EQUAL_UINT(1u, exportStaSlots.size());
    TEST_ASSERT_TRUE(exportDoc["apPassword"].isNull());
    TEST_ASSERT_TRUE(exportStaSlots[0]["passwordObf"].isNull());
    TEST_ASSERT_TRUE(exportDoc["wifiClientPasswordObf"].isNull());
}

void test_wifi_client_password_restores_from_sd_backup_to_nvs() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.setWifiClientCredentials("GarageNet", "garage-secret-2026");

    // Simulate clean flash while retaining the SD backup file.
    mock_preferences::reset();

    SettingsManager target(storage, profiles);
    TEST_ASSERT_TRUE(target.restoreFromSD());
    TEST_ASSERT_TRUE(target.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("GarageNet", target.get().wifiClientSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("garage-secret-2026", target.getWifiClientPassword().c_str());
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
}

void test_restore_preserves_sta_password_when_sanitized_backup_ssid_matches() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    manager.setWifiStaSlotCredentials(0, "GarageNet", "garage-secret-2026", "Garage", 0);

    // Default HTTP export is sanitized: slots carry no passwordObf.
    JsonDocument doc;
    BackupPayloadBuilder::buildBackupDocument(
        doc,
        manager.get(),
        profiles,
        BackupPayloadBuilder::BackupTransport::HttpDownload,
        2000);
    TEST_ASSERT_TRUE(doc["wifiStaSlots"][0]["passwordObf"].isNull());

    // Restoring that sanitized backup in place must keep the stored password
    // because the slot still names the same network.
    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);
    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_EQUAL_STRING("GarageNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("garage-secret-2026", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_TRUE(
        mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
}

void test_restore_clears_sta_password_when_sanitized_backup_ssid_differs() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    manager.setWifiStaSlotCredentials(0, "GarageNet", "garage-secret-2026", "Garage", 0);

    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    JsonArray slots = doc["wifiStaSlots"].to<JsonArray>();
    JsonObject slot0 = slots.add<JsonObject>();
    slot0["index"] = 0;
    slot0["ssid"] = "OtherNet";
    slot0["label"] = "Other";
    slot0["priority"] = 0;

    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);
    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_EQUAL_STRING("OtherNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_FALSE(
        mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
}

void test_restore_explicit_password_obf_still_overwrites_stored() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    manager.setWifiStaSlotCredentials(0, "GarageNet", "old-secret", "Garage", 0);

    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    JsonArray slots = doc["wifiStaSlots"].to<JsonArray>();
    JsonObject slot0 = slots.add<JsonObject>();
    slot0["index"] = 0;
    slot0["ssid"] = "GarageNet";
    slot0["label"] = "Garage";
    slot0["priority"] = 0;
    slot0["passwordObf"] = encodeObfuscatedForStorage("new-secret-2026");

    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);
    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_EQUAL_STRING("new-secret-2026", manager.getWifiStaSlotPassword(0).c_str());
}

// NVS partition exhaustion mid-write (32 KB shared pool filling partway
// through a namespace write, not a blanket I/O failure). The firmware's guard
// is the `nvsValid` sentinel written LAST and verified back — with the store
// full before the sentinel lands, the verify must fail and the restore must
// not claim success (a truncated namespace would silently boot as defaults).
void test_persist_detects_nvs_entry_exhaustion_mid_write() {
    mock_preferences::set_entry_limit(40);  // far below one full settings namespace

    SettingsManager manager(storage, profiles);
    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    doc["apSSID"] = "QuotaNet";

    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);
    mock_preferences::set_entry_limit(0);

    TEST_ASSERT_FALSE(result.success);
}

void test_failed_field_write_preserves_last_committed_settings() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 41;
    manager.mutableSettings().obdSavedName = "";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    const String activeBefore = activeNamespaceOrEmpty();
    const String staging = stagingNamespaceFor(activeBefore);
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(activeBefore.c_str(), kNvsObdName));
    TEST_ASSERT_EQUAL_STRING("", mock_preferences::getString(activeBefore.c_str(), kNvsObdName, "missing").c_str());

    manager.mutableSettings().brightness = 99;
    mock_preferences::set_fail_writes_for_key(kNvsBrightness);
    TEST_ASSERT_FALSE(manager.saveDeferredBackup());
    mock_preferences::set_fail_writes_for_key(nullptr);

    const String activeAfter = activeNamespaceOrEmpty();
    TEST_ASSERT_EQUAL_STRING(activeBefore.c_str(), activeAfter.c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(staging.c_str(), kNvsValid));

    mock_preferences::set_fail_writes_for_key(kNvsObdName);
    TEST_ASSERT_FALSE(manager.saveDeferredBackup());
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(staging.c_str(), kNvsValid));

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(41, rebooted.get().brightness);
}

void test_failed_meta_write_preserves_last_committed_settings() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 51;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.mutableSettings().brightness = 52;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    const String activeBefore = activeNamespaceOrEmpty();
    const String staging = stagingNamespaceFor(activeBefore);
    manager.mutableSettings().brightness = 93;
    mock_preferences::set_fail_writes_for_key(kNvsMetaActive);
    TEST_ASSERT_FALSE(manager.saveDeferredBackup());
    mock_preferences::set_fail_writes_for_key(nullptr);

    const String activeAfter = activeNamespaceOrEmpty();
    TEST_ASSERT_EQUAL_STRING(activeBefore.c_str(), activeAfter.c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(staging.c_str(), kNvsValid));

    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_TRUE(meta.remove(kNvsMetaActive));
    meta.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(52, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING(activeBefore.c_str(), activeNamespaceOrEmpty().c_str());
}

void test_failed_meta_open_preserves_last_committed_settings() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 61;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.mutableSettings().brightness = 62;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    const String activeBefore = activeNamespaceOrEmpty();
    const String staging = stagingNamespaceFor(activeBefore);
    manager.mutableSettings().brightness = 94;
    mock_preferences::set_fail_begin_for_namespace(SETTINGS_NS_META);
    TEST_ASSERT_FALSE(manager.saveDeferredBackup());
    mock_preferences::set_fail_begin_for_namespace(nullptr);

    const String activeAfter = activeNamespaceOrEmpty();
    TEST_ASSERT_EQUAL_STRING(activeBefore.c_str(), activeAfter.c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(staging.c_str(), kNvsValid));

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(62, rebooted.get().brightness);
}

void test_deferred_restore_reports_failure_when_persist_fails() {
    SettingsManager manager(storage, profiles);

    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    doc["apSSID"] = "SomeSSID";

    mock_preferences::set_fail_writes(true);
    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);
    mock_preferences::set_fail_writes(false);

    // A failed atomic persist must not be reported as a successful restore:
    // the applied settings live only in RAM and vanish on reboot.
    TEST_ASSERT_FALSE(result.success);
}

void test_wifi_sta_slot_sd_secret_retains_multiple_passwords() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.setWifiStaSlotCredentials(0, "ghost", "ghost-secret", "Garage", 0);
    source.setWifiStaSlotCredentials(1, "ghost-e", "extender-secret", "Extender", 1);

    JsonDocument secretDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, WIFI_CLIENT_SD_SECRET_PATH, secretDoc));
    TEST_ASSERT_EQUAL_INT(WIFI_CLIENT_SD_SECRET_VERSION, secretDoc["_version"].as<int>());
    TEST_ASSERT_TRUE(secretDoc["secrets"].is<JsonArrayConst>());
    JsonArrayConst secrets = secretDoc["secrets"].as<JsonArrayConst>();
    TEST_ASSERT_EQUAL_UINT(2u, secrets.size());

    bool foundGhost = false;
    bool foundExtender = false;
    for (JsonObjectConst entry : secrets) {
        const int index = entry["index"] | -1;
        const String ssid = entry["ssid"] | "";
        const String encoded = entry["password_obf"] | "";
        if (index == 0 && ssid == "ghost") {
            foundGhost = true;
            TEST_ASSERT_EQUAL_STRING("ghost-secret",
                                     decodeObfuscatedFromStorage(encoded).c_str());
        } else if (index == 1 && ssid == "ghost-e") {
            foundExtender = true;
            TEST_ASSERT_EQUAL_STRING("extender-secret",
                                     decodeObfuscatedFromStorage(encoded).c_str());
        }
    }
    TEST_ASSERT_TRUE(foundGhost);
    TEST_ASSERT_TRUE(foundExtender);

    // Simulate clean flash while retaining SD files.  The main settings backup
    // restores slot metadata, and the separate secret mirror must recover both
    // per-slot passwords.
    mock_preferences::reset();

    SettingsManager restored(storage, profiles);
    TEST_ASSERT_TRUE(restored.restoreFromSD());
    TEST_ASSERT_TRUE(restored.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("ghost", restored.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("ghost-e", restored.get().wifiStaSlots[1].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("ghost-secret", restored.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING("extender-secret", restored.getWifiStaSlotPassword(1).c_str());
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[1]));
}

void test_wifi_sta_slot_sd_secret_upgrade_preserves_legacy_top_level_secret() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    JsonDocument legacySecret;
    legacySecret["_type"] = WIFI_CLIENT_SD_SECRET_TYPE;
    legacySecret["_version"] = 1;
    legacySecret["ssid"] = "ghost-e";
    legacySecret["password_obf"] = encodeObfuscatedForStorage("extender-secret");
    legacySecret["timestamp"] = 42;
    File legacyFile = fs.open(WIFI_CLIENT_SD_SECRET_PATH, FILE_WRITE);
    TEST_ASSERT_TRUE(static_cast<bool>(legacyFile));
    serializeJson(legacySecret, legacyFile);
    legacyFile.close();

    SettingsManager manager(storage, profiles);
    manager.setWifiStaSlotCredentials(0, "ghost", "ghost-secret", "Garage", 0);

    JsonDocument secretDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, WIFI_CLIENT_SD_SECRET_PATH, secretDoc));
    TEST_ASSERT_TRUE(secretDoc["secrets"].is<JsonArrayConst>());
    JsonArrayConst secrets = secretDoc["secrets"].as<JsonArrayConst>();
    TEST_ASSERT_EQUAL_UINT(2u, secrets.size());

    bool foundSaved = false;
    bool foundLegacy = false;
    for (JsonObjectConst entry : secrets) {
        const String ssid = entry["ssid"] | "";
        const String encoded = entry["password_obf"] | "";
        if (ssid == "ghost") {
            foundSaved = true;
            TEST_ASSERT_EQUAL_STRING("ghost-secret",
                                     decodeObfuscatedFromStorage(encoded).c_str());
        } else if (ssid == "ghost-e") {
            foundLegacy = true;
            TEST_ASSERT_EQUAL_STRING("extender-secret",
                                     decodeObfuscatedFromStorage(encoded).c_str());
        }
    }

    TEST_ASSERT_TRUE(foundSaved);
    TEST_ASSERT_TRUE(foundLegacy);
}

void test_wifi_sta_slots_restore_without_passwords_clears_stale_secrets() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    manager.setWifiStaSlotCredentials(0, "OldGarage", "old-secret", "Old", 0);
    manager.setWifiStaSlotCredentials(1, "OldPhone", "old-phone-secret", "Phone", 1);
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[1]));
    TEST_ASSERT_TRUE(fs.exists(WIFI_CLIENT_SD_SECRET_PATH));

    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    doc["wifiClientEnabled"] = true;
    JsonArray slots = doc["wifiStaSlots"].to<JsonArray>();
    JsonObject slot0 = slots.add<JsonObject>();
    slot0["index"] = 0;
    slot0["ssid"] = "GarageNet";
    slot0["label"] = "Garage";
    slot0["priority"] = 1;
    slot0["lastConnectedAtSec"] = 77;
    JsonObject slot1 = slots.add<JsonObject>();
    slot1["index"] = 1;
    slot1["ssid"] = "CarHotspot";
    slot1["label"] = "Car";
    slot1["priority"] = 0;

    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);

    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_TRUE(manager.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("GarageNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("CarHotspot", manager.get().wifiStaSlots[1].ssid.c_str());
    TEST_ASSERT_EQUAL_UINT32(77u, manager.get().wifiStaSlots[0].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_STRING("", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING("", manager.getWifiStaSlotPassword(1).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[1]));
    TEST_ASSERT_FALSE(fs.exists(WIFI_CLIENT_SD_SECRET_PATH));
}

void test_legacy_station_backup_restores_to_slot0() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);

    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    doc["wifiClientEnabled"] = true;
    doc["stationSSID"] = "LegacyStation";
    doc["stationPassword"] = "legacy-station-secret";

    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);

    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_TRUE(manager.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("LegacyStation", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Saved", manager.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_STRING("LegacyStation", manager.get().wifiClientSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("legacy-station-secret", manager.getWifiClientPassword().c_str());
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
}

void test_wifi_sta_slots_round_trip_and_primary_alias() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager original(storage, profiles);
    V1Settings& settings = original.mutableSettings();
    makeCurrentV21Source(settings);
    settings.wifiClientEnabled = true;
    settings.wifiStaSlots[0].ssid = "GarageNet";
    settings.wifiStaSlots[0].label = "Garage";
    settings.wifiStaSlots[0].priority = 1;
    settings.wifiStaSlots[0].lastConnectedAtSec = 100;
    settings.wifiStaSlots[1].ssid = "CarHotspot";
    settings.wifiStaSlots[1].label = "Car";
    settings.wifiStaSlots[1].priority = 0;
    settings.wifiStaSlots[1].lastConnectedAtSec = 50;
    settings.wifiStaSlots[2].ssid = "Phone";
    settings.wifiStaSlots[2].label = "Phone";
    settings.wifiStaSlots[2].priority = 0;
    settings.wifiStaSlots[2].lastConnectedAtSec = 250;
    settings.refreshWifiClientAliasFromSlots();

    TEST_ASSERT_EQUAL_STRING("Phone", settings.wifiClientSSID.c_str());

    original.save();

    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    const V1Settings& loaded = reloaded.get();
    TEST_ASSERT_TRUE(loaded.wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("Phone", loaded.wifiClientSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("GarageNet", loaded.wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Garage", loaded.wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_UINT8(1, loaded.wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_UINT32(100u, loaded.wifiStaSlots[0].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_STRING("CarHotspot", loaded.wifiStaSlots[1].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Phone", loaded.wifiStaSlots[2].ssid.c_str());

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    JsonArrayConst backupStaSlots = backupDoc["wifiStaSlots"].as<JsonArrayConst>();
    TEST_ASSERT_EQUAL_UINT(3u, backupStaSlots.size());
    TEST_ASSERT_EQUAL_STRING("GarageNet", backupStaSlots[0]["ssid"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("CarHotspot", backupStaSlots[1]["ssid"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("Phone", backupStaSlots[2]["ssid"].as<const char*>());
}

void test_wifi_sta_equal_priority_recency_advances_across_successive_boots() {
    SettingsManager firstBoot(storage, profiles);
    V1Settings& firstSettings = firstBoot.mutableSettings();
    firstSettings.wifiClientEnabled = true;
    firstSettings.wifiStaSlots[0].ssid = "GarageNet";
    firstSettings.wifiStaSlots[0].label = "Garage";
    firstSettings.wifiStaSlots[0].priority = 0;
    firstSettings.wifiStaSlots[1].ssid = "PhoneHotspot";
    firstSettings.wifiStaSlots[1].label = "Phone";
    firstSettings.wifiStaSlots[1].priority = 0;
    firstSettings.refreshWifiClientAliasFromSlots();
    TEST_ASSERT_TRUE(firstBoot.save());
    TEST_ASSERT_TRUE(firstBoot.markWifiStaSlotConnected(0));

    SettingsManager secondBoot(storage, profiles);
    secondBoot.load();
    TEST_ASSERT_EQUAL_INT(0, secondBoot.get().primaryWifiStaSlotIndex());
    const uint32_t garageOrder = secondBoot.get().wifiStaSlots[0].lastConnectedAtSec;
    TEST_ASSERT_GREATER_THAN_UINT32(0u, garageOrder);
    TEST_ASSERT_TRUE(secondBoot.markWifiStaSlotConnected(1));

    SettingsManager thirdBoot(storage, profiles);
    thirdBoot.load();
    TEST_ASSERT_EQUAL_UINT32(garageOrder, thirdBoot.get().wifiStaSlots[0].lastConnectedAtSec);
    TEST_ASSERT_GREATER_THAN_UINT32(garageOrder, thirdBoot.get().wifiStaSlots[1].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_INT(1, thirdBoot.get().primaryWifiStaSlotIndex());
    TEST_ASSERT_EQUAL_STRING("PhoneHotspot", thirdBoot.get().wifiClientSSID.c_str());
}

void test_wifi_sta_recency_rebases_at_uint32_exhaustion_and_survives_reboot() {
    SettingsManager beforeWrap(storage, profiles);
    V1Settings& beforeSettings = beforeWrap.mutableSettings();
    beforeSettings.wifiClientEnabled = true;
    beforeSettings.wifiStaSlots[0].ssid = "Older";
    beforeSettings.wifiStaSlots[0].label = "Older";
    beforeSettings.wifiStaSlots[0].priority = 0;
    beforeSettings.wifiStaSlots[0].lastConnectedAtSec = std::numeric_limits<uint32_t>::max() - 1u;
    beforeSettings.wifiStaSlots[1].ssid = "PriorNewest";
    beforeSettings.wifiStaSlots[1].label = "Prior newest";
    beforeSettings.wifiStaSlots[1].priority = 0;
    beforeSettings.wifiStaSlots[1].lastConnectedAtSec = std::numeric_limits<uint32_t>::max();
    beforeSettings.refreshWifiClientAliasFromSlots();
    TEST_ASSERT_TRUE(beforeWrap.save());

    SettingsManager wrappingBoot(storage, profiles);
    wrappingBoot.load();
    TEST_ASSERT_TRUE(wrappingBoot.markWifiStaSlotConnected(0));
    TEST_ASSERT_EQUAL_UINT32(3u, wrappingBoot.get().wifiStaSlots[0].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_UINT32(2u, wrappingBoot.get().wifiStaSlots[1].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_INT(0, wrappingBoot.get().primaryWifiStaSlotIndex());

    SettingsManager afterWrapBoot(storage, profiles);
    afterWrapBoot.load();
    TEST_ASSERT_EQUAL_UINT32(3u, afterWrapBoot.get().wifiStaSlots[0].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_UINT32(2u, afterWrapBoot.get().wifiStaSlots[1].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_INT(0, afterWrapBoot.get().primaryWifiStaSlotIndex());
}

void test_wifi_sta_recency_persist_failure_rolls_back_ram_and_reboot_state() {
    SettingsManager manager(storage, profiles);
    V1Settings& current = manager.mutableSettings();
    current.wifiClientEnabled = true;
    current.wifiStaSlots[0].ssid = "GarageNet";
    current.wifiStaSlots[0].label = "Garage";
    current.wifiStaSlots[0].priority = 0;
    current.wifiStaSlots[1].ssid = "PhoneHotspot";
    current.wifiStaSlots[1].label = "Phone";
    current.wifiStaSlots[1].priority = 0;
    current.refreshWifiClientAliasFromSlots();
    TEST_ASSERT_TRUE(manager.save());
    TEST_ASSERT_TRUE(manager.markWifiStaSlotConnected(0));
    const uint32_t committedGarageOrder = manager.get().wifiStaSlots[0].lastConnectedAtSec;

    ObdSettingsUpdate learned;
    learned.hasSavedAddress = true;
    learned.savedAddress = "AA:BB:CC:DD:EE:FF";
    TEST_ASSERT_TRUE(manager.applyObdSettingsUpdate(learned, SettingsPersistMode::Deferred).success);
    TEST_ASSERT_TRUE(manager.deferredPersistPending());

    mock_preferences::set_fail_writes_for_key(kNvsWifiStaSlotLastConnected[1]);
    manager.serviceDeferredPersist(manager.deferredPersistNextAttemptAtMs());
    const uint32_t retryMs = manager.deferredPersistNextAttemptAtMs();
    TEST_ASSERT_TRUE(manager.deferredPersistRetryScheduled());
    TEST_ASSERT_FALSE(manager.markWifiStaSlotConnected(1));

    TEST_ASSERT_EQUAL_UINT32(committedGarageOrder, manager.get().wifiStaSlots[0].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_UINT32(0u, manager.get().wifiStaSlots[1].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_INT(0, manager.get().primaryWifiStaSlotIndex());
    TEST_ASSERT_TRUE(manager.deferredPersistPending());
    TEST_ASSERT_TRUE(manager.deferredPersistRetryScheduled());
    TEST_ASSERT_EQUAL_UINT32(retryMs, manager.deferredPersistNextAttemptAtMs());

    mock_preferences::set_fail_writes_for_key(nullptr);
    manager.serviceDeferredPersist(retryMs - 1u);
    TEST_ASSERT_TRUE(manager.deferredPersistPending());
    manager.serviceDeferredPersist(retryMs);
    TEST_ASSERT_FALSE(manager.deferredPersistPending());

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT32(committedGarageOrder, rebooted.get().wifiStaSlots[0].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_UINT32(0u, rebooted.get().wifiStaSlots[1].lastConnectedAtSec);
    TEST_ASSERT_EQUAL_INT(0, rebooted.get().primaryWifiStaSlotIndex());
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", rebooted.get().obdSavedAddress.c_str());
}

void test_wifi_client_disabled_flag_survives_reboot_with_saved_slots() {
    SettingsManager original(storage, profiles);
    V1Settings& settings = original.mutableSettings();
    settings.wifiClientEnabled = false;
    settings.wifiStaSlots[0].ssid = "GarageNet";
    settings.wifiStaSlots[0].label = "Garage";
    settings.wifiStaSlots[0].priority = 0;
    settings.refreshWifiClientAliasFromSlots();

    TEST_ASSERT_FALSE(settings.wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("GarageNet", settings.wifiClientSSID.c_str());

    original.save();

    SettingsManager reloaded(storage, profiles);
    reloaded.load();

    TEST_ASSERT_FALSE(reloaded.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("GarageNet", reloaded.get().wifiClientSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("GarageNet", reloaded.get().wifiStaSlots[0].ssid.c_str());
}

void test_legacy_wifi_client_enabled_missing_still_heals_saved_slots() {
    SettingsManager original(storage, profiles);
    V1Settings& settings = original.mutableSettings();
    settings.wifiClientEnabled = false;
    settings.wifiStaSlots[0].ssid = "LegacyGarage";
    settings.wifiStaSlots[0].label = "Garage";
    settings.wifiStaSlots[0].priority = 0;
    settings.refreshWifiClientAliasFromSlots();
    original.save();

    const String activeNs = activeNamespaceOrEmpty();
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(activeNs.c_str(), false));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiClientEnabled));
    prefs.end();

    SettingsManager reloaded(storage, profiles);
    reloaded.load();

    TEST_ASSERT_TRUE(reloaded.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("LegacyGarage", reloaded.get().wifiClientSSID.c_str());
}

void test_backup_restore_preserves_explicit_wifi_client_disabled_with_saved_slots() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);

    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    doc["wifiClientEnabled"] = false;
    JsonArray slots = doc["wifiStaSlots"].to<JsonArray>();
    JsonObject slot0 = slots.add<JsonObject>();
    slot0["index"] = 0;
    slot0["ssid"] = "GarageNet";
    slot0["label"] = "Garage";
    slot0["priority"] = 0;

    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);

    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_FALSE(manager.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("GarageNet", manager.get().wifiClientSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("GarageNet", manager.get().wifiStaSlots[0].ssid.c_str());
}

void test_backup_restore_heals_missing_wifi_client_enabled_with_saved_slots() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);

    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    JsonArray slots = doc["wifiStaSlots"].to<JsonArray>();
    JsonObject slot0 = slots.add<JsonObject>();
    slot0["index"] = 0;
    slot0["ssid"] = "LegacyGarage";
    slot0["label"] = "Garage";
    slot0["priority"] = 0;

    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);

    TEST_ASSERT_TRUE(result.success);
    TEST_ASSERT_TRUE(manager.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("LegacyGarage", manager.get().wifiClientSSID.c_str());
}

void test_legacy_wifi_client_credentials_migrate_to_slot0() {
    SettingsManager seed(storage, profiles);
    V1Settings& settings = seed.mutableSettings();
    settings.wifiClientEnabled = true;
    settings.wifiClientSSID = "LegacyNet";
    seed.save();

    Preferences legacyPrefs;
    const String activeNs = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(legacyPrefs.begin(activeNs.c_str(), false));
    legacyPrefs.remove(kNvsWifiStaSlotSsid[0]);
    legacyPrefs.remove(kNvsWifiStaSlotLabel[0]);
    legacyPrefs.remove(kNvsWifiStaSlotPriority[0]);
    legacyPrefs.remove(kNvsWifiStaSlotLastConnected[0]);
    legacyPrefs.putString(kNvsWifiClientSsid, "LegacyNet");
    legacyPrefs.end();

    Preferences wifiPrefs;
    TEST_ASSERT_TRUE(wifiPrefs.begin(WIFI_CLIENT_NS, false));
    wifiPrefs.putString(kNvsWifiPassword, encodeObfuscatedForStorage("legacy-password"));
    wifiPrefs.remove(kNvsWifiStaSlotPassword[0]);
    wifiPrefs.end();

    SettingsManager migrated(storage, profiles);
    migrated.load();

    TEST_ASSERT_TRUE(migrated.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("LegacyNet", migrated.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Saved", migrated.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_STRING("LegacyNet", migrated.get().wifiClientSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("legacy-password", migrated.getWifiClientPassword().c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(activeNs.c_str(), kNvsWifiClientSsid));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(activeNs.c_str(), kNvsWifiStaSlotSsid[0]));
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
}

void test_migrated_open_wifi_password_allows_full_restore_and_exact_rollback() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, false);
    TEST_ASSERT_TRUE(profiles.begin(storage));

    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OpenNetwork", "", "Open", 0));
    Preferences wifi;
    TEST_ASSERT_TRUE(wifi.begin(WIFI_CLIENT_NS, false));
    TEST_ASSERT_EQUAL_UINT(0, wifi.putString(kNvsWifiPassword, ""));
    TEST_ASSERT_TRUE(wifi.isKey(kNvsWifiPassword));
    wifi.end();

    manager.load();
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
    TEST_ASSERT_EQUAL_STRING("", manager.getWifiStaSlotPassword(0).c_str());

    JsonDocument backup;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
                         backup, manager.get(), profiles,
                         BackupPayloadBuilder::BackupTransport::HttpDownload, 1234).safeToCommit);

    // The failed write happens after credential replacement. Rollback must
    // restore the key's presence, not just the equivalent open-network value.
    mock_preferences::set_fail_writes_for_key(kNvsBrightness);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(backup, true).success);
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
    TEST_ASSERT_EQUAL_STRING("", manager.getWifiStaSlotPassword(0).c_str());

    TEST_ASSERT_TRUE(manager.applyBackupDocument(backup, true).success);
    TEST_ASSERT_EQUAL_STRING("OpenNetwork", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("", manager.getWifiStaSlotPassword(0).c_str());

    // Empty text in an incoming credential is still rejected; the exception
    // applies only to a present empty value already stored in NVS.
    JsonDocument invalid;
    invalid["_type"] = "v1simple_http_backup";
    JsonObject slot = invalid["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "OpenNetwork";
    slot["passwordObf"] = "";
    TEST_ASSERT_FALSE(manager.applyBackupDocument(invalid, true).success);
}

void assertLegacyWifiMigrationRetries(const char* failedKey, bool fullNvs = false,
                                      const char* password = "placeholder") {
    resetRuntimeState();
    writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 100, 10);
    Preferences legacy;
    TEST_ASSERT_TRUE(legacy.begin(SETTINGS_NS_LEGACY, false));
    TEST_ASSERT_GREATER_THAN(0, legacy.putString(kNvsWifiClientSsid, "LegacyNet"));
    TEST_ASSERT_GREATER_THAN(0, legacy.putBool(kNvsWifiClientEnabled, true));
    legacy.end();
    Preferences credentials;
    TEST_ASSERT_TRUE(credentials.begin(WIFI_CLIENT_NS, false));
    credentials.putString(kNvsWifiPassword, encodeObfuscatedForStorage(password));
    TEST_ASSERT_TRUE(credentials.isKey(kNvsWifiPassword));
    credentials.end();

    mock_preferences::set_fail_writes_for_key(failedKey);
    if (fullNvs) mock_preferences::set_entry_limit(mock_preferences::totalEntryCount());
    for (int boot = 0; boot < 2; ++boot) {
        SettingsManager interrupted(storage, profiles);
        interrupted.begin();
        TEST_ASSERT_EQUAL_STRING("LegacyNet", interrupted.get().wifiStaSlots[0].ssid.c_str());
        TEST_ASSERT_EQUAL_STRING(password, interrupted.getWifiClientPassword().c_str());
        if (fullNvs || failedKey != kNvsWifiStaSlotPassword[0]) {
            TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(SETTINGS_NS_LEGACY, kNvsWifiClientSsid));
        }
        if (fullNvs || failedKey == kNvsWifiStaSlotPassword[0]) {
            TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
        }
    }

    mock_preferences::set_fail_writes_for_key(nullptr);
    mock_preferences::set_entry_limit(0);
    SettingsManager retried(storage, profiles);
    retried.begin();
    TEST_ASSERT_EQUAL_STRING("LegacyNet", retried.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Saved", retried.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_STRING(password, retried.getWifiClientPassword().c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(SETTINGS_NS_LEGACY, kNvsWifiClientSsid));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(SETTINGS_NS_LEGACY, kNvsWifiStaSlotSsid[0]));
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_STRING("LegacyNet", rebooted.get().wifiClientSSID.c_str());
    TEST_ASSERT_EQUAL_STRING(password, rebooted.getWifiClientPassword().c_str());
}

void test_legacy_wifi_migration_retries_failed_settings_writes() {
    for (const char* key : {kNvsWifiStaSlotSsid[0], kNvsWifiStaSlotLabel[0],
                            kNvsWifiStaSlotPriority[0], kNvsWifiStaSlotLastConnected[0]}) {
        assertLegacyWifiMigrationRetries(key);
    }
}

void test_legacy_wifi_migration_retries_failed_password_write() {
    assertLegacyWifiMigrationRetries(kNvsWifiStaSlotPassword[0]);
    assertLegacyWifiMigrationRetries(kNvsWifiStaSlotPassword[0], false, "");
}

void test_legacy_wifi_migration_preserves_credentials_when_nvs_is_full() {
    assertLegacyWifiMigrationRetries(nullptr, true);
}

void test_legacy_wifi_migration_preserves_source_on_read_failure() {
    for (bool destinationExists : {false, true}) {
        resetRuntimeState();
        writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 73, SETTINGS_VERSION);
        Preferences legacy;
        TEST_ASSERT_TRUE(legacy.begin(SETTINGS_NS_LEGACY, false));
        legacy.putString(kNvsWifiClientSsid, "LegacyNet");
        legacy.end();
        Preferences wifi;
        TEST_ASSERT_TRUE(wifi.begin(WIFI_CLIENT_NS, false));
        wifi.putString(kNvsWifiPassword, encodeObfuscatedForStorage("legacy-password"));
        if (destinationExists) {
            wifi.putString(kNvsWifiStaSlotPassword[0], encodeObfuscatedForStorage("new-password"));
        }
        wifi.end();

        mock_preferences::set_fail_string_read_for_key(
            destinationExists ? kNvsWifiStaSlotPassword[0] : kNvsWifiPassword);
        for (int boot = 0; boot < 2; ++boot) {
            SettingsManager failed(storage, profiles);
            failed.load();
            TEST_ASSERT_EQUAL_STRING("LegacyNet", failed.get().wifiStaSlots[0].ssid.c_str());
            TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
            TEST_ASSERT_EQUAL(destinationExists,
                mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
        }
        mock_preferences::set_fail_string_read_for_key(nullptr);
        for (int boot = 0; boot < 2; ++boot) {
            SettingsManager recovered(storage, profiles);
            recovered.load();
            TEST_ASSERT_EQUAL_STRING(destinationExists ? "new-password" : "legacy-password",
                                     recovered.getWifiClientPassword().c_str());
            TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
        }
    }
}

void test_legacy_wifi_migration_preserves_wrong_type_source_or_destination() {
    for (bool invalidDestination : {false, true}) {
        resetRuntimeState();
        writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 73, SETTINGS_VERSION);
        Preferences legacy;
        TEST_ASSERT_TRUE(legacy.begin(SETTINGS_NS_LEGACY, false));
        legacy.putString(kNvsWifiClientSsid, "LegacyNet");
        legacy.end();
        Preferences wifi;
        TEST_ASSERT_TRUE(wifi.begin(WIFI_CLIENT_NS, false));
        wifi.putString(kNvsWifiPassword, encodeObfuscatedForStorage("legacy-password"));
        wifi.putUInt(invalidDestination ? kNvsWifiStaSlotPassword[0] : kNvsWifiPassword, 7);
        wifi.end();
        SettingsManager failed(storage, profiles);
        failed.load();
        TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
        TEST_ASSERT_EQUAL(invalidDestination,
            mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
    }
}

void test_legacy_wifi_migration_does_not_treat_destination_probe_failure_as_absence() {
    for (bool destinationExists : {false, true}) {
        resetRuntimeState();
        writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 73, SETTINGS_VERSION);
        Preferences legacy;
        TEST_ASSERT_TRUE(legacy.begin(SETTINGS_NS_LEGACY, false));
        legacy.putString(kNvsWifiClientSsid, "LegacyNet");
        legacy.end();
        Preferences wifi;
        TEST_ASSERT_TRUE(wifi.begin(WIFI_CLIENT_NS, false));
        wifi.putString(kNvsWifiPassword, encodeObfuscatedForStorage("legacy-password"));
        if (destinationExists) {
            wifi.putString(kNvsWifiStaSlotPassword[0], encodeObfuscatedForStorage("new-password"));
        }
        wifi.end();
        mock_nvs::set_string_probe_result(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0], -79);
        for (int boot = 0; boot < 2; ++boot) {
            SettingsManager failed(storage, profiles);
            failed.load();
            TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
            TEST_ASSERT_EQUAL(destinationExists,
                mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
            if (destinationExists) {
                // The normal getter must honor the same unavailable read as
                // migration, while leaving the durable destination intact.
                TEST_ASSERT_EQUAL_STRING("", failed.getWifiClientPassword().c_str());
                TEST_ASSERT_EQUAL_STRING(encodeObfuscatedForStorage("new-password").c_str(),
                    mock_preferences::getString(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]).c_str());
            }
        }
        mock_nvs::set_string_probe_result(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0], ESP_OK);
        SettingsManager recovered(storage, profiles);
        recovered.load();
        TEST_ASSERT_EQUAL_STRING(destinationExists ? "new-password" : "legacy-password",
                                 recovered.getWifiClientPassword().c_str());
        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
    }
}

void test_legacy_wifi_migration_retries_source_removal_without_replacing_destination() {
    writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 73, SETTINGS_VERSION);
    Preferences legacy;
    TEST_ASSERT_TRUE(legacy.begin(SETTINGS_NS_LEGACY, false));
    legacy.putString(kNvsWifiClientSsid, "LegacyNet");
    legacy.end();
    Preferences wifi;
    TEST_ASSERT_TRUE(wifi.begin(WIFI_CLIENT_NS, false));
    wifi.putString(kNvsWifiPassword, encodeObfuscatedForStorage("legacy-password"));
    wifi.end();
    mock_preferences::set_fail_writes_for_key(kNvsWifiPassword);
    SettingsManager failed(storage, profiles);
    failed.load();
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
    TEST_ASSERT_EQUAL_STRING("legacy-password", failed.getWifiClientPassword().c_str());
    mock_preferences::set_fail_writes_for_key(nullptr);
    SettingsManager recovered(storage, profiles);
    recovered.load();
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
    TEST_ASSERT_EQUAL_STRING("legacy-password", recovered.getWifiClientPassword().c_str());
}

void test_apply_backup_document_unifies_restore_field_coverage_and_profile_restore() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    manager.mutableSettings().apPassword = "preserved-pass";

    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    doc["apSSID"] = "RestoredSSID";
    doc["brightness"] = 77;
    doc["colorObd"] = 0x2468;
    doc["obdEnabled"] = true;
    doc["obdSavedName"] = "Restored Adapter";
    doc["obdMinRssi"] = -61;
    doc["obdScanWindowMs"] = 20000;
    doc["obdRetryIntervalMs"] = 150000;
    doc["proxyOpenWindowMs"] = 50000;
    // Legacy backups may still contain the retired normal-boot WiFi dwell.
    // Restore must accept the document while ignoring the dead key.
    doc["wifiOpenTimeoutMs"] = 28000;
    doc["v1SettleQuietMs"] = 800;
    doc["v1SettleFallbackMs"] = 2500;
    doc["cycleTeardownAckTimeoutMs"] = 125;
    doc["slot0ProfileName"] = "Road";
    doc["slot0Mode"] = static_cast<int>(V1_MODE_LOGIC);

    JsonObject profile = doc["profiles"].to<JsonArray>().add<JsonObject>();
    profile["name"] = "Road";
    profile["description"] = "Restored profile";
    profile["displayOn"] = true;
    JsonArray bytes = profile["bytes"].to<JsonArray>();
    for (int i = 0; i < 6; ++i) {
        bytes.add(static_cast<uint8_t>(i + 1));
    }

    const SettingsBackupApplyResult applyResult = manager.applyBackupDocument(doc, true);

    TEST_ASSERT_TRUE(applyResult.success);
    TEST_ASSERT_EQUAL_INT(1, applyResult.profilesRestored);
    TEST_ASSERT_EQUAL_UINT32(2u, manager.backupRevision());
    TEST_ASSERT_TRUE(manager.deferredBackupPending());

    const V1Settings& restored = manager.get();
    TEST_ASSERT_EQUAL_STRING("RestoredSSID", restored.apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("preserved-pass", restored.apPassword.c_str());
    TEST_ASSERT_EQUAL_UINT8(77, restored.brightness);
    TEST_ASSERT_EQUAL_HEX16(0x2468, restored.colorObd);
    TEST_ASSERT_TRUE(restored.obdEnabled);
    TEST_ASSERT_EQUAL_STRING("Restored Adapter", restored.obdSavedName.c_str());
    TEST_ASSERT_EQUAL_INT8(-61, restored.obdMinRssi);
    TEST_ASSERT_EQUAL_UINT32(20000u, restored.obdScanWindowMs);
    TEST_ASSERT_EQUAL_UINT32(150000u, restored.obdRetryIntervalMs);
    TEST_ASSERT_EQUAL_UINT32(50000u, restored.proxyOpenWindowMs);
    TEST_ASSERT_EQUAL_UINT32(800u, restored.v1SettleQuietMs);
    TEST_ASSERT_EQUAL_UINT32(2500u, restored.v1SettleFallbackMs);
    TEST_ASSERT_EQUAL_UINT32(125u, restored.cycleTeardownAckTimeoutMs);
    TEST_ASSERT_EQUAL_STRING("Road", restored.slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_INT(V1_MODE_LOGIC, restored.slot0_default.mode);

    V1Profile restoredProfile;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", restoredProfile));
    TEST_ASSERT_EQUAL_STRING("Restored profile", restoredProfile.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(1, restoredProfile.settings.bytes[0]);
    TEST_ASSERT_EQUAL_UINT8(6, restoredProfile.settings.bytes[5]);
}

void test_apply_backup_document_rejects_entire_document_when_any_profile_is_invalid() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    JsonDocument doc;
    doc["_type"] = "v1simple_http_backup";
    doc["brightness"] = 77;
    JsonArray profileArray = doc["profiles"].to<JsonArray>();

    const char* invalidValues[] = {"\"6\"", "true", "null", "5.5", "-1", "256"};
    for (size_t i = 0; i < sizeof(invalidValues) / sizeof(invalidValues[0]); ++i) {
        JsonDocument profileDoc;
        String profileJson = String("{\"name\":\"Invalid") + String(static_cast<unsigned long>(i)) +
                             "\",\"bytes\":[1,2,3,4,5," + invalidValues[i] + "]}";
        TEST_ASSERT_FALSE(deserializeJson(profileDoc, profileJson));
        profileArray.add(profileDoc.as<JsonObject>());
    }

    JsonObject validProfile = profileArray.add<JsonObject>();
    validProfile["name"] = "Valid";
    validProfile["description"] = "Valid sibling";
    JsonArray validBytes = validProfile["bytes"].to<JsonArray>();
    const uint8_t expectedBytes[] = {0, 1, 127, 128, 254, 255};
    for (uint8_t value : expectedBytes) {
        validBytes.add(value);
    }

    SettingsManager manager(storage, profiles);
    const uint8_t brightnessBefore = manager.get().brightness;
    const SettingsBackupApplyResult applyResult = manager.applyBackupDocument(doc, true);

    TEST_ASSERT_FALSE(applyResult.success);
    TEST_ASSERT_EQUAL_INT(0, applyResult.profilesRestored);
    TEST_ASSERT_EQUAL_UINT8(brightnessBefore, manager.get().brightness);
    for (size_t i = 0; i < sizeof(invalidValues) / sizeof(invalidValues[0]); ++i) {
        const String path = String("/v1profiles/Invalid") + String(static_cast<unsigned long>(i)) + ".json";
        TEST_ASSERT_FALSE(fs.exists(path));
    }

    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Valid.json"));
}

void test_serialized_backup_payload_matches_builder_and_writes_same_json() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    V1Settings& settings = manager.mutableSettings();
    makeCurrentV21Source(settings);
    settings.apSSID = "PayloadTest";
    settings.brightness = 77;
    settings.proxyBLE = false;

    V1Profile profile("Road");
    profile.description = "Serialized";
    ProfileSaveResult saveResult = profiles.saveProfile(profile);
    TEST_ASSERT_TRUE(saveResult.success);

    JsonDocument expectedDoc;
    const BackupPayloadBuilder::BuildResult buildResult =
        BackupPayloadBuilder::buildBackupDocument(expectedDoc,
                                                  settings,
                                                  profiles,
                                                  BackupPayloadBuilder::BackupTransport::SdBackup,
                                                  4321);

    SerializedSettingsBackupPayload payload;
    TEST_ASSERT_TRUE(buildSerializedSdBackupPayload(payload, settings, profiles, 4321));
    TEST_ASSERT_EQUAL_UINT32(4321u, payload.snapshotMs);
    TEST_ASSERT_EQUAL_INT(buildResult.profilesBackedUp, payload.profilesBackedUp);
    TEST_ASSERT_NOT_NULL(payload.data);
    TEST_ASSERT_TRUE(payload.length > 0);

    std::string expected;
    serializeJson(expectedDoc, expected);
    TEST_ASSERT_EQUAL_UINT(expected.size(), payload.length);
    TEST_ASSERT_EQUAL_MEMORY(expected.data(), payload.data, payload.length);

    TEST_ASSERT_TRUE(writeBackupAtomically(&fs, payload));
    TEST_ASSERT_EQUAL_STRING(expected.c_str(), readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());

    releaseSerializedSettingsBackupPayload(payload);
    TEST_ASSERT_NULL(payload.data);
}

void test_oversized_sd_backup_build_and_write_fail_before_clobbering_live_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    writeFileFromString(fs, SETTINGS_BACKUP_PATH, "preserve-live-backup");

    SettingsManager source(storage, profiles);
    source.mutableSettings().apSSID = String(std::string(SETTINGS_BACKUP_MAX_BYTES, 'x'));
    SerializedSettingsBackupPayload built;
    TEST_ASSERT_FALSE(buildSerializedSdBackupPayload(built, source.get(), profiles, 99));
    TEST_ASSERT_NULL(built.data);
    TEST_ASSERT_EQUAL_STRING("preserve-live-backup",
                             readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_TMP_PATH));

    const std::string oversized(SETTINGS_BACKUP_MAX_BYTES + 1u, 'x');
    SerializedSettingsBackupPayload direct;
    direct.data = const_cast<char*>(oversized.data());
    direct.length = oversized.size();
    TEST_ASSERT_FALSE(writeBackupAtomically(&fs, direct));
    direct.data = nullptr;
    TEST_ASSERT_EQUAL_STRING("preserve-live-backup",
                             readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_TMP_PATH));
}

void test_sd_backup_psram_exhaustion_fails_before_clobbering_live_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    writeFileFromString(fs, SETTINGS_BACKUP_PATH, "preserve-live-backup");

    SettingsManager source(storage, profiles);
    SerializedSettingsBackupPayload payload;
    g_mock_heap_caps_fail_all_allocations = true;
    TEST_ASSERT_FALSE(buildSerializedSdBackupPayload(payload, source.get(), profiles, 99));
    g_mock_heap_caps_fail_all_allocations = false;

    TEST_ASSERT_NULL(payload.data);
    TEST_ASSERT_EQUAL_UINT(0u, payload.length);
    TEST_ASSERT_EQUAL_STRING("preserve-live-backup",
                             readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_TMP_PATH));
}

void test_backup_builders_reject_unsafe_persisted_text_without_clobbering_live_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    writeFileFromString(fs, SETTINGS_BACKUP_PATH, "preserve-live-backup");

    SettingsManager source(storage, profiles);
    String unsafeControl("Saved");
    unsafeControl += static_cast<char>(0x01);
    source.mutableSettings().wifiStaSlots[0].ssid = "LegacyNetwork";
    source.mutableSettings().wifiStaSlots[0].label = unsafeControl;

    JsonDocument http;
    const auto httpResult = BackupPayloadBuilder::buildBackupDocument(
        http, source.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 99);
    TEST_ASSERT_FALSE(httpResult.safeToCommit);
    TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(http.size()));
    TEST_ASSERT_FALSE(source.backupToSD());
    TEST_ASSERT_EQUAL_STRING("preserve-live-backup",
                             readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_TMP_PATH));

    String invalidUtf8("V1-");
    invalidUtf8 += static_cast<char>(0xff);
    source.mutableSettings().wifiStaSlots[0].label = "Saved";
    source.mutableSettings().apSSID = invalidUtf8;
    http.clear();
    const auto utf8Result = BackupPayloadBuilder::buildBackupDocument(
        http, source.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 100);
    TEST_ASSERT_FALSE(utf8Result.safeToCommit);
    TEST_ASSERT_EQUAL_UINT32(0u, static_cast<uint32_t>(http.size()));
    TEST_ASSERT_FALSE(source.backupToSD());
    TEST_ASSERT_EQUAL_STRING("preserve-live-backup",
                             readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
}

void test_device_batch_update_skips_noop_persist_and_saves_once_on_change() {
    SettingsManager manager(storage, profiles);

    DeviceSettingsUpdate emptyUpdate;
    manager.applyDeviceSettingsUpdate(emptyUpdate);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    DeviceSettingsUpdate sameValueUpdate;
    sameValueUpdate.hasProxyBLE = true;
    sameValueUpdate.proxyBLE = manager.get().proxyBLE;
    manager.applyDeviceSettingsUpdate(sameValueUpdate);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    DeviceSettingsUpdate changedUpdate;
    changedUpdate.hasProxyBLE = true;
    changedUpdate.proxyBLE = !manager.get().proxyBLE;
    manager.applyDeviceSettingsUpdate(changedUpdate);
    TEST_ASSERT_EQUAL_UINT32(2u, manager.backupRevision());
    TEST_ASSERT_TRUE(activeNamespaceOrEmpty().length() > 0);
}

void test_proxy_mode_disables_obd_setting() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().proxyBLE = false;
    manager.mutableSettings().obdEnabled = true;

    DeviceSettingsUpdate update;
    update.hasProxyBLE = true;
    update.proxyBLE = true;
    TEST_ASSERT_TRUE(manager.applyDeviceSettingsUpdate(update).success);

    TEST_ASSERT_TRUE(manager.get().proxyBLE);
    TEST_ASSERT_FALSE(manager.get().obdEnabled);
    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_TRUE(reloaded.get().proxyBLE);
    TEST_ASSERT_FALSE(reloaded.get().obdEnabled);
}

void test_obd_mode_disables_proxy_setting() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().proxyBLE = true;
    manager.mutableSettings().obdEnabled = false;

    ObdSettingsUpdate update;
    update.hasEnabled = true;
    update.enabled = true;
    TEST_ASSERT_TRUE(manager.applyObdSettingsUpdate(update).success);

    TEST_ASSERT_TRUE(manager.get().obdEnabled);
    TEST_ASSERT_FALSE(manager.get().proxyBLE);
    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_TRUE(reloaded.get().obdEnabled);
    TEST_ASSERT_FALSE(reloaded.get().proxyBLE);
}

void test_load_heals_legacy_proxy_obd_conflict_to_obd_mode() {
    SettingsManager original(storage, profiles);
    original.mutableSettings().proxyBLE = true;
    original.mutableSettings().obdEnabled = true;
    original.save();

    SettingsManager reloaded(storage, profiles);
    reloaded.load();

    TEST_ASSERT_TRUE(reloaded.get().obdEnabled);
    TEST_ASSERT_FALSE(reloaded.get().proxyBLE);
}

void test_backup_restore_heals_legacy_proxy_obd_conflict_to_obd_mode() {
    SettingsManager manager(storage, profiles);

    JsonDocument doc;
    doc["proxyBLE"] = true;
    doc["obdEnabled"] = true;

    const SettingsBackupApplyResult applyResult = manager.applyBackupDocument(doc, false);

    TEST_ASSERT_TRUE(applyResult.success);
    TEST_ASSERT_TRUE(manager.get().obdEnabled);
    TEST_ASSERT_FALSE(manager.get().proxyBLE);
}

void test_audio_shared_fields_update_skips_noop_persist_and_saves_once_on_change() {
    SettingsManager manager(storage, profiles);

    AudioSettingsUpdate emptyUpdate;
    manager.applyAudioSettingsUpdate(emptyUpdate);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    AudioSettingsUpdate sameValueUpdate;
    sameValueUpdate.hasAlertVolumeFadeEnabled = true;
    sameValueUpdate.alertVolumeFadeEnabled = manager.get().alertVolumeFadeEnabled;
    manager.applyAudioSettingsUpdate(sameValueUpdate);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    AudioSettingsUpdate changedUpdate;
    changedUpdate.hasAlertVolumeFadeEnabled = true;
    changedUpdate.alertVolumeFadeEnabled = !manager.get().alertVolumeFadeEnabled;
    manager.applyAudioSettingsUpdate(changedUpdate);
    TEST_ASSERT_EQUAL_UINT32(2u, manager.backupRevision());
    TEST_ASSERT_TRUE(activeNamespaceOrEmpty().length() > 0);
}

void test_display_batch_update_skips_noop_persist_and_saves_once_on_change() {
    SettingsManager manager(storage, profiles);

    DisplaySettingsUpdate emptyUpdate;
    manager.applyDisplaySettingsUpdate(emptyUpdate);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    DisplaySettingsUpdate sameValueUpdate;
    sameValueUpdate.hasColorBogey = true;
    sameValueUpdate.colorBogey = manager.get().colorBogey;
    manager.applyDisplaySettingsUpdate(sameValueUpdate);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    DisplaySettingsUpdate changedUpdate;
    changedUpdate.hasColorBogey = true;
    changedUpdate.colorBogey = static_cast<uint16_t>(manager.get().colorBogey ^ 0x00FFu);
    manager.applyDisplaySettingsUpdate(changedUpdate);
    TEST_ASSERT_EQUAL_UINT32(2u, manager.backupRevision());
    TEST_ASSERT_TRUE(activeNamespaceOrEmpty().length() > 0);
}

void test_immediate_nvs_deferred_backup_mode_survives_reboot_before_backup_writer() {
    SettingsManager manager(storage, profiles);

    DisplaySettingsUpdate update;
    update.hasBrightness = true;
    update.brightness = 77;
    manager.applyDisplaySettingsUpdate(update, SettingsPersistMode::ImmediateNvsDeferredBackup);

    const String activeNs = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(activeNs.length() > 0);
    TEST_ASSERT_EQUAL_UINT32(2u, manager.backupRevision());
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    TEST_ASSERT_EQUAL_UINT8(77, mock_preferences::getUnsigned(activeNs.c_str(), kNvsBrightness, 0));

    SettingsManager reloaded(storage, profiles);
    reloaded.load();

    TEST_ASSERT_EQUAL_UINT8(77, reloaded.get().brightness);
}

void exercise_pending_backup_intent_after_load(bool delayedLoad, bool setterFirst) {
    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.updateBrightness(77);
    TEST_ASSERT_TRUE(source.saveDeferredBackup());
    const String newest = activeNamespaceOrEmpty();
    resetDeferredSettingsBackupStateForTest();
    if (delayedLoad) mock_preferences::set_fail_begin_for_namespace(newest.c_str());
    SettingsManager boot(storage, profiles);
    boot.begin();
    mock_preferences::set_fail_begin_for_namespace(nullptr);
    if (setterFirst) {
        // A no-op does not create a new backup revision to hide the lost intent.
        TEST_ASSERT_TRUE(boot.setStealthEnabled(false).success);
    } else {
        boot.serviceDeferredPersist(2000);
    }
    TEST_ASSERT_EQUAL_UINT8(77, boot.get().brightness);
    TEST_ASSERT_EQUAL_UINT32(source.backupDueRevision(), boot.backupDueRevision());
    TEST_ASSERT_TRUE(boot.deferredBackupPending());
}

void test_normal_load_resumes_pending_backup_intent_without_sd() {
    exercise_pending_backup_intent_after_load(false, false);
}

void test_delayed_service_load_resumes_pending_backup_intent_without_sd() {
    exercise_pending_backup_intent_after_load(true, false);
}

void test_delayed_setter_load_resumes_pending_backup_intent_without_sd() {
    exercise_pending_backup_intent_after_load(true, true);
}

void test_touch_setters_persist_nvs_without_taking_blocking_sd_lock() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);

    manager.setStealthEnabled(true, SettingsPersistMode::ImmediateNvsDeferredBackup);
    manager.setActiveSlot(2, SettingsPersistMode::ImmediateNvsDeferredBackup);

    const String activeNs = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(activeNs.length() > 0);
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    TEST_ASSERT_EQUAL_UINT32(0u, StorageManager::mockSdLockState.blockingAcquireCalls);
    TEST_ASSERT_EQUAL_UINT32(0u, StorageManager::mockSdLockState.tryAcquireCalls);
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_PATH));
    TEST_ASSERT_EQUAL_UINT64(1u, mock_preferences::getUnsigned(activeNs.c_str(), kNvsStealthEnabled, 0));
    TEST_ASSERT_EQUAL_UINT64(2u, mock_preferences::getUnsigned(activeNs.c_str(), kNvsActiveSlot, 0));

    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_TRUE(reloaded.get().stealthEnabled);
    TEST_ASSERT_EQUAL_INT(2, reloaded.get().activeSlot);
}

void test_obd_batch_update_skips_noop_persist_and_defers_one_save_on_change() {
    SettingsManager manager(storage, profiles);

    ObdSettingsUpdate emptyUpdate;
    manager.applyObdSettingsUpdate(emptyUpdate, SettingsPersistMode::Deferred);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_FALSE(manager.deferredPersistPending());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    ObdSettingsUpdate sameValueUpdate;
    sameValueUpdate.hasEnabled = true;
    sameValueUpdate.enabled = manager.get().obdEnabled;
    manager.applyObdSettingsUpdate(sameValueUpdate, SettingsPersistMode::Deferred);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_FALSE(manager.deferredPersistPending());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    ObdSettingsUpdate changedUpdate;
    changedUpdate.hasEnabled = true;
    changedUpdate.enabled = true;
    changedUpdate.hasObdScanWindowMs = true;
    changedUpdate.obdScanWindowMs = 20000;
    changedUpdate.hasObdRetryIntervalMs = true;
    changedUpdate.obdRetryIntervalMs = 150000;
    manager.applyObdSettingsUpdate(changedUpdate, SettingsPersistMode::Deferred);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_TRUE(manager.deferredPersistPending());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());
    TEST_ASSERT_EQUAL_UINT32(20000u, manager.get().obdScanWindowMs);
    TEST_ASSERT_EQUAL_UINT32(150000u, manager.get().obdRetryIntervalMs);

    manager.serviceDeferredPersist(manager.deferredPersistNextAttemptAtMs());
    TEST_ASSERT_EQUAL_UINT32(2u, manager.backupRevision());
    TEST_ASSERT_FALSE(manager.deferredPersistPending());
    TEST_ASSERT_TRUE(activeNamespaceOrEmpty().length() > 0);
}

void test_rename_after_a_separate_slot_edit_preserves_overlays_on_reload() {
    SettingsManager manager(storage, profiles);
    AutoPushSlotUpdate overlay;
    overlay.slot = 0;
    overlay.hasAlertPersist = true;
    overlay.alertPersist = 5;
    overlay.hasPriorityArrowOnly = true;
    overlay.priorityArrowOnly = true;
    TEST_ASSERT_TRUE(manager.applyAutoPushSlotUpdatePersisted(overlay).success);

    AutoPushSlotUpdate rename;
    rename.slot = 0;
    rename.hasName = true;
    rename.name = "RENAMED";
    rename.hasProfileName = true;
    rename.profileName = manager.get().autoPushSlotView(0).config.profileName;
    TEST_ASSERT_TRUE(manager.applyAutoPushSlotUpdatePersisted(rename).success);

    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    const auto slot = reloaded.get().autoPushSlotView(0);
    TEST_ASSERT_EQUAL_STRING("RENAMED", slot.name.c_str());
    TEST_ASSERT_EQUAL_UINT8(5, slot.alertPersist);
    TEST_ASSERT_TRUE(slot.priorityArrow);
}

void test_autopush_slot_batch_update_skips_noop_persist_and_saves_once_on_change() {
    SettingsManager manager(storage, profiles);

    AutoPushSlotUpdate emptyUpdate;
    const auto emptyUpdateResult = manager.applyAutoPushSlotUpdatePersisted(emptyUpdate);
    TEST_ASSERT_TRUE(emptyUpdateResult.success);
    TEST_ASSERT_FALSE(emptyUpdateResult.changed);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    const V1Settings::ConstAutoPushSlotView slot = manager.get().autoPushSlotView(1);

    AutoPushSlotUpdate sameValueUpdate;
    sameValueUpdate.slot = 1;
    sameValueUpdate.hasProfileName = true;
    sameValueUpdate.profileName = slot.config.profileName;
    sameValueUpdate.hasMode = true;
    sameValueUpdate.mode = slot.config.mode;
    const auto sameValueUpdateResult = manager.applyAutoPushSlotUpdatePersisted(sameValueUpdate);
    TEST_ASSERT_TRUE(sameValueUpdateResult.success);
    TEST_ASSERT_FALSE(sameValueUpdateResult.changed);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    AutoPushSlotUpdate changedUpdate;
    changedUpdate.slot = 1;
    changedUpdate.hasProfileName = true;
    changedUpdate.profileName = "Road";
    changedUpdate.hasMode = true;
    changedUpdate.mode = V1_MODE_LOGIC;
    const auto changedUpdateResult = manager.applyAutoPushSlotUpdatePersisted(changedUpdate);
    TEST_ASSERT_TRUE(changedUpdateResult.success);
    TEST_ASSERT_TRUE(changedUpdateResult.changed);
    TEST_ASSERT_EQUAL_UINT32(2u, manager.backupRevision());
    TEST_ASSERT_TRUE(activeNamespaceOrEmpty().length() > 0);
}

void test_autopush_state_batch_update_skips_noop_persist_and_saves_once_on_change() {
    SettingsManager manager(storage, profiles);

    AutoPushStateUpdate emptyUpdate;
    manager.applyAutoPushStateUpdate(emptyUpdate);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    AutoPushStateUpdate sameValueUpdate;
    sameValueUpdate.hasActiveSlot = true;
    sameValueUpdate.activeSlot = manager.get().activeSlot;
    sameValueUpdate.hasEnabled = true;
    sameValueUpdate.enabled = manager.get().autoPushEnabled;
    manager.applyAutoPushStateUpdate(sameValueUpdate);
    TEST_ASSERT_EQUAL_UINT32(1u, manager.backupRevision());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());

    AutoPushStateUpdate changedUpdate;
    changedUpdate.hasActiveSlot = true;
    changedUpdate.activeSlot = 2;
    changedUpdate.hasEnabled = true;
    changedUpdate.enabled = true;
    manager.applyAutoPushStateUpdate(changedUpdate);
    TEST_ASSERT_EQUAL_UINT32(2u, manager.backupRevision());
    TEST_ASSERT_TRUE(activeNamespaceOrEmpty().length() > 0);
}

void test_partial_recovery_restores_both_speed_mute_fields() {
    // The partial-recovery branch in checkAndRestoreFromSD previously restored
    // speedMuteThresholdMph but not speedMuteHysteresisMph.  Verify both fields
    // are recovered when restoreFromSD fails (mutex blocked) but a valid SD
    // backup exists.
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    // Build and write a backup with non-default speed-mute values.
    SettingsManager source(storage, profiles);
    V1Settings& src = source.mutableSettings();
    makeCurrentV21Source(src);
    src.speedMuteEnabled = true;
    src.speedMuteThresholdMph = 45;
    src.speedMuteHysteresisMph = 7;

    SerializedSettingsBackupPayload payload;
    TEST_ASSERT_TRUE(buildSerializedSdBackupPayload(
        payload, source.get(), profiles, 5000));
    TEST_ASSERT_TRUE(writeBackupAtomically(&fs, payload));
    releaseSerializedSettingsBackupPayload(payload);

    // Fresh target: NVS empty → checkNeedsRestore() returns true.
    // Block the SD mutex so restoreFromSD() fails and partial-recovery runs.
    StorageManager::resetMockSdLockState();
    StorageManager::mockSdLockState.failNextBlockingLock = true;

    SettingsManager target(storage, profiles);
    target.checkAndRestoreFromSD();

    TEST_ASSERT_EQUAL_UINT8(45, target.get().speedMuteThresholdMph);
    TEST_ASSERT_EQUAL_UINT8(7, target.get().speedMuteHysteresisMph);
}

void test_critical_recovery_late_persist_failure_rolls_back_settings_and_credentials() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 31;
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "old-net", "old-secret", "Old", 0));
    V1Settings before = manager.get();
    const std::string secretBefore = readFileToString(fs, WIFI_CLIENT_SD_SECRET_PATH);

    JsonDocument backup;
    backup["brightness"] = 88;
    backup["wifiClientEnabled"] = false;
    JsonObject slot = backup["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "new-net";
    slot["label"] = "New";
    slot["passwordObf"] = encodeObfuscatedForStorage("new-secret");
    slot["priority"] = 0;
    slot["lastSuccessfulAtMs"] = 7;

    int persistCalls = 0;
    const bool applied = applyBackupCriticalFieldsAtomically(
        backup, manager.mutableSettings(), storage,
        [](void* ctx) {
            ++*static_cast<int*>(ctx);
            return false;
        }, &persistCalls);

    TEST_ASSERT_FALSE(applied);
    TEST_ASSERT_EQUAL_INT(1, persistCalls);
    assertSettingsEqual(before, manager.get());
    TEST_ASSERT_EQUAL_STRING("old-secret", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING(secretBefore.c_str(),
                             readFileToString(fs, WIFI_CLIENT_SD_SECRET_PATH).c_str());
}

void test_sd_backup_builder_rejects_dangling_profile_assignment() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager source(storage, profiles);
    V1Settings& src = source.mutableSettings();
    src.activeSlot = 99;
    src.slot0_default.profileName = "A-profile-name-that-is-deliberately-longer-than-the-storage-contract-allows";

    SerializedSettingsBackupPayload payload;
    TEST_ASSERT_FALSE(buildSerializedSdBackupPayload(payload, source.get(), profiles, 5000));
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_PATH));
}

void test_restore_pending_survives_no_sd_save_and_sd_backup_wins_next_boot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager source(storage, profiles);
    V1Settings& sourceSettings = source.mutableSettings();
    makeCurrentV21Source(sourceSettings);
    sourceSettings.apSSID = "SD-Rig";
    sourceSettings.proxyName = "SD-Proxy";
    sourceSettings.proxyDisplayLabel = "SD label";
    sourceSettings.brightness = 88;
    sourceSettings.autoPushEnabled = true;
    sourceSettings.slot0_default.profileName = "Road";
    V1Profile road("Road");
    road.detector.modePolicy = V1ModePolicy::Value;
    road.detector.mode = V1_MODE_LOGIC;
    for (int i = 0; i < 6; ++i) {
        road.settings.bytes[i] = static_cast<uint8_t>(i + 1);
    }
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);

    SerializedSettingsBackupPayload payload;
    TEST_ASSERT_TRUE(buildSerializedSdBackupPayload(
        payload, source.get(), profiles, 5000));
    TEST_ASSERT_TRUE(writeBackupAtomically(&fs, payload));
    releaseSerializedSettingsBackupPayload(payload);

    JsonDocument originalBackup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, originalBackup));
    TEST_ASSERT_EQUAL_INT(88, originalBackup["brightness"].as<int>());
    TEST_ASSERT_EQUAL_STRING("SD-Rig", originalBackup["apSSID"].as<const char*>());

    // Clean-flash + no SD: settings restore is detected, but there is no SD
    // available yet.  A later shutdown/user-save must not promote factory
    // defaults to authoritative NVS.
    mock_preferences::reset();
    storage.reset();
    profiles = V1ProfileManager();

    SettingsManager noSdBoot(storage, profiles);
    noSdBoot.begin();
    noSdBoot.save();

    const String provisionalNs = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(provisionalNs.length() > 0);
    TEST_ASSERT_TRUE(
        mock_preferences::namespaceHasKey(provisionalNs.c_str(), kNvsRestorePending));
    TEST_ASSERT_TRUE(
        mock_preferences::getUnsigned(provisionalNs.c_str(), kNvsRestorePending, 0) != 0);

    // If SD appears while restore is still pending, a backup write from the
    // provisional/default NVS must refuse to overwrite the user's SD backup.
    storage.setFilesystem(&fs, true);
    SettingsManager pendingWriter(storage, profiles);
    pendingWriter.load();
    pendingWriter.mutableSettings().apSSID = "Factory-Default";
    pendingWriter.mutableSettings().brightness = 200;
    TEST_ASSERT_FALSE(pendingWriter.backupToSD());

    JsonDocument preservedBackup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, preservedBackup));
    TEST_ASSERT_EQUAL_INT(88, preservedBackup["brightness"].as<int>());
    TEST_ASSERT_EQUAL_STRING("SD-Rig", preservedBackup["apSSID"].as<const char*>());

    // Next boot with SD follows the real order: settings load before storage,
    // then checkAndRestoreFromSD runs after the SD/profile layer is mounted.
    storage.reset();
    profiles = V1ProfileManager();

    SettingsManager bootWithSd(storage, profiles);
    bootWithSd.begin();

    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    TEST_ASSERT_TRUE(bootWithSd.checkAndRestoreFromSD());

    const V1Settings& restored = bootWithSd.get();
    TEST_ASSERT_EQUAL_STRING("SD-Rig", restored.apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("SD-Proxy", restored.proxyName.c_str());
    TEST_ASSERT_EQUAL_STRING("SD label", restored.proxyDisplayLabel.c_str());
    TEST_ASSERT_EQUAL_UINT8(88, restored.brightness);
    TEST_ASSERT_TRUE(restored.autoPushEnabled);
    TEST_ASSERT_EQUAL_STRING("Road", restored.slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_INT(V1_MODE_UNKNOWN, restored.slot0_default.mode);
    V1Profile restoredRoad;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", restoredRoad));
    TEST_ASSERT_EQUAL_INT(V1ModePolicy::Value, restoredRoad.detector.modePolicy);
    TEST_ASSERT_EQUAL_UINT8(V1_MODE_LOGIC, restoredRoad.detector.mode);

    const String restoredNs = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(restoredNs.length() > 0);
    TEST_ASSERT_FALSE(
        mock_preferences::namespaceHasKey(restoredNs.c_str(), kNvsRestorePending));

    JsonDocument refreshedBackup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, refreshedBackup));
    TEST_ASSERT_EQUAL_INT(88, refreshedBackup["brightness"].as<int>());
    TEST_ASSERT_EQUAL_STRING("SD-Rig", refreshedBackup["apSSID"].as<const char*>());
}

void test_gps_fields_round_trip_through_backup_and_restore() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager source(storage, profiles);
    V1Settings& src = source.mutableSettings();
    makeCurrentV21Source(src);
    src.gpsEnabled = true;
    src.gpsBaud = 38400;

    SerializedSettingsBackupPayload payload;
    TEST_ASSERT_TRUE(buildSerializedSdBackupPayload(
        payload, source.get(), profiles, 5000));
    TEST_ASSERT_TRUE(writeBackupAtomically(&fs, payload));
    releaseSerializedSettingsBackupPayload(payload);

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_TRUE(backupDoc["turnOffDisplay"].isNull());
    TEST_ASSERT_TRUE(backupDoc["gpsEnablePinActiveHigh"].isNull());
    TEST_ASSERT_EQUAL_HEX16(backupDoc["colorWiFiConnected"].as<uint16_t>(),
                            backupDoc["colorWiFiIcon"].as<uint16_t>());

    SettingsManager target(storage, profiles);
    TEST_ASSERT_TRUE(target.restoreFromSD());

    TEST_ASSERT_TRUE(target.get().gpsEnabled);
    TEST_ASSERT_EQUAL_UINT32(38400u, target.get().gpsBaud);
}

void test_voice_fields_round_trip_through_sd_backup_and_restore() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager source(storage, profiles);
    V1Settings& src = source.mutableSettings();
    makeCurrentV21Source(src);
    src.voiceAlertMode = VOICE_MODE_FREQ_ONLY;
    src.voiceDirectionEnabled = false;
    src.announceBogeyCount = false;
    src.muteVoiceIfVolZero = true;
    src.voiceVolume = 42;
    src.announceSecondaryAlerts = true;
    src.secondaryLaser = false;
    src.secondaryKa = false;
    src.secondaryK = true;
    src.secondaryX = true;
    src.speedMuteVoice = false;

    SerializedSettingsBackupPayload payload;
    TEST_ASSERT_TRUE(buildSerializedSdBackupPayload(
        payload, source.get(), profiles, 5000));
    TEST_ASSERT_TRUE(writeBackupAtomically(&fs, payload));
    releaseSerializedSettingsBackupPayload(payload);

    JsonDocument backupDoc;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupDoc));
    TEST_ASSERT_EQUAL_INT(VOICE_MODE_FREQ_ONLY, backupDoc["voiceAlertMode"].as<int>());
    TEST_ASSERT_FALSE(backupDoc["voiceDirectionEnabled"].as<bool>());
    TEST_ASSERT_FALSE(backupDoc["announceBogeyCount"].as<bool>());
    TEST_ASSERT_TRUE(backupDoc["muteVoiceIfVolZero"].as<bool>());
    TEST_ASSERT_EQUAL_UINT8(42, backupDoc["voiceVolume"].as<uint8_t>());
    TEST_ASSERT_TRUE(backupDoc["announceSecondaryAlerts"].as<bool>());
    TEST_ASSERT_FALSE(backupDoc["secondaryLaser"].as<bool>());
    TEST_ASSERT_FALSE(backupDoc["secondaryKa"].as<bool>());
    TEST_ASSERT_TRUE(backupDoc["secondaryK"].as<bool>());
    TEST_ASSERT_TRUE(backupDoc["secondaryX"].as<bool>());
    TEST_ASSERT_FALSE(backupDoc["speedMuteVoice"].as<bool>());

    SettingsManager target(storage, profiles);
    TEST_ASSERT_TRUE(target.restoreFromSD());

    const V1Settings& restored = target.get();
    TEST_ASSERT_EQUAL_INT(VOICE_MODE_FREQ_ONLY, restored.voiceAlertMode);
    TEST_ASSERT_FALSE(restored.voiceDirectionEnabled);
    TEST_ASSERT_FALSE(restored.announceBogeyCount);
    TEST_ASSERT_TRUE(restored.muteVoiceIfVolZero);
    TEST_ASSERT_EQUAL_UINT8(42, restored.voiceVolume);
    TEST_ASSERT_TRUE(restored.announceSecondaryAlerts);
    TEST_ASSERT_FALSE(restored.secondaryLaser);
    TEST_ASSERT_FALSE(restored.secondaryKa);
    TEST_ASSERT_TRUE(restored.secondaryK);
    TEST_ASSERT_TRUE(restored.secondaryX);
    TEST_ASSERT_FALSE(restored.speedMuteVoice);
}

void test_gps_fields_partial_recovery() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));

    SettingsManager source(storage, profiles);
    V1Settings& src = source.mutableSettings();
    makeCurrentV21Source(src);
    src.gpsEnabled = true;
    src.gpsBaud = 115200;

    SerializedSettingsBackupPayload payload;
    TEST_ASSERT_TRUE(buildSerializedSdBackupPayload(
        payload, source.get(), profiles, 5000));
    TEST_ASSERT_TRUE(writeBackupAtomically(&fs, payload));
    releaseSerializedSettingsBackupPayload(payload);

    StorageManager::resetMockSdLockState();
    StorageManager::mockSdLockState.failNextBlockingLock = true;

    SettingsManager target(storage, profiles);
    target.checkAndRestoreFromSD();

    TEST_ASSERT_TRUE(target.get().gpsEnabled);
    TEST_ASSERT_EQUAL_UINT32(115200u, target.get().gpsBaud);
}

void test_gps_device_batch_update_saves_all_live_fields() {
    SettingsManager manager(storage, profiles);

    DeviceSettingsUpdate update{};
    update.hasGpsEnabled = true;
    update.gpsEnabled = true;
    update.hasGpsBaud = true;
    update.gpsBaud = 38400;
    manager.applyDeviceSettingsUpdate(update, SettingsPersistMode::Deferred);

    TEST_ASSERT_TRUE(manager.get().gpsEnabled);
    TEST_ASSERT_EQUAL_UINT32(38400u, manager.get().gpsBaud);
}

void test_v18_backup_eight_segment_theme_collapses_to_six() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    JsonDocument doc;
    doc["_version"] = 18;
    JsonObject unusedWifiSlot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    unusedWifiSlot["index"] = 2;
    unusedWifiSlot["ssid"] = "";
    unusedWifiSlot["priority"] = 2;
    const uint16_t segments[8] = {0x1001, 0x1002, 0x1003, 0x1004, 0x1005, 0x1006, 0x1007, 0x1008};
    for (int i = 0; i < 8; ++i) {
        char key[16];
        std::snprintf(key, sizeof(key), "colorBarS%d", i + 1);
        doc[key] = segments[i];
    }

    TEST_ASSERT_TRUE(manager.applyBackupDocument(doc, false).success);
    const uint16_t expected[6] = {0x1001, 0x1002, 0x1004, 0x1005, 0x1007, 0x1008};
    for (int i = 0; i < 6; ++i) {
        TEST_ASSERT_EQUAL_UINT16(expected[i], manager.get().colorBars[i]);
    }
}

void test_v19_backup_direct_colors_win_over_compatibility_shadow() {
    SettingsManager manager(storage, profiles);
    JsonDocument doc;
    doc["_version"] = 19;
    for (int i = 0; i < 6; ++i) {
        char key[16];
        std::snprintf(key, sizeof(key), "colorBar%d", i + 1);
        doc[key] = static_cast<uint16_t>(0x1100 + i);
    }
    doc["colorBarS1"] = 0xAAAA;
    doc["colorBarS8"] = 0xBBBB;

    TEST_ASSERT_TRUE(manager.applyBackupDocument(doc, false).success);
    for (int i = 0; i < 6; ++i) {
        TEST_ASSERT_EQUAL_UINT16(static_cast<uint16_t>(0x1100 + i), manager.get().colorBars[i]);
    }
}

void test_profile_delete_reconciliation_clears_all_slots_and_survives_reload() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    profiles = V1ProfileManager();
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "Road";
    manager.mutableSettings().slot1_highway.profileName = "Road";
    manager.mutableSettings().slot2_comfort.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    V1Profile road("Road");
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    TEST_ASSERT_TRUE(manager.deleteProfileAndReferences("Road").success());
    TEST_ASSERT_EQUAL(ProfileStorageStatus::NotFound, profiles.loadProfileResult("Road", road).status);
    TEST_ASSERT_EQUAL_STRING("", manager.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING("", manager.get().slot1_highway.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING("", manager.get().slot2_comfort.profileName.c_str());

    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_EQUAL_STRING("", reloaded.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING("", reloaded.get().slot1_highway.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING("", reloaded.get().slot2_comfort.profileName.c_str());
}

void test_delete_clears_only_dependent_volume_overrides_before_reassignment() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    for (const char* name : {"Road", "City"}) {
        V1Profile profile(name);
        profile.detector.volumePolicy = V1VolumePolicy::Temporary;
        profile.detector.mainVolume = 7;
        profile.detector.mutedVolume = 2;
        TEST_ASSERT_TRUE(profiles.saveProfile(profile).success);
    }
    for (int index = 0; index < 3; ++index) {
        auto slot = manager.mutableSettings().autoPushSlotView(index);
        slot.config.profileName = index == 1 ? "City" : "Road";
        slot.volumeOverride = true;
        slot.volume = 6;
        slot.muteVolume = 2;
        slot.darkModeOverride = slot.darkMode = true;
        slot.alertPersist = 4;
    }
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    mock_preferences::set_fail_writes_for_key(kNvsSlot0VolumeOverride);
    const auto failed = manager.deleteProfileAndReferences("Road");
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_FALSE(failed.success());
    TEST_ASSERT_TRUE(manager.getSlotVolumeOverride(0));
    TEST_ASSERT_EQUAL_STRING("Road", manager.getSlot(0).profileName.c_str());

    TEST_ASSERT_TRUE(manager.deleteProfileAndReferences("Road").success());
    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    for (int index : {0, 2}) {
        const auto slot = reloaded.get().autoPushSlotView(index);
        TEST_ASSERT_EQUAL_STRING("", slot.config.profileName.c_str());
        TEST_ASSERT_FALSE(slot.volumeOverride);
        TEST_ASSERT_EQUAL_UINT8(0xFF, slot.volume);
        TEST_ASSERT_EQUAL_UINT8(0xFF, slot.muteVolume);
        TEST_ASSERT_TRUE(slot.darkModeOverride && slot.darkMode);
        TEST_ASSERT_EQUAL_UINT8(4, slot.alertPersist);
    }
    TEST_ASSERT_EQUAL_STRING("City", reloaded.getSlot(1).profileName.c_str());
    TEST_ASSERT_TRUE(reloaded.getSlotVolumeOverride(1));
    TEST_ASSERT_EQUAL_UINT8(6, reloaded.getSlotVolume(1));
    TEST_ASSERT_EQUAL_UINT8(2, reloaded.getSlotMuteVolume(1));

    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    AutoPushSlotUpdate assign;
    assign.slot = 0;
    assign.hasProfileName = true;
    assign.profileName = "Road";
    TEST_ASSERT_TRUE(reloaded.applyAutoPushSlotUpdatePersisted(assign).success);
    TEST_ASSERT_FALSE(reloaded.getSlotVolumeOverride(0));
}

void verify_healthy_nvs_recovers_referenced_profile(bool usePreviousBackup) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    profiles = V1ProfileManager();
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.inTheBox.bands[2] = {true, true};
    road.inTheBox.boxes[2] = {true, 23900, 23900};
    for (int i = 0; i < 6; ++i) road.settings.bytes[i] = static_cast<uint8_t>(40 + i);
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);

    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(source.save());
    if (usePreviousBackup) {
        if (fs.exists(SETTINGS_BACKUP_PREV_PATH)) fs.remove(SETTINGS_BACKUP_PREV_PATH);
        TEST_ASSERT_TRUE(fs.rename(SETTINGS_BACKUP_PATH, SETTINGS_BACKUP_PREV_PATH));
    }
    TEST_ASSERT_TRUE(fs.remove("/v1profiles/Road.json"));
    fs.remove("/v1profiles/Road.json.meta");

    SettingsManager healthyBoot(storage, profiles);
    healthyBoot.load();
    TEST_ASSERT_FALSE(healthyBoot.checkAndRestoreFromSD());
    V1Profile recovered;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", recovered));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(road.settings.bytes, recovered.settings.bytes, 6);
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(road.inTheBox, recovered.inTheBox));
}

void test_healthy_nvs_recovers_referenced_profile_from_primary_backup() {
    verify_healthy_nvs_recovers_referenced_profile(false);
}

void test_healthy_nvs_recovers_referenced_profile_from_previous_backup() {
    verify_healthy_nvs_recovers_referenced_profile(true);
}

void exercise_delayed_nvs_profile_recovery(bool setterFirst, SettingsPersistMode persistMode) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(source.save());
    const String newest = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(fs.remove("/v1profiles/Road.json"));
    fs.remove("/v1profiles/Road.json.meta");

    mock_preferences::set_fail_begin_for_namespace(newest.c_str());
    SettingsManager boot(storage, profiles);
    boot.begin();
    boot.checkAndRestoreFromSD();
    boot.migrateAutoPushProfilesToV2();
    boot.validateProfileReferences(profiles);
    TEST_ASSERT_EQUAL_UINT32(0, boot.recoveryRevision());
    mock_preferences::set_fail_begin_for_namespace(nullptr);

    if (setterFirst) {
        // Both an immediate backup and a later deferred commit must preserve
        // the recovery source and include the recovered profile.
        TEST_ASSERT_TRUE(boot.setStealthEnabled(true, persistMode).success);
    } else {
        boot.serviceDeferredPersist(2000);
    }
    V1Profile recovered;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", recovered));
    TEST_ASSERT_EQUAL_STRING("Road", boot.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_UINT32(1, boot.recoveryRevision());
    TEST_ASSERT_EQUAL(setterFirst, boot.get().stealthEnabled);
    boot.serviceDeferredPersist(3000);
    TEST_ASSERT_EQUAL_UINT32(1, boot.recoveryRevision());
    TEST_ASSERT_TRUE(boot.setStealthEnabled(true).success);
    TEST_ASSERT_EQUAL_UINT32(1, boot.recoveryRevision());
    SettingsManager reboot(storage, profiles);
    reboot.load();
    TEST_ASSERT_TRUE(reboot.get().stealthEnabled);
    TEST_ASSERT_EQUAL_STRING("Road", reboot.get().slot0_default.profileName.c_str());
}

void test_setter_first_nvs_recovery_completes_profile_reconciliation_before_mutation() {
    exercise_delayed_nvs_profile_recovery(true, SettingsPersistMode::Deferred);
}

void test_immediate_setter_recovery_preserves_missing_profile_backup() {
    exercise_delayed_nvs_profile_recovery(true, SettingsPersistMode::Immediate);
}

void test_service_first_nvs_recovery_completes_profile_reconciliation_once() {
    exercise_delayed_nvs_profile_recovery(false, SettingsPersistMode::Deferred);
}

void test_delayed_nvs_recovery_retries_unavailable_profile_source_before_mutation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(source.save());
    const String newest = activeNamespaceOrEmpty();
    TEST_ASSERT_TRUE(fs.remove("/v1profiles/Road.json"));
    fs.remove("/v1profiles/Road.json.meta");
    const std::string backupBefore = readFileToString(fs, SETTINGS_BACKUP_PATH);
    mock_preferences::set_fail_begin_for_namespace(newest.c_str());
    SettingsManager boot(storage, profiles);
    boot.begin();
    mock_preferences::set_fail_begin_for_namespace(nullptr);

    fs::mock_fail_next_read_open(SETTINGS_BACKUP_PATH);
    TEST_ASSERT_FALSE(boot.setStealthEnabled(true).success);
    TEST_ASSERT_FALSE(boot.get().stealthEnabled);
    TEST_ASSERT_EQUAL_UINT32(0, boot.recoveryRevision());
    TEST_ASSERT_EQUAL_STRING(backupBefore.c_str(), readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
    boot.serviceDeferredPersist(3000);
    V1Profile recovered;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", recovered));
    TEST_ASSERT_EQUAL_UINT32(1, boot.recoveryRevision());
    TEST_ASSERT_TRUE(boot.setStealthEnabled(true).success);
    TEST_ASSERT_EQUAL_UINT32(1, boot.recoveryRevision());
}

enum class ProfileRecoveryFailure { BackupRead, StorageLock, ProfileWrite };

void verify_incomplete_profile_recovery_preserves_boot_assignment(ProfileRecoveryFailure failure,
                                                                 bool retryWithoutBackup = false) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.settings.bytes[0] = 43;
    road.inTheBox.bands[2] = {true, true};
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("City")).success);

    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.mutableSettings().slot0_default.profileName = "Road";
    source.mutableSettings().slot1_highway.profileName = "City";
    TEST_ASSERT_TRUE(source.save());
    const std::string backupBefore = readFileToString(fs, SETTINGS_BACKUP_PATH);
    TEST_ASSERT_FALSE(backupBefore.empty());
    TEST_ASSERT_TRUE(fs.remove("/v1profiles/Road.json"));
    fs.remove("/v1profiles/Road.json.meta");

    SettingsManager boot(storage, profiles);
    boot.load();
    switch (failure) {
    case ProfileRecoveryFailure::BackupRead:
        fs::mock_fail_next_read_open(SETTINGS_BACKUP_PATH);
        break;
    case ProfileRecoveryFailure::StorageLock:
        StorageManager::mockSdLockState.failNextBlockingLock = true;
        break;
    case ProfileRecoveryFailure::ProfileWrite:
        fs::mock_set_fs_write_budget(0);
        break;
    }
    TEST_ASSERT_FALSE(boot.checkAndRestoreFromSD());
    fs::mock_reset_fs_write_budget();
    // Both normal and maintenance boot perform these calls even when the SD
    // recovery call above returns false. Another intact profile keeps the
    // catalog nonempty, exercising destructive missing-reference validation.
    TEST_ASSERT_FALSE(boot.migrateAutoPushProfilesToV2());
    boot.validateProfileReferences(profiles);
    TEST_ASSERT_EQUAL_STRING("Road", boot.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING("City", boot.get().slot1_highway.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING(backupBefore.c_str(), readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_EQUAL_STRING("Road", reloaded.get().slot0_default.profileName.c_str());

    if (retryWithoutBackup) {
        TEST_ASSERT_TRUE(fs.remove(SETTINGS_BACKUP_PATH));
        fs.remove(SETTINGS_BACKUP_PREV_PATH);
    }
    // Normal periodic servicing retries SD-only recovery without a reboot or
    // an explicit restore request. Profile repair must not restart sensors.
    TEST_ASSERT_TRUE(boot.recoveryPending());
    boot.serviceDeferredPersist(3000);
    TEST_ASSERT_FALSE(boot.recoveryPending());
    TEST_ASSERT_EQUAL_UINT32(0, boot.recoveryRevision());
    // The service has already validated and removed a conclusively missing
    // reference, so a subsequent migration sees a consistent catalog.
    TEST_ASSERT_TRUE(boot.migrateAutoPushProfilesToV2());
    boot.validateProfileReferences(profiles);
    SettingsManager afterRetry(storage, profiles);
    afterRetry.load();
    TEST_ASSERT_EQUAL_STRING(retryWithoutBackup ? "" : "Road",
                             afterRetry.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING("City", afterRetry.get().slot1_highway.profileName.c_str());
    if (!retryWithoutBackup) {
        V1Profile recovered;
        TEST_ASSERT_TRUE(profiles.loadProfile("Road", recovered));
        TEST_ASSERT_EQUAL_UINT8_ARRAY(road.settings.bytes, recovered.settings.bytes, 6);
        TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(road.inTheBox, recovered.inTheBox));
    }
}

void test_boot_backup_read_failure_preserves_assignment_until_recovery_retry() {
    verify_incomplete_profile_recovery_preserves_boot_assignment(ProfileRecoveryFailure::BackupRead);
}

void test_boot_storage_lock_failure_preserves_assignment_until_recovery_retry() {
    verify_incomplete_profile_recovery_preserves_boot_assignment(ProfileRecoveryFailure::StorageLock);
}

void test_boot_profile_recovery_write_failure_preserves_assignment_until_retry() {
    verify_incomplete_profile_recovery_preserves_boot_assignment(ProfileRecoveryFailure::ProfileWrite);
}

void test_recovery_retry_allows_reference_cleanup_when_backups_are_conclusively_absent() {
    verify_incomplete_profile_recovery_preserves_boot_assignment(ProfileRecoveryFailure::BackupRead, true);
}

void test_legacy_migration_waits_for_missing_profile_backup_recovery() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("City")).success);
    SettingsManager source(storage, profiles);
    source.mutableSettings().autoPushProfileSchemaVersion = 0;
    source.mutableSettings().slot0_default.profileName = "Road";
    source.mutableSettings().slot0_default.mode = V1_MODE_LOGIC;
    source.mutableSettings().slot0Volume = 0;
    source.mutableSettings().slot0MuteVolume = 0;
    source.mutableSettings().slot1_highway.profileName = "City";
    TEST_ASSERT_TRUE(source.saveDeferredBackup());
    // Current backups require completed profile migration. Supply the actual
    // older backup representation that an upgrading device can recover from.
    writeFileFromString(fs, SETTINGS_BACKUP_PATH,
                        "{\"_type\":\"v1simple_sd_backup\",\"_version\":20,\"brightness\":125,"
                        "\"profiles\":[{\"name\":\"Road\",\"description\":\"legacy detector choices\","
                        "\"bytes\":[191,225,242,115,165,90]}]}");
    JsonDocument verifiedBackup;
    TEST_ASSERT_TRUE(parseBackupFile(&fs, SETTINGS_BACKUP_PATH, verifiedBackup));
    const std::string backupBefore = readFileToString(fs, SETTINGS_BACKUP_PATH);

    SettingsManager boot(storage, profiles);
    boot.load();
    fs::mock_fail_next_read_open(SETTINGS_BACKUP_PATH);
    TEST_ASSERT_FALSE(boot.checkAndRestoreFromSD());
    TEST_ASSERT_FALSE(boot.migrateAutoPushProfilesToV2());
    boot.validateProfileReferences(profiles);
    TEST_ASSERT_EQUAL_STRING("Road", boot.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_UINT8(0, boot.get().autoPushProfileSchemaVersion);
    TEST_ASSERT_EQUAL_STRING(backupBefore.c_str(), readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_EQUAL_STRING("Road", reloaded.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_UINT8(0, reloaded.get().autoPushProfileSchemaVersion);

    TEST_ASSERT_FALSE(boot.checkAndRestoreFromSD());
    TEST_ASSERT_TRUE(boot.migrateAutoPushProfilesToV2());
    boot.validateProfileReferences(profiles);
    SettingsManager afterRetry(storage, profiles);
    afterRetry.load();
    TEST_ASSERT_EQUAL_STRING("Road", afterRetry.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_UINT8(V1_PROFILE_SCHEMA_VERSION, afterRetry.get().autoPushProfileSchemaVersion);
    V1Profile recovered;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", recovered));
    const uint8_t expectedBytes[6] = {191, 225, 242, 115, 165, 90};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expectedBytes, recovered.settings.bytes, 6);
    TEST_ASSERT_EQUAL(V1UserSettingsPolicy::Value, recovered.detector.userSettingsPolicy);
    TEST_ASSERT_EQUAL(V1ModePolicy::Value, recovered.detector.modePolicy);
    TEST_ASSERT_EQUAL_UINT8(V1_MODE_LOGIC, recovered.detector.mode);
    TEST_ASSERT_EQUAL(V1VolumePolicy::Temporary, recovered.detector.volumePolicy);
    TEST_ASSERT_EQUAL_UINT8(0, recovered.detector.mainVolume);
    TEST_ASSERT_EQUAL_UINT8(0, recovered.detector.mutedVolume);
}

void test_enabled_setter_rolls_back_ram_and_reboot_state_on_persist_failure() {
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    mock_preferences::set_fail_writes_for_key(kNvsWifiClientEnabled);
    const SettingsPersistResult result = manager.setWifiClientEnabled(true);
    mock_preferences::set_fail_writes_for_key(nullptr);

    TEST_ASSERT_FALSE(result.success);
    TEST_ASSERT_TRUE(result.changed);
    TEST_ASSERT_FALSE(manager.get().wifiClientEnabled);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_FALSE(rebooted.get().wifiClientEnabled);
}

void test_autopush_activation_rolls_back_ram_and_reboot_state_on_persist_failure() {
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const int priorSlot = manager.get().activeSlot;
    const bool priorEnabled = manager.get().autoPushEnabled;
    AutoPushStateUpdate update;
    update.hasActiveSlot = true;
    update.activeSlot = 2;
    update.hasEnabled = true;
    update.enabled = !priorEnabled;

    mock_preferences::set_fail_writes_for_key(kNvsActiveSlot);
    const SettingsPersistResult result = manager.applyAutoPushStateUpdate(
        update, SettingsPersistMode::ImmediateNvsDeferredBackup);
    mock_preferences::set_fail_writes_for_key(nullptr);

    TEST_ASSERT_FALSE(result.success);
    TEST_ASSERT_EQUAL_INT(priorSlot, manager.get().activeSlot);
    TEST_ASSERT_EQUAL(priorEnabled, manager.get().autoPushEnabled);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_INT(priorSlot, rebooted.get().activeSlot);
    TEST_ASSERT_EQUAL(priorEnabled, rebooted.get().autoPushEnabled);
}

void test_lost_selector_chooses_newest_committed_generation() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 41;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.mutableSettings().brightness = 99;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_TRUE(meta.remove(kNvsMetaActive));
    meta.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(99, rebooted.get().brightness);
}

void test_uncommitted_higher_generation_is_ignored_when_selector_is_lost() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 41;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.mutableSettings().brightness = 99;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const String committedNamespace = activeNamespaceOrEmpty();
    const String stagedNamespace = stagingNamespaceFor(committedNamespace);

    Preferences staged;
    TEST_ASSERT_TRUE(staged.begin(stagedNamespace.c_str(), false));
    TEST_ASSERT_GREATER_THAN(0, staged.putUInt(kNvsSettingsGeneration, 999));
    TEST_ASSERT_GREATER_THAN(0, staged.putUInt(kNvsCommittedGeneration, 0));
    staged.end();
    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_TRUE(meta.remove(kNvsMetaActive));
    meta.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(99, rebooted.get().brightness);
}

void test_selector_cannot_commit_a_higher_uncommitted_generation() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 41;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.mutableSettings().brightness = 99;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const String committedNamespace = activeNamespaceOrEmpty();
    const String interruptedNamespace = stagingNamespaceFor(committedNamespace);

    // Model reset after the selector cache moved but before commitGen landed.
    Preferences interrupted;
    TEST_ASSERT_TRUE(interrupted.begin(interruptedNamespace.c_str(), false));
    TEST_ASSERT_GREATER_THAN(0, interrupted.putUChar(kNvsBrightness, 17));
    TEST_ASSERT_GREATER_THAN(0, interrupted.putUInt(kNvsSettingsGeneration, 999));
    TEST_ASSERT_GREATER_THAN(0, interrupted.putUInt(kNvsCommittedGeneration, 0));
    interrupted.end();
    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, interruptedNamespace));
    meta.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(99, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING(committedNamespace.c_str(), activeNamespaceOrEmpty().c_str());
    TEST_ASSERT_EQUAL_UINT32(
        0u, mock_preferences::getUnsigned(interruptedNamespace.c_str(), kNvsCommittedGeneration, 0));
}

void test_first_migration_staging_copy_is_not_committed_by_selector() {
    writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 41, SETTINGS_VERSION - 1);
    writeHealthySettingsCopy(SETTINGS_NS_A, 99, SETTINGS_VERSION);
    Preferences staged;
    TEST_ASSERT_TRUE(staged.begin(SETTINGS_NS_A, false));
    TEST_ASSERT_GREATER_THAN(0, staged.putUInt(kNvsSettingsGeneration, 1));
    staged.end();
    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, SETTINGS_NS_A));
    meta.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();

    TEST_ASSERT_EQUAL_UINT8(41, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_UINT32(
        0u, mock_preferences::getUnsigned(SETTINGS_NS_A, kNvsCommittedGeneration, 0));
}

void test_first_migration_staging_copy_is_not_committed_without_selector() {
    writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 41, SETTINGS_VERSION - 1);
    writeHealthySettingsCopy(SETTINGS_NS_A, 99, SETTINGS_VERSION);
    Preferences staged;
    TEST_ASSERT_TRUE(staged.begin(SETTINGS_NS_A, false));
    TEST_ASSERT_GREATER_THAN(0, staged.putUInt(kNvsSettingsGeneration, 1));
    staged.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();

    TEST_ASSERT_EQUAL_UINT8(41, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_UINT32(
        0u, mock_preferences::getUnsigned(SETTINGS_NS_A, kNvsCommittedGeneration, 0));
}

void test_generationless_ab_copy_is_adopted_as_legacy() {
    writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 41, SETTINGS_VERSION);
    writeHealthySettingsCopy(SETTINGS_NS_A, 73, SETTINGS_VERSION);
    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, SETTINGS_NS_A));
    meta.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();

    TEST_ASSERT_EQUAL_UINT8(73, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_UINT32(
        1u, mock_preferences::getUnsigned(SETTINGS_NS_A, kNvsSettingsGeneration, 0));
    TEST_ASSERT_EQUAL_UINT32(
        1u, mock_preferences::getUnsigned(SETTINGS_NS_A, kNvsCommittedGeneration, 0));
    SettingsManager nextBoot(storage, profiles);
    nextBoot.load();
    TEST_ASSERT_EQUAL_UINT8(73, nextBoot.get().brightness);
}

void seedSelectedGenerationlessSettings() {
    writeHealthySettingsCopy(SETTINGS_NS_LEGACY, 41, SETTINGS_VERSION);
    writeHealthySettingsCopy(SETTINGS_NS_A, 73, SETTINGS_VERSION);
    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    meta.putString(kNvsMetaActive, SETTINGS_NS_A);
    meta.end();
}

void test_failed_legacy_adoption_preserves_selection_and_blocks_save_until_retry() {
    seedSelectedGenerationlessSettings();
    mock_preferences::set_fail_writes_for_key(kNvsCommittedGeneration);
    for (int boot = 0; boot < 2; ++boot) {
        SettingsManager failed(storage, profiles);
        failed.load();
        TEST_ASSERT_EQUAL_UINT8(73, failed.get().brightness);
        failed.mutableSettings().brightness = 99;
        TEST_ASSERT_FALSE(failed.saveDeferredBackup());
        TEST_ASSERT_EQUAL_STRING(SETTINGS_NS_A, activeNamespaceOrEmpty().c_str());
        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(SETTINGS_NS_A, kNvsSettingsGeneration));
        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(SETTINGS_NS_A, kNvsCommittedGeneration));
        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(SETTINGS_NS_B, kNvsValid));
    }
    mock_preferences::set_fail_writes_for_key(nullptr);
    SettingsManager recovered(storage, profiles);
    recovered.load();
    TEST_ASSERT_EQUAL_UINT8(73, recovered.get().brightness);
    recovered.mutableSettings().brightness = 99;
    TEST_ASSERT_TRUE(recovered.saveDeferredBackup());
    SettingsManager nextBoot(storage, profiles);
    nextBoot.load();
    TEST_ASSERT_EQUAL_UINT8(99, nextBoot.get().brightness);
    TEST_ASSERT_EQUAL_UINT32(2u, mock_preferences::getUnsigned(SETTINGS_NS_B, kNvsCommittedGeneration));
}

void test_legacy_adoption_and_first_save_survive_resets_at_durable_boundaries() {
    struct SimulatedReset {};
    for (int boundary = 0; boundary < 4; ++boundary) {
        resetRuntimeState();
        seedSelectedGenerationlessSettings();
        SettingsManager interrupted(storage, profiles);
        if (boundary > 1) interrupted.load();
        const char* resetKey = boundary == 1 ? kNvsSettingsGeneration :
                              boundary == 2 ? kNvsMetaActive : kNvsCommittedGeneration;
        mock_preferences::afterWrite() = [resetKey](const char* key) {
            if (std::strcmp(key, resetKey) == 0) throw SimulatedReset{};
        };
        bool reset = false;
        try {
            if (boundary < 2) interrupted.load();
            else {
                interrupted.mutableSettings().brightness = 99;
                interrupted.saveDeferredBackup();
            }
        } catch (const SimulatedReset&) { reset = true; }
        mock_preferences::afterWrite() = {};
        TEST_ASSERT_TRUE(reset);
        SettingsManager recovered(storage, profiles);
        recovered.load();
        TEST_ASSERT_EQUAL_UINT8(boundary == 3 ? 99 : 73, recovered.get().brightness);
        TEST_ASSERT_EQUAL_STRING(boundary == 3 ? SETTINGS_NS_B : SETTINGS_NS_A,
                                 activeNamespaceOrEmpty().c_str());
        if (boundary == 2) {
            TEST_ASSERT_EQUAL_UINT32(2u, mock_preferences::getUnsigned(SETTINGS_NS_B, kNvsSettingsGeneration));
            TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(SETTINGS_NS_B, kNvsCommittedGeneration));
        }
        recovered.mutableSettings().brightness = 85;
        TEST_ASSERT_TRUE(recovered.saveDeferredBackup());
        SettingsManager nextBoot(storage, profiles);
        nextBoot.load();
        TEST_ASSERT_EQUAL_UINT8(85, nextBoot.get().brightness);
    }
}

void test_failed_legacy_generation_completion_remains_committed_and_allows_save() {
    seedSelectedGenerationlessSettings();
    mock_preferences::set_fail_writes_for_key(kNvsSettingsGeneration);
    for (int boot = 0; boot < 2; ++boot) {
        SettingsManager incomplete(storage, profiles);
        incomplete.load();
        TEST_ASSERT_EQUAL_UINT8(73, incomplete.get().brightness);
        TEST_ASSERT_EQUAL_UINT32(1u, mock_preferences::getUnsigned(SETTINGS_NS_A, kNvsCommittedGeneration));
        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(SETTINGS_NS_A, kNvsSettingsGeneration));
    }
    mock_preferences::set_fail_writes_for_key(nullptr);
    SettingsManager saving(storage, profiles);
    mock_preferences::set_fail_write_for_key_on_call(kNvsSettingsGeneration, 1);
    saving.load();
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(SETTINGS_NS_A, kNvsSettingsGeneration));
    saving.mutableSettings().brightness = 99;
    // Fail the optional completion again, then allow the actual staging write.
    mock_preferences::set_fail_write_for_key_on_call(kNvsSettingsGeneration, 1);
    TEST_ASSERT_TRUE(saving.saveDeferredBackup());
    TEST_ASSERT_EQUAL_UINT32(2u, mock_preferences::getUnsigned(SETTINGS_NS_B, kNvsCommittedGeneration));
    SettingsManager nextBoot(storage, profiles);
    nextBoot.load();
    TEST_ASSERT_EQUAL_UINT8(99, nextBoot.get().brightness);
}

void test_generation_read_errors_do_not_reclassify_settings_or_promote_staging() {
    for (int adoption = 0; adoption < 3; ++adoption) {
        for (const char* failedKey : {kNvsSettingsGeneration, kNvsCommittedGeneration}) {
            resetRuntimeState();
            seedSelectedGenerationlessSettings();
            if (adoption > 0) {
                if (adoption == 1) mock_preferences::set_fail_writes_for_key(kNvsSettingsGeneration);
                SettingsManager first(storage, profiles);
                first.load();
                mock_preferences::set_fail_writes_for_key(nullptr);
            }
            // A newer, fully written payload without commitGen is not committed.
            writeHealthySettingsCopy(SETTINGS_NS_B, 99, SETTINGS_VERSION);
            Preferences staged;
            TEST_ASSERT_TRUE(staged.begin(SETTINGS_NS_B, false));
            staged.putUInt(kNvsSettingsGeneration, 2);
            staged.end();
            mock_nvs::set_uint32_probe_result(SETTINGS_NS_A, failedKey, -79);
            SettingsManager unavailable(storage, profiles);
            unavailable.load();
            TEST_ASSERT_TRUE(unavailable.recoveryPending());
            TEST_ASSERT_FALSE(unavailable.setStealthEnabled(true).success);
            TEST_ASSERT_EQUAL_STRING(SETTINGS_NS_A, activeNamespaceOrEmpty().c_str());
            TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(SETTINGS_NS_B, kNvsCommittedGeneration));
            TEST_ASSERT_EQUAL(adoption > 0,
                mock_preferences::namespaceHasKey(SETTINGS_NS_A, kNvsCommittedGeneration));
            TEST_ASSERT_EQUAL(adoption == 2,
                mock_preferences::namespaceHasKey(SETTINGS_NS_A, kNvsSettingsGeneration));
            mock_nvs::set_uint32_probe_result(SETTINGS_NS_A, failedKey, ESP_OK);
            SettingsManager recovered(storage, profiles);
            recovered.load();
            TEST_ASSERT_EQUAL_UINT8(73, recovered.get().brightness);
        }
    }
}

void test_failed_commit_generation_write_preserves_last_committed_settings() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 51;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.mutableSettings().brightness = 52;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    const String activeBefore = activeNamespaceOrEmpty();
    const String staging = stagingNamespaceFor(activeBefore);
    manager.mutableSettings().brightness = 93;
    mock_preferences::set_fail_writes_for_key(kNvsCommittedGeneration);
    TEST_ASSERT_FALSE(manager.saveDeferredBackup());
    mock_preferences::set_fail_writes_for_key(nullptr);

    TEST_ASSERT_EQUAL_STRING(activeBefore.c_str(), activeNamespaceOrEmpty().c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(staging.c_str(), kNvsValid));
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(52, rebooted.get().brightness);
}

void seedTwoCommittedSettingsCopies(SettingsManager& manager) {
    manager.mutableSettings().brightness = 90;
    manager.mutableSettings().obdSavedName = "Saved adapter";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.mutableSettings().brightness = 91;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
}

void test_reused_settings_copy_preserves_commit_authority_at_each_save_boundary() {
    struct SimulatedReset {};
    for (const char* boundary : {kNvsSettingsGeneration, kNvsBrightness, kNvsValid,
                                kNvsMetaActive, kNvsCommittedGeneration}) {
        resetRuntimeState();
        SettingsManager manager(storage, profiles);
        seedTwoCommittedSettingsCopies(manager);
        const auto starting = activeNamespaceOrEmpty();
        const auto staging = stagingNamespaceFor(starting);

        unsigned stagingWrites = 0;
        bool keptExistingPayload = false;
        mock_preferences::afterWrite() = [&](const char* key) {
            if (std::strcmp(key, kNvsSettingsGeneration) == 0) {
                ++stagingWrites;
                keptExistingPayload = mock_preferences::namespaceHasKey(staging.c_str(), kNvsObdName);
            }
            if (std::strcmp(key, boundary) == 0) throw SimulatedReset{};
        };
        bool interrupted = false;
        try {
            manager.saveLocalSliderAdjustments(92, std::nullopt, false);
        } catch (const SimulatedReset&) { interrupted = true; }
        mock_preferences::afterWrite() = {};

        TEST_ASSERT_TRUE(interrupted);
        TEST_ASSERT_TRUE(keptExistingPayload);
        TEST_ASSERT_EQUAL_UINT(1, stagingWrites);
        const bool committed = boundary == kNvsCommittedGeneration;
        SettingsManager rebooted(storage, profiles);
        rebooted.load();
        TEST_ASSERT_EQUAL_STRING(committed ? staging.c_str() : starting.c_str(), activeNamespaceOrEmpty().c_str());
        TEST_ASSERT_EQUAL_UINT8(committed ? 92 : 91, rebooted.get().brightness);
        TEST_ASSERT_EQUAL_STRING("Saved adapter", rebooted.get().obdSavedName.c_str());
    }
}

void test_settings_reuse_falls_back_to_clear_when_old_keys_would_survive() {
    SettingsManager manager(storage, profiles);
    seedTwoCommittedSettingsCopies(manager);
    const auto staging = stagingNamespaceFor(activeNamespaceOrEmpty());
    Preferences previous;
    TEST_ASSERT_TRUE(previous.begin(staging.c_str(), false));
    TEST_ASSERT_GREATER_THAN(0, previous.putString(kNvsWifiClientSsid, "Obsolete network"));
    TEST_ASSERT_GREATER_THAN(0, previous.putBool(kNvsRestorePending, true));
    previous.end();

    TEST_ASSERT_TRUE(manager.saveLocalSliderAdjustments(92, std::nullopt, false));
    TEST_ASSERT_EQUAL_STRING(staging.c_str(), activeNamespaceOrEmpty().c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(staging.c_str(), kNvsWifiClientSsid));
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(staging.c_str(), kNvsRestorePending));
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(92, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING("Saved adapter", rebooted.get().obdSavedName.c_str());
}

void test_settings_reuse_cannot_acknowledge_a_failed_empty_string_write() {
    SettingsManager manager(storage, profiles);
    seedTwoCommittedSettingsCopies(manager);
    manager.mutableSettings().obdSavedName = "";
    mock_preferences::set_fail_writes_for_key(kNvsObdName);
    TEST_ASSERT_FALSE(manager.saveDeferredBackup());
    mock_preferences::set_fail_writes_for_key(nullptr);

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_STRING("Saved adapter", rebooted.get().obdSavedName.c_str());
    rebooted.mutableSettings().obdSavedName = "";
    TEST_ASSERT_TRUE(rebooted.saveDeferredBackup());
    SettingsManager saved(storage, profiles);
    saved.load();
    TEST_ASSERT_EQUAL_STRING("", saved.get().obdSavedName.c_str());
}

void test_equal_committed_generations_do_not_make_selector_authoritative() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 41;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.mutableSettings().brightness = 99;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    Preferences copyA;
    TEST_ASSERT_TRUE(copyA.begin(SETTINGS_NS_A, false));
    TEST_ASSERT_GREATER_THAN(0, copyA.putUChar(kNvsBrightness, 11));
    TEST_ASSERT_GREATER_THAN(0, copyA.putUInt(kNvsSettingsGeneration, 7));
    TEST_ASSERT_GREATER_THAN(0, copyA.putUInt(kNvsCommittedGeneration, 7));
    copyA.end();
    Preferences copyB;
    TEST_ASSERT_TRUE(copyB.begin(SETTINGS_NS_B, false));
    TEST_ASSERT_GREATER_THAN(0, copyB.putUChar(kNvsBrightness, 22));
    TEST_ASSERT_GREATER_THAN(0, copyB.putUInt(kNvsSettingsGeneration, 7));
    TEST_ASSERT_GREATER_THAN(0, copyB.putUInt(kNvsCommittedGeneration, 7));
    copyB.end();

    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, SETTINGS_NS_A));
    meta.end();
    SettingsManager selectedFromA(storage, profiles);
    selectedFromA.load();
    const uint8_t deterministicBrightness = selectedFromA.get().brightness;

    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, SETTINGS_NS_B));
    meta.end();
    SettingsManager selectedFromB(storage, profiles);
    selectedFromB.load();
    TEST_ASSERT_EQUAL_UINT8(deterministicBrightness, selectedFromB.get().brightness);
}

void test_stale_known_selector_is_repaired_to_newest_committed_generation() {
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 41;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const String olderNamespace = activeNamespaceOrEmpty();
    manager.mutableSettings().brightness = 99;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    TEST_ASSERT_TRUE(olderNamespace != activeNamespaceOrEmpty());

    Preferences meta;
    TEST_ASSERT_TRUE(meta.begin(SETTINGS_NS_META, false));
    TEST_ASSERT_GREATER_THAN(0, meta.putString(kNvsMetaActive, olderNamespace));
    meta.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(99, rebooted.get().brightness);
    TEST_ASSERT_TRUE(olderNamespace != activeNamespaceOrEmpty());
}

void checkPartialWifiCredentialRollback(bool clearSlot, bool failCompensation) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "SameNet", "old-password", "Old label", 4));
    const String committedNamespace = activeNamespaceOrEmpty();

    // A retained legacy key is allowed alongside the authoritative slot key.
    // Keep it different so legacy fallback cannot hide a lost slot password.
    Preferences legacy;
    TEST_ASSERT_TRUE(legacy.begin(WIFI_CLIENT_NS, false));
    TEST_ASSERT_GREATER_THAN(0, legacy.putString(kNvsWifiPassword,
                                               encodeObfuscatedForStorage("older-legacy-password")));
    legacy.end();
    TEST_ASSERT_EQUAL_STRING("old-password", manager.getWifiStaSlotPassword(0).c_str());

    // The slot mutation succeeds, then legacy cleanup fails. Optionally fail
    // the second slot mutation: the attempt to restore the original password.
    mock_preferences::set_fail_write_for_key_on_call(kNvsWifiPassword, 1);
    if (failCompensation) {
        mock_preferences::set_fail_write_for_key_on_call(kNvsWifiStaSlotPassword[0], 2);
    }
    const bool accepted = clearSlot
        ? manager.clearWifiStaSlot(0)
        : manager.setWifiStaSlotCredentials(0, "SameNet", "new-password", "New label", 9);
    TEST_ASSERT_FALSE(accepted);
    TEST_ASSERT_TRUE(mock_preferences::failWriteCountdowns().empty());
    TEST_ASSERT_EQUAL_STRING("SameNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Old label", manager.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_UINT8(4, manager.get().wifiStaSlots[0].priority);
    const bool journalPending = mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady);

    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_STRING(committedNamespace.c_str(), activeNamespaceOrEmpty().c_str());
    TEST_ASSERT_TRUE(rebooted.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("SameNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Old label", rebooted.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_UINT8(4, rebooted.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL(failCompensation, journalPending);
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_partial_wifi_password_edit_recovers_after_failed_compensation() {
    checkPartialWifiCredentialRollback(false, true);
}

void test_partial_wifi_slot_clear_recovers_after_failed_compensation() {
    checkPartialWifiCredentialRollback(true, true);
}

void test_partial_wifi_password_edit_rolls_back_without_pending_journal() {
    checkPartialWifiCredentialRollback(false, false);
}

void test_partial_wifi_slot_clear_rolls_back_without_pending_journal() {
    checkPartialWifiCredentialRollback(true, false);
}

void test_interrupted_wifi_credential_transaction_reboots_to_old_complete_pair() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    manager.utInterruptWifiCredentialBeforeSettingsCommit(true);
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, "NewNet", "new-password", "New", 0));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));

    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Old", rebooted.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_interrupted_same_ssid_password_edit_reboots_to_old_complete_slot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "SameNet", "old-password", "Old label", 0));
    const String committedNamespace = activeNamespaceOrEmpty();

    manager.utInterruptWifiCredentialBeforeSettingsCommit(true);
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, "SameNet", "new-password", "New label", 9));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));

    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_STRING(committedNamespace.c_str(), activeNamespaceOrEmpty().c_str());
    TEST_ASSERT_EQUAL_STRING("SameNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Old label", rebooted.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_UINT8(0, rebooted.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_committed_same_ssid_password_edit_reboots_to_new_complete_slot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "SameNet", "old-password", "Old label", 0));
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "SameNet", "new-password", "New label", 9));

    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_STRING("SameNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("New label", rebooted.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_UINT8(9, rebooted.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_STRING("new-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_pending_same_ssid_edit_rolls_back_after_failed_commit_and_later_settings_save() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "SameNet", "old-password", "Old label", 0));

    // The new secret commits, but settings cannot commit and the SD rollback
    // cannot rotate its file. Retain the journal for a later recovery attempt.
    fs::mock_fail_rename_on_call(fs::g_mock_fs_rename_state.renameCalls + 3);
    mock_preferences::set_fail_writes_for_key(kNvsCommittedGeneration);
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, "SameNet", "new-password", "New label", 9));
    mock_preferences::set_fail_writes_for_key(nullptr);
    fs::mock_reset_fs_rename_state();
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));

    // A later unrelated save advances the A/B generation to the failed edit's
    // intended generation. That must not count as a credential commit.
    manager.updateBrightness(77);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_UINT8(77, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING("Old label", rebooted.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_UINT8(0, rebooted.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_committed_same_ssid_journal_survives_later_settings_save_and_selector_loss() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(2, "SameNet", "old-password", "Old label", 0));

    WifiCredentialJournal journal;
    journal.slotIndex = 2;
    journal.oldSsid = journal.newSsid = "SameNet";
    journal.oldEncodedPassword = encodeObfuscatedForStorage("old-password");
    journal.newEncodedPassword = encodeObfuscatedForStorage("new-password");
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(2, "SameNet", "new-password", "New label", 9));
    journal.settingsGeneration = static_cast<uint32_t>(mock_preferences::getUnsigned(
        activeNamespaceOrEmpty().c_str(), kNvsWifiCredentialCommitGeneration, 0));
    // Recreate the exact committed journal to model an interruption before its
    // cleanup. Its payload is identical to the setter's retained intent.
    TEST_ASSERT_TRUE(writeWifiCredentialJournal(journal));
    manager.updateBrightness(77);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    mock_preferences::store().erase(SETTINGS_NS_META);

    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_UINT8(77, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING("New label", rebooted.get().wifiStaSlots[2].label.c_str());
    TEST_ASSERT_EQUAL_UINT8(9, rebooted.get().wifiStaSlots[2].priority);
    TEST_ASSERT_EQUAL_STRING("new-password", rebooted.getWifiStaSlotPassword(2).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_tokenless_wifi_journal_retains_legacy_ssid_recovery() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old label", 0));
    manager.utInterruptWifiCredentialBeforeSettingsCommit(true);
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, "NewNet", "new-password", "New label", 9));
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiTxnSettingsGeneration));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiTxnUnknownPasswords));
    prefs.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Old label", rebooted.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_wifi_credential_setter_rejects_unsafe_or_overlong_text_before_mutation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    String overlongSsid;
    for (size_t i = 0; i <= MAX_WIFI_SSID_LEN; ++i) overlongSsid += 'A';
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, overlongSsid, "new-password", "New", 0));
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, "NewNet", "new-password", "Bad\x01Label", 0));
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, "\xFF", "new-password", "New", 0));

    TEST_ASSERT_EQUAL_STRING("OldNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Old", manager.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_short_wifi_secret_write_preserves_prior_secret_and_reboots_consistently() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));
    const std::string secretBefore = readFileToString(fs, WIFI_CLIENT_SD_SECRET_PATH);
    TEST_ASSERT_GREATER_THAN_UINT32(8u, static_cast<uint32_t>(secretBefore.size()));

    fs::mock_set_fs_write_budget(8);
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, "NewNet", "new-password", "New", 0));
    TEST_ASSERT_EQUAL_STRING("OldNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING(secretBefore.c_str(), readFileToString(fs, WIFI_CLIENT_SD_SECRET_PATH).c_str());

    fs::mock_reset_fs_write_budget();
    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING(secretBefore.c_str(), readFileToString(fs, WIFI_CLIENT_SD_SECRET_PATH).c_str());
}

void test_wifi_secret_presence_uses_bounded_exact_parser_and_distinguishes_unavailable() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "ExactNet", "exact-password", "Exact", 0));
    const std::string validSecret = readFileToString(fs, WIFI_CLIENT_SD_SECRET_PATH);

    WifiClientSecretPresence presence = readWifiClientSecretPresence(&fs);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(WifiClientSecretReadStatus::Valid),
                          static_cast<int>(presence.status));
    TEST_ASSERT_EQUAL_STRING("ExactNet", presence.ssid.c_str());

    writeFileFromString(fs, WIFI_CLIENT_SD_SECRET_PATH, (validSecret + " trailing").c_str());
    presence = readWifiClientSecretPresence(&fs);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(WifiClientSecretReadStatus::Invalid),
                          static_cast<int>(presence.status));
    TEST_ASSERT_EQUAL_UINT(0u, presence.ssid.length());

    JsonDocument malformed;
    TEST_ASSERT_FALSE(deserializeJson(malformed, validSecret.c_str(), validSecret.length()));
    malformed["ssidTypo"] = "Wrong";
    File malformedFile = fs.open(WIFI_CLIENT_SD_SECRET_PATH, FILE_WRITE);
    TEST_ASSERT_TRUE(static_cast<bool>(malformedFile));
    serializeJson(malformed, malformedFile);
    malformedFile.close();
    presence = readWifiClientSecretPresence(&fs);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(WifiClientSecretReadStatus::Invalid),
                          static_cast<int>(presence.status));

    writeFileFromString(fs, WIFI_CLIENT_SD_SECRET_PATH, validSecret.c_str());
    g_mock_heap_caps_fail_all_allocations = true;
    presence = readWifiClientSecretPresence(&fs);
    g_mock_heap_caps_fail_all_allocations = false;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(WifiClientSecretReadStatus::Unavailable),
                          static_cast<int>(presence.status));
    TEST_ASSERT_EQUAL_UINT(0u, presence.ssid.length());
}

void test_interrupted_forget_all_reboots_with_every_slot_and_password_restored() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "One", "password-one", "One", 0));
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "Two", "password-two", "Two", 1));

    manager.utInterruptWifiCredentialBeforeSettingsCommit(true);
    TEST_ASSERT_FALSE(manager.clearWifiClientCredentials());
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
    // Installed forget journals have no provenance mask.
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiTxnUnknownPasswords));
    prefs.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.begin();
    TEST_ASSERT_EQUAL_STRING("One", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Two", rebooted.get().wifiStaSlots[1].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("password-one", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING("password-two", rebooted.getWifiStaSlotPassword(1).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_wifi_password_snapshot_rejects_present_but_unreadable_string() {
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
    const String encoded = encodeObfuscatedForStorage("snapshot-secret");
    TEST_ASSERT_EQUAL_UINT(encoded.length(), prefs.putString(kNvsWifiStaSlotPassword[0], encoded));
    prefs.end();

    mock_preferences::set_fail_string_read_for_key(kNvsWifiStaSlotPassword[0]);
    WifiPasswordNvsSnapshot snapshot;
    TEST_ASSERT_FALSE(readWifiPasswordNvsSnapshot(0, snapshot));
    mock_preferences::set_fail_string_read_for_key(nullptr);
    TEST_ASSERT_EQUAL_STRING(encoded.c_str(),
                             mock_preferences::getString(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0], "").c_str());
}

void test_forget_all_journal_rejects_non_exact_or_unreadable_payload_without_clearing_marker() {
    WifiForgetAllJournal source;
    source.oldSsid[0] = "One";
    source.oldSsid[1] = "Two";
    source.oldEncodedPassword[0] = encodeObfuscatedForStorage("one-secret");
    source.oldEncodedPassword[1] = encodeObfuscatedForStorage("two-secret");
    TEST_ASSERT_TRUE(writeWifiForgetAllJournal(source));

    WifiForgetAllJournal parsed;
    TEST_ASSERT_TRUE(readWifiForgetAllJournal(parsed));
    TEST_ASSERT_EQUAL_STRING("One", parsed.oldSsid[0].c_str());
    const String validPayload = mock_preferences::getString(WIFI_CLIENT_NS, kNvsWifiTxnData, "");

    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
    String trailing = validPayload;
    trailing += "{}";
    TEST_ASSERT_EQUAL_UINT(trailing.length(), prefs.putString(kNvsWifiTxnData, trailing));
    prefs.end();
    TEST_ASSERT_FALSE(readWifiForgetAllJournal(parsed));
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));

    TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
    TEST_ASSERT_EQUAL_UINT(validPayload.length(), prefs.putString(kNvsWifiTxnData, validPayload));
    prefs.end();
    mock_preferences::set_fail_string_read_for_key(kNvsWifiTxnData);
    TEST_ASSERT_FALSE(readWifiForgetAllJournal(parsed));
    mock_preferences::set_fail_string_read_for_key(nullptr);
    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void check_successful_wifi_forget_survives_boot(bool failBackupWrite) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "SavedOpenNetwork", "", "Saved", 0));
    const std::string backupBefore = readFileToString(fs, SETTINGS_BACKUP_PATH);

    // A mounted card can accept secret removal but fail the main backup write.
    if (failBackupWrite) fs::mock_set_fs_write_budget(0);
    WifiClientApiService::Runtime runtime;
    runtime.forgetClient = [](void* ctx) {
        return static_cast<SettingsManager*>(ctx)->clearWifiClientCredentials();
    };
    runtime.forgetClientCtx = &manager;
    WebServer server;
    WifiClientApiService::handleApiForget(server, runtime, nullptr, nullptr, nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_FALSE(manager.get().wifiClientEnabled);
    TEST_ASSERT_FALSE(manager.get().hasConfiguredWifiStaSlot());
    TEST_ASSERT_FALSE(fs.exists(WIFI_CLIENT_SD_SECRET_PATH));
    if (failBackupWrite) {
        TEST_ASSERT_EQUAL_STRING(backupBefore.c_str(), readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
    }

    // Reboot before the deferred backup retry, then let the card accept writes.
    resetDeferredSettingsBackupStateForTest();
    fs::mock_reset_fs_write_budget();
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_TRUE(rebooted.getNvsDiagnostic().healthy);
    TEST_ASSERT_FALSE(rebooted.get().wifiClientEnabled);
    TEST_ASSERT_FALSE(rebooted.get().hasConfiguredWifiStaSlot());
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_FALSE(rebooted.get().wifiClientEnabled);
    TEST_ASSERT_FALSE(rebooted.get().hasConfiguredWifiStaSlot());
    TEST_ASSERT_EQUAL_STRING("", rebooted.get().wifiClientSSID.c_str());
    JsonDocument backupAfter;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backupAfter));
    TEST_ASSERT_FALSE(backupAfter["wifiClientEnabled"].as<bool>());
    TEST_ASSERT_EQUAL_STRING("", backupAfter["wifiClientSSID"].as<const char*>());
}

void test_successful_wifi_forget_survives_failed_sd_backup_and_reboot() {
    check_successful_wifi_forget_survives_boot(true);
}

void test_successful_wifi_forget_survives_completed_sd_backup_and_reboot() {
    check_successful_wifi_forget_survives_boot(false);
}

void test_missing_legacy_wifi_keys_still_recover_from_sd_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "LegacyOpenNetwork", "", "Saved", 0));
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(activeNamespaceOrEmpty().c_str(), false));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiClientEnabled));
    TEST_ASSERT_FALSE(prefs.isKey(kNvsWifiClientSsid));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotSsid[0]));
    prefs.end();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_TRUE(rebooted.getNvsDiagnostic().healthy);
    TEST_ASSERT_FALSE(rebooted.get().hasConfiguredWifiStaSlot());
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_TRUE(rebooted.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("LegacyOpenNetwork", rebooted.get().wifiClientSSID.c_str());
}

void test_restore_crc_mismatch_rejects_before_any_mutation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    const uint8_t brightnessBefore = manager.get().brightness;
    JsonDocument doc;
    BackupPayloadBuilder::buildBackupDocument(
        doc, manager.get(), profiles, BackupPayloadBuilder::BackupTransport::SdBackup, 2000);
    TEST_ASSERT_TRUE(doc["_crc32"].is<uint32_t>());
    doc["brightness"] = 77;

    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    TEST_ASSERT_EQUAL_UINT8(brightnessBefore, manager.get().brightness);
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());
}

void test_only_legacy_merges_can_reference_profiles_outside_the_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    V1Profile road("Road");
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);

    JsonDocument doc;
    doc["slot0ProfileName"] = "Road";
    JsonArray catalog = doc["profiles"].to<JsonArray>();
    TEST_ASSERT_TRUE(backupDocumentCanApply(doc, manager.get(), profiles));
    doc["autoPushProfileSchemaVersion"] = V1_PROFILE_SCHEMA_VERSION;
    TEST_ASSERT_FALSE(backupDocumentCanApply(doc, manager.get(), profiles));
    writeProfileSnapshot(catalog.add<JsonObject>(), road);
    TEST_ASSERT_TRUE(backupDocumentCanApply(doc, manager.get(), profiles));
    doc["slot0ProfileName"] = "road";
    TEST_ASSERT_FALSE(backupDocumentCanApply(doc, manager.get(), profiles));
}

void test_restore_dangling_assignment_rejects_before_any_mutation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    const uint8_t brightnessBefore = manager.get().brightness;
    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    doc["brightness"] = 77;
    doc["slot0ProfileName"] = "Missing";

    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    TEST_ASSERT_EQUAL_UINT8(brightnessBefore, manager.get().brightness);
    TEST_ASSERT_EQUAL_STRING("", manager.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING("", activeNamespaceOrEmpty().c_str());
}

void test_restore_persist_failure_rolls_back_settings_profiles_and_reboot_state() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    V1Profile road("Road");
    for (int i = 0; i < 6; ++i) road.settings.bytes[i] = static_cast<uint8_t>(i + 1);
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 41;
    manager.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    doc["brightness"] = 99;
    doc["slot0ProfileName"] = "Road";
    JsonObject profile = doc["profiles"].to<JsonArray>().add<JsonObject>();
    profile["name"] = "Road";
    JsonArray bytes = profile["bytes"].to<JsonArray>();
    for (int i = 0; i < 6; ++i) bytes.add(static_cast<uint8_t>(20 + i));

    mock_preferences::set_fail_writes_for_key(kNvsBrightness);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    mock_preferences::set_fail_writes_for_key(nullptr);

    TEST_ASSERT_EQUAL_UINT8(41, manager.get().brightness);
    V1Profile restored;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", restored));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(road.settings.bytes, restored.settings.bytes, 6);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(41, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot0_default.profileName.c_str());
}

namespace {
struct RestoreWatchdogProbe {
    unsigned long lastFeedMs = 0;
    unsigned int commitRenames = 0;
    bool expired = false;
};

RestoreWatchdogProbe* activeRestoreWatchdogProbe = nullptr;

void advanceMirroredProfileCommitTime(const char*, const char* destination) {
    if (!std::strstr(destination, ".json.savecommitted")) return;
    auto& probe = *activeRestoreWatchdogProbe;
    // Each successful primary/mirror commit contributes modeled storage time.
    // One two-store profile save fits the watchdog window; three do not.
    mockMillis += 1000;
    ++probe.commitRenames;
    probe.expired |= mockMillis - probe.lastFeedMs >= 5000;
}
}  // namespace

void test_restore_feeds_watchdog_between_mirrored_profile_transactions() {
    const auto sdRoot = g_tempRoot / "sd";
    const auto littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    for (const char* name : {"City", "Highway", "Quiet"}) {
        TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile(name)).success);
    }
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    JsonDocument backup;
    TEST_ASSERT_TRUE(manager.buildHttpBackupDocument(backup, 2000));
    backup["brightness"] = 77;
    for (JsonObject profile : backup["profiles"].as<JsonArray>()) {
        profile["description"] = "restored";
    }

    RestoreWatchdogProbe probe{mockMillis};
    activeRestoreWatchdogProbe = &probe;
    fs::g_mock_fs_rename_state.afterRename = advanceMirroredProfileCommitTime;
    const auto restored = manager.applyBackupDocument(backup, true, SettingsRestoreWatchdog{
        [](void* ctx) { static_cast<RestoreWatchdogProbe*>(ctx)->lastFeedMs = mockMillis; }, &probe});
    fs::g_mock_fs_rename_state.afterRename = nullptr;
    activeRestoreWatchdogProbe = nullptr;

    TEST_ASSERT_TRUE(restored.success);
    TEST_ASSERT_EQUAL_INT(3, restored.profilesRestored);
    TEST_ASSERT_EQUAL_UINT(6, probe.commitRenames);
    TEST_ASSERT_FALSE_MESSAGE(probe.expired, "Progressing profile saves exceeded the watchdog window");
    for (const char* name : {"City", "Highway", "Quiet"}) {
        V1Profile profile;
        TEST_ASSERT_TRUE(profiles.loadProfile(name, profile));
        TEST_ASSERT_EQUAL_STRING("restored", profile.description.c_str());
    }
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(77, rebooted.get().brightness);
}

WifiClientApiService::Runtime actualWifiPriorityRuntime(SettingsManager& manager) {
    WifiClientApiService::Runtime runtime{};
    runtime.maintenanceBootActive = true;
    runtime.updateSavedNetworkPriorities =
        [](const std::vector<WifiClientApiService::SavedNetworkPriorityUpdate>& updates, void* ctx) {
            std::vector<WifiStaPriorityUpdate> settingsUpdates;
            for (const auto& update : updates) {
                settingsUpdates.push_back(WifiStaPriorityUpdate{update.index, update.priority});
            }
            return static_cast<SettingsManager*>(ctx)->applyWifiStaPriorityUpdates(settingsUpdates).success
                       ? WifiClientApiService::PriorityUpdateStatus::Success
                       : WifiClientApiService::PriorityUpdateStatus::PersistFailed;
        };
    runtime.updateSavedNetworkPrioritiesCtx = &manager;
    runtime.isEnabled = [](void* ctx) { return static_cast<SettingsManager*>(ctx)->get().wifiClientEnabled; };
    runtime.isEnabledCtx = &manager;
    runtime.getSavedSsid = [](void* ctx) { return static_cast<SettingsManager*>(ctx)->get().wifiClientSSID; };
    runtime.getSavedSsidCtx = &manager;
    runtime.getStateName = [](void*) { return "disconnected"; };
    runtime.isScanRunning = [](void*) { return false; };
    runtime.isConnected = [](void*) { return false; };
    return runtime;
}

void test_priority_http_uses_one_actual_settings_transaction_and_rolls_back_on_failure() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "One", "password-one", "One", 0));
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "Two", "password-two", "Two", 1));
    const auto runtime = actualWifiPriorityRuntime(manager);
    constexpr const char* swap = R"({"updates":[{"index":0,"priority":1,"expectedSsid":"One","expectedPriority":0},)"
                                 R"({"index":1,"priority":0,"expectedSsid":"Two","expectedPriority":1}]})";
    WebServer failed(80);
    failed.setArg("plain", swap);
    mock_preferences::set_fail_writes_for_key(kNvsWifiStaSlotPriority[0]);
    WifiClientApiService::handleApiNetworksPriorities(failed, runtime, nullptr, nullptr, nullptr, nullptr);
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_EQUAL_INT(500, failed.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT8(0, manager.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_UINT8(1, manager.get().wifiStaSlots[1].priority);
    SettingsManager failedReboot(storage, profiles);
    failedReboot.load();
    TEST_ASSERT_EQUAL_UINT8(0, failedReboot.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_UINT8(1, failedReboot.get().wifiStaSlots[1].priority);

    WebServer success(80);
    success.setArg("plain", swap);
    WifiClientApiService::handleApiNetworksPriorities(success, runtime, nullptr, nullptr, nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, success.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT8(1, manager.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_UINT8(0, manager.get().wifiStaSlots[1].priority);
    SettingsManager successReboot(storage, profiles);
    successReboot.load();
    TEST_ASSERT_EQUAL_UINT8(1, successReboot.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_UINT8(0, successReboot.get().wifiStaSlots[1].priority);
}

void test_priority_http_preserves_live_and_durable_order_when_primary_alias_allocation_fails() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, false);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "Short", "password-one", "Short", 0));
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "LongPrimaryNetwork", "password-two", "Long", 1));
    TEST_ASSERT_EQUAL_STRING("Short", manager.get().wifiClientSSID.c_str());
    const auto runtime = actualWifiPriorityRuntime(manager);
    constexpr const char* swap = R"({"updates":[{"index":0,"priority":1,"expectedSsid":"Short","expectedPriority":0},)"
                                 R"({"index":1,"priority":0,"expectedSsid":"LongPrimaryNetwork","expectedPriority":1}]})";

    WebServer failed(80);
    failed.setArg("plain", swap);
    unsigned writes = 0;
    mock_preferences::afterWrite() = [&](const char*) { ++writes; };
    // The baseline also tries the same copy in the NVS writer. Keep a second
    // failure available so that its retry cannot hide the inconsistent save.
    mockStringCopyAssignmentFailureSource = &manager.get().wifiStaSlots[1].ssid;
    mockStringCopyAssignmentFailuresRemaining = 2;
    WifiClientApiService::handleApiNetworksPriorities(failed, runtime, nullptr, nullptr, nullptr, nullptr);
    const auto failuresRemaining = mockStringCopyAssignmentFailuresRemaining;
    mockStringCopyAssignmentFailureSource = nullptr;
    mockStringCopyAssignmentFailuresRemaining = 0;
    mock_preferences::afterWrite() = {};

    TEST_ASSERT_EQUAL_INT(500, failed.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT(0, writes);
    TEST_ASSERT_EQUAL_UINT(1, failuresRemaining);
    TEST_ASSERT_EQUAL_UINT8(0, manager.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_UINT8(1, manager.get().wifiStaSlots[1].priority);
    WebServer status(80);
    WifiClientApiService::handleApiStatus(status, runtime, nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, status.lastStatusCode);
    JsonDocument statusDoc;
    TEST_ASSERT_FALSE(deserializeJson(statusDoc, status.lastBody));
    TEST_ASSERT_EQUAL_STRING("Short", statusDoc["savedSSID"].as<const char*>());

    SettingsManager failedReload(storage, profiles);
    failedReload.load();
    TEST_ASSERT_EQUAL_UINT8(0, failedReload.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_UINT8(1, failedReload.get().wifiStaSlots[1].priority);
    TEST_ASSERT_EQUAL_STRING("Short", failedReload.get().wifiClientSSID.c_str());

    WebServer retry(80);
    retry.setArg("plain", swap);
    WifiClientApiService::handleApiNetworksPriorities(retry, runtime, nullptr, nullptr, nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, retry.lastStatusCode);
    TEST_ASSERT_EQUAL_STRING("LongPrimaryNetwork", manager.get().wifiClientSSID.c_str());
    SettingsManager retryReload(storage, profiles);
    retryReload.load();
    TEST_ASSERT_EQUAL_UINT8(1, retryReload.get().wifiStaSlots[0].priority);
    TEST_ASSERT_EQUAL_UINT8(0, retryReload.get().wifiStaSlots[1].priority);
    TEST_ASSERT_EQUAL_STRING("LongPrimaryNetwork", retryReload.get().wifiClientSSID.c_str());
}

void test_device_settings_get_withholds_provisional_timer_until_recovered() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager first(storage, profiles);
    DeviceSettingsUpdate update;
    update.hasAutoPowerOffMinutes = true;
    update.autoPowerOffMinutes = 19;
    TEST_ASSERT_TRUE(first.applyDeviceSettingsUpdate(update).success);
    const String ns = activeNamespaceOrEmpty();
    mock_preferences::set_scalar_read_fault(ns.c_str(), kNvsAutoPowerOff, PT_U8, ESP_FAIL, 1);
    SettingsManager boot(storage, profiles);
    boot.load();
    TEST_ASSERT_TRUE(boot.recoveryPending());
    WebServer response;
    WifiSettingsApiService::handleApiDeviceSettingsGet(response, boot);
    TEST_ASSERT_EQUAL_INT(503, response.lastStatusCode);
    TEST_ASSERT_NULL(std::strstr(response.lastBody.c_str(), "autoPowerOffMinutes"));
    TEST_ASSERT_NULL(std::strstr(response.lastBody.c_str(), "nvsDiag"));
    boot.serviceDeferredPersist(10000);
    WebServer recovered;
    WifiSettingsApiService::handleApiDeviceSettingsGet(recovered, boot);
    TEST_ASSERT_EQUAL_INT(200, recovered.lastStatusCode);
    JsonDocument result;
    TEST_ASSERT_FALSE(deserializeJson(result, recovered.lastBody));
    TEST_ASSERT_EQUAL_INT(19, result["autoPowerOffMinutes"].as<int>());
    TEST_ASSERT_TRUE(result["nvsDiag"]["healthy"].as<bool>());
    // A later diagnostic read can fail independently of the recovered configuration.
    mock_preferences::set_scalar_read_fault(ns.c_str(), kNvsAutoPush, PT_U8, ESP_FAIL, 1);
    WebServer unavailableDiagnostic;
    WifiSettingsApiService::handleApiDeviceSettingsGet(unavailableDiagnostic, boot);
    TEST_ASSERT_EQUAL_INT(200, unavailableDiagnostic.lastStatusCode);
    TEST_ASSERT_FALSE(deserializeJson(result, unavailableDiagnostic.lastBody));
    TEST_ASSERT_EQUAL_INT(19, result["autoPowerOffMinutes"].as<int>());
    TEST_ASSERT_TRUE(result["nvsDiag"].isUnbound());
}

void test_proxy_display_label_round_trips_and_keeps_radio_name_independent() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    manager.mutableSettings().proxyName = "Advertised name";
    TEST_ASSERT_TRUE(manager.save());
    Preferences previous;
    TEST_ASSERT_TRUE(previous.begin(activeNamespaceOrEmpty().c_str(), false));
    TEST_ASSERT_TRUE(previous.remove(kNvsProxyDisplayLabel)); // Existing installation.
    previous.end();
    manager.load();
    TEST_ASSERT_EQUAL_STRING("PROXY", manager.get().proxyDisplayLabel.c_str());

    WifiSettingsApiService::Runtime runtime{};
    runtime.ctx = &manager;
    runtime.getSettings = [](void* ctx) -> const V1Settings& {
        return static_cast<SettingsManager*>(ctx)->get();
    };
    runtime.applySettingsUpdate = [](const DeviceSettingsUpdate& update, void* ctx) {
        return static_cast<SettingsManager*>(ctx)->applyDeviceSettingsUpdate(update);
    };
    const auto post = [&](const char* body, int status) {
        WebServer server;
        WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
            server, runtime, reinterpret_cast<const uint8_t*>(body), std::strlen(body));
        TEST_ASSERT_EQUAL_INT_MESSAGE(status, server.lastStatusCode, body);
    };
    post("proxy_display_label=+a%20B-123%21+", 200);
    TEST_ASSERT_EQUAL_STRING("a B-123!", manager.get().proxyDisplayLabel.c_str());
    for (const char* body : {"proxy_display_label=123456789&proxy_name=Changed",
                             "proxy_display_label=%C3%A9", "proxy_display_label=%09",
                             "proxy_display_label=%7F", "proxy_display_label=%00"}) {
        post(body, 400);
    }
    mock_preferences::set_fail_writes_for_key(kNvsProxyDisplayLabel);
    post("proxy_display_label=New", 500);
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_EQUAL_STRING("a B-123!", manager.get().proxyDisplayLabel.c_str());
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    WebServer readback;
    WifiSettingsApiService::handleApiDeviceSettingsGet(readback, rebooted);
    JsonDocument reply;
    TEST_ASSERT_EQUAL_INT(200, readback.lastStatusCode);
    TEST_ASSERT_FALSE(deserializeJson(reply, readback.lastBody));
    TEST_ASSERT_EQUAL_STRING("a B-123!", reply["proxy_display_label"].as<const char*>());
    TEST_ASSERT_EQUAL_STRING("Advertised name", reply["proxy_name"].as<const char*>());
    TEST_ASSERT_TRUE(rebooted.get().proxyBLE);

    JsonDocument backup;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
        backup, rebooted.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 1234).safeToCommit);
    TEST_ASSERT_EQUAL_STRING("a B-123!", backup["proxyDisplayLabel"].as<const char*>());
    for (const char* clear : {"proxy_display_label=", "proxy_display_label=+++"}) {
        runtime.ctx = &rebooted;
        post(clear, 200);
        TEST_ASSERT_EQUAL_STRING("PROXY", rebooted.get().proxyDisplayLabel.c_str());
        TEST_ASSERT_TRUE(rebooted.applyBackupDocument(backup, true).success);
        TEST_ASSERT_EQUAL_STRING("a B-123!", rebooted.get().proxyDisplayLabel.c_str());
    }
    backup["_version"] = 23;
    backup.remove("proxyDisplayLabel");
    TEST_ASSERT_TRUE(rebooted.applyBackupDocument(backup, true).success);
    TEST_ASSERT_EQUAL_STRING("a B-123!", rebooted.get().proxyDisplayLabel.c_str());
    JsonDocument partial;
    partial["proxyName"] = "Different radio";
    TEST_ASSERT_TRUE(rebooted.applyBackupDocument(partial, true).success);
    TEST_ASSERT_EQUAL_STRING("a B-123!", rebooted.get().proxyDisplayLabel.c_str());
    TEST_ASSERT_EQUAL_STRING("Different radio", rebooted.get().proxyName.c_str());
}

void test_device_settings_http_rejects_actual_nvs_failure_and_rolls_back_reboot_state() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    WifiSettingsApiService::Runtime runtime{};
    runtime.ctx = &manager;
    runtime.getSettings = [](void* ctx) -> const V1Settings& {
        return static_cast<SettingsManager*>(ctx)->get();
    };
    runtime.applySettingsUpdate = [](const DeviceSettingsUpdate& update, void* ctx) {
        return static_cast<SettingsManager*>(ctx)->applyDeviceSettingsUpdate(
            update, SettingsPersistMode::ImmediateNvsDeferredBackup);
    };
    WebServer server(80);
    const char body[] = "proxy_ble=false";
    mock_preferences::set_fail_writes_for_key(kNvsProxyBle);
    WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
        server, runtime, reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1u);
    mock_preferences::set_fail_writes_for_key(nullptr);

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_TRUE(manager.get().proxyBLE);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_TRUE(rebooted.get().proxyBLE);
}

void test_device_settings_http_preserves_and_explicitly_replaces_password_through_reload() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    DeviceSettingsUpdate initial;
    initial.hasApCredentials = true;
    initial.apSSID = "Fixture AP";
    initial.apPassword = "original-ap-secret";
    TEST_ASSERT_TRUE(manager.applyDeviceSettingsUpdate(initial).success);

    WifiSettingsApiService::Runtime runtime{};
    runtime.ctx = &manager;
    runtime.getSettings = [](void* ctx) -> const V1Settings& {
        return static_cast<SettingsManager*>(ctx)->get();
    };
    runtime.applySettingsUpdate = [](const DeviceSettingsUpdate& update, void* ctx) {
        return static_cast<SettingsManager*>(ctx)->applyDeviceSettingsUpdate(update);
    };
    auto save = [&runtime](const char* body) {
        WebServer server(80);
        WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
            server, runtime, reinterpret_cast<const uint8_t*>(body), std::strlen(body));
        TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    };

    save("autoPowerOffMinutes=19");
    SettingsManager afterTimer(storage, profiles);
    afterTimer.load();
    TEST_ASSERT_EQUAL_UINT8(19, afterTimer.get().autoPowerOffMinutes);
    TEST_ASSERT_EQUAL_STRING("original-ap-secret", afterTimer.get().apPassword.c_str());
    runtime.ctx = &afterTimer;
    WebServer readback(80);
    WifiSettingsApiService::handleApiDeviceSettingsGet(readback, manager);
    TEST_ASSERT_EQUAL_INT(200, readback.lastStatusCode);
    JsonDocument deviceReply;
    TEST_ASSERT_FALSE(deserializeJson(deviceReply, readback.lastBody));
    TEST_ASSERT_EQUAL_STRING("********", deviceReply["ap_password"].as<const char*>());
    TEST_ASSERT_EQUAL_INT(-1, readback.lastBody.indexOf("original-ap-secret"));

    save("ap_password_action=replace&ap_password=********");
    SettingsManager afterReplacement(storage, profiles);
    afterReplacement.load();
    TEST_ASSERT_EQUAL_STRING("Fixture AP", afterReplacement.get().apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("********", afterReplacement.get().apPassword.c_str());
    TEST_ASSERT_EQUAL_UINT8(19, afterReplacement.get().autoPowerOffMinutes);
}

void test_audio_and_quiet_http_reject_actual_nvs_failures_and_roll_back_ram() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    WifiAudioSettingsRuntime runtime{};
    runtime.ctx = &manager;
    runtime.getSettings = [](void* ctx) -> const V1Settings& {
        return static_cast<SettingsManager*>(ctx)->get();
    };
    runtime.applySettingsUpdate = [](const AudioSettingsUpdate& update, void* ctx) {
        return static_cast<SettingsManager*>(ctx)->applyAudioSettingsUpdate(
            update, SettingsPersistMode::ImmediateNvsDeferredBackup);
    };

    WebServer audioServer(80);
    audioServer.setArg("voiceVolume", "44");
    mock_preferences::set_fail_writes_for_key(kNvsVoiceVolume);
    WifiAudioApiService::handleApiSave(audioServer, runtime);
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_EQUAL_INT(500, audioServer.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT8(75, manager.get().voiceVolume);

    WebServer quietServer(80);
    quietServer.setArg("stealthEnabled", "true");
    mock_preferences::set_fail_writes_for_key(kNvsStealthEnabled);
    WifiQuietApiService::handleApiSave(quietServer, runtime);
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_EQUAL_INT(500, quietServer.lastStatusCode);
    TEST_ASSERT_FALSE(manager.get().stealthEnabled);

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(75, rebooted.get().voiceVolume);
    TEST_ASSERT_FALSE(rebooted.get().stealthEnabled);
}

void test_display_http_rejects_actual_nvs_failure_and_rolls_back_reboot_state() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    WifiDisplayColorsApiService::Runtime runtime{};
    runtime.getSettings = [](void* ctx) -> const V1Settings& {
        return static_cast<SettingsManager*>(ctx)->get();
    };
    runtime.getSettingsCtx = &manager;
    runtime.applySettingsUpdate = [](const DisplaySettingsUpdate& update, void* ctx) {
        return static_cast<SettingsManager*>(ctx)->applyDisplaySettingsUpdate(
            update, SettingsPersistMode::ImmediateNvsDeferredBackup);
    };
    runtime.applySettingsUpdateCtx = &manager;
    WebServer server(80);
    server.setArg("brightness", "44");
    mock_preferences::set_fail_writes_for_key(kNvsBrightness);
    WifiDisplayColorsApiService::handleApiSave(server, runtime, nullptr, nullptr);
    mock_preferences::set_fail_writes_for_key(nullptr);

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT8(200, manager.get().brightness);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(200, rebooted.get().brightness);
}

void test_gps_http_rejects_actual_nvs_failure_and_skips_live_apply() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    GpsApiService::Runtime runtime{};
    runtime.maintenanceBootActive = true;
    WebServer server(80);
    server.setArg("plain", "{\"gpsEnabled\":true}");
    mock_preferences::set_fail_writes_for_key(kNvsGpsEnabled);
    GpsApiService::handleApiConfigSave(server, manager, nullptr, runtime);
    mock_preferences::set_fail_writes_for_key(nullptr);

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_FALSE(manager.get().gpsEnabled);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_FALSE(rebooted.get().gpsEnabled);
}

void test_gps_http_rejects_non_exact_json_before_persistence_and_accepts_valid_body() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    GpsApiService::Runtime runtime{};
    runtime.maintenanceBootActive = true;

    WebServer suffix(80);
    suffix.setArg("plain", "{\"gpsEnabled\":true}x");
    GpsApiService::handleApiConfigSave(suffix, manager, nullptr, runtime);
    TEST_ASSERT_EQUAL_INT(400, suffix.lastStatusCode);
    TEST_ASSERT_FALSE(manager.get().gpsEnabled);

    WebServer concatenated(80);
    concatenated.setArg("plain", "{\"gpsBaud\":115200}{\"gpsBaud\":9600}");
    GpsApiService::handleApiConfigSave(concatenated, manager, nullptr, runtime);
    TEST_ASSERT_EQUAL_INT(400, concatenated.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT32(9600, manager.get().gpsBaud);

    WebServer valid(80);
    valid.setArg("plain", "{\"gpsEnabled\":true,\"gpsBaud\":115200}");
    GpsApiService::handleApiConfigSave(valid, manager, nullptr, runtime);
    TEST_ASSERT_EQUAL_INT(200, valid.lastStatusCode);
    TEST_ASSERT_TRUE(manager.get().gpsEnabled);
    TEST_ASSERT_EQUAL_UINT32(115200, manager.get().gpsBaud);
}

void test_gps_http_reports_dom_allocation_failure_before_persistence() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    GpsApiService::Runtime runtime{};
    runtime.maintenanceBootActive = true;
    WebServer server(80);
    server.setArg("plain", "{\"gpsEnabled\":true}");

    // Fail the two WifiJson allocator attempts after exact lexical validation
    // releases its key table. The persisted settings must remain untouched.
    g_mock_heap_caps_free_observer = [](void*) { g_mock_heap_caps_fail_call_mask = 0x3u; };
    GpsApiService::handleApiConfigSave(server, manager, nullptr, runtime);
    g_mock_heap_caps_free_observer = nullptr;

    TEST_ASSERT_EQUAL_INT(503, server.lastStatusCode);
    TEST_ASSERT_FALSE(manager.get().gpsEnabled);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_FALSE(rebooted.get().gpsEnabled);
}

void test_obd_adapter_name_survives_utf8_byte_limit_reboot_and_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    const char* address = "AA:BB:CC:DD:EE:FF";
    manager.mutableSettings().obdSavedAddress = address;
    manager.mutableSettings().autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
    TEST_ASSERT_TRUE(manager.save());

    const std::string prefix(31, 'a');
    ObdApiService::Runtime runtime{};
    runtime.maintenanceBootActive = true;
    WebServer rename(80);
    rename.setArg("address", address);
    rename.setArg("name", String(prefix + u8"é"));
    ObdApiService::handleApiDeviceNameSave(rename, manager, runtime);
    TEST_ASSERT_EQUAL_INT(200, rename.lastStatusCode);

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    JsonDocument http;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
        http, rebooted.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 99).safeToCommit);
    TEST_ASSERT_EQUAL_STRING(prefix.c_str(), http["obdSavedName"].as<const char*>());
    TEST_ASSERT_TRUE(rebooted.backupToSD());
    JsonDocument sd;
    TEST_ASSERT_TRUE(parseBackupFile(&fs, SETTINGS_BACKUP_PATH, sd, false));
    TEST_ASSERT_EQUAL_STRING(prefix.c_str(), sd["obdSavedName"].as<const char*>());

    WebServer invalid(80);
    invalid.setArg("address", address);
    invalid.setArg("name", "Invalid\x01");
    ObdApiService::handleApiDeviceNameSave(invalid, rebooted, runtime);
    TEST_ASSERT_EQUAL_INT(400, invalid.lastStatusCode);
    TEST_ASSERT_EQUAL_STRING(prefix.c_str(), rebooted.get().obdSavedName.c_str());

    WebServer unavailable(80);
    const char* replacement = "Replacement adapter";
    unavailable.setArg("address", address);
    unavailable.setArg("name", replacement);
    mockStringConstructorFailureValue = replacement;
    ObdApiService::handleApiDeviceNameSave(unavailable, rebooted, runtime);
    mockStringConstructorFailureValue = nullptr;
    TEST_ASSERT_EQUAL_INT(503, unavailable.lastStatusCode);
    SettingsManager afterFailure(storage, profiles);
    afterFailure.load();
    TEST_ASSERT_EQUAL_STRING(prefix.c_str(), afterFailure.get().obdSavedName.c_str());
}

void test_legacy_obd_name_retains_complete_characters_and_can_be_backed_up() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager original(storage, profiles);
    original.mutableSettings().autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
    original.mutableSettings().brightness = 75;
    TEST_ASSERT_TRUE(original.save());
    const std::string prefix(30, 'a');
    for (const auto& item : std::vector<std::pair<std::string, std::string>>{
             {prefix + "\xf0\x9f", prefix}, {prefix + u8"é", prefix + u8"é"},
             {prefix + u8"🔧", prefix}, {"Garage\x01" "Bay", "Garage"}}) {
        Preferences installed;
        TEST_ASSERT_TRUE(installed.begin(activeNamespaceOrEmpty().c_str(), false));
        TEST_ASSERT_EQUAL_UINT(item.first.size(), installed.putString(kNvsObdName, item.first.c_str()));
        installed.end();
        SettingsManager rebooted(storage, profiles);
        rebooted.load();
        TEST_ASSERT_EQUAL_STRING(item.second.c_str(), rebooted.get().obdSavedName.c_str());
        TEST_ASSERT_EQUAL_UINT8(75, rebooted.get().brightness);
        TEST_ASSERT_TRUE(rebooted.backupToSD());
    }
}

void test_obd_http_rejects_actual_nvs_failure_and_rolls_back_reboot_state() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    ObdApiService::Runtime runtime{};
    runtime.maintenanceBootActive = true;
    WebServer server(80);
    server.setArg("plain", "{\"enabled\":true}");
    mock_preferences::set_fail_writes_for_key(kNvsObdEnabled);
    ObdApiService::handleApiConfig(server, nullptr, manager, runtime);
    mock_preferences::set_fail_writes_for_key(nullptr);

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_FALSE(manager.get().obdEnabled);
    TEST_ASSERT_TRUE(manager.get().proxyBLE);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_FALSE(rebooted.get().obdEnabled);
    TEST_ASSERT_TRUE(rebooted.get().proxyBLE);
}

void test_not_ready_profile_catalog_is_unsafe_for_http_and_first_sd_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_FALSE(profiles.isReady());
    SettingsManager manager(storage, profiles);
    JsonDocument httpDoc;
    const BackupPayloadBuilder::BuildResult httpResult = BackupPayloadBuilder::buildBackupDocument(
        httpDoc, manager.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 1000);
    TEST_ASSERT_FALSE(httpResult.safeToCommit);
    TEST_ASSERT_FALSE(httpResult.profileCatalogGenuinelyEmpty);
    TEST_ASSERT_FALSE(manager.backupToSD());
    TEST_ASSERT_FALSE(fs.exists(SETTINGS_BACKUP_PATH));
}

void test_restore_staging_allocation_failure_precedes_new_transaction_mutation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 33;

    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    doc["brightness"] = 88;
    JsonObject incoming = doc["profiles"].to<JsonArray>().add<JsonObject>();
    incoming["name"] = "Road";
    JsonArray bytes = incoming["bytes"].to<JsonArray>();
    for (int index = 0; index < 6; ++index) bytes.add(static_cast<uint8_t>(20 + index));

    manager.utFailRestoreApplyStagingAllocation(true);
    const SettingsBackupApplyResult result = manager.applyBackupDocument(doc, true);
    TEST_ASSERT_FALSE(result.success);
    TEST_ASSERT_EQUAL_UINT8(33, manager.get().brightness);
    TEST_ASSERT_FALSE(fs.exists("/v1restore_transaction.json"));
    TEST_ASSERT_FALSE(fs.exists("/v1profiles/Road.json"));
}

void assert_interrupted_restore_after_credentials_recovers(bool sd) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, sd);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));
    const uint8_t oldBrightness = manager.get().brightness;

    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    doc["brightness"] = 91;
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["label"] = "New";
    slot["priority"] = 0;
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");

    manager.utInterruptRestoreAfterCredentials(true);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    TEST_ASSERT_TRUE(fs.exists("/v1restore_transaction.json"));

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_UINT8(oldBrightness, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1restore_transaction.json"));
}

void test_interrupted_restore_after_credentials_reboots_to_old_settings_and_secret() {
    assert_interrupted_restore_after_credentials_recovers(true);
}

void test_interrupted_littlefs_restore_after_credentials_recovers() {
    assert_interrupted_restore_after_credentials_recovers(false);
}

void test_restore_transaction_journal_is_mirrored_and_cleared_on_recovery() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["label"] = "New";
    slot["priority"] = 0;
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");

    manager.utInterruptRestoreAfterCredentials(true);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    TEST_ASSERT_TRUE(sd.exists("/v1restore_transaction.json"));
    TEST_ASSERT_TRUE(little.exists("/v1restore_transaction.json"));

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(sd.exists("/v1restore_transaction.json"));
    TEST_ASSERT_FALSE(little.exists("/v1restore_transaction.json"));
}

void test_restore_recovery_uses_valid_mirror_when_primary_journal_exceeds_catalog_cap() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd_overcap_journal";
    const std::filesystem::path littleRoot = g_tempRoot / "little_overcap_journal";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    JsonDocument incoming;
    JsonObject slot = incoming["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["label"] = "New";
    slot["priority"] = 0;
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");
    manager.utInterruptRestoreAfterCredentials(true);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(incoming, true).success);
    TEST_ASSERT_TRUE(sd.exists(RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_TRUE(little.exists(RESTORE_TRANSACTION_PATH));

    PsramJson::Document overCap;
    overCap["_type"] = RESTORE_TRANSACTION_TYPE;
    overCap["_version"] = RESTORE_TRANSACTION_VERSION;
    overCap["token"] = static_cast<int64_t>(1);
    overCap["credentialsMutated"] = false;
    overCap["profilesMutated"] = true;
    JsonArray profilesBefore = overCap["profilesBefore"].to<JsonArray>();
    for (size_t index = 0; index <= V1_PROFILE_CATALOG_MAX_COUNT; ++index) {
        profilesBefore.add<JsonObject>()["untrusted"] = static_cast<unsigned>(index);
    }
    stampJournalCrc(overCap);
    writeJsonFile(sd, RESTORE_TRANSACTION_PATH, overCap);

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(sd.exists(RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_FALSE(little.exists(RESTORE_TRANSACTION_PATH));
}

void test_interrupted_restore_after_profile_write_reboots_to_old_profile() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    for (int i = 0; i < 6; ++i) road.settings.bytes[i] = static_cast<uint8_t>(i + 1);
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "Road";
    manager.mutableSettings().brightness = 33;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    doc["brightness"] = 88;
    doc["slot0ProfileName"] = "Road";
    JsonObject incoming = doc["profiles"].to<JsonArray>().add<JsonObject>();
    incoming["name"] = "Road";
    JsonArray bytes = incoming["bytes"].to<JsonArray>();
    for (int i = 0; i < 6; ++i) bytes.add(static_cast<uint8_t>(20 + i));

    manager.utInterruptRestoreAfterProfiles(true);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    V1Profile changed;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", changed));
    TEST_ASSERT_EQUAL_UINT8(20, changed.settings.bytes[0]);
    TEST_ASSERT_TRUE(fs.exists("/v1restore_transaction.json"));

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_UINT8(33, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot0_default.profileName.c_str());
    V1Profile recovered;
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("Road", recovered));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(road.settings.bytes, recovered.settings.bytes, 6);
    TEST_ASSERT_FALSE(fs.exists("/v1restore_transaction.json"));
}

void test_interrupted_restore_with_empty_secondary_converges_without_profile_resurrection() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd_empty_secondary";
    const std::filesystem::path littleRoot = g_tempRoot / "little_empty_secondary";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    fs::mock_require_existing_write_parent(true);

    // Model an interrupted restore retained on SD before an empty LittleFS
    // secondary is attached on the next boot.
    storage.setFilesystem(&sd, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager interrupted(storage, profiles);
    JsonDocument incoming;
    incoming["_type"] = "v1simple_backup";
    JsonObject added = incoming["profiles"].to<JsonArray>().add<JsonObject>();
    added["name"] = "Auto-Push Slot 1";
    JsonArray bytes = added["bytes"].to<JsonArray>();
    for (int index = 0; index < 6; ++index) bytes.add(static_cast<uint8_t>(40 + index));
    interrupted.utInterruptRestoreAfterProfiles(true);
    TEST_ASSERT_FALSE(interrupted.applyBackupDocument(incoming, true).success);
    TEST_ASSERT_TRUE(sd.exists("/v1restore_transaction.json"));
    TEST_ASSERT_FALSE(little.exists("/v1profiles"));

    storage.setLittleFS(&little);
    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    TEST_ASSERT_TRUE(little.exists("/v1profiles"));
    SettingsManager rebooted(storage, rebootProfiles);
    TEST_ASSERT_FALSE(rebooted.checkAndRestoreFromSD());
    TEST_ASSERT_FALSE(sd.exists("/v1restore_transaction.json"));
    TEST_ASSERT_FALSE(little.exists("/v1restore_transaction.json"));
    V1Profile removed;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(rebootProfiles.loadProfileResult("Auto-Push Slot 1", removed).status));

    // With the SD absent, the secondary tombstone remains authoritative and
    // cannot resurrect the profile removed by rollback.
    StorageManager offlineStorage;
    offlineStorage.setFilesystem(&little, false);
    V1ProfileManager offlineProfiles;
    TEST_ASSERT_TRUE(offlineProfiles.begin(offlineStorage));
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(offlineProfiles.loadProfileResult("Auto-Push Slot 1", removed).status));

    // Reattaching the SD is also idempotent: no journal or profile reappears.
    V1ProfileManager reattachedProfiles;
    TEST_ASSERT_TRUE(reattachedProfiles.begin(storage));
    SettingsManager reattached(storage, reattachedProfiles);
    TEST_ASSERT_FALSE(reattached.checkAndRestoreFromSD());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(reattachedProfiles.loadProfileResult("Auto-Push Slot 1", removed).status));
}

void test_restore_profile_rollback_allocation_failure_retains_journal_and_later_converges() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile original("Road");
    original.description = "before";
    original.settings.bytes[0] = 17;
    TEST_ASSERT_TRUE(profiles.saveProfile(original).success);

    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "Road";
    manager.mutableSettings().brightness = 33;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    JsonDocument incoming;
    incoming["_type"] = "v1simple_backup";
    incoming["brightness"] = 88;
    incoming["slot0ProfileName"] = "Road";
    JsonObject changed = incoming["profiles"].to<JsonArray>().add<JsonObject>();
    changed["name"] = "Road";
    changed["description"] = "after";
    JsonArray bytes = changed["bytes"].to<JsonArray>();
    for (int index = 0; index < 6; ++index) bytes.add(static_cast<uint8_t>(70 + index));

    // Validation takes the first bounded profile snapshot. The settings write
    // then fails after the new profile is authoritative, and the second
    // snapshot used by immediate rollback throws. The exception must be
    // contained locally and the durable journal retained for boot recovery.
    profiles.utFailAllocation(V1ProfileAllocationFailurePoint::SnapshotGrowth, 2, true);
    mock_preferences::set_fail_writes_for_key(kNvsBrightness);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(incoming, true).success);
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_TRUE(fs.exists(RESTORE_TRANSACTION_PATH));
    V1Profile stillChanged;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", stillChanged));
    TEST_ASSERT_EQUAL_STRING("after", stillChanged.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(70, stillChanged.settings.bytes[0]);

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_FALSE(fs.exists(RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_EQUAL_UINT8(33, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot0_default.profileName.c_str());
    V1Profile recovered;
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("Road", recovered));
    TEST_ASSERT_EQUAL_STRING("before", recovered.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(17, recovered.settings.bytes[0]);
}

void test_restore_password_remove_failure_rolls_back_on_modeled_reboot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");

    mock_preferences::set_fail_writes_for_key(kNvsWifiStaSlotPassword[0]);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    mock_preferences::set_fail_writes_for_key(nullptr);

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
}

void test_restore_password_write_failure_does_not_create_partial_network() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");

    mock_preferences::set_fail_writes_for_key(kNvsWifiStaSlotPassword[0]);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    mock_preferences::set_fail_writes_for_key(nullptr);

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("", rebooted.getWifiStaSlotPassword(0).c_str());
}

void assert_restore_sd_secret_rename_failure_preserves_old_pair(size_t failingRename) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");

    const size_t renameBefore = fs::g_mock_fs_rename_state.renameCalls;
    // Journal promotion, old-secret removal, then new-secret promotion.
    fs::mock_fail_rename_on_call(renameBefore + failingRename);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    fs::mock_reset_fs_rename_state();

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
}

void test_restore_sd_secret_promotion_failure_preserves_old_pair() {
    assert_restore_sd_secret_rename_failure_preserves_old_pair(3);
}

void test_restore_sd_secret_removal_failure_preserves_old_pair() {
    assert_restore_sd_secret_rename_failure_preserves_old_pair(2);
}

void test_credential_rollback_reports_failed_secret_sidecar_cleanup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    writeFileFromString(fs, WIFI_CLIENT_SD_SECRET_PATH, "new-secret-created-by-failed-restore");

    RestoreCredentialSnapshot snapshot;
    snapshot.sdRelevant = true;
    snapshot.sdFilePresent = false;
    const String rollbackPath = StorageManager::rollbackPathFor(WIFI_CLIENT_SD_SECRET_PATH);
    fs::mock_fail_next_remove(rollbackPath.c_str());

    TEST_ASSERT_FALSE(restoreCredentialSnapshot(storage, snapshot));
    TEST_ASSERT_FALSE(fs.exists(WIFI_CLIENT_SD_SECRET_PATH));
    TEST_ASSERT_TRUE(fs.exists(rollbackPath.c_str()));

    TEST_ASSERT_TRUE(restoreCredentialSnapshot(storage, snapshot));
    TEST_ASSERT_FALSE(fs.exists(WIFI_CLIENT_SD_SECRET_PATH));
    TEST_ASSERT_FALSE(fs.exists(rollbackPath.c_str()));
}

void test_busy_profile_delete_leaves_profile_and_assignments_durable() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    mock_queue_semaphore_take_result(pdFALSE);
    const ProfileOperationResult result = manager.deleteProfileAndReferences("Road");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::Busy), static_cast<int>(result.status));
    TEST_ASSERT_FALSE(fs.exists("/v1profile_delete_transaction.json"));

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot0_default.profileName.c_str());
    V1Profile recovered;
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("Road", recovered));
}

void test_profile_delete_double_failure_recovers_old_profile_and_assignments_on_reboot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.inTheBox.bands[2] = {true, true};
    road.inTheBox.boxes[4].enabled = false;
    for (int i = 0; i < 6; ++i) road.settings.bytes[i] = static_cast<uint8_t>(i + 3);
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    // The compact journal and tombstone metadata fit; the larger compensating
    // profile rewrite is short-written after assignment persistence fails.
    JsonDocument journalShape;
    journalShape["_type"] = PROFILE_DELETE_TRANSACTION_TYPE;
    journalShape["_version"] = PROFILE_DELETE_TRANSACTION_VERSION;
    journalShape["token"] = 1;
    journalShape["hadReferences"] = true;
    writeJournalOrigin(journalShape, currentJournalOrigin(storage));
    writeProfileSnapshot(journalShape["profile"].to<JsonObject>(), road);
    stampJournalCrc(journalShape);
    // Fit this exact journal (plus possible token/CRC digit growth), while
    // still interrupting the larger pretty profile's compensating rewrite.
    fs::mock_set_fs_write_budget(sizeof(JournalOwnerRecord) + measureJson(journalShape) + 32u);
    mock_preferences::set_fail_writes_for_key(kNvsSlot0Profile);
    const ProfileOperationResult failed = manager.deleteProfileAndReferences("Road");
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::IoError), static_cast<int>(failed.status));
    TEST_ASSERT_TRUE(fs.exists("/v1profile_delete_transaction.json"));
    V1Profile unavailable;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(profiles.loadProfileResult("Road", unavailable).status));
    mock_preferences::set_fail_writes_for_key(nullptr);
    fs::mock_reset_fs_write_budget();

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot0_default.profileName.c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1profile_delete_transaction.json"));
    V1Profile recovered;
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("Road", recovered));
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(road.inTheBox, recovered.inTheBox));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(road.settings.bytes, recovered.settings.bytes, 6);
}

void test_grandfathered_profile_delete_failure_restores_twelfth_member_on_reboot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));

    V1Profile road("Road");
    road.inTheBox.bands[2] = {true, true};
    road.inTheBox.boxes[4].enabled = false;
    road.description = "grandfathered-delete-target";
    road.settings.bytes[0] = 63;
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    for (unsigned index = 1; index <= 9; ++index) {
        String name("Legacy ");
        name += String(static_cast<unsigned long>(index));
        TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile(name)).success);
    }
    for (unsigned index = 10; index <= 11; ++index) {
        String name("Legacy ");
        name += String(static_cast<unsigned long>(index));
        TEST_ASSERT_TRUE(profiles.restoreProfileForTransaction(V1Profile(name)).success);
    }

    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    // Leave the delete journal pending by failing the settings authority commit
    // and the immediate compensating profile rewrite. Boot recovery must still
    // restore the exact journaled member into the 12-profile legacy catalog.
    JsonDocument journalShape;
    journalShape["_type"] = PROFILE_DELETE_TRANSACTION_TYPE;
    journalShape["_version"] = PROFILE_DELETE_TRANSACTION_VERSION;
    journalShape["token"] = 1;
    journalShape["hadReferences"] = true;
    writeJournalOrigin(journalShape, currentJournalOrigin(storage));
    writeProfileSnapshot(journalShape["profile"].to<JsonObject>(), road);
    stampJournalCrc(journalShape);
    // Fit this exact journal (plus possible token/CRC digit growth), while
    // still interrupting the larger pretty profile's compensating rewrite.
    fs::mock_set_fs_write_budget(sizeof(JournalOwnerRecord) + measureJson(journalShape) + 32u);
    mock_preferences::set_fail_writes_for_key(kNvsSlot0Profile);
    TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Road").success());
    TEST_ASSERT_TRUE(fs.exists("/v1profile_delete_transaction.json"));
    mock_preferences::set_fail_writes_for_key(nullptr);
    fs::mock_reset_fs_write_budget();

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot0_default.profileName.c_str());
    TEST_ASSERT_FALSE(fs.exists("/v1profile_delete_transaction.json"));
    V1Profile recovered;
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("Road", recovered));
    TEST_ASSERT_TRUE(v1InTheBoxSettingsEqual(road.inTheBox, recovered.inTheBox));
    TEST_ASSERT_EQUAL_STRING("grandfathered-delete-target", recovered.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(63, recovered.settings.bytes[0]);
}

void test_profile_tombstone_blocks_ordinary_load_but_same_save_can_resurrect_snapshot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.description = "snapshot";
    road.detector.displayPolicy = V1DisplayPolicy::Off;
    road.detector.volumePolicy = V1VolumePolicy::Temporary;
    road.detector.mainVolume = 7;
    road.detector.mutedVolume = 2;
    for (int i = 0; i < 6; ++i) road.settings.bytes[i] = static_cast<uint8_t>(11 + i);
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    TEST_ASSERT_TRUE(profiles.deleteProfileResult("Road").success());

    V1Profile deleted;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(profiles.loadProfileResult("Road", deleted).status));
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    V1Profile restored;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", restored));
    TEST_ASSERT_EQUAL_STRING("snapshot", restored.description.c_str());
    TEST_ASSERT_EQUAL_INT(V1DisplayPolicy::Off, restored.detector.displayPolicy);
    TEST_ASSERT_EQUAL_INT(V1VolumePolicy::Temporary, restored.detector.volumePolicy);
    TEST_ASSERT_EQUAL_UINT8(7, restored.detector.mainVolume);
    TEST_ASSERT_EQUAL_UINT8(2, restored.detector.mutedVolume);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(road.settings.bytes, restored.settings.bytes, 6);
}

void test_profile_delete_reset_after_journal_converges_to_old_complete_state() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.settings.bytes[0] = 17;
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.utInterruptProfileDeleteAfterJournal(true);
    TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Road").success());

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot0_default.profileName.c_str());
    V1Profile restored;
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("Road", restored));
    TEST_ASSERT_EQUAL_UINT8(17, restored.settings.bytes[0]);
    TEST_ASSERT_FALSE(fs.exists("/v1profile_delete_transaction.json"));
}

void test_profile_delete_reset_after_profile_removal_converges_to_old_complete_state() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.settings.bytes[0] = 23;
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot1_highway.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.utInterruptProfileDeleteAfterProfile(true);
    TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Road").success());

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot1_highway.profileName.c_str());
    V1Profile restored;
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("Road", restored));
    TEST_ASSERT_EQUAL_UINT8(23, restored.settings.bytes[0]);
    TEST_ASSERT_FALSE(fs.exists("/v1profile_delete_transaction.json"));
}

void test_profile_delete_reset_after_reference_commit_converges_to_new_complete_state() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot2_comfort.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.utInterruptProfileDeleteAfterReferences(true);
    TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Road").success());

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("", rebooted.get().slot2_comfort.profileName.c_str());
    V1Profile deleted;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(rebootProfiles.loadProfileResult("Road", deleted).status));
    TEST_ASSERT_FALSE(fs.exists("/v1profile_delete_transaction.json"));
}

void test_restore_uses_valid_secondary_when_primary_crc_is_corrupt() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    JsonDocument doc;
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");
    manager.utInterruptRestoreAfterCredentials(true);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);

    JsonDocument corrupt;
    TEST_ASSERT_TRUE(loadJsonFile(sd, "/v1restore_transaction.json", corrupt));
    corrupt["credentialsMutated"] = false; // Parseable, but CRC no longer matches.
    writeJsonFile(sd, "/v1restore_transaction.json", corrupt);

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(sd.exists("/v1restore_transaction.json"));
    TEST_ASSERT_FALSE(little.exists("/v1restore_transaction.json"));
}

void test_restore_token_advances_after_meta_loss_and_rolls_back_second_interruption() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    JsonDocument first;
    JsonObject firstSlot = first["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    firstSlot["index"] = 0;
    firstSlot["ssid"] = "CommittedNet";
    firstSlot["passwordObf"] = encodeObfuscatedForStorage("committed-password");
    TEST_ASSERT_TRUE(manager.applyBackupDocument(first, true).success);
    const String firstNamespace = activeNamespaceOrEmpty();
    const int64_t firstWatermark = mock_preferences::getSigned(
        firstNamespace.c_str(), kNvsRestoreCommitWatermark, 0);
    TEST_ASSERT_GREATER_THAN_INT64(0, firstWatermark);

    // Lose selector and sequence metadata while both A/B payloads survive.
    mock_preferences::ensureNamespace(SETTINGS_NS_META).clear();
    SettingsManager second(storage, profiles);
    second.load();
    TEST_ASSERT_EQUAL_STRING("CommittedNet", second.get().wifiStaSlots[0].ssid.c_str());

    JsonDocument interrupted;
    JsonObject interruptedSlot = interrupted["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    interruptedSlot["index"] = 0;
    interruptedSlot["ssid"] = "InterruptedNet";
    interruptedSlot["passwordObf"] = encodeObfuscatedForStorage("interrupted-password");
    second.utInterruptRestoreAfterCredentials(true);
    TEST_ASSERT_FALSE(second.applyBackupDocument(interrupted, true).success);
    JsonDocument journal;
    TEST_ASSERT_TRUE(loadJsonFile(fs, "/v1restore_transaction.json", journal));
    TEST_ASSERT_GREATER_THAN_INT64(firstWatermark, journal["token"].as<int64_t>());

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("CommittedNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("committed-password", rebooted.getWifiStaSlotPassword(0).c_str());
}

void test_stale_offline_restore_journal_is_cleanup_only_after_ordinary_save() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));
    JsonDocument doc;
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "CommittedNet";
    slot["passwordObf"] = encodeObfuscatedForStorage("committed-password");
    manager.utLeaveRestoreJournalAfterCommit(true);
    TEST_ASSERT_TRUE(manager.applyBackupDocument(doc, true).success);
    TEST_ASSERT_TRUE(sd.exists("/v1restore_transaction.json"));
    TEST_ASSERT_TRUE(little.exists("/v1restore_transaction.json"));

    storage.setFilesystem(&little, false);
    storage.setLittleFS(nullptr);
    V1ProfileManager offlineProfiles;
    TEST_ASSERT_TRUE(offlineProfiles.begin(storage));
    SettingsManager offline(storage, offlineProfiles);
    offline.load();
    offline.checkAndRestoreFromSD();
    TEST_ASSERT_FALSE(little.exists("/v1restore_transaction.json"));
    offline.mutableSettings().brightness = 77;
    TEST_ASSERT_TRUE(offline.saveDeferredBackup());

    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    V1ProfileManager reattachedProfiles;
    TEST_ASSERT_TRUE(reattachedProfiles.begin(storage));
    SettingsManager reattached(storage, reattachedProfiles);
    reattached.load();
    reattached.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("CommittedNet", reattached.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("committed-password", reattached.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_UINT8(77, reattached.get().brightness);
    TEST_ASSERT_FALSE(sd.exists("/v1restore_transaction.json"));
}

void test_divergent_pending_restore_mirrors_fail_closed_and_preserve_evidence() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));
    JsonDocument doc;
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");
    manager.utInterruptRestoreAfterCredentials(true);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);

    JsonDocument divergent;
    TEST_ASSERT_TRUE(loadJsonFile(sd, "/v1restore_transaction.json", divergent));
    divergent["token"] = divergent["token"].as<int64_t>() + 1;
    stampJournalCrc(divergent);
    writeJsonFile(sd, "/v1restore_transaction.json", divergent);

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_FALSE(rebooted.checkAndRestoreFromSD());
    TEST_ASSERT_TRUE(sd.exists("/v1restore_transaction.json"));
    TEST_ASSERT_TRUE(little.exists("/v1restore_transaction.json"));
    bool unavailable = false;
    TEST_ASSERT_EQUAL_STRING("", rebooted.getWifiStaSlotPassword(0, &unavailable).c_str());
    TEST_ASSERT_TRUE(unavailable);
    const String stored = mock_preferences::getString(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0], "");
    TEST_ASSERT_EQUAL_STRING("new-password", decodeObfuscatedFromStorage(stored).c_str());
}

void test_divergent_restore_mirrors_use_watermark_to_select_pending_record() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    JsonDocument committed;
    JsonObject committedSlot = committed["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    committedSlot["index"] = 0;
    committedSlot["ssid"] = "CommittedNet";
    committedSlot["passwordObf"] = encodeObfuscatedForStorage("committed-password");
    manager.utLeaveRestoreJournalAfterCommit(true);
    TEST_ASSERT_TRUE(manager.applyBackupDocument(committed, true).success);
    const String obsoleteMirror = readFileToString(little, "/v1restore_transaction.json").c_str();

    JsonDocument interrupted;
    JsonObject interruptedSlot = interrupted["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    interruptedSlot["index"] = 0;
    interruptedSlot["ssid"] = "InterruptedNet";
    interruptedSlot["passwordObf"] = encodeObfuscatedForStorage("interrupted-password");
    manager.utInterruptRestoreAfterCredentials(true);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(interrupted, true).success);
    writeFileFromString(little, "/v1restore_transaction.json", obsoleteMirror);

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("CommittedNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("committed-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(sd.exists("/v1restore_transaction.json"));
    TEST_ASSERT_FALSE(little.exists("/v1restore_transaction.json"));
}

void test_oversized_restore_journal_is_rejected_and_preserved() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    std::string oversized(RESTORE_TRANSACTION_MAX_BYTES + 1, 'x');
    writeFileFromString(fs, "/v1restore_transaction.json", oversized.c_str());
    SettingsManager manager(storage, profiles);
    manager.load();
    TEST_ASSERT_FALSE(manager.checkAndRestoreFromSD());
    TEST_ASSERT_TRUE(fs.exists("/v1restore_transaction.json"));
}

void test_restore_journal_rejects_over_limit_profile_snapshot_before_parsing_entries() {
    PsramJson::Document doc;
    doc["_type"] = RESTORE_TRANSACTION_TYPE;
    doc["_version"] = RESTORE_TRANSACTION_VERSION;
    doc["token"] = static_cast<int64_t>(1);
    doc["credentialsMutated"] = false;
    doc["profilesMutated"] = true;
    JsonArray profilesBefore = doc["profilesBefore"].to<JsonArray>();
    for (size_t index = 0; index <= V1_PROFILE_CATALOG_MAX_COUNT; ++index) {
        profilesBefore.add<JsonObject>()["untrusted"] = static_cast<unsigned>(index);
    }
    stampJournalCrc(doc);
    RestoreTransactionJournal parsed;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(JournalCopyStatus::Invalid),
                          static_cast<int>(readRestoreTransactionJournal(doc, parsed)));
    TEST_ASSERT_EQUAL_UINT(0u, parsed.profilesBefore.size());
}

void test_committed_unassigned_profile_delete_journal_does_not_overwrite_recreation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.utLeaveProfileDeleteJournalAfterCommit(true);
    TEST_ASSERT_TRUE(manager.deleteProfileAndReferences("Road").success());

    V1Profile recreated("Road");
    recreated.description = "later-unassigned";
    recreated.settings.bytes[0] = 81;
    TEST_ASSERT_TRUE(profiles.saveProfile(recreated).success);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    V1Profile loaded;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("later-unassigned", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(81, loaded.settings.bytes[0]);
}

void test_committed_profile_delete_journal_does_not_overwrite_reassigned_recreation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.utLeaveProfileDeleteJournalAfterCommit(true);
    TEST_ASSERT_TRUE(manager.deleteProfileAndReferences("Road").success());

    V1Profile recreated("Road");
    recreated.description = "later-reassigned";
    recreated.settings.bytes[0] = 91;
    TEST_ASSERT_TRUE(profiles.saveProfile(recreated).success);
    manager.mutableSettings().slot1_highway.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot1_highway.profileName.c_str());
    V1Profile loaded;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("later-reassigned", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(91, loaded.settings.bytes[0]);
}

void test_profile_delete_uses_valid_secondary_when_primary_crc_is_corrupt() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.description = "snapshot";
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.utInterruptProfileDeleteAfterProfile(true);
    TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Road").success());

    JsonDocument corrupt;
    TEST_ASSERT_TRUE(loadJsonFile(sd, "/v1profile_delete_transaction.json", corrupt));
    corrupt["hadReferences"] = false;
    writeJsonFile(sd, "/v1profile_delete_transaction.json", corrupt);

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    V1Profile restored;
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("Road", restored));
    TEST_ASSERT_EQUAL_STRING("snapshot", restored.description.c_str());
    TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot0_default.profileName.c_str());
}

void test_stale_offline_profile_delete_journal_cannot_target_later_recreation() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.utLeaveProfileDeleteJournalAfterCommit(true);
    TEST_ASSERT_TRUE(manager.deleteProfileAndReferences("Road").success());

    storage.setFilesystem(&little, false);
    storage.setLittleFS(nullptr);
    V1ProfileManager offlineProfiles;
    TEST_ASSERT_TRUE(offlineProfiles.begin(storage));
    SettingsManager offline(storage, offlineProfiles);
    offline.load();
    offline.checkAndRestoreFromSD();
    V1Profile recreated("Road");
    recreated.description = "offline-recreation";
    recreated.settings.bytes[0] = 101;
    TEST_ASSERT_TRUE(offlineProfiles.saveProfile(recreated).success);
    offline.mutableSettings().slot2_comfort.profileName = "Road";
    TEST_ASSERT_TRUE(offline.saveDeferredBackup());

    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    V1ProfileManager reattachedProfiles;
    TEST_ASSERT_TRUE(reattachedProfiles.begin(storage));
    SettingsManager reattached(storage, reattachedProfiles);
    reattached.load();
    reattached.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_STRING("Road", reattached.get().slot2_comfort.profileName.c_str());
    V1Profile loaded;
    TEST_ASSERT_TRUE(reattachedProfiles.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_STRING("offline-recreation", loaded.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(101, loaded.settings.bytes[0]);
    TEST_ASSERT_FALSE(sd.exists("/v1profile_delete_transaction.json"));
}

void test_divergent_pending_profile_delete_mirrors_fail_closed_and_preserve_evidence() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    SettingsManager manager(storage, profiles);
    manager.utInterruptProfileDeleteAfterProfile(true);
    TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Road").success());
    JsonDocument divergent;
    TEST_ASSERT_TRUE(loadJsonFile(sd, "/v1profile_delete_transaction.json", divergent));
    divergent["token"] = divergent["token"].as<int64_t>() + 1;
    stampJournalCrc(divergent);
    writeJsonFile(sd, "/v1profile_delete_transaction.json", divergent);

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    TEST_ASSERT_FALSE(rebooted.checkAndRestoreFromSD());
    TEST_ASSERT_TRUE(sd.exists("/v1profile_delete_transaction.json"));
    TEST_ASSERT_TRUE(little.exists("/v1profile_delete_transaction.json"));
    V1Profile missing;
    TEST_ASSERT_EQUAL_INT(static_cast<int>(ProfileStorageStatus::NotFound),
                          static_cast<int>(rebootProfiles.loadProfileResult("Road", missing).status));
}

void test_divergent_profile_delete_mirrors_use_watermark_to_select_pending_record() {
    const std::filesystem::path sdRoot = g_tempRoot / "sd";
    const std::filesystem::path littleRoot = g_tempRoot / "little";
    std::filesystem::create_directories(sdRoot);
    std::filesystem::create_directories(littleRoot);
    fs::FS sd(sdRoot);
    fs::FS little(littleRoot);
    storage.setFilesystem(&sd, true);
    storage.setLittleFS(&little);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile original("Road");
    original.description = "original";
    TEST_ASSERT_TRUE(profiles.saveProfile(original).success);
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.utLeaveProfileDeleteJournalAfterCommit(true);
    TEST_ASSERT_TRUE(manager.deleteProfileAndReferences("Road").success());
    const String obsoleteMirror = readFileToString(little, "/v1profile_delete_transaction.json").c_str();

    V1Profile recreated("Road");
    recreated.description = "recreated-before-interruption";
    recreated.settings.bytes[0] = 111;
    TEST_ASSERT_TRUE(profiles.saveProfile(recreated).success);
    manager.utInterruptProfileDeleteAfterProfile(true);
    TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Road").success());
    writeFileFromString(little, "/v1profile_delete_transaction.json", obsoleteMirror);

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    V1Profile restored;
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("Road", restored));
    TEST_ASSERT_EQUAL_STRING("recreated-before-interruption", restored.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(111, restored.settings.bytes[0]);
    TEST_ASSERT_FALSE(sd.exists("/v1profile_delete_transaction.json"));
    TEST_ASSERT_FALSE(little.exists("/v1profile_delete_transaction.json"));
}

void test_mutation_gate_blocks_same_name_profile_until_pending_journal_cleanup_succeeds() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));

    V1Profile original("Road");
    original.description = "pre-delete";
    original.settings.bytes[0] = 41;
    TEST_ASSERT_TRUE(profiles.saveProfile(original).success);

    SettingsManager manager(storage, profiles);
    manager.utInterruptProfileDeleteAfterProfile(true);
    TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Road").success());
    TEST_ASSERT_TRUE(fs.exists("/v1profile_delete_transaction.json"));

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    fs::mock_fail_next_remove("/v1profile_delete_transaction.json");

    V1Profile replacement("Road");
    replacement.description = "newer-user-edit";
    replacement.settings.bytes[0] = 92;
    bool mutationInvoked = false;
    const auto attemptMutation = [&]() {
        if (!rebooted.resolveStorageTransactionsForMutation()) {
            return false;
        }
        mutationInvoked = true;
        return profiles.saveProfile(replacement).success;
    };

    TEST_ASSERT_FALSE(attemptMutation());
    TEST_ASSERT_FALSE(mutationInvoked);
    TEST_ASSERT_TRUE(fs.exists("/v1profile_delete_transaction.json"));
    V1Profile rolledBack;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", rolledBack));
    TEST_ASSERT_EQUAL_STRING("pre-delete", rolledBack.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(41, rolledBack.settings.bytes[0]);

    TEST_ASSERT_TRUE(attemptMutation());
    TEST_ASSERT_TRUE(mutationInvoked);
    TEST_ASSERT_FALSE(fs.exists("/v1profile_delete_transaction.json"));

    SettingsManager afterCleanup(storage, profiles);
    afterCleanup.load();
    TEST_ASSERT_TRUE(afterCleanup.resolveStorageTransactionsForMutation());
    V1Profile preserved;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", preserved));
    TEST_ASSERT_EQUAL_STRING("newer-user-edit", preserved.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(92, preserved.settings.bytes[0]);
}

BackupApiService::BackupRuntime actualBackupRuntime(SettingsManager& manager) {
    BackupApiService::BackupRuntime runtime{};
    runtime.ctx = &manager;
    runtime.getBackupRevision = [](void* ctx) { return static_cast<SettingsManager*>(ctx)->backupRevision(); };
    runtime.getCatalogRevision = [](void*) { return profiles.catalogRevision(); };
    runtime.buildDocument = [](JsonDocument& doc, uint32_t nowMs, void* ctx) {
        return BackupApiService::BackupSnapshotBuildResult{
            static_cast<SettingsManager*>(ctx)->buildHttpBackupDocument(doc, nowMs)};
    };
    runtime.applyBackup = [](const JsonDocument& doc, bool defer, int& count, void* ctx) {
        const auto result = static_cast<SettingsManager*>(ctx)->applyBackupDocument(
            doc, defer, SettingsRestoreWatchdog{&BackupApiService::feedTaskWatchdog, nullptr});
        count = result.profilesRestored;
        return result.success;
    };
    runtime.syncAfterRestore = [](void*) {}; // Runtime peripherals are outside this persistence fixture.
    runtime.isStorageReady = [](void*) { return storage.isReady(); };
    runtime.isSDCard = [](void*) { return storage.isSDCard(); };
    runtime.backupToSD = [](void* ctx) { return static_cast<SettingsManager*>(ctx)->backupToSD(); };
    return runtime;
}

void downloadCurrentHttpBackup(SettingsManager& manager, JsonDocument& backup) {
    BackupApiService::BackupSnapshotCache cache;
    WebServer download(80);
    BackupApiService::handleApiBackup(download, cache, actualBackupRuntime(manager), nullptr, nullptr);
    BackupApiService::releaseBackupSnapshotCache(cache);
    TEST_ASSERT_EQUAL_INT(200, download.lastStatusCode);
    TEST_ASSERT_FALSE(deserializeJson(backup, download.lastBody));
    TEST_ASSERT_TRUE(validateCurrentBackupDocumentShape(backup));
}

int restoreHttpBackup(SettingsManager& manager, const JsonDocument& backup) {
    String body;
    serializeJson(backup, body);
    WebServer upload(80);
    BackupApiService::handleApiRestoreBody(
        upload, actualBackupRuntime(manager), reinterpret_cast<const uint8_t*>(body.c_str()),
        body.length(), nullptr, nullptr, nullptr, nullptr);
    return upload.lastStatusCode;
}

namespace {
unsigned restoreAliasSyncCalls = 0;

void assertRestoreAliasFailurePreservesState(bool sdCard) {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, sdCard);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile incomingProfile("Road");
    incomingProfile.description = "Restored profile";
    incomingProfile.settings.bytes[0] = 61;
    TEST_ASSERT_TRUE(profiles.saveProfile(incomingProfile).success);
    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.mutableSettings().slot0_default.profileName = "Road";
    source.mutableSettings().brightness = 88;
    TEST_ASSERT_TRUE(source.setWifiStaSlotCredentials(0, "LongPrimaryNetwork", "password-one", "Long", 0));
    JsonDocument incoming;
    downloadCurrentHttpBackup(source, incoming);

    V1Profile originalProfile("Road");
    originalProfile.description = "Original profile";
    originalProfile.settings.bytes[0] = 17;
    TEST_ASSERT_TRUE(profiles.saveProfile(originalProfile).success);
    source.mutableSettings().brightness = 33;
    TEST_ASSERT_TRUE(source.setWifiStaSlotCredentials(0, "Short", "password-two", "Short", 0));
    TEST_ASSERT_TRUE(source.save());

    // Arduino String retains capacity when shortened. Reload the short source
    // so the alias is inline and copying the incoming long name must allocate.
    SettingsManager manager(storage, profiles);
    manager.load();
    TEST_ASSERT_EQUAL_STRING("Short", manager.get().wifiClientSSID.c_str());
    const V1Settings before = manager.get();
    const auto backupBefore = readFileToString(filesystem, SETTINGS_BACKUP_PATH);
    const auto secretBefore = readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH);
    if (sdCard) {
        TEST_ASSERT_FALSE(backupBefore.empty());
        TEST_ASSERT_FALSE(secretBefore.empty());
    }
    auto runtime = actualBackupRuntime(manager);
    restoreAliasSyncCalls = 0;
    runtime.syncAfterRestore = [](void*) { ++restoreAliasSyncCalls; };
    String body;
    serializeJson(incoming, body);
    WebServer rejected(80);
    // Baseline retries this same allocation in both restore helpers and the
    // NVS writer. All three may fail; the fixed first check must stop after one.
    mockStringCopyAssignmentFailureSource = &manager.get().wifiStaSlots[0].ssid;
    mockStringCopyAssignmentFailuresRemaining = 3;
    BackupApiService::handleApiRestoreBody(
        rejected, runtime, reinterpret_cast<const uint8_t*>(body.c_str()), body.length(),
        nullptr, nullptr, nullptr, nullptr);
    const auto remainingFailures = mockStringCopyAssignmentFailuresRemaining;
    mockStringCopyAssignmentFailureSource = nullptr;
    mockStringCopyAssignmentFailuresRemaining = 0;
    TEST_ASSERT_EQUAL_INT(500, rejected.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT(2, remainingFailures);
    TEST_ASSERT_EQUAL_UINT(0, restoreAliasSyncCalls);
    assertSettingsEqual(before, manager.get());
    TEST_ASSERT_EQUAL_STRING("password-two", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING(backupBefore.c_str(), readFileToString(filesystem, SETTINGS_BACKUP_PATH).c_str());
    TEST_ASSERT_EQUAL_STRING(secretBefore.c_str(), readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH).c_str());
    TEST_ASSERT_FALSE(filesystem.exists(RESTORE_TRANSACTION_PATH));
    V1Profile retained;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", retained));
    TEST_ASSERT_EQUAL_STRING("Original profile", retained.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(17, retained.settings.bytes[0]);
    TEST_ASSERT_EQUAL_UINT(1, profiles.listProfilesResult().profiles.size());
    WebServer status(80);
    WifiClientApiService::handleApiStatus(status, actualWifiPriorityRuntime(manager), nullptr, nullptr);
    JsonDocument statusDoc;
    TEST_ASSERT_FALSE(deserializeJson(statusDoc, status.lastBody));
    TEST_ASSERT_EQUAL_STRING("Short", statusDoc["savedSSID"].as<const char*>());
    SettingsManager rejectedReload(storage, profiles);
    rejectedReload.load();
    assertSettingsEqual(before, rejectedReload.get());
    TEST_ASSERT_EQUAL_STRING("password-two", rejectedReload.getWifiStaSlotPassword(0).c_str());

    WebServer retry(80);
    BackupApiService::handleApiRestoreBody(
        retry, runtime, reinterpret_cast<const uint8_t*>(body.c_str()), body.length(),
        nullptr, nullptr, nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, retry.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT(1, restoreAliasSyncCalls);
    TEST_ASSERT_EQUAL_STRING("LongPrimaryNetwork", manager.get().wifiClientSSID.c_str());
    // HTTP export omits passwords; an unrelated old SSID must not supply one.
    TEST_ASSERT_EQUAL_STRING("", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_UINT8(88, manager.get().brightness);
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", retained));
    TEST_ASSERT_EQUAL_STRING("Restored profile", retained.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(61, retained.settings.bytes[0]);
    SettingsManager retryReload(storage, profiles);
    retryReload.load();
    assertSettingsEqual(manager.get(), retryReload.get());
    TEST_ASSERT_EQUAL_STRING("", retryReload.getWifiStaSlotPassword(0).c_str());
}
} // namespace

void test_http_restore_alias_allocation_failure_preserves_littlefs_state_then_retries() {
    assertRestoreAliasFailurePreservesState(false);
}

void test_http_restore_alias_allocation_failure_preserves_sd_state_then_retries() {
    assertRestoreAliasFailurePreservesState(true);
}

namespace {

void failWritesAfterBackupRoadCommit(const char*, const char* destination) {
    if (std::string(destination) == "/v1profiles/Road.json.meta") {
        fs::g_mock_fs_rename_state.afterRename = nullptr;
        fs::mock_set_fs_write_budget(0);
    }
}

void seedBackupJournalFixture(fs::FS& filesystem, SettingsManager& manager, JsonDocument& incoming) {
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile original("Road");
    original.description = "before";
    original.settings.bytes[0] = 17;
    TEST_ASSERT_TRUE(profiles.saveProfile(original).success);
    makeCurrentV21Source(manager.mutableSettings());
    manager.mutableSettings().slot0_default.profileName = "Road";
    manager.mutableSettings().brightness = 33;
    TEST_ASSERT_TRUE(manager.save());
    downloadCurrentHttpBackup(manager, incoming);
    incoming["brightness"] = 88;
    incoming["profiles"][0]["description"] = "after";
    incoming["profiles"][0]["bytes"][0] = 70;
}

void failRestoreWithOneWriteOutage(SettingsManager& manager, JsonDocument& incoming,
                                  SettingsBackupScope scope = SettingsBackupScope::Full) {
    JsonObject second = incoming["profiles"].as<JsonArray>().add<JsonObject>();
    second.set(incoming["profiles"][0]);
    second["name"] = "Second";
    // The first replacement is durable. One sustained filesystem write outage
    // then prevents both the second profile write and immediate compensation.
    fs::g_mock_fs_rename_state.afterRename = failWritesAfterBackupRoadCommit;
    TEST_ASSERT_FALSE(manager.applyBackupDocument(incoming, true, {}, scope).success);
    TEST_ASSERT_NULL(fs::g_mock_fs_rename_state.afterRename);
    V1Profile changed;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", changed));
    TEST_ASSERT_EQUAL_STRING("after", changed.description.c_str());
    TEST_ASSERT_EQUAL_UINT8(33, manager.get().brightness);
}

void assertBackupHasOriginalProfile(fs::FS& filesystem) {
    JsonDocument backup;
    TEST_ASSERT_TRUE(loadJsonFile(filesystem, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_TRUE(validateCurrentBackupDocumentShape(backup));
    TEST_ASSERT_EQUAL_UINT8(33, backup["brightness"].as<int>());
    TEST_ASSERT_EQUAL_UINT(1, backup["profiles"].size());
    TEST_ASSERT_EQUAL_STRING("before", backup["profiles"][0]["description"].as<const char*>());
    TEST_ASSERT_EQUAL_UINT8(17, backup["profiles"][0]["bytes"][0].as<int>());
}

void assertPendingRestoreBlocksNewBackupSnapshots(SettingsBackupScope scope) {
    fs::FS filesystem(g_tempRoot);
    SettingsManager manager(storage, profiles);
    JsonDocument incoming;
    seedBackupJournalFixture(filesystem, manager, incoming);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    failRestoreWithOneWriteOutage(manager, incoming, scope);
    TEST_ASSERT_TRUE(filesystem.exists(RESTORE_TRANSACTION_PATH));

    BackupApiService::BackupSnapshotCache cache;
    WebServer download(80);
    BackupApiService::handleApiBackup(download, cache, actualBackupRuntime(manager), nullptr, nullptr);
    BackupApiService::releaseBackupSnapshotCache(cache);
    TEST_ASSERT_EQUAL_INT(503, download.lastStatusCode);
    TEST_ASSERT_TRUE(manager.recoveryPending());
    TEST_ASSERT_FALSE(manager.backupToSD());
    manager.serviceDeferredBackup(2000);
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    assertBackupHasOriginalProfile(filesystem);

    // A blocked producer must not leave provisional bytes queued for a writer
    // that runs after storage recovers but before main-thread recovery retries.
    fs::mock_reset_fs_write_budget();
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));
    assertBackupHasOriginalProfile(filesystem);
    JsonDocument recovered;
    downloadCurrentHttpBackup(manager, recovered);
    TEST_ASSERT_EQUAL_STRING("before", recovered["profiles"][0]["description"].as<const char*>());
    TEST_ASSERT_FALSE(filesystem.exists(RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_FALSE(manager.recoveryPending());
    manager.serviceDeferredBackup(4000);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    assertBackupHasOriginalProfile(filesystem);
}

} // namespace

void test_failed_restore_blocks_http_and_deferred_snapshots_until_rollback() {
    assertPendingRestoreBlocksNewBackupSnapshots(SettingsBackupScope::Full);
}

void test_failed_profiles_only_restore_blocks_backup_snapshots_until_rollback() {
    assertPendingRestoreBlocksNewBackupSnapshots(SettingsBackupScope::ProfilesOnly);
}

void test_synchronous_backup_recovers_failed_restore_before_snapshot() {
    fs::FS filesystem(g_tempRoot);
    SettingsManager manager(storage, profiles);
    JsonDocument incoming;
    seedBackupJournalFixture(filesystem, manager, incoming);
    failRestoreWithOneWriteOutage(manager, incoming);
    fs::mock_reset_fs_write_budget();
    TEST_ASSERT_TRUE(manager.backupToSD());
    TEST_ASSERT_FALSE(filesystem.exists(RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_FALSE(manager.recoveryPending());
    assertBackupHasOriginalProfile(filesystem);
}

void test_deferred_backup_never_queues_a_failed_restore_snapshot() {
    fs::FS filesystem(g_tempRoot);
    SettingsManager manager(storage, profiles);
    JsonDocument incoming;
    seedBackupJournalFixture(filesystem, manager, incoming);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    failRestoreWithOneWriteOutage(manager, incoming);
    manager.serviceDeferredBackup(2000);
    fs::mock_reset_fs_write_budget();
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_TRUE(filesystem.exists(RESTORE_TRANSACTION_PATH));
    assertBackupHasOriginalProfile(filesystem);
}

void test_pre_failure_queued_backup_remains_authoritative_during_pending_rollback() {
    fs::FS filesystem(g_tempRoot);
    SettingsManager manager(storage, profiles);
    JsonDocument incoming;
    seedBackupJournalFixture(filesystem, manager, incoming);
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.serviceDeferredBackup(1000);
    failRestoreWithOneWriteOutage(manager, incoming);
    fs::mock_reset_fs_write_budget();
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    TEST_ASSERT_TRUE(filesystem.exists(RESTORE_TRANSACTION_PATH));
    assertBackupHasOriginalProfile(filesystem);
}

void test_committed_restore_journal_cleanup_does_not_mark_catalog_provisional() {
    fs::FS filesystem(g_tempRoot);
    SettingsManager manager(storage, profiles);
    JsonDocument incoming;
    seedBackupJournalFixture(filesystem, manager, incoming);
    manager.utLeaveRestoreJournalAfterCommit(true);
    TEST_ASSERT_TRUE(manager.applyBackupDocument(incoming, true).success);
    TEST_ASSERT_FALSE(manager.recoveryPending());
    fs::mock_fail_next_remove(RESTORE_TRANSACTION_PATH);
    BackupApiService::BackupSnapshotCache cache;
    WebServer download(80);
    BackupApiService::handleApiBackup(download, cache, actualBackupRuntime(manager), nullptr, nullptr);
    BackupApiService::releaseBackupSnapshotCache(cache);
    TEST_ASSERT_EQUAL_INT(503, download.lastStatusCode);
    TEST_ASSERT_TRUE(filesystem.exists(RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_FALSE(manager.recoveryPending());
    JsonDocument recovered;
    downloadCurrentHttpBackup(manager, recovered);
    TEST_ASSERT_EQUAL_STRING("after", recovered["profiles"][0]["description"].as<const char*>());
    TEST_ASSERT_EQUAL_UINT8(88, recovered["brightness"].as<int>());
    TEST_ASSERT_FALSE(filesystem.exists(RESTORE_TRANSACTION_PATH));
}

void test_full_restore_credential_rollback_still_blocks_backup_snapshots() {
    fs::FS filesystem(g_tempRoot);
    SettingsManager manager(storage, profiles);
    JsonDocument unused;
    seedBackupJournalFixture(filesystem, manager, unused);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));
    JsonDocument incoming;
    incoming["_type"] = "v1simple_backup";
    JsonObject slot = incoming["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");
    mock_preferences::set_fail_writes_for_key(kNvsWifiStaSlotPassword[0]);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(incoming, true).success);
    TEST_ASSERT_TRUE(manager.recoveryPending());
    BackupApiService::BackupSnapshotCache cache;
    WebServer download(80);
    BackupApiService::handleApiBackup(download, cache, actualBackupRuntime(manager), nullptr, nullptr);
    BackupApiService::releaseBackupSnapshotCache(cache);
    TEST_ASSERT_EQUAL_INT(503, download.lastStatusCode);
    TEST_ASSERT_FALSE(manager.backupToSD());
    TEST_ASSERT_TRUE(filesystem.exists(RESTORE_TRANSACTION_PATH));
    mock_preferences::set_fail_writes_for_key(nullptr);
    JsonDocument recovered;
    downloadCurrentHttpBackup(manager, recovered);
    TEST_ASSERT_FALSE(manager.recoveryPending());
    TEST_ASSERT_FALSE(filesystem.exists(RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_EQUAL_STRING("OldNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", manager.getWifiStaSlotPassword(0).c_str());
}

void test_healthy_restore_and_rollback_keep_backup_snapshots_available() {
    for (bool failNvs : {false, true}) {
        if (failNvs) { tearDown(); setUp(); }
        fs::FS filesystem(g_tempRoot);
        SettingsManager manager(storage, profiles);
        JsonDocument incoming;
        seedBackupJournalFixture(filesystem, manager, incoming);
        if (failNvs) mock_preferences::set_fail_writes_for_key(kNvsBrightness);
        TEST_ASSERT_EQUAL(!failNvs, manager.applyBackupDocument(incoming, true).success);
        mock_preferences::set_fail_writes_for_key(nullptr);
        TEST_ASSERT_FALSE(filesystem.exists(RESTORE_TRANSACTION_PATH));
        TEST_ASSERT_FALSE(manager.recoveryPending());
        JsonDocument downloaded;
        downloadCurrentHttpBackup(manager, downloaded);
        TEST_ASSERT_EQUAL_STRING(failNvs ? "before" : "after",
                                downloaded["profiles"][0]["description"].as<const char*>());
        TEST_ASSERT_EQUAL_INT(failNvs ? 33 : 88, downloaded["brightness"].as<int>());
        TEST_ASSERT_TRUE(manager.backupToSD());
    }
}

void test_delete_journal_blocks_unassigned_catalog_export_until_rollback() {
    fs::FS filesystem(g_tempRoot);
    SettingsManager manager(storage, profiles);
    JsonDocument incoming;
    seedBackupJournalFixture(filesystem, manager, incoming);
    manager.mutableSettings().slot0_default.profileName = "";
    TEST_ASSERT_TRUE(manager.save());
    manager.utInterruptProfileDeleteAfterProfile(true);
    TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Road").success());
    fs::mock_set_fs_write_budget(0);
    BackupApiService::BackupSnapshotCache cache;
    WebServer download(80);
    BackupApiService::handleApiBackup(download, cache, actualBackupRuntime(manager), nullptr, nullptr);
    BackupApiService::releaseBackupSnapshotCache(cache);
    TEST_ASSERT_EQUAL_INT(503, download.lastStatusCode);
    TEST_ASSERT_TRUE(manager.recoveryPending());
    TEST_ASSERT_FALSE(manager.backupToSD());
    assertBackupHasOriginalProfile(filesystem);
    fs::mock_reset_fs_write_budget();
    JsonDocument recovered;
    downloadCurrentHttpBackup(manager, recovered);
    TEST_ASSERT_EQUAL_UINT(1, recovered["profiles"].size());
    TEST_ASSERT_EQUAL_STRING("before", recovered["profiles"][0]["description"].as<const char*>());
    TEST_ASSERT_FALSE(filesystem.exists(PROFILE_DELETE_TRANSACTION_PATH));
    TEST_ASSERT_FALSE(manager.recoveryPending());
}

void test_catalog_only_backup_mismatch_refresh_survives_second_reboot() {
    for (bool interruptRefresh : {false, true}) {
        if (interruptRefresh) { tearDown(); setUp(); }
        fs::FS filesystem(g_tempRoot);
        SettingsManager manager(storage, profiles);
        JsonDocument incoming;
        seedBackupJournalFixture(filesystem, manager, incoming);
        failRestoreWithOneWriteOutage(manager, incoming);
        fs::mock_reset_fs_write_budget();
        // Model a valid mixed snapshot produced by the older firmware. Its
        // settings match healthy NVS; only the profile catalog is provisional.
        JsonDocument oldBackup;
        TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
            oldBackup, manager.get(), profiles, BackupPayloadBuilder::BackupTransport::SdBackup, 1000).safeToCommit);
        writeJsonFile(filesystem, SETTINGS_BACKUP_PATH, oldBackup);
        resetDeferredSettingsBackupStateForTest();
        V1ProfileManager rebootProfiles;
        TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
        SettingsManager reboot(storage, rebootProfiles);
        reboot.load();
        if (interruptRefresh) {
            // Recovery finishes and removes the journal, then the backup write
            // fails. A further reset must not lose the catalog refresh intent.
            fs::g_mock_fs_rename_state.afterRename = failWritesAfterBackupRoadCommit;
        }
        reboot.checkAndRestoreFromSD();
        TEST_ASSERT_FALSE(filesystem.exists(RESTORE_TRANSACTION_PATH));
        if (interruptRefresh) {
            TEST_ASSERT_TRUE(reboot.deferredBackupPending());
            fs::mock_reset_fs_write_budget();
            resetDeferredSettingsBackupStateForTest();
            V1ProfileManager nextProfiles;
            TEST_ASSERT_TRUE(nextProfiles.begin(storage));
            SettingsManager nextBoot(storage, nextProfiles);
            nextBoot.load();
            nextBoot.checkAndRestoreFromSD();
        }
        assertBackupHasOriginalProfile(filesystem);
    }
}

void test_unreadable_catalog_backup_comparison_preserves_existing_backup_then_retries() {
    fs::FS filesystem(g_tempRoot);
    SettingsManager manager(storage, profiles);
    JsonDocument incoming;
    seedBackupJournalFixture(filesystem, manager, incoming);
    manager.mutableSettings().slot0_default.profileName = "";
    TEST_ASSERT_TRUE(manager.save());
    const std::string original = readFileToString(filesystem, SETTINGS_BACKUP_PATH);
    fs::mock_fail_read_opens_for_full_path((g_tempRoot / "v1profiles/Road.json").c_str());
    manager.checkAndRestoreFromSD();
    TEST_ASSERT_TRUE(manager.deferredBackupPending());
    TEST_ASSERT_EQUAL_STRING(original.c_str(), readFileToString(filesystem, SETTINGS_BACKUP_PATH).c_str());
    manager.serviceDeferredBackup(2000);
    fs::mock_fail_read_opens_for_full_path(nullptr);
    TEST_ASSERT_FALSE(runDeferredSettingsBackupWriterOnceForTest(storage));
    manager.serviceDeferredBackup(10000);
    TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    assertBackupHasOriginalProfile(filesystem);
}

void test_current_http_restore_removes_profile_absent_from_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.description = "Saved in backup";
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    manager.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    JsonDocument backup;
    downloadCurrentHttpBackup(manager, backup);
    TEST_ASSERT_EQUAL_UINT(1, backup["profiles"].size());
    V1Profile local("LocalOnly");
    local.description = "Added after backup";
    TEST_ASSERT_TRUE(profiles.saveProfile(local).success);
    manager.mutableSettings().slot1_highway.profileName = "LocalOnly";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    TEST_ASSERT_TRUE(backupDocumentCanApply(backup, manager.get(), profiles));
    TEST_ASSERT_EQUAL_INT(200, restoreHttpBackup(manager, backup));
    TEST_ASSERT_EQUAL_UINT(1, profiles.listProfilesResult().profiles.size());
    V1Profile retained;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", retained));
    TEST_ASSERT_EQUAL_STRING("Saved in backup", retained.description.c_str());
    TEST_ASSERT_FALSE(profiles.loadProfile("LocalOnly", retained));
    TEST_ASSERT_EQUAL_STRING("Road", manager.get().slot0_default.profileName.c_str());
    TEST_ASSERT_EQUAL_STRING("", manager.get().slot1_highway.profileName.c_str());

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT(1, rebootProfiles.listProfilesResult().profiles.size());
    TEST_ASSERT_FALSE(rebootProfiles.loadProfile("LocalOnly", retained));
    TEST_ASSERT_EQUAL_STRING("", rebooted.get().slot1_highway.profileName.c_str());
}

void test_current_http_restore_replaces_disjoint_full_catalog() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    JsonDocument backup;
    downloadCurrentHttpBackup(manager, backup);
    TEST_ASSERT_EQUAL_UINT(1, backup["profiles"].size());

    TEST_ASSERT_TRUE(profiles.deleteProfile("Road"));
    for (int index = 0; index < 10; ++index) {
        const String name = String("Local") + String(index);
        TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile(name)).success);
    }
    TEST_ASSERT_EQUAL_UINT(10, profiles.listProfilesResult().profiles.size());

    TEST_ASSERT_TRUE(backupDocumentCanApply(backup, manager.get(), profiles));
    mock_preferences::set_fail_writes_for_key(kNvsBrightness);
    TEST_ASSERT_EQUAL_INT(500, restoreHttpBackup(manager, backup));
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_EQUAL_UINT(10, profiles.listProfilesResult().profiles.size());
    V1Profile restored;
    TEST_ASSERT_FALSE(profiles.loadProfile("Road", restored));
    for (int index = 0; index < 10; ++index) {
        const String name = String("Local") + String(index);
        TEST_ASSERT_TRUE(profiles.loadProfile(name, restored));
    }
    TEST_ASSERT_FALSE(fs.exists(RESTORE_TRANSACTION_PATH));

    TEST_ASSERT_EQUAL_INT(200, restoreHttpBackup(manager, backup));
    TEST_ASSERT_EQUAL_UINT(1, profiles.listProfilesResult().profiles.size());
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", restored));
    for (int index = 0; index < 10; ++index) {
        const String name = String("Local") + String(index);
        TEST_ASSERT_FALSE(profiles.loadProfile(name, restored));
    }
}

void test_current_sd_restore_replaces_profile_absent_from_backup() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Road")).success);
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    TEST_ASSERT_TRUE(manager.backupToSD());

    JsonDocument backup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_TRUE(validateCurrentBackupDocumentShape(backup));
    TEST_ASSERT_EQUAL_UINT(1, backup["profiles"].size());
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("LocalOnly")).success);
    TEST_ASSERT_TRUE(backupDocumentCanApply(backup, manager.get(), profiles));

    TEST_ASSERT_TRUE(manager.restoreFromSD());
    TEST_ASSERT_EQUAL_UINT(1, profiles.listProfilesResult().profiles.size());
    V1Profile retained;
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", retained));
    TEST_ASSERT_FALSE(profiles.loadProfile("LocalOnly", retained));
}

void test_current_http_empty_catalog_restore_rolls_back_after_settings_write_failure() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    JsonDocument backup;
    downloadCurrentHttpBackup(manager, backup);
    TEST_ASSERT_EQUAL_UINT(0, backup["profiles"].size());

    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("LocalOnly")).success);
    manager.mutableSettings().slot0_default.profileName = "LocalOnly";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    TEST_ASSERT_TRUE(backupDocumentCanApply(backup, manager.get(), profiles));

    mock_preferences::set_fail_writes_for_key(kNvsBrightness);
    TEST_ASSERT_EQUAL_INT(500, restoreHttpBackup(manager, backup));
    mock_preferences::set_fail_writes_for_key(nullptr);
    V1Profile restored;
    TEST_ASSERT_TRUE(profiles.loadProfile("LocalOnly", restored));
    TEST_ASSERT_EQUAL_STRING("LocalOnly", manager.get().slot0_default.profileName.c_str());
    TEST_ASSERT_FALSE(fs.exists(RESTORE_TRANSACTION_PATH));

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("LocalOnly", restored));
    TEST_ASSERT_EQUAL_STRING("LocalOnly", rebooted.get().slot0_default.profileName.c_str());

    TEST_ASSERT_TRUE(backupDocumentCanApply(backup, rebooted.get(), rebootProfiles));
    TEST_ASSERT_EQUAL_INT(200, restoreHttpBackup(rebooted, backup));
    TEST_ASSERT_EQUAL_UINT(0, rebootProfiles.listProfilesResult().profiles.size());
    TEST_ASSERT_EQUAL_STRING("", rebooted.get().slot0_default.profileName.c_str());
    SettingsManager afterReplacement(storage, rebootProfiles);
    afterReplacement.load();
    TEST_ASSERT_EQUAL_STRING("", afterReplacement.get().slot0_default.profileName.c_str());
}

void test_current_http_empty_catalog_interruption_restores_profile_on_reboot() {
    fs::FS fs(g_tempRoot);
    // Keep the recovery source to the restore journal: no SD backup may
    // recreate the profile independently and mask a missed journal rollback.
    storage.setFilesystem(&fs, false);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    JsonDocument backup;
    downloadCurrentHttpBackup(manager, backup);
    TEST_ASSERT_EQUAL_UINT(0, backup["profiles"].size());

    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("LocalOnly")).success);
    manager.mutableSettings().slot0_default.profileName = "LocalOnly";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    manager.utInterruptRestoreAfterProfiles(true);
    TEST_ASSERT_EQUAL_INT(500, restoreHttpBackup(manager, backup));
    TEST_ASSERT_TRUE(fs.exists(RESTORE_TRANSACTION_PATH));
    V1Profile restored;
    TEST_ASSERT_FALSE(profiles.loadProfile("LocalOnly", restored));

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_TRUE(rebootProfiles.loadProfile("LocalOnly", restored));
    TEST_ASSERT_EQUAL_STRING("LocalOnly", rebooted.get().slot0_default.profileName.c_str());
    TEST_ASSERT_FALSE(fs.exists(RESTORE_TRANSACTION_PATH));
}

void test_legacy_partial_restore_keeps_unmentioned_profiles() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("LocalOnly")).success);
    SettingsManager manager(storage, profiles);
    JsonDocument legacy;
    JsonObject incoming = legacy["profiles"].to<JsonArray>().add<JsonObject>();
    incoming["name"] = "Road";
    JsonArray bytes = incoming["bytes"].to<JsonArray>();
    for (int index = 0; index < 6; ++index) bytes.add(static_cast<uint8_t>(index + 1));

    TEST_ASSERT_TRUE(backupDocumentCanApply(legacy, manager.get(), profiles));
    TEST_ASSERT_TRUE(manager.applyBackupDocument(legacy, true).success);
    TEST_ASSERT_EQUAL_UINT(2, profiles.listProfilesResult().profiles.size());
    V1Profile retained;
    TEST_ASSERT_TRUE(profiles.loadProfile("LocalOnly", retained));
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", retained));
}

void assert_generated_http_backup_round_trip(bool sd) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, sd);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.mutableSettings().brightness = 61;
    BackupApiService::BackupSnapshotCache cache;
    WebServer download(80);
    BackupApiService::handleApiBackup(download, cache, actualBackupRuntime(source), nullptr, nullptr);
    BackupApiService::releaseBackupSnapshotCache(cache);
    TEST_ASSERT_EQUAL_INT(200, download.lastStatusCode);
    JsonDocument exported;
    TEST_ASSERT_FALSE(deserializeJson(exported, download.lastBody));
    TEST_ASSERT_TRUE(exported["wifiStaSlots"].is<JsonArrayConst>());
    TEST_ASSERT_EQUAL_UINT(0, exported["wifiStaSlots"].size());
    TEST_ASSERT_TRUE(exported["_crc32"].isNull()); // HTTP exports intentionally omit the SD checksum.

    SettingsManager target(storage, profiles);
    WebServer upload(80);
    BackupApiService::handleApiRestoreBody(
        upload, actualBackupRuntime(target), reinterpret_cast<const uint8_t*>(download.lastBody.c_str()),
        download.lastBody.length(), nullptr, nullptr, nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, upload.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT8(61, target.get().brightness);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(61, rebooted.get().brightness);
    TEST_ASSERT_FALSE(fs.exists(WIFI_CLIENT_SD_SECRET_PATH));
}

void test_generated_http_backup_round_trip_on_littlefs() { assert_generated_http_backup_round_trip(false); }
void test_generated_http_backup_round_trip_on_sd() { assert_generated_http_backup_round_trip(true); }

void test_wifi_default_labels_preserve_exact_ssids_and_remain_backupable_after_reboot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    const char* ssids[] = {" Primary ", " Garage ", "   ", " Road "};
    const char* labels[] = {"Saved", "Garage", "Saved", "Custom"};
    for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(
            index, ssids[index], "password123", index == 3 ? " Custom " : "", index));
        TEST_ASSERT_EQUAL_STRING(ssids[index], manager.get().wifiStaSlots[index].ssid.c_str());
        TEST_ASSERT_EQUAL_STRING(labels[index], manager.get().wifiStaSlots[index].label.c_str());
    }

    BackupApiService::BackupSnapshotCache cache;
    WebServer download(80);
    BackupApiService::handleApiBackup(download, cache, actualBackupRuntime(manager), nullptr, nullptr);
    BackupApiService::releaseBackupSnapshotCache(cache);
    TEST_ASSERT_EQUAL_INT(200, download.lastStatusCode);
    TEST_ASSERT_TRUE(manager.backupToSD());

    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_TRUE(rebooted.getNvsDiagnostic().healthy);
    for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
        TEST_ASSERT_EQUAL_STRING(ssids[index], rebooted.get().wifiStaSlots[index].ssid.c_str());
        TEST_ASSERT_EQUAL_STRING(labels[index], rebooted.get().wifiStaSlots[index].label.c_str());
    }
}

void test_current_backup_schema_rejects_unknown_or_invalid_fields_before_any_mutation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile profile("Road");
    profile.description = "Original profile";
    TEST_ASSERT_TRUE(profiles.saveProfile(profile).success);

    V1Settings desired;
    desired.brightness = 77;
    desired.colorBogey = 0x1234;
    desired.wifiStaSlots[0].ssid = "DesiredNet";
    desired.wifiStaSlots[0].label = "Desired";
    desired.wifiStaSlots[0].priority = 0;
    desired.slot0_default.profileName = "Road";
    desired.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
    JsonDocument base;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
        base, desired, profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 1000).safeToCommit);
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().brightness = 61;
    manager.mutableSettings().colorBogey = 0x4567;
    manager.mutableSettings().wifiStaSlots[0].ssid = "BeforeNet";
    manager.mutableSettings().wifiStaSlots[0].label = "Before";
    manager.mutableSettings().slot0_default.profileName = "Road";
    TEST_ASSERT_TRUE(manager.save());
    const V1Settings before = manager.get();

    const auto rejectsWithoutMutation = [&](const auto& mutate) {
        JsonDocument doc;
        TEST_ASSERT_TRUE(doc.set(base.as<JsonObjectConst>()));
        TEST_ASSERT_FALSE(doc.overflowed());
        mutate(doc);
        TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
        TEST_ASSERT_EQUAL_UINT8(61, manager.get().brightness);
        TEST_ASSERT_EQUAL_HEX16(0x4567, manager.get().colorBogey);
        TEST_ASSERT_EQUAL_STRING("BeforeNet", manager.get().wifiStaSlots[0].ssid.c_str());
        assertSettingsEqual(before, manager.get());
        V1Profile retained;
        TEST_ASSERT_TRUE(profiles.loadProfile("Road", retained));
        TEST_ASSERT_EQUAL_STRING("Original profile", retained.description.c_str());
    };

    rejectsWithoutMutation([](JsonDocument& doc) { doc["slot0ProfielName"] = "Road"; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["wifiStaSlots"][0]["lable"] = "Typo"; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["profiles"][0]["descriptino"] = "Typo"; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["brightness"] = "bad"; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["brightness"] = 0; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["hideWifiIcon"] = 1; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["obdScanWindowMs"] = 999; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["slot0Volume"] = 255; doc["slot0MuteVolume"] = 4; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["wifiClientSSID"] = "DifferentNet"; });
    rejectsWithoutMutation([](JsonDocument& doc) {
        doc["colorBarS3"] = static_cast<uint16_t>(doc["colorBarS3"].as<uint16_t>() ^ 1u);
    });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["apSSID"] = ""; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["proxyName"] = ""; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc.remove("proxyDisplayLabel"); });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["proxyDisplayLabel"] = " padded "; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["proxyDisplayLabel"] = 123; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["proxyDisplayLabel"] = nullptr; });
    rejectsWithoutMutation([](JsonDocument& doc) {
        doc["proxyBLE"] = true;
        doc["obdEnabled"] = true;
    });
    rejectsWithoutMutation([](JsonDocument& doc) {
        doc["autoPushProfileSchemaVersion"] = V1_PROFILE_PREVIOUS_SCHEMA_VERSION;
    });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["profiles"][0]["schemaVersion"] = 2; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["profiles"][0]["description"] = nullptr; });
    rejectsWithoutMutation([](JsonDocument& doc) {
        doc["profiles"][0]["detector"]["volume"]["policy"] = "temporary";
    });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["slot0Mode"] = 1; });
    rejectsWithoutMutation([](JsonDocument& doc) {
        doc["slot0Volume"] = 3;
        doc["slot0MuteVolume"] = 3;
    });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["slot0DarkMode"] = true; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["slot0MuteToZero"] = true; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["slot0Name"] = "Commute"; });
    rejectsWithoutMutation([](JsonDocument& doc) { doc["wifiStaSlots"][0]["label"] = ""; });
    rejectsWithoutMutation([](JsonDocument& doc) {
        JsonObject slot = doc["wifiStaSlots"].as<JsonArray>().add<JsonObject>();
        slot["index"] = 1;
        slot["ssid"] = "";
        slot["label"] = "Ignored";
        slot["priority"] = 1;
        slot["lastConnectedAtSec"] = 1;
    });
    rejectsWithoutMutation([](JsonDocument& doc) {
        JsonObject slot = doc["wifiStaSlots"].as<JsonArray>().add<JsonObject>();
        slot["index"] = 1;
        slot["ssid"] = "";
        slot["label"] = "";
        slot["priority"] = 0;
        slot["lastConnectedAtSec"] = 0;
    });
    static constexpr const char* kColorKeys[] = {
        "colorBogey", "colorFrequency", "colorArrowFront", "colorArrowSide", "colorArrowRear",
        "colorBandL", "colorBandKa", "colorBandK", "colorBandX", "colorBandPhoto",
        "colorWiFiIcon", "colorWiFiConnected", "colorBleConnected", "colorBleDisconnected",
        "colorBar1", "colorBar2", "colorBar3", "colorBar4", "colorBar5", "colorBar6",
        "colorBarS1", "colorBarS2", "colorBarS3", "colorBarS4", "colorBarS5", "colorBarS6",
        "colorBarS7", "colorBarS8", "colorMuted", "colorPersisted", "colorVolumeMain",
        "colorVolumeMute", "colorRssiV1", "colorRssiProxy", "colorObd", "colorAlpConnected",
        "colorAlpDli", "colorAlpLidActive", "colorAlpAlert", "slot0Color", "slot1Color",
        "slot2Color",
    };
    for (const char* key : kColorKeys) {
        rejectsWithoutMutation([&](JsonDocument& doc) { doc[key] = 0; });
        rejectsWithoutMutation([&](JsonDocument& doc) { doc[key] = "123"; });
        rejectsWithoutMutation([&](JsonDocument& doc) { doc.remove(key); });
    }
    for (const char* key : {"freqUseBandColor", "hideWifiIcon", "hideProfileIndicator", "hideBatteryIcon",
                            "showBatteryPercent", "hideBleIcon", "hideVolumeIndicator", "hideRssiIndicator"}) {
        rejectsWithoutMutation([&](JsonDocument& doc) { doc[key] = 1; });
        rejectsWithoutMutation([&](JsonDocument& doc) { doc.remove(key); });
    }
    rejectsWithoutMutation([](JsonDocument& doc) { doc.remove("_type"); });
    rejectsWithoutMutation([](JsonDocument& doc) { doc.remove("brightness"); });
    rejectsWithoutMutation([](JsonDocument& doc) { doc.remove("slot0Name"); });
    rejectsWithoutMutation([](JsonDocument& doc) { doc.remove("profiles"); });
}

void test_backup_builder_rejects_noncanonical_live_current_state_for_http_and_sd() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));

    const auto rejects = [&](const auto& mutate) {
        V1Settings source;
        mutate(source);
        for (const auto transport : {BackupPayloadBuilder::BackupTransport::HttpDownload,
                                     BackupPayloadBuilder::BackupTransport::SdBackup}) {
            JsonDocument doc;
            TEST_ASSERT_FALSE(BackupPayloadBuilder::buildBackupDocument(
                doc, source, profiles, transport, 1200).safeToCommit);
        }
    };
    rejects([](V1Settings& value) { value.brightness = 0; });
    rejects([](V1Settings& value) { value.gpsBaud = 123; });
    rejects([](V1Settings& value) { value.obdSavedName = " untrimmed"; });
    rejects([](V1Settings& value) { value.obdSavedAddress = "BAD"; });
    rejects([](V1Settings& value) { value.slot0Volume = 3; value.slot0MuteVolume = 0xFF; });
    rejects([](V1Settings& value) { value.slot0_default.mode = static_cast<V1Mode>(9); });
    rejects([](V1Settings& value) { value.slot0AlertPersist = 6; });
    rejects([](V1Settings& value) { value.slot0Color = 0; });
    rejects([](V1Settings& value) { value.colorBogey = 0; });
    rejects([](V1Settings& value) { value.apSSID = ""; });
    rejects([](V1Settings& value) { value.proxyName = ""; });
    rejects([](V1Settings& value) { value.proxyDisplayLabel = "123456789"; });
    rejects([](V1Settings& value) { value.slot0Name = "Commute"; });
    rejects([](V1Settings& value) {
        value.wifiStaSlots[0].ssid = "Configured";
        value.wifiStaSlots[0].label = "";
        value.refreshWifiClientAliasFromSlots();
    });
    rejects([](V1Settings& value) { value.proxyBLE = true; value.obdEnabled = true; });
    rejects([](V1Settings& value) {
        value.autoPushProfileSchemaVersion = V1_PROFILE_PREVIOUS_SCHEMA_VERSION;
    });
    rejects([](V1Settings& value) {
        value.wifiStaSlots[1].label = "Ignored";
        value.wifiStaSlots[1].priority = 2;
        value.wifiStaSlots[1].lastConnectedAtSec = 3;
    });
    rejects([](V1Settings& value) {
        value.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
        value.slot0_default.mode = V1_MODE_ALL_BOGEYS;
    });
    rejects([](V1Settings& value) {
        value.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
        value.slot0Volume = 3;
        value.slot0MuteVolume = 3;
    });
    rejects([](V1Settings& value) {
        value.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
        value.slot0DarkMode = true;
    });
    rejects([](V1Settings& value) {
        value.autoPushProfileSchemaVersion = V1_PROFILE_SCHEMA_VERSION;
        value.slot0MuteToZero = true;
    });
}

void test_generated_current_backup_is_applicable_and_rebuilds_identically() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    manager.mutableSettings().proxyBLE = false;
    manager.mutableSettings().obdEnabled = true;
    manager.mutableSettings().obdSavedAddress = "AA:BB:CC:DD:EE:FF";
    manager.mutableSettings().obdSavedName = "OBD";
    manager.mutableSettings().wifiStaSlots[0].ssid = "RoadNet";
    manager.mutableSettings().wifiStaSlots[0].label = "Road";
    manager.mutableSettings().wifiStaSlots[0].priority = 1;
    manager.mutableSettings().wifiStaSlots[0].lastConnectedAtSec = 55;
    manager.mutableSettings().refreshWifiClientAliasFromSlots();

    auto& source = manager.mutableSettings();
    source.slot0Name = "ZERO";
    source.slot0Color = 0x1111;
    source.slot0VolumeOverride = true;
    source.slot0Volume = 0;
    source.slot0MuteVolume = 0;
    source.slot0DarkModeOverride = true;
    source.slot0DarkMode = false;
    source.slot0_default.profileName = "City";
    source.slot1Name = "ROAD";
    source.slot1Color = 0x2222;
    source.slot1VolumeOverride = true;
    source.slot1Volume = 6;
    source.slot1MuteVolume = 2;
    source.slot1DarkModeOverride = true;
    source.slot1DarkMode = true;
    source.slot1AlertPersist = 3;
    source.slot1PriorityArrow = true;
    source.slot1_highway.profileName = "Highway";
    source.slot2Name = "QUIET";
    source.slot2Color = 0x3333;
    source.slot2AlertPersist = 5;
    source.slot2_comfort.profileName = "Quiet";
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("City")).success);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Highway")).success);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Quiet")).success);

    // Pin the external field sequence independently of the importer/exporter;
    // equal omissions in both paths must not make this round trip pass.
    const char* expectedSlotJson =
        "\"slot0Name\":\"ZERO\",\"slot0Color\":4369,\"slot0Volume\":0,\"slot0MuteVolume\":0,"
        "\"slot0DarkMode\":false,\"slot0VolumeOverride\":true,\"slot0DarkModeOverride\":true,"
        "\"slot0MuteToZero\":false,\"slot0AlertPersist\":0,\"slot0PriorityArrow\":false,"
        "\"slot0ProfileName\":\"City\",\"slot0Mode\":0,"
        "\"slot1Name\":\"ROAD\",\"slot1Color\":8738,\"slot1Volume\":6,\"slot1MuteVolume\":2,"
        "\"slot1DarkMode\":true,\"slot1VolumeOverride\":true,\"slot1DarkModeOverride\":true,"
        "\"slot1MuteToZero\":false,\"slot1AlertPersist\":3,\"slot1PriorityArrow\":true,"
        "\"slot1ProfileName\":\"Highway\",\"slot1Mode\":0,"
        "\"slot2Name\":\"QUIET\",\"slot2Color\":13107,\"slot2Volume\":255,\"slot2MuteVolume\":255,"
        "\"slot2DarkMode\":false,\"slot2VolumeOverride\":false,\"slot2DarkModeOverride\":false,"
        "\"slot2MuteToZero\":false,\"slot2AlertPersist\":5,\"slot2PriorityArrow\":false,"
        "\"slot2ProfileName\":\"Quiet\",\"slot2Mode\":0,\"profiles\":";

    for (const auto transport : {BackupPayloadBuilder::BackupTransport::HttpDownload,
                                 BackupPayloadBuilder::BackupTransport::SdBackup}) {
        JsonDocument first;
        TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
            first, manager.get(), profiles, transport, 4321).safeToCommit);
        TEST_ASSERT_TRUE(validateCurrentBackupDocumentShape(first));
        TEST_ASSERT_TRUE(backupDocumentCanApply(first, manager.get(), profiles));
        String firstJson;
        serializeJson(first, firstJson);
        TEST_ASSERT_NOT_NULL(std::strstr(firstJson.c_str(), expectedSlotJson));
        for (int index = 0; index < 3; ++index) {
            auto recipient = manager.mutableSettings().autoPushSlotView(index);
            recipient.name = "CHANGED";
            recipient.color = 0x4444;
            recipient.volume = 4;
            recipient.muteVolume = 1;
            recipient.volumeOverride = true;
            recipient.darkMode = true;
            recipient.darkModeOverride = true;
            recipient.alertPersist = 1;
            recipient.priorityArrow = !recipient.priorityArrow;
            recipient.config.profileName = "";
        }
        TEST_ASSERT_TRUE(manager.applyBackupDocument(first, true).success);
        TEST_ASSERT_TRUE_MESSAGE(BackupPayloadBuilder::settingsTextIsSerializable(manager.get()),
                                 "applied backup text must remain canonical");
        const uint16_t appliedColors[] = {
            manager.get().colorBogey, manager.get().colorFrequency, manager.get().colorArrowFront,
            manager.get().colorArrowSide, manager.get().colorArrowRear, manager.get().colorBandL,
            manager.get().colorBandKa, manager.get().colorBandK, manager.get().colorBandX,
            manager.get().colorBandPhoto, manager.get().colorWiFiConnected,
            manager.get().colorBleConnected, manager.get().colorBleDisconnected,
            manager.get().colorMuted, manager.get().colorPersisted, manager.get().colorVolumeMain,
            manager.get().colorVolumeMute, manager.get().colorRssiV1, manager.get().colorRssiProxy,
            manager.get().colorObd, manager.get().colorAlpConnected, manager.get().colorAlpDli,
            manager.get().colorAlpLidActive, manager.get().colorAlpAlert, manager.get().slot0Color,
            manager.get().slot1Color, manager.get().slot2Color,
        };
        for (uint16_t color : appliedColors) {
            TEST_ASSERT_NOT_EQUAL_MESSAGE(0, color, "applied backup color must remain nonzero");
        }
        for (uint16_t color : manager.get().colorBars) {
            TEST_ASSERT_NOT_EQUAL_MESSAGE(0, color, "applied backup bar color must remain nonzero");
        }
        TEST_ASSERT_TRUE_MESSAGE(BackupPayloadBuilder::settingsCurrentBackupStateIsCanonical(manager.get()),
                                 "applied backup settings must remain canonical");
        JsonDocument rebuilt;
        TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
            rebuilt, manager.get(), profiles, transport, 4321).safeToCommit);
        String rebuiltJson;
        serializeJson(rebuilt, rebuiltJson);
        TEST_ASSERT_EQUAL_STRING(firstJson.c_str(), rebuiltJson.c_str());
    }
}

void test_slot_modifiers_survive_nvs_reload_and_backup_restore() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    auto& settings = manager.mutableSettings();
    settings.slot1VolumeOverride = true;
    settings.slot1Volume = 8;
    settings.slot1MuteVolume = 2;
    settings.slot1DarkModeOverride = true;
    settings.slot1DarkMode = true;
    TEST_ASSERT_TRUE(manager.save());

    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_TRUE(reloaded.get().slot1VolumeOverride);
    TEST_ASSERT_EQUAL_UINT8(8, reloaded.get().slot1Volume);
    TEST_ASSERT_EQUAL_UINT8(2, reloaded.get().slot1MuteVolume);
    TEST_ASSERT_TRUE(reloaded.get().slot1DarkModeOverride);
    TEST_ASSERT_TRUE(reloaded.get().slot1DarkMode);

    JsonDocument backup;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
        backup, reloaded.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload,
        1000).safeToCommit);
    TEST_ASSERT_TRUE(validateCurrentBackupDocumentShape(backup));
    TEST_ASSERT_TRUE(backupDocumentCanApply(backup, reloaded.get(), profiles));
    auto& changed = reloaded.mutableSettings();
    changed.slot1VolumeOverride = false;
    changed.slot1Volume = 0xFF;
    changed.slot1MuteVolume = 0xFF;
    changed.slot1DarkModeOverride = false;
    changed.slot1DarkMode = false;
    TEST_ASSERT_TRUE(reloaded.applyBackupDocument(backup, true).success);
    TEST_ASSERT_TRUE(reloaded.get().slot1VolumeOverride);
    TEST_ASSERT_EQUAL_UINT8(8, reloaded.get().slot1Volume);
    TEST_ASSERT_EQUAL_UINT8(2, reloaded.get().slot1MuteVolume);
    TEST_ASSERT_TRUE(reloaded.get().slot1DarkModeOverride);
    TEST_ASSERT_TRUE(reloaded.get().slot1DarkMode);
}

void test_current_backup_obd_rssi_round_trips_the_authoritative_range() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    TEST_ASSERT_TRUE_MESSAGE(BackupPayloadBuilder::settingsTextIsSerializable(manager.get()),
                             "default settings text must be canonical");
    TEST_ASSERT_TRUE_MESSAGE(BackupPayloadBuilder::settingsCurrentBackupStateIsCanonical(manager.get()),
                             "default settings must be a canonical v21 source");

    for (const int value : {-100, -91, -40}) {
        manager.mutableSettings().obdMinRssi = static_cast<int8_t>(value);
        TEST_ASSERT_TRUE_MESSAGE(BackupPayloadBuilder::settingsTextIsSerializable(manager.get()),
                                 "round-tripped settings text must stay canonical");
        TEST_ASSERT_TRUE_MESSAGE(BackupPayloadBuilder::settingsCurrentBackupStateIsCanonical(manager.get()),
                                 "round-tripped settings must stay a canonical v21 source");
        JsonDocument doc;
        TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
            doc, manager.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload,
            1000).safeToCommit);
        TEST_ASSERT_EQUAL_INT(value, doc["obdMinRssi"].as<int>());
        manager.mutableSettings().obdMinRssi = -65;
        TEST_ASSERT_TRUE(manager.applyBackupDocument(doc, true).success);
        TEST_ASSERT_EQUAL_INT8(value, manager.get().obdMinRssi);
        TEST_ASSERT_TRUE_MESSAGE(BackupPayloadBuilder::settingsTextIsSerializable(manager.get()),
                                 "applied v21 text must remain canonical");
        TEST_ASSERT_FALSE(manager.get().proxyBLE && manager.get().obdEnabled);
        TEST_ASSERT_TRUE(manager.get().autoPushProfileSchemaVersion == 0 ||
                         manager.get().autoPushProfileSchemaVersion == V1_PROFILE_SCHEMA_VERSION);
        for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
            const WifiStaSlot& slot = manager.get().wifiStaSlots[index];
            TEST_ASSERT_TRUE(slot.ssid.length() != 0 ||
                             (slot.label.length() == 0 && slot.priority == 0 &&
                              slot.lastConnectedAtSec == 0));
        }
    }

    JsonDocument invalid;
    manager.mutableSettings().obdMinRssi = -55;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
        invalid, manager.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload,
        1001).safeToCommit);
    for (const int value : {-101, -39}) {
        invalid["obdMinRssi"] = value;
        TEST_ASSERT_FALSE(manager.applyBackupDocument(invalid, true).success);
        TEST_ASSERT_EQUAL_INT8(-55, manager.get().obdMinRssi);
    }
}

void assertHttpRestoreRejectsWrongProfileCase(bool includesProfiles) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    V1Profile original("Road");
    original.description = "Saved profile";
    TEST_ASSERT_TRUE(profiles.saveProfile(original).success);
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    manager.mutableSettings().brightness = 61;
    manager.mutableSettings().slot0_default.profileName = "Road";
    manager.mutableSettings().slot1_highway.profileName = "Road";
    manager.mutableSettings().slot2_comfort.profileName = "Road";
    TEST_ASSERT_TRUE(manager.save());
    JsonDocument doc;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
        doc, manager.get(), profiles, BackupPayloadBuilder::BackupTransport::HttpDownload, 1000).safeToCommit);
    if (!includesProfiles) {
        // Settings-only restores are a deliberate legacy compatibility shape.
        // Current v21 documents always carry the complete catalog and marker.
        doc.remove("profiles");
        doc.remove("autoPushProfileSchemaVersion");
        doc.remove("_version");
    }

    const auto upload = [&]() {
        String body;
        serializeJson(doc, body);
        WebServer server(80);
        BackupApiService::handleApiRestoreBody(
            server, actualBackupRuntime(manager), reinterpret_cast<const uint8_t*>(body.c_str()),
            body.length(), nullptr, nullptr, nullptr, nullptr);
        return server.lastStatusCode;
    };
    TEST_ASSERT_EQUAL_INT(200, upload()); // Exact spelling remains a valid restore.
    const char* keys[] = {"slot0ProfileName", "slot1ProfileName", "slot2ProfileName"};
    for (const char* key : keys) {
        doc[key] = "road";
        doc["brightness"] = 77;
        if (includesProfiles) doc["profiles"][0]["description"] = "Uncommitted replacement";
        TEST_ASSERT_EQUAL_INT(500, upload());
        TEST_ASSERT_EQUAL_UINT8(61, manager.get().brightness);
        SettingsManager rebooted(storage, profiles);
        rebooted.begin();
        TEST_ASSERT_EQUAL_UINT8(61, rebooted.get().brightness);
        TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot0_default.profileName.c_str());
        TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot1_highway.profileName.c_str());
        TEST_ASSERT_EQUAL_STRING("Road", rebooted.get().slot2_comfort.profileName.c_str());
        V1Profile retained;
        TEST_ASSERT_TRUE(profiles.loadProfile("Road", retained));
        TEST_ASSERT_EQUAL_STRING("Saved profile", retained.description.c_str());
        V1Profile exportedProfile;
        TEST_ASSERT_TRUE(profiles.loadProfile("Road", exportedProfile));
        TEST_ASSERT_EQUAL_STRING("Saved profile", exportedProfile.description.c_str());
        doc[key] = "Road";
    }
}

void test_http_restore_rejects_case_mismatched_included_profile_reference() {
    assertHttpRestoreRejectsWrongProfileCase(true);
}

void test_http_restore_rejects_case_mismatched_existing_profile_reference() {
    assertHttpRestoreRejectsWrongProfileCase(false);
}

void test_littlefs_restore_preserves_matches_clears_changes_and_accepts_explicit_secrets() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, false);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "SavedNet", "saved-password", "Saved", 0));
    JsonDocument doc;
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "SavedNet";
    TEST_ASSERT_TRUE(manager.applyBackupDocument(doc, true).success);
    TEST_ASSERT_EQUAL_STRING("saved-password", manager.getWifiStaSlotPassword(0).c_str());
    slot["ssid"] = "OtherNet";
    TEST_ASSERT_TRUE(manager.applyBackupDocument(doc, true).success);
    TEST_ASSERT_EQUAL_STRING("", manager.getWifiStaSlotPassword(0).c_str());
    slot["passwordObf"] = encodeObfuscatedForStorage("explicit-password");
    TEST_ASSERT_TRUE(manager.applyBackupDocument(doc, true).success);
    TEST_ASSERT_EQUAL_STRING("explicit-password", manager.getWifiStaSlotPassword(0).c_str());
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_STRING("OtherNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("explicit-password", rebooted.getWifiStaSlotPassword(0).c_str());

    JsonDocument legacy;
    legacy["stationSSID"] = "LegacyNet";
    legacy["stationPassword"] = "legacy-password";
    TEST_ASSERT_TRUE(rebooted.applyBackupDocument(legacy, true).success);
    SettingsManager legacyReboot(storage, profiles);
    legacyReboot.load();
    TEST_ASSERT_EQUAL_STRING("LegacyNet", legacyReboot.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("legacy-password", legacyReboot.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(fs.exists(WIFI_CLIENT_SD_SECRET_PATH));
}

void test_network_restore_with_unavailable_storage_preserves_credentials() {
    TEST_ASSERT_TRUE(storeWifiClientPasswordObfToNvs(encodeObfuscatedForStorage("saved-password"), 0));
    V1Settings current;
    current.wifiStaSlots[0].ssid = "SavedNet";
    JsonDocument doc;
    doc["wifiStaSlots"].to<JsonArray>();
    TEST_ASSERT_FALSE(applyBackupNetworkFields(doc, current, storage, BackupRestoreScope::Full, true));
    TEST_ASSERT_EQUAL_STRING("SavedNet", current.wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("saved-password", settings.getWifiStaSlotPassword(0).c_str());
}

void test_restore_aborts_when_existing_password_snapshot_is_unreadable() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));

    JsonDocument doc;
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["label"] = "New";
    slot["priority"] = 0;
    slot["lastConnectedAtSec"] = 0;

    mock_preferences::set_fail_string_read_for_key(kNvsWifiStaSlotPassword[0]);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    mock_preferences::set_fail_string_read_for_key(nullptr);

    TEST_ASSERT_EQUAL_STRING("OldNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("Old", manager.get().wifiStaSlots[0].label.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnReady));
}

void test_restore_stages_unassigned_slot_names_and_rejects_utf8_split_before_mutation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    manager.mutableSettings().slot0_default.profileName = "";
    manager.mutableSettings().slot0Name = "Before";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    JsonDocument valid;
    valid["slot0ProfileName"] = "";
    valid["slot0Name"] = "Unassigned label";
    TEST_ASSERT_TRUE(manager.applyBackupDocument(valid, true).success);
    TEST_ASSERT_EQUAL_STRING("Unassigned label", manager.get().slot0Name.c_str());

    String split("1234567890123456789");
    split += "\xC2\xA2"; // 21 bytes: byte-clamping at 20 would split U+00A2.
    JsonDocument invalid;
    invalid["slot0Name"] = split;
    invalid["brightness"] = 77;
    TEST_ASSERT_FALSE(manager.applyBackupDocument(invalid, true).success);
    TEST_ASSERT_EQUAL_STRING("Unassigned label", manager.get().slot0Name.c_str());
    TEST_ASSERT_NOT_EQUAL(77, manager.get().brightness);
}

void test_network_restore_stages_boolean_multislot_credentials_and_labels_before_mutation() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "PreserveNet", "preserve-password", "Old A", 0));
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "OldNet", "old-password", "Old B", 1));

    JsonDocument valid;
    valid["wifiClientEnabled"] = "false";
    valid["apSSID"] = "Restored AP";
    valid["apPassword"] = encodeObfuscatedForStorage("restored-ap-password");
    JsonArray slots = valid["wifiStaSlots"].to<JsonArray>();
    JsonObject first = slots.add<JsonObject>();
    first["index"] = 0;
    first["ssid"] = "NewNet";
    first["label"] = "New A";
    first["priority"] = 0;
    first["passwordObf"] = encodeObfuscatedForStorage("new-password");
    JsonObject second = slots.add<JsonObject>();
    second["index"] = 1;
    second["ssid"] = "PreserveNet";
    second["label"] = "123456789012345678901234567890\xC2\xA2"; // Exactly 32 UTF-8 bytes.
    second["priority"] = 1;

    TEST_ASSERT_TRUE(manager.applyBackupDocument(valid, true).success);
    TEST_ASSERT_FALSE(manager.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("Restored AP", manager.get().apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("restored-ap-password", manager.get().apPassword.c_str());
    TEST_ASSERT_EQUAL_STRING("NewNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("new-password", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING("PreserveNet", manager.get().wifiStaSlots[1].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("preserve-password", manager.getWifiStaSlotPassword(1).c_str());

    JsonDocument invalid;
    invalid["brightness"] = 77;
    JsonObject malformed = invalid["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    malformed["index"] = 0;
    malformed["ssid"] = "WouldReplace";
    malformed["label"] = "1234567890123456789012345678901\xC2\xA2"; // 33 bytes; byte clamp would split.
    malformed["passwordObf"] = encodeObfuscatedForStorage("would-replace-password");
    TEST_ASSERT_FALSE(manager.applyBackupDocument(invalid, true).success);
    TEST_ASSERT_NOT_EQUAL(77, manager.get().brightness);
    TEST_ASSERT_EQUAL_STRING("NewNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("new-password", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING("PreserveNet", manager.get().wifiStaSlots[1].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("preserve-password", manager.getWifiStaSlotPassword(1).c_str());
}

void test_littlefs_restore_nvs_failure_rolls_back_credentials_and_settings() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, false);
    storage.setLittleFS(&fs);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "OldNet", "old-password", "Old", 0));
    const uint8_t oldBrightness = manager.get().brightness;
    JsonDocument doc;
    doc["brightness"] = 61;
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");
    mock_preferences::set_fail_writes_for_key(kNvsBrightness);
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    mock_preferences::set_fail_writes_for_key(nullptr);
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(oldBrightness, rebooted.get().brightness);
    TEST_ASSERT_EQUAL_STRING("OldNet", rebooted.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("old-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(fs.exists(WIFI_CLIENT_SD_SECRET_PATH));
}

void assert_actual_http_save_backup_order(bool oldWriterLate) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    WifiDisplayColorsApiService::Runtime displayRuntime{};
    displayRuntime.getSettings = [](void* ctx) -> const V1Settings& { return static_cast<SettingsManager*>(ctx)->get(); };
    displayRuntime.getSettingsCtx = &manager;
    displayRuntime.applySettingsUpdate = [](const DisplaySettingsUpdate& update, void* ctx) {
        return static_cast<SettingsManager*>(ctx)->applyDisplaySettingsUpdate(
            update, SettingsPersistMode::ImmediateNvsDeferredBackup);
    };
    displayRuntime.applySettingsUpdateCtx = &manager;
    WebServer displaySave(80);
    displaySave.setArg("brightness", "61");
    WifiDisplayColorsApiService::handleApiSave(displaySave, displayRuntime, nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, displaySave.lastStatusCode);
    manager.serviceDeferredBackup(1000);
    if (!oldWriterLate) TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));

    WifiSettingsApiService::Runtime deviceRuntime{};
    deviceRuntime.ctx = &manager;
    deviceRuntime.getSettings = [](void* ctx) -> const V1Settings& { return static_cast<SettingsManager*>(ctx)->get(); };
    deviceRuntime.applySettingsUpdate = [](const DeviceSettingsUpdate& update, void* ctx) {
        return static_cast<SettingsManager*>(ctx)->applyDeviceSettingsUpdate(update, SettingsPersistMode::Immediate);
    };
    WebServer deviceSave(80);
    const char body[] = "autoPowerOffMinutes=9";
    WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
        deviceSave, deviceRuntime, reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1u);
    TEST_ASSERT_EQUAL_INT(200, deviceSave.lastStatusCode);
    if (oldWriterLate) {
        const bool accepted = runDeferredSettingsBackupWriterOnceForTest(storage);
        JsonDocument backup;
        TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
        TEST_ASSERT_EQUAL_INT(9, backup["autoPowerOffMinutes"].as<int>());
        TEST_ASSERT_FALSE(accepted);
        manager.serviceDeferredBackup(2000);
        TEST_ASSERT_EQUAL_UINT(0u, deferredSettingsBackupQueueDepthForTest());
        manager.serviceDeferredBackup(2250);
        TEST_ASSERT_TRUE(runDeferredSettingsBackupWriterOnceForTest(storage));
    }
    JsonDocument backup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_EQUAL_INT(9, backup["autoPowerOffMinutes"].as<int>());
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_UINT8(9, rebooted.get().autoPowerOffMinutes);
    TEST_ASSERT_FALSE(rebooted.deferredBackupPending());
}

void test_actual_http_saves_keep_new_backup_when_old_writer_runs_first() { assert_actual_http_save_backup_order(false); }
void test_actual_http_saves_keep_new_backup_when_old_writer_runs_last() { assert_actual_http_save_backup_order(true); }

void test_actual_backup_now_preserves_same_due_profile_snapshot() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.description = "Old profile";
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    manager.requestDeferredBackupFromCurrentState();
    manager.serviceDeferredBackup(1000);
    road.description = "New profile";
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    WebServer backupNow(80);
    BackupApiService::handleApiBackupNow(backupNow, actualBackupRuntime(manager), nullptr, nullptr, nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, backupNow.lastStatusCode);
    const bool accepted = runDeferredSettingsBackupWriterOnceForTest(storage);
    JsonDocument backup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_EQUAL_STRING("New profile", backup["profiles"][0]["description"].as<const char*>());
    TEST_ASSERT_FALSE(accepted);
    TEST_ASSERT_EQUAL_UINT32(0, manager.backupDueRevision());
}


namespace {
// Exercise the actual setter, profile loader and push executor through real
// contact reports. BLE/display mocks capture the resulting command boundary.

std::vector<uint8_t> makeCanonicalV1SettingsPacket(uint8_t id, const std::vector<uint8_t>& data,
                                                   uint8_t destination) {
    std::vector<uint8_t> packet{ESP_PACKET_START, destination, 0xEA, id,
                                static_cast<uint8_t>(data.size() + 1)};
    packet.insert(packet.end(), data.begin(), data.end());
    uint8_t checksum = 0;
    for (uint8_t value : packet) checksum = static_cast<uint8_t>(checksum + value);
    packet.push_back(checksum);
    packet.push_back(ESP_PACKET_END);
    return packet;
}

void parseCanonicalSettingsPacket(PacketParser& parser, V1BLEClient& ble, uint8_t id,
                                  const std::vector<uint8_t>& data, uint8_t destination) {
    const std::vector<uint8_t> packet = makeCanonicalV1SettingsPacket(id, data, destination);
    TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), mockMillis,
                                  ble.noteV1NotificationIngress()));
}

void observeSettingsDisplay(PacketParser& parser, V1BLEClient& ble, bool on, uint8_t mode) {
    const uint8_t aux0 = static_cast<uint8_t>(0x04 | (on ? 0x08 : 0x00));
    parseCanonicalSettingsPacket(parser, ble, PACKET_ID_DISPLAY_DATA,
                                 {0x3F, 0x3F, 0x00, 0x00, 0x00, aux0,
                                  static_cast<uint8_t>((mode & 0x03) << 2), 0x52},
                                 0xD8);
}

struct ProfileTapHarness {
    TouchHandler touch;
    V1BLEClient ble;
    unsigned profilePresentationCalls = 0;
    int lastPresentedProfileSlot = -1;
    PacketParser parser;
    QuietCoordinatorModule quiet;
    AutoPushModule push;
    AlertPersistenceModule persistence;
    DisplayMode mode = DisplayMode::LIVE;
    TapGestureModule tap;

    explicit ProfileTapHarness(SettingsManager& manager) {
        Wire.resetMock();
        touch.begin();
        ble.reset();
        quiet.begin(&ble, &parser);
        const auto presentProfile = [](int slot, void* context) {
            auto& self = *static_cast<ProfileTapHarness*>(context);
            ++self.profilePresentationCalls;
            self.lastPresentedProfileSlot = slot;
        };
        push.begin(&manager, &profiles, &ble, &parser, presentProfile, this, &quiet);
        TapGestureModule::Callbacks callbacks{};
        callbacks.presentProfile = presentProfile;
        callbacks.presentProfileContext = this;
        tap.begin(&touch, &manager, &ble, &parser, &push, &persistence, &mode, &quiet, callbacks);
    }
    void poll(unsigned long now, bool down) {
        mockMillis = now;
        std::vector<uint8_t> bytes(32, 0);
        bytes[1] = down ? 1 : 0;
        bytes[3] = bytes[5] = 10;
        Wire.queueRequestFrom(bytes.size(), bytes);
        tap.process(now);
    }
    void triple(unsigned long start) {
        poll(start, true);
        poll(start + 50, false);
        poll(start + 250, true);
        poll(start + 300, false);
        poll(start + 500, true);
        poll(start + 550, false);
    }
    void advancePush(unsigned long now) {
        mockMillis = now;
        push.process();
    }
};

void seedTapProfiles(SettingsManager& manager) {
    V1Profile highway("HighwayProbe");
    highway.settings.bytes[1] = 0x22;
    TEST_ASSERT_TRUE(profiles.saveProfile(highway).success);
    V1Profile comfort("ComfortProbe");
    comfort.settings.bytes[1] = 0x66;
    TEST_ASSERT_TRUE(profiles.saveProfile(comfort).success);
    manager.mutableSettings().autoPushEnabled = true;
    manager.mutableSettings().slot1_highway.profileName = "HighwayProbe";
    manager.mutableSettings().slot1_highway.mode = V1_MODE_LOGIC;
    manager.mutableSettings().slot2_comfort.profileName = "ComfortProbe";
    manager.mutableSettings().slot2_comfort.mode = V1_MODE_ADVANCED_LOGIC;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
}

struct AutoPushCommandTrace {
    AutoPushModule::QueueResult queued = AutoPushModule::QueueResult::PROFILE_LOAD_FAILED;
    int userWrites = 0;
    uint8_t userBytes[6] = {};
    int displayWrites = 0;
    bool displayOn = true;
    int modeWrites = 0;
    uint8_t mode = 0;
    int volumeWrites = 0;
    uint8_t mainVolume = 0;
    uint8_t mutedVolume = 0;
};

AutoPushCommandTrace runAutoPushTrace(SettingsManager& owner, V1ProfileManager& catalog, int slotIndex) {
    V1BLEClient ble;
    ble.reset();
    V1Display display;
    PacketParser parser;
    QuietCoordinatorModule quiet;
    quiet.begin(&ble, &parser);
    AutoPushModule push;
    push.begin(&owner, &catalog, &ble, &parser,
               [](int slot, void* context) {
                   auto& display = *static_cast<V1Display*>(context);
                   display.setProfileIndicatorSlot(slot, static_cast<uint32_t>(millis()));
               },
               &display, &quiet);
    AutoPushCommandTrace trace;
    mockMillis = 0;

    const std::array<uint8_t, 6> beforeUser{{0xFF, 0xE1, 0xF2, 0x73, 0xA5, 0x5A}};
    // This migration fixture's two target displays are slot0=on, slot1=off;
    // choose the opposite live observation so both pre/post migration paths
    // must emit and verify the same detector command.
    const bool beforeDisplayOn = slotIndex == 1;
    uint8_t observedMode = V1_MODE_ALL_BOGEYS;
    parseCanonicalSettingsPacket(parser, ble, PACKET_ID_RESP_VERSION,
                                 {'v', '4', '.', '1', '0', '3', '9'}, 0xD6);
    ble.onV1FirmwareVersionReceived(41039);
    ble.beginSessionUserBytesCapture(ble.latestV1NotificationIngressSequence());
    ble.onUserBytesReceived(beforeUser.data(), ble.noteV1NotificationIngress());
    observeSettingsDisplay(parser, ble, beforeDisplayOn, observedMode);
    ble.beginSessionAllVolumeCapture(ble.latestV1NotificationIngressSequence());
    parseCanonicalSettingsPacket(parser, ble, PACKET_ID_RESP_ALL_VOLUME, {5, 2, 5, 2}, 0xD6);

    V1DetectorSnapshot snapshot;
    snapshot.available = true;
    snapshot.capturedUptimeMs = mockMillis;
    snapshot.sessionGeneration = ble.sessionGeneration();
    snapshot.hasFirmwareVersion = true;
    snapshot.firmwareVersion = 41039;
    snapshot.hasUserBytes = true;
    snapshot.userBytes = beforeUser;
    snapshot.hasDisplayOn = true;
    snapshot.displayOn = beforeDisplayOn;
    snapshot.hasBluetoothIndicator = true;
    snapshot.bluetoothIndicator = V1BluetoothIndicatorState::Off;
    snapshot.hasMode = true;
    snapshot.mode = 'A';
    snapshot.hasCurrentVolume = true;
    snapshot.currentMainVolume = 5;
    snapshot.currentMutedVolume = 2;
    snapshot.hasSavedVolume = true;
    snapshot.savedMainVolume = 5;
    snapshot.savedMutedVolume = 2;
    push.setPreApplySnapshot(snapshot);

    trace.queued = push.queueSlotPush(slotIndex);
    int handledUserReads = 0;
    int handledDisplayWrites = 0;
    int handledModeWrites = 0;
    int handledVolumeReads = 0;
    bool observedDisplayOn = beforeDisplayOn;
    for (unsigned long now = 100; now <= 1000 && push.isActive(); now += 30) {
        mockMillis = now;
        push.process();
        if (ble.requestUserBytesCalls > handledUserReads) {
            handledUserReads = ble.requestUserBytesCalls;
            ble.onUserBytesReceived(ble.lastUserBytes, ble.noteV1NotificationIngress());
        }
        if (ble.setDisplayOnCalls > handledDisplayWrites) {
            handledDisplayWrites = ble.setDisplayOnCalls;
            observedDisplayOn = ble.lastDisplayOnValue;
            observeSettingsDisplay(parser, ble, observedDisplayOn, observedMode);
        }
        if (ble.setModeCalls > handledModeWrites) {
            handledModeWrites = ble.setModeCalls;
            observedMode = ble.lastModeValue;
            observeSettingsDisplay(parser, ble, observedDisplayOn, observedMode);
        }
        if (ble.requestAllVolumeCalls > handledVolumeReads) {
            handledVolumeReads = ble.requestAllVolumeCalls;
            parseCanonicalSettingsPacket(parser, ble, PACKET_ID_RESP_ALL_VOLUME,
                                         {ble.lastVolume, ble.lastMuteVolume, 5, 2}, 0xD6);
        }
    }
    trace.userWrites = ble.writeUserBytesCalls;
    memcpy(trace.userBytes, ble.lastUserBytes, 6);
    trace.displayWrites = ble.setDisplayOnCalls;
    trace.displayOn = ble.lastDisplayOnValue;
    trace.modeWrites = ble.setModeCalls;
    trace.mode = ble.lastModeValue;
    trace.volumeWrites = ble.setVolumeCalls;
    trace.mainVolume = ble.lastVolume;
    trace.mutedVolume = ble.lastMuteVolume;
    return trace;
}

void assertSameAutoPushCommands(const AutoPushCommandTrace& before, const AutoPushCommandTrace& after) {
    TEST_ASSERT_EQUAL_INT(before.queued, after.queued);
    TEST_ASSERT_EQUAL_INT(before.userWrites, after.userWrites);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(before.userBytes, after.userBytes, 6);
    TEST_ASSERT_EQUAL_INT(before.displayWrites, after.displayWrites);
    TEST_ASSERT_EQUAL(before.displayOn, after.displayOn);
    TEST_ASSERT_EQUAL_INT(before.modeWrites, after.modeWrites);
    TEST_ASSERT_EQUAL_UINT8(before.mode, after.mode);
    TEST_ASSERT_EQUAL_INT(before.volumeWrites, after.volumeWrites);
    TEST_ASSERT_EQUAL_UINT8(before.mainVolume, after.mainVolume);
    TEST_ASSERT_EQUAL_UINT8(before.mutedVolume, after.mutedVolume);
}
} // namespace

void test_profile_ownership_migration_preserves_real_executor_trace_and_rolls_forward_committed_journal() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    writeFileFromString(fs, "/v1profiles/Road.json",
                        "{\"name\":\"Road\",\"description\":\"exact legacy\",\"displayOn\":false,"
                        "\"mainVolume\":7,\"mutedVolume\":2,\"bytes\":[191,225,242,115,165,90]}");
    SettingsManager manager(storage, profiles);
    auto& state = manager.mutableSettings();
    state.autoPushProfileSchemaVersion = 0;
    state.slot0_default.profileName = "Road";
    state.slot0_default.mode = V1_MODE_LOGIC;
    state.slot0Volume = 0;
    state.slot0MuteVolume = 0;
    state.slot0DarkMode = false;
    state.slot0MuteToZero = false;
    state.slot1_highway.profileName = "Road";
    state.slot1_highway.mode = V1_MODE_UNKNOWN;
    state.slot1Volume = 9;
    state.slot1MuteVolume = 3;
    state.slot1DarkMode = true;
    state.slot1MuteToZero = true;
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());

    const AutoPushCommandTrace legacy0 = runAutoPushTrace(manager, profiles, 0);
    const AutoPushCommandTrace legacy1 = runAutoPushTrace(manager, profiles, 1);
    TEST_ASSERT_EQUAL_INT(1, legacy0.userWrites);
    TEST_ASSERT_EQUAL_UINT8(0xBF, legacy0.userBytes[0]);
    TEST_ASSERT_EQUAL_UINT8(0xE1, legacy0.userBytes[1]);
    TEST_ASSERT_EQUAL_INT(1, legacy0.displayWrites);
    TEST_ASSERT_TRUE(legacy0.displayOn);
    TEST_ASSERT_EQUAL_INT(1, legacy0.modeWrites);
    TEST_ASSERT_EQUAL_UINT8(V1_MODE_LOGIC, legacy0.mode);
    TEST_ASSERT_EQUAL_INT(1, legacy0.volumeWrites);
    TEST_ASSERT_EQUAL_UINT8(0, legacy0.mainVolume);
    TEST_ASSERT_EQUAL_UINT8(0, legacy0.mutedVolume);
    TEST_ASSERT_EQUAL_UINT8(0xAF, legacy1.userBytes[0]);
    TEST_ASSERT_FALSE(legacy1.displayOn);
    TEST_ASSERT_EQUAL_INT(0, legacy1.modeWrites);
    TEST_ASSERT_EQUAL_UINT8(9, legacy1.mainVolume);
    TEST_ASSERT_EQUAL_UINT8(3, legacy1.mutedVolume);

    manager.utLeaveRestoreJournalAfterCommit(true);
    TEST_ASSERT_TRUE(manager.migrateAutoPushProfilesToV2());
    TEST_ASSERT_EQUAL_UINT8(V1_PROFILE_SCHEMA_VERSION, manager.get().autoPushProfileSchemaVersion);
    TEST_ASSERT_TRUE(fs.exists("/v1restore_transaction.json"));

    V1ProfileManager rebootProfiles;
    TEST_ASSERT_TRUE(rebootProfiles.begin(storage));
    SettingsManager rebooted(storage, rebootProfiles);
    rebooted.load();
    rebooted.checkAndRestoreFromSD();
    TEST_ASSERT_EQUAL_UINT8(V1_PROFILE_SCHEMA_VERSION, rebooted.get().autoPushProfileSchemaVersion);
    TEST_ASSERT_FALSE(fs.exists("/v1restore_transaction.json"));
    TEST_ASSERT_FALSE(rebooted.get().slot0_default.profileName == rebooted.get().slot1_highway.profileName);
    assertSameAutoPushCommands(legacy0, runAutoPushTrace(rebooted, rebootProfiles, 0));
    assertSameAutoPushCommands(legacy1, runAutoPushTrace(rebooted, rebootProfiles, 1));

    JsonDocument first;
    String error;
    TEST_ASSERT_TRUE(buildUsbProfileDocument(first, rebooted, rebootProfiles, error));
    TEST_ASSERT_TRUE(rebooted.migrateAutoPushProfilesToV2());
    JsonDocument second;
    TEST_ASSERT_TRUE(buildUsbProfileDocument(second, rebooted, rebootProfiles, error));
    String firstJson, secondJson;
    serializeJson(first, firstJson);
    serializeJson(second, secondJson);
    TEST_ASSERT_EQUAL_STRING(firstJson.c_str(), secondJson.c_str());
}

void test_profile_taps_preserve_accepted_state_when_persistence_fails() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    seedTapProfiles(manager);
    ProfileTapHarness input(manager);
    input.persistence.setPersistedAlert(AlertData::create(BAND_KA, DIR_FRONT, 5, 0, 34700));
    input.persistence.startPersistence(900);
    mock_preferences::set_fail_writes_for_key(kNvsActiveSlot);
    input.triple(1000);
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_EQUAL_INT(0, manager.get().activeSlot);
    TEST_ASSERT_FALSE(manager.deferredPersistPending());
    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_EQUAL_INT(0, reloaded.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(0, input.profilePresentationCalls);
    TEST_ASSERT_FALSE(input.push.isActive());
    TEST_ASSERT_TRUE(input.persistence.isPersistenceActive());
    TEST_ASSERT_EQUAL_INT(static_cast<int>(DisplayMode::LIVE), static_cast<int>(input.mode));
    input.advancePush(2000);
    TEST_ASSERT_EQUAL_INT(0, input.ble.writeUserBytesCalls);
}

void assertProfileTapPreservesLearnedObdAddress(bool failSlotWrite) {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    seedTapProfiles(manager);
    ProfileTapHarness input(manager);
    ObdRuntimeModule obd;
    obd.begin(nullptr, true, "AA:BB:CC:DD:EE:FF", 1, -90);
    ObdSettingsSyncModule sync;
    sync.begin(&manager, &obd);
    sync.process(1000);
    mockMillis = 6000;
    sync.process(6000);
    TEST_ASSERT_TRUE(manager.deferredPersistPending());
    const uint32_t dueMs = manager.deferredPersistNextAttemptAtMs();
    TEST_ASSERT_EQUAL_UINT32(6750, dueMs);

    if (failSlotWrite) mock_preferences::set_fail_writes_for_key(kNvsActiveSlot);
    input.triple(6000);
    mock_preferences::set_fail_writes_for_key(nullptr);
    TEST_ASSERT_EQUAL_INT(failSlotWrite ? 0 : 1, manager.get().activeSlot);
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", manager.get().obdSavedAddress.c_str());
    TEST_ASSERT_EQUAL(failSlotWrite, manager.deferredPersistPending());
    if (failSlotWrite) {
        TEST_ASSERT_FALSE(manager.deferredPersistRetryScheduled());
        TEST_ASSERT_EQUAL_UINT32(dueMs, manager.deferredPersistNextAttemptAtMs());
        // A matching RAM address makes the synchronizer a no-op, so the
        // original obligation must survive the unrelated failed slot write.
        sync.process(6600);
        manager.serviceDeferredPersist(dueMs - 1);
        TEST_ASSERT_TRUE(manager.deferredPersistPending());
        SettingsManager beforeDeadline(storage, profiles);
        beforeDeadline.load();
        TEST_ASSERT_EQUAL_STRING("", beforeDeadline.get().obdSavedAddress.c_str());
    }
    manager.serviceDeferredPersist(dueMs);
    TEST_ASSERT_FALSE(manager.deferredPersistPending());
    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", reloaded.get().obdSavedAddress.c_str());
    TEST_ASSERT_EQUAL_UINT8(1, reloaded.get().obdSavedAddrType);
    TEST_ASSERT_EQUAL_INT(failSlotWrite ? 0 : 1, reloaded.get().activeSlot);
}

void test_failed_profile_tap_retains_earlier_obd_sync_save_and_deadline() {
    assertProfileTapPreservesLearnedObdAddress(true);
}

void test_successful_profile_tap_commits_earlier_obd_sync_save() {
    assertProfileTapPreservesLearnedObdAddress(false);
}

void test_failed_immediate_mutation_retains_earlier_deferred_retry() {
    for (SettingsPersistMode mode : {SettingsPersistMode::Immediate,
                                    SettingsPersistMode::ImmediateNvsDeferredBackup}) {
        resetRuntimeState();
        SettingsManager manager(storage, profiles);
        TEST_ASSERT_TRUE(manager.saveDeferredBackup());
        ObdSettingsUpdate learned;
        learned.hasSavedAddress = true;
        learned.savedAddress = "AA:BB:CC:DD:EE:FF";
        TEST_ASSERT_TRUE(manager.applyObdSettingsUpdate(learned, SettingsPersistMode::Deferred).success);
        mock_preferences::set_fail_writes_for_key(kNvsActiveSlot);
        manager.serviceDeferredPersist(manager.deferredPersistNextAttemptAtMs());
        const uint32_t retryMs = manager.deferredPersistNextAttemptAtMs();
        TEST_ASSERT_TRUE(manager.deferredPersistRetryScheduled());
        TEST_ASSERT_FALSE(manager.setActiveSlot(1, mode).success);
        TEST_ASSERT_EQUAL_INT(0, manager.get().activeSlot);
        TEST_ASSERT_TRUE(manager.deferredPersistPending());
        TEST_ASSERT_TRUE(manager.deferredPersistRetryScheduled());
        TEST_ASSERT_EQUAL_UINT32(retryMs, manager.deferredPersistNextAttemptAtMs());
        mock_preferences::set_fail_writes_for_key(nullptr);
        manager.serviceDeferredPersist(retryMs - 1);
        TEST_ASSERT_TRUE(manager.deferredPersistPending());
        manager.serviceDeferredPersist(retryMs);
        TEST_ASSERT_FALSE(manager.deferredPersistPending());
        SettingsManager reloaded(storage, profiles);
        reloaded.load();
        TEST_ASSERT_EQUAL_INT(0, reloaded.get().activeSlot);
        TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:FF", reloaded.get().obdSavedAddress.c_str());
    }
}

void test_callbackless_profile_tap_fallback_stays_local_without_detector_writes() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    seedTapProfiles(manager);
    ProfileTapHarness input(manager);
    input.triple(1000);
    TEST_ASSERT_EQUAL_INT(1, manager.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(1, input.lastPresentedProfileSlot);
    input.advancePush(1600);
    input.advancePush(1600);
    input.advancePush(1630);
    TEST_ASSERT_FALSE(input.push.isActive());
    TEST_ASSERT_EQUAL_INT(0, input.ble.writeUserBytesCalls);
    input.triple(1750);
    TEST_ASSERT_EQUAL_INT(2, manager.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(2, input.lastPresentedProfileSlot);
    // Production installs the durable operation callback. A callback-less
    // module is deliberately local-only and must never recreate the retired
    // direct-to-AutoPush path with stale detector evidence.
    TEST_ASSERT_FALSE(input.push.isActive());
    for (unsigned long now : {2400ul, 2400ul, 2430ul}) input.advancePush(now);
    TEST_ASSERT_FALSE(input.push.isActive());
    TEST_ASSERT_EQUAL_INT(0, input.ble.writeUserBytesCalls);
    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_EQUAL_INT(2, reloaded.get().activeSlot);
}

void test_profile_taps_keep_local_selection_when_offline_or_auto_push_disabled() {
    for (bool offline : {false, true}) {
        fs::FS fs(g_tempRoot);
        storage.setFilesystem(&fs, true);
        TEST_ASSERT_TRUE(profiles.begin(storage));
        SettingsManager manager(storage, profiles);
        seedTapProfiles(manager);
        ProfileTapHarness input(manager);
        input.ble.setConnected(!offline);
        manager.mutableSettings().autoPushEnabled = offline;
        input.triple(1000);
        TEST_ASSERT_EQUAL_INT(1, manager.get().activeSlot);
        TEST_ASSERT_EQUAL_INT(1, input.lastPresentedProfileSlot);
        TEST_ASSERT_FALSE(input.push.isActive());
        TEST_ASSERT_EQUAL_INT(0, input.ble.writeUserBytesCalls);
        SettingsManager reloaded(storage, profiles);
        reloaded.load();
        TEST_ASSERT_EQUAL_INT(1, reloaded.get().activeSlot);
    }
}

void seedBackupAuthorityFixture(fs::FS& filesystem, bool includePrevious = true) {
    V1Settings source;
    makeCurrentV21Source(source);
    source.brightness = 211;
    JsonDocument document;
    TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
        document, source, profiles, BackupPayloadBuilder::BackupTransport::SdBackup, 1000).safeToCommit);
    writeJsonFile(filesystem, SETTINGS_BACKUP_PATH, document);
    if (includePrevious) {
        source.brightness = 42;
        document.clear();
        TEST_ASSERT_TRUE(BackupPayloadBuilder::buildBackupDocument(
            document, source, profiles, BackupPayloadBuilder::BackupTransport::SdBackup, 1000).safeToCommit);
        writeJsonFile(filesystem, SETTINGS_BACKUP_PREV_PATH, document);
    }
}

void exerciseBackupReadFailure(const char* unavailablePath, bool includePrevious = true) {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    seedBackupAuthorityFixture(filesystem, includePrevious);
    const std::string primary = readFileToString(filesystem, SETTINGS_BACKUP_PATH);
    const std::string previous = readFileToString(filesystem, SETTINGS_BACKUP_PREV_PATH);
    fs::mock_exists_uses_read_open(true);
    const auto unavailable = g_tempRoot / (unavailablePath + 1);
    fs::mock_fail_read_opens_for_full_path(unavailable.c_str());

    SettingsManager boot(storage, profiles);
    boot.begin();
    TEST_ASSERT_TRUE(boot.recoveryPending());
    TEST_ASSERT_NOT_EQUAL(42, boot.get().brightness);
    TEST_ASSERT_FALSE(boot.backupToSD());
    boot.serviceDeferredPersist(2000);
    TEST_ASSERT_TRUE(boot.recoveryPending());
    TEST_ASSERT_NOT_EQUAL(42, boot.get().brightness);
    boot.serviceDeferredBackup(2000);
    fs::mock_fail_read_opens_for_full_path(nullptr);
    TEST_ASSERT_EQUAL_STRING(primary.c_str(), readFileToString(filesystem, SETTINGS_BACKUP_PATH).c_str());
    TEST_ASSERT_EQUAL_STRING(previous.c_str(), readFileToString(filesystem, SETTINGS_BACKUP_PREV_PATH).c_str());

    boot.serviceDeferredPersist(2999);
    TEST_ASSERT_TRUE(boot.recoveryPending());
    boot.serviceDeferredPersist(3000);
    TEST_ASSERT_FALSE(boot.recoveryPending());
    TEST_ASSERT_EQUAL_UINT8(211, boot.get().brightness);
    SettingsManager reboot(storage, profiles);
    reboot.load();
    TEST_ASSERT_EQUAL_UINT8(211, reboot.get().brightness);
}

void test_unreadable_primary_backup_defers_older_restore_until_retry() {
    exerciseBackupReadFailure(SETTINGS_BACKUP_PATH);
}

void test_unreadable_only_backup_is_preserved_until_retry() {
    exerciseBackupReadFailure(SETTINGS_BACKUP_PATH, false);
}

void test_unreadable_previous_backup_defers_authority_selection_until_retry() {
    exerciseBackupReadFailure(SETTINGS_BACKUP_PREV_PATH);
}

void exerciseAbsentOrCorruptPrimaryBackup(bool corrupt) {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    seedBackupAuthorityFixture(filesystem);
    if (corrupt) {
        writeFileFromString(filesystem, SETTINGS_BACKUP_PATH, "{broken}");
    } else {
        TEST_ASSERT_TRUE(filesystem.remove(SETTINGS_BACKUP_PATH));
    }
    fs::mock_exists_uses_read_open(true);
    SettingsManager boot(storage, profiles);
    boot.begin();
    TEST_ASSERT_FALSE(boot.recoveryPending());
    TEST_ASSERT_EQUAL_UINT8(42, boot.get().brightness);
    SettingsManager reboot(storage, profiles);
    reboot.load();
    TEST_ASSERT_EQUAL_UINT8(42, reboot.get().brightness);
}

void test_missing_primary_backup_still_restores_previous_backup() {
    exerciseAbsentOrCorruptPrimaryBackup(false);
}

void test_corrupt_primary_backup_still_restores_previous_backup() {
    exerciseAbsentOrCorruptPrimaryBackup(true);
}

void test_sd_only_recovery_backoff_preserves_backup_until_profile_is_recovered() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    V1Profile road("Road");
    road.settings.bytes[0] = 43;
    TEST_ASSERT_TRUE(profiles.saveProfile(road).success);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("City")).success);
    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    source.mutableSettings().slot0_default.profileName = "Road";
    source.mutableSettings().slot1_highway.profileName = "City";
    TEST_ASSERT_TRUE(source.save());
    const std::string backup = readFileToString(fs, SETTINGS_BACKUP_PATH);
    TEST_ASSERT_TRUE(fs.remove("/v1profiles/Road.json"));
    fs.remove("/v1profiles/Road.json.meta");
    SettingsManager boot(storage, profiles);
    boot.load();
    fs::mock_fail_next_read_open(SETTINGS_BACKUP_PATH);
    TEST_ASSERT_FALSE(boot.checkAndRestoreFromSD());
    TEST_ASSERT_TRUE(boot.recoveryPending());
    fs::mock_fail_next_read_open(SETTINGS_BACKUP_PATH);
    boot.serviceDeferredPersist(2000);
    TEST_ASSERT_TRUE(boot.recoveryPending());
    boot.serviceDeferredBackup(2000);
    TEST_ASSERT_EQUAL_STRING(backup.c_str(), readFileToString(fs, SETTINGS_BACKUP_PATH).c_str());
    boot.serviceDeferredPersist(2999);
    TEST_ASSERT_TRUE(boot.recoveryPending());
    V1Profile loaded;
    TEST_ASSERT_FALSE(profiles.loadProfile("Road", loaded));
    boot.serviceDeferredPersist(3000);
    TEST_ASSERT_FALSE(boot.recoveryPending());
    TEST_ASSERT_EQUAL_UINT32(0, boot.recoveryRevision());
    TEST_ASSERT_TRUE(profiles.loadProfile("Road", loaded));
    TEST_ASSERT_EQUAL_UINT8(43, loaded.settings.bytes[0]);
    TEST_ASSERT_EQUAL_STRING("Road", boot.get().slot0_default.profileName.c_str());
    boot.serviceDeferredPersist(60000);
    TEST_ASSERT_EQUAL_UINT32(0, boot.recoveryRevision());
}

void test_sd_only_wifi_healing_completes_recovery_without_restarting_other_consumers() {
    fs::FS fs(g_tempRoot);
    storage.setFilesystem(&fs, true);
    TEST_ASSERT_TRUE(profiles.begin(&fs));
    SettingsManager source(storage, profiles);
    makeCurrentV21Source(source.mutableSettings());
    TEST_ASSERT_TRUE(source.setWifiStaSlotCredentials(0, "LegacyOpenNetwork", "", "Saved", 0));
    TEST_ASSERT_TRUE(source.save());
    JsonDocument backup;
    TEST_ASSERT_TRUE(loadJsonFile(fs, SETTINGS_BACKUP_PATH, backup));
    TEST_ASSERT_EQUAL_STRING("LegacyOpenNetwork", backup["wifiStaSlots"][0]["ssid"].as<const char*>());
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(activeNamespaceOrEmpty().c_str(), false));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiClientEnabled));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotSsid[0]));
    prefs.end();

    SettingsManager boot(storage, profiles);
    boot.load();
    TEST_ASSERT_TRUE(boot.getNvsDiagnostic().healthy);
    TEST_ASSERT_FALSE(boot.get().wifiClientEnabled);
    TEST_ASSERT_FALSE(boot.get().hasConfiguredWifiStaSlot());
    fs::mock_fail_next_read_open(SETTINGS_BACKUP_PATH);
    TEST_ASSERT_FALSE(boot.checkAndRestoreFromSD());
    TEST_ASSERT_TRUE(boot.recoveryPending());
    TEST_ASSERT_EQUAL_UINT32(0, boot.recoveryRevision());
    // Maintenance starts while settings are still disabled. This completion
    // edge lets its WiFi owner adopt the healed network without publishing a
    // full settings replacement that would also restart drive sensors.
    boot.serviceDeferredPersist(3000);
    TEST_ASSERT_FALSE(boot.recoveryPending());
    TEST_ASSERT_TRUE(boot.get().wifiClientEnabled);
    TEST_ASSERT_TRUE(boot.get().hasConfiguredWifiStaSlot());
    TEST_ASSERT_EQUAL_STRING("LegacyOpenNetwork", boot.get().wifiClientSSID.c_str());
    TEST_ASSERT_EQUAL_UINT32(0, boot.recoveryRevision());
    SettingsManager reloaded(storage, profiles);
    reloaded.load();
    TEST_ASSERT_TRUE(reloaded.get().wifiClientEnabled);
    TEST_ASSERT_EQUAL_STRING("LegacyOpenNetwork", reloaded.get().wifiClientSSID.c_str());
}


void exercise_unreadable_transaction_journal(bool deletion) {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, false);
    storage.setLittleFS(&filesystem);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    JsonDocument emptyBackup;
    downloadCurrentHttpBackup(manager, emptyBackup);
    TEST_ASSERT_TRUE(profiles.saveProfile(V1Profile("Retained")).success);
    manager.mutableSettings().slot0_default.profileName = "Retained";
    TEST_ASSERT_TRUE(manager.saveDeferredBackup());
    const char* path = deletion ? PROFILE_DELETE_TRANSACTION_PATH : RESTORE_TRANSACTION_PATH;
    if (deletion) {
        manager.utInterruptProfileDeleteAfterProfile(true);
        TEST_ASSERT_FALSE(manager.deleteProfileAndReferences("Retained").success());
    } else {
        manager.utInterruptRestoreAfterProfiles(true);
        TEST_ASSERT_FALSE(manager.applyBackupDocument(emptyBackup, true).success);
    }
    const std::string journal = readFileToString(filesystem, path);
    TEST_ASSERT_FALSE(journal.empty());
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_read_opens_for_full_path((g_tempRoot / (path + 1)).c_str());
    V1ProfileManager unavailableProfiles;
    TEST_ASSERT_TRUE(unavailableProfiles.begin(storage));
    SettingsManager unavailable(storage, unavailableProfiles);
    unavailable.load();
    unavailable.checkAndRestoreFromSD();
    unavailable.validateProfileReferences(unavailableProfiles);
    TEST_ASSERT_TRUE(unavailable.recoveryPending());
    TEST_ASSERT_EQUAL_STRING("Retained", unavailable.get().slot0_default.profileName.c_str());
    fs::mock_reset_fs_open_state();
    TEST_ASSERT_EQUAL_STRING(journal.c_str(), readFileToString(filesystem, path).c_str());
    V1ProfileManager recoveredProfiles;
    TEST_ASSERT_TRUE(recoveredProfiles.begin(storage));
    SettingsManager recovered(storage, recoveredProfiles);
    recovered.load();
    recovered.checkAndRestoreFromSD();
    recovered.validateProfileReferences(recoveredProfiles);
    TEST_ASSERT_FALSE(recovered.recoveryPending());
    TEST_ASSERT_EQUAL_STRING("Retained", recovered.get().slot0_default.profileName.c_str());
    V1Profile retained;
    TEST_ASSERT_TRUE(recoveredProfiles.loadProfile("Retained", retained));
    TEST_ASSERT_FALSE(filesystem.exists(path));
}

void test_unreadable_restore_journal_preserves_references_until_recovery() {
    exercise_unreadable_transaction_journal(false);
}

void test_unreadable_delete_journal_preserves_references_until_recovery() {
    exercise_unreadable_transaction_journal(true);
}

void test_journal_cleanup_does_not_claim_success_for_unremoved_unreadable_journal() {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, false);
    writeFileFromString(filesystem, RESTORE_TRANSACTION_PATH, "converged journal");
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_read_opens_for_full_path((g_tempRoot / (RESTORE_TRANSACTION_PATH + 1)).c_str());
    fs::mock_fail_next_remove(RESTORE_TRANSACTION_PATH);
    TEST_ASSERT_FALSE(removeJournalAfterConvergence(storage, restoreJournalLocation));
    TEST_ASSERT_EQUAL_INT(StoragePathStatus::Present, storagePathStatus(filesystem, RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_TRUE(removeJournalAfterConvergence(storage, restoreJournalLocation));
    TEST_ASSERT_EQUAL_INT(StoragePathStatus::Missing, storagePathStatus(filesystem, RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_TRUE(removeJournalAfterConvergence(storage, restoreJournalLocation));
}

void test_unreadable_wifi_secret_merge_preserves_other_network_and_retries() {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "FirstNet", "first-password", "First", 0));
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "SecondNet", "second-password", "Second", 1));
    const std::string before = readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH);
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_next_read_open(WIFI_CLIENT_SD_SECRET_PATH);
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(1, "SecondNet", "updated-password", "Second", 1));
    fs::mock_reset_fs_open_state();
    TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH).c_str());
    TEST_ASSERT_EQUAL_STRING("second-password", manager.getWifiStaSlotPassword(1).c_str());
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "SecondNet", "updated-password", "Second", 1));
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotPassword[0]));
    prefs.end();
    SettingsManager rebooted(storage, profiles);
    rebooted.load();
    TEST_ASSERT_EQUAL_STRING("first-password", rebooted.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_EQUAL_STRING("updated-password", rebooted.getWifiStaSlotPassword(1).c_str());
}

void test_unreadable_wifi_secret_neither_falls_back_nor_reports_absent() {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    makeCurrentV21Source(manager.mutableSettings());
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "FirstNet", "older-password", "First", 0));
    // Installed legacy backups may contain credentials; current exports omit them.
    JsonDocument legacyBackup;
    legacyBackup["_type"] = "v1simple_backup";
    legacyBackup["brightness"] = 80;
    legacyBackup["wifiClientSSID"] = "FirstNet";
    legacyBackup["wifiClientPasswordObf"] = encodeObfuscatedForStorage("older-password");
    writeJsonFile(filesystem, SETTINGS_BACKUP_PATH, legacyBackup);
    TEST_ASSERT_TRUE(saveWifiClientSecretToSD(storage, 0, "FirstNet", encodeObfuscatedForStorage("newer-password")));
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_read_opens_for_full_path((g_tempRoot / (WIFI_CLIENT_SD_SECRET_PATH + 1)).c_str());
    TEST_ASSERT_EQUAL_INT(WifiClientSecretReadStatus::Unavailable, readWifiClientSecretPresence(&filesystem).status);
    TEST_ASSERT_EQUAL_STRING("", loadWifiClientSecretFromSD(storage, "FirstNet", 0).c_str());
    fs::mock_reset_fs_open_state();
    TEST_ASSERT_EQUAL_STRING("newer-password", decodeObfuscatedFromStorage(loadWifiClientSecretFromSD(storage, "FirstNet", 0)).c_str());
    TEST_ASSERT_TRUE(filesystem.remove(WIFI_CLIENT_SD_SECRET_PATH));
    TEST_ASSERT_EQUAL_INT(WifiClientSecretReadStatus::NotFound, readWifiClientSecretPresence(&filesystem).status);
    TEST_ASSERT_EQUAL_STRING("older-password", decodeObfuscatedFromStorage(loadWifiClientSecretFromSD(storage, "FirstNet", 0)).c_str());
}

void test_unreadable_wifi_secret_removal_preserves_all_entries_until_retry() {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(saveWifiClientSecretToSD(storage, 0, "FirstNet", encodeObfuscatedForStorage("first-password")));
    TEST_ASSERT_TRUE(saveWifiClientSecretToSD(storage, 1, "SecondNet", encodeObfuscatedForStorage("second-password")));
    const std::string before = readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH);
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_next_read_open(WIFI_CLIENT_SD_SECRET_PATH);
    TEST_ASSERT_FALSE(removeWifiClientSecretFromSD(storage, 1, "SecondNet"));
    fs::mock_reset_fs_open_state();
    TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH).c_str());
    TEST_ASSERT_TRUE(removeWifiClientSecretFromSD(storage, 1, "SecondNet"));
    TEST_ASSERT_EQUAL_STRING("first-password", decodeObfuscatedFromStorage(loadWifiClientSecretFromSD(storage, "FirstNet", 0)).c_str());
    TEST_ASSERT_EQUAL_STRING("", loadWifiClientSecretFromSD(storage, "SecondNet", 1).c_str());
}

void test_unreadable_wifi_secret_snapshot_blocks_restore_before_mutation() {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "FirstNet", "first-password", "First", 0));
    const std::string before = readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH);
    fs::mock_exists_uses_read_open(true);
    fs::mock_fail_read_opens_for_full_path((g_tempRoot / (WIFI_CLIENT_SD_SECRET_PATH + 1)).c_str());
    RestoreCredentialSnapshot snapshot;
    TEST_ASSERT_FALSE(captureRestoreCredentialSnapshot(storage, snapshot));
    JsonDocument doc;
    doc["_type"] = "v1simple_backup";
    JsonObject slot = doc["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
    slot["index"] = 0;
    slot["ssid"] = "NewNet";
    slot["passwordObf"] = encodeObfuscatedForStorage("new-password");
    TEST_ASSERT_FALSE(manager.applyBackupDocument(doc, true).success);
    fs::mock_reset_fs_open_state();
    TEST_ASSERT_EQUAL_STRING(before.c_str(), readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH).c_str());
    TEST_ASSERT_EQUAL_STRING("FirstNet", manager.get().wifiStaSlots[0].ssid.c_str());
    TEST_ASSERT_EQUAL_STRING("first-password", manager.getWifiStaSlotPassword(0).c_str());
    TEST_ASSERT_FALSE(filesystem.exists(RESTORE_TRANSACTION_PATH));
    TEST_ASSERT_TRUE(captureRestoreCredentialSnapshot(storage, snapshot));
    TEST_ASSERT_TRUE(snapshot.sdFilePresent);
    TEST_ASSERT_EQUAL_STRING(before.c_str(), snapshot.sdFileBytes.c_str());
}

void test_secret_clear_and_snapshot_rollback_verify_unreadable_sidecar_removal() {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    const String previous = StorageManager::rollbackPathFor(WIFI_CLIENT_SD_SECRET_PATH);
    for (bool restore : {false, true}) {
        writeFileFromString(filesystem, WIFI_CLIENT_SD_SECRET_PATH, "created by incomplete transaction");
        fs::mock_exists_uses_read_open(true);
        fs::mock_fail_read_opens_for_full_path((g_tempRoot / (WIFI_CLIENT_SD_SECRET_PATH + 1)).c_str());
        fs::mock_fail_next_remove(previous.c_str());
        RestoreCredentialSnapshot snapshot;
        snapshot.sdRelevant = true;
        snapshot.sdFilePresent = false;
        const auto clear = [&]() { return restore ? restoreCredentialSnapshot(storage, snapshot)
                                                  : clearWifiClientSecretFromSD(storage); };
        TEST_ASSERT_FALSE(clear());
        TEST_ASSERT_EQUAL_INT(StoragePathStatus::Present, storagePathStatus(filesystem, previous));
        TEST_ASSERT_TRUE(clear());
        TEST_ASSERT_EQUAL_INT(StoragePathStatus::Missing, storagePathStatus(filesystem, previous));
        TEST_ASSERT_EQUAL_INT(StoragePathStatus::Missing, storagePathStatus(filesystem, WIFI_CLIENT_SD_SECRET_PATH));
        fs::mock_reset_fs_open_state();
    }
}


void assert_wifi_secret_rename_lifecycle(bool removeSlot) {
    size_t renameCount = 0;
    for (size_t interruption = 0; interruption <= renameCount; ++interruption) {
        resetRuntimeState();
        fs::mock_reset_fs_rename_state();
        fs::FS filesystem(g_tempRoot / (std::to_string(removeSlot) + "_" + std::to_string(interruption)));
        storage.setFilesystem(&filesystem, true);
        TEST_ASSERT_TRUE(profiles.begin(storage));
        SettingsManager manager(storage, profiles);
        manager.load();
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "FirstNet", "first-password", "First", 0));
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "SecondNet", "second-password", "Second", 1));
        fs::mock_reset_fs_rename_state();
        if (interruption) fs::mock_reset_after_rename_on_call(interruption);
        bool reset = false;
        try {
            TEST_ASSERT_TRUE(removeSlot ? manager.clearWifiStaSlot(0)
                : manager.setWifiStaSlotCredentials(0, "FirstNet", "updated-password", "First", 0));
        } catch (const fs::SimulatedReset&) { reset = true; }
        if (interruption == 0) renameCount = fs::g_mock_fs_rename_state.renameCalls;
        else TEST_ASSERT_TRUE(reset);
        fs::mock_reset_fs_rename_state();
        resetDeferredSettingsBackupStateForTest();
        SettingsManager reboot(storage, profiles);
        reboot.load();
        TEST_ASSERT_TRUE(reboot.resolveStorageTransactionsForMutation());
        TEST_ASSERT_FALSE(wifiCredentialJournalPresent());
        TEST_ASSERT_EQUAL_STRING("second-password", reboot.getWifiStaSlotPassword(1).c_str());
        TEST_ASSERT_EQUAL_STRING("second-password", decodeObfuscatedFromStorage(
            loadWifiClientSecretFromSD(storage, "SecondNet", 1)).c_str());
        if (interruption) {
            TEST_ASSERT_EQUAL_STRING("first-password", reboot.getWifiStaSlotPassword(0).c_str());
            TEST_ASSERT_EQUAL_STRING("first-password", decodeObfuscatedFromStorage(
                loadWifiClientSecretFromSD(storage, "FirstNet", 0)).c_str());
        }
        // Exercise the real SD recovery consumer after removing the NVS copy.
        Preferences prefs;
        TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
        TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotPassword[1]));
        prefs.end();
        SettingsManager recoveredAgain(storage, profiles);
        recoveredAgain.load();
        TEST_ASSERT_EQUAL_STRING("second-password", recoveredAgain.getWifiStaSlotPassword(1).c_str());
        TEST_ASSERT_TRUE(recoveredAgain.resolveStorageTransactionsForMutation());
    }
    TEST_ASSERT_GREATER_THAN_UINT(0, renameCount);
}

void test_wifi_rotation_survives_every_secret_promotion_rename() { assert_wifi_secret_rename_lifecycle(false); }
void test_wifi_slot_delete_survives_every_secret_promotion_rename() { assert_wifi_secret_rename_lifecycle(true); }

void test_wifi_rollback_reader_preserves_snapshot_merge_remove_and_repeated_recovery() {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    manager.load();
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "FirstNet", "first-password", "First", 0));
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "SecondNet", "second-password", "Second", 1));
    const String previous = StorageManager::rollbackPathFor(WIFI_CLIENT_SD_SECRET_PATH);
    fs::mock_reset_after_rename_to((std::string(filesystem.mountpoint()) + previous.c_str()).c_str());
    bool reset = false;
    try { manager.setWifiStaSlotCredentials(0, "FirstNet", "updated-password", "First", 0); }
    catch (const fs::SimulatedReset&) { reset = true; }
    TEST_ASSERT_TRUE(reset);
    TEST_ASSERT_TRUE(wifiCredentialJournalPresent());
    RestoreCredentialSnapshot snapshot;
    TEST_ASSERT_TRUE(captureRestoreCredentialSnapshot(storage, snapshot));
    TEST_ASSERT_TRUE(snapshot.sdFilePresent);
    TEST_ASSERT_EQUAL_STRING(readFileToString(filesystem, previous.c_str()).c_str(), snapshot.sdFileBytes.c_str());
    fs::mock_fail_read_opens_for_full_path((std::string(filesystem.mountpoint()) + previous.c_str()).c_str());
    SettingsManager reboot(storage, profiles);
    reboot.load();
    TEST_ASSERT_FALSE(reboot.resolveStorageTransactionsForMutation());
    TEST_ASSERT_TRUE(wifiCredentialJournalPresent());
    TEST_ASSERT_EQUAL_INT(WifiClientSecretReadStatus::Unavailable, readWifiClientSecretPresence(&filesystem).status);
    fs::mock_reset_fs_open_state();
    // Interrupt normalization of .prev itself; a second boot still has a
    // complete committed document and must retry the pending journal.
    fs::mock_reset_after_rename_to((std::string(filesystem.mountpoint()) + WIFI_CLIENT_SD_SECRET_PATH).c_str());
    reset = false;
    try { reboot.resolveStorageTransactionsForMutation(); }
    catch (const fs::SimulatedReset&) { reset = true; }
    TEST_ASSERT_TRUE(reset);
    SettingsManager finalBoot(storage, profiles);
    finalBoot.load();
    TEST_ASSERT_TRUE(finalBoot.resolveStorageTransactionsForMutation());
    TEST_ASSERT_FALSE(wifiCredentialJournalPresent());
    TEST_ASSERT_EQUAL_STRING("second-password", decodeObfuscatedFromStorage(
        loadWifiClientSecretFromSD(storage, "SecondNet", 1)).c_str());
    // A single-slot removal after recovery must retain the other network.
    TEST_ASSERT_TRUE(filesystem.rename(WIFI_CLIENT_SD_SECRET_PATH, previous));
    TEST_ASSERT_TRUE(removeWifiClientSecretFromSD(storage, 0, "FirstNet"));
    TEST_ASSERT_EQUAL_STRING("second-password", decodeObfuscatedFromStorage(
        loadWifiClientSecretFromSD(storage, "SecondNet", 1)).c_str());
    TEST_ASSERT_TRUE(restoreCredentialSnapshot(storage, snapshot));
    TEST_ASSERT_EQUAL_STRING("first-password", decodeObfuscatedFromStorage(
        loadWifiClientSecretFromSD(storage, "FirstNet", 0)).c_str());
}

void test_wifi_rollback_selection_never_masks_unavailable_live_or_accepts_corrupt_or_staging_data() {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(saveWifiClientSecretToSD(storage, 0, "FirstNet", encodeObfuscatedForStorage("old-password")));
    const std::string old = readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH);
    TEST_ASSERT_TRUE(saveWifiClientSecretToSD(storage, 0, "FirstNet", encodeObfuscatedForStorage("new-password")));
    const String previous = StorageManager::rollbackPathFor(WIFI_CLIENT_SD_SECRET_PATH);
    writeFileFromString(filesystem, previous.c_str(), old.c_str());
    fs::mock_fail_read_opens_for_full_path((g_tempRoot / (WIFI_CLIENT_SD_SECRET_PATH + 1)).c_str());
    TEST_ASSERT_EQUAL_STRING("", loadWifiClientSecretFromSD(storage, "FirstNet", 0).c_str());
    fs::mock_reset_fs_open_state();
    TEST_ASSERT_EQUAL_STRING("new-password", decodeObfuscatedFromStorage(
        loadWifiClientSecretFromSD(storage, "FirstNet", 0)).c_str());
    writeFileFromString(filesystem, WIFI_CLIENT_SD_SECRET_PATH, "corrupt live");
    TEST_ASSERT_EQUAL_STRING("old-password", decodeObfuscatedFromStorage(
        loadWifiClientSecretFromSD(storage, "FirstNet", 0)).c_str());
    TEST_ASSERT_TRUE(saveWifiClientSecretToSD(storage, 1, "SecondNet", encodeObfuscatedForStorage("second-password")));
    TEST_ASSERT_EQUAL_STRING("old-password", decodeObfuscatedFromStorage(
        loadWifiClientSecretFromSD(storage, "FirstNet", 0)).c_str());
    TEST_ASSERT_TRUE(filesystem.remove(WIFI_CLIENT_SD_SECRET_PATH));
    writeFileFromString(filesystem, previous.c_str(), "corrupt rollback");
    writeFileFromString(filesystem, WIFI_CLIENT_SD_SECRET_TEMP_PATH, old.c_str());
    TEST_ASSERT_EQUAL_INT(WifiClientSecretReadStatus::Invalid, readWifiClientSecretPresence(&filesystem).status);
    TEST_ASSERT_FALSE(saveWifiClientSecretToSD(storage, 1, "SecondNet", encodeObfuscatedForStorage("second-password")));
    TEST_ASSERT_EQUAL_STRING("corrupt rollback", readFileToString(filesystem, previous.c_str()).c_str());
    TEST_ASSERT_TRUE(filesystem.remove(previous));
    TEST_ASSERT_EQUAL_INT(WifiClientSecretReadStatus::NotFound, readWifiClientSecretPresence(&filesystem).status);
}


void assert_healing_snapshot_replacement_rename_lifecycle(bool criticalRecovery) {
    // 0: healthy live; 1: absent live with committed .prev;
    // 2: corrupt live with committed .prev (the only usable recovery copy).
    for (unsigned layout = 0; layout != 3; ++layout) {
        size_t renameCount = 0;
        for (size_t interruption = 0; interruption <= renameCount; ++interruption) {
            resetRuntimeState();
            fs::mock_reset_fs_rename_state();
            const std::string suffix = std::to_string(criticalRecovery) + "_" +
                std::to_string(layout) + "_" + std::to_string(interruption);
            fs::FS filesystem(g_tempRoot / suffix);
            storage.setFilesystem(&filesystem, true);
            TEST_ASSERT_TRUE(profiles.begin(storage));
            SettingsManager manager(storage, profiles);
            manager.load();
            TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "FirstNet", "first-password", "First", 0));
            TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "SecondNet", "second-password", "Second", 1));
            const std::string original = readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH);
            const String previous = StorageManager::rollbackPathFor(WIFI_CLIENT_SD_SECRET_PATH);
            if (layout != 0) {
                TEST_ASSERT_TRUE(filesystem.rename(WIFI_CLIENT_SD_SECRET_PATH, previous));
                if (layout == 2) writeFileFromString(filesystem, WIFI_CLIENT_SD_SECRET_PATH, "corrupt live");
            }
            JsonDocument backup;
            // The attempted healing owns just slot 0; rollback must retain the
            // unrelated slot 1 even when no durable restore journal is present.
            JsonObject slot = backup["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
            slot["index"] = 0;
            slot["ssid"] = "FirstNet";
            slot["label"] = "First";
            slot["passwordObf"] = encodeObfuscatedForStorage("attempted-password");
            const auto attempt = [&](V1Settings& target) {
                bool recovered = false;
                return criticalRecovery
                    ? applyBackupCriticalFieldsAtomically(backup, target, storage,
                        [](void*) { return false; }, nullptr)
                    : applyBackupWifiClientHealingAtomically(backup, target, storage, recovered,
                        [](void*) { return false; }, nullptr);
            };
            fs::mock_reset_fs_rename_state();
            if (interruption) fs::mock_reset_after_rename_on_call(interruption);
            bool reset = false;
            try { TEST_ASSERT_FALSE(attempt(manager.mutableSettings())); }
            catch (const fs::SimulatedReset&) { reset = true; }
            if (interruption == 0) renameCount = fs::g_mock_fs_rename_state.renameCalls;
            else TEST_ASSERT_TRUE(reset);
            fs::mock_reset_fs_rename_state();
            TEST_ASSERT_FALSE(filesystem.exists(RESTORE_TRANSACTION_PATH));
            TEST_ASSERT_FALSE(wifiCredentialJournalPresent());
            TEST_ASSERT_EQUAL_STRING("second-password", decodeObfuscatedFromStorage(
                loadWifiClientSecretFromSD(storage, "SecondNet", 1)).c_str());
            TEST_ASSERT_EQUAL_STRING("first-password", decodeObfuscatedFromStorage(
                loadWifiClientSecretFromSD(storage, "FirstNet", 0)).c_str());
            // Prove recovery through the production consumer, not just JSON
            // inspection: discard the unrelated NVS password before fresh load.
            Preferences prefs;
            TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
            TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotPassword[1]));
            prefs.end();
            resetDeferredSettingsBackupStateForTest();
            SettingsManager reboot(storage, profiles);
            reboot.load();
            TEST_ASSERT_EQUAL_STRING("second-password", reboot.getWifiStaSlotPassword(1).c_str());
            TEST_ASSERT_EQUAL_STRING("first-password", reboot.getWifiStaSlotPassword(0).c_str());
            for (unsigned retry = 0; retry != 2; ++retry) {
                TEST_ASSERT_FALSE(attempt(reboot.mutableSettings()));
                TEST_ASSERT_EQUAL_STRING(original.c_str(), readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH).c_str());
                TEST_ASSERT_FALSE(filesystem.exists(previous));
            }
        }
        TEST_ASSERT_EQUAL_UINT(layout == 0 ? 2u : 3u, renameCount);
    }
}

void test_wifi_healing_snapshot_rollback_preserves_all_credentials_across_every_rename() {
    assert_healing_snapshot_replacement_rename_lifecycle(false);
}
void test_critical_healing_snapshot_rollback_preserves_all_credentials_across_every_rename() {
    assert_healing_snapshot_replacement_rename_lifecycle(true);
}

void test_snapshot_replacement_defers_unavailable_authority_then_healing_retries() {
    for (bool previousOnly : {false, true}) {
        resetRuntimeState();
        fs::FS filesystem(g_tempRoot / (previousOnly ? "previous" : "live"));
        storage.setFilesystem(&filesystem, true);
        TEST_ASSERT_TRUE(profiles.begin(storage));
        SettingsManager manager(storage, profiles);
        manager.load();
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "FirstNet", "first-password", "First", 0));
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "SecondNet", "second-password", "Second", 1));
        const std::string original = readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH);
        const String previous = StorageManager::rollbackPathFor(WIFI_CLIENT_SD_SECRET_PATH);
        if (previousOnly) {
            TEST_ASSERT_TRUE(filesystem.rename(WIFI_CLIENT_SD_SECRET_PATH, previous));
            writeFileFromString(filesystem, WIFI_CLIENT_SD_SECRET_PATH, "corrupt live");
        } else {
            writeFileFromString(filesystem, previous.c_str(), original.c_str());
        }
        JsonDocument backup;
        JsonObject slot = backup["wifiStaSlots"].to<JsonArray>().add<JsonObject>();
        slot["index"] = 0;
        slot["ssid"] = "FirstNet";
        slot["passwordObf"] = encodeObfuscatedForStorage("attempted-password");
        std::string unavailable = std::string(filesystem.mountpoint()) +
            (previousOnly ? previous.c_str() : WIFI_CLIENT_SD_SECRET_PATH);
        fs::mock_reset_fs_rename_state();
        bool recovered = false;
        TEST_ASSERT_FALSE(applyBackupWifiClientHealingAtomically(backup, manager.mutableSettings(), storage, recovered,
            [](void* context) {
                fs::mock_fail_read_opens_for_full_path(static_cast<std::string*>(context)->c_str());
                return false;
            }, &unavailable));
        fs::mock_reset_fs_open_state();
        TEST_ASSERT_EQUAL_UINT(0, fs::g_mock_fs_rename_state.renameCalls);
        TEST_ASSERT_EQUAL_STRING(original.c_str(), readFileToString(filesystem, previous.c_str()).c_str());
        TEST_ASSERT_EQUAL_STRING(previousOnly ? "corrupt live" : original.c_str(),
                                readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH).c_str());
        TEST_ASSERT_FALSE(applyBackupWifiClientHealingAtomically(backup, manager.mutableSettings(), storage, recovered,
            [](void*) { return false; }, nullptr));
        TEST_ASSERT_EQUAL_STRING(original.c_str(), readFileToString(filesystem, WIFI_CLIENT_SD_SECRET_PATH).c_str());
        TEST_ASSERT_EQUAL_STRING("second-password", decodeObfuscatedFromStorage(
            loadWifiClientSecretFromSD(storage, "SecondNet", 1)).c_str());
    }
}

void test_failed_wifi_mutations_snapshot_sd_only_passwords_before_any_write() {
    for (size_t slot : {size_t(0), size_t(2)}) {
        for (int operation = 0; operation < 3; ++operation) {
            for (bool interrupted : {false, true}) {
                // Clear-one has no intermediate reset hook; its returned-error
                // compensation is exercised while edit/forget also reboot.
                if (interrupted && operation == 1) continue;
                resetRuntimeState();
                const auto root = g_tempRoot / (std::to_string(slot) + "_" +
                    std::to_string(operation) + "_" + std::to_string(interrupted));
                fs::FS filesystem(root);
                storage.setFilesystem(&filesystem, true);
                TEST_ASSERT_TRUE(profiles.begin(storage));
                SettingsManager manager(storage, profiles);
                TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(slot, "PriorNet", "prior-password", "Prior", 0));
                Preferences prefs;
                TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
                TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotPassword[slot]));
                if (prefs.isKey(kNvsWifiPassword)) TEST_ASSERT_TRUE(prefs.remove(kNvsWifiPassword));
                prefs.end();
                TEST_ASSERT_EQUAL_STRING("prior-password",
                    decodeObfuscatedFromStorage(loadWifiClientSecretFromSD(storage, "PriorNet", slot)).c_str());
                if (interrupted) manager.utInterruptWifiCredentialBeforeSettingsCommit(true);
                else mock_preferences::set_fail_writes_for_key(kNvsBrightness);
                const bool saved = operation == 0
                    ? manager.setWifiStaSlotCredentials(slot, "PriorNet", "replacement", "New", 0)
                    : operation == 1 ? manager.clearWifiStaSlot(slot) : manager.clearWifiClientCredentials();
                mock_preferences::set_fail_writes_for_key(nullptr);
                TEST_ASSERT_FALSE(saved);
                for (unsigned boot = 0; boot < 2; ++boot) {
                    SettingsManager reboot(storage, profiles);
                    reboot.begin();
                    TEST_ASSERT_EQUAL_STRING("PriorNet", reboot.get().wifiStaSlots[slot].ssid.c_str());
                    TEST_ASSERT_EQUAL_STRING("prior-password", reboot.getWifiStaSlotPassword(slot).c_str());
                }
            }
        }
    }
}

void test_wifi_mutation_snapshot_defers_unavailable_sd_and_honors_explicit_empty_nvs() {
    for (int operation = 0; operation < 3; ++operation) {
        resetRuntimeState();
        fs::FS filesystem(g_tempRoot / std::to_string(operation));
        storage.setFilesystem(&filesystem, true);
        TEST_ASSERT_TRUE(profiles.begin(storage));
        SettingsManager manager(storage, profiles);
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "PriorNet", "prior-password", "Prior", 0));
        Preferences prefs;
        TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
        TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotPassword[0]));
        prefs.end();
        fs::mock_fail_next_read_open(WIFI_CLIENT_SD_SECRET_PATH);
        const bool changed = operation == 0
            ? manager.setWifiStaSlotCredentials(0, "PriorNet", "replacement", "New", 0)
            : operation == 1 ? manager.clearWifiStaSlot(0) : manager.clearWifiClientCredentials();
        TEST_ASSERT_FALSE(changed);
        TEST_ASSERT_FALSE(wifiCredentialJournalPresent());
        TEST_ASSERT_EQUAL_STRING("PriorNet", manager.get().wifiStaSlots[0].ssid.c_str());
        TEST_ASSERT_EQUAL_STRING("prior-password",
            decodeObfuscatedFromStorage(loadWifiClientSecretFromSD(storage, "PriorNet", 0)).c_str());
        // An explicit open-network NVS value is authoritative even if an old
        // secured password remains in the recovery file.
        TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
        prefs.putString(kNvsWifiStaSlotPassword[0], "");
        prefs.end();
        mock_preferences::set_fail_writes_for_key(kNvsBrightness);
        TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, "PriorNet", "replacement", "New", 0));
        mock_preferences::set_fail_writes_for_key(nullptr);
        SettingsManager reboot(storage, profiles);
        reboot.begin();
        TEST_ASSERT_EQUAL_STRING("", reboot.getWifiStaSlotPassword(0).c_str());
    }
}

// Exercise every public mutation sharing credential provenance. Variant 1 edits
// the same SSID to an explicit open credential; variant 0 renames it securely.
bool mutateUnknownWifiCredential(SettingsManager& manager, int operation, size_t slot = 0) {
    if (operation == 0) return manager.setWifiStaSlotCredentials(slot, "NewNet", "replacement", "New", 0);
    if (operation == 1) return manager.setWifiStaSlotCredentials(slot, "PriorNet", "", "Relabeled", 0);
    if (operation == 2) return manager.clearWifiStaSlot(slot);
    return manager.clearWifiClientCredentials();
}

void removeWifiPasswordKeyForLegacyState(size_t slot = 0) {
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotPassword[slot]));
    TEST_ASSERT_FALSE(prefs.isKey(kNvsWifiPassword));
    prefs.end();
}

void test_legacy_open_wifi_without_sd_remains_editable_and_removable_after_upgrade() {
    for (bool littleFsFallback : {false, true}) {
        for (int operation = 0; operation < 4; ++operation) {
            resetRuntimeState();
            fs::FS little(g_tempRoot / (std::to_string(littleFsFallback) + "_" + std::to_string(operation)));
            storage.setFilesystem(littleFsFallback ? &little : nullptr, false);
            if (littleFsFallback) TEST_ASSERT_TRUE(profiles.begin(storage));
            SettingsManager manager(storage, profiles);
            TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "PriorNet", "", "Open", 0));
            // Installed firmware before explicit-empty persistence omitted this
            // key for a valid open network; neither NVS nor media has failed.
            removeWifiPasswordKeyForLegacyState();
            SettingsManager upgraded(storage, profiles);
            upgraded.begin();
            TEST_ASSERT_TRUE(mutateUnknownWifiCredential(upgraded, operation));
            for (unsigned boot = 0; boot < 2; ++boot) {
                SettingsManager reboot(storage, profiles);
                reboot.begin();
                const char* expected = operation == 0 ? "NewNet" : operation == 1 ? "PriorNet" : "";
                TEST_ASSERT_EQUAL_STRING(expected, reboot.get().wifiStaSlots[0].ssid.c_str());
                TEST_ASSERT_EQUAL_STRING(operation == 0 ? "replacement" : "", reboot.getWifiStaSlotPassword(0).c_str());
                if (operation == 1) {
                    TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
                    TEST_ASSERT_EQUAL_STRING("Relabeled", reboot.get().wifiStaSlots[0].label.c_str());
                }
            }
        }
    }
}

void test_unknown_wifi_rollback_preserves_remounted_sd_credentials_and_known_slots() {
    for (bool littleFsFallback : {false, true}) {
        for (int operation = 0; operation < 4; ++operation) {
            for (bool interrupted : {false, true}) {
                for (bool remountBeforeRecovery : {false, true}) {
                    resetRuntimeState();
                    fs::FS sd(g_tempRoot / (std::to_string(littleFsFallback) + "_" + std::to_string(operation) +
                        "_" + std::to_string(interrupted) + "_" + std::to_string(remountBeforeRecovery)));
                    fs::FS little(g_tempRoot / "little");
                    storage.setFilesystem(&sd, true);
                    TEST_ASSERT_TRUE(profiles.begin(storage));
                    SettingsManager manager(storage, profiles);
                    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "PriorNet", "prior-password", "Prior", 0));
                    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "OtherNet", "other-password", "Other", 1));
                    const std::string original = readFileToString(sd, WIFI_CLIENT_SD_SECRET_PATH);
                    removeWifiPasswordKeyForLegacyState();
                    storage.setFilesystem(littleFsFallback ? &little : nullptr, false);
                    if (interrupted) manager.utInterruptWifiCredentialBeforeSettingsCommit(true);
                    else mock_preferences::set_fail_writes_for_key(kNvsBrightness);
                    TEST_ASSERT_FALSE(mutateUnknownWifiCredential(manager, operation));
                    mock_preferences::set_fail_writes_for_key(nullptr);
                    TEST_ASSERT_EQUAL_STRING(original.c_str(), readFileToString(sd, WIFI_CLIENT_SD_SECRET_PATH).c_str());
                    if (interrupted) {
                        TEST_ASSERT_TRUE(wifiCredentialJournalPresent());
                        TEST_ASSERT_EQUAL_UINT8(1, mock_preferences::getUnsigned(WIFI_CLIENT_NS, kNvsWifiTxnUnknownPasswords, 0));
                    }
                    if (remountBeforeRecovery) storage.setFilesystem(&sd, true);
                    SettingsManager reboot(storage, profiles);
                    reboot.begin();
                    TEST_ASSERT_FALSE(wifiCredentialJournalPresent());
                    TEST_ASSERT_EQUAL_STRING("PriorNet", reboot.get().wifiStaSlots[0].ssid.c_str());
                    TEST_ASSERT_EQUAL_STRING("OtherNet", reboot.get().wifiStaSlots[1].ssid.c_str());
                    if (!remountBeforeRecovery) {
                        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
                        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiPassword));
                        storage.setFilesystem(&sd, true);
                    }
                    TEST_ASSERT_EQUAL_STRING(original.c_str(), readFileToString(sd, WIFI_CLIENT_SD_SECRET_PATH).c_str());
                    TEST_ASSERT_EQUAL_STRING("prior-password", reboot.getWifiStaSlotPassword(0).c_str());
                    TEST_ASSERT_EQUAL_STRING("other-password", reboot.getWifiStaSlotPassword(1).c_str());
                    SettingsManager secondBoot(storage, profiles);
                    secondBoot.begin();
                    TEST_ASSERT_EQUAL_STRING("prior-password", secondBoot.getWifiStaSlotPassword(0).c_str());
                }
            }
        }
    }
}

void test_unknown_wifi_commit_survives_journal_cleanup_failure_and_sd_return() {
    for (int operation = 0; operation < 4; ++operation) {
        for (bool retainJournal : {false, true}) {
            resetRuntimeState();
            fs::FS sd(g_tempRoot / (std::to_string(operation) + "_" + std::to_string(retainJournal)));
            fs::FS little(g_tempRoot / "little");
            storage.setFilesystem(&sd, true);
            TEST_ASSERT_TRUE(profiles.begin(storage));
            SettingsManager manager(storage, profiles);
            TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "PriorNet", "prior-password", "Prior", 0));
            TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(1, "OtherNet", "other-password", "Other", 1));
            removeWifiPasswordKeyForLegacyState();
            storage.setFilesystem(&little, false);
            if (retainJournal) mock_preferences::set_fail_write_for_key_on_call(kNvsWifiTxnReady, 2);
            TEST_ASSERT_TRUE(mutateUnknownWifiCredential(manager, operation));
            TEST_ASSERT_EQUAL(retainJournal, wifiCredentialJournalPresent());
            storage.setFilesystem(&sd, true);
            for (unsigned boot = 0; boot < 2; ++boot) {
                SettingsManager reboot(storage, profiles);
                reboot.begin();
                TEST_ASSERT_FALSE(wifiCredentialJournalPresent());
                const char* expected = operation == 0 ? "NewNet" : operation == 1 ? "PriorNet" : "";
                TEST_ASSERT_EQUAL_STRING(expected, reboot.get().wifiStaSlots[0].ssid.c_str());
                TEST_ASSERT_EQUAL_STRING(operation == 0 ? "replacement" : "", reboot.getWifiStaSlotPassword(0).c_str());
                TEST_ASSERT_EQUAL_STRING(operation == 3 ? "" : "OtherNet", reboot.get().wifiStaSlots[1].ssid.c_str());
                if (operation == 1) TEST_ASSERT_TRUE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[0]));
            }
        }
    }
}

void test_wifi_unknown_journal_provenance_is_validated_and_legacy_journals_stay_known() {
    for (bool forget : {false, true}) {
        resetRuntimeState();
        WifiCredentialJournal single;
        single.settingsGeneration = 1;
        single.oldSsid = "PriorNet";
        single.oldPasswordUnknown = true;
        WifiForgetAllJournal all;
        all.oldSsid[0] = "PriorNet";
        all.unknownPasswords = 1;
        TEST_ASSERT_TRUE(forget ? writeWifiForgetAllJournal(all) : writeWifiCredentialJournal(single));
        auto readJournal = [&]() {
            WifiCredentialJournal parsedSingle;
            WifiForgetAllJournal parsedAll;
            return forget ? readWifiForgetAllJournal(parsedAll) : readWifiCredentialJournal(parsedSingle);
        };
        Preferences prefs;
        TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
        for (uint8_t badMask : {uint8_t(0x80), uint8_t(2)}) {
            TEST_ASSERT_EQUAL_UINT(1, prefs.putUChar(kNvsWifiTxnUnknownPasswords, badMask));
            TEST_ASSERT_FALSE(readJournal());
            TEST_ASSERT_TRUE(wifiCredentialJournalPresent());
        }
        TEST_ASSERT_GREATER_THAN_UINT(0, prefs.putString(kNvsWifiTxnUnknownPasswords, "1"));
        TEST_ASSERT_FALSE(readJournal());
        TEST_ASSERT_TRUE(prefs.remove(kNvsWifiTxnUnknownPasswords));
        // Installed journal without the optional mask keeps the old meaning:
        // its empty password is known, rather than silently becoming unknown.
        TEST_ASSERT_TRUE(readJournal());
        WifiCredentialJournal parsedSingle;
        WifiForgetAllJournal parsedAll;
        TEST_ASSERT_TRUE(forget ? readWifiForgetAllJournal(parsedAll) : readWifiCredentialJournal(parsedSingle));
        TEST_ASSERT_EQUAL_UINT8(0, forget ? parsedAll.unknownPasswords : parsedSingle.oldPasswordUnknown);
        TEST_ASSERT_EQUAL_UINT(1, prefs.putUChar(kNvsWifiTxnUnknownPasswords, 1));
        prefs.end();
        single.oldPasswordUnknown = false;
        all.unknownPasswords = 0;
        // A new serialization fixture needs a cleared transaction slot;
        // production writers must never replace an unresolved ready journal.
        TEST_ASSERT_TRUE(clearWifiCredentialJournal());
        TEST_ASSERT_TRUE(forget ? writeWifiForgetAllJournal(all) : writeWifiCredentialJournal(single));
        TEST_ASSERT_EQUAL_UINT8(0, mock_preferences::getUnsigned(WIFI_CLIENT_NS, kNvsWifiTxnUnknownPasswords, 9));
        TEST_ASSERT_TRUE(readJournal());
        TEST_ASSERT_TRUE(clearWifiCredentialJournal());
        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiTxnUnknownPasswords));
    }
}

void test_unknown_wifi_journal_write_failure_preserves_original_state() {
    for (int operation = 0; operation < 4; ++operation) {
        resetRuntimeState();
        SettingsManager manager(storage, profiles);
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(2, "PriorNet", "", "Open", 0));
        removeWifiPasswordKeyForLegacyState(2);
        mock_preferences::set_fail_writes_for_key(kNvsWifiTxnUnknownPasswords);
        TEST_ASSERT_FALSE(mutateUnknownWifiCredential(manager, operation, 2));
        mock_preferences::set_fail_writes_for_key(nullptr);
        TEST_ASSERT_FALSE(wifiCredentialJournalPresent());
        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[2]));
        TEST_ASSERT_EQUAL_STRING("PriorNet", manager.get().wifiStaSlots[2].ssid.c_str());
        SettingsManager reboot(storage, profiles);
        reboot.begin();
        TEST_ASSERT_EQUAL_STRING("PriorNet", reboot.get().wifiStaSlots[2].ssid.c_str());
        reboot.utInterruptWifiCredentialBeforeSettingsCommit(true);
        TEST_ASSERT_FALSE(mutateUnknownWifiCredential(reboot, operation, 2));
        TEST_ASSERT_EQUAL_UINT8(4, mock_preferences::getUnsigned(WIFI_CLIENT_NS, kNvsWifiTxnUnknownPasswords, 0));
        SettingsManager recovered(storage, profiles);
        recovered.begin();
        TEST_ASSERT_FALSE(wifiCredentialJournalPresent());
        TEST_ASSERT_FALSE(mock_preferences::namespaceHasKey(WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[2]));
        TEST_ASSERT_EQUAL_STRING("PriorNet", recovered.get().wifiStaSlots[2].ssid.c_str());
        TEST_ASSERT_TRUE(mutateUnknownWifiCredential(recovered, operation, 2));
    }
}

void test_wifi_mutation_snapshots_legacy_settings_password_and_defers_unreadable_backup() {
    fs::FS filesystem(g_tempRoot);
    storage.setFilesystem(&filesystem, true);
    TEST_ASSERT_TRUE(profiles.begin(storage));
    SettingsManager manager(storage, profiles);
    TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "PriorNet", "prior-password", "Prior", 0));
    JsonDocument legacy;
    legacy["_type"] = "v1simple_backup";
    legacy["brightness"] = 100;
    legacy["wifiClientSSID"] = "PriorNet";
    legacy[WIFI_CLIENT_BACKUP_PASSWORD_KEY] = encodeObfuscatedForStorage("prior-password");
    String serializedLegacy;
    serializeJson(legacy, serializedLegacy);
    writeFileFromString(filesystem, SETTINGS_BACKUP_PATH, serializedLegacy);
    TEST_ASSERT_TRUE(clearWifiClientSecretFromSD(storage));
    Preferences prefs;
    TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
    TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotPassword[0]));
    prefs.end();
    fs::mock_fail_next_read_open(SETTINGS_BACKUP_PATH);
    TEST_ASSERT_FALSE(manager.clearWifiStaSlot(0));
    TEST_ASSERT_FALSE(wifiCredentialJournalPresent());
    manager.utInterruptWifiCredentialBeforeSettingsCommit(true);
    TEST_ASSERT_FALSE(manager.setWifiStaSlotCredentials(0, "PriorNet", "replacement", "New", 0));
    SettingsManager reboot(storage, profiles);
    reboot.begin();
    TEST_ASSERT_EQUAL_STRING("prior-password", reboot.getWifiStaSlotPassword(0).c_str());
}

void test_wifi_snapshot_uses_live_secret_when_file_size_cache_is_unavailable() {
    for (int operation = 0; operation < 3; ++operation) {
        resetRuntimeState();
        fs::FS filesystem(g_tempRoot / std::to_string(operation));
        storage.setFilesystem(&filesystem, true);
        TEST_ASSERT_TRUE(profiles.begin(storage));
        SettingsManager manager(storage, profiles);
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "PriorNet", "stale-password", "Prior", 0));
        fs::mock_fail_next_remove((String(WIFI_CLIENT_SD_SECRET_PATH) + ".prev").c_str());
        TEST_ASSERT_TRUE(manager.setWifiStaSlotCredentials(0, "PriorNet", "acknowledged-password", "Prior", 0));
        TEST_ASSERT_TRUE(filesystem.exists(String(WIFI_CLIENT_SD_SECRET_PATH) + ".prev"));
        Preferences prefs;
        TEST_ASSERT_TRUE(prefs.begin(WIFI_CLIENT_NS, false));
        TEST_ASSERT_TRUE(prefs.remove(kNvsWifiStaSlotPassword[0]));
        prefs.end();
        fs::mock_zero_file_size_for_full_path((g_tempRoot / std::to_string(operation) /
                                             (WIFI_CLIENT_SD_SECRET_PATH + 1)).c_str());
        mock_preferences::set_fail_writes_for_key(kNvsBrightness);
        const bool changed = operation == 0
            ? manager.setWifiStaSlotCredentials(0, "PriorNet", "replacement", "New", 0)
            : operation == 1 ? manager.clearWifiStaSlot(0) : manager.clearWifiClientCredentials();
        mock_preferences::set_fail_writes_for_key(nullptr);
        fs::mock_reset_fs_open_state();
        TEST_ASSERT_FALSE(changed);
        SettingsManager reboot(storage, profiles);
        reboot.begin();
        TEST_ASSERT_EQUAL_STRING("acknowledged-password", reboot.getWifiStaSlotPassword(0).c_str());
    }
}

void test_settings_backup_replacement_preserves_valid_previous_across_errors_and_resets() {
    enum class Writer { Synchronous, DeferredInline, DeferredWorker };
    for (const auto mode : {Writer::Synchronous, Writer::DeferredInline, Writer::DeferredWorker}) {
        const bool deferred = mode != Writer::Synchronous;
        for (bool reset : {false, true}) {
            size_t renameCount = 0;
            for (size_t failure = 0; failure <= renameCount; ++failure) {
                resetRuntimeState();
                fs::mock_reset_fs_rename_state();
                const auto root = g_tempRoot / (std::to_string(static_cast<int>(mode)) + "_" +
                    std::to_string(reset) + "_" + std::to_string(failure));
                fs::FS filesystem(root);
                storage.setFilesystem(&filesystem, true);
                TEST_ASSERT_TRUE(profiles.begin(storage));
                SettingsManager manager(storage, profiles);
                manager.begin();
                TEST_ASSERT_TRUE(manager.migrateAutoPushProfilesToV2());
                TEST_ASSERT_TRUE(manager.save());
                TEST_ASSERT_TRUE(manager.backupToSD());
                TEST_ASSERT_TRUE(manager.backupToSD());
                writeFileFromString(filesystem, SETTINGS_BACKUP_PATH, "corrupt live");
                JsonDocument original;
                const char* selected = nullptr;
                TEST_ASSERT_TRUE(loadBestBackupDocument(&filesystem, original, &selected, false));
                TEST_ASSERT_EQUAL_STRING(SETTINGS_BACKUP_PREV_PATH, selected);
                const int brightness = original["brightness"].as<int>();
                fs::mock_reset_fs_rename_state();
                if (failure) {
                    if (reset) fs::mock_reset_after_rename_on_call(failure);
                    else fs::mock_fail_rename_on_calls(failure, failure + 1u);
                }
                bool interrupted = false;
                bool saved = false;
                size_t abandonedPayloads = 0;
                {
                    SimulatedResetHeapScope resetHeap;
                    try {
                        if (deferred) {
                            manager.requestDeferredBackupFromCurrentState();
                            const auto assembly = mode == Writer::DeferredWorker
                                ? SettingsManager::BackupAssembly::Worker : SettingsManager::BackupAssembly::Inline;
                            manager.serviceDeferredBackup(4000, assembly);
                            saved = runDeferredSettingsBackupWriterOnceForTest(storage);
                        } else saved = manager.backupToSD();
                    } catch (const fs::SimulatedReset&) {
                        interrupted = true;
                        // A real reset reclaims RAM. Native unwinding also
                        // destroys an owned deferred job. Reclaim any memory
                        // still abandoned by the synchronous call.
                        resetDeferredSettingsBackupStateForTest();
                        abandonedPayloads = resetHeap.reclaimAfterReset();
                    }
                }
                if (interrupted) TEST_ASSERT_EQUAL_UINT(deferred ? 0u : 1u, abandonedPayloads);
                if (!failure) {
                    TEST_ASSERT_TRUE(saved);
                    renameCount = fs::g_mock_fs_rename_state.renameCalls;
                } else if (reset) TEST_ASSERT_TRUE(interrupted);
                else TEST_ASSERT_FALSE(saved);
                fs::mock_reset_fs_rename_state();
                JsonDocument recovered;
                TEST_ASSERT_TRUE(loadBestBackupDocument(&filesystem, recovered, &selected, false));
                TEST_ASSERT_EQUAL_INT(brightness, recovered["brightness"].as<int>());
                // A fresh owner can retry and leave a normal readable live
                // backup after every interruption or double rename failure.
                resetDeferredSettingsBackupStateForTest();
                SettingsManager reboot(storage, profiles);
                reboot.begin();
                TEST_ASSERT_TRUE(reboot.backupToSD());
                TEST_ASSERT_TRUE(parseBackupFile(&filesystem, SETTINGS_BACKUP_PATH, recovered, false));
            }
            TEST_ASSERT_GREATER_THAN_UINT(0, renameCount);
        }
    }
}

#include "nvs_checked_load_tests.h"
#include "journal_checked_size_tests.h"
#include "wifi_restore_lifecycle_tests.h"
#include "wifi_journal_discovery_tests.h"
#include "wifi_journal_payload_tests.h"
#include "wifi_password_lookup_tests.h"
#include "transaction_participant_tests.h"

#include "display_contract_tests.h"
#include "fault_boundary_tests.h"

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_duplicate_ssid_wins_ranking_refuses_apply_without_fallback);
    RUN_TEST(test_reset_after_staging_valid_erase);
    RUN_TEST(test_reset_after_staging_commit_erase);
    RUN_TEST(test_reset_after_staging_clear);
    RUN_TEST(test_failed_staging_erase_and_clear_preserve_authority);
    RUN_TEST(test_reset_after_restore_preparing_blob);
    RUN_TEST(test_reset_after_restore_pending_blob);
    RUN_TEST(test_reset_after_restore_rolled_back_blob);
    RUN_TEST(test_restore_commit_reset_retains_new_cross_store_state);
    RUN_TEST(test_restore_journal_remove_reset_is_cleanup_only);
    RUN_TEST(test_restore_journal_remove_failure_acknowledges_durable_commit);
    RUN_TEST(test_forget_reset_after_first_password_erase_restores_all_slots);
    RUN_TEST(test_forget_reset_after_ready_erase_keeps_committed_forget);
    RUN_TEST(test_restore_sd_witness_write_failure);
    RUN_TEST(test_restore_sd_journal_write_failure);
    RUN_TEST(test_restore_littlefs_journal_write_failure);
    RUN_TEST(test_reset_after_sd_witness_write);
    RUN_TEST(test_reset_after_sd_journal_write);
    RUN_TEST(test_reset_after_littlefs_journal_write);
    RUN_TEST(test_reset_after_sd_journal_flush);
    RUN_TEST(test_reset_after_littlefs_journal_close);

    RUN_TEST(test_promoted_backup_failed_receipt_reboots_pending_and_converges_on_card_return);
    RUN_TEST(test_promoted_backup_receipt_reset_reboots_complete_without_rewrite);
    RUN_TEST(test_mirrored_restore_waits_for_original_card_and_retires_before_cleanup);
    RUN_TEST(test_sd_only_restore_keeps_recovery_authority_when_card_is_absent);
    RUN_TEST(test_pending_catalog_restore_requires_its_mirrors_before_later_profile_edits);
    RUN_TEST(test_pending_profile_delete_requires_its_mirrors_before_later_profile_edits);
    RUN_TEST(test_legacy_unidentified_journals_wait_for_original_primary);
    RUN_TEST(test_restore_preparation_reset_retires_unapplied_journal_without_replay);
    RUN_TEST(test_modern_restore_without_local_authority_is_preserved_after_nvs_loss);
    RUN_TEST(test_foreign_restore_journal_is_preserved_even_when_its_token_is_obsolete_locally);
    RUN_TEST(test_open_network_rollback_waits_for_proven_key_absence_and_retries);
    RUN_TEST(test_restore_snapshot_does_not_convert_disappearing_present_password_to_empty);
    RUN_TEST(test_ordinary_wifi_rollback_keeps_journal_until_absence_is_proven);
    RUN_TEST(test_http_restore_alias_allocation_failure_preserves_littlefs_state_then_retries);
    RUN_TEST(test_http_restore_alias_allocation_failure_preserves_sd_state_then_retries);
    RUN_TEST(test_wifi_password_lookup_open_failure_does_not_restore_stale_sd);
    RUN_TEST(test_wifi_password_lookup_key_and_string_read_failures_do_not_restore_stale_sd);
    RUN_TEST(test_wifi_password_lookup_legacy_read_failures_do_not_restore_stale_sd);
    RUN_TEST(test_wifi_password_lookup_disappearing_present_value_is_unavailable);
    RUN_TEST(test_wifi_password_lookup_proven_absence_recovers_sd_and_heals_nvs);
    RUN_TEST(test_wifi_password_lookup_empty_and_legacy_values_remain_authoritative);
    RUN_TEST(test_wifi_generation_read_failure_retains_same_ssid_password_rollback);
    RUN_TEST(test_wifi_generation_read_failure_retains_clear_one_rollback);
    RUN_TEST(test_wifi_unknown_read_failure_retains_edit_sd_password);
    RUN_TEST(test_wifi_unknown_read_failure_retains_clear_one_sd_password);
    RUN_TEST(test_wifi_unknown_read_failure_retains_forget_all_sd_password);
    RUN_TEST(test_wifi_payload_faults_block_next_mutations_and_restore_consumers);
    RUN_TEST(test_wifi_payload_authority_survives_save_and_backup_then_failed_recovery);
    RUN_TEST(test_wifi_payload_fault_during_begin_keeps_journal_for_next_boot);
    RUN_TEST(test_wifi_legacy_absent_payload_fields_recover_single_and_forget_all);
    RUN_TEST(test_wifi_optional_payload_wrong_types_and_invalid_values_retain_authority);
    RUN_TEST(test_typed_nvs_error_is_false_preferences_presence_but_checked_read_failure);

    RUN_TEST(test_wifi_http_three_unavailable_discovery_opens_preserve_prior_rollback);
    RUN_TEST(test_wifi_http_two_unavailable_discovery_opens_still_block);
    RUN_TEST(test_wifi_http_healthy_discovery_recovers_before_unrelated_edit);
    RUN_TEST(test_wifi_set_delete_and_forget_preserve_journal_when_discovery_is_unavailable);
    RUN_TEST(test_wifi_journal_ready_and_mode_read_errors_preserve_authority);
    RUN_TEST(test_wifi_unknown_discovery_blocks_sd_recovery_and_backup_import);
    RUN_TEST(test_wifi_journal_writers_cannot_replace_unresolved_authority);
    RUN_TEST(test_wifi_legacy_missing_mode_and_proven_absence_keep_recovery_compatible);
    RUN_TEST(test_every_saved_nvs_field_defers_on_read_error_and_survives_retry_save_and_reboot);
    RUN_TEST(test_nvs_optional_presence_and_legacy_color_reads_are_checked);
    RUN_TEST(test_nvs_missing_optional_fields_keep_legacy_default_semantics);
    RUN_TEST(test_nvs_wrong_types_never_publish_a_partial_snapshot);
    RUN_TEST(test_legacy_selector_read_failure_does_not_choose_a_different_namespace);
    RUN_TEST(test_cached_restore_journal_size_preserves_pending_primary_and_secondary);
    RUN_TEST(test_cached_delete_journal_size_preserves_pending_primary_and_secondary);
    RUN_TEST(test_failed_restore_blocks_http_and_deferred_snapshots_until_rollback);
    RUN_TEST(test_failed_profiles_only_restore_blocks_backup_snapshots_until_rollback);
    RUN_TEST(test_synchronous_backup_recovers_failed_restore_before_snapshot);
    RUN_TEST(test_deferred_backup_never_queues_a_failed_restore_snapshot);
    RUN_TEST(test_pre_failure_queued_backup_remains_authoritative_during_pending_rollback);
    RUN_TEST(test_committed_restore_journal_cleanup_does_not_mark_catalog_provisional);
    RUN_TEST(test_full_restore_credential_rollback_still_blocks_backup_snapshots);
    RUN_TEST(test_healthy_restore_and_rollback_keep_backup_snapshots_available);
    RUN_TEST(test_delete_journal_blocks_unassigned_catalog_export_until_rollback);
    RUN_TEST(test_catalog_only_backup_mismatch_refresh_survives_second_reboot);
    RUN_TEST(test_unreadable_catalog_backup_comparison_preserves_existing_backup_then_retries);
    RUN_TEST(test_failed_wifi_mutations_snapshot_sd_only_passwords_before_any_write);
    RUN_TEST(test_wifi_mutation_snapshot_defers_unavailable_sd_and_honors_explicit_empty_nvs);
    RUN_TEST(test_legacy_open_wifi_without_sd_remains_editable_and_removable_after_upgrade);
    RUN_TEST(test_unknown_wifi_rollback_preserves_remounted_sd_credentials_and_known_slots);
    RUN_TEST(test_unknown_wifi_commit_survives_journal_cleanup_failure_and_sd_return);
    RUN_TEST(test_wifi_unknown_journal_provenance_is_validated_and_legacy_journals_stay_known);
    RUN_TEST(test_unknown_wifi_journal_write_failure_preserves_original_state);
    RUN_TEST(test_wifi_mutation_snapshots_legacy_settings_password_and_defers_unreadable_backup);
    RUN_TEST(test_settings_backup_replacement_preserves_valid_previous_across_errors_and_resets);
    RUN_TEST(test_wifi_snapshot_uses_live_secret_when_file_size_cache_is_unavailable);
    RUN_TEST(test_wifi_healing_snapshot_rollback_preserves_all_credentials_across_every_rename);
    RUN_TEST(test_critical_healing_snapshot_rollback_preserves_all_credentials_across_every_rename);
    RUN_TEST(test_snapshot_replacement_defers_unavailable_authority_then_healing_retries);
    RUN_TEST(test_wifi_rotation_survives_every_secret_promotion_rename);
    RUN_TEST(test_wifi_slot_delete_survives_every_secret_promotion_rename);
    RUN_TEST(test_wifi_rollback_reader_preserves_snapshot_merge_remove_and_repeated_recovery);
    RUN_TEST(test_wifi_rollback_selection_never_masks_unavailable_live_or_accepts_corrupt_or_staging_data);
    RUN_TEST(test_unreadable_restore_journal_preserves_references_until_recovery);
    RUN_TEST(test_unreadable_delete_journal_preserves_references_until_recovery);
    RUN_TEST(test_journal_cleanup_does_not_claim_success_for_unremoved_unreadable_journal);
    RUN_TEST(test_unreadable_wifi_secret_merge_preserves_other_network_and_retries);
    RUN_TEST(test_unreadable_wifi_secret_neither_falls_back_nor_reports_absent);
    RUN_TEST(test_unreadable_wifi_secret_removal_preserves_all_entries_until_retry);
    RUN_TEST(test_unreadable_wifi_secret_snapshot_blocks_restore_before_mutation);
    RUN_TEST(test_secret_clear_and_snapshot_rollback_verify_unreadable_sidecar_removal);

    RUN_TEST(test_sd_only_wifi_healing_completes_recovery_without_restarting_other_consumers);
    RUN_TEST(test_sd_only_recovery_backoff_preserves_backup_until_profile_is_recovered);
    RUN_TEST(test_unreadable_primary_backup_defers_older_restore_until_retry);
    RUN_TEST(test_unreadable_only_backup_is_preserved_until_retry);
    RUN_TEST(test_unreadable_previous_backup_defers_authority_selection_until_retry);
    RUN_TEST(test_missing_primary_backup_still_restores_previous_backup);
    RUN_TEST(test_corrupt_primary_backup_still_restores_previous_backup);
    RUN_TEST(test_unavailable_newest_nvs_copy_blocks_writes_then_reloads_before_mutation);
    RUN_TEST(test_unavailable_newest_nvs_copy_preserves_sd_backup_then_resumes_boot);
    RUN_TEST(test_unavailable_newest_nvs_probe_preserves_sd_backup_then_resumes_boot);
    RUN_TEST(test_pending_nvs_load_recovers_from_runtime_service_without_user_mutation);
    RUN_TEST(test_proven_missing_nvs_allows_first_boot_initialization);
    RUN_TEST(test_runtime_discovery_failure_preserves_already_validated_deferred_edit);
    RUN_TEST(test_legacy_wifi_migration_retries_failed_settings_writes);
    RUN_TEST(test_legacy_wifi_migration_retries_failed_password_write);
    RUN_TEST(test_legacy_wifi_migration_preserves_credentials_when_nvs_is_full);
    RUN_TEST(test_legacy_wifi_migration_preserves_source_on_read_failure);
    RUN_TEST(test_legacy_wifi_migration_preserves_wrong_type_source_or_destination);
    RUN_TEST(test_legacy_wifi_migration_does_not_treat_destination_probe_failure_as_absence);
    RUN_TEST(test_legacy_wifi_migration_retries_source_removal_without_replacing_destination);
    RUN_TEST(test_migrated_open_wifi_password_allows_full_restore_and_exact_rollback);
    RUN_TEST(test_http_restore_rejects_case_mismatched_included_profile_reference);
    RUN_TEST(test_http_restore_rejects_case_mismatched_existing_profile_reference);
    RUN_TEST(test_failed_profile_tap_retains_earlier_obd_sync_save_and_deadline);
    RUN_TEST(test_successful_profile_tap_commits_earlier_obd_sync_save);
    RUN_TEST(test_failed_immediate_mutation_retains_earlier_deferred_retry);
    RUN_TEST(test_profile_taps_preserve_accepted_state_when_persistence_fails);
    RUN_TEST(test_callbackless_profile_tap_fallback_stays_local_without_detector_writes);
    RUN_TEST(test_profile_taps_keep_local_selection_when_offline_or_auto_push_disabled);
    RUN_TEST(test_profile_ownership_migration_preserves_real_executor_trace_and_rolls_forward_committed_journal);
    RUN_TEST(test_actual_http_saves_keep_new_backup_when_old_writer_runs_first);
    RUN_TEST(test_actual_http_saves_keep_new_backup_when_old_writer_runs_last);
    RUN_TEST(test_actual_backup_now_preserves_same_due_profile_snapshot);
    RUN_TEST(test_generated_http_backup_round_trip_on_littlefs);
    RUN_TEST(test_generated_http_backup_round_trip_on_sd);
    RUN_TEST(test_current_http_restore_removes_profile_absent_from_backup);
    RUN_TEST(test_current_http_restore_replaces_disjoint_full_catalog);
    RUN_TEST(test_current_sd_restore_replaces_profile_absent_from_backup);
    RUN_TEST(test_current_http_empty_catalog_restore_rolls_back_after_settings_write_failure);
    RUN_TEST(test_current_http_empty_catalog_interruption_restores_profile_on_reboot);
    RUN_TEST(test_legacy_partial_restore_keeps_unmentioned_profiles);
    RUN_TEST(test_wifi_default_labels_preserve_exact_ssids_and_remain_backupable_after_reboot);
    RUN_TEST(test_current_backup_schema_rejects_unknown_or_invalid_fields_before_any_mutation);
    RUN_TEST(test_backup_builder_rejects_noncanonical_live_current_state_for_http_and_sd);
    RUN_TEST(test_generated_current_backup_is_applicable_and_rebuilds_identically);
    RUN_TEST(test_slot_modifiers_survive_nvs_reload_and_backup_restore);
    RUN_TEST(test_current_backup_obd_rssi_round_trips_the_authoritative_range);
    RUN_TEST(test_littlefs_restore_preserves_matches_clears_changes_and_accepts_explicit_secrets);
    RUN_TEST(test_network_restore_with_unavailable_storage_preserves_credentials);
    RUN_TEST(test_restore_aborts_when_existing_password_snapshot_is_unreadable);
    RUN_TEST(test_restore_stages_unassigned_slot_names_and_rejects_utf8_split_before_mutation);
    RUN_TEST(test_network_restore_stages_boolean_multislot_credentials_and_labels_before_mutation);
    RUN_TEST(test_littlefs_restore_nvs_failure_rolls_back_credentials_and_settings);
    RUN_TEST(test_interrupted_littlefs_restore_after_credentials_recovers);
    RUN_TEST(test_restore_sd_secret_removal_failure_preserves_old_pair);
    RUN_TEST(test_credential_rollback_reports_failed_secret_sidecar_cleanup);
    RUN_TEST(test_fresh_nvs_load_matches_authoritative_constructor_defaults);
    RUN_TEST(test_maintenance_ap_waits_for_checked_settings_and_recovers_owner_credentials);
    RUN_TEST(test_maintenance_ap_preserves_confirmed_first_setup_across_cardless_reboots);
    RUN_TEST(test_maintenance_ap_defers_existing_provisional_flash_until_authoritative_card_is_mounted);
    RUN_TEST(test_maintenance_ap_rejects_corrupt_or_missing_installed_credentials_and_reads_legacy);

    RUN_TEST(test_settings_discovery_quietly_skips_not_found_candidates_without_changing_selection);
    RUN_TEST(test_settings_discovery_quietly_skips_not_found_optional_proxy_name);
    RUN_TEST(test_settings_discovery_quietly_skips_not_found_meta_selector);
    RUN_TEST(test_settings_discovery_reports_transient_namespace_probe_error_and_preserves_value);
    RUN_TEST(test_settings_discovery_reports_persistent_namespace_open_failure);
    RUN_TEST(test_settings_discovery_defers_on_string_probe_error);
    RUN_TEST(test_clearing_absent_wifi_slot_secrets_is_idempotent);
    RUN_TEST(test_configured_wifi_slot_missing_priority_uses_slot_index);
    RUN_TEST(test_absent_auto_push_key_uses_authoritative_default);
    RUN_TEST(test_wifi_client_enabled_setter_updates_enabled_state);
    RUN_TEST(test_legacy_wifi_icon_backup_maps_to_active_wifi_color);
    RUN_TEST(test_password_obfuscation_round_trip_uses_production_encoding);
    RUN_TEST(test_load_migrates_legacy_one_sided_slot_volume_to_no_change);
    RUN_TEST(test_save_load_and_backup_round_trip_current_shape_fields);
    RUN_TEST(test_legacy_wifi_master_backup_field_is_ignored_and_not_reexported);
    RUN_TEST(test_ap_password_restored_from_backup_when_key_present);
    RUN_TEST(test_ap_password_preserved_when_backup_lacks_key);
    RUN_TEST(test_http_backup_omits_all_wifi_credentials);
    RUN_TEST(test_wifi_client_password_restores_from_sd_backup_to_nvs);
    RUN_TEST(test_restore_preserves_sta_password_when_sanitized_backup_ssid_matches);
    RUN_TEST(test_restore_clears_sta_password_when_sanitized_backup_ssid_differs);
    RUN_TEST(test_restore_explicit_password_obf_still_overwrites_stored);
    RUN_TEST(test_persist_detects_nvs_entry_exhaustion_mid_write);
    RUN_TEST(test_failed_field_write_preserves_last_committed_settings);
    RUN_TEST(test_failed_meta_write_preserves_last_committed_settings);
    RUN_TEST(test_failed_meta_open_preserves_last_committed_settings);
    RUN_TEST(test_deferred_restore_reports_failure_when_persist_fails);
    RUN_TEST(test_wifi_sta_slot_sd_secret_retains_multiple_passwords);
    RUN_TEST(test_wifi_sta_slot_sd_secret_upgrade_preserves_legacy_top_level_secret);
    RUN_TEST(test_wifi_sta_slots_restore_without_passwords_clears_stale_secrets);
    RUN_TEST(test_legacy_station_backup_restores_to_slot0);
    RUN_TEST(test_wifi_sta_slots_round_trip_and_primary_alias);
    RUN_TEST(test_wifi_sta_equal_priority_recency_advances_across_successive_boots);
    RUN_TEST(test_wifi_sta_recency_rebases_at_uint32_exhaustion_and_survives_reboot);
    RUN_TEST(test_wifi_sta_recency_persist_failure_rolls_back_ram_and_reboot_state);
    RUN_TEST(test_wifi_client_disabled_flag_survives_reboot_with_saved_slots);
    RUN_TEST(test_legacy_wifi_client_enabled_missing_still_heals_saved_slots);
    RUN_TEST(test_backup_restore_preserves_explicit_wifi_client_disabled_with_saved_slots);
    RUN_TEST(test_backup_restore_heals_missing_wifi_client_enabled_with_saved_slots);
    RUN_TEST(test_legacy_wifi_client_credentials_migrate_to_slot0);
    RUN_TEST(test_apply_backup_document_unifies_restore_field_coverage_and_profile_restore);
    RUN_TEST(test_apply_backup_document_rejects_entire_document_when_any_profile_is_invalid);
    RUN_TEST(test_serialized_backup_payload_matches_builder_and_writes_same_json);
    RUN_TEST(test_oversized_sd_backup_build_and_write_fail_before_clobbering_live_backup);
    RUN_TEST(test_sd_backup_psram_exhaustion_fails_before_clobbering_live_backup);
    RUN_TEST(test_backup_builders_reject_unsafe_persisted_text_without_clobbering_live_backup);
    RUN_TEST(test_device_batch_update_skips_noop_persist_and_saves_once_on_change);
    RUN_TEST(test_proxy_mode_disables_obd_setting);
    RUN_TEST(test_obd_mode_disables_proxy_setting);
    RUN_TEST(test_load_heals_legacy_proxy_obd_conflict_to_obd_mode);
    RUN_TEST(test_backup_restore_heals_legacy_proxy_obd_conflict_to_obd_mode);
    RUN_TEST(test_audio_shared_fields_update_skips_noop_persist_and_saves_once_on_change);
    RUN_TEST(test_display_batch_update_skips_noop_persist_and_saves_once_on_change);
    RUN_TEST(test_immediate_nvs_deferred_backup_mode_survives_reboot_before_backup_writer);
    RUN_TEST(test_normal_load_resumes_pending_backup_intent_without_sd);
    RUN_TEST(test_delayed_service_load_resumes_pending_backup_intent_without_sd);
    RUN_TEST(test_delayed_setter_load_resumes_pending_backup_intent_without_sd);
    RUN_TEST(test_touch_setters_persist_nvs_without_taking_blocking_sd_lock);
    RUN_TEST(test_obd_batch_update_skips_noop_persist_and_defers_one_save_on_change);
    RUN_TEST(test_rename_after_a_separate_slot_edit_preserves_overlays_on_reload);
    RUN_TEST(test_autopush_slot_batch_update_skips_noop_persist_and_saves_once_on_change);
    RUN_TEST(test_autopush_state_batch_update_skips_noop_persist_and_saves_once_on_change);
    RUN_TEST(test_partial_recovery_restores_both_speed_mute_fields);
    RUN_TEST(test_critical_recovery_late_persist_failure_rolls_back_settings_and_credentials);
    RUN_TEST(test_sd_backup_builder_rejects_dangling_profile_assignment);
    RUN_TEST(test_restore_pending_survives_no_sd_save_and_sd_backup_wins_next_boot);
    RUN_TEST(test_voice_fields_round_trip_through_sd_backup_and_restore);
    RUN_TEST(test_gps_fields_round_trip_through_backup_and_restore);
    RUN_TEST(test_gps_fields_partial_recovery);
    RUN_TEST(test_gps_device_batch_update_saves_all_live_fields);
    RUN_TEST(test_display_update_rejects_zero_color_keeps_current);
    RUN_TEST(test_display_update_accepts_nonzero_color);
    RUN_TEST(test_v10_six_color_theme_loads_directly);
    RUN_TEST(test_v11_eight_segment_theme_collapses_to_six);
    RUN_TEST(test_v12_direct_colors_win_over_compatibility_shadow);
    RUN_TEST(test_fresh_install_seeds_six_physical_defaults);
    RUN_TEST(test_v18_backup_eight_segment_theme_collapses_to_six);
    RUN_TEST(test_v19_backup_direct_colors_win_over_compatibility_shadow);
    RUN_TEST(test_profile_delete_reconciliation_clears_all_slots_and_survives_reload);
    RUN_TEST(test_delete_clears_only_dependent_volume_overrides_before_reassignment);
    RUN_TEST(test_healthy_nvs_recovers_referenced_profile_from_primary_backup);
    RUN_TEST(test_healthy_nvs_recovers_referenced_profile_from_previous_backup);
    RUN_TEST(test_setter_first_nvs_recovery_completes_profile_reconciliation_before_mutation);
    RUN_TEST(test_immediate_setter_recovery_preserves_missing_profile_backup);
    RUN_TEST(test_service_first_nvs_recovery_completes_profile_reconciliation_once);
    RUN_TEST(test_delayed_nvs_recovery_retries_unavailable_profile_source_before_mutation);
    RUN_TEST(test_boot_backup_read_failure_preserves_assignment_until_recovery_retry);
    RUN_TEST(test_boot_storage_lock_failure_preserves_assignment_until_recovery_retry);
    RUN_TEST(test_boot_profile_recovery_write_failure_preserves_assignment_until_retry);
    RUN_TEST(test_recovery_retry_allows_reference_cleanup_when_backups_are_conclusively_absent);
    RUN_TEST(test_legacy_migration_waits_for_missing_profile_backup_recovery);
    RUN_TEST(test_enabled_setter_rolls_back_ram_and_reboot_state_on_persist_failure);
    RUN_TEST(test_autopush_activation_rolls_back_ram_and_reboot_state_on_persist_failure);
    RUN_TEST(test_lost_selector_chooses_newest_committed_generation);
    RUN_TEST(test_uncommitted_higher_generation_is_ignored_when_selector_is_lost);
    RUN_TEST(test_selector_cannot_commit_a_higher_uncommitted_generation);
    RUN_TEST(test_first_migration_staging_copy_is_not_committed_by_selector);
    RUN_TEST(test_first_migration_staging_copy_is_not_committed_without_selector);
    RUN_TEST(test_generationless_ab_copy_is_adopted_as_legacy);
    RUN_TEST(test_failed_legacy_adoption_preserves_selection_and_blocks_save_until_retry);
    RUN_TEST(test_legacy_adoption_and_first_save_survive_resets_at_durable_boundaries);
    RUN_TEST(test_failed_legacy_generation_completion_remains_committed_and_allows_save);
    RUN_TEST(test_generation_read_errors_do_not_reclassify_settings_or_promote_staging);
    RUN_TEST(test_failed_commit_generation_write_preserves_last_committed_settings);
    RUN_TEST(test_reused_settings_copy_preserves_commit_authority_at_each_save_boundary);
    RUN_TEST(test_settings_reuse_falls_back_to_clear_when_old_keys_would_survive);
    RUN_TEST(test_settings_reuse_cannot_acknowledge_a_failed_empty_string_write);
    RUN_TEST(test_equal_committed_generations_do_not_make_selector_authoritative);
    RUN_TEST(test_stale_known_selector_is_repaired_to_newest_committed_generation);
    RUN_TEST(test_partial_wifi_password_edit_recovers_after_failed_compensation);
    RUN_TEST(test_partial_wifi_slot_clear_recovers_after_failed_compensation);
    RUN_TEST(test_partial_wifi_password_edit_rolls_back_without_pending_journal);
    RUN_TEST(test_partial_wifi_slot_clear_rolls_back_without_pending_journal);
    RUN_TEST(test_interrupted_wifi_credential_transaction_reboots_to_old_complete_pair);
    RUN_TEST(test_interrupted_same_ssid_password_edit_reboots_to_old_complete_slot);
    RUN_TEST(test_committed_same_ssid_password_edit_reboots_to_new_complete_slot);
    RUN_TEST(test_pending_same_ssid_edit_rolls_back_after_failed_commit_and_later_settings_save);
    RUN_TEST(test_committed_same_ssid_journal_survives_later_settings_save_and_selector_loss);
    RUN_TEST(test_tokenless_wifi_journal_retains_legacy_ssid_recovery);
    RUN_TEST(test_wifi_credential_setter_rejects_unsafe_or_overlong_text_before_mutation);
    RUN_TEST(test_short_wifi_secret_write_preserves_prior_secret_and_reboots_consistently);
    RUN_TEST(test_wifi_secret_presence_uses_bounded_exact_parser_and_distinguishes_unavailable);
    RUN_TEST(test_interrupted_forget_all_reboots_with_every_slot_and_password_restored);
    RUN_TEST(test_wifi_password_snapshot_rejects_present_but_unreadable_string);
    RUN_TEST(test_forget_all_journal_rejects_non_exact_or_unreadable_payload_without_clearing_marker);
    RUN_TEST(test_successful_wifi_forget_survives_failed_sd_backup_and_reboot);
    RUN_TEST(test_successful_wifi_forget_survives_completed_sd_backup_and_reboot);
    RUN_TEST(test_missing_legacy_wifi_keys_still_recover_from_sd_backup);
    RUN_TEST(test_restore_crc_mismatch_rejects_before_any_mutation);
    RUN_TEST(test_only_legacy_merges_can_reference_profiles_outside_the_backup);
    RUN_TEST(test_restore_dangling_assignment_rejects_before_any_mutation);
    RUN_TEST(test_restore_persist_failure_rolls_back_settings_profiles_and_reboot_state);
    RUN_TEST(test_restore_feeds_watchdog_between_mirrored_profile_transactions);
    RUN_TEST(test_priority_http_uses_one_actual_settings_transaction_and_rolls_back_on_failure);
    RUN_TEST(test_priority_http_preserves_live_and_durable_order_when_primary_alias_allocation_fails);
    RUN_TEST(test_device_settings_get_withholds_provisional_timer_until_recovered);
    RUN_TEST(test_proxy_display_label_round_trips_and_keeps_radio_name_independent);
    RUN_TEST(test_device_settings_http_rejects_actual_nvs_failure_and_rolls_back_reboot_state);
    RUN_TEST(test_device_settings_http_preserves_and_explicitly_replaces_password_through_reload);
    RUN_TEST(test_audio_and_quiet_http_reject_actual_nvs_failures_and_roll_back_ram);
    RUN_TEST(test_display_http_rejects_actual_nvs_failure_and_rolls_back_reboot_state);
    RUN_TEST(test_display_backup_literal_keys_retain_static_storage);
    RUN_TEST(test_display_http_persistence_matches_independent_browser_fixture);
    RUN_TEST(test_display_all_fields_cross_http_nvs_backup_and_reset_boundaries);
    RUN_TEST(test_display_missing_black_and_legacy_critical_policies_remain_distinct);
    RUN_TEST(test_gps_http_rejects_actual_nvs_failure_and_skips_live_apply);
    RUN_TEST(test_gps_http_rejects_non_exact_json_before_persistence_and_accepts_valid_body);
    RUN_TEST(test_gps_http_reports_dom_allocation_failure_before_persistence);
    RUN_TEST(test_obd_adapter_name_survives_utf8_byte_limit_reboot_and_backup);
    RUN_TEST(test_legacy_obd_name_retains_complete_characters_and_can_be_backed_up);
    RUN_TEST(test_obd_http_rejects_actual_nvs_failure_and_rolls_back_reboot_state);
    RUN_TEST(test_not_ready_profile_catalog_is_unsafe_for_http_and_first_sd_backup);
    RUN_TEST(test_restore_staging_allocation_failure_precedes_new_transaction_mutation);
    RUN_TEST(test_interrupted_restore_after_credentials_reboots_to_old_settings_and_secret);
    RUN_TEST(test_restore_transaction_journal_is_mirrored_and_cleared_on_recovery);
    RUN_TEST(test_restore_recovery_uses_valid_mirror_when_primary_journal_exceeds_catalog_cap);
    RUN_TEST(test_interrupted_restore_after_profile_write_reboots_to_old_profile);
    RUN_TEST(test_interrupted_restore_with_empty_secondary_converges_without_profile_resurrection);
    RUN_TEST(test_restore_profile_rollback_allocation_failure_retains_journal_and_later_converges);
    RUN_TEST(test_restore_password_remove_failure_rolls_back_on_modeled_reboot);
    RUN_TEST(test_restore_password_write_failure_does_not_create_partial_network);
    RUN_TEST(test_restore_sd_secret_promotion_failure_preserves_old_pair);
    RUN_TEST(test_busy_profile_delete_leaves_profile_and_assignments_durable);
    RUN_TEST(test_profile_delete_double_failure_recovers_old_profile_and_assignments_on_reboot);
    RUN_TEST(test_grandfathered_profile_delete_failure_restores_twelfth_member_on_reboot);
    RUN_TEST(test_profile_tombstone_blocks_ordinary_load_but_same_save_can_resurrect_snapshot);
    RUN_TEST(test_profile_delete_reset_after_journal_converges_to_old_complete_state);
    RUN_TEST(test_profile_delete_reset_after_profile_removal_converges_to_old_complete_state);
    RUN_TEST(test_profile_delete_reset_after_reference_commit_converges_to_new_complete_state);
    RUN_TEST(test_restore_uses_valid_secondary_when_primary_crc_is_corrupt);
    RUN_TEST(test_restore_token_advances_after_meta_loss_and_rolls_back_second_interruption);
    RUN_TEST(test_stale_offline_restore_journal_is_cleanup_only_after_ordinary_save);
    RUN_TEST(test_divergent_pending_restore_mirrors_fail_closed_and_preserve_evidence);
    RUN_TEST(test_divergent_restore_mirrors_use_watermark_to_select_pending_record);
    RUN_TEST(test_oversized_restore_journal_is_rejected_and_preserved);
    RUN_TEST(test_restore_journal_rejects_over_limit_profile_snapshot_before_parsing_entries);
    RUN_TEST(test_committed_unassigned_profile_delete_journal_does_not_overwrite_recreation);
    RUN_TEST(test_committed_profile_delete_journal_does_not_overwrite_reassigned_recreation);
    RUN_TEST(test_profile_delete_uses_valid_secondary_when_primary_crc_is_corrupt);
    RUN_TEST(test_stale_offline_profile_delete_journal_cannot_target_later_recreation);
    RUN_TEST(test_divergent_pending_profile_delete_mirrors_fail_closed_and_preserve_evidence);
    RUN_TEST(test_divergent_profile_delete_mirrors_use_watermark_to_select_pending_record);
    RUN_TEST(test_mutation_gate_blocks_same_name_profile_until_pending_journal_cleanup_succeeds);
    RUN_TEST(test_http_restore_preserves_every_recoverable_password_source_and_slot_move);
    RUN_TEST(test_http_legacy_same_ssid_restore_uses_the_same_password_resolution);
    RUN_TEST(test_http_restore_distinguishes_explicit_open_password_from_absent_offline_password);
    RUN_TEST(test_http_restore_explicit_replacement_empty_and_changed_ssid_take_precedence);
    RUN_TEST(test_http_restore_credential_source_errors_preserve_bytes_then_retry);
    RUN_TEST(test_http_restore_interruption_rolls_back_sd_only_password_before_retry);
    RUN_TEST(test_wifi_healing_late_namespace_faults_leave_disabled_and_retry);
    RUN_TEST(test_wifi_healing_key_probe_failures_preserve_explicit_disabled_and_recover_missing_keys);
    RUN_TEST(test_http_legacy_password_replacement_targets_each_primary_slot_and_preserves_other_slots);
    return UNITY_END();
}
