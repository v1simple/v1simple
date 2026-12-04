#pragma once

#include <cstddef>

inline constexpr const char* kNvsValid = "nvsValid";
inline constexpr const char* kNvsSettingsVer = "settingsVer";
// Monotonic A/B copy generation. settingsGen is part of the staged payload;
// commitGen is the final authority and is written only after that payload is complete.
inline constexpr const char* kNvsSettingsGeneration = "settingsGen";
inline constexpr const char* kNvsCommittedGeneration = "commitGen";
// Set when NVS was detected empty/partial before an SD backup could be
// consulted.  While present, SD backup restore remains authoritative even if
// later boot/shutdown paths persist factory defaults into NVS.
inline constexpr const char* kNvsRestorePending = "restorePend";
inline constexpr const char* kNvsConfirmedLocalAp = "apConfirmed";
inline constexpr const char* kNvsBackupDueRevision = "backupDueRev";
inline constexpr const char* kNvsBackupCompletedRevision = "backupDoneRev";
// Monotonic sequence used to allocate filesystem restore transaction IDs.
inline constexpr const char* kNvsRestoreTransactionSequence = "restoreSeq";
// Durable transaction authority. These positive signed-64 values are copied
// into every complete A/B settings payload and are never cleared by ordinary
// settings saves.
inline constexpr const char* kNvsRestoreCommitWatermark = "restoreMark";
inline constexpr const char* kNvsProfileDeleteTransactionSequence = "deleteSeq";
inline constexpr const char* kNvsProfileDeleteCommitWatermark = "deleteMark";
// Identifies the A/B settings commit belonging to a single-slot credential edit.
// Ordinary saves retain it even as the settings generation advances.
inline constexpr const char* kNvsWifiCredentialCommitGeneration = "wifiCredGen";

inline constexpr const char* kNvsApSsid = "apSSID";
inline constexpr const char* kNvsApPassword = "apPassword";
inline constexpr const char* kNvsWifiClientEnabled = "wifiClientEn";
// Legacy single-SSID key; readable for migration into wifiStaSlot0.
inline constexpr const char* kNvsWifiClientSsid = "wifiClSSID";
inline constexpr size_t kNvsWifiStaSlotCount = 4;
inline constexpr const char* kNvsWifiStaSlotSsid[kNvsWifiStaSlotCount] = {"sta0Ssid", "sta1Ssid", "sta2Ssid",
                                                                          "sta3Ssid"};
inline constexpr const char* kNvsWifiStaSlotLabel[kNvsWifiStaSlotCount] = {"sta0Label", "sta1Label", "sta2Label",
                                                                           "sta3Label"};
inline constexpr const char* kNvsWifiStaSlotPriority[kNvsWifiStaSlotCount] = {"sta0Prio", "sta1Prio", "sta2Prio",
                                                                              "sta3Prio"};
// These key names are retained for installed-data compatibility. Their uint32
// payload is a logical connection-order token, not seconds, so equal-priority
// recency remains meaningful after reboot and millis() wrap.
inline constexpr const char* kNvsWifiStaSlotLastConnected[kNvsWifiStaSlotCount] = {"sta0Last", "sta1Last", "sta2Last",
                                                                                   "sta3Last"};

inline constexpr const char* kNvsProxyBle = "proxyBLE";
inline constexpr const char* kNvsProxyName = "proxyName";
inline constexpr const char* kNvsProxyDisplayLabel = "proxyDispLabel";

inline constexpr const char* kNvsBrightness = "brightness";

inline constexpr const char* kNvsColorBogey = "colorBogey";
inline constexpr const char* kNvsColorFreq = "colorFreq";
inline constexpr const char* kNvsColorArrowFront = "colorArrF";
inline constexpr const char* kNvsColorArrowSide = "colorArrS";
inline constexpr const char* kNvsColorArrowRear = "colorArrR";

