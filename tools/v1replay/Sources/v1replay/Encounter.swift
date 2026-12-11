import Foundation

// =============================================================================
// External replay input -> a timed packet schedule.
//
// Input files are private runtime material. They must live outside every Git
// checkout; this tool never copies them, names them in output, or writes a
// normalized copy. The built-in demo is generated in memory.
// =============================================================================

private struct EncounterFile: Decodable {
    let band: String
    let frequencyMHz: Int
    let laserDisplayOnly: Bool?
    let samples: [Sample]

    struct Sample: Decodable {
        struct Alert: Decodable {
            let band: String
            let frequencyMHz: Int
            let strength: Int
            let direction: String
            let priority: Bool

            private struct Key: CodingKey {
                let stringValue: String
                var intValue: Int? { nil }
                init?(stringValue: String) { self.stringValue = stringValue }
                init?(intValue: Int) { return nil }
            }

            private enum Field: String, CodingKey {
                case band, frequencyMHz, strength, direction, priority
            }

            init(from decoder: Decoder) throws {
                let supplied = try decoder.container(keyedBy: Key.self)
                let allowed = Set(["band", "frequencyMHz", "strength", "direction", "priority"])
                guard Set(supplied.allKeys.map(\.stringValue)) == allowed else {
                    throw DecodingError.dataCorrupted(.init(codingPath: decoder.codingPath,
                        debugDescription: "an alert row needs exactly the declared fields"))
                }
                let values = try decoder.container(keyedBy: Field.self)
                band = try values.decode(String.self, forKey: .band)
                frequencyMHz = try values.decode(Int.self, forKey: .frequencyMHz)
                strength = try values.decode(Int.self, forKey: .strength)
                direction = try values.decode(String.self, forKey: .direction)
                priority = try values.decode(Bool.self, forKey: .priority)
            }
        }

        let offsetSeconds: Double?
        let timestamp: String?
        let strength: Int
        let frequencyGHz: Double?
        let direction: String
        let muteState: String?
        let band: String?
        let active: Bool?
        let phaseIndex: Int?
        let alerts: [Alert]?
        let detectorVolume: DetectorVolume?

        private enum CodingKeys: String, CodingKey {
            case offsetSeconds, timestamp, strength, frequencyGHz, direction
            case muteState, band, active, phaseIndex, alerts, detectorVolume
        }

        init(from decoder: Decoder) throws {
            let values = try decoder.container(keyedBy: CodingKeys.self)
            offsetSeconds = try values.decodeIfPresent(Double.self, forKey: .offsetSeconds)
            timestamp = try values.decodeIfPresent(String.self, forKey: .timestamp)
            muteState = try values.decodeIfPresent(String.self, forKey: .muteState)
            phaseIndex = try values.decodeIfPresent(Int.self, forKey: .phaseIndex)
            detectorVolume = values.contains(.detectorVolume)
                ? try values.decode(DetectorVolume.self, forKey: .detectorVolume) : nil
            if values.contains(.alerts) {
                // Explicit array ownership is exclusive. Do not ignore a null
                // array or silently fall back to contradictory scalar fields.
                let scalar: [CodingKeys] = [.strength, .direction, .frequencyGHz, .band, .active]
                guard !scalar.contains(where: { values.contains($0) }) else {
                    throw DecodingError.dataCorruptedError(forKey: .alerts, in: values,
                        debugDescription: "alert arrays cannot be mixed with scalar alert fields")
                }
                alerts = try values.decode([Alert].self, forKey: .alerts)
                // These legacy-only properties are never read by the array
                // branch. Keeping their types preserves legacy decoding below.
                strength = 0
                direction = "FRONT"
                frequencyGHz = nil
                band = nil
                active = nil
            } else {
                alerts = nil
                strength = try values.decode(Int.self, forKey: .strength)
                direction = try values.decode(String.self, forKey: .direction)
                frequencyGHz = try values.decodeIfPresent(Double.self, forKey: .frequencyGHz)
                band = try values.decodeIfPresent(String.self, forKey: .band)
                active = try values.decodeIfPresent(Bool.self, forKey: .active)
            }
        }
    }
}

