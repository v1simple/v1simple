import Foundation

@inline(__always)
func nowSeconds() -> Double {
    return Double(hostMonotonicNanoseconds()) / 1_000_000_000.0
}

@inline(__always)
private func replayIntervalNanoseconds(_ seconds: Double) -> UInt64 {
    guard seconds.isFinite, seconds > 0 else { return 0 }
    let nanoseconds = seconds * 1_000_000_000.0
    return nanoseconds >= Double(UInt64.max) ? UInt64.max : UInt64(nanoseconds.rounded())
}

@inline(__always)
private func advanceReplayDeadline(_ deadline: UInt64, by interval: UInt64) -> UInt64 {
    let (result, overflow) = deadline.addingReportingOverflow(interval)
    return overflow ? UInt64.max : result
}

// =============================================================================
// Replay engine: walks an encounter's timeline and hands packets to the
// peripheral at the recorded cadence, with transport controls.
// =============================================================================

final class Player {

    struct Options {
        var speed: Double = 1.0
        var loop: Bool = false
        var startPaused: Bool = false
        var sendAlerts: Bool = true
        var requireStartAlertData: Bool = true
        var waitForSubscribe: Bool = true
        var waitForAlertData: Bool = false
        var idleLead: TimeInterval = 3.0
        var idleTail: TimeInterval = 3.0
        var idleHz: Double = 3.0
        var header: V1.Header = .broadcastInformation
        var checksum: Bool = true
        var blinkBogey: Bool = false
        var arrowBlinkProfile: ArrowBlinkProfile = .steady
        var handshakeOnly: Bool = false
        var quietAfterComplete: Bool = false
    }

    enum Phase: String {
        case waiting = "waiting for central"
        case idleLead = "idle lead-in"
        case playing = "playing"
        case paused = "paused"
        case idleTail = "idle tail"
        case finished = "finished"
    }

    private enum Outcome {
        case completed
        case restart
        case aborted
    }

    private enum WaitResult {
        case fire
        case restart
        case seek
        case aborted
    }

    // Live state, read by the console thread.
    private let lock = NSLock()
    private var _phase: Phase = .waiting
    private var _index: Int = 0
    private var _speed: Double
    private var _paused: Bool
    private var _stepRequested = false
    private var _seekRequest: Int? = nil
    private var _restartRequested = false
    private var _stopped = false
    // Only deliberate DUT/console commands own this override. Authored mute
    // belongs to the current sample, including after loop/restart/seek.
    private var _muteOverride: Bool? = nil
    private var _authoredMuted = false
    private var _displayOn = true
    private var _packetsSent = 0
    private var _lastBars = 0
    private var _elapsed: Double = 0
    private var reportedReplayStart = false
    private var handshakeClearDeliveryConfirmed = false
    private var stimulusSequence = 0

    private let encounter: Encounter
    private let peripheral: V1Peripheral
    private let options: Options
    private var thread: Thread?
    private let stopWakeup = DispatchSemaphore(value: 0)
    let playbackFinished = DispatchGroup()

    var onLog: ((String) -> Void)?
    var onReplayStarted: ((Double) -> Void)?
    var onDetectorVolumeCheckpoint: ((DetectorVolumeCheckpoint) -> Void)?
    var onDetectorMuteCheckpoint: ((DetectorMuteCheckpoint) -> Void)?
    var onDetectorModeCheckpoint: ((DetectorModeCheckpoint) -> Void)?
    var onStimulusRequested: ((ReplayStimulusEvent) -> Void)?

    init(encounter: Encounter, peripheral: V1Peripheral, options: Options) {
        self.encounter = encounter
        self.peripheral = peripheral
        self.options = options
        self._speed = options.speed
        self._paused = options.startPaused
    }

    // MARK: - Transport controls (called from the key handler)

    func togglePause() {
        lock.lock(); _paused.toggle(); lock.unlock()
    }

    func step() {
        lock.lock(); _paused = true; _stepRequested = true; lock.unlock()
    }

    func nudgeSpeed(_ factor: Double) {
        lock.lock()
        _speed = min(32.0, max(0.05, _speed * factor))
        lock.unlock()
    }

