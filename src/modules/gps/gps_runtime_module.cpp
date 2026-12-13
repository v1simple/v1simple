#include "gps_runtime_module.h"
#include "../speed/speed_validity.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace {
// strtof and strtod also accept hexadecimal and exponent notation. Keep
// decimal precision flexible, but don't let an exponent underflow to a stop.
bool isNmeaDecimal(const char* text) {
    return text && *text && text[std::strspn(text, "+-0123456789.")] == '\0';
}

bool elapsedExceeded(uint32_t nowMs, uint32_t startMs, uint32_t thresholdMs) {
    return static_cast<uint32_t>(nowMs - startMs) > thresholdMs;
}

} // namespace

void GpsRuntimeModule::begin(bool enabled, uint32_t baud) {
    baud_ = (baud == 9600 || baud == 38400 || baud == 115200) ? baud : GPS_BAUD;
    setEnabled(enabled);
}

void GpsRuntimeModule::setBaud(uint32_t baud) {
    baud_ = (baud == 9600 || baud == 38400 || baud == 115200) ? baud : GPS_BAUD;
}

void GpsRuntimeModule::setEnabled(bool enabled) {
    if (enabled_ == enabled) {
        return;
    }

    enabled_ = enabled;
    enableTransitions_++;
#if !defined(UNIT_TEST)
    if (!enabled) {
        if (parserActive_) {
            Serial1.end();
        }
        // EN is not driven; the module stays powered via its internal pull-up.
    } else {
        // EN not driven — module defaults ON via internal pull-up
        // Allow at least 150 ms of 8N1 input between Drive service calls.
        // Keep the smaller allocation at the default baud.
        size_t rxBufferBytes = 256;
        if (baud_ == 38400) rxBufferBytes = 1024;
        if (baud_ == 115200) rxBufferBytes = 2048;
        Serial1.setRxBufferSize(rxBufferBytes);
        Serial1.begin(baud_, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
    }
#endif

    resetRuntimeState();
    if (enabled_) {
        detectionStartMs_ = millis();
        parserActive_ = true;
    }
}

void GpsRuntimeModule::resetRuntimeState() {
    sampleValid_ = false;
    speedMph_ = 0.0f;
    satellites_ = 0;
    hdop_ = NAN;
    sampleTsMs_ = 0;
    moduleDetected_ = false;
    detectionTimedOut_ = false;
    parserActive_ = false;
    rmcFix_ = false;
    ggaFix_ = false;
    detectionStartMs_ = 0;
    rmcFixTsMs_ = 0;
    lastQualityTsMs_ = 0;
    lastQualityTimestampValid_ = false;
    qualityExpired_ = true;
    lastStableFixTsMs_ = 0;
    lastStableFixTimestampValid_ = false;
    lastSentenceTsMs_ = 0;
    lastSentenceTimestampValid_ = false;
    hardwareSamples_ = 0;
    bytesRead_ = 0;
    sentencesSeen_ = 0;
    sentencesParsed_ = 0;
    parseFailures_ = 0;
    checksumFailures_ = 0;
    sentencesUnknown_ = 0;
    bufferOverruns_ = 0;
    stableSatellites_ = 0;
    // firstFixMs_ and firstFixRecorded_ intentionally survive enable/disable:
    // this telemetry records the first stable fix over the module object's lifetime.
    sentenceActive_ = false;
    sentenceLen_ = 0;
    sentenceBuf_[0] = '\0';
}

void GpsRuntimeModule::invalidateSpeedSample() {
    sampleValid_ = false;
    speedMph_ = 0.0f;
    sampleTsMs_ = 0;
}

void GpsRuntimeModule::updateDetectionTimeout(uint32_t nowMs) {
    // Enabled state guarantees a start timestamp; zero is valid at rollover.
    if (!enabled_ || moduleDetected_ || detectionTimedOut_) {
        return;
    }
    if (!elapsedExceeded(nowMs, detectionStartMs_, DETECTION_TIMEOUT_MS)) {
        return;
    }

    detectionTimedOut_ = true;
    parserActive_ = false;
    rmcFix_ = false;
    ggaFix_ = false;
    satellites_ = 0;
    hdop_ = NAN;
    rmcFixTsMs_ = 0;
    invalidateSpeedSample();
    updateStableFixState(nowMs);

#if !defined(UNIT_TEST)
    Serial1.end();
    // EN not driven — module stays powered via internal pull-up (GPS_EN_PIN = -1)
#endif
}

uint32_t GpsRuntimeModule::positionFixAgeMs(uint32_t nowMs) const {
    const uint32_t rmcAge = rmcFix_ ? nowMs - rmcFixTsMs_ : UINT32_MAX;
    const uint32_t ggaAge = ggaFix_ ? nowMs - lastQualityTsMs_ : UINT32_MAX;
    const uint32_t age = std::min(rmcAge, ggaAge);
    return age <= FIX_STALE_MS ? age : UINT32_MAX;
}

void GpsRuntimeModule::updateFixStaleness(uint32_t nowMs) {
    // Expire each source even while the other continues reporting positions.
    const bool hadFix = rmcFix_ || ggaFix_;
    if (rmcFix_ && elapsedExceeded(nowMs, rmcFixTsMs_, FIX_STALE_MS)) rmcFix_ = false;
    if (ggaFix_ && elapsedExceeded(nowMs, lastQualityTsMs_, FIX_STALE_MS)) ggaFix_ = false;
    if (hadFix && !rmcFix_ && !ggaFix_) {
        satellites_ = 0;
        hdop_ = NAN;
        invalidateSpeedSample();
    }
}

void GpsRuntimeModule::updateStableFixState(uint32_t nowMs) {
    const uint32_t tsMs = nowMs;
    if (positionFixAgeMs(nowMs) != UINT32_MAX) {
        lastStableFixTsMs_ = tsMs;
        lastStableFixTimestampValid_ = true;
        if (!firstFixRecorded_) {
            firstFixMs_ = tsMs; // Latch first ever stable fix time
            firstFixRecorded_ = true;
        }
        if (!hasRecentQuality(tsMs)) {
            stableSatellites_ = 0;
            return;
        }
        const uint8_t targetSatellites = satellites_;
        if (stableSatellites_ == 0) {
            stableSatellites_ = targetSatellites;
        } else if (targetSatellites > stableSatellites_ + 1) {
            stableSatellites_ = static_cast<uint8_t>(stableSatellites_ + 1);
        } else if (stableSatellites_ > targetSatellites + 1) {
            stableSatellites_ = static_cast<uint8_t>(stableSatellites_ - 1);
        } else {
            stableSatellites_ = targetSatellites;
        }
        return;
    }

    if (lastStableFixTimestampValid_ &&
        static_cast<uint32_t>(tsMs - lastStableFixTsMs_) <= STABLE_FIX_HOLD_MS) {
        return;
    }
    lastStableFixTimestampValid_ = false;
    stableSatellites_ = 0;
}

bool GpsRuntimeModule::hasRecentQuality(uint32_t nowMs) const {
    return lastQualityTimestampValid_ && !qualityExpired_ &&
           !elapsedExceeded(nowMs, lastQualityTsMs_, QUALITY_MAX_AGE_MS);
}

bool GpsRuntimeModule::stableHasFixAt(uint32_t nowMs) const {
    if (positionFixAgeMs(nowMs) != UINT32_MAX) {
        return true;
    }
    if (!lastStableFixTimestampValid_) {
        return false;
    }
    return static_cast<uint32_t>(nowMs - lastStableFixTsMs_) <= STABLE_FIX_HOLD_MS;
}

void GpsRuntimeModule::update(uint32_t nowMs) {
    if (!enabled_) {
        return;
    }

#if !defined(UNIT_TEST)
    if (parserActive_) {
        // Age a split sentence from its first byte. A late newline must not
        // renew stale speed or quality, even after a full clock cycle.
        if (sentenceActive_ && elapsedExceeded(nowMs, sentenceStartMs_, SAMPLE_MAX_AGE_MS)) {
            sentenceActive_ = false;
            parseFailures_++;
        }
        uint16_t processed = 0;
        while (processed < MAX_BYTES_PER_UPDATE && Serial1.available() > 0) {
            const int raw = Serial1.read();
            if (raw < 0) {
                break;
            }
            ingestByte(static_cast<char>(raw), nowMs);
            processed++;
        }
    }
#endif

    updateDetectionTimeout(nowMs);
    updateFixStaleness(nowMs);
    if (!rmcFix_ && !ggaFix_ && lastStableFixTimestampValid_) updateStableFixState(nowMs);
    // Position-only GGA traffic can keep the fix alive without a new speed.
    // Latch expiry before a full millis() cycle can make the old sample fresh.
    if (sampleValid_ && elapsedExceeded(nowMs, sampleTsMs_, SAMPLE_MAX_AGE_MS)) {
        invalidateSpeedSample();
    }
    // Latch expiry so a missing GGA cannot become fresh again after a full
    // millis() cycle while RMC continues to refresh the position and speed.
    if (lastQualityTimestampValid_ && elapsedExceeded(nowMs, lastQualityTsMs_, QUALITY_MAX_AGE_MS)) {
        qualityExpired_ = true;
    }
}

void GpsRuntimeModule::ingestByte(char c, uint32_t nowMs) {
    bytesRead_++;

    if (c == '$') {
        sentenceActive_ = true;
        sentenceStartMs_ = nowMs;
        sentenceLen_ = 0;
        sentenceBuf_[sentenceLen_++] = c;
        return;
    }

    if (!sentenceActive_) {
        return;
    }

    if (c == '\r') {
        return;
    }
    if (c == '\n') {
        sentenceBuf_[sentenceLen_] = '\0';
        if (sentenceLen_ > 0) {
            (void)processSentence(sentenceBuf_, sentenceStartMs_);
        }
        sentenceActive_ = false;
        sentenceLen_ = 0;
        return;
    }

    if (sentenceLen_ >= (NMEA_LINE_MAX - 1)) {
        sentenceActive_ = false;
        sentenceLen_ = 0;
        bufferOverruns_++;
        return;
    }

    sentenceBuf_[sentenceLen_++] = c;
}

bool GpsRuntimeModule::processSentence(char* sentence, uint32_t nowMs) {
    if (!sentence || sentence[0] != '$') {
        parseFailures_++;
        return false;
    }

    sentencesSeen_++;
    lastSentenceTsMs_ = nowMs;
    lastSentenceTimestampValid_ = true;

    char* star = std::strchr(sentence, '*');
    if (!star || star <= (sentence + 1) || star[1] == '\0' || star[2] == '\0') {
        parseFailures_++;
        return false;
    }

    uint8_t expectedChecksum = 0;
    if (!parseChecksum(star + 1, expectedChecksum)) {
        parseFailures_++;
        return false;
    }

    uint8_t computedChecksum = 0;
    for (const char* p = sentence + 1; p < star; ++p) {
        computedChecksum ^= static_cast<uint8_t>(*p);
    }
    if (computedChecksum != expectedChecksum) {
        checksumFailures_++;
        parseFailures_++;
        return false;
    }

    moduleDetected_ = true;
    detectionTimedOut_ = false;

    *star = '\0';
    char* fields[20] = {};
    const size_t fieldCount = splitCsv(sentence + 1, fields, 20);
    if (fieldCount == 0 || !fields[0]) {
        parseFailures_++;
        return false;
    }

    bool ok = true;
    bool knownType = true;
    if (sentenceTypeEquals(fields[0], "RMC")) {
        ok = parseRmc(fields, fieldCount, nowMs);
    } else if (sentenceTypeEquals(fields[0], "GGA")) {
        ok = parseGga(fields, fieldCount, nowMs);
    } else {
        knownType = false;
    }

    if (!knownType) {
        sentencesUnknown_++;
        return true;
    }
    if (ok) {
        sentencesParsed_++;
    } else {
        parseFailures_++;
    }
    return ok;
}

bool GpsRuntimeModule::parseGga(char* fields[], size_t fieldCount, uint32_t nowMs) {
    if (!fields || fieldCount < 8) {
        return false;
    }

    uint32_t fixQuality = 0;
    if (fields[6] && fields[6][0] != '\0' && !parseUIntStrict(fields[6], fixQuality)) {
        return false;
    }

    uint32_t satelliteCount = 0;
    if (fields[7] && fields[7][0] != '\0' && !parseUIntStrict(fields[7], satelliteCount)) {
        return false;
    }
    const uint8_t parsedSatellites = static_cast<uint8_t>(std::min<uint32_t>(satelliteCount, 99));
    const bool ggaFix = (fixQuality > 0) && (parsedSatellites > 0);

    if (ggaFix) {
        if (!fields[2] || fields[2][0] == '\0' || !fields[3] || fields[3][0] == '\0' || !fields[4] ||
            fields[4][0] == '\0' || !fields[5] || fields[5][0] == '\0') {
            return false;
        }
        if (!validateNmeaCoordinate(fields[2], fields[3], true) ||
            !validateNmeaCoordinate(fields[4], fields[5], false)) {
            return false;
        }
    }

    float parsedHdop = NAN;
    if (fieldCount > 8 && fields[8] && fields[8][0] != '\0') {
        if (!parseFloatStrict(fields[8], parsedHdop) || parsedHdop < 0.0f) {
            return false;
        }
    }
    satellites_ = parsedSatellites;
    hdop_ = std::isfinite(parsedHdop) ? parsedHdop : NAN;
    lastQualityTsMs_ = nowMs;
    lastQualityTimestampValid_ = true;
    qualityExpired_ = false;

    ggaFix_ = ggaFix;
    if (positionFixAgeMs(nowMs) == UINT32_MAX) invalidateSpeedSample();
    updateStableFixState(nowMs);

    return true;
}

bool GpsRuntimeModule::parseRmc(char* fields[], size_t fieldCount, uint32_t nowMs) {
    if (!fields || fieldCount < 8 || !fields[2]) {
        return false;
    }

    const char status = fields[2][0];
    if (status != 'A' && status != 'a') {
        rmcFix_ = false;
        // GGA can retain position quality, but only a valid RMC supplies speed.
        invalidateSpeedSample();
        updateStableFixState(nowMs);
        return true;
    }

    if (fields[2][1] != '\0') {
        return false;
    }
    if (!fields[3] || fields[3][0] == '\0' || !fields[4] || fields[4][0] == '\0' || !fields[5] ||
        fields[5][0] == '\0' || !fields[6] || fields[6][0] == '\0') {
        return false;
    }

    if (!validateNmeaCoordinate(fields[3], fields[4], true) ||
        !validateNmeaCoordinate(fields[5], fields[6], false)) {
        return false;
    }

    float speedKnots = 0.0f;
    const bool hasSpeed = fields[7] && fields[7][0] != '\0';
    if (hasSpeed) {
        if (!parseFloatStrict(fields[7], speedKnots)) {
            invalidateSpeedSample();
            return false;
        }
    }

    const float speedMph = speedKnots * KNOTS_TO_MPH;
    if (!SpeedValidity::isValidMph(speedMph)) {
        invalidateSpeedSample();
        return false;
    }

    rmcFix_ = true;
    if (hasSpeed) {
        sampleValid_ = true;
        speedMph_ = speedMph;
        sampleTsMs_ = nowMs;
        hardwareSamples_++;
    } else {
        // A valid position without speed cannot authorize low-speed muting.
        invalidateSpeedSample();
    }
    rmcFixTsMs_ = nowMs;
    updateStableFixState(nowMs);

    return true;
}

bool GpsRuntimeModule::validateNmeaCoordinate(const char* coordText, const char* hemisphereText, bool isLatitude) {
    if (!isNmeaDecimal(coordText) || !hemisphereText || !hemisphereText[0] || hemisphereText[1]) {
        return false;
    }

    // Latitude is ddmm and longitude dddmm before the optional fraction.
    if (std::strspn(coordText, "0123456789") != (isLatitude ? 4u : 5u)) return false;
    const char hemi = hemisphereText[0];
    if (isLatitude) {
        if (hemi != 'N' && hemi != 'n' && hemi != 'S' && hemi != 's') {
            return false;
        }
    } else {
        if (hemi != 'E' && hemi != 'e' && hemi != 'W' && hemi != 'w') {
            return false;
        }
    }

    char* end = nullptr;
    const double raw = std::strtod(coordText, &end);
    if (end == coordText || *end != '\0' || !std::isfinite(raw) || raw < 0.0) {
        return false;
    }

    const double degreesPart = std::floor(raw / 100.0);
    const double minutesPart = raw - (degreesPart * 100.0);
    if (!std::isfinite(degreesPart) || !std::isfinite(minutesPart)) {
        return false;
    }
    if (minutesPart < 0.0 || minutesPart >= 60.0) {
        return false;
    }

    const double decimalDegrees = degreesPart + (minutesPart / 60.0);
    const double maxDegrees = isLatitude ? 90.0 : 180.0;
    if (decimalDegrees > maxDegrees) {
        return false;
    }

    return true;
}

bool GpsRuntimeModule::parseFloatStrict(const char* text, float& out) {
    if (!isNmeaDecimal(text)) {
        return false;
    }

    char* end = nullptr;
    const float parsed = std::strtof(text, &end);
    if (end == text || *end != '\0' || !std::isfinite(parsed)) {
        return false;
    }
    out = parsed;
    return true;
}

bool GpsRuntimeModule::parseUIntStrict(const char* text, uint32_t& out) {
    if (!text || text[0] == '\0') {
        return false;
    }

    uint32_t parsed = 0;
    for (const char* cursor = text; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9') {
            return false;
        }
        const uint32_t digit = static_cast<uint32_t>(*cursor - '0');
        if (parsed > (UINT32_MAX - digit) / 10U) {
            return false;
        }
        parsed = (parsed * 10U) + digit;
    }
    out = parsed;
    return true;
}

