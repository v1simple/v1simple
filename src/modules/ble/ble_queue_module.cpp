#include "ble_queue_module.h"
#include "v1_packet_framing.h"

#include <algorithm>
#include <cstring>

#include "config.h"
#include "modules/health/health_journal.h"

#ifndef UNIT_TEST
#include "modules/display/display_preview_module.h"
#include "modules/power/power_module.h"
#endif

// Maximum bytes in the BLE RX frame-reassembly buffer.
static constexpr size_t RX_BUFFER_MAX = 1024;
static constexpr size_t RX_COMPACT_THRESHOLD = RX_BUFFER_MAX / 2;

// A split AA or AA Dx is still a possible start. Check each address as
// soon as it arrives, before trusting a length from a damaged payload.
static bool possibleEspStart(const uint8_t* bytes, size_t size) {
    return size && bytes[0] == ESP_PACKET_START &&
        (size < 2 || (bytes[1] & 0xF0) == 0xD0) &&
        (size < 3 || (bytes[2] & 0xF0) == 0xE0);
}

static bool v1ResponseStart(const uint8_t* bytes) {
    return bytes[0] == ESP_PACKET_START && (bytes[1] == 0xD6 || bytes[1] == 0xD8) &&
        (bytes[2] == 0xE9 || bytes[2] == 0xEA);
}

// The low frequency byte of a following row may itself be AB. Its first
// eight bytes then fill the previous row through the expected trailer.
// Never split an intact checksummed row. Without a checksum, require both
// an impossible combined band (see decodeBand) and a canonical inner header.
static bool borrowedAlertTrailer(const uint8_t* bytes, size_t size) {
    const uint8_t* next = bytes + size - 8;
    if (!v1ResponseStart(next) || next[3] != PACKET_ID_ALERT_DATA ||
        !V1PacketFraming::hasCanonicalResponseWidth(next, 6 + next[4], 7)) return false;
    if (bytes[2] == 0xEA) return !V1PacketFraming::hasCanonicalResponseEvidence(bytes, size, 7);
    const uint8_t band = bytes[10] & 0x1F;
    return (band & (band - 1)) != 0;
}

// Frequency low byte and both strengths can mimic AA Dx Ex. In a priority
// row the apparent payload length would then be at least 128. Keep enough
// context across fragments to check the real row boundary. Preserve earlier
// starts in truncated headers and genuine short replies at the same offset.
// Return zero only while waiting for the boundary of a possible false start.
static size_t damagedAlertAdvance(const uint8_t* bytes, size_t size, size_t rowSize,
                                  bool longReady, bool indexedNext) {
    constexpr size_t frequencyLow = 7;
    constexpr size_t bandArrow = 10;
    constexpr size_t priorityFlags = 11;
    for (size_t i = 4; i < frequencyLow && i + 2 < size; ++i) {
        if (possibleEspStart(bytes + i, size - i)) return 1;
    }
    if (size > frequencyLow && !possibleEspStart(bytes + frequencyLow, size - frequencyLow)) return 1;
    if (size > priorityFlags && !(bytes[priorityFlags] & 0x80)) return 1;
    if (size < rowSize) return longReady ? 1 : 0;

    if (bytes[rowSize - 1] != ESP_PACKET_END) {
        // A truncated row can end before its trailer. Retain any new prefix
        // following the address-like strengths, including a lone start byte.
        for (size_t i = bandArrow; i < rowSize; ++i) {
            if (possibleEspStart(bytes + i, size - i)) return i;
        }
        // No other prefix survived. The start at frequencyLow would need
        // at least 128 payload bytes, so it cannot be a short response.
        // Resume scanning at the boundary even if extra bytes follow.
        return rowSize;
    }
    if (size == rowSize && !longReady) return 0;
    if (indexedNext || (size > rowSize && bytes[rowSize] == ESP_PACKET_START)) return rowSize;
    return 1;
}

// The RX buffer reassembles a framed byte stream across BLE notifications. Queue
// admission is the ownership boundary: after tryOnNotify() returns true, process()
// must either consume that whole notification or leave it queued. It may never
// dequeue a notification and then discard it because this staging buffer is full.
bool BleQueueModule::begin(V1BLEClient* bleClient, PacketParser* parserPtr,
                           DisplayPreviewModule* previewModule, PowerModule* powerModule, Config cfg) {
    ble_ = bleClient;
    parser_ = parserPtr;
    preview_ = previewModule;
    power_ = powerModule;
    config_ = cfg;

    if (queueHandle_ != nullptr) {
        end();
    }

    rxBuffer_.clear();
    rxIngressSequences_.clear();
    rxTimestamps_.clear();
    rxDiscontinuities_.clear();
    clearLongRxState();
    longRxNeedsStart_ = false;
    rxReadPos_ = 0;
    lastRxMillis_ = 0;
    receivedInSession_ = false;
    hadSuccessfulParse_ = false;
    backpressureActive_ = false;
    lastDequeuedIngressSequence_ = 0;
    pendingStreamDiscontinuity_ = false;
    missingEndWarningLog_ = BleLogRateLimitState{};
    sessionGeneration_.store(0, std::memory_order_relaxed);
    acceptNotifications_.store(false, std::memory_order_release);

    queueHandle_ = xQueueCreate(config_.queueDepth, sizeof(BLEDataPacket));
    rxBufferReady_ = false;
    if (!queueHandle_) {
        Serial.printf("[BLE_QUEUE] FATAL: queue allocation failed (depth=%u item=%u)\n",
                      static_cast<unsigned>(config_.queueDepth), static_cast<unsigned>(sizeof(BLEDataPacket)));
        backpressureActive_ = false;
        return false;
    }

    const size_t desiredRxCap = std::max(config_.rxBufferCap, RX_BUFFER_MAX);
    rxBuffer_.reserve(desiredRxCap);
    rxIngressSequences_.reserve(desiredRxCap);
    rxTimestamps_.reserve(desiredRxCap);
    rxDiscontinuities_.reserve(desiredRxCap);
    if (rxBuffer_.capacity() < desiredRxCap || rxIngressSequences_.capacity() < desiredRxCap ||
        rxTimestamps_.capacity() < desiredRxCap || rxDiscontinuities_.capacity() < desiredRxCap) {
        Serial.printf("[BLE_QUEUE] FATAL: RX buffer reserve failed (cap=%u have=%u)\n",
                      static_cast<unsigned>(desiredRxCap), static_cast<unsigned>(rxBuffer_.capacity()));
        vQueueDelete(queueHandle_);
        queueHandle_ = nullptr;
        backpressureActive_ = false;
        return false;
    }
    rxBufferReady_ = true;
    backpressureActive_ = false;
    return true;
}