/// One active alert row in a replay step.
struct ReplayAlert {
    let band: V1.Band
    let frequencyMHz: UInt16
    let strength: Int
    let direction: V1.Direction
    let isPriority: Bool
    let isJunk: Bool
    let photoType: UInt8

    init(band: V1.Band,
         frequencyMHz: UInt16,
         strength: Int,
         direction: V1.Direction,
         isPriority: Bool,
         isJunk: Bool = false,
         photoType: UInt8 = 0) {
        precondition(photoType <= 0x0F, "photo type must fit the alert-row aux0 nibble")
        precondition(photoType == 0 || band.mask == V1.Band.k.mask,
                     "Valentine Photo alerts are K-band rows with a nonzero photo type")
        self.band = band
        self.frequencyMHz = frequencyMHz
        self.strength = strength
        self.direction = direction
        self.isPriority = isPriority
        self.isJunk = isJunk
        self.photoType = photoType
    }

    fileprivate func hasSameState(as other: ReplayAlert) -> Bool {
        return band.mask == other.band.mask
            && frequencyMHz == other.frequencyMHz
            && strength == other.strength
            && direction == other.direction
            && isPriority == other.isPriority
            && isJunk == other.isJunk
            && photoType == other.photoType
    }

    func withPriority(_ priority: Bool) -> ReplayAlert {
        return ReplayAlert(
            band: band,
            frequencyMHz: frequencyMHz,
            strength: strength,
            direction: direction,
            isPriority: priority,
            isJunk: isJunk,
            photoType: photoType
        )
    }
}

/// A detector-authored override for the single seven-segment bogey counter.
/// Alert rows and the counter are separate V1 packet fields: after junk-out,
/// the counter can keep blinking J even after the alert table is empty.
enum ReplayBogeyCounter: Equatable {
    case junkBlink

    var image1: UInt8 {
        switch self {
        case .junkBlink: return 0x1E
        }
    }

    var image2: UInt8 {
        switch self {
        case .junkBlink: return 0x00
        }
    }

    var displayCharacter: String {
        switch self {
        case .junkBlink: return "J"
        }
    }

    var evidenceName: String {
        switch self {
        case .junkBlink: return "junk_blink"
        }
    }

    var isBlinking: Bool { return image1 != image2 }
}

/// One detector-authored current-volume pair carried by infDisplayData aux2.
/// Saved-volume state is deliberately outside this replay stimulus.
struct DetectorVolume: Equatable, Decodable {
    let mainVolume: UInt8
    let muteVolume: UInt8

    init(mainVolume: UInt8, muteVolume: UInt8) {
        precondition(mainVolume <= 9, "detector main volume must be 0...9")
        precondition(muteVolume <= 9, "detector mute volume must be 0...9")
        self.mainVolume = mainVolume
        self.muteVolume = muteVolume
    }

    private enum CodingKeys: String, CodingKey { case main, muted }

    init(from decoder: Decoder) throws {
        let fields = try decoder.container(keyedBy: CodingKeys.self)
        let main = try fields.decode(UInt8.self, forKey: .main)
        let muted = try fields.decode(UInt8.self, forKey: .muted)
        guard main <= 9, muted <= 9 else {
            throw DecodingError.dataCorrupted(.init(codingPath: decoder.codingPath,
                debugDescription: "detector volumes must be 0...9"))
        }
        self.init(mainVolume: main, muteVolume: muted)
    }
}

/// The bounded machine-readable record emitted when an authored detector
/// volume begins. This is intentionally specific to the fixed bench stimulus.
struct DetectorVolumeCheckpoint: Equatable {
    let replaySecond: Int
    let volume: DetectorVolume

