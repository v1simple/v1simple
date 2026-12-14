import Foundation
import CoreBluetooth

/// Delivery state for the one canonical clear row used by handshake-only mode.
/// The peripheral queue owns mutation; this value keeps retry and duplicate
/// suppression independently testable.
struct HandshakeClearDeliveryState {
    enum EnsureAction: Equatable {
        case enqueue
        case retryPending
        case alreadyDelivered
    }

    private(set) var isPending = false
    private(set) var isDeliveryConfirmed = false

    mutating func ensure() -> EnsureAction {
        if isDeliveryConfirmed { return .alreadyDelivered }
        if isPending { return .retryPending }
        isPending = true
        return .enqueue
    }

    /// Returns true only for the first accepted delivery.
    mutating func confirmDelivery() -> Bool {
        guard isPending, !isDeliveryConfirmed else { return false }
        isPending = false
        isDeliveryConfirmed = true
        return true
    }

    mutating func discardPending() {
        guard !isDeliveryConfirmed else { return }
        isPending = false
    }

}

/// Session-scoped gate for the stress-only outbound notification hold.
/// CoreBluetooth timing stays in `V1Peripheral`; this value only decides
/// whether a scheduled release still belongs to the active short subscription.
struct HandshakeNotificationHoldState {
    struct ScheduledRelease: Equatable {
        let epoch: UInt64
        let delayMilliseconds: Int
    }

    enum AcceptedStartAction: Equatable {
        case none
        case schedule(ScheduledRelease)
        case releaseHeldNotifications
    }

    static let upperBoundMilliseconds = 2_000

    private let delayMilliseconds: Int
    private var nextEpoch: UInt64 = 0
    private var activeEpoch: UInt64?
    private var startSeenEpoch: UInt64?
    private var heldEpoch: UInt64?

    init(delayMilliseconds: Int) {
        precondition(
            (0..<HandshakeNotificationHoldState.upperBoundMilliseconds)
                .contains(delayMilliseconds)
        )
        self.delayMilliseconds = delayMilliseconds
    }

    mutating func beginEpoch() {
        nextEpoch &+= 1
        activeEpoch = nextEpoch
        startSeenEpoch = nil
        heldEpoch = nil
    }

    mutating func endEpoch() {
        activeEpoch = nil
        startSeenEpoch = nil
        heldEpoch = nil
    }

    /// The first accepted START owned by the active subscriber creates the
    /// safety deadline. A second owned START releases the queued notifications
    /// immediately; later duplicates cannot restart the hold in this epoch.
    mutating func acceptedStart(
        belongsToActiveEpoch: Bool
    ) -> AcceptedStartAction {
        guard belongsToActiveEpoch, let epoch = activeEpoch else { return .none }
        if startSeenEpoch == epoch {
            guard heldEpoch == epoch else { return .none }
            heldEpoch = nil
            return .releaseHeldNotifications
        }
        startSeenEpoch = epoch
        guard delayMilliseconds > 0 else { return .none }
        heldEpoch = epoch
        return .schedule(
            ScheduledRelease(
                epoch: epoch,
                delayMilliseconds: delayMilliseconds
            )
        )
    }

    var blocksFlush: Bool {
        guard let activeEpoch else { return false }
        return heldEpoch == activeEpoch
    }

    /// Returns true only when the live epoch owns this exact scheduled release.
    /// Epoch end, replacement, or stop makes a stale timer a no-op.
    mutating func release(_ scheduled: ScheduledRelease) -> Bool {
        guard activeEpoch == scheduled.epoch,
              heldEpoch == scheduled.epoch else { return false }
        heldEpoch = nil
        return true
    }
}

// =============================================================================
// The fake V1: a CBPeripheralManager advertising the V1 service UUID with the
// six characteristics v1simple's subscribe state machine looks for.
//
// Critical path in the firmware (ble_connection.cpp executeSubscribeStep):
//   1. service 92A0AFF4                       — required
//   2. characteristic B2CE, must notify       — required
//   3. B6D4 or BAD4, must be writable         — required
//   4. B8D2                                   — optional
//   5. subscribe B2CE                         — required
//   6. B4E0 if it can notify                  — optional, reserved for packets
//                                               over the short-packet limit
// BCE0 is never used by the firmware but companion apps expect it to exist.
// =============================================================================

final class V1Peripheral: NSObject {

    struct Config {
        var localName: String = "V1G-REPLAY"
        var header: V1.Header = .v1ToApp
        /// Controls generated targeted responses; inbound checksums stay required.
        var checksum: Bool = true
        var version: String = "4.1038"
        var mode: V1.ModeGlyph = .advancedLogic
        var mainVolume: UInt8 = 4
        var mutedVolume: UInt8 = 0
        /// Nil means saved initially mirrors current.
        var savedMainVolume: UInt8?
        var savedMutedVolume: UInt8?
        var userBytes: [UInt8] = Array(repeating: 0xFF, count: 6)
        var sweepDefinitions: [V1.Session.SweepDefinition]?
        var logPackets: Bool = false
        /// Stress-only maximum hold after the first epoch-owned START. A second
        /// owned START releases sooner; zero preserves immediate notifications.
        var handshakeNotificationHoldMs: Int = 0
        /// Bench fault only. Nil keeps B6D4 write-without-response. Zero enables
        /// acknowledged writes as a healthy control; positive holds one START ACK.
        var commandAckHoldMs: Int? = nil
        /// Proxy mode publishes the service but holds off advertising until the
        /// real V1 is connected, so v1simple cannot win the race to it.
        var deferAdvertising: Bool = false
        /// Bench isolation: the first short subscriber keeps its connection,
        /// while other centrals can no longer discover this upstream fixture.
        var hideAfterSubscribe: Bool = false
    }