void BleQueueModule::end() {
    acceptNotifications_.store(false, std::memory_order_release);
    if (ble_) ble_->resetV1AlertInput(0);
    if (queueHandle_ != nullptr) {
        vQueueDelete(queueHandle_);
        queueHandle_ = nullptr;
    }
    rxBufferReady_ = false;
    clearRxState();
    clearLongRxState();
    longRxNeedsStart_ = false;
    backpressureActive_ = false;
}

void BleQueueModule::openSession(uint32_t sessionGeneration) {
    // Purge again before opening: an outgoing callback may have completed its
    // queue send after closeSession() drained the queue.
    closeSession();
    sessionGeneration_.store(sessionGeneration, std::memory_order_release);
    if (ble_) ble_->resetV1AlertInput(sessionGeneration);
    acceptNotifications_.store(true, std::memory_order_release);
}

void BleQueueModule::closeSession() {
    acceptNotifications_.store(false, std::memory_order_release);
    if (ble_) ble_->resetV1AlertInput(0);

    BLEDataPacket discarded;
    while (queueHandle_ && xQueueReceive(queueHandle_, &discarded, 0) == pdTRUE) {
        // Receiving each queued item is the complete drain operation.
    }

    clearRxState();
    clearLongRxState();
    longRxNeedsStart_ = false;
    lastRxMillis_ = 0;
    receivedInSession_ = false;
    hadSuccessfulParse_ = false;
    backpressureActive_ = false;
    lastDequeuedIngressSequence_ = 0;
    pendingStreamDiscontinuity_ = false;
}

void BleQueueModule::onNotify(const uint8_t* data, size_t length, uint16_t charUUID, uint32_t sessionGeneration,
                              uint32_t callbackMillis, uint32_t ingressSequence) {
    (void)tryOnNotify(data, length, charUUID, sessionGeneration, callbackMillis, ingressSequence);
}

bool BleQueueModule::tryOnNotify(const uint8_t* data, size_t length, uint16_t charUUID, uint32_t sessionGeneration,
                                 uint32_t callbackMillis, uint32_t ingressSequence) {
    if (!queueHandle_ || !acceptNotifications_.load(std::memory_order_acquire) ||
        sessionGeneration != sessionGeneration_.load(std::memory_order_acquire))
        return false;

    if (length > 0 && length <= sizeof(BLEDataPacket::data)) {
        BLEDataPacket pkt;
        memcpy(pkt.data, data, length);
        pkt.length = length;
        pkt.charUUID = charUUID;
        pkt.tsMs = callbackMillis;
        pkt.sessionGeneration = sessionGeneration;
        pkt.ingressSequence = ingressSequence;

        // closeSession() can race this callback between its first admission
        // check and packet construction. Recheck before publishing; if it
        // races after this point, process() rejects the stamped generation.
        if (!acceptNotifications_.load(std::memory_order_acquire) ||
            sessionGeneration != sessionGeneration_.load(std::memory_order_acquire)) {
            return false;
        }

        BaseType_t result = xQueueSend(queueHandle_, &pkt, 0);
        if (result != pdTRUE) {
            HealthCounters::recordInputDrop();
            if (ble_) ble_->noteV1NotificationLoss(sessionGeneration, ingressSequence);
        }
        return result == pdTRUE;
    }
    return false;
}

#ifdef UNIT_TEST
bool BleQueueModule::enqueueStampedForTest(const uint8_t* data, size_t length, uint16_t charUUID,
                                           uint32_t sessionGeneration) {
    if (!queueHandle_ || !data || length == 0 || length > sizeof(BLEDataPacket::data)) {
        return false;
    }
    BLEDataPacket pkt{};
    memcpy(pkt.data, data, length);
    pkt.length = length;
    pkt.charUUID = charUUID;
    pkt.tsMs = millis();
    pkt.sessionGeneration = sessionGeneration;
    pkt.ingressSequence = ble_ ? ble_->noteV1NotificationIngress() : 0;
    return xQueueSend(queueHandle_, &pkt, 0) == pdTRUE;
}
#endif

void BleQueueModule::clearRxState() {
    rxBuffer_.clear();
    rxIngressSequences_.clear();
    rxTimestamps_.clear();
    rxDiscontinuities_.clear();
    rxReadPos_ = 0;
    longRx_.shortStreamEnd = 0;
}