    init(replaySecond: Int, mainVolume: UInt8, muteVolume: UInt8) {
        precondition(replaySecond >= 0, "replay second must be non-negative")
        self.replaySecond = replaySecond
        self.volume = DetectorVolume(mainVolume: mainVolume, muteVolume: muteVolume)
    }

    var mainVolume: UInt8 { return volume.mainVolume }
    var muteVolume: UInt8 { return volume.muteVolume }

    var machineEventLine: String {
        return "V1REPLAY_EVENT {\"state\":\"detector_volume\","
            + "\"replaySecond\":\(replaySecond),"
            + "\"mainVolume\":\(mainVolume),"
            + "\"muteVolume\":\(muteVolume)}"
    }
}

/// One modeled physical-V1 mute edge in the replay stimulus.
struct DetectorMuteCheckpoint: Equatable {
    let replaySecond: Double
    let muted: Bool

    init(replaySecond: Double, muted: Bool) {
        precondition(replaySecond.isFinite && replaySecond >= 0,
                     "replay second must be finite and non-negative")
        self.replaySecond = replaySecond
        self.muted = muted
    }

    var machineEventLine: String {
        let encodedSecond = Int(exactly: replaySecond).map(String.init) ?? String(replaySecond)
        let encodedMuted = muted ? "true" : "false"
        return "V1REPLAY_EVENT {\"state\":\"detector_mute\","
            + "\"replaySecond\":\(encodedSecond),"
            + "\"muted\":\(encodedMuted)}"
    }
}

/// One modeled physical-V1 mode edge in the fixed bench stimulus.
struct DetectorModeCheckpoint: Equatable {
    let replaySecond: Int
    let mode: V1.ModeGlyph

    init(replaySecond: Int, mode: V1.ModeGlyph) {
        precondition(replaySecond >= 0, "replay second must be non-negative")
        self.replaySecond = replaySecond
        self.mode = mode
    }

    var modeChar: String {
        switch mode {
        case .allBogeys: return "A"
        case .logic: return "l"
        case .advancedLogic: return "L"
        case .customSweeps: return "C"
        case .euroKaOnly: return "u"
        case .euroKaPhoto: return "U"
        }
    }

    var machineEventLine: String {
        return "V1REPLAY_EVENT {\"state\":\"detector_mode\","
            + "\"replaySecond\":\(replaySecond),"
            + "\"modeChar\":\"\(modeChar)\"}"
    }
}

/// One replay step: the complete ordered alert table to transmit, and when.
struct TimedSample {
    let offset: TimeInterval
    let phase: String
    let muted: Bool
    let alerts: [ReplayAlert]
    let laserDisplayOnly: Bool
    let detectorVolume: DetectorVolume?
    let detectorMode: V1.ModeGlyph?
    let scenarioArrowBlink: Bool
    let bogeyCounterOverride: ReplayBogeyCounter?
    let sourceIndex: Int

    init(offset: TimeInterval,
         phase: String,
         muted: Bool,
         alerts: [ReplayAlert],
         laserDisplayOnly: Bool = false,
         detectorVolume: DetectorVolume? = nil,
         detectorMode: V1.ModeGlyph? = nil,
         scenarioArrowBlink: Bool = false,
         bogeyCounterOverride: ReplayBogeyCounter? = nil,
         sourceIndex: Int) {
        precondition((0...3).contains(alerts.count), "replay steps support zero through three alerts")
        let priorityCount = alerts.reduce(0) { $0 + ($1.isPriority ? 1 : 0) }
        precondition(alerts.isEmpty || priorityCount == 1,
                     "non-empty replay steps require exactly one priority alert")
        precondition(!scenarioArrowBlink || priorityCount == 1,
                     "scenario arrow blink requires a priority alert")

        self.offset = offset
        self.phase = phase
        self.muted = muted
        self.alerts = alerts
        self.laserDisplayOnly = laserDisplayOnly
        self.detectorVolume = detectorVolume
        self.detectorMode = detectorMode
        self.scenarioArrowBlink = scenarioArrowBlink
        self.bogeyCounterOverride = bogeyCounterOverride
        self.sourceIndex = sourceIndex
    }

