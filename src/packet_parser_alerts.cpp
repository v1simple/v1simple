#include "packet_parser.h"
#ifndef UNIT_TEST
#include <esp_timer.h>
#endif
#include "v1_firmware_compat.h"
#include <algorithm>

namespace {
uint16_t combineMSBLSB(uint8_t msb, uint8_t lsb) {
    return (static_cast<uint16_t>(msb) << 8) | lsb;
}

// Freshness guards prevent old partial rows from being reused as "complete" data.
static constexpr uint32_t kAlertAssemblyTimeoutMs = 1800;

} // namespace

void PacketParser::resetAlertAssembly() {
    clearAlertCache();
}

void PacketParser::markAlertStreamDiscontinuous() {
    // With no table-generation field on respAlertData, retained rows cannot be
    // distinguished from rows after a known transport loss. Preserve the last
    // complete table, discard only the partial candidate, and wait for the
    // protocol's table-start row before assembling again.
    clearAlertCache();
    alertResyncRequired_ = true;
    alertTableObserved_ = false;
}

void PacketParser::resetAlertState() {
    ++alertLifetime_;
    ++manualMuteLifetime_;
    manualMuteTargetIngress_ = 0;
    lastRenderableAlert_ = AlertData{};
    clearedAlert_.alert = AlertData{};
    ++clearedAlert_.revision;
    // InfDisplayData is session-scoped too. Do not let a laser snapshot from
    // the closed link become live again before the new session sends data.
    displayRadarActive_ = false;
    displayState_.activeBands = BAND_NONE;
    displayState_.arrows = DIR_NONE;
    displayState_.signalBars = 0;
    displayState_.flashBits = 0;
    displayState_.bandFlashBits = 0;
    publishedAlertIngress_ = 0;
    alertIndexMode_ = AlertIndexMode::Unknown;
    alertResyncRequired_ = false;
    resetAlertStateAt(static_cast<uint32_t>(millis()));
    alertTableObserved_ = false;
}

void PacketParser::retainAlertPresentation(uint32_t nowMs) {
    AlertData priority;
    const bool hasDetails = hasCurrentAlertDetails();
    if (hasDetails && getRenderablePriorityAlert(priority)) {
        lastRenderableAlert_ = priority;
    } else if (displayRadarActive_) {
        // Invalidate the former identity even if this display and the
        // following clear reach the renderer in the same queue drain.
        if (lastRenderableAlert_.isValid || clearedAlert_.alert.isValid) {
            lastRenderableAlert_ = AlertData{};
            clearedAlert_.alert = AlertData{};
            ++clearedAlert_.revision;
        }
    } else if (!hasDetails && lastRenderableAlert_.isValid) {
        clearedAlert_.alert = lastRenderableAlert_;
        clearedAlert_.clearedAtMs = nowMs;
        ++clearedAlert_.revision;
        lastRenderableAlert_ = AlertData{};
    }
}

void PacketParser::resetV1Version() {
    displayState_.v1FirmwareVersion = 0;
    displayState_.hasV1Version = false;
    displayState_.displayActive = false;
    displayState_.hasDisplayActive = false;
    displayState_.logicMuted = false;
    displayState_.hasLogicMuted = false;
    displayState_.autoMuted = false;
    displayState_.hasAutoMuted = false;
    displayState_.doubleTapActive = false;
    displayState_.hasDoubleTapActive = false;
}

void PacketParser::resetVolumeState() {
    displayState_.mainVolume = 0;
    displayState_.muteVolume = 0;
    displayState_.savedMainVolume = 0;
    displayState_.savedMuteVolume = 0;
    displayState_.hasVolumeData = false;
    displayState_.hasSavedVolume = false;
    currentVolumeObservation_ = V1CurrentVolumeObservation{};
    allVolumeObservation_ = V1AllVolumeObservation{};
    displayVolumeObservation_ = V1DisplayVolumeObservation{};
}