void BleQueueModule::compactRxState() {
    if (rxReadPos_ == 0) {
        return;
    }
    const size_t shift = std::min(rxReadPos_, rxBuffer_.size());
    if (shift >= rxBuffer_.size()) {
        clearRxState();
        return;
    }
    const size_t unread = rxBuffer_.size() - shift;
    memmove(rxBuffer_.data(), rxBuffer_.data() + shift, unread);
    rxBuffer_.resize(unread);
    memmove(rxIngressSequences_.data(), rxIngressSequences_.data() + shift,
            unread * sizeof(rxIngressSequences_[0]));
    rxIngressSequences_.resize(unread);
    memmove(rxTimestamps_.data(), rxTimestamps_.data() + shift, unread * sizeof(rxTimestamps_[0]));
    rxTimestamps_.resize(unread);
    memmove(rxDiscontinuities_.data(), rxDiscontinuities_.data() + shift,
            unread * sizeof(rxDiscontinuities_[0]));
    rxDiscontinuities_.resize(unread);
    longRx_.shortStreamEnd = longRx_.shortStreamEnd > shift ? longRx_.shortStreamEnd - shift : 0;
    rxReadPos_ = 0;
}

bool BleQueueModule::appendRxPacket(const BLEDataPacket& packet, bool beginsAfterDiscontinuity) {
    return appendRxBytes(packet.data, packet.length, packet.ingressSequence, packet.tsMs, beginsAfterDiscontinuity);
}

bool BleQueueModule::appendRxBytes(const uint8_t* data, size_t length, uint32_t ingressSequence, uint32_t timestampMs,
                                   bool beginsAfterDiscontinuity) {
    if (!data || length == 0) {
        return false;
    }
    if (rxReadPos_ > 0) {
        const size_t unread = rxReadPos_ < rxBuffer_.size() ? rxBuffer_.size() - rxReadPos_ : 0;
        if (rxBuffer_.size() >= RX_BUFFER_MAX || (unread + length) > RX_BUFFER_MAX) {
            compactRxState();
        }
    }
    const size_t unread = rxReadPos_ < rxBuffer_.size() ? rxBuffer_.size() - rxReadPos_ : 0;
    if (unread >= RX_BUFFER_MAX || (unread + length) > RX_BUFFER_MAX) {
        return false;
    }
    const size_t begin = rxBuffer_.size();
    rxBuffer_.resize(begin + length);
    memcpy(rxBuffer_.data() + begin, data, length);
    rxIngressSequences_.resize(begin + length);
    std::fill(rxIngressSequences_.begin() + begin, rxIngressSequences_.end(), ingressSequence);
    rxTimestamps_.resize(begin + length);
    std::fill(rxTimestamps_.begin() + begin, rxTimestamps_.end(), timestampMs);
    rxDiscontinuities_.resize(begin + length, 0);
    if (beginsAfterDiscontinuity) {
        rxDiscontinuities_[begin] = 1;
    }
    return true;
}

bool BleQueueModule::ingressWouldBeDiscontinuous(uint32_t ingressSequence) const {
    if (lastDequeuedIngressSequence_ == 0) {
        return false;
    }
    if (ingressSequence == 0) {
        return true;
    }
    if (ingressSequence == lastDequeuedIngressSequence_) {
        return false;
    }
    const uint32_t expected =
        (lastDequeuedIngressSequence_ == UINT32_MAX) ? 1u : (lastDequeuedIngressSequence_ + 1u);
    return ingressSequence != expected;
}

void BleQueueModule::acceptIngressSequence(uint32_t ingressSequence) {
    if (ingressWouldBeDiscontinuous(ingressSequence)) {
        // Either characteristic can expose loss of a long fragment. Preserve
        // complete work, but never carry an unfinished assembly across that gap.
        if (!longRxComplete()) clearLongRxState();
        longRxNeedsStart_ = true;
    }
    lastDequeuedIngressSequence_ = ingressSequence;
}

void BleQueueModule::markAlertStreamDiscontinuous() {
    if (parser_) {
        parser_->markAlertStreamDiscontinuous();
    }
}

void BleQueueModule::applyPendingDiscontinuityIfStreamDrained() {
    if (pendingStreamDiscontinuity_ && rxReadPos_ >= rxBuffer_.size() && !longRxComplete()) {
        markAlertStreamDiscontinuous();
        pendingStreamDiscontinuity_ = false;
    }
}

void BleQueueModule::clearLongRxState() {
    longRx_ = LongRxAssembly{};
}

bool BleQueueModule::longRxComplete() const {
    if (longRx_.count == 0 || longRx_.count > MAX_LONG_CHUNKS) {
        return false;
    }
    const uint16_t required = static_cast<uint16_t>((uint16_t{1} << longRx_.count) - 1u);
    return longRx_.presentMask == required;
}

bool BleQueueModule::longRxHasCompleteFrame() const {
    std::array<uint8_t, MAX_LONG_CHUNKS * MAX_LONG_CHUNK_PAYLOAD> frame;
    size_t length = 0;
    for (size_t slot = 0; slot < longRx_.count; ++slot) {
        memcpy(frame.data() + length, longRx_.payloads[slot].data(), longRx_.lengths[slot]);
        length += longRx_.lengths[slot];
    }
    // Indexed coverage alone cannot qualify a truncated ESP packet. Never
    // splice such a candidate into the independent short-characteristic stream.
    return length >= 7 && frame[0] == ESP_PACKET_START && frame[4] != 0 &&
           length == 6u + frame[4] && frame[length - 1] == ESP_PACKET_END;
}