    var priorityAlert: ReplayAlert? {
        return alerts.first(where: { $0.isPriority })
    }

    var secondaryAlerts: [ReplayAlert] {
        return alerts.filter { !$0.isPriority }
    }

    // Gen2 reports laser on the display independently of its radar table.
    // A previously active radar row keeps its wire priority when laser appears.
    var alertTableRows: [ReplayAlert] {
        guard laserDisplayOnly, priorityAlert?.band.mask == V1.Band.laser.mask else { return alerts }
        return alerts.filter { $0.band.mask != V1.Band.laser.mask }.enumerated().map {
            $0.element.withPriority($0.offset == 0)
        }
    }

    func replacingAlerts(_ replacement: [ReplayAlert]) -> TimedSample {
        return TimedSample(
            offset: offset,
            phase: phase,
            muted: muted,
            alerts: replacement,
            laserDisplayOnly: laserDisplayOnly,
            detectorVolume: detectorVolume,
            detectorMode: detectorMode,
            scenarioArrowBlink: replacement.isEmpty ? false : scenarioArrowBlink,
            bogeyCounterOverride: bogeyCounterOverride,
            sourceIndex: sourceIndex
        )
    }

    fileprivate func hasSameState(as other: TimedSample) -> Bool {
        guard phase == other.phase,
              muted == other.muted,
              laserDisplayOnly == other.laserDisplayOnly,
              detectorVolume == other.detectorVolume,
              detectorMode == other.detectorMode,
              scenarioArrowBlink == other.scenarioArrowBlink,
              bogeyCounterOverride == other.bogeyCounterOverride,
              alerts.count == other.alerts.count else {
            return false
        }
        return zip(alerts, other.alerts).allSatisfy { $0.hasSameState(as: $1) }
    }
}

/// Selects how the priority-arrow blink plane is authored for playback.
enum ArrowBlinkProfile: String, CaseIterable {
    /// Use the blink intent embedded in the generated scenario.
    case scenario
    /// Keep image1 and image2 identical as a negative control.
    case steady
    /// Blink every priority arrow as a worst-case repaint control.
    case stress

    static func named(_ value: String) -> ArrowBlinkProfile? {
        return ArrowBlinkProfile(rawValue: value.lowercased())
    }

    func shouldBlink(_ sample: TimedSample) -> Bool {
        guard sample.priorityAlert != nil else { return false }
        switch self {
        case .scenario: return sample.scenarioArrowBlink
        case .steady: return false
        case .stress: return true
        }
    }

    func sampleCount(in encounter: Encounter) -> Int {
        return encounter.samples.filter(shouldBlink).count
    }

    func sourceLabel(for origin: Encounter.Origin) -> String {
        switch self {
        case .scenario:
            switch origin {
            case .syntheticBench: return "generated_multi_alert_assumption"
            case .externalInput, .syntheticDemo: return "resolved_scenario"
            }
        case .steady, .stress: return "explicit_control"
        }
    }
}

struct Encounter {
    enum Origin {
        case externalInput
        case syntheticDemo
        case syntheticBench

        var label: String {
            switch self {
            case .externalInput: return "external input"
            case .syntheticDemo: return "synthetic demo"
            case .syntheticBench: return "synthetic bench"
            }
        }
    }

    let origin: Origin
    let samples: [TimedSample]

    var duration: TimeInterval {
        return samples.last?.offset ?? 0
    }