void PacketParser::resetModeAndDisplayState() {
    // Mute observations and their confirmation history belong to this link.
    // A new alert must not inherit suppression before fresh display data arrives.
    displayState_.muted = false;
    displayState_.softMuted = false;
    displayMuteConfirmCount_ = 0;
    displayState_.modeChar = 0;
    displayState_.hasMode = false;
    displayState_.displayOn = true;
    displayState_.hasDisplayOn = false;
    displayState_.timeSliceHoldoff = true;
    displayState_.displayActive = false;
    displayState_.hasDisplayActive = false;
    displayState_.logicMuted = false;
    displayState_.hasLogicMuted = false;
    displayState_.autoMuted = false;
    displayState_.hasAutoMuted = false;
    displayState_.doubleTapActive = false;
    displayState_.hasDoubleTapActive = false;
    displayOnObservation_ = V1DisplayOnObservation{};
    modeObservation_ = V1ModeObservation{};
    bluetoothIndicatorObservation_ = V1BluetoothIndicatorObservation{};
    resetSweepCaptureState();
}

void PacketParser::resetSweepCaptureState() {
    resetSweepSectionsObservation();
    resetSweepMaxObservation();
    resetSweepDefinitionsObservation();
    resetSweepWriteResultObservation();
}

void PacketParser::resetAlertStateAt(uint32_t nowMs, uint32_t ingress) {
    const bool hadPublishedAlerts = alertCount_ > 0;
    // A split clear can finish after newer short rows. Retire only rows
    // up to its first fragment. A session reset has no ingress and retires all.
    positiveAlertObserved_ = false;
    if (!ingress) {
        clearAlertCache();
    } else {
        for (size_t i = 0; i < RAW_ALERT_INDEX_SLOTS; ++i) {
            if (!alertChunkPresent_[i]) continue;
            if (!alertChunkIngress_[i] || static_cast<int32_t>(alertChunkIngress_[i] - ingress) <= 0) {
                alertChunkPresent_[i] = false;
                continue;
            }
            const uint32_t timestamp = alertChunkRxMs_[i];
            if (!positiveAlertObserved_ || static_cast<int32_t>(timestamp - lastPositiveAlertAtMs_) > 0) {
                lastPositiveAlertAtMs_ = timestamp;
                positiveAlertObserved_ = true;
            }
            auto& first = alertTableFirstSeenMs_[alertChunkCountTag_[i]];
            if (static_cast<int32_t>(first - nowMs) < 0 || static_cast<int32_t>(timestamp - first) < 0) {
                first = timestamp;
            }
        }
    }
    clearPublishedAlerts();
    if (hadPublishedAlerts) {
        notifyAlertTableObserver(nowMs);
    }
}

bool PacketParser::alertTableOlderThanFreshness(uint32_t nowMs, uint32_t maxAgeMs) const {
    // BLE timestamps preserve ingress age, including time waiting in the queue.
    // A publication also stays expired when the 32-bit receipt clock wraps.
    return static_cast<uint32_t>(nowMs - alertTableObservedAtMs_) > maxAgeMs ||
           static_cast<uint64_t>(esp_timer_get_time() / 1000) - alertTablePublishedUptimeMs_ > maxAgeMs;
}