bool BleQueueModule::appendLongRxChunk(const BLEDataPacket& packet, bool beginsAfterDiscontinuity) {
    // The prefix is included in the 20-byte ATT value, leaving 19 bytes of
    // framed ESP data per chunk.
    if (packet.length < 2 || packet.length > (MAX_LONG_CHUNK_PAYLOAD + 1u)) {
        clearLongRxState();
        return false;
    }

    const uint8_t prefix = packet.data[0];
    const uint8_t index = static_cast<uint8_t>((prefix >> 4) & 0x0F);
    const uint8_t count = static_cast<uint8_t>(prefix & 0x0F);
    if (index == 0 || count == 0 || count > MAX_LONG_CHUNKS || index > count) {
        clearLongRxState();
        return false;
    }

    // After known loss, an orphan tail could otherwise combine with the next
    // reply's head. No-gap indexed reordering still accepts either chunk first.
    if (longRxNeedsStart_) {
        if (index != 1) return false;
        longRxNeedsStart_ = false;
    }

    if (longRx_.count != 0 && longRx_.count != count) {
        beginsAfterDiscontinuity = true;
        clearLongRxState();
    }
    if (longRx_.count == 0) {
        longRx_.count = count;
        longRx_.firstIngressSequence = packet.ingressSequence;
        longRx_.firstTimestampMs = packet.tsMs;
        longRx_.streamDiscontinuity = beginsAfterDiscontinuity;
    } else {
        longRx_.streamDiscontinuity |= beginsAfterDiscontinuity;
    }

    const uint16_t bit = static_cast<uint16_t>(uint16_t{1} << (index - 1u));
    if ((longRx_.presentMask & bit) != 0) {
        // Match the vendor builders' ambiguity handling: a repeated index may
        // be the first observed piece of a new packet with the same count.
        // Never combine it with retained chunks from the prior candidate.
        clearLongRxState();
        longRx_.count = count;
        longRx_.firstIngressSequence = packet.ingressSequence;
        longRx_.firstTimestampMs = packet.tsMs;
        longRx_.streamDiscontinuity = true;
    }

    const size_t slot = static_cast<size_t>(index - 1u);
    const size_t payloadLength = packet.length - 1u;
    memcpy(longRx_.payloads[slot].data(), packet.data + 1, payloadLength);
    longRx_.lengths[slot] = static_cast<uint8_t>(payloadLength);
    longRx_.presentMask = static_cast<uint16_t>(longRx_.presentMask | bit);
    return true;
}

bool BleQueueModule::flushCompleteLongRx() {
    if (!longRxComplete()) {
        return false;
    }

    size_t totalLength = 0;
    for (size_t slot = 0; slot < longRx_.count; ++slot) {
        totalLength += longRx_.lengths[slot];
    }
    if (totalLength == 0 || totalLength > 512) {
        clearLongRxState();
        return false;
    }

    // Reserve the whole assembled packet before mutating the stream. This is
    // the long-packet equivalent of queue-head ownership for short packets.
    const size_t unread = rxReadPos_ < rxBuffer_.size() ? rxBuffer_.size() - rxReadPos_ : 0;
    if (rxReadPos_ > 0 && (rxBuffer_.size() >= RX_BUFFER_MAX || unread + totalLength > RX_BUFFER_MAX)) {
        compactRxState();
    }
    const size_t compactUnread = rxReadPos_ < rxBuffer_.size() ? rxBuffer_.size() - rxReadPos_ : 0;
    if (compactUnread + totalLength > RX_BUFFER_MAX) {
        return false;
    }

    const uint32_t ingressSequence = longRx_.firstIngressSequence;
    const uint32_t timestampMs = longRx_.firstTimestampMs;
    const bool streamDiscontinuity = longRx_.streamDiscontinuity || pendingStreamDiscontinuity_;
    for (size_t slot = 0; slot < longRx_.count; ++slot) {
        if (!appendRxBytes(longRx_.payloads[slot].data(), longRx_.lengths[slot], ingressSequence, timestampMs,
                           streamDiscontinuity && slot == 0)) {
            // Capacity was proven above; preserve the completed candidate if a
            // future implementation changes that invariant.
            return false;
        }
    }
    pendingStreamDiscontinuity_ = false;
    clearLongRxState();
    return true;
}

void BleQueueModule::refreshBackpressureState() {
    const size_t unreadBytes = (rxReadPos_ < rxBuffer_.size()) ? (rxBuffer_.size() - rxReadPos_) : 0;
    const UBaseType_t queueDepth = queueHandle_ ? uxQueueMessagesWaiting(queueHandle_) : 0;
    const size_t queuePressureThreshold = std::max<size_t>(4, config_.queueDepth / 4);
    static constexpr size_t RX_BACKPRESSURE_BYTES = 192;
    backpressureActive_ =
        (unreadBytes >= RX_BACKPRESSURE_BYTES) || (static_cast<size_t>(queueDepth) >= queuePressureThreshold);
}