    func setSpeed(_ value: Double) {
        lock.lock()
        _speed = min(32.0, max(0.05, value))
        lock.unlock()
    }

    func restart() {
        lock.lock(); _restartRequested = true; lock.unlock()
    }

    func seek(to index: Int) {
        lock.lock()
        _seekRequest = max(0, min(encounter.samples.count - 1, index))
        lock.unlock()
    }

    func jumpToNextChange() {
        let current = currentIndex
        // `_index` points at the next sample to emit, not the sample most
        // recently displayed.  A change at exactly `current` therefore still
        // needs to be visited; using `>` silently skipped back-to-back changes.
        if let next = encounter.changeIndices.first(where: { $0 >= current }) {
            seek(to: next)
        }
    }

    func jumpToPreviousChange() {
        let current = currentIndex
        if let previous = encounter.changeIndices.last(where: { $0 < current - 1 }) {
            seek(to: previous)
        }
    }

    func stop() {
        lock.lock(); _stopped = true; _paused = false; lock.unlock()
        stopWakeup.signal()
    }

    /// Event-driven handshake-only response. The peripheral owns pending-row
    /// deduplication and delivery retry; this method is also called once by the
    /// polling path as a fallback for a start accepted before callback wiring.
    func ensureHandshakeOnlyClear() {
        guard options.handshakeOnly else { return }
        let emissions = V1.PlaybackPacketPlan.handshakeOnlyEmissions(
            header: options.header,
            checksum: options.checksum
        )
        guard emissions.count == 1,
              let clear = emissions.first,
              clear.channel == .displayShort else { return }
        peripheral.ensureHandshakeClear(clear.bytes)
    }

    /// Called only after CoreBluetooth accepts the canonical clear row. Keep
    /// the ready event one-shot even if an adapter ever repeats its callback.
    func handshakeOnlyClearDelivered() {
        guard options.handshakeOnly else { return }
        lock.lock()
        guard !handshakeClearDeliveryConfirmed else {
            lock.unlock()
            return
        }
        handshakeClearDeliveryConfirmed = true
        _packetsSent += 1
        _phase = .finished
        lock.unlock()
        onLog?("Handshake-only ready — clear alert row delivery confirmed; holding quiet.")
    }

    func toggleMuteOverride() {
        lock.lock()
        switch _muteOverride {
        case .none: _muteOverride = true
        case .some(true): _muteOverride = false
        case .some(false): _muteOverride = nil
        }
        lock.unlock()
    }

    func setMuteOverride(_ value: Bool?) {
        lock.lock(); _muteOverride = value; lock.unlock()
    }

    func setDisplayOn(_ value: Bool) {
        lock.lock(); _displayOn = value; lock.unlock()
    }

    func toggleDisplayPower() {
        lock.lock(); _displayOn.toggle(); lock.unlock()
    }

    // MARK: - Snapshot for the status line

    struct Snapshot {
        let phase: Phase
        let index: Int
        let total: Int
        let elapsed: Double
        let duration: Double
        let speed: Double
        let bars: Int
        let packetsSent: Int
        let muteOverride: Bool?
        let displayOn: Bool
    }

    var snapshot: Snapshot {
        lock.lock()
        defer { lock.unlock() }
        let phase = (_paused && _phase == .playing) ? Phase.paused : _phase
        return Snapshot(phase: phase,
                        index: _index,
                        total: encounter.samples.count,
                        elapsed: _elapsed,
                        duration: encounter.duration,
                        speed: _speed,
                        bars: _lastBars,
                        packetsSent: _packetsSent,
                        muteOverride: _muteOverride,
                        displayOn: _displayOn)
    }

    var currentIndex: Int {
        lock.lock(); defer { lock.unlock() }
        return _index
    }

    var isStopped: Bool {
        lock.lock(); defer { lock.unlock() }
        return _stopped
    }

    // MARK: - Run loop