void PacketParser::recordAlertTableReceipt(uint32_t nowMs) {
    alertTableObserved_ = true;
    alertTableObservedAtMs_ = nowMs;
    alertTablePublishedUptimeMs_ = static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

void PacketParser::notifyAlertTableObserver(uint32_t nowMs) {
    ++alertTableRevision_;
    recordAlertTableReceipt(nowMs);
    if (alertTableObserver_) {
        alertTableObserver_(alerts_.data(), alertCount_, displayState_.v1PriorityIndex, nowMs,
                            alertTableObserverContext_);
    }
}

void PacketParser::clearPublishedAlerts() {
    radarTableContradicted_ = false;
    alerts_.fill(AlertData{});
    alertCount_ = 0;
    displayState_.priorityArrow = DIR_NONE;
    displayState_.v1PriorityIndex = 0;
    displayState_.hasJunkAlert = false;
    displayState_.hasPhotoAlert = false;
    displayState_.hasKuAlert = false;
}

bool PacketParser::displayExcludesPriorityBand() const {
    if (!displayRadarActive_ || !alertCount_) return false;
    const Band rowBand = alerts_[displayState_.v1PriorityIndex].band;
    // Ku shares the K lamp. Multiple lit lamps, rear vs front and signal
    // strength cannot identify a particular emitter or prove a row obsolete.
    const Band physicalBand = rowBand == BAND_KU ? BAND_K : rowBand;
    return !(displayState_.activeBands & physicalBand);
}

bool PacketParser::radarDisplayFollowsTable(uint32_t tableMs, uint32_t tableIngress) const {
    if (!displayRadarActive_) return false;
    // A split table belongs to its first fragment. The latest display
    // observation carries the same receipt as its lamps, even within one ms.
    const uint32_t displayIngress = displayOnObservation_.ingressSequence;
    if (displayIngress && tableIngress) return static_cast<int32_t>(displayIngress - tableIngress) > 0;
    return static_cast<int32_t>(radarDisplayAtMs_ - tableMs) > 0;
}

void PacketParser::observeRadarDisplay(uint32_t nowMs) {
    displayRadarActive_ = displayState_.systemStatus && !hasDisplayLaserAlert() &&
                          (displayState_.activeBands & (BAND_KA | BAND_K | BAND_X));
    if (!displayRadarActive_) return;
    radarDisplayAtMs_ = nowMs;
    if (static_cast<int32_t>(nowMs - alertTableObservedAtMs_) >= 0 && displayExcludesPriorityBand())
        radarTableContradicted_ = true;
}

void PacketParser::retireStoppedAllBogeysAlerts(const uint8_t* payload, uint32_t nowMs) {
    // StopAlertData itself says nothing about an encounter. Only the verified
    // unsuppressed All-Bogeys resting display can retire an old radar table.
    // Logic/Euro modes, unknown firmware, blink-off and dark displays remain
    // unqualified; they can hide live detections.
    if (alertCount_ == 0 || !displayState_.hasV1Version ||
        !V1FirmwareCompat::capabilities(displayState_.v1FirmwareVersion).logicMuted ||
        payload[0] != 0x77 || payload[1] != 0x77 || payload[2] != 0 ||
        payload[3] != 0 || payload[4] != 0 ||
        (payload[5] & 0x9D) != 0x0C || // scanning, display on, no soft mute/Euro/displayActive
        (payload[6] & 0x1E) != 0x04) { // mode 1, neither logic nor Auto Mute
        return;
    }
    // Receipt time, not dequeue time, owns both freshness and persistence.
    // A transport gap can invalidate table freshness while the rows are young.
    // Recent partial rows also contradict idle, even without a publication.
    if (static_cast<int32_t>(nowMs - alertTableObservedAtMs_) <= static_cast<int32_t>(kAlertRowFreshnessMs) ||
        (positiveAlertObserved_ &&
         static_cast<int32_t>(nowMs - lastPositiveAlertAtMs_) <= static_cast<int32_t>(kAlertRowFreshnessMs))) {
        return;
    }
    clearPublishedAlerts();
    notifyAlertTableObserver(nowMs);
    // Preserve partial assembly: this display packet is not a count-zero row.
}

void PacketParser::clearAlertCache() {
    alertChunkPresent_.fill(false);
    alertChunkCountTag_.fill(0);
    alertChunkRxMs_.fill(0);
    alertTableFirstSeenMs_.fill(0);
}

void PacketParser::clearAlertCacheForCount(uint8_t count) {
    if (count == 0 || count > MAX_ALERTS) {
        return;
    }
    for (size_t i = 0; i < RAW_ALERT_INDEX_SLOTS; ++i) {
        if (alertChunkPresent_[i] && alertChunkCountTag_[i] == count) {
            alertChunkPresent_[i] = false;
            alertChunkCountTag_[i] = 0;
            alertChunkRxMs_[i] = 0;
        }
    }
    alertTableFirstSeenMs_[count] = 0;
}

Band PacketParser::decodeBand(uint8_t bandArrow) const {
    // The band value lives in the low 5 bits of the bandArrow byte and is a
    // raw integer (not a bitmask of multiple bands). Recognised values:
    // 0x01=Laser, 0x02=Ka, 0x04=K, 0x08=X, 0x10=Ku. Combined or unknown
    // values are invalid; do not coerce them through bit-test precedence.
    switch (bandArrow & 0x1F) {
    case 0x01: return BAND_LASER;
    case 0x02: return BAND_KA;
    case 0x04: return BAND_K;
    case 0x08: return BAND_X;
    case 0x10: return BAND_KU;
    default: return BAND_NONE;
    }
}

Direction PacketParser::decodeDirection(uint8_t bandArrow) const {
    switch (bandArrow & 0xE0) {
    case 0x20: return DIR_FRONT;
    case 0x40: return DIR_SIDE;
    case 0x80: return DIR_REAR;
    default: return DIR_NONE;
    }
}

uint8_t PacketParser::mapStrengthToBars(Band band, uint8_t raw) const {
    // Per-alert front/rear RSSI maps to VR bars 0..8; the card renderer alone
    // projects to six cells. Primary bars use InfDisplayData, not this path.
    auto vrBars = [band, raw]() -> uint8_t {
        switch (band) {
        case BAND_LASER:
            // VR returns 8 bars for any laser alert, including Invalid.
            return 8;
        case BAND_KA:
            if (raw >= 0xBA)
                return 8;
            if (raw >= 0xB3)
                return 7;
            if (raw >= 0xAC)
                return 6;
            if (raw >= 0xA5)
                return 5;
            if (raw >= 0x9E)
                return 4;
            if (raw >= 0x97)
                return 3;
            if (raw >= 0x90)
                return 2;
            if (raw >= 0x01)
                return 1;
            return 0;
        case BAND_X:
            if (raw >= 0xD0)
                return 8;
            if (raw >= 0xC5)
                return 7;
            if (raw >= 0xBD)
                return 6;
            if (raw >= 0xB4)
                return 5;
            if (raw >= 0xAA)
                return 4;
            if (raw >= 0xA0)
                return 3;
            if (raw >= 0x96)
                return 2;
            if (raw >= 0x01)
                return 1;
            return 0;
        case BAND_K:
        case BAND_KU:
            // VR uses the K-band RSSI scale for K, Ku and Photo.
            if (raw >= 0xC2)
                return 8;
            if (raw >= 0xB8)
                return 7;
            if (raw >= 0xAE)
                return 6;
            if (raw >= 0xA4)
                return 5;
            if (raw >= 0x9A)
                return 4;
            if (raw >= 0x90)
                return 3;
            if (raw >= 0x88)
                return 2;
            if (raw >= 0x01)
                return 1;
            return 0;
        default:
            return 0;
        }
    }();

    return vrBars;
}

bool PacketParser::parseAlertData(const uint8_t* payload, size_t length, uint32_t nowMs, uint32_t ingress) {
    if (!payload || length < 1) {
        return false;
    }

    // A split B4E0 frame can finish after a later B2CE publication. Its
    // first chunk owns its order, even within one millisecond. Equal stamps
    // are allowed because one short notification can contain several frames.
    if (ingress && publishedAlertIngress_ && static_cast<int32_t>(ingress - publishedAlertIngress_) < 0) {
        return true;
    }

    // Byte0: high nibble = alert index, low nibble = alert count.
    // VR-style streams can be seen as one-based (1..count) or zero-based
    // (0..count-1). Keep rows by raw index and publish when either complete set
    // is present to avoid mode-locking on partial tables.
    uint8_t alertIndex = (payload[0] >> 4) & 0x0F;
    uint8_t receivedAlertCount = payload[0] & 0x0F;
    if (receivedAlertCount == 0) {
        // The empty alert publication owns this arrow clear too. Apply it
        // before advancing the revision observed by downstream consumers.
        // Laser is not present in the radar-only table, so keep its
        // InfDisplayData direction while clearing the radar rows.
        if (radarDisplayFollowsTable(nowMs, ingress)) {
            // The clear ends the earlier touch episode. Keep the newer lamp
            // and its arrows, including a tap first acquired after this clear.
            if (!ingress || !manualMuteTargetIngress_ ||
                static_cast<int32_t>(ingress - manualMuteTargetIngress_) >= 0) {
                ++manualMuteLifetime_;
                manualMuteTargetIngress_ = displayOnObservation_.ingressSequence;
            }
        } else {
            if (!hasDisplayLaserAlert()) displayState_.arrows = DIR_NONE;
            displayRadarActive_ = false;
        }
        publishedAlertIngress_ = ingress;
        resetAlertStateAt(nowMs, ingress);
        recordAlertTableReceipt(nowMs);
        alertResyncRequired_ = false;
        // InfDisplayData owns signalBars and debounced muted state. Clearing
        // either here would race display packets and flicker on count-zero rows.
        return true;
    }

    // Each alert row is 7-8 bytes in V1G2 captures; require at least 7.
    if (length < 7) {
        return false;
    }

    if (receivedAlertCount > MAX_ALERTS) {
        // Invalid table size - drop and wait for next valid row.
        return false;
    }

    // A held long frame can be consumed after a newer short frame. Compare
    // age at the newest retained receipt time without renewing either row.
    uint32_t freshnessNowMs = nowMs;
    for (size_t i = 0; i < RAW_ALERT_INDEX_SLOTS; ++i) {
        if (alertChunkPresent_[i] && static_cast<int32_t>(alertChunkRxMs_[i] - freshnessNowMs) > 0) {
            freshnessNowMs = alertChunkRxMs_[i];
        }
    }

    // Drop stale cached rows so a missing row from a prior cycle cannot be
    // reused to fake a "complete" table later.
    for (size_t i = 0; i < RAW_ALERT_INDEX_SLOTS; ++i) {
        if (!alertChunkPresent_[i]) {
            continue;
        }
        if ((freshnessNowMs - alertChunkRxMs_[i]) > kAlertRowFreshnessMs) {
            const uint8_t staleCount = alertChunkCountTag_[i];
            alertChunkPresent_[i] = false;
            alertChunkCountTag_[i] = 0;
            alertChunkRxMs_[i] = 0;
            if (staleCount > 0 && staleCount <= MAX_ALERTS) {
                bool anyRowsForCount = false;
                for (size_t j = 0; j < RAW_ALERT_INDEX_SLOTS; ++j) {
                    if (alertChunkPresent_[j] && alertChunkCountTag_[j] == staleCount) {
                        anyRowsForCount = true;
                        break;
                    }
                }
                if (!anyRowsForCount) {
                    alertTableFirstSeenMs_[staleCount] = 0;
                }
            }
        }
    }

    // Accept complete zero- or one-based tables without locking on a partial
    // first row. The zero-based compatibility path is covered by
    // test_alert_stream_zero_based_index_is_supported and
    // test_alert_stream_ambiguous_first_row_does_not_lock_wrong_mode.
    const bool indexValidOneBased = (alertIndex >= 1 && alertIndex <= receivedAlertCount);
    const bool indexValidZeroBased = (alertIndex < receivedAlertCount);
    if (!indexValidOneBased && !indexValidZeroBased) {
        return true;
    }

    if (!positiveAlertObserved_ || static_cast<int32_t>(nowMs - lastPositiveAlertAtMs_) > 0) {
        positiveAlertObserved_ = true;
        lastPositiveAlertAtMs_ = nowMs;
    }

    if (alertResyncRequired_) {
        // ESP 3.016 and the vendor libraries use one-based tables. Retain the
        // zero-based compatibility path only after a complete zero-based table
        // has established that mode for this detector session.
        const uint8_t expectedStart = (alertIndexMode_ == AlertIndexMode::ZeroBased) ? 0 : 1;
        if (alertIndex != expectedStart) {
            return true;
        }
        alertResyncRequired_ = false;
    }
    const size_t rawSlot = static_cast<size_t>(alertIndex);
    // Counts share raw slots. An older frame with a different count must
    // not evict a newer row from a table still being assembled.
    if (alertChunkPresent_[rawSlot] &&
        (static_cast<int32_t>(nowMs - alertChunkRxMs_[rawSlot]) < 0 ||
         (ingress && alertChunkIngress_[rawSlot] && static_cast<int32_t>(ingress - alertChunkIngress_[rawSlot]) < 0))) {
        return true; // A delayed row must not replace a newer copy of the same row.
    }

    bool hadRowsForCount = false;
    for (size_t i = 0; i < RAW_ALERT_INDEX_SLOTS; ++i) {
        if (alertChunkPresent_[i] && alertChunkCountTag_[i] == receivedAlertCount) {
            hadRowsForCount = true;
            break;
        }
    }

    alertChunkPresent_[rawSlot] = true;
    alertChunkCountTag_[rawSlot] = receivedAlertCount;
    alertChunkRxMs_[rawSlot] = nowMs;
    alertChunkIngress_[rawSlot] = ingress;
    // Row presence owns the anchor. Zero is a valid receipt time at rollover.
    if (!hadRowsForCount) {
        alertTableFirstSeenMs_[receivedAlertCount] = nowMs;
    }
    std::array<uint8_t, 8>& chunk = alertChunks_[rawSlot];
    chunk.fill(0);
    size_t copyLen = std::min<size_t>(8, length);
    for (size_t i = 0; i < copyLen; ++i) {
        chunk[i] = payload[i];
    }

    auto countRowsForMode = [&](bool zeroBased) -> size_t {
        size_t rows = 0;
        for (uint8_t logicalIdx = 0; logicalIdx < receivedAlertCount; ++logicalIdx) {
            const size_t expectedRawIndex =
                zeroBased ? static_cast<size_t>(logicalIdx) : static_cast<size_t>(logicalIdx + 1);
            if (expectedRawIndex >= RAW_ALERT_INDEX_SLOTS) {
                continue;
            }
            if (alertChunkPresent_[expectedRawIndex] && alertChunkCountTag_[expectedRawIndex] == receivedAlertCount &&
                (freshnessNowMs - alertChunkRxMs_[expectedRawIndex]) <= kAlertRowFreshnessMs) {
                ++rows;
            }
        }
        return rows;
    };

    const size_t rowsZeroBased = countRowsForMode(true);
    const size_t rowsOneBased = countRowsForMode(false);
    const bool completeZeroBased = (rowsZeroBased == receivedAlertCount);
    const bool completeOneBased = (rowsOneBased == receivedAlertCount);

    // Refreshing rows cannot extend the assembly window. Check the deadline
    // even when this packet supplies the last missing row.
    if (freshnessNowMs - alertTableFirstSeenMs_[receivedAlertCount] > kAlertAssemblyTimeoutMs) {
        clearAlertCacheForCount(receivedAlertCount);
        return true;
    }
    if (!completeZeroBased && !completeOneBased) {
        return true;
    }

    AlertIndexMode decodeMode = completeZeroBased ? AlertIndexMode::ZeroBased : AlertIndexMode::OneBased;

    std::array<AlertData, MAX_ALERTS> nextAlerts{};
    size_t nextAlertCount = 0;
    bool anyJunk = false;
    bool anyPhoto = false;
    bool anyKu = false;
    uint32_t tableTimestampMs = nowMs;
    uint32_t tableIngress = ingress;

    // Validate and decode the complete candidate before publishing.
    for (size_t i = 0; i < receivedAlertCount && i < MAX_ALERTS; ++i) {
        const size_t expectedRawIndex = (decodeMode == AlertIndexMode::ZeroBased) ? i : (i + 1);
        const bool rowFresh = (expectedRawIndex < RAW_ALERT_INDEX_SLOTS) && alertChunkPresent_[expectedRawIndex] &&
                              alertChunkCountTag_[expectedRawIndex] == receivedAlertCount &&
                              ((freshnessNowMs - alertChunkRxMs_[expectedRawIndex]) <= kAlertRowFreshnessMs);
        if (!rowFresh) {
            return true;
        }
        if (static_cast<int32_t>(alertChunkRxMs_[expectedRawIndex] - tableTimestampMs) > 0) {
            tableTimestampMs = alertChunkRxMs_[expectedRawIndex];
        }

        const uint32_t rowIngress = alertChunkIngress_[expectedRawIndex];
        if (rowIngress && (!tableIngress || static_cast<int32_t>(rowIngress - tableIngress) > 0)) {
            tableIngress = rowIngress;
        }

        const auto& a = alertChunks_[expectedRawIndex];
        uint8_t bandArrow = a[5]; // band + arrow bits (low-5 contains raw band encoding)
        uint8_t aux0 = a[6];      // aux0: bit7=priority, bit6=junk, low nibble=photo type
        const uint8_t rawBandBits = static_cast<uint8_t>(bandArrow & 0x1F);
        const bool isKu = (rawBandBits == 0x10);

        Band band = decodeBand(bandArrow);
        Direction dir = decodeDirection(bandArrow);
        bool isPriority = (aux0 & 0x80) != 0; // (aux0 & 128) != 0
        // Match official Android/iOS library behavior:
        // junk flag is valid on V1 4.1032+, photo type on 4.1037+.
        const bool junkSupported = !displayState_.hasV1Version || (displayState_.v1FirmwareVersion >= 41032);
        const bool photoSupported = !displayState_.hasV1Version || (displayState_.v1FirmwareVersion >= 41037);
        bool isJunk = junkSupported && ((aux0 & 0x40) != 0);
        uint8_t photoType = photoSupported ? static_cast<uint8_t>(aux0 & 0x0F) : 0;

        if (nextAlertCount < MAX_ALERTS) {
            AlertData& alert = nextAlerts[nextAlertCount++];
            alert.band = band;
            alert.direction = dir;
            alert.v1Index = static_cast<uint8_t>(expectedRawIndex);
            alert.frontRawStrength = a[3];
            alert.rearRawStrength = a[4];
            alert.isPriority = isPriority;
            alert.isJunk = isJunk;
            alert.photoType = photoType;
            alert.rawBandBits = rawBandBits;
            alert.isKu = isKu;

            // Bytes 3 and 4 are raw RSSI values for front/rear antennas.
            alert.frontStrength = mapStrengthToBars(band, a[3]);
            alert.rearStrength = mapStrengthToBars(band, a[4]);

            alert.frequency = (band == BAND_LASER) ? 0 : combineMSBLSB(a[1], a[2]); // MHz
            alert.isValid = true;

            anyJunk |= isJunk;
            anyPhoto |= (photoType != 0);
            anyKu |= (band == BAND_KU);
        }
    }

    alerts_ = nextAlerts;
    alertCount_ = nextAlertCount;
    alertIndexMode_ = decodeMode;

    if (alertCount_ > 0) {
        // Priority resolution order:
        // 1) Per-row aux0 bit7 (matches AndroidESPLibrary2 AlertData::isPriority())
        // 2) First usable alert
        // 3) Entry 0 as last-resort safety fallback
        auto isUsableAlert = [this](int idx) -> bool {
            if (idx < 0 || idx >= static_cast<int>(alertCount_))
                return false;
            const AlertData& a = alerts_[static_cast<size_t>(idx)];
            if (!a.isValid || a.band == BAND_NONE)
                return false;
            if (a.band != BAND_LASER && a.frequency == 0)
                return false;
            return true;
        };

        int priorityFromRowFlag = -1;
        for (size_t i = 0; i < alertCount_; ++i) {
            if (alerts_[i].isPriority) {
                priorityFromRowFlag = static_cast<int>(i);
                break;
            }
        }
        int priorityIdx = priorityFromRowFlag;
        if (!isUsableAlert(priorityIdx)) {
            priorityIdx = -1;
            for (size_t i = 0; i < alertCount_; ++i) {
                if (isUsableAlert(static_cast<int>(i))) {
                    priorityIdx = static_cast<int>(i);
                    break;
                }
            }
        }
        if (priorityIdx < 0) {
            priorityIdx = 0;
        }

        displayState_.v1PriorityIndex = priorityIdx;
        displayState_.priorityArrow = alerts_[priorityIdx].direction;
    }

    // Keep mute authoritative from display packets (InfDisplayData/Aux0 soft mute).
    displayState_.hasJunkAlert = anyJunk;
    displayState_.hasPhotoAlert = anyPhoto;
    // Preserve table-wide Ku presence as metadata. Presentation identity is
    // still owned by the selected priority row; a secondary Ku must not
    // relabel the shared physical K cell. Cleared above on count=0 tables.
    displayState_.hasKuAlert = anyKu;

    // New detail can lead the next display packet. A long table assembled
    // after a newer conflicting display still carries its original receipt time.
    radarTableContradicted_ = displayExcludesPriorityBand() &&
                              radarDisplayFollowsTable(tableTimestampMs, tableIngress);
    publishedAlertIngress_ = tableIngress;
    notifyAlertTableObserver(tableTimestampMs);

    // A complete table supersedes every earlier partial candidate, including
    // other counts. Otherwise a later count change can combine a new row with
    // an obsolete row from before this publication.
    clearAlertCache();
    return true;
}

AlertData PacketParser::getPriorityAlert() const {
    if (hasDisplayLaserAlert()) {
        // Laser is absent from the radar-only Alert Table. Carry its live
        // source values from InfDisplayData without inventing row RSSI.
        AlertData laser;
        laser.band = BAND_LASER;
        laser.direction = displayState_.arrows;
        laser.isValid = true;
        laser.isPriority = true;
        return laser;
    }

    if (alertCount_ == 0) {
        return AlertData();
    }

    // displayState_.v1PriorityIndex is resolved in parseAlertData():
    // alert-row aux0 bit7 first, then safety fallbacks.
    uint8_t idx = displayState_.v1PriorityIndex;
    if (idx < alertCount_) {
        return alerts_[idx];
    }
    return alerts_[0]; // Fallback
}

bool PacketParser::getRenderablePriorityAlert(AlertData& out) const {
    out = AlertData();

    auto isRenderable = [](const AlertData& a) -> bool {
        if (!a.isValid || a.band == BAND_NONE) {
            return false;
        }
        return (a.band == BAND_LASER) || (a.frequency != 0);
    };

    const AlertData priority = getPriorityAlert();
    if (isRenderable(priority)) {
        out = priority;
        return true;
    }

    for (size_t i = 0; i < alertCount_; ++i) {
        if (isRenderable(alerts_[i])) {
            out = alerts_[i];
            return true;
        }
    }

    return false;
}
