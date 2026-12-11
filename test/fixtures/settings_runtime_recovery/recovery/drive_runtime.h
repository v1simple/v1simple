#pragma once

#include "test/mocks/storage_manager.h"
#include "src/settings.h"
#include "src/v1_profiles.h"
#include "test/mocks/battery_manager.h"
#include "test/mocks/display.h"
#include "test/mocks/runtime_presentation_source.h"
#include "src/modules/obd/obd_runtime_module.h"
#include "src/modules/obd/obd_settings_sync_module.h"
#include "src/modules/power/power_module.h"
#include "src/modules/touch/touch_ui_module.h"

extern V1ProfileManager profiles;

struct RecoveryGps {
  bool enabled = false;
  uint32_t baud = 0;
  unsigned beginCalls = 0;
  void setEnabled(bool value) { enabled = value; }
  void begin(bool value, uint32_t rate) {
    enabled = value;
    baud = rate;
    ++beginCalls;
  }
};

struct RecoveryObdTransport {};
struct RecoveryObd : ObdRuntimeModule {
  unsigned beginCalls = 0;
  int8_t minRssi = 0;
  void begin(RecoveryObdTransport *, bool enabled, const char *address,
             uint8_t type, int8_t rssi) {
    ++beginCalls;
    minRssi = rssi;
    ObdRuntimeModule::begin(nullptr, enabled, address, type, rssi);
  }
};

struct RecoverySpeed {
  bool obdEnabled = false, gpsEnabled = false;
  void syncEnabledInputs(bool obd, bool gps) {
    obdEnabled = obd;
    gpsEnabled = gps;
  }
};

struct RecoveryAlp {
  bool enabled = false;
  unsigned beginCalls = 0;
  void begin(bool value) {
    enabled = value;
    ++beginCalls;
  }
};

struct RecoveryDisplay : V1Display {
  uint8_t brightness = 0;
  unsigned themes = 0, redraws = 0;
  void updateColorTheme(const DisplayStyleView&) { ++themes; }
  void forceNextRedraw() { ++redraws; }
  void setBrightness(uint8_t value) { brightness = value; }
};

struct RecoveryBle {
  bool proxyEnabled = false;
  String proxyName;
  void setProxyRuntimeEnabled(bool enabled, const char *name) {
    proxyEnabled = enabled;
    proxyName = name;
  }
  void serviceDeferredBondBackup(uint32_t) {}
};

struct RecoveryDevices {
  bool catalogReadable() const { return true; }
  void serviceRecovery(uint32_t) {}
};

class DriveRuntime {
public:
  SettingsManager &settings_;
  RecoveryGps gps_;
  RecoveryObd obd_;
  RecoveryObdTransport obdBle_;
  RecoverySpeed speed_;
  RecoveryAlp alp_;
  RecoveryDisplay display_;
  RecoveryBle ble_;
  struct {
    void requestRecoveredSettingsAdmission() {}
  } connectionCycle_;
  ObdSettingsSyncModule obdSettingsSync_;
  RuntimePresentationSource presentation_{settings_};
  TouchUiModule touchUi_;
  PowerModule power_;
  BatteryManager battery_;
  V1Display powerDisplay_;
  struct {
    void process(uint32_t) {}
  } settingsOperationCoordinator_;
  StorageManager &storage_ = storage;
  V1ProfileManager &profiles_ = profiles;
  RecoveryDevices devices_;
  bool parkedDetectorBoot_ = false;
  uint32_t observedSettingsRecoveryRevision_ = 0;
  bool usbTailBusy_ = false, connectedPersistenceWindowAnchored_ = false;
  uint32_t connectedPersistenceWindowStartedMs_ = 0;
  static constexpr uint32_t kConnectedPersistenceDeferralMs = 10000;

  explicit DriveRuntime(SettingsManager &owner) : settings_(owner) {
    battery_.setOnBattery(true);
    battery_.setBatteryPercent(90);
    power_.begin(&battery_, &powerDisplay_, &settings_, presentation_);
    obdSettingsSync_.begin(&settings_, &obd_);
  }
  bool proxyEnabledForBoot(const V1Settings& settings) const;
  void syncRecoveredSettings();
  void serviceDeferredConnectionAutoPush() {}
  void processPeriodicMaintenance(uint32_t nowMs, bool connected, bool pressure,
                                  bool overloaded, bool drain);
  void logDisplayConfiguration(uint32_t) {}
};