inline constexpr const char* kNvsColorBandLaser = "colorBandL";
inline constexpr const char* kNvsColorBandKa = "colorBandKa";
inline constexpr const char* kNvsColorBandK = "colorBandK";
inline constexpr const char* kNvsColorBandX = "colorBandX";
inline constexpr const char* kNvsColorBandPhoto = "colorBandP";

inline constexpr const char* kNvsColorWifiConnected = "colorWiFiC";
inline constexpr const char* kNvsColorBleConnected = "colorBleC";
inline constexpr const char* kNvsColorBleDisconnected = "colorBleD";

// Authoritative six physical-segment colours (index 0 = weakest).
inline constexpr const char* kNvsLegacyColorBar1 = "colorBar1";
inline constexpr const char* kNvsLegacyColorBar2 = "colorBar2";
inline constexpr const char* kNvsLegacyColorBar3 = "colorBar3";
inline constexpr const char* kNvsLegacyColorBar4 = "colorBar4";
inline constexpr const char* kNvsLegacyColorBar5 = "colorBar5";
inline constexpr const char* kNvsLegacyColorBar6 = "colorBar6";

// v11 eight-segment colours, retained as a migration/downgrade shadow.
inline constexpr const char* kNvsColorBarSeg1 = "colorBarS1";
inline constexpr const char* kNvsColorBarSeg2 = "colorBarS2";
inline constexpr const char* kNvsColorBarSeg3 = "colorBarS3";
inline constexpr const char* kNvsColorBarSeg4 = "colorBarS4";
inline constexpr const char* kNvsColorBarSeg5 = "colorBarS5";
inline constexpr const char* kNvsColorBarSeg6 = "colorBarS6";
inline constexpr const char* kNvsColorBarSeg7 = "colorBarS7";
inline constexpr const char* kNvsColorBarSeg8 = "colorBarS8";

inline constexpr const char* kNvsColorMuted = "colorMuted";
inline constexpr const char* kNvsColorPersisted = "colorPersist";
inline constexpr const char* kNvsColorVolumeMain = "colorVolMain";
inline constexpr const char* kNvsColorVolumeMute = "colorVolMute";
inline constexpr const char* kNvsColorRssiV1 = "colorRssiV1";
inline constexpr const char* kNvsColorRssiProxy = "colorRssiPrx";
inline constexpr const char* kNvsColorObd = "colorObd";
inline constexpr const char* kNvsColorAlpConn = "colorAlpCon";
inline constexpr const char* kNvsColorAlpDli = "colorAlpDli";
inline constexpr const char* kNvsColorAlpLid = "colorAlpLid";
inline constexpr const char* kNvsColorAlpAlert = "colorAlpAlt";

inline constexpr const char* kNvsFreqBandColor = "freqBandCol";
inline constexpr const char* kNvsHideWifi = "hideWifi";
inline constexpr const char* kNvsHideProfile = "hideProfile";
inline constexpr const char* kNvsHideBattery = "hideBatt";
inline constexpr const char* kNvsBatteryPercent = "battPct";
inline constexpr const char* kNvsHideBle = "hideBle";
inline constexpr const char* kNvsHideVolume = "hideVol";
inline constexpr const char* kNvsHideRssi = "hideRssi";

inline constexpr const char* kNvsVoiceAlertsLegacy = "voiceAlerts"; // migration key only
inline constexpr const char* kNvsVoiceMode = "voiceMode";
inline constexpr const char* kNvsVoiceDirection = "voiceDir";
inline constexpr const char* kNvsVoiceBogeys = "voiceBogeys";
inline constexpr const char* kNvsMuteVoiceAtVol0 = "muteVoiceVol0";
inline constexpr const char* kNvsVoiceVolume = "voiceVol";

inline constexpr const char* kNvsSecondaryAlerts = "secAlerts";
inline constexpr const char* kNvsSecondaryLaser = "secLaser";
inline constexpr const char* kNvsSecondaryKa = "secKa";
inline constexpr const char* kNvsSecondaryK = "secK";
inline constexpr const char* kNvsSecondaryX = "secX";