    /// Load private runtime input without retaining identifying metadata.
    ///
    /// Relative `offsetSeconds` values are preferred. Legacy timestamp fields
    /// are accepted only to reconstruct cadence, then discarded immediately.
    static func loadExternal(path: String, mutedWhen: String) throws -> Encounter {
        let url = try ExternalInputPolicy.validate(path: path)

        let file: EncounterFile
        do {
            let data = try Data(contentsOf: url)
            file = try JSONDecoder().decode(EncounterFile.self, from: data)
        } catch {
            throw ReplayError.message("external replay input could not be read or decoded")
        }

        guard !file.samples.isEmpty else {
            throw ReplayError.message("external replay input contains no samples")
        }
        guard let band = V1.Band.named(file.band) else {
            throw ReplayError.message("external replay input contains an unknown band")
        }

        let offsets = try makeOffsets(for: file.samples)
        var timed: [TimedSample] = []
        timed.reserveCapacity(file.samples.count)

        for (index, sample) in file.samples.enumerated() {
            if let authored = sample.alerts {
                guard authored.count <= 3,
                      authored.isEmpty || authored.filter({ $0.priority }).count == 1 else {
                    throw ReplayError.message("external alert array needs zero through three rows and exactly one priority")
                }
                if let phaseIndex = sample.phaseIndex, !(0...9999).contains(phaseIndex) {
                    throw ReplayError.message("external replay input contains an invalid phase index")
                }
                var identities = Set<String>()
                let alerts = try authored.map { row -> ReplayAlert in
                    guard let rowBand = V1.Band.named(row.band),
                          let rowDirection = V1.Direction.named(row.direction),
                          (0...8).contains(row.strength),
                          (0...65535).contains(row.frequencyMHz),
                          (rowBand.mask == V1.Band.laser.mask ? row.frequencyMHz == 0 : row.frequencyMHz > 0) else {
                        throw ReplayError.message("external alert array contains an invalid row")
                    }
                    let identity = "\(rowBand.mask):\(row.frequencyMHz)"
                    guard identities.insert(identity).inserted else {
                        throw ReplayError.message("external alert array contains a duplicate band/frequency identity")
                    }
                    return ReplayAlert(band: rowBand, frequencyMHz: UInt16(row.frequencyMHz),
                        strength: row.strength, direction: rowDirection, isPriority: row.priority)
                }
                if file.laserDisplayOnly == true && alerts.contains(where: { $0.band.mask == V1.Band.laser.mask && !$0.isPriority }) {
                    throw ReplayError.message("a display-only laser must be the display priority")
                }
                timed.append(TimedSample(offset: offsets[index],
                    phase: sample.phaseIndex.map { "external_\($0)" } ?? "external",
                    muted: (sample.muteState ?? "") == mutedWhen, alerts: alerts,
                    laserDisplayOnly: file.laserDisplayOnly == true,
                    detectorVolume: sample.detectorVolume, sourceIndex: index))
                continue
            }
            if file.laserDisplayOnly == true {
                throw ReplayError.message("display-only laser input requires structured alert rows")
            }
            guard (0...8).contains(sample.strength) else {
                throw ReplayError.message("external replay input contains an invalid strength")
            }
            guard let direction = V1.Direction.named(sample.direction) else {
                throw ReplayError.message("external replay input contains an unknown direction")
            }
            guard let sampleBand = sample.band.map(V1.Band.named) ?? band else {
                throw ReplayError.message("external replay input contains an unknown sample band")
            }
            if let phaseIndex = sample.phaseIndex, !(0...9999).contains(phaseIndex) {
                throw ReplayError.message("external replay input contains an invalid phase index")
            }
            let mhz: UInt16
            if let ghz = sample.frequencyGHz, ghz > 0 {
                guard let roundedMHz = Int(exactly: (ghz * 1000.0).rounded()) else {
                    throw ReplayError.message("external replay input contains an invalid frequency")
                }
                mhz = UInt16(clamping: roundedMHz)
            } else {
                mhz = UInt16(clamping: file.frequencyMHz)
            }
            timed.append(TimedSample(
                offset: offsets[index],
                phase: sample.phaseIndex.map { "external_\($0)" } ?? "external",
                muted: (sample.muteState ?? "") == mutedWhen,
                alerts: sample.active == false ? [] : [ReplayAlert(
                    band: sampleBand,
                    frequencyMHz: mhz,
                    strength: sample.strength,
                    direction: direction,
                    isPriority: true
                )],
                detectorVolume: sample.detectorVolume, sourceIndex: index
            ))
        }

        return Encounter(
            origin: .externalInput,
            samples: timed
        )
    }