bool GpsRuntimeModule::parseChecksum(const char* checksumText, uint8_t& out) {
    if (!checksumText || checksumText[0] == '\0' || checksumText[1] == '\0' || checksumText[2] != '\0') {
        return false;
    }

    auto nibble = [](char c, uint8_t& value) -> bool {
        if (c >= '0' && c <= '9') {
            value = static_cast<uint8_t>(c - '0');
            return true;
        }
        if (c >= 'A' && c <= 'F') {
            value = static_cast<uint8_t>(10 + (c - 'A'));
            return true;
        }
        if (c >= 'a' && c <= 'f') {
            value = static_cast<uint8_t>(10 + (c - 'a'));
            return true;
        }
        return false;
    };

    uint8_t high = 0;
    uint8_t low = 0;
    if (!nibble(checksumText[0], high) || !nibble(checksumText[1], low)) {
        return false;
    }
    out = static_cast<uint8_t>((high << 4) | low);
    return true;
}

size_t GpsRuntimeModule::splitCsv(char* payload, char* fields[], size_t maxFields) {
    if (!payload || !fields || maxFields == 0) {
        return 0;
    }

    size_t count = 0;
    fields[count++] = payload;

    for (char* p = payload; *p != '\0' && count < maxFields; ++p) {
        if (*p == ',') {
            *p = '\0';
            fields[count++] = p + 1;
        }
    }

    return count;
}