    // Callbacks (always delivered on `queue`).
    var onLog: ((String) -> Void)?
    var onStateChange: (() -> Void)?
    var onStartAlertData: (() -> Void)?
    var onHandshakeClearDelivered: (() -> Void)?
    var onMuteCommand: ((Bool) -> Void)?
    var onDisplayPowerCommand: ((Bool) -> Void)?
    var onNotificationEvent: ((ReplayNotificationEvent) -> Void)?
    var onPersistentStateChange: ((V1.Session.PersistentState) -> Void)?
    var onCommandAckFaultEvent: ((ReplayCommandAckFaultEvent) -> Void)?
    var onDetectorCommandEvent: ((ReplayDetectorCommandEvent) -> Void)?

    /// Proxy hook. Receives every inbound write before it is parsed, with the
    /// characteristic it arrived on preserved. Returning true suppresses the
    /// built-in emulator reply for that write. Nil in every non-proxy mode.
    var onRawWrite: ((CBUUID, [UInt8]) -> Bool)?

    /// Everything the console and player threads poll. CoreBluetooth callbacks
    /// land on `queue`; the status line reads from the main thread; the player
    /// polls `displaySubscribed` — so all of it lives behind one lock.
    private struct State {
        var isPoweredOn = false
        var isAdvertising = false
        var notifiesSent = 0
        var notifiesDropped = 0
        var commandsReceived = 0
        // Read before an off-queue send is dispatched, so queued teardown
        // cannot transfer that work to a later subscriber or service lifetime.
        var transportGeneration: UInt64 = 0
        // A channel's last subscriber can leave while other traffic stays active.
        var subscriptionGenerations: [V1.Session.SubscriptionChannel: UInt64] = [:]
        var session: V1.Session
    }

    private let stateLock = NSLock()
    private var state: State

    private func withState<T>(_ body: (inout State) -> T) -> T {
        stateLock.lock()
        defer { stateLock.unlock() }
        return body(&state)
    }

    var isPoweredOn: Bool { return withState { $0.isPoweredOn } }
    var isAdvertising: Bool { return withState { $0.isAdvertising } }
    var advertisingStateEvent: ReplayAdvertisingStateEvent {
        let snapshot = {
            // stopAdvertising may complete after its immediate return. Read
            // the adapter's current property, rather than repeating that cache.
            let advertising = self.manager.isAdvertising
            return self.withState {
                $0.isAdvertising = advertising
                return ReplayAdvertisingStateEvent(advertising: advertising,
                    hideAfterSubscribeConfigured: self.config.hideAfterSubscribe,
                    displaySubscribed: $0.session.readiness.displaySubscribed,
                    hostMonotonicNs: hostMonotonicNanoseconds())
            }
        }
        return DispatchQueue.getSpecific(key: queueIdentityKey) == queueIdentityValue
            ? snapshot() : queue.sync(execute: snapshot)
    }
    var subscriberCount: Int { return withState { $0.session.subscriberCount } }
    var displaySubscribed: Bool {
        return withState { $0.session.readiness.displaySubscribed }
    }
    var sessionTransportActive: Bool {
        return withState { $0.session.sessionTransportActive }
    }
    var handshakeTransportActive: Bool {
        dispatchPrecondition(condition: .onQueue(queue))
        return handshakeSubscriberID != nil && withState {
            $0.session.readiness.displaySubscribed
                && $0.session.alertDataRequested
        }
    }
    var longSubscribed: Bool {
        return withState { $0.session.readiness.longTrafficSubscribed }
    }
    var notifiesSent: Int { return withState { $0.notifiesSent } }
    var notifiesDropped: Int { return withState { $0.notifiesDropped } }
    var commandsReceived: Int { return withState { $0.commandsReceived } }
    var alertDataRequested: Bool { return withState { $0.session.alertDataRequested } }
    var controlState: V1.Session.ControlState {
        return withState { $0.session.controlState }
    }
    var persistentState: V1.Session.PersistentState {
        return withState { $0.session.persistentState }
    }
    func projectedSample(_ sample: TimedSample) -> TimedSample {
        return withState { $0.session.projectedSample(sample) }
    }
    func applyDetectorCurrentVolume(_ volume: DetectorVolume) -> V1.Session.ControlState {
        return withState {
            $0.session.applyDetectorCurrentVolume(
                main: volume.mainVolume,
                muted: volume.muteVolume
            )
        }
    }
    func applyDetectorMode(_ mode: V1.ModeGlyph) -> V1.Session.ControlState {
        return withState { $0.session.applyDetectorMode(mode) }
    }

    let queue = DispatchQueue(label: "com.v1simple.v1replay.ble")
    private let queueIdentityKey = DispatchSpecificKey<UInt8>()
    private let queueIdentityValue: UInt8 = 1

    private let config: Config
    private var manager: CBPeripheralManager!