    /// A deterministic, generated stimulus for demos and routine bench checks.
    /// No capture-derived values or fixture files are involved.
    static func syntheticDemo() -> Encounter {
        let cadence = 1.0 / 3.0
        let count = 72
        let samples = (0..<count).map { index -> TimedSample in
            let phase = index % 24
            let bars = phase < 12 ? 1 + phase * 7 / 11 : 1 + (23 - phase) * 7 / 11
            let direction: V1.Direction
            switch index / 24 {
            case 0: direction = .front
            case 1: direction = .side
            default: direction = .rear
            }
            return TimedSample(
                offset: Double(index) * cadence,
                phase: "demo",
                muted: false,
                alerts: [ReplayAlert(
                    band: .ka,
                    frequencyMHz: 34_700,
                    strength: bars,
                    direction: direction,
                    isPriority: true
                )],
                sourceIndex: index
            )
        }
        return Encounter(
            origin: .syntheticDemo,
            samples: samples
        )
    }

    static func idle() -> Encounter {
        return Encounter(origin: .syntheticDemo, samples: [])
    }

    /// Build relative timing without retaining absolute timestamps.
    private static func makeOffsets(for samples: [EncounterFile.Sample]) throws -> [Double] {
        if samples.allSatisfy({ $0.offsetSeconds != nil }) {
            let offsets = samples.map { $0.offsetSeconds! }
            guard offsets.allSatisfy({ $0.isFinite && $0 >= 0 }),
                  zip(offsets, offsets.dropFirst()).allSatisfy({ $0 <= $1 }) else {
                throw ReplayError.message("external replay input has invalid relative timing")
            }
            return offsets
        }

        let formatter = ISO8601DateFormatter()
        formatter.formatOptions = [.withInternetDateTime]
        let absolute = samples.compactMap { sample -> Double? in
            guard let timestamp = sample.timestamp,
                  let date = formatter.date(from: timestamp) else { return nil }
            return date.timeIntervalSince1970
        }
        guard absolute.count == samples.count, let base = absolute.first else {
            throw ReplayError.message(
                "external replay input needs relative offsets or parseable timestamps"
            )
        }

        var offsets = absolute.map { $0 - base }
        guard offsets.allSatisfy({ $0.isFinite && $0 >= 0 }),
              zip(offsets, offsets.dropFirst()).allSatisfy({ $0 <= $1 }) else {
            throw ReplayError.message("external replay input has invalid timestamp timing")
        }

        // Whole-second exports often contain same-second runs. Spread those
        // samples evenly while preserving genuine gaps.
        var runStart = 0
        while runStart < offsets.count {
            var runEnd = runStart
            while runEnd + 1 < offsets.count && offsets[runEnd + 1] == offsets[runStart] {
                runEnd += 1
            }
            let runLength = runEnd - runStart + 1
            if runLength > 1 {
                let span: Double
                if runEnd + 1 < offsets.count {
                    span = min(1.0, offsets[runEnd + 1] - offsets[runStart])
                } else {
                    span = 1.0
                }
                let step = span / Double(runLength)
                for k in 0..<runLength {
                    offsets[runStart + k] = offsets[runStart] + step * Double(k)
                }
            }
            runStart = runEnd + 1
        }
        return offsets
    }

    /// Re-time the whole input to a fixed cadence (`--rate`).
    func retimed(toHz hz: Double) -> Encounter {
        guard hz > 0 else { return self }
        let step = 1.0 / hz
        let resampled = samples.enumerated().map { index, sample in
            TimedSample(offset: Double(index) * step,
                        phase: sample.phase,
                        muted: sample.muted,
                        alerts: sample.alerts,
                        laserDisplayOnly: sample.laserDisplayOnly,
                        detectorVolume: sample.detectorVolume,
                        detectorMode: sample.detectorMode,
                        scenarioArrowBlink: sample.scenarioArrowBlink,
                        sourceIndex: sample.sourceIndex)
        }
        return Encounter(origin: origin, samples: resampled)
    }