void BleQueueModule::process() {
    const bool previewActive = preview_ && preview_->isRunning();
    const uint32_t generation = sessionGeneration_.load(std::memory_order_acquire);
    const size_t queueDepth = queueHandle_ ? uxQueueMessagesWaiting(queueHandle_) : 0;
    const bool blockedOnLong = stageNotifications(generation);
    const bool blockedOnGap = blockedOnLong && !longRxComplete();
    if (ble_) ble_->processProxyQueue();

    bool waitingForShortCompletion = false;
    if (rxReadPos_ < rxBuffer_.size()) {
        const size_t budget = packetBudget(rxBuffer_.size() - rxReadPos_, queueDepth, previewActive);
        waitingForShortCompletion = parseStagedPackets(generation, budget, previewActive);
    }

    if (blockedOnLong && waitingForShortCompletion && (blockedOnGap || longRxComplete())) {
        // An older short fragment cannot cross a known loss. A second
        // indexed packet can also block the tail behind it. Only the
        // latter is a new drop. If that held packet was just dispatched,
        // a newer short fragment can still finish normally.
        if (!blockedOnGap) HealthCounters::recordInputDrop();
        markAlertStreamDiscontinuous();
        clearRxState();
    }

    if (rxReadPos_ >= rxBuffer_.size()) {
        clearRxState();
        applyPendingDiscontinuityIfStreamDrained();
        if (ble_ && longRx_.count == 0) ble_->noteProcessedV1Input(lastDequeuedIngressSequence_);
    } else if (rxReadPos_ >= RX_COMPACT_THRESHOLD) {
        compactRxState();
    }

    refreshBackpressureState();
}

// True when an indexed notification must wait for the older short stream to drain.
bool BleQueueModule::stageNotifications(uint32_t activeSessionGeneration) {
    BLEDataPacket pkt;
    // A valid notification can arrive exactly at millis rollover.
    const auto noteReceipt = [this](uint32_t timestamp) {
        receivedInSession_ = true;
        lastRxMillis_ = timestamp;
    };
    const bool sessionOpen = acceptNotifications_.load(std::memory_order_acquire);

    // A completed long packet may have been held while an older partial B2CE
    // stream was parsed. Once that stream is empty, publish the assembled ESP
    // packet before consuming later notifications.
    if (longRxComplete() && rxReadPos_ >= rxBuffer_.size()) {
        clearRxState();
        // Receipt time was recorded when the chunks were dequeued. Publishing
        // a held packet must not rewind activity past newer short notifications.
        flushCompleteLongRx();
    }

    // Peek before staging so an accepted short notification remains owned by
    // the queue until all of its bytes fit. Long chunks transfer ownership to
    // the fixed indexed assembly; a completed assembly is retained across
    // process() calls when an older partial B2CE stream must finish first.
    while (queueHandle_ && xQueuePeek(queueHandle_, &pkt, 0) == pdTRUE) {
        if (!sessionOpen || pkt.sessionGeneration != activeSessionGeneration) {
            (void)xQueueReceive(queueHandle_, &pkt, 0);
            continue;
        }

        if (pkt.charUUID == LONG_NOTIFY_CHARACTERISTIC) {
            // Do not overwrite a complete candidate with a later B4E0 packet.
            // Consume staged short work first; an incomplete-frame circular
            // wait is resolved below before the next process() call resumes.
            if (longRxComplete()) {
                return true;
            }
            if (ingressWouldBeDiscontinuous(pkt.ingressSequence)) {
                // The gap belongs before this chunk, even if the indexed
                // reply finishes after newer short rows. Leave the chunk
                // queued until pre-gap bytes have been consumed in order.
                if (rxReadPos_ < rxBuffer_.size()) return true;
                markAlertStreamDiscontinuous();
            }
            acceptIngressSequence(pkt.ingressSequence);
            const bool acceptedChunk = appendLongRxChunk(pkt, pendingStreamDiscontinuity_);
            pendingStreamDiscontinuity_ = !acceptedChunk;
            (void)xQueueReceive(queueHandle_, &pkt, 0);
            noteReceipt(pkt.tsMs);

            if (acceptedChunk && longRxComplete() && !longRxHasCompleteFrame()) {
                clearLongRxState();
                pendingStreamDiscontinuity_ = true;
                HealthCounters::recordInputDrop();
            }
            if (acceptedChunk && longRxComplete()) {
                longRx_.shortStreamEnd = rxBuffer_.size();
                if (rxReadPos_ >= rxBuffer_.size()) {
                    clearRxState();
                    flushCompleteLongRx();
                }
            }
            continue;
        }

        const bool beginsAfterDiscontinuity = ingressWouldBeDiscontinuous(pkt.ingressSequence) ||
                                              pendingStreamDiscontinuity_;
        if (!appendRxPacket(pkt, beginsAfterDiscontinuity)) {
            break;
        }
        acceptIngressSequence(pkt.ingressSequence);
        pendingStreamDiscontinuity_ = false;
        (void)xQueueReceive(queueHandle_, &pkt, 0);
        noteReceipt(pkt.tsMs);
    }
    return false;
}