    private var displayChar: CBMutableCharacteristic!   // B2CE
    private var longNotifyChar: CBMutableCharacteristic! // B4E0
    private var altNotifyChar: CBMutableCharacteristic! // BCE0
    private var commandChar: CBMutableCharacteristic!   // B6D4
    private var commandLongChar: CBMutableCharacteristic! // B8D2
    private var commandAltChar: CBMutableCharacteristic!  // BAD4

    private enum NotificationPurpose {
        case ordinary
        case handshakeClear
    }

    private struct PendingNotification {
        let data: Data
        let characteristic: CBMutableCharacteristic
        let purpose: NotificationPurpose
        let evidence: ReplayNotificationIdentity
        var delayReported = false
    }

    private var pending: [PendingNotification] = []
    private var drainWaiter: DispatchSemaphore?
    private static let pendingCap = 96
    private var lastValues: [CBUUID: Data] = [:]
    /// In-memory only. One central owns the logical short-notify handshake;
    /// central identifiers never leave the process.
    private var subscriberIDs: [V1.Session.SubscriptionChannel: Set<UUID>] = [:]
    private var handshakeSubscriberID: UUID?
    private var handshakeClearDelivery = HandshakeClearDeliveryState()
    private var globalTxSequence: UInt64 = 0
    private var registeredService: CBMutableService?
    private var servicePublished = false
    private var advertisingRequested: Bool
    private var advertisingStarting = false
    private var isStopping = false
    private var handshakeNotificationHold: HandshakeNotificationHoldState
    private var commandAckFaultConsumed = false
    private var heldCommandAck: CBATTRequest?

    init(config: Config,
         onNotificationEvent: ((ReplayNotificationEvent) -> Void)? = nil) {
        self.config = config
        precondition(config.commandAckHoldMs.map { (0...10_000).contains($0) } ?? true)
        self.advertisingRequested = !config.deferAdvertising
        self.handshakeNotificationHold = HandshakeNotificationHoldState(
            delayMilliseconds: config.handshakeNotificationHoldMs
        )
        var sessionConfig = V1.Session.Config()
        sessionConfig.header = config.header
        sessionConfig.outboundChecksum = config.checksum
        sessionConfig.version = config.version
        sessionConfig.mode = config.mode
        sessionConfig.mainVolume = config.mainVolume
        sessionConfig.mutedVolume = config.mutedVolume
        sessionConfig.savedMainVolume = config.savedMainVolume
        sessionConfig.savedMutedVolume = config.savedMutedVolume
        sessionConfig.userBytes = config.userBytes
        sessionConfig.sweepDefinitions = config.sweepDefinitions
        self.state = State(session: V1.Session(config: sessionConfig))
        super.init()
        self.onNotificationEvent = onNotificationEvent
        queue.setSpecific(key: queueIdentityKey, value: queueIdentityValue)
        manager = CBPeripheralManager(delegate: self, queue: queue, options: nil)
    }

    // MARK: - Transmission

    func sendDisplay(_ bytes: [UInt8],
                     stimulusSequence: Int? = nil,
                     emissionOrdinal: Int? = nil,
                     intendedHostMonotonicNs: UInt64? = nil) {
        send(
            bytes,
            to: .displayShort,
            stimulusSequence: stimulusSequence,
            emissionOrdinal: emissionOrdinal,
            intendedHostMonotonicNs: intendedHostMonotonicNs
        )
    }

    func sendLong(_ bytes: [UInt8],
                  stimulusSequence: Int? = nil,
                  emissionOrdinal: Int? = nil,
                  intendedHostMonotonicNs: UInt64? = nil) {
        send(
            bytes,
            to: .displayLong,
            stimulusSequence: stimulusSequence,
            emissionOrdinal: emissionOrdinal,
            intendedHostMonotonicNs: intendedHostMonotonicNs
        )
    }

    /// Mirror a notification from the real V1 onto the matching characteristic.
    func forward(_ bytes: [UInt8], toCharacteristicUUID uuid: CBUUID) {
        if uuid == CBUUID(string: V1.displayShortUUID) {
            send(bytes, to: .displayShort)
        } else if uuid == CBUUID(string: V1.displayLongUUID) {
            send(bytes, to: .displayLong)
        } else if uuid == CBUUID(string: V1.notifyAltUUID) {
            send(bytes, to: .compatibilityNotify)
        } else {
            onLog?("dropped notify on unknown characteristic \(V1Peripheral.shortName(uuid))")
        }
    }

    private func send(_ bytes: [UInt8],
                      to channel: V1.Session.SubscriptionChannel,
                      stimulusSequence: Int? = nil,
                      emissionOrdinal: Int? = nil,
                      intendedHostMonotonicNs: UInt64? = nil) {
        let generation = withState { ($0.transportGeneration, $0.subscriptionGenerations[channel, default: 0]) }
        let data = Data(bytes)
        let enqueue = {
            guard !self.isStopping, self.manager.state == .poweredOn,
                  self.withState({
                      $0.transportGeneration == generation.0
                          && $0.subscriptionGenerations[channel, default: 0] == generation.1
                  }) else { return }
            // Mutable CoreBluetooth attributes belong exclusively to this
            // queue and may have been rebuilt after a manager reset.
            let characteristic: CBMutableCharacteristic?
            switch channel {
            case .displayShort: characteristic = self.displayChar
            case .displayLong: characteristic = self.longNotifyChar
            case .compatibilityNotify: characteristic = self.altNotifyChar
            }
            guard let characteristic else { return }
            self.lastValues[characteristic.uuid] = data
            let notification = self.makePendingNotification(
                data: data,
                characteristic: characteristic,
                purpose: .ordinary,
                stimulusSequence: stimulusSequence,
                emissionOrdinal: emissionOrdinal,
                intendedHostMonotonicNs: intendedHostMonotonicNs
            )
            self.appendPending(notification)
            self.onNotificationEvent?(notification.evidence.requestedEvent)
            self.flush()
            if self.config.logPackets {
                self.onLog?("TX \(Self.shortName(characteristic.uuid)) \(bytes.hexString)")
            }
        }
        if DispatchQueue.getSpecific(key: queueIdentityKey) == queueIdentityValue {
            enqueue()
        } else {
            queue.async(execute: enqueue)
        }
    }