bool GpsRuntimeModule::sentenceTypeEquals(const char* type, const char* suffix) {
    if (!type || !suffix) {
        return false;
    }

    const size_t typeLen = std::strlen(type);
    const size_t suffixLen = std::strlen(suffix);
    if (typeLen < suffixLen) {
        return false;
    }
    return std::strcmp(type + (typeLen - suffixLen), suffix) == 0;
}

void GpsRuntimeModule::setScaffoldSample(float speedMph, bool hasFix, uint8_t satellites, float hdop,
                                         uint32_t timestampMs) {
    if (!enabled_) {
        return;
    }
    if (!SpeedValidity::isValidMph(speedMph)) {
        invalidateSpeedSample();
        return;
    }

    sampleValid_ = hasFix;
    rmcFix_ = hasFix;
    ggaFix_ = hasFix;
    speedMph_ = speedMph;
    satellites_ = satellites;
    hdop_ = std::isfinite(hdop) ? std::max(0.0f, hdop) : NAN;
    sampleTsMs_ = timestampMs;
    lastQualityTsMs_ = timestampMs;
    lastQualityTimestampValid_ = true;
    qualityExpired_ = false;
    rmcFixTsMs_ = timestampMs;
    injectedSamples_++;
    updateStableFixState(sampleTsMs_);
}