    func start() {
        playbackFinished.enter()
        let thread = Thread { [weak self, playbackFinished] in
            defer { playbackFinished.leave() }
            self?.run()
        }
        thread.name = "v1replay.player"
        thread.stackSize = 512 * 1024
        self.thread = thread
        thread.start()
    }

    private func run() {
        while !isStopped {
            waitForCentral()
            if isStopped { return }

            if options.handshakeOnly {
                runHandshakeOnly()
                return
            }

            switch emitIdle(seconds: options.idleLead, phase: .idleLead) {
            case .aborted: return
            case .restart: continue
            case .completed: break
            }

            switch playTimeline() {
            case .aborted:
                return
            case .restart:
                continue
            case .completed:
                // Idle display frames do not clear the receiver's alert table.
                // Retire the last live sample before entering the idle tail.
                if sendEmptyAlertTable() {
                    lock.lock(); _packetsSent += 1; lock.unlock()
                }
                // Table and physical LED display are independent protocol
                // owners. A zero-length quiet tail still needs one idle display
                // before silence, or its last live meter/band/bogey remain true.
                if options.quietAfterComplete && options.idleTail <= 0 {
                    sendIdleFrame()
                }
                switch emitIdle(seconds: options.idleTail, phase: .idleTail) {
                case .aborted:
                    return
                case .restart:
                    continue
                case .completed:
                    break
                }
            }

            if options.loop && !isStopped {
                onLog?("Loop — restarting \(encounter.origin.label)")
                resetProgress()
                continue
            }

            setPhase(.finished)
            if !encounter.samples.isEmpty {
                onLog?("Replay complete — \(snapshot.packetsSent) packets sent. 'r' replays, 'q' quits.")
            }

            // Keep the BLE link open after playback. The quiet option isolates
            // firmware timer-driven refreshes from later detector notifications.
            switch holdIdleUntilRestart() {
            case .aborted: return
            case .restart, .completed: resetProgress()
            }
        }
    }

    private func waitForCentral() {
        guard options.waitForSubscribe || options.waitForAlertData else { return }
        lock.lock()
        if !(options.handshakeOnly && handshakeClearDeliveryConfirmed) {
            _phase = .waiting
        }
        lock.unlock()
        var nextIdleFrameNs: UInt64 = 0
        while !isStopped {
            if transportReady() { return }
            seedAlertRequest(nextIdleFrameNs: &nextIdleFrameNs)
            Thread.sleep(forTimeInterval: 0.01)
        }
    }

    /// A physical V1 emits ID31 before START to grant the accessory time slice.
    /// The same admission is needed after the last subscription leaves and a
    /// replacement session clears START. Keep this traffic outside the authored
    /// timeline and bound it to the configured idle cadence in both waits.
    private func seedAlertRequest(nextIdleFrameNs: inout UInt64) {
        guard options.waitForAlertData, options.sendAlerts,
              peripheral.displaySubscribed, !peripheral.alertDataRequested else { return }
        let nowNs = hostMonotonicNanoseconds()
        if nextIdleFrameNs == 0 || nowNs >= nextIdleFrameNs {
            sendIdleFrame()
            let interval = replayIntervalNanoseconds(1.0 / max(0.5, options.idleHz))
            nextIdleFrameNs = advanceReplayDeadline(nowNs, by: interval)
        }
    }

    private func transportReady() -> Bool {
        let displayReady = !options.waitForSubscribe || peripheral.displaySubscribed
        let alertDataReady = !options.waitForAlertData
            || !options.sendAlerts
            || (peripheral.displaySubscribed && peripheral.alertDataRequested)
        return displayReady && alertDataReady
    }

    private func runHandshakeOnly() {
        ensureHandshakeOnlyClear()
        while !isStopped {
            Thread.sleep(forTimeInterval: 0.05)
        }
    }

    /// Stream idle display frames (meter dark, no alert) for a while.
    private func emitIdle(seconds: TimeInterval, phase: Phase) -> Outcome {
        guard seconds > 0 else { return .completed }
        setPhase(phase)
        let interval = 1.0 / max(0.5, options.idleHz)
        var remaining = seconds
        while remaining > 0 {
            if isStopped { return .aborted }
            if consumeRestart() { return .restart }
            sendIdleFrame()
            _ = stopWakeup.wait(timeout: .now() + interval)
            remaining -= interval
        }
        return .completed
    }