    /// Ensure handshake-only mode has one canonical clear row pending. Calls
    /// from the start-request callback run inline on the BLE queue, ahead of a
    /// later write callback. Calls from the Player polling fallback dispatch
    /// onto that same queue. Repeated calls retry without appending a duplicate.
    func ensureHandshakeClear(_ bytes: [UInt8]) {
        let generation = withState {
            ($0.transportGeneration, $0.subscriptionGenerations[.displayShort, default: 0])
        }
        let data = Data(bytes)
        let ensure = {
            guard !self.isStopping,
                  self.manager.state == .poweredOn,
                  self.withState({
                      $0.transportGeneration == generation.0
                          && $0.subscriptionGenerations[.displayShort, default: 0] == generation.1
                  }),
                  self.handshakeSubscriberID != nil,
                  let characteristic = self.displayChar else { return }
            switch self.handshakeClearDelivery.ensure() {
            case .alreadyDelivered:
                return
            case .retryPending:
                break
            case .enqueue:
                self.lastValues[characteristic.uuid] = data
                let notification = self.makePendingNotification(
                    data: data,
                    characteristic: characteristic,
                    purpose: .handshakeClear,
                    stimulusSequence: nil,
                    emissionOrdinal: nil,
                    intendedHostMonotonicNs: nil
                )
                self.appendPending(notification)
                self.onNotificationEvent?(notification.evidence.requestedEvent)
                if self.config.logPackets {
                    self.onLog?("TX \(Self.shortName(characteristic.uuid)) \(bytes.hexString)")
                }
            }
            self.flush()
        }
        if DispatchQueue.getSpecific(key: queueIdentityKey) == queueIdentityValue {
            ensure()
        } else {
            queue.async(execute: ensure)
        }
    }

    private func appendPending(_ notification: PendingNotification) {
        if pending.count >= V1Peripheral.pendingCap {
            let dropped = pending.removeFirst()
            if dropped.purpose == .handshakeClear {
                handshakeClearDelivery.discardPending()
            }
            withState { $0.notifiesDropped += 1 }
            onNotificationEvent?(
                dropped.evidence.droppedEvent(
                    hostMonotonicNs: hostMonotonicNanoseconds()
                )
            )
        }
        pending.append(notification)
    }

    private func discardPending(where shouldDiscard: (PendingNotification) -> Bool) {
        let discarded = pending.filter(shouldDiscard)
        pending.removeAll(where: shouldDiscard)
        for item in discarded {
            onNotificationEvent?(
                item.evidence.skippedEvent(
                    hostMonotonicNs: hostMonotonicNanoseconds()
                )
            )
        }
    }

    private func discardAllPending() {
        discardPending { _ in true }
    }

    private func makePendingNotification(
        data: Data,
        characteristic: CBMutableCharacteristic,
        purpose: NotificationPurpose,
        stimulusSequence: Int?,
        emissionOrdinal: Int?,
        intendedHostMonotonicNs: UInt64?
    ) -> PendingNotification {
        // Timestamp queue admission alongside its sequence. A player request
        // dispatched from another thread can arrive after an inline BLE reply.
        let requestedHostMonotonicNs = hostMonotonicNanoseconds()
        globalTxSequence &+= 1
        precondition(globalTxSequence > 0, "global TX sequence exhausted")
        return PendingNotification(
            data: data,
            characteristic: characteristic,
            purpose: purpose,
            evidence: ReplayNotificationIdentity(
                globalTxSequence: globalTxSequence,
                stimulusSequence: stimulusSequence,
                emissionOrdinal: emissionOrdinal,
                characteristic: Self.shortName(characteristic.uuid),
                payload: data,
                intendedHostMonotonicNs: intendedHostMonotonicNs,
                requestedHostMonotonicNs: requestedHostMonotonicNs
            )
        )
    }

    private func discardPendingHandshakeClear() {
        discardPending { $0.purpose == .handshakeClear }
        handshakeClearDelivery.discardPending()
    }

    private func endHandshakeEpoch() {
        handshakeSubscriberID = nil
        handshakeNotificationHold.endEpoch()
        if let request = heldCommandAck {
            heldCommandAck = nil
            emitCommandAckFault(.cancelled, request: request)
        }
        discardPendingHandshakeClear()
    }

    private func emitCommandAckFault(_ state: ReplayCommandAckFaultEvent.State,
                                     request: CBATTRequest) {
        onCommandAckFaultEvent?(ReplayCommandAckFaultEvent(
            state: state,
            characteristic: Self.shortName(request.characteristic.uuid),
            holdMilliseconds: config.commandAckHoldMs ?? 0,
            hostMonotonicNs: hostMonotonicNanoseconds()
        ))
    }