size_t BleQueueModule::packetBudget(size_t availableBytes, size_t queueDepthSnapshot, bool previewActive) const {
    // Adaptive drain budget: keep a low-latency baseline but accelerate when
    // queue/backlog indicates BLE ingest is falling behind.
    static constexpr size_t MID_PACKETS_PER_CYCLE = 16;
    static constexpr size_t HIGH_PACKETS_PER_CYCLE = 24;
    static constexpr size_t MAX_PACKETS_PER_CYCLE = 32;
    static constexpr size_t MID_BACKLOG_BYTES = 192;
    static constexpr size_t HIGH_BACKLOG_BYTES = 320;
    static constexpr size_t MAX_BACKLOG_BYTES = 448;

    const size_t queueHalfThreshold = std::max<size_t>(4, config_.queueDepth / 2);
    const size_t queueHighThreshold = std::max<size_t>(6, (config_.queueDepth * 3) / 4);

    size_t maxPacketsPerCycle = BASE_PACKETS_PER_CYCLE;
    if (availableBytes >= MID_BACKLOG_BYTES || queueDepthSnapshot >= queueHalfThreshold) {
        maxPacketsPerCycle = MID_PACKETS_PER_CYCLE;
    }
    if (availableBytes >= HIGH_BACKLOG_BYTES || queueDepthSnapshot >= queueHighThreshold) {
        maxPacketsPerCycle = HIGH_PACKETS_PER_CYCLE;
    }
    if (availableBytes >= MAX_BACKLOG_BYTES && queueDepthSnapshot >= queueHighThreshold) {
        maxPacketsPerCycle = MAX_PACKETS_PER_CYCLE;
    }
    if (previewActive && maxPacketsPerCycle > MID_PACKETS_PER_CYCLE) {
        maxPacketsPerCycle = MID_PACKETS_PER_CYCLE;
    }

    return maxPacketsPerCycle;
}

// True only when a partial short frame needs more bytes. Budget exhaustion
// keeps all staged work for the next pass, even with a blocked long frame.
bool BleQueueModule::parseStagedPackets(uint32_t activeSessionGeneration, size_t maxPacketsPerCycle, bool previewActive) {
    constexpr size_t MIN_HEADER_SIZE = 6;
    constexpr uint32_t BASE_PARSE_BUDGET_US = 2500;
    constexpr uint32_t BURST_PARSE_BUDGET_US = 7000;
    const uint32_t parseTimestampMs = lastRxMillis_;
    const uint32_t parseCycleStartUs = micros();
    const uint32_t parseBudgetUs =
        (maxPacketsPerCycle > BASE_PACKETS_PER_CYCLE) ? BURST_PARSE_BUDGET_US : BASE_PARSE_BUDGET_US;
    size_t packetsProcessedThisCycle = 0;
    bool loggedMissingEndWarning = false;
    std::array<uint8_t, MAX_LONG_CHUNKS * MAX_LONG_CHUNK_PAYLOAD> longFrame;

    while (true) {
        if (packetsProcessedThisCycle >= maxPacketsPerCycle) {
            break;
        }
        if (packetsProcessedThisCycle >= BASE_PACKETS_PER_CYCLE &&
            (micros() - parseCycleStartUs) >= parseBudgetUs) {
            break;
        }

        // Finish an older split short frame, then dispatch the held long frame
        // before any newer short frame. Both sources share this loop's budget
        // and callbacks; no extra RX-buffer capacity is needed for the long one.
        const bool dispatchLong = longRxComplete() && rxReadPos_ >= longRx_.shortStreamEnd;
        size_t availableBytes = rxBuffer_.size() - rxReadPos_;
        const uint8_t* dataBegin = rxBuffer_.data() + rxReadPos_;
        if (dispatchLong) {
            availableBytes = 0;
            for (size_t slot = 0; slot < longRx_.count; ++slot) {
                memcpy(longFrame.data() + availableBytes, longRx_.payloads[slot].data(), longRx_.lengths[slot]);
                availableBytes += longRx_.lengths[slot];
            }
            dataBegin = longFrame.data();
        }
        if (availableBytes == 0)
            break;

        const uint8_t* startPtr =
            (dataBegin[0] == ESP_PACKET_START)
                ? dataBegin
                : static_cast<const uint8_t*>(memchr(dataBegin, ESP_PACKET_START, availableBytes));
        if (startPtr == nullptr) {
            markAlertStreamDiscontinuous();
            clearRxState();
            break;
        }
        if (startPtr != dataBegin) {
            markAlertStreamDiscontinuous();
            rxReadPos_ = static_cast<size_t>(startPtr - rxBuffer_.data());
            continue;
        }
        // A gap at the first byte is a valid resynchronization boundary. A
        // gap inside a candidate makes its header/payload ambiguous, even when
        // fragments happen to form a valid checksum. Inspect short headers too:
        // an old partial header must not wait for bytes beyond a known loss.
        size_t nextDiscontinuity = SIZE_MAX;
        if (!dispatchLong) {
            if (rxDiscontinuities_[rxReadPos_]) markAlertStreamDiscontinuous();
            const auto begin = rxDiscontinuities_.begin() + rxReadPos_ + 1;
            const auto end = rxDiscontinuities_.end();
            const auto gap = std::find(begin, end, uint8_t{1});
            if (gap != end) {
                nextDiscontinuity = static_cast<size_t>(gap - rxDiscontinuities_.begin()) - rxReadPos_;
            }
            if (nextDiscontinuity < MIN_HEADER_SIZE) {
                markAlertStreamDiscontinuous();
                rxReadPos_ += nextDiscontinuity;
                continue;
            }
        }
        if (!dispatchLong && !possibleEspStart(dataBegin, availableBytes)) {
            markAlertStreamDiscontinuous();
            ++rxReadPos_;
            continue;
        }
        if (availableBytes < MIN_HEADER_SIZE) {
            return true;
        }

        // A truncated address pair can precede a whole new header. The
        // second start is not a packet ID followed by a Dx-byte payload.
        if (!dispatchLong && v1ResponseStart(dataBegin) && v1ResponseStart(dataBegin + 3)) {
            markAlertStreamDiscontinuous();
            rxReadPos_ += 3;
            continue;
        }
        const uint8_t lenField = dataBegin[4];
        // A V1 alert row has seven data bytes. An impossible length must not
        // hold the next notification or consume its end marker as our own.
        // Indexed long packets already have an independent framing boundary.
        const bool alertHeader = !dispatchLong && v1ResponseStart(dataBegin) && dataBegin[3] == PACKET_ID_ALERT_DATA;
        const size_t packetSize = MIN_HEADER_SIZE + lenField;
        if (alertHeader) {
            const size_t rowSize = MIN_HEADER_SIZE + (dataBegin[2] == 0xEA ? 8 : 7);
            const bool complete = availableBytes >= rowSize && nextDiscontinuity >= rowSize;
            const bool hasEnd = complete && dataBegin[rowSize - 1] == ESP_PACKET_END;
            const bool badWidth = !V1PacketFraming::hasCanonicalResponseWidth(dataBegin, packetSize, 7);
            if (badWidth || (complete && (!hasEnd || borrowedAlertTrailer(dataBegin, rowSize)))) {
                markAlertStreamDiscontinuous();
                const bool ready = longRxComplete();
                const bool indexedNext = ready && longRx_.shortStreamEnd == rxReadPos_ + rowSize;
                const size_t advance = nextDiscontinuity < rowSize ? 1 :
                    damagedAlertAdvance(dataBegin, availableBytes, rowSize, ready, indexedNext);
                if (!advance) return true;
                rxReadPos_ += advance;
                continue;
            }
        }
        if (lenField == 0) {
            markAlertStreamDiscontinuous();
            ++rxReadPos_;
            continue;
        }

        if (nextDiscontinuity < packetSize) {
            markAlertStreamDiscontinuous();
            rxReadPos_ += nextDiscontinuity;
            continue;
        }
        if (availableBytes < packetSize) {
            return true;
        }
        if (dataBegin[packetSize - 1] != ESP_PACKET_END) {
            if (!loggedMissingEndWarning) {
                if (shouldLogBleConnectionEvent(missingEndWarningLog_, parseTimestampMs, kBleResyncLogMinIntervalMs)) {
                    Serial.println("[BLE] WARN: Packet missing end marker - resyncing");
                }
                loggedMissingEndWarning = true;
            }
            markAlertStreamDiscontinuous();
            rxReadPos_++;
            continue;
        }

        const uint8_t* packetPtr = dataBegin;
        const uint32_t packetIngressSequence =
            dispatchLong ? longRx_.firstIngressSequence : rxIngressSequences_[rxReadPos_];
        const uint32_t packetTimestampMs = dispatchLong ? longRx_.firstTimestampMs : rxTimestamps_[rxReadPos_];
        if (dispatchLong) {
            if (longRx_.streamDiscontinuity || pendingStreamDiscontinuity_) markAlertStreamDiscontinuous();
        }
        const bool volumeEcho = packetPtr[3] == PACKET_ID_REQ_WRITE_VOLUME;
        const bool parseOk = dispatchPacket(packetPtr, packetSize, packetTimestampMs,
                                            packetIngressSequence, activeSessionGeneration);
        // Every complete frame spends exactly one slot, including settings
        // responses consumed outside the live parser and rejected replies.
        if (dispatchLong) {
            pendingStreamDiscontinuity_ = false;
            clearLongRxState();
        } else {
            rxReadPos_ += packetSize;
        }
        ++packetsProcessedThisCycle;

        if (parseOk) {
            if (power_) {
                power_->onV1DataReceived();
            }
            // Only cancel preview when V1 has an actual alert (not on every packet)
            // This allows color preview to run while V1 is connected but resting
            if (previewActive && preview_ && (parser_->hasAlerts() || parser_->hasDisplayRadar())) {
                preview_->cancel();
                previewActive = false;
            }
            // A write echo carries no current volume. Waking policy on it alone
            // can resend a restore just before the detector reports the result.
            if (!volumeEcho) hadSuccessfulParse_ = true;
        }
    }
    return false;
}