inline constexpr const char* kNvsVolFadeEnabled = "volFadeEn";
inline constexpr const char* kNvsVolFadeSeconds = "volFadeSec";
inline constexpr const char* kNvsVolFadeVolume = "volFadeVol";

inline constexpr const char* kNvsSpeedMuteEnabled = "spdMuteEn";
inline constexpr const char* kNvsSpeedMuteThreshold = "spdMuteThr";
inline constexpr const char* kNvsSpeedMuteHysteresis = "spdMuteHys";
inline constexpr const char* kNvsSpeedMuteVolume = "spdMuteVol";
inline constexpr const char* kNvsSpeedMuteVoice = "spdMuteVce";

inline constexpr const char* kNvsStealthEnabled = "stealthEn";

inline constexpr const char* kNvsAutoPush = "autoPush";
inline constexpr const char* kNvsAutoPushProfileSchema = "apProfSchema";
inline constexpr const char* kNvsActiveSlot = "activeSlot";

inline constexpr const char* kNvsSlot0Name = "slot0name";
inline constexpr const char* kNvsSlot1Name = "slot1name";
inline constexpr const char* kNvsSlot2Name = "slot2name";

inline constexpr const char* kNvsSlot0Color = "slot0color";
inline constexpr const char* kNvsSlot1Color = "slot1color";
inline constexpr const char* kNvsSlot2Color = "slot2color";

inline constexpr const char* kNvsSlot0Volume = "slot0vol";
inline constexpr const char* kNvsSlot1Volume = "slot1vol";
inline constexpr const char* kNvsSlot2Volume = "slot2vol";

inline constexpr const char* kNvsSlot0MuteVolume = "slot0mute";
inline constexpr const char* kNvsSlot1MuteVolume = "slot1mute";
inline constexpr const char* kNvsSlot2MuteVolume = "slot2mute";

inline constexpr const char* kNvsSlot0DarkMode = "slot0dark";
inline constexpr const char* kNvsSlot1DarkMode = "slot1dark";
inline constexpr const char* kNvsSlot2DarkMode = "slot2dark";
inline constexpr const char* kNvsSlot0VolumeOverride = "s0volovr";
inline constexpr const char* kNvsSlot1VolumeOverride = "s1volovr";
inline constexpr const char* kNvsSlot2VolumeOverride = "s2volovr";
inline constexpr const char* kNvsSlot0DarkModeOverride = "s0darkovr";
inline constexpr const char* kNvsSlot1DarkModeOverride = "s1darkovr";
inline constexpr const char* kNvsSlot2DarkModeOverride = "s2darkovr";

inline constexpr const char* kNvsSlot0MuteToZero = "slot0mz";
inline constexpr const char* kNvsSlot1MuteToZero = "slot1mz";
inline constexpr const char* kNvsSlot2MuteToZero = "slot2mz";

inline constexpr const char* kNvsSlot0Persistence = "slot0persist";
inline constexpr const char* kNvsSlot1Persistence = "slot1persist";
inline constexpr const char* kNvsSlot2Persistence = "slot2persist";

inline constexpr const char* kNvsSlot0PriorityArrow = "slot0prio";
inline constexpr const char* kNvsSlot1PriorityArrow = "slot1prio";
inline constexpr const char* kNvsSlot2PriorityArrow = "slot2prio";

inline constexpr const char* kNvsSlot0Profile = "slot0prof";
inline constexpr const char* kNvsSlot0Mode = "slot0mode";
inline constexpr const char* kNvsSlot1Profile = "slot1prof";
inline constexpr const char* kNvsSlot1Mode = "slot1mode";
inline constexpr const char* kNvsSlot2Profile = "slot2prof";
inline constexpr const char* kNvsSlot2Mode = "slot2mode";

inline constexpr const char* kNvsLastV1Address = "lastV1Addr";
inline constexpr const char* kNvsAutoPowerOff = "autoPwrOff";
inline constexpr const char* kNvsApTimeout = "apTimeout";