    private func holdIdleUntilRestart() -> Outcome {
        let interval = 1.0 / max(0.5, options.idleHz)
        while true {
            if isStopped { return .aborted }
            if consumeRestart() { return .restart }
            if hasSeekRequest() { return .restart }
            if !options.quietAfterComplete {
                // Display traffic does not refresh the independent alert-table
                // stream. Keep a requested empty table alive after completion,
                // without inventing another authored stimulus.
                if sendEmptyAlertTable() {
                    lock.lock(); _packetsSent += 1; lock.unlock()
                }
                sendIdleFrame()
            }
            _ = stopWakeup.wait(timeout: .now() + interval)
        }
    }

    private func sendIdleFrame() {
        lock.lock()
        let muted = _muteOverride ?? _authoredMuted
        let displayOn = _displayOn
        lock.unlock()
        let control = peripheral.controlState

        let packet = V1.PlaybackPacketPlan.idleDisplayPacket(
            controlState: control,
            displayOn: displayOn,
            muted: muted,
            header: options.header,
            checksum: options.checksum
        )
        peripheral.sendDisplay(packet)

        lock.lock(); _packetsSent += 1; _lastBars = 0; lock.unlock()
    }

    @discardableResult
    private func sendEmptyAlertTable() -> Bool {
        guard options.sendAlerts else { return false }
        if options.requireStartAlertData && !peripheral.alertDataRequested { return false }
        peripheral.sendDisplay(V1.PlaybackPacketPlan.clearAlertPacket(
            header: options.header,
            checksum: options.checksum
        ))
        return true
    }

    private func send(_ emission: V1.PlaybackPacketPlan.Emission,
                      stimulusSequence: Int,
                      emissionOrdinal: Int,
                      intendedHostMonotonicNs: UInt64) {
        switch emission.channel {
        case .displayShort:
            peripheral.sendDisplay(
                emission.bytes,
                stimulusSequence: stimulusSequence,
                emissionOrdinal: emissionOrdinal,
                intendedHostMonotonicNs: intendedHostMonotonicNs
            )
        case .displayLong:
            peripheral.sendLong(
                emission.bytes,
                stimulusSequence: stimulusSequence,
                emissionOrdinal: emissionOrdinal,
                intendedHostMonotonicNs: intendedHostMonotonicNs
            )
        }
    }

    private func playTimeline() -> Outcome {
        setPhase(.playing)
        let start = startIndex()
        var index = start.index
        var deadline = hostMonotonicNanoseconds()
        if !start.wasSeek, let first = encounter.samples.first {
            deadline = advanceReplayDeadline(
                deadline,
                by: replayIntervalNanoseconds(first.offset / currentSpeed())
            )
        }
        var applyGap = false

        while index < encounter.samples.count {
            if isStopped { return .aborted }
            if consumeRestart() { return .restart }

            if let target = consumeSeek() {
                index = target
                deadline = hostMonotonicNanoseconds()
                applyGap = false
                setIndex(index)
            }

            if applyGap && index > 0 {
                let gap = encounter.samples[index].offset - encounter.samples[index - 1].offset
                deadline = advanceReplayDeadline(
                    deadline,
                    by: replayIntervalNanoseconds(max(0, gap) / currentSpeed())
                )
            }

            switch waitUntil(&deadline) {
            case .aborted:
                return .aborted
            case .restart:
                return .restart
            case .seek:
                applyGap = false
                continue
            case .fire:
                break
            }

            // Bench playback must remain aligned with its expected timeline. If
            // the B2CE notification subscription or the alert-data request is
            // lost in the small window after waitUntil(), retry this same step
            // once readiness returns instead of advancing without a full table.
            if !emit(sampleAt: index, intendedHostMonotonicNs: deadline) {
                deadline = hostMonotonicNanoseconds()
                applyGap = false
                continue
            }
            index += 1
            applyGap = true
            setIndex(index)
        }
        return .completed
    }