// A true result authorizes power, preview and display effects. A settings-only
// reply can complete its own capture without authorizing those effects.
bool BleQueueModule::dispatchPacket(const uint8_t* packetPtr, size_t packetSize, uint32_t packetTimestampMs,
                                    uint32_t packetIngressSequence, uint32_t activeSessionGeneration) {
    const uint8_t packetId = packetPtr[3];
    // RESP_USER_BYTES has six settings bytes. Checksum-originator EAh uses
    // PL=7; no-checksum E9h uses PL=6. Origin-qualified width validation
    // prevents a truncated EAh frame's checksum from becoming byte six.
    if (packetId == PACKET_ID_RESP_USER_BYTES && ble_ &&
        V1PacketFraming::hasCanonicalResponseEvidenceForDestination(packetPtr, packetSize, 6, 0xD6)) {
        uint8_t userBytes[6];
        memcpy(userBytes, &packetPtr[5], 6);
        ble_->onUserBytesReceived(userBytes, packetIngressSequence);
        return false;
    }

    const bool sweepResponse = packetId == PACKET_ID_RESP_SWEEP_SECTIONS ||
                               packetId == PACKET_ID_RESP_MAX_SWEEP_INDEX ||
                               packetId == PACKET_ID_RESP_SWEEP_DEFINITION;
    const bool eligibleSweepResponse = sweepResponse && ble_ &&
        ble_->sessionSweepResponseEligible(packetId, packetIngressSequence);
    if (sweepResponse && ble_ && ble_->sessionSweepIngressBoundary(packetId) != 0 &&
        !eligibleSweepResponse) {
        // A delayed pre-request frame must not mutate the current collector,
        // even after its first fresh reply consumed the reset. Before a
        // request exists for this response kind, retain passive parsing.
        return false;
    }
    if (eligibleSweepResponse && ble_->consumeSessionSweepParserReset(packetId)) {
        if (packetId == PACKET_ID_RESP_SWEEP_SECTIONS) parser_->resetSweepSectionsObservation();
        else if (packetId == PACKET_ID_RESP_MAX_SWEEP_INDEX) parser_->resetSweepMaxObservation();
        else {
            parser_->resetSweepDefinitionsObservation();
            // Definitions are allowed to arrive before the response to
            // the already-sent max request. Do not let a prior session's
            // max collector constrain those fresh entries; the fresh max
            // response will later validate the exact present set.
            if (!ble_->hasSessionSweepMaxCapture()) parser_->resetSweepMaxObservation();
        }
    }
    const uint32_t previousTable = parser_->alertTableRevision();
    const bool parseOk = parser_->parse(packetPtr, packetSize, packetTimestampMs, packetIngressSequence,
                                  ble_ && ble_->receivedAfterPhoneAlertStop(packetIngressSequence));
    if (parseOk && packetId == PACKET_ID_ALERT_DATA && ble_ && parser_->alertTableRevision() != previousTable)
        ble_->onCompleteAlertTable(packetIngressSequence);
    if (!parseOk && packetId == PACKET_ID_ALERT_DATA) {
        markAlertStreamDiscontinuous();
    }
    if (parseOk && packetId == PACKET_ID_ALERT_DATA && ble_ &&
        parser_->hasFreshAlertTable(packetTimestampMs)) {
        // Gap handling above clears every partial table before post-loss
        // rows enter the parser. Older queued publications remain visible,
        // but cannot cross the callback's loss boundary and rearm audio.
        ble_->qualifyV1AlertInput(activeSessionGeneration, packetIngressSequence);
    }

    if (parseOk && packetId == PACKET_ID_DISPLAY_DATA && ble_) {
        ble_->onV1DisplayFlowControl(parser_->getDisplayState().timeSliceHoldoff);
    }

    if (parseOk && packetId == PACKET_ID_RESP_REQUEST_NOT_PROCESSED && ble_) {
        ble_->onV1RequestNotProcessed(packetPtr[5], packetIngressSequence);
    }
    if (parseOk && packetId == PACKET_ID_INF_V1_BUSY && ble_) {
        const size_t checksumBytes = packetPtr[2] == 0xEA ? 1u : 0u;
        if (static_cast<size_t>(packetPtr[4]) >= checksumBytes) {
            const size_t busyCount = static_cast<size_t>(packetPtr[4]) - checksumBytes;
            ble_->onV1Busy(&packetPtr[5], busyCount);
        }
    }

    if (parseOk && packetId == PACKET_ID_RESP_VERSION && ble_) {
        const DisplayState& state = parser_->getDisplayState();
        if (state.hasV1Version) {
            ble_->onV1FirmwareVersionReceived(state.v1FirmwareVersion);
        }
    }
    if (parseOk && packetId == PACKET_ID_RESP_ALL_VOLUME && ble_ && parser_->getDisplayState().hasSavedVolume) {
        ble_->onAllVolumeReceived(packetIngressSequence);
    }
    if (eligibleSweepResponse) reportSweepResponse(packetId, parseOk);
    return parseOk;
}