    private func respondToCommand(_ request: CBATTRequest, acceptedOwnedStart: Bool) {
        guard let delay = config.commandAckHoldMs, delay > 0,
              acceptedOwnedStart, !commandAckFaultConsumed,
              Self.handshakeOwnerMatches(subscriber: handshakeSubscriberID,
                                         writer: request.central.identifier) else {
            manager.respond(to: request, withResult: .success)
            return
        }
        commandAckFaultConsumed = true
        heldCommandAck = request
        emitCommandAckFault(.held, request: request)
        // Do not block the peripheral queue: notifications and replies continue.
        // Epoch end/stop cancels this exact request; reconnect is the healthy control.
        queue.asyncAfter(deadline: .now() + .milliseconds(delay)) { [weak self] in
            guard let self, self.heldCommandAck === request else { return }
            self.heldCommandAck = nil
            self.manager.respond(to: request, withResult: .success)
            self.emitCommandAckFault(.released, request: request)
        }
    }

    /// Clear every value owned by one CoreBluetooth transport lifetime. This
    /// runs on the peripheral queue, while `State.session` remains lock-owned
    /// for readers on the console/main thread.
    private func resetSessionTransport() {
        endHandshakeEpoch()
        discardAllPending()
        lastValues.removeAll()
        subscriberIDs.removeAll()
        handshakeClearDelivery = HandshakeClearDeliveryState()
        withState {
            $0.transportGeneration &+= 1
            $0.isAdvertising = false
            $0.session.resetTransport()
        }
    }

    private func send(_ decision: V1.ReplyDecision) {
        switch decision.channel {
        case .displayShort:
            send(decision.bytes, to: .displayShort)
        case .displayLong:
            send(decision.bytes, to: .displayLong)
        }
    }

    /// Drain the notify queue until CoreBluetooth pushes back, then wait for
    /// `peripheralManagerIsReady(toUpdateSubscribers:)`.
    private func flush() {
        guard !isStopping, !handshakeNotificationHold.blocksFlush else { return }
        guard manager.state == .poweredOn else { return }
        while let item = pending.first {
            let attemptedHostMonotonicNs = hostMonotonicNanoseconds()
            let accepted = manager.updateValue(
                item.data,
                for: item.characteristic,
                onSubscribedCentrals: nil
            )
            let completedHostMonotonicNs = hostMonotonicNanoseconds()
            guard accepted else {
                if !item.delayReported {
                    pending[0].delayReported = true
                    onNotificationEvent?(
                        item.evidence.delayedEvent(
                            attemptedHostMonotonicNs: attemptedHostMonotonicNs,
                            hostMonotonicNs: completedHostMonotonicNs
                        )
                    )
                }
                return
            }
            pending.removeFirst()
            withState { $0.notifiesSent += 1 }
            onNotificationEvent?(
                item.evidence.acceptedEvent(
                    attemptedHostMonotonicNs: attemptedHostMonotonicNs,
                    hostMonotonicNs: completedHostMonotonicNs
                )
            )
            let firstHandshakeClearDelivery = item.purpose == .handshakeClear
                && handshakeClearDelivery.confirmDelivery()
            if firstHandshakeClearDelivery {
                onHandshakeClearDelivered?()
            }
        }
        drainWaiter?.signal()
        drainWaiter = nil
    }

    /// Stop the player first. Its final emission may still be submitting a
    /// table/display pair. FIFO admission then puts this check behind both sends.
    /// Wait off the BLE queue so CoreBluetooth can report readiness normally.
    func drainPlayback(after playbackFinished: DispatchGroup, until deadline: DispatchTime) -> Bool {
        guard DispatchQueue.getSpecific(key: queueIdentityKey) != queueIdentityValue,
              playbackFinished.wait(timeout: deadline) == .success else { return false }
        let drained = DispatchSemaphore(value: 0)
        queue.async {
            if self.pending.isEmpty {
                drained.signal()
            } else {
                self.drainWaiter = drained
            }
        }
        return drained.wait(timeout: deadline) == .success
    }

    // MARK: - Setup

    private func buildService() -> CBMutableService {
        func notifyCharacteristic(_ uuid: String) -> CBMutableCharacteristic {
            // Value must be nil for notify/write characteristics — CoreBluetooth
            // treats a non-nil value as a cached read-only constant.
            // CoreBluetooth creates the 0x2902 CCCD for notify characteristics;
            // adding one manually causes an exception.
            return CBMutableCharacteristic(
                type: CBUUID(string: uuid),
                properties: [.read, .notify],
                value: nil,
                permissions: [.readable]
            )
        }

        displayChar = notifyCharacteristic(V1.displayShortUUID)
        longNotifyChar = notifyCharacteristic(V1.displayLongUUID)
        altNotifyChar = notifyCharacteristic(V1.notifyAltUUID)

        commandChar = CBMutableCharacteristic(
            type: CBUUID(string: V1.commandUUID),
            properties: config.commandAckHoldMs == nil ? [.writeWithoutResponse] : [.write],
            value: nil,
            permissions: [.writeable]
        )
        commandLongChar = CBMutableCharacteristic(
            type: CBUUID(string: V1.commandLongUUID),
            properties: [.writeWithoutResponse],
            value: nil,
            permissions: [.writeable]
        )
        commandAltChar = CBMutableCharacteristic(
            type: CBUUID(string: V1.commandAltUUID),
            properties: [.write, .writeWithoutResponse],
            value: nil,
            permissions: [.writeable]
        )

        let service = CBMutableService(type: CBUUID(string: V1.serviceUUID), primary: true)
        service.characteristics = [
            displayChar, longNotifyChar, commandChar,
            commandLongChar, altNotifyChar, commandAltChar
        ]
        return service
    }