#ifdef UNIT_TEST
void GpsRuntimeModule::clearSample() {
    const uint32_t nowMs = millis();
    invalidateSpeedSample();
    rmcFix_ = false;
    ggaFix_ = false;
    satellites_ = 0;
    hdop_ = NAN;
    rmcFixTsMs_ = 0;
    updateStableFixState(nowMs);
}
#endif // UNIT_TEST

bool GpsRuntimeModule::getFreshSpeed(uint32_t nowMs, float& speedMphOut, uint32_t& tsMsOut) const {
    if (!enabled_ || !sampleValid_ || positionFixAgeMs(nowMs) == UINT32_MAX) {
        return false;
    }
    if (static_cast<uint32_t>(nowMs - sampleTsMs_) > SAMPLE_MAX_AGE_MS) {
        return false;
    }
    speedMphOut = speedMph_;
    tsMsOut = sampleTsMs_;
    return true;
}

GpsRuntimeStatus GpsRuntimeModule::snapshot(uint32_t nowMs) const {
    GpsRuntimeStatus status;
    status.enabled = enabled_;
    status.sampleValid = sampleValid_;
    status.fixAgeMs = positionFixAgeMs(nowMs);
    status.hasFix = status.fixAgeMs != UINT32_MAX;
    status.stableHasFix = stableHasFixAt(nowMs);
    status.speedMph = speedMph_;
    status.satellites = satellites_;
    const bool recentQuality = hasRecentQuality(nowMs);
    status.stableSatellites = status.stableHasFix && recentQuality ? stableSatellites_ : 0;
    status.hdop = hdop_;
    status.qualityAgeMs = lastQualityTimestampValid_
                              ? static_cast<uint32_t>(nowMs - lastQualityTsMs_)
                              : UINT32_MAX;
    status.qualityFresh = enabled_ && ggaFix_ && recentQuality;
    status.sampleTsMs = sampleTsMs_;
    status.injectedSamples = injectedSamples_;
    status.moduleDetected = moduleDetected_;
    status.detectionTimedOut = detectionTimedOut_;
    status.parserActive = parserActive_;
    status.hardwareSamples = hardwareSamples_;
    status.bytesRead = bytesRead_;
    status.sentencesSeen = sentencesSeen_;
    status.sentencesParsed = sentencesParsed_;
    status.parseFailures = parseFailures_;
    status.checksumFailures = checksumFailures_;
    status.sentencesUnknown = sentencesUnknown_;
    status.bufferOverruns = bufferOverruns_;
    status.lastSentenceTsMs = lastSentenceTsMs_;
    status.lastSentenceAgeMs = lastSentenceTimestampValid_
                                   ? static_cast<uint32_t>(nowMs - lastSentenceTsMs_)
                                   : UINT32_MAX;
    status.firstFixMs = firstFixMs_;
    status.firstFixRecorded = firstFixRecorded_;
    status.enableTransitions = enableTransitions_;

    if (sampleValid_) {
        status.sampleAgeMs = static_cast<uint32_t>(nowMs - sampleTsMs_);
    } else {
        status.sampleAgeMs = UINT32_MAX;
    }
    if (status.stableHasFix && lastStableFixTimestampValid_) {
        status.stableFixAgeMs = static_cast<uint32_t>(nowMs - lastStableFixTsMs_);
    } else {
        status.stableFixAgeMs = UINT32_MAX;
    }
    return status;
}

#ifdef UNIT_TEST
bool GpsRuntimeModule::injectNmeaSentenceForTest(const char* nmeaSentence, uint32_t nowMs) {
    if (!enabled_ || !nmeaSentence) {
        return false;
    }

    const size_t inputLen = std::strlen(nmeaSentence);
    if (inputLen == 0 || inputLen >= NMEA_LINE_MAX) {
        bufferOverruns_++;
        return false;
    }

    char localBuf[NMEA_LINE_MAX] = {};
    std::memcpy(localBuf, nmeaSentence, inputLen);
    localBuf[inputLen] = '\0';
    return processSentence(localBuf, nowMs);
}
#endif