inline constexpr const char* kNvsObdEnabled = "obdEn";
inline constexpr const char* kNvsObdAddress = "obdAddr";
inline constexpr const char* kNvsObdName = "obdName";
inline constexpr const char* kNvsObdAddressType = "obdAddrT";
inline constexpr const char* kNvsObdMinRssi = "obdMinRssi";
inline constexpr const char* kNvsCycleObdScanWindow = "cycObdWin";
inline constexpr const char* kNvsCycleObdRetryInt = "cycObdRet";
inline constexpr const char* kNvsCycleProxyOpenWindow = "cycPrxWin";
inline constexpr const char* kNvsCycleV1SettleQuiet = "cycV1Quiet";
inline constexpr const char* kNvsCycleV1SettleFallback = "cycV1Fall";
inline constexpr const char* kNvsCycleTeardownAckTimeout = "cycTdAck";

inline constexpr const char* kNvsAlpEnabled = "alpEn";
// ALP display persistence is independent of the V1 alert window. The default
// of zero removes the visual tail as soon as the ALP session closes.
inline constexpr const char* kNvsAlpPersistSec = "alpPersist";
inline constexpr const char* kNvsAlpNoV1Laser = "alpNoV1Laser";

inline constexpr const char* kNvsMaintenanceBootReq = "maintBoot";
inline constexpr const char* kNvsGpsEnabled = "gpsEnabled";
inline constexpr const char* kNvsGpsBaud = "gpsBaud";
inline constexpr const char* kSettingsWifiClientNamespace = "v1wificlient";
// Legacy single-password key; readable for migration into wifiStaSlot0.
inline constexpr const char* kNvsWifiPassword = "password";
inline constexpr const char* kNvsWifiStaSlotPassword[kNvsWifiStaSlotCount] = {"sta0Pass", "sta1Pass", "sta2Pass",
                                                                              "sta3Pass"};
// In-progress cross-namespace WiFi credential transaction. txnReady is
// written last and removed first; boot recovery uses the selected A/B SSID to
// reapply the matching old/new password and SD recovery secret.
inline constexpr const char* kNvsWifiTxnReady = "txnReady";
inline constexpr const char* kNvsWifiTxnSlot = "txnSlot";
inline constexpr const char* kNvsWifiTxnOldSsid = "txnOldSsid";
inline constexpr const char* kNvsWifiTxnOldPass = "txnOldPass";
inline constexpr const char* kNvsWifiTxnNewSsid = "txnNewSsid";
inline constexpr const char* kNvsWifiTxnNewPass = "txnNewPass";
inline constexpr const char* kNvsWifiTxnMode = "txnMode";
inline constexpr const char* kNvsWifiTxnData = "txnData";
inline constexpr const char* kNvsWifiTxnSettingsGeneration = "txnGen";
inline constexpr const char* kNvsWifiTxnUnknownPasswords = "txnUnknown";
inline constexpr const char* kNvsMetaActive = "active";
// Namespace: v1runtime. This single-key store preserves the last confirmed V1
// connection only while filesystem-backed V1DeviceStore is unavailable.
inline constexpr const char* kSettingsV1RuntimeNamespace = "v1runtime";
inline constexpr const char* kNvsLastConnectedV1Address = "lastV1Conn";
// Cross-store V1 deletion intent. The ready marker is written last and removed
// first so an interrupted delete can never be mistaken for an unstarted one.
inline constexpr const char* kNvsV1DeleteReady = "delReady";
inline constexpr const char* kNvsV1DeleteAddress = "delAddr";
inline constexpr const char* kNvsV1DeleteToken = "delToken";
inline constexpr const char* kNvsV1DeletePhase = "delPhase";
inline constexpr const char* kNvsBootId = "bootId";
inline constexpr const char* kNvsAbortedBoot = "abortedBoot";
inline constexpr const char* kNvsLastCleanBoot = "lastCleanBoot";
inline constexpr const char* kNvsCleanShutdn =
    "cleanShutdn"; // Retired boolean used only to disarm an older firmware rollback.