    @discardableResult
    private func emit(sampleAt index: Int, intendedHostMonotonicNs: UInt64) -> Bool {
        if options.waitForAlertData && !transportReady() { return false }
        let authoredSample = encounter.samples[index]

        let muteCheckpoint = encounter.detectorMuteCheckpoint(at: index)
        lock.lock()
        // An authored edge takes ownership once; later commands remain in force
        // between edges. Do not store authored state as an external override:
        // replaying or seeking to an earlier held sample must use that sample's
        // authored value unless a deliberate command still owns mute.
        _authoredMuted = authoredSample.muted
        if muteCheckpoint != nil {
            _muteOverride = nil
        }
        let muted = _muteOverride ?? _authoredMuted
        let displayOn = _displayOn
        lock.unlock()
        if let muteCheckpoint = muteCheckpoint {
            onDetectorMuteCheckpoint?(muteCheckpoint)
        }
        // Apply the authored physical-V1 current pair once at its checkpoint
        // boundary, before taking the one atomic protocol-state snapshot used
        // by the complete table/display emission. The session then owns the
        // held value; a later V1Simple write remains observable rather than
        // being masked by a per-frame scenario override.
        let modeCheckpoint = encounter.detectorModeCheckpoint(at: index)
        if let modeCheckpoint = modeCheckpoint {
            _ = peripheral.applyDetectorMode(modeCheckpoint.mode)
            onDetectorModeCheckpoint?(modeCheckpoint)
        }
        let checkpoint = encounter.detectorVolumeCheckpoint(at: index)
        let control: V1.Session.ControlState
        if let checkpoint = checkpoint {
            control = peripheral.applyDetectorCurrentVolume(checkpoint.volume)
        } else {
            control = peripheral.controlState
        }
        if let checkpoint = checkpoint {
            onDetectorVolumeCheckpoint?(checkpoint)
        }

        // The encounter describes what RF is present. The emulated detector's
        // current user settings decide which rows it reports, just as they do
        // on a physical V1. Keep checkpoints above tied to the authored sample,
        // then use this one projected table for every emitted representation.
        let sample = peripheral.projectedSample(authoredSample)

        let includeAlertTable = options.sendAlerts
            && (!options.requireStartAlertData || peripheral.alertDataRequested)
        let arrowBlink = options.arrowBlinkProfile.shouldBlink(sample)
        // The V1's image1/image2 pair carries independent arrow and band
        // flash bits. A selected multi-alert priority flashes both planes;
        // Ku uses the physical K band bit in that shared display cell.
        let bandBlink = arrowBlink
        let plan = V1.PlaybackPacketPlan(
            sample: sample,
            controlState: control,
            displayOn: displayOn,
            muted: muted,
            blinkBogey: options.blinkBogey,
            blinkArrow: arrowBlink,
            blinkBand: bandBlink,
            header: options.header,
            checksum: options.checksum,
            includeAlertTable: includeAlertTable
        )
        let sent = plan.emissions.count
        stimulusSequence += 1
        let currentStimulusSequence = stimulusSequence
        let requestedAtNs = hostMonotonicNanoseconds()
        let requestedAt = Double(requestedAtNs) / 1_000_000_000.0
        if !reportedReplayStart {
            reportedReplayStart = true
            onReplayStarted?(requestedAt)
        }
        onStimulusRequested?(ReplayStimulusEvent(
            sequence: currentStimulusSequence,
            sample: sample,
            controlState: control,
            muted: muted,
            displayOn: displayOn,
            bogeyBlink: options.blinkBogey,
            arrowBlink: arrowBlink,
            bandBlink: bandBlink,
            plan: plan,
            intendedHostMonotonicNs: intendedHostMonotonicNs,
            requestedHostMonotonicNs: requestedAtNs
        ))
        for (ordinal, emission) in plan.emissions.enumerated() {
            send(
                emission,
                stimulusSequence: currentStimulusSequence,
                emissionOrdinal: ordinal,
                intendedHostMonotonicNs: intendedHostMonotonicNs
            )
        }

        lock.lock()
        _packetsSent += sent
        _lastBars = sample.priorityAlert?.strength ?? 0
        _elapsed = sample.offset
        lock.unlock()
        return true
    }