    /// Proxy mode calls this once the real V1 is connected.
    func beginAdvertising() {
        let generation = withState { $0.transportGeneration }
        let begin = {
            guard !self.isStopping,
                  self.withState({ $0.transportGeneration == generation }) else { return }
            self.advertisingRequested = true
            self.startAdvertising()
        }
        if DispatchQueue.getSpecific(key: queueIdentityKey) == queueIdentityValue {
            begin()
        } else {
            queue.async(execute: begin)
        }
    }

    private func startAdvertising() {
        guard !isStopping, manager.state == .poweredOn, servicePublished,
              advertisingRequested, !manager.isAdvertising, !advertisingStarting,
              !config.hideAfterSubscribe || !displaySubscribed else { return }
        advertisingStarting = true
        manager.startAdvertising([
            CBAdvertisementDataLocalNameKey: config.localName,
            CBAdvertisementDataServiceUUIDsKey: [CBUUID(string: V1.serviceUUID)]
        ])
    }

    private func hideAdvertisingForSubscriber() {
        guard config.hideAfterSubscribe, displaySubscribed else { return }
        // Stop even while startAdvertising's completion is queued. The service,
        // subscriptions and pending notifications stay owned by the same link.
        manager.stopAdvertising()
        advertisingStarting = false
        withState { $0.isAdvertising = manager.isAdvertising }
        observeAdvertisingStop(remaining: 10)
    }

    private func observeAdvertisingStop(remaining: Int) {
        guard remaining > 0, manager.isAdvertising else { return }
        let generation = withState { $0.transportGeneration }
        queue.asyncAfter(deadline: .now() + .milliseconds(50)) { [weak self] in
            guard let self, !self.isStopping, self.config.hideAfterSubscribe,
                  self.displaySubscribed,
                  self.withState({ $0.transportGeneration == generation }) else { return }
            // Publish a fresh actual flag even if no command/subscribe callback
            // occurs after the asynchronous advertiser stop finishes.
            self.onStateChange?()
            self.observeAdvertisingStop(remaining: remaining - 1)
        }
    }

    func stop(onStopping: ((Bool) -> Void)? = nil) {
        queue.sync {
            // Publish the exact final ownership state while the peripheral
            // queue still excludes transport mutations. The callback is
            // synchronous so its flushed machine event precedes every reset.
            onStopping?(withState { $0.session.sessionTransportActive })
            drainWaiter = nil
            isStopping = true
            if manager.isAdvertising { manager.stopAdvertising() }
            manager.removeAllServices()
            resetSessionTransport()
            onStateChange?()
        }
    }

    // MARK: - Command handling

    private func handle(
        _ outcome: V1.Session.CommandOutcome,
        completingCharacteristic: CBUUID,
        belongsToHandshakeSubscriber: Bool
    ) {
        withState { $0.commandsReceived += 1 }
        if let onDetectorCommandEvent {
            let event = withState { state in
                ReplayDetectorCommandEvent(
                    outcome: outcome,
                    commandSequence: state.commandsReceived,
                    transportGeneration: state.transportGeneration,
                    completingCharacteristic: Self.shortName(completingCharacteristic),
                    alertDataRequested: state.session.alertDataRequested,
                    modelState: state.session.persistentState,
                    hostMonotonicNs: hostMonotonicNanoseconds()
                )
            }
            onDetectorCommandEvent(event)
        }
        let packet = outcome.packet
        let commandName = V1.name(forPacketID: packet.id)
        if config.logPackets {
            onLog?("RX \(commandName) \(packet.raw.hexString)")
        }

        let accepted = !outcome.effects.contains { effect in
            if case .rejected = effect { return true }
            if case .unhandled = effect { return true }
            return false
        }
        if accepted {
            if packet.id == V1.PacketID.reqStartAlertData.rawValue {
                switch handshakeNotificationHold.acceptedStart(
                    belongsToActiveEpoch: belongsToHandshakeSubscriber
                ) {
                case .none:
                    break
                case .schedule(let scheduled):
                    queue.asyncAfter(
                        deadline: .now() + .milliseconds(scheduled.delayMilliseconds)
                    ) { [weak self] in
                        guard let self = self,
                              !self.isStopping,
                              self.handshakeNotificationHold.release(scheduled) else {
                            return
                        }
                        self.flush()
                    }
                case .releaseHeldNotifications:
                    self.flush()
                }
            }
        }

        for effect in outcome.effects {
            switch effect {
            case .reply(let decision):
                let responseName = decision.bytes.count > 3
                    ? V1.name(forPacketID: decision.bytes[3])
                    : "response"
                onLog?("→ \(responseName)")
                send(decision)

            case .alertDataChanged(true):
                onLog?("← reqStartAlertData — alert table enabled")
                onStartAlertData?()
                onStateChange?()

            case .alertDataChanged(false):
                onLog?("← reqStopAlertData")
                onStateChange?()

            case .muteChanged(let muted):
                onMuteCommand?(muted)

            case .displayPowerChanged(let enabled):
                onDisplayPowerCommand?(enabled)

            case .userBytesStored(let bytes):
                onLog?("← stored user bytes \(bytes.hexString)")

            case .modeChanged(let mode):
                onLog?("← mode changed to \(mode)")
                onStateChange?()

            case .volumeChanged(let control):
                onLog?("← volume changed to \(control.mainVolume)/\(control.mutedVolume)")
                onStateChange?()

            case .rejected(let reason):
                onLog?("← rejected \(commandName): \(reason)")

            case .unhandled:
                onLog?("← unhandled \(commandName)")
            }
        }

        let committedSweepWrite = packet.id == V1.PacketID.reqWriteSweepDefinition.rawValue
            && packet.payload.first.map { $0 & 0x40 != 0 } == true
        let persistentMutation = packet.id == V1.PacketID.reqWriteUserBytes.rawValue
            || packet.id == V1.PacketID.changeMode.rawValue
            || packet.id == V1.PacketID.reqWriteVolume.rawValue
            || committedSweepWrite
        if accepted && persistentMutation {
            onPersistentStateChange?(withState { $0.session.persistentState })
        }
    }