    var strengthHistogram: [(bars: Int, count: Int)] {
        var counts: [Int: Int] = [:]
        for sample in samples {
            guard let priority = sample.priorityAlert else { continue }
            counts[priority.strength, default: 0] += 1
        }
        return counts.sorted { $0.key < $1.key }.map { (bars: $0.key, count: $0.value) }
    }

    var changeIndices: [Int] {
        var result: [Int] = []
        var previous: TimedSample?
        for (index, sample) in samples.enumerated() {
            if previous.map({ sample.hasSameState(as: $0) }) != true {
                result.append(index)
            }
            previous = sample
        }
        return result
    }

    func detectorVolumeCheckpoint(at index: Int) -> DetectorVolumeCheckpoint? {
        guard samples.indices.contains(index),
              let volume = samples[index].detectorVolume else { return nil }
        let previous = index > samples.startIndex ? samples[index - 1].detectorVolume : nil
        guard previous != volume else { return nil }
        return DetectorVolumeCheckpoint(
            replaySecond: Int(samples[index].offset),
            mainVolume: volume.mainVolume,
            muteVolume: volume.muteVolume
        )
    }

    var detectorVolumeCheckpoints: [DetectorVolumeCheckpoint] {
        return samples.indices.compactMap(detectorVolumeCheckpoint(at:))
    }

    func detectorMuteCheckpoint(at index: Int) -> DetectorMuteCheckpoint? {
        guard samples.indices.contains(index) else { return nil }
        let muted = samples[index].muted
        let previous = index > samples.startIndex ? samples[index - 1].muted : false
        guard muted != previous else { return nil }
        return DetectorMuteCheckpoint(
            replaySecond: samples[index].offset,
            muted: muted
        )
    }

    var detectorMuteCheckpoints: [DetectorMuteCheckpoint] {
        return samples.indices.compactMap(detectorMuteCheckpoint(at:))
    }

    func detectorModeCheckpoint(at index: Int) -> DetectorModeCheckpoint? {
        guard samples.indices.contains(index),
              let mode = samples[index].detectorMode else { return nil }
        let previous = index > samples.startIndex ? samples[index - 1].detectorMode : nil
        guard mode != previous else { return nil }
        return DetectorModeCheckpoint(
            replaySecond: Int(samples[index].offset),
            mode: mode
        )
    }

    var detectorModeCheckpoints: [DetectorModeCheckpoint] {
        return samples.indices.compactMap(detectorModeCheckpoint(at:))
    }
}

enum ExternalInputPolicy {
    static func validate(path: String) throws -> URL {
        let url = URL(fileURLWithPath: path).standardizedFileURL.resolvingSymlinksInPath()
        var isDirectory: ObjCBool = false
        guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDirectory),
              !isDirectory.boolValue else {
            throw ReplayError.message("external replay input was not found")
        }
        guard containingGitCheckout(url) == nil else {
            throw ReplayError.message(
                "refusing replay input inside a Git checkout; keep captures in private external storage"
            )
        }
        return url
    }

    static func containingGitCheckout(_ fileURL: URL) -> URL? {
        var directory = fileURL.deletingLastPathComponent()
        while true {
            let marker = directory.appendingPathComponent(".git")
            if FileManager.default.fileExists(atPath: marker.path) {
                return directory
            }
            // Older Foundation URL implementations can represent the parent
            // of "/" as "/.." instead of returning "/" again. Stop at the
            // filesystem root before asking Foundation for another parent.
            if directory.path == "/" { return nil }
            let parent = directory.deletingLastPathComponent()
            if parent.path == directory.path { return nil }
            directory = parent
        }
    }
}

enum ReplayError: Error, CustomStringConvertible {
    case message(String)

    var description: String {
        switch self {
        case .message(let text): return text
        }
    }
}