    /// Sleep until `deadline`, absorbing pause time and honouring single steps.
    private func waitUntil(_ deadline: inout UInt64) -> WaitResult {
        while true {
            if isStopped { return .aborted }

            if options.waitForAlertData && !transportReady() {
                // Freeze the replay clock while the bench transport is not
                // ready. Catching up would omit alert tables and make the
                // expected CSV diverge from what the firmware actually saw.
                let readinessLostAt = hostMonotonicNanoseconds()
                var nextIdleFrameNs: UInt64 = 0
                setPhase(.waiting)
                while !isStopped && !transportReady() {
                    if consumeRestart() {
                        deadline = advanceReplayDeadline(
                            deadline,
                            by: hostMonotonicNanoseconds() - readinessLostAt
                        )
                        return .restart
                    }
                    if hasSeekRequest() {
                        deadline = advanceReplayDeadline(
                            deadline,
                            by: hostMonotonicNanoseconds() - readinessLostAt
                        )
                        return .seek
                    }
                    seedAlertRequest(nextIdleFrameNs: &nextIdleFrameNs)
                    Thread.sleep(forTimeInterval: 0.01)
                }
                deadline = advanceReplayDeadline(
                    deadline,
                    by: hostMonotonicNanoseconds() - readinessLostAt
                )
                if isStopped { return .aborted }
                setPhase(.playing)
                continue
            }

            lock.lock()
            let paused = _paused
            let stepping = _stepRequested
            let restarting = _restartRequested
            let seeking = _seekRequest != nil
            if stepping { _stepRequested = false }
            lock.unlock()

            if restarting { return .restart }
            if seeking { return .seek }
            if stepping {
                deadline = hostMonotonicNanoseconds()
                return .fire
            }

            if paused {
                // Freeze the clock: push the deadline forward by the paused time
                // so resuming does not fire a burst of catch-up packets.
                let pauseStart = hostMonotonicNanoseconds()
                Thread.sleep(forTimeInterval: 0.02)
                deadline = advanceReplayDeadline(
                    deadline,
                    by: hostMonotonicNanoseconds() - pauseStart
                )
                continue
            }

            let now = hostMonotonicNanoseconds()
            if now >= deadline { return .fire }
            let remaining = Double(deadline - now) / 1_000_000_000.0
            Thread.sleep(forTimeInterval: min(remaining, 0.015))
        }
    }

    // MARK: - Small locked helpers

    private func currentSpeed() -> Double {
        lock.lock(); defer { lock.unlock() }
        return _speed
    }

    private func setPhase(_ phase: Phase) {
        lock.lock(); _phase = phase; lock.unlock()
    }

    private func setIndex(_ index: Int) {
        lock.lock()
        _index = index
        if index < encounter.samples.count {
            _elapsed = encounter.samples[index].offset
        }
        lock.unlock()
    }

    private func resetProgress() {
        lock.lock()
        _index = 0
        _elapsed = 0
        _authoredMuted = false
        lock.unlock()
    }

    private func startIndex() -> (index: Int, wasSeek: Bool) {
        lock.lock()
        let wasSeek = _seekRequest != nil
        let index = _seekRequest ?? 0
        _seekRequest = nil
        _index = index
        _elapsed = index < encounter.samples.count ? encounter.samples[index].offset : 0
        lock.unlock()
        return (index, wasSeek)
    }

    private func consumeSeek() -> Int? {
        lock.lock(); defer { lock.unlock() }
        let value = _seekRequest
        _seekRequest = nil
        return value
    }

    private func hasSeekRequest() -> Bool {
        lock.lock(); defer { lock.unlock() }
        return _seekRequest != nil
    }

    private func consumeRestart() -> Bool {
        lock.lock(); defer { lock.unlock() }
        if _restartRequested {
            _restartRequested = false
            _index = 0
            _elapsed = 0
            _authoredMuted = false
            return true
        }
        return false
    }
}