    static func shortName(_ uuid: CBUUID) -> String {
        let text = uuid.uuidString.uppercased()
        if text.count >= 8 {
            let start = text.index(text.startIndex, offsetBy: 4)
            let end = text.index(text.startIndex, offsetBy: 8)
            return String(text[start..<end])
        }
        return text
    }

    /// Pure ownership check for the active handshake. The identifier remains
    /// process-local and is never serialized.
    static func handshakeOwnerMatches(subscriber: UUID?, writer: UUID) -> Bool {
        guard let subscriber else { return false }
        return subscriber == writer
    }

    private static func sessionChannel(
        for uuid: CBUUID
    ) -> V1.Session.SubscriptionChannel? {
        if uuid == CBUUID(string: V1.displayShortUUID) { return .displayShort }
        if uuid == CBUUID(string: V1.displayLongUUID) { return .displayLong }
        if uuid == CBUUID(string: V1.notifyAltUUID) { return .compatibilityNotify }
        return nil
    }
}

// MARK: - CBPeripheralManagerDelegate

extension V1Peripheral: CBPeripheralManagerDelegate {

    func peripheralManagerDidUpdateState(_ peripheral: CBPeripheralManager) {
        guard !isStopping else { return }
        guard peripheral.state == .poweredOn else {
            withState { $0.isPoweredOn = false }
            resetSessionTransport()
            advertisingStarting = false
            // Below poweredOff CoreBluetooth clears its local database and
            // stops advertising. poweredOff alone only pauses advertising.
            if peripheral.state.rawValue < CBManagerState.poweredOff.rawValue {
                registeredService = nil
                servicePublished = false
                advertisingRequested = !config.deferAdvertising
                displayChar = nil
                longNotifyChar = nil
                altNotifyChar = nil
                commandChar = nil
                commandLongChar = nil
                commandAltChar = nil
            }
            switch peripheral.state {
            case .poweredOff:
                onLog?("Bluetooth is off — turn it on to advertise")
            case .unauthorized:
                onLog?("Bluetooth permission denied. System Settings → Privacy & Security → Bluetooth, "
                       + "and enable the terminal application that launched v1replay.")
            case .unsupported:
                onLog?("This Mac reports no BLE peripheral support")
            default:
                break
            }
            onStateChange?()
            return
        }

        withState {
            $0.isPoweredOn = true
            $0.isAdvertising = peripheral.isAdvertising
        }
        if registeredService == nil {
            let service = buildService()
            registeredService = service
            peripheral.add(service)
        } else {
            startAdvertising()
        }
        onStateChange?()
    }

    func peripheralManager(_ peripheral: CBPeripheralManager,
                           didAdd service: CBService,
                           error: Error?) {
        // A matching publication may finish while poweredOff preserves the
        // database. Remember its result; startAdvertising waits for poweredOn.
        guard !isStopping, service === registeredService else { return }
        if let error = error {
            registeredService = nil
            servicePublished = false
            onLog?("Failed to publish service: \(error.localizedDescription)")
            return
        }
        servicePublished = true
        onLog?("Service 92A0AFF4 published with 6 characteristics")
        if !advertisingRequested {
            onLog?("advertising held until the real V1 is connected")
            return
        }
        startAdvertising()
    }

    func peripheralManagerDidStartAdvertising(_ peripheral: CBPeripheralManager, error: Error?) {
        guard !isStopping, peripheral.state == .poweredOn,
              servicePublished, advertisingRequested else { return }
        if config.hideAfterSubscribe && displaySubscribed {
            hideAdvertisingForSubscriber()
            onStateChange?()
            return
        }
        advertisingStarting = false
        if let error = error {
            onLog?("Advertising failed: \(error.localizedDescription)")
            return
        }
        withState { $0.isAdvertising = true }
        onLog?("Advertising as \"\(config.localName)\" — waiting for v1simple to connect")
        onStateChange?()
    }