void BleQueueModule::reportSweepResponse(uint8_t packetId, bool parseOk) {
    if (packetId == PACKET_ID_RESP_SWEEP_SECTIONS) {
        const auto& sections = parser_->sweepSectionsObservation();
        ble_->onSweepSectionsReceived(parseOk && !sections.poisoned && sections.complete);
    } else if (packetId == PACKET_ID_RESP_MAX_SWEEP_INDEX) {
        const auto& maximum = parser_->sweepMaxObservation();
        const bool captured = parseOk && maximum.available && !maximum.poisoned;
        ble_->onSweepMaxReceived(captured);
        ble_->onSweepDefinitionsReceived(captured && freshSweepDefinitionsComplete());
    } else if (packetId == PACKET_ID_RESP_SWEEP_DEFINITION) {
        ble_->onSweepDefinitionsReceived(parseOk && freshSweepDefinitionsComplete());
    }
}

bool BleQueueModule::freshSweepDefinitionsComplete() const {
    const auto& maximum = parser_->sweepMaxObservation();
    if (!ble_->hasSessionSweepMaxCapture() || !maximum.available ||
        maximum.poisoned || maximum.maxIndex >= 64) return false;
    const uint64_t required = maximum.maxIndex == 63
        ? UINT64_MAX : ((uint64_t{1} << (maximum.maxIndex + 1u)) - 1u);
    const auto& definitions = parser_->sweepDefinitionsObservation();
    if (definitions.poisoned || definitions.presentMask != required) return false;
    // A definitions retry keeps the old parser table until its
    // first fresh row arrives. A queued fresh max response must
    // not requalify that table and release the stable callback.
    for (uint8_t index = 0; index <= maximum.maxIndex; ++index) {
        if (!ble_->sessionSweepResponseEligible(
                PACKET_ID_RESP_SWEEP_DEFINITION, definitions.ingressSequences[index])) return false;
    }
    return true;
}
