#pragma once
#ifndef SETTINGS_H
#define SETTINGS_H

// Keep the production values, defaults and update types. Only the manager's
// persistence and hardware dependencies are simulated here.
#include "../../src/settings_types.h"
#include <algorithm>
#include <optional>

// Settings manager stub
class SettingsManager {
public:
    uint32_t displayConfigurationRevision() const { return 0; }

    V1Settings settings;
    int saveCalls = 0;
    int saveDeferredBackupCalls = 0;
    int requestDeferredPersistCalls = 0;
    bool obdPersistSuccess = true;
    bool setActiveSlotSuccess = true;
    int setActiveSlotCalls = 0;
    
    void load() {}
    void save() { ++saveCalls; }
    void updateBrightness(uint8_t brightness) { settings.brightness = brightness; }
    void updateVoiceVolume(uint8_t volume) { settings.voiceVolume = volume; }
    uint8_t localSliderBrightness() const { return settings.brightness; }
    uint8_t localSliderVoiceVolume() const { return settings.voiceVolume; }
    bool saveLocalSliderAdjustments(std::optional<uint8_t> brightness, std::optional<uint8_t> voiceVolume,
                                    bool deferPersistence) {
        if (brightness) settings.brightness = *brightness;
        if (voiceVolume) settings.voiceVolume = *voiceVolume;
        if (!deferPersistence) return saveDeferredBackup();
        requestDeferredPersist();
        return false;
    }
    bool saveDeferredBackup() { ++saveDeferredBackupCalls; return true; }
    void requestDeferredPersist() { ++requestDeferredPersistCalls; }
    void serviceDeferredPersist(uint32_t) {}
    bool deferredPersistPending() const { return false; }
    bool deferredPersistRetryScheduled() const { return false; }
    uint32_t deferredPersistNextAttemptAtMs() const { return 0; }
    bool deferredBackupPending() const { return false; }
    bool deferredBackupRetryScheduled() const { return false; }
    uint32_t deferredBackupNextAttemptAtMs() const { return 0; }
    bool resolveStorageTransactionsForMutation() { return true; }
    void setLastV1Address(const char*) {}
    SettingsPersistResult setActiveSlot(int slot, SettingsPersistMode persistMode = SettingsPersistMode::Immediate) {
        ++setActiveSlotCalls;
        slot = std::clamp(slot, 0, 2);
        if (settings.activeSlot == slot) return {true, false, false};
        if (!setActiveSlotSuccess) return {false, true, false};
        settings.activeSlot = slot;
        return persistChange(persistMode);
    }
    const AutoPushSlot& getSlot(int slot) const { return settings.autoPushSlotView(slot).config; }
    uint8_t getSlotVolume(int slot) const { return settings.autoPushSlotView(slot).volume; }
    uint8_t getSlotMuteVolume(int slot) const { return settings.autoPushSlotView(slot).muteVolume; }
    bool getSlotDarkMode(int slot) const { return settings.autoPushSlotView(slot).darkMode; }
    bool getSlotVolumeOverride(int slot) const { return settings.autoPushSlotView(slot).volumeOverride; }
    bool getSlotDarkModeOverride(int slot) const { return settings.autoPushSlotView(slot).darkModeOverride; }
    bool getSlotMuteToZero(int slot) const { return settings.autoPushSlotView(slot).muteToZero; }
    bool getSlotPriorityArrowOnly(int slot) const { return settings.autoPushSlotView(slot).priorityArrow; }
    uint8_t getSlotAlertPersistSec(int slot) const { return settings.autoPushSlotView(slot).alertPersist; }
    uint8_t getAlpAlertPersistSec() const { return settings.alpAlertPersistSec; }

    const V1Settings& get() const { return settings; }
    V1Settings& mutableSettings() { return settings; }
    SettingsPersistResult applyObdSettingsUpdate(const ObdSettingsUpdate& update,
                                                 SettingsPersistMode persistMode = SettingsPersistMode::Immediate) {
        const V1Settings before = settings;
        bool changed = false;
        if (update.resetSavedNameOnAddressChange &&
            update.hasSavedAddress &&
            settings.obdSavedAddress != update.savedAddress && settings.obdSavedName.length() != 0 &&
            !update.hasSavedName) {
            settings.obdSavedName = "";
            changed = true;
        }
        if (update.hasEnabled && settings.obdEnabled != update.enabled) {
            settings.obdEnabled = update.enabled;
            changed = true;
        }
        if (update.hasEnabled && update.enabled && settings.proxyBLE) {
            settings.proxyBLE = false;
            changed = true;
        }
        if (update.hasMinRssi && settings.obdMinRssi != update.minRssi) {
            settings.obdMinRssi = update.minRssi;
            changed = true;
        }
        if (update.hasObdScanWindowMs && settings.obdScanWindowMs != update.obdScanWindowMs) {
            settings.obdScanWindowMs = update.obdScanWindowMs;
            changed = true;
        }
        if (update.hasObdRetryIntervalMs && settings.obdRetryIntervalMs != update.obdRetryIntervalMs) {
            settings.obdRetryIntervalMs = update.obdRetryIntervalMs;
            changed = true;
        }
        if (update.hasProxyOpenWindowMs && settings.proxyOpenWindowMs != update.proxyOpenWindowMs) {
            settings.proxyOpenWindowMs = update.proxyOpenWindowMs;
            changed = true;
        }
        if (update.hasV1SettleQuietMs && settings.v1SettleQuietMs != update.v1SettleQuietMs) {
            settings.v1SettleQuietMs = update.v1SettleQuietMs;
            changed = true;
        }
        if (update.hasV1SettleFallbackMs &&
            settings.v1SettleFallbackMs != update.v1SettleFallbackMs) {
            settings.v1SettleFallbackMs = update.v1SettleFallbackMs;
            changed = true;
        }
        if (update.hasCycleTeardownAckTimeoutMs &&
            settings.cycleTeardownAckTimeoutMs != update.cycleTeardownAckTimeoutMs) {
            settings.cycleTeardownAckTimeoutMs = update.cycleTeardownAckTimeoutMs;
            changed = true;
        }
        if (update.hasSavedAddress && settings.obdSavedAddress != update.savedAddress) {
            settings.obdSavedAddress = update.savedAddress;
            changed = true;
        }
        if (update.hasSavedName && settings.obdSavedName != update.savedName) {
            settings.obdSavedName = update.savedName;
            changed = true;
        }
        if (update.hasSavedAddrType && settings.obdSavedAddrType != update.savedAddrType) {
            settings.obdSavedAddrType = update.savedAddrType;
            changed = true;
        }
        if (changed && !obdPersistSuccess) {
            settings = before;
            return SettingsPersistResult{false, true, false};
        }
        if (!changed) return {true, false, false};
        return persistChange(persistMode);
    }
    SettingsPersistResult setStealthEnabled(bool enabled,
                                            SettingsPersistMode persistMode = SettingsPersistMode::Immediate) {
        if (settings.stealthEnabled == enabled) return {true, false, false};
        settings.stealthEnabled = enabled;
        return persistChange(persistMode);
    }

private:
    SettingsPersistResult persistChange(SettingsPersistMode persistMode) {
        if (persistMode == SettingsPersistMode::Deferred) {
            ++requestDeferredPersistCalls;
        } else if (persistMode == SettingsPersistMode::ImmediateNvsDeferredBackup) {
            ++saveDeferredBackupCalls;
        } else {
            ++saveCalls;
        }
        return {true, true, persistMode == SettingsPersistMode::ImmediateNvsDeferredBackup};
    }
};

#endif // SETTINGS_H