    func peripheralManager(_ peripheral: CBPeripheralManager,
                           central: CBCentral,
                           didSubscribeTo characteristic: CBCharacteristic) {
        let name = V1Peripheral.shortName(characteristic.uuid)
        var beganShortSession = false
        var addedSecondShortSubscriber = false
        if let channel = V1Peripheral.sessionChannel(for: characteristic.uuid) {
            withState {
                $0.session.subscribe(central: central.identifier, channel: channel)
            }
            let inserted = subscriberIDs[channel, default: []].insert(central.identifier).inserted
            if channel == .displayShort {
                beganShortSession = inserted && subscriberIDs[channel]?.count == 1
                addedSecondShortSubscriber = inserted && subscriberIDs[channel, default: []].count > 1
            }
        }
        if beganShortSession {
            discardPendingHandshakeClear()
            handshakeSubscriberID = central.identifier
            handshakeNotificationHold.beginEpoch()
            hideAdvertisingForSubscriber()
        } else if addedSecondShortSubscriber {
            // Notification delivery is broadcast, so attribution becomes
            // ambiguous until every short subscriber leaves.
            endHandshakeEpoch()
        }
        onLog?("Central subscribed to \(name) (MTU \(central.maximumUpdateValueLength))")
        onStateChange?()
    }

    func peripheralManager(_ peripheral: CBPeripheralManager,
                           central: CBCentral,
                           didUnsubscribeFrom characteristic: CBCharacteristic) {
        let name = V1Peripheral.shortName(characteristic.uuid)
        let remaining: Int
        var endedChannelSession = false
        var endedShortSession = false
        if let channel = V1Peripheral.sessionChannel(for: characteristic.uuid) {
            let removed = subscriberIDs[channel]?.remove(central.identifier) != nil
            endedChannelSession = removed && subscriberIDs[channel]?.isEmpty == true
            endedShortSession = endedChannelSession && channel == .displayShort
            remaining = withState {
                let count = $0.session.unsubscribe(
                    central: central.identifier,
                    channel: channel
                )
                if count == 0 { $0.transportGeneration &+= 1 }
                if endedChannelSession { $0.subscriptionGenerations[channel, default: 0] &+= 1 }
                return count
            }
        } else {
            remaining = subscriberCount
        }
        onLog?("Central unsubscribed from \(name)")
        if remaining == 0 {
            discardAllPending()
        } else if endedChannelSession {
            discardPending {
                $0.characteristic.uuid == characteristic.uuid
            }
        }
        if endedShortSession || remaining == 0 {
            endHandshakeEpoch()
        }
        if config.hideAfterSubscribe && endedShortSession {
            startAdvertising()
        }
        onStateChange?()
    }

    func peripheralManagerIsReady(toUpdateSubscribers peripheral: CBPeripheralManager) {
        flush()
    }

    func peripheralManager(_ peripheral: CBPeripheralManager,
                           didReceiveRead request: CBATTRequest) {
        let value = lastValues[request.characteristic.uuid] ?? Data()
        guard request.offset <= value.count else {
            peripheral.respond(to: request, withResult: .invalidOffset)
            return
        }
        request.value = value.subdata(in: request.offset..<value.count)
        peripheral.respond(to: request, withResult: .success)
    }

    func peripheralManager(_ peripheral: CBPeripheralManager,
                           didReceiveWrite requests: [CBATTRequest]) {
        // Proxy mode consumes writes raw, keeping the characteristic they
        // arrived on, and suppresses the built-in emulator replies.
        if let hook = onRawWrite {
            var consumed = false
            for request in requests {
                guard let value = request.value else { continue }
                withState { $0.commandsReceived += 1 }
                if hook(request.characteristic.uuid, [UInt8](value)) { consumed = true }
            }
            if consumed {
                onStateChange?()
                if let first = requests.first {
                    peripheral.respond(to: first, withResult: .success)
                }
                return
            }
        }

        var acceptedOwnedStart = false
        for request in requests {
            guard let value = request.value else { continue }
            let belongsToHandshakeSubscriber = Self.handshakeOwnerMatches(
                subscriber: handshakeSubscriberID,
                writer: request.central.identifier
            )
            if !belongsToHandshakeSubscriber {
                // Fail closed before appending bytes: otherwise fragments from
                // two centrals could be reassembled into one credited request.
                endHandshakeEpoch()
            }
            withState { $0.session.append([UInt8](value)) }
            while let outcome = withState({ $0.session.nextOutcome() }) {
                // Match a parsed canonical START, not a byte appearing inside an
                // unrelated/invalid write. Only the active short subscriber owns it.
                if belongsToHandshakeSubscriber,
                   request.characteristic.uuid == CBUUID(string: V1.commandUUID),
                   requests.first?.central.identifier == request.central.identifier,
                   requests.first?.characteristic.uuid == request.characteristic.uuid,
                   outcome.packet.id == V1.PacketID.reqStartAlertData.rawValue,
                   outcome.effects.contains(where: {
                       if case .alertDataChanged(true) = $0 { return true }
                       return false
                   }) {
                    acceptedOwnedStart = true
                }
                handle(
                    outcome,
                    completingCharacteristic: request.characteristic.uuid,
                    belongsToHandshakeSubscriber: belongsToHandshakeSubscriber
                )
            }
        }
        onStateChange?()

        if let first = requests.first {
            respondToCommand(first, acceptedOwnedStart: acceptedOwnedStart)
        }
    }
}
