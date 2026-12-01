import Foundation

// =============================================================================
// v1replay — a Mac that pretends to be a Valentine One Gen2 over BLE.
//
//   v1replay demo
//   v1replay bench [--scenario /path/outside/git/replay-input.json]
//   v1replay play /path/outside/any/git/replay-input.json
//   v1replay export --synthetic --format lightblue
//   v1replay export --bench --format csv
//   v1replay crib
//   v1replay idle
// =============================================================================

let toolVersion = "1.5.0"

// MARK: - Minimal argument parsing (no external packages: this must build offline)

struct Arguments {
    let command: String
    let positional: [String]
    private let flags: [String: String]

    static let booleanFlags: Set<String> = [
        "loop", "paused", "no-alerts", "always-alerts", "no-wait",
        "no-checksum", "log-packets", "blink-bogey", "blink-arrow", "synthetic", "bench",
        "exit-on-complete", "machine-events", "handshake-only", "reader-qualification", "persistence-coverage",
        "ku-qualification", "photo-label-qualification", "junk-qualification", "quiet-after-complete",
        "profile-controls-qualification", "hide-after-subscribe",
        "help", "h", "version"
    ]

    init(_ argv: [String]) {
        var rest = argv
        var command = "play"
        if let first = rest.first, !first.hasPrefix("-") {
            let known = ["play", "demo", "bench", "export", "crib", "idle", "proxy", "help", "version"]
            if known.contains(first) {
                command = first
                rest.removeFirst()
            }
        }

        var positional: [String] = []
        var flags: [String: String] = [:]
        var index = 0
        while index < rest.count {
            let token = rest[index]
            if token.hasPrefix("--") || (token.hasPrefix("-") && token.count == 2) {
                let key = String(token.drop(while: { $0 == "-" }))
                if Arguments.booleanFlags.contains(key) {
                    flags[key] = "true"
                    index += 1
                } else if index + 1 < rest.count, !rest[index + 1].hasPrefix("--"),
                          rest[index + 1] != "-h" {
                    flags[key] = rest[index + 1]
                    index += 2
                } else {
                    flags[key] = "true"
                    index += 1
                }
            } else {
                positional.append(token)
                index += 1
            }
        }

        self.command = command
        self.positional = positional
        self.flags = flags
    }

    func string(_ key: String, _ fallback: String) -> String { return flags[key] ?? fallback }
    func optionalString(_ key: String) -> String? { return flags[key] }
    func bool(_ key: String) -> Bool { return flags[key] == "true" }
    func double(_ key: String, _ fallback: Double) -> Double {
        guard let raw = flags[key], let value = Double(raw) else { return fallback }
        return value
    }
    func int(_ key: String, _ fallback: Int) -> Int {
        guard let raw = flags[key], let value = Int(raw) else { return fallback }
        return value
    }
}

/// Thread-safe boolean, for the key handler telling the main loop to quit.
final class Flag {
    private let lock = NSLock()
    private var value = false
    func set() { lock.lock(); value = true; lock.unlock() }
    var isSet: Bool { lock.lock(); defer { lock.unlock() }; return value }
}

let args = Arguments(Array(CommandLine.arguments.dropFirst()))
let console = Console()

// MARK: - Shared option construction

func makeHeader() throws -> V1.Header {
    // Targeted replies use the V1→app direction. Historical repository fixture
    // parity remains available only as an explicit host-test option.
    let raw = args.string("header", "v1")
    guard let header = V1.Header.named(raw) else {
        throw ReplayError.message("unknown --header '\(raw)' (use v1 or draft)")
    }
    return header
}

func makeInformationHeader() throws -> V1.Header {
    let raw = args.string("header", "v1")
    guard let header = V1.Header.informationNamed(raw) else {
        throw ReplayError.message("unknown --header '\(raw)' (use v1 or draft)")
    }
    return header
}

func makeVolumeByte() -> UInt8 {
    let raw = args.string("volume", "4,0")
    let parts = raw.split(separator: ",").compactMap { Int($0.trimmingCharacters(in: .whitespaces)) }
    let main = UInt8(clamping: parts.count > 0 ? parts[0] : 4) & 0x0F
    let muted = UInt8(clamping: parts.count > 1 ? parts[1] : 0) & 0x0F
    return (main << 4) | muted
}

func makeVolumePair() -> (UInt8, UInt8) {
    let byte = makeVolumeByte()
    return ((byte >> 4) & 0x0F, byte & 0x0F)
}

func makeMode() throws -> V1.ModeGlyph {
    let raw = args.string("mode", "advanced")
    guard let mode = V1.ModeGlyph.named(raw) else {
        throw ReplayError.message("unknown --mode '\(raw)' (all, logic, advanced, custom, euro)")
    }
    return mode
}

func defaultDetectorStatePath(version: String) -> String {
    let safeVersion = version.map { $0.isNumber ? $0 : "_" }
    let executableDirectory = URL(fileURLWithPath: CommandLine.arguments[0])
        .standardizedFileURL
        .deletingLastPathComponent()
    return executableDirectory
        .appendingPathComponent("detector-state-\(String(safeVersion)).json")
        .path
}

func makeArrowBlinkProfile(benchDefault: Bool) throws -> ArrowBlinkProfile {
    let legacyStress = args.bool("blink-arrow")
    if legacyStress && args.optionalString("blink-profile") != nil {
        throw ReplayError.message("use either --blink-profile or --blink-arrow, not both")
    }
    let raw = legacyStress
        ? ArrowBlinkProfile.stress.rawValue
        : args.string("blink-profile", benchDefault ? "scenario" : "steady")
    guard let profile = ArrowBlinkProfile.named(raw) else {
        throw ReplayError.message(
            "unknown --blink-profile '\(raw)' (use scenario, steady, or stress)"
        )
    }
    return profile
}

func loadEncounter(path selectedPath: String? = nil) throws -> Encounter {
    guard let path = selectedPath ?? args.positional.first else {
        throw ReplayError.message(
            "no external replay input given; use 'v1replay demo' for generated data"
        )
    }
    var encounter = try Encounter.loadExternal(path: path,
                                               mutedWhen: args.string("muted-when", "2"))

    if let bandName = args.optionalString("band") {
        guard let band = V1.Band.named(bandName) else {
            throw ReplayError.message("unknown --band '\(bandName)'")
        }
        let samples = encounter.samples.map { sample in
            let alerts = sample.alerts.map { alert in
                ReplayAlert(band: band,
                            frequencyMHz: alert.frequencyMHz,
                            strength: alert.strength,
                            direction: alert.direction,
                            isPriority: alert.isPriority)
            }
            return TimedSample(offset: sample.offset, phase: sample.phase,
                               muted: sample.muted, alerts: alerts,
                               detectorVolume: sample.detectorVolume,
                               detectorMode: sample.detectorMode,
                               scenarioArrowBlink: sample.scenarioArrowBlink,
                               sourceIndex: sample.sourceIndex)
        }
        encounter = Encounter(origin: encounter.origin, samples: samples)
    }

    let rate = args.double("rate", 0)
    if rate > 0 { encounter = encounter.retimed(toHz: rate) }
    return encounter
}

func validateBenchOptions() throws {
    _ = try makeArrowBlinkProfile(benchDefault: true)
    _ = try parseBenchIdleLeadSeconds(args.optionalString("idle-lead"),
                                     hasExternalScenario: args.optionalString("scenario") != nil)
    let selectedScenarios = [
        args.bool("persistence-coverage"),
        args.bool("reader-qualification"),
        args.bool("ku-qualification"),
        args.bool("photo-label-qualification"),
        args.bool("junk-qualification"),
        args.bool("profile-controls-qualification"),
        args.optionalString("scenario") != nil,
    ].filter { $0 }.count
    if selectedScenarios > 1 {
        throw ReplayError.message(
            "choose only one of --persistence-coverage, --reader-qualification, --ku-qualification, --photo-label-qualification, --junk-qualification, --profile-controls-qualification, or --scenario"
        )
    }
    if args.bool("synthetic") {
        throw ReplayError.message("bench cannot be combined with synthetic")
    }
    if !args.positional.isEmpty {
        throw ReplayError.message("bench external input uses --scenario PATH")
    }
    if args.bool("no-alerts") {
        throw ReplayError.message("bench requires alert-table packets; remove --no-alerts")
    }
    if args.bool("no-wait") {
        throw ReplayError.message("bench waits for display and alert-data readiness; remove --no-wait")
    }
    if args.bool("always-alerts") {
        throw ReplayError.message("bench requires the firmware alert-data readiness handshake; remove --always-alerts")
    }
    if args.optionalString("rate") != nil && args.optionalString("scenario") == nil {
        throw ReplayError.message("--rate requires an external --scenario in bench mode")
    }
}

func makeBenchEncounter() throws -> Encounter {
    if let scenarioPath = args.optionalString("scenario") {
        return try loadEncounter(path: scenarioPath)
    }
    if args.bool("persistence-coverage") { return PersistenceScenario.make() }
    if args.bool("reader-qualification") { return BenchScenario.makeReaderQualification() }
    if args.bool("ku-qualification") { return BenchScenario.makeKuQualification() }
    if args.bool("photo-label-qualification") { return BenchScenario.makePhotoLabelQualification() }
    if args.bool("junk-qualification") { return BenchScenario.makeJunkQualification() }
    if args.bool("profile-controls-qualification") { return ProfileControlsScenario.make() }
    return BenchScenario.make()
}

func parseHandshakeNotificationHoldMilliseconds(
    _ raw: String?,
    bench: Bool,
    handshakeOnly: Bool
) throws -> Int {
    guard let raw else { return 0 }
    guard bench && handshakeOnly else {
        throw ReplayError.message(
            "--handshake-notification-hold-ms is available only with bench --handshake-only"
        )
    }
    guard let value = Int(raw),
          (0..<HandshakeNotificationHoldState.upperBoundMilliseconds).contains(value) else {
        throw ReplayError.message(
            "--handshake-notification-hold-ms must be an integer from 0 through 1999"
        )
    }
    return value
}

func parseBenchIdleLeadSeconds(_ raw: String?, hasExternalScenario: Bool) throws -> Double {
    guard let raw else { return 0 }
    guard hasExternalScenario else {
        throw ReplayError.message("--idle-lead in bench mode requires an external --scenario")
    }
    guard let seconds = Double(raw), seconds.isFinite, (0...30).contains(seconds) else {
        throw ReplayError.message("--idle-lead in bench mode must be 0 through 30 seconds")
    }
    return seconds
}

func parseCommandAckHoldMilliseconds(_ raw: String?, bench: Bool) throws -> Int? {
    guard let raw else { return nil }
    guard bench, let value = Int(raw), (0...10_000).contains(value) else {
        throw ReplayError.message("--command-ack-hold-ms requires bench and an integer from 0 through 10000")
    }
    return value
}

// MARK: - Commands

func runHelp() {
    console.print("""
    \(Ansi.bold)v1replay \(toolVersion)\(Ansi.reset) — drive v1simple with generated or external BLE stimulus

    \(Ansi.bold)USAGE\(Ansi.reset)
      v1replay demo [options]                      play an in-memory synthetic ramp
      v1replay bench [--scenario external.json]    managed replay with built-in or external data
      v1replay play <external.json> [options]      replay private input stored outside Git
      v1replay idle [options]                      advertise and stream idle frames only
      v1replay export --synthetic [options]        print generated packets, no Bluetooth
      v1replay export --bench --format csv         print the expected bench timeline
      v1replay export <external.json> [options]    print external-input packets, no Bluetooth
      v1replay crib                                the packets for a manual LightBlue test
      v1replay help

    \(Ansi.bold)PRIVACY BOUNDARY\(Ansi.reset)
      External replay input is rejected if it is anywhere inside a Git checkout.
      Private input paths are never printed or copied into machine events.
      --scenario-evidence writes only resolved replay values to its requested
      run-artifact path; export output remains stdout only.

    \(Ansi.bold)PLAYBACK\(Ansi.reset)
      --speed <x>          playback rate multiplier (default 1.0)
      --rate <hz>          ignore recorded timing, emit at a fixed cadence
      --loop               replay continuously
      --paused             start paused (step through with 'n')
      --exit-on-complete   stop after one complete replay (for bench automation)
      --quiet-after-complete
                           keep BLE connected but send no idle packets after replay
      --machine-events     emit stable completion events for an external runner
      --scenario <path>    external encounter for managed bench playback
      --persistence-coverage
                           64s ordinary radar sequence for configured persistence;
                           does not change device settings or impose timing limits
      --reader-qualification
                           fixed 68-second X/K/Ka reader exercise for bench
      --ku-qualification   fixed 12-second K/Ka/Ku priority exercise for bench
      --photo-label-qualification
                           fixed 32-second exercise covering all Photo subtype labels
      --junk-qualification fixed 4-second junk-bit and blinking-J transition
      --profile-controls-qualification
                           fixed 89-second box-mute and detector scan-range exercise;
                           requires the documented test profile to be applied
      --scenario-evidence P
                           write path-free resolved scenario JSON as raw evidence
      --handshake-only     runner preflight: one clear alert row, then stay quiet
      --command-ack-hold-ms N
                           bench only: acknowledged B6D4; hold first START ACK (0 = healthy control)
      --handshake-notification-hold-ms N
                           maximum stress hold; second START releases (0...1999; default 0)
      --no-wait            start without waiting for a central to subscribe
      --idle-lead <sec>    idle frames before the encounter (default 3)
                           external bench scenarios may explicitly request 0...30
      --idle-tail <sec>    idle frames after the encounter (default 3)
      --idle-hz <hz>       idle frame cadence (default 3)

      Managed bench playback uses timing and idle periods from the selected
      scenario, and waits for both display subscription and the firmware's
      alert-data request before starting.

    \(Ansi.bold)PROTOCOL\(Ansi.reset)
      --name <string>      advertised local name (default V1G-REPLAY)
      --header <v1|draft>  generated information D8 EA and targeted replies D6 EA;
                           DA E4 reproduces historical fixtures for host tests,
                           but current firmware intentionally rejects it
      --blink-bogey        bogey image2 = 00, matching test_protocol_spec_conformance.
                           Off by default: image1 != image2 switches on the firmware's
                           blink-refresh repaint, the one paint path not driven by parse
      --blink-profile <scenario|steady|stress>
                           synchronized priority band/arrow blink stimulus.
                           Bench defaults to the authored scenario; other modes
                           default to steady.
      --blink-arrow        legacy alias for --blink-profile stress
      --no-checksum        omit outbound checksums; inbound commands stay validated
      --no-alerts          display packets only, no alert table
      --always-alerts      send alert rows without waiting for reqStartAlertData
      --mode <glyph>       initial display mode: all, logic, advanced, custom, euro
      --volume <main,mute> initial current/muted volume (default 4,0)
      --v1-version <ver>   version reported to reqVersion (default 4.1038)
      --state-file <path>  persist detector settings, mode, volume, and sweeps;
                           interactive modes default beside the executable
      --hide-after-subscribe  bench only: hide the upstream advertisement while
                           short notifications have a subscriber; retain its link
      --muted-when <val>   input muteState value that means muted (default 2)
      --band <ka|k|x|ku|laser>   override the input's band
      --log-packets        log every packet in and out

    \(Ansi.bold)EXPORT\(Ansi.reset)
      --format <hex|csv|lightblue>   default hex
      --synthetic                     use the generated demo instead of a file
      --bench                         use the generated bench; CSV is expected state

    \(Ansi.bold)PROXY\(Ansi.reset)  v1replay proxy --capture <file.jsonl>
      Sits between a real V1 and v1simple and logs every frame both ways.
      Connects to the V1 first, then advertises, so v1simple cannot win the
      race to the real unit.
      --capture <path>     JSONL capture file (default v1proxy-<timestamp>.jsonl)
      --tag <text>         label every line, e.g. --tag "cold-connect"
      --v1-name <text>     match the V1 by advertised name instead of service UUID
      --log-packets        also echo every frame to the console
      Timing through the proxy is not meaningful — two links, one radio.

    \(Ansi.bold)KEYS DURING PLAYBACK\(Ansi.reset)
      space  pause / resume        n  step one sample     r  restart
      ]  faster    [  slower        1  reset speed to 1x
      .  next strength change       ,  previous change
      m  cycle mute override        p  toggle display power    q  quit
    """)
}

func runCrib() {
    let presentation = V1.cribPresentationPackets()
    let alertHex = presentation.alert.hexString
    let oneBarHex = presentation.oneBar.hexString
    let sixBarHex = presentation.sixBars.hexString
    let replies = V1.cribReplyPackets(version: "4.1038", main: 4, muted: 0)
    let versionHex = replies.version.hexString
    let volumeHex = replies.allVolume.hexString

    console.print("""
    \(Ansi.bold)LightBlue manual test — V1G-REPLAY\(Ansi.reset)

    Service   \(V1.serviceUUID)
      B2CE  Read, Notify              complete V1 packets up to 20 bytes
      B4E0  Read, Notify              partial transport for packets over 20 bytes
      B6D4  Write Without Response    commands from v1simple
      B8D2  Write Without Response    long commands
      BCE0  Read, Notify              compatibility stub
      BAD4  Write, Write Without Response   alternate commands

    \(Ansi.bold)Notify on B2CE — synthetic Ka 34.700 front, priority\(Ansi.reset)
      \(alertHex)

    \(Ansi.bold)Notify on B2CE — one bar\(Ansi.reset)
      \(oneBarHex)

    \(Ansi.bold)Notify on B2CE — six bars\(Ansi.reset)
      \(sixBarHex)

    \(Ansi.bold)Notify on B2CE — short version reply after reqVersion\(Ansi.reset)
      respVersion    \(versionHex)

    \(Ansi.bold)Notify on B2CE — short all-volume reply after reqAllVolume\(Ansi.reset)
      respAllVolume  \(volumeHex)

    \(Ansi.bold)Framing choices\(Ansi.reset)
    Normal playback uses canonical D8 EA framing for generated display/alert
    information and D6 EA for targeted version and volume replies, all with a
    verified checksum. DA E4 remains available only to reproduce historical
    host fixtures; current firmware rejects that noncanonical framing.

    \(Ansi.bold)Bogey blink stimulus\(Ansi.reset)
    Normal replay uses matching bogey image planes (06 06). --blink-bogey
    selects the draft's differing planes (06 00) and exercises the firmware's
    blink-refresh path.

    `v1replay play` also adds a checksum byte and the V4.1028+ full eight-byte
    display payload (so auxData2 carries current main/muted volume in its
    high/low nibbles, never saved values) — the same 9-byte payload region
    test_protocol_spec_conformance builds. Use --no-checksum for the 14-byte
    draft display form. Normal v4.1038 playback also carries the current mode in
    auxData1; the explicit draft header retains its historical zero. Current
    firmware rejects draft display and alert frames; all live stimuli and direct
    settings replies require their canonical destination, origin, width and
    checksum evidence.

    Use `v1replay export --synthetic --format lightblue` for generated packets.
    """)
}

func playbackPacketPlan(for sample: TimedSample,
                        controlState: V1.Session.ControlState,
                        blinkBogey: Bool,
                        arrowBlinkProfile: ArrowBlinkProfile,
                        header: V1.Header,
                        checksum: Bool,
                        includeAlertTable: Bool) -> V1.PlaybackPacketPlan {
    return V1.PlaybackPacketPlan(
        sample: sample,
        controlState: controlState,
        displayOn: true,
        muted: sample.muted,
        blinkBogey: blinkBogey,
        blinkArrow: arrowBlinkProfile.shouldBlink(sample),
        blinkBand: arrowBlinkProfile.shouldBlink(sample),
        header: header,
        checksum: checksum,
        includeAlertTable: includeAlertTable
    )
}

func characteristicName(for channel: V1.ReplyChannel) -> String {
    switch channel {
    case .displayShort: return "B2CE"
    case .displayLong: return "B4E0"
    }
}

func compactHex(_ packet: [UInt8]) -> String {
    return packet.map { String(format: "%02X", $0) }.joined()
}

func runExport() throws {
    if args.optionalString("out") != nil {
        throw ReplayError.message("file output is disabled; export writes to stdout only")
    }

    let bench = args.bool("bench")
    if args.bool("reader-qualification") && !bench {
        throw ReplayError.message("--reader-qualification export requires --bench")
    }
    if args.bool("persistence-coverage") && !bench {
        throw ReplayError.message("--persistence-coverage export requires --bench")
    }
    if args.bool("ku-qualification") && !bench {
        throw ReplayError.message("--ku-qualification export requires --bench")
    }
    if args.bool("photo-label-qualification") && !bench {
        throw ReplayError.message("--photo-label-qualification export requires --bench")
    }
    if args.bool("junk-qualification") && !bench {
        throw ReplayError.message("--junk-qualification export requires --bench")
    }
    if args.bool("profile-controls-qualification") && !bench {
        throw ReplayError.message("--profile-controls-qualification export requires --bench")
    }
    if bench {
        try validateBenchOptions()
    }

    let encounter: Encounter
    if bench {
        encounter = try makeBenchEncounter()
    } else if args.bool("synthetic") {
        encounter = Encounter.syntheticDemo()
    } else {
        encounter = try loadEncounter()
    }

    let format = args.string("format", "hex")
    if bench {
        guard format == "csv" else {
            throw ReplayError.message("bench export supports only --format csv")
        }
        console.print(BenchScenario.expectedCSV(for: encounter))
        return
    }

    let header = try makeInformationHeader()
    let checksum = !args.bool("no-checksum")
    let mode = try makeMode()
    let (mainVolume, mutedVolume) = makeVolumePair()
    let controlState = V1.Session.ControlState(
        mode: mode,
        mainVolume: mainVolume,
        mutedVolume: mutedVolume,
        savedMainVolume: mainVolume,
        savedMutedVolume: mutedVolume
    )
    let sendAlerts = !args.bool("no-alerts")
    let blinkBogey = args.bool("blink-bogey")
    let arrowBlinkProfile = try makeArrowBlinkProfile(benchDefault: false)
    var lines: [String] = []

    switch format {
    case "csv":
        // Preserve the packet-oriented CSV used by demo and external replay.
        lines.append("offset_s,index,bars,direction,muted,characteristic,packet_hex")
        for sample in encounter.samples {
            let primary = sample.priorityAlert
            let bars = primary?.strength ?? 0
            let direction = primary?.direction.label ?? "NONE"
            let plan = playbackPacketPlan(
                for: sample, controlState: controlState,
                blinkBogey: blinkBogey, arrowBlinkProfile: arrowBlinkProfile,
                header: header, checksum: checksum, includeAlertTable: sendAlerts
            )
            for emission in plan.emissions {
                lines.append(String(format: "%.3f,%d,%d,%@,%@,%@,%@",
                                    sample.offset, sample.sourceIndex, bars, direction,
                                    sample.muted ? "1" : "0",
                                    characteristicName(for: emission.channel),
                                    compactHex(emission.bytes)))
            }
        }

    case "lightblue":
        lines.append("# \(encounter.origin.label) — \(encounter.samples.count) samples, "
                     + String(format: "%.1f", encounter.duration) + "s")
        lines.append("# paste the hex into LightBlue's notify value field, in order")
        var previous: Double = 0
        for sample in encounter.samples {
            let wait = sample.offset - previous
            previous = sample.offset
            let primary = sample.priorityAlert
            let plan = playbackPacketPlan(
                for: sample, controlState: controlState,
                blinkBogey: blinkBogey, arrowBlinkProfile: arrowBlinkProfile,
                header: header, checksum: checksum, includeAlertTable: sendAlerts
            )
            lines.append(String(format: "wait %.3fs", wait))
            let description = primary.map { "\($0.strength) bar(s) \($0.direction.label)" } ?? "idle"
            for emission in plan.emissions {
                var line = characteristicName(for: emission.channel)
                    + " " + compactHex(emission.bytes)
                if emission.kind == .displayFrame {
                    line += "   # " + description
                }
                lines.append(line)
            }
        }

    default:
        for sample in encounter.samples {
            let plan = playbackPacketPlan(
                for: sample, controlState: controlState,
                blinkBogey: blinkBogey, arrowBlinkProfile: arrowBlinkProfile,
                header: header, checksum: checksum, includeAlertTable: sendAlerts
            )
            for emission in plan.emissions {
                lines.append(String(
                    format: "%8.3f  %@  %@", sample.offset,
                    characteristicName(for: emission.channel), emission.bytes.hexString
                ))
            }
        }
    }

    console.print(lines.joined(separator: "\n"))
}

func runPlay(idleOnly: Bool,
             synthetic: Bool = false,
             bench: Bool = false,
             handshakeNotificationHoldMs: Int = 0,
             commandAckHoldMs: Int? = nil,
             ownerProcess: ProcessOwnerGuard? = nil) throws {
    if args.bool("hide-after-subscribe") && !bench {
        throw ReplayError.message("--hide-after-subscribe is available only in bench mode")
    }
    if args.bool("handshake-only") && !bench {
        throw ReplayError.message("--handshake-only is available only in bench mode")
    }
    if !bench && args.optionalString("scenario") != nil {
        throw ReplayError.message("--scenario is available only in bench mode")
    }
    if !bench && args.bool("reader-qualification") {
        throw ReplayError.message("--reader-qualification is available only in bench mode")
    }
    if !bench && args.bool("persistence-coverage") {
        throw ReplayError.message("--persistence-coverage is available only in bench mode")
    }
    if !bench && args.bool("ku-qualification") {
        throw ReplayError.message("--ku-qualification is available only in bench mode")
    }
    if !bench && args.bool("photo-label-qualification") {
        throw ReplayError.message("--photo-label-qualification is available only in bench mode")
    }
    if !bench && args.bool("junk-qualification") {
        throw ReplayError.message("--junk-qualification is available only in bench mode")
    }
    if !bench && args.bool("profile-controls-qualification") {
        throw ReplayError.message("--profile-controls-qualification is available only in bench mode")
    }
    if idleOnly && args.optionalString("scenario-evidence") != nil {
        throw ReplayError.message("--scenario-evidence requires replay playback")
    }
    if bench { try validateBenchOptions() }
    let replyHeader = try makeHeader()
    let informationHeader = try makeInformationHeader()
    let checksum = !args.bool("no-checksum")
    let mode = try makeMode()
    let (mainVolume, mutedVolume) = makeVolumePair()

    let encounter: Encounter
    if idleOnly {
        encounter = Encounter.idle()
    } else if bench {
        encounter = try makeBenchEncounter()
    } else if synthetic {
        encounter = Encounter.syntheticDemo()
    } else {
        encounter = try loadEncounter()
    }
    let resolvedScenarioData = try encounter.resolvedScenarioEvidenceData()
    let resolvedScenarioSha256 = sha256Hex(resolvedScenarioData)
    let scenarioEvidence = try args.optionalString("scenario-evidence").map {
        try encounter.writeResolvedScenarioEvidence(path: $0)
    }

    var peripheralConfig = V1Peripheral.Config()
    peripheralConfig.localName = args.string("name", "V1G-REPLAY")
    peripheralConfig.header = replyHeader
    peripheralConfig.checksum = checksum
    peripheralConfig.version = args.string("v1-version", "4.1038")
    peripheralConfig.mode = mode
    peripheralConfig.mainVolume = mainVolume
    peripheralConfig.mutedVolume = mutedVolume
    if bench {
        // Bench authors X/K/Ka/Laser/Ku alerts. Start with every band enabled
        // (Ku is inverted) and Custom Frequencies off so the historical fixed
        // scenario remains intact until V1Simple writes a profile.
        peripheralConfig.userBytes = [0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF]
    }
    peripheralConfig.logPackets = args.bool("log-packets")
    peripheralConfig.handshakeNotificationHoldMs = handshakeNotificationHoldMs
    peripheralConfig.commandAckHoldMs = commandAckHoldMs
    peripheralConfig.hideAfterSubscribe = args.bool("hide-after-subscribe")

    let statePath = args.optionalString("state-file")
        ?? (bench ? nil : defaultDetectorStatePath(version: peripheralConfig.version))
    let detectorStateStore = statePath.map(V1DetectorStateStore.init(path:))
    var restoredDetectorState = false
    if let detectorStateStore,
       let saved = try detectorStateStore.load(expectedVersion: peripheralConfig.version) {
        var sessionConfig = V1.Session.Config()
        sessionConfig.version = peripheralConfig.version
        try V1.Session.applyPersistentState(saved, to: &sessionConfig)
        peripheralConfig.mode = sessionConfig.mode
        peripheralConfig.mainVolume = sessionConfig.mainVolume
        peripheralConfig.mutedVolume = sessionConfig.mutedVolume
        peripheralConfig.savedMainVolume = sessionConfig.savedMainVolume
        peripheralConfig.savedMutedVolume = sessionConfig.savedMutedVolume
        peripheralConfig.userBytes = sessionConfig.userBytes
        peripheralConfig.sweepDefinitions = sessionConfig.sweepDefinitions
        restoredDetectorState = true
    }

    var playerOptions = Player.Options()
    playerOptions.speed = args.double("speed", 1.0)
    playerOptions.loop = args.bool("loop")
    playerOptions.startPaused = args.bool("paused")
    playerOptions.sendAlerts = !args.bool("no-alerts")
    playerOptions.requireStartAlertData = !args.bool("always-alerts")
    playerOptions.waitForSubscribe = !args.bool("no-wait")
    playerOptions.waitForAlertData = bench
    playerOptions.idleLead = bench
        ? try parseBenchIdleLeadSeconds(args.optionalString("idle-lead"),
                                        hasExternalScenario: args.optionalString("scenario") != nil)
        : (idleOnly ? 0 : args.double("idle-lead", 3.0))
    playerOptions.idleTail = (idleOnly || bench) ? 0 : args.double("idle-tail", 3.0)
    playerOptions.idleHz = args.double("idle-hz", 3.0)
    playerOptions.header = informationHeader
    playerOptions.checksum = checksum
    playerOptions.blinkBogey = args.bool("blink-bogey")
    playerOptions.arrowBlinkProfile = try makeArrowBlinkProfile(benchDefault: bench)
    playerOptions.handshakeOnly = args.bool("handshake-only")
    playerOptions.quietAfterComplete = args.bool("quiet-after-complete")

    // Banner
    console.print("")
    console.print("\(Ansi.bold)v1replay \(toolVersion)\(Ansi.reset)  —  pretending to be a Valentine One Gen2")
    console.print("\(Ansi.dim)service  \(V1.serviceUUID)\(Ansi.reset)")
    console.print("\(Ansi.dim)name     \(peripheralConfig.localName)   info \(String(format: "%02X %02X", informationHeader.dest, informationHeader.origin(checksum: checksum)))   replies \(String(format: "%02X %02X", replyHeader.dest, replyHeader.origin(checksum: checksum)))   checksum \(checksum ? "on" : "off")\(Ansi.reset)")
    if detectorStateStore != nil {
        console.print("\(Ansi.dim)state    \(restoredDetectorState ? "restored" : "factory seed") — durable detector storage enabled\(Ansi.reset)")
    }
    // State the blink plane out loud: it decides whether the firmware's
    // blink-refresh repaint runs, so a bench log has to say which stimulus
    // produced it before it can be compared with a native replay.
    console.print("\(Ansi.dim)bogey    "
                  + (playerOptions.blinkBogey
                     ? "06 00 — blink plane ON, blink-refresh repaint engaged"
                     : "06 06 — steady, paint stays parse-driven")
                  + "\(Ansi.reset)")
    let arrowBlinkSamples = playerOptions.arrowBlinkProfile.sampleCount(in: encounter)
    let arrowBlinkSource = playerOptions.arrowBlinkProfile.sourceLabel(for: encounter.origin)
    console.print("\(Ansi.dim)arrow   \(playerOptions.arrowBlinkProfile.rawValue) — "
                  + "\(arrowBlinkSamples)/\(encounter.samples.count) samples, "
                  + "source \(arrowBlinkSource)"
                  + "\(Ansi.reset)")
    if !idleOnly {
        let histogram = encounter.strengthHistogram
            .map { "\($0.bars)→\($0.count)" }
            .joined(separator: "  ")
        console.print("\(Ansi.dim)input    \(encounter.origin.label)  \(encounter.samples.count) samples  "
                      + String(format: "%.0fs", encounter.duration)
                      + "\(Ansi.reset)")
        console.print("\(Ansi.dim)bars     \(histogram)\(Ansi.reset)")
    }
    console.print("\(Ansi.dim)keys     space pause · n step · r restart · [ ] speed · . next change · m mute · q quit\(Ansi.reset)")
    console.print("")

    let machineEvents = args.bool("machine-events")
    let notificationEventHandler: ((ReplayNotificationEvent) -> Void)? =
        machineEvents ? { event in console.print(event.machineEventLine) } : nil
    let peripheral = V1Peripheral(
        config: peripheralConfig,
        onNotificationEvent: notificationEventHandler
    )
    peripheral.onPersistentStateChange = { state in
        detectorStateStore?.save(state)
    }
    if machineEvents {
        peripheral.onCommandAckFaultEvent = { console.print($0.machineEventLine) }
        peripheral.onDetectorCommandEvent = { console.print($0.machineEventLine) }
    }
    detectorStateStore?.save(peripheral.persistentState)
    let player = Player(encounter: encounter, peripheral: peripheral, options: playerOptions)

    peripheral.onLog = { message in console.log("\(Ansi.cyan)ble\(Ansi.reset)  \(message)") }
    peripheral.onMuteCommand = { muted in
        let receivedAtNs = hostMonotonicNanoseconds()
        player.setMuteOverride(muted)
        if machineEvents {
            console.print(ReplayMuteCommandEvent(
                muted: muted, hostMonotonicNs: receivedAtNs).machineEventLine)
        }
        console.log("\(Ansi.cyan)ble\(Ansi.reset)  v1simple asked for mute \(muted ? "ON" : "OFF")")
    }
    peripheral.onDisplayPowerCommand = { on in
        player.setDisplayOn(on)
        console.log("\(Ansi.cyan)ble\(Ansi.reset)  v1simple asked for display \(on ? "ON" : "OFF")")
    }
    let sessionTransportEvents = machineEvents
        ? BooleanMachineEventEmitter { active in
            console.print("V1REPLAY_EVENT {\"state\":\"session_transport\","
                          + "\"active\":\(active ? "true" : "false")}")
        }
        : nil
    if machineEvents {
        peripheral.onStateChange = {
            sessionTransportEvents?.emit(peripheral.sessionTransportActive)
            console.print(peripheral.advertisingStateEvent.machineEventLine)
            if playerOptions.handshakeOnly {
                let active = peripheral.handshakeTransportActive
                console.print("V1REPLAY_EVENT {\"state\":\"handshake_transport\","
                              + "\"active\":\(active ? "true" : "false")}")
            }
        }
        sessionTransportEvents?.emit(peripheral.sessionTransportActive)
        console.print(peripheral.advertisingStateEvent.machineEventLine)
    }
    if machineEvents && !idleOnly {
        player.onDetectorVolumeCheckpoint = { checkpoint in
            console.print(checkpoint.machineEventLine)
        }
    }
    if machineEvents && !idleOnly {
        player.onDetectorMuteCheckpoint = { checkpoint in
            console.print(checkpoint.machineEventLine)
        }
    }
    if machineEvents && !idleOnly {
        player.onDetectorModeCheckpoint = { checkpoint in
            console.print(checkpoint.machineEventLine)
        }
    }
    if machineEvents && !idleOnly {
        player.onStimulusRequested = { stimulus in
            console.print(stimulus.machineEventLine)
        }
    }
    if machineEvents, let scenarioEvidence {
        console.print(scenarioEvidence.machineEventLine)
    }
    if machineEvents && !idleOnly {
        console.print(ReplayConfiguredEvent(
            blinkProfile: playerOptions.arrowBlinkProfile.rawValue,
            blinkSource: arrowBlinkSource,
            blinkSamples: arrowBlinkSamples,
            totalSamples: encounter.samples.count,
            durationSeconds: encounter.duration,
            cadenceHz: encounter.uniformCadenceHz,
            scenarioOrigin: encounter.origin.evidenceName,
            scenarioSha256: resolvedScenarioSha256
        ).machineEventLine)
    }
    player.onLog = { message in
        console.log("\(Ansi.blue)play\(Ansi.reset) \(message)")
        if machineEvents && message.hasPrefix("Replay complete —") {
            console.print("V1REPLAY_EVENT {\"state\":\"complete\"}")
        } else if machineEvents && message.hasPrefix("Handshake-only ready —") {
            console.print("V1REPLAY_EVENT {\"state\":\"handshake_ready\"}")
        }
    }
    peripheral.onHandshakeClearDelivered = {
        player.handshakeOnlyClearDelivered()
    }
    peripheral.onStartAlertData = {
        player.ensureHandshakeOnlyClear()
    }
    player.onReplayStarted = { hostMonotonicSeconds in
        if machineEvents && !idleOnly {
            console.print("V1REPLAY_EVENT {\"state\":\"replay_started\","
                          + "\"hostMonotonicSeconds\":\(hostMonotonicSeconds)}")
        }
    }

    let quit = Flag()
    let signalMonitor = GracefulSignalMonitor { quit.set() }
    defer { signalMonitor.cancel() }
    let exitOnComplete = args.bool("exit-on-complete")
    console.enableRawMode()
    console.onKey = { key in
        switch key {
        case " ": player.togglePause()
        case "n": player.step()
        case "r": player.restart(); console.log("\(Ansi.blue)play\(Ansi.reset) restart")
        case "]": player.nudgeSpeed(2.0)
        case "[": player.nudgeSpeed(0.5)
        case "1": player.setSpeed(1.0)
        case ".": player.jumpToNextChange()
        case ",": player.jumpToPreviousChange()
        case "m": player.toggleMuteOverride()
        case "p":
            player.toggleDisplayPower()
            console.log("\(Ansi.blue)play\(Ansi.reset) display power "
                        + (player.snapshot.displayOn ? "ON" : "OFF (V1 dark mode)"))
        case "q", "\u{03}", "\u{04}": quit.set()
        default: break
        }
    }
    console.startKeyLoop()

    player.start()

    var warnedAboutPower = false
    let startedAt = nowSeconds()

    while !quit.isSet {
        if let ownerProcess, !ownerProcess.isDirectParent() {
            quit.set()
            continue
        }
        let snapshot = player.snapshot
        if exitOnComplete && snapshot.phase == .finished {
            quit.set()
            continue
        }
        let connection: String
        if peripheral.subscriberCount > 0 {
            var parts: [String] = []
            parts.append(peripheral.displaySubscribed ? "\(Ansi.green)B2CE\(Ansi.reset)" : "\(Ansi.dim)B2CE\(Ansi.reset)")
            parts.append(peripheral.longSubscribed ? "\(Ansi.green)B4E0\(Ansi.reset)" : "\(Ansi.dim)B4E0\(Ansi.reset)")
            parts.append(peripheral.alertDataRequested ? "\(Ansi.green)alerts\(Ansi.reset)" : "\(Ansi.dim)alerts\(Ansi.reset)")
            connection = parts.joined(separator: " ")
        } else if peripheral.isAdvertising {
            connection = "\(Ansi.dim)advertising\(Ansi.reset)"
        } else {
            connection = "\(Ansi.dim)starting\(Ansi.reset)"
        }

        var muteTag = ""
        if let override = snapshot.muteOverride {
            muteTag = override ? "  \(Ansi.yellow)MUTE\(Ansi.reset)" : "  \(Ansi.dim)unmuted\(Ansi.reset)"
        }

        let progress = idleOnly
            ? "idle"
            : "\(Console.clock(snapshot.elapsed))/\(Console.clock(snapshot.duration))  \(snapshot.index)/\(snapshot.total)"

        console.setStatus(String(format: "%@ %d  │  %@  │  %.2f×  │  %@  │  tx %d%@  │  %@",
                                 Console.barMeter(snapshot.bars),
                                 snapshot.bars,
                                 progress,
                                 snapshot.speed,
                                 snapshot.phase.rawValue,
                                 snapshot.packetsSent,
                                 muteTag,
                                 connection))

        if !warnedAboutPower, !peripheral.isPoweredOn, nowSeconds() - startedAt > 4 {
            warnedAboutPower = true
            console.log("\(Ansi.yellow)warn\(Ansi.reset) Bluetooth is not powered on for this process. "
                        + "If macOS never prompted, grant Bluetooth to your terminal in "
                        + "System Settings → Privacy & Security → Bluetooth, then run it again.")
        }

        Thread.sleep(forTimeInterval: ownerProcess == nil
                     ? 0.1
                     : ProcessOwnerGuard.pollIntervalSeconds)
    }

    player.stop()
    peripheral.stop { sessionTransportActive in
        guard machineEvents else { return }
        console.print(
            StoppingMachineEvent(sessionTransportActive: sessionTransportActive).line
        )
    }
    try detectorStateStore?.flush()
    console.clearStatus()
    sessionTransportEvents?.emit(false)
    if machineEvents {
        console.print("V1REPLAY_EVENT {\"state\":\"stopped\"}")
    }
    console.restore()
    console.print("Stopped. \(player.snapshot.packetsSent) packets sent, "
                  + "\(peripheral.commandsReceived) commands received, "
                  + "\(peripheral.notifiesDropped) notifications dropped.")
}

// MARK: - Proxy

/// Thread-safe counter for the status line.
final class Counter {
    private let lock = NSLock()
    private var value = 0
    func bump() { lock.lock(); value += 1; lock.unlock() }
    var count: Int { lock.lock(); defer { lock.unlock() }; return value }
}

func defaultCapturePath() -> String {
    let formatter = DateFormatter()
    formatter.dateFormat = "yyyyMMdd_HHmmss"
    formatter.locale = Locale(identifier: "en_US_POSIX")
    return "v1proxy-\(formatter.string(from: Date())).jsonl"
}

func runProxy() throws {
    let capturePath = args.optionalString("capture") ?? defaultCapturePath()
    let tag = args.optionalString("tag")
    let verbose = args.bool("log-packets")
    let log = try PacketLog(path: capturePath, tag: tag)

    var peripheralConfig = V1Peripheral.Config()
    peripheralConfig.localName = args.string("name", "V1G-REPLAY")
    peripheralConfig.deferAdvertising = true

    console.print("\(Ansi.bold)v1replay \(toolVersion)\(Ansi.reset)  —  proxy: real V1 ↔ Mac ↔ v1simple")
    console.print("\(Ansi.dim)capture  \(capturePath)\(Ansi.reset)")
    if let tag = tag { console.print("\(Ansi.dim)tag      \(tag)\(Ansi.reset)") }
    console.print("\(Ansi.dim)note     timing through the proxy is not meaningful — semantics only\(Ansi.reset)")
    console.print("\(Ansi.dim)keys     q quit\(Ansi.reset)")
    console.print("")

    let peripheral = V1Peripheral(config: peripheralConfig)
    let central = V1ProxyCentral(
        config: V1ProxyCentral.Config(nameFilter: args.optionalString("v1-name"),
                                      excludeName: peripheralConfig.localName),
        queue: peripheral.queue
    )

    let fromV1 = Counter()
    let toV1 = Counter()

    peripheral.onLog = { message in console.log("\(Ansi.cyan)dut\(Ansi.reset)  \(message)") }
    central.onLog = { message in console.log("\(Ansi.green)v1\(Ansi.reset)   \(message)") }

    // Real V1 → capture → v1simple.
    central.onNotify = { uuid, bytes in
        log.record(direction: "v1->dut", characteristic: uuid, bytes: bytes)
        fromV1.bump()
        peripheral.forward(bytes, toCharacteristicUUID: uuid)
        if verbose {
            console.log("\(Ansi.green)v1\(Ansi.reset)   → \(V1Peripheral.shortName(uuid)) \(bytes.hexString)")
        }
    }

    // v1simple → capture → real V1. Returning true suppresses the emulator.
    peripheral.onRawWrite = { uuid, bytes in
        log.record(direction: "dut->v1", characteristic: uuid, bytes: bytes)
        toV1.bump()
        central.write(bytes, to: uuid)
        if verbose {
            console.log("\(Ansi.cyan)dut\(Ansi.reset)  ← \(V1Peripheral.shortName(uuid)) \(bytes.hexString)")
        }
        return true
    }

    var dutSubscribed = false
    peripheral.onStateChange = { [weak peripheral] in
        let subscribed = (peripheral?.subscriberCount ?? 0) > 0
        if subscribed != dutSubscribed {
            log.resetReassembly(direction: "dut->v1")
            dutSubscribed = subscribed
        }
    }

    central.onConnected = { name, characteristics in
        log.resetReassembly()
        log.note("v1_connected", ["name": name, "characteristics": characteristics])
        console.log("\(Ansi.green)v1\(Ansi.reset)   connected — advertising to v1simple now")
        peripheral.beginAdvertising()
    }
    central.onDisconnected = { name in
        log.resetReassembly()
        log.note("v1_disconnected", ["name": name ?? ""])
    }

    log.note("proxy_start", ["tool": toolVersion, "localName": peripheralConfig.localName])

    let quit = Flag()
    let signalMonitor = GracefulSignalMonitor { quit.set() }
    defer { signalMonitor.cancel() }
    console.enableRawMode()
    console.onKey = { key in
        switch key {
        case "q", "\u{03}", "\u{04}": quit.set()
        default: break
        }
    }
    console.startKeyLoop()

    let startedAt = nowSeconds()
    var warnedAboutPower = false

    while !quit.isSet {
        let link = central.isConnected
            ? "\(Ansi.green)V1 linked\(Ansi.reset) (\(central.subscriptions) notify)"
            : "\(Ansi.yellow)waiting for V1\(Ansi.reset)"
        let dut = peripheral.subscriberCount > 0
            ? "\(Ansi.green)v1simple linked\(Ansi.reset)"
            : (peripheral.isAdvertising ? "advertising" : "idle")

        console.setStatus(String(format: "%@  │  %@  │  v1→dut %d  │  dut→v1 %d  │  %@",
                                 link,
                                 dut,
                                 fromV1.count,
                                 toV1.count,
                                 Console.clock(nowSeconds() - startedAt)))

        if !warnedAboutPower, !peripheral.isPoweredOn, nowSeconds() - startedAt > 4 {
            warnedAboutPower = true
            console.log("\(Ansi.yellow)warn\(Ansi.reset) Bluetooth is not powered on for this process. "
                        + "If macOS never prompted, grant Bluetooth to your terminal in "
                        + "System Settings → Privacy & Security → Bluetooth, then run it again.")
        }

        Thread.sleep(forTimeInterval: 0.1)
    }

    log.note("proxy_stop", ["framesFromV1": String(fromV1.count), "framesToV1": String(toV1.count)])
    log.close()
    central.stop()
    peripheral.stop()
    console.clearStatus()
    console.restore()
    console.print("Stopped. \(fromV1.count) notifications from the V1, "
                  + "\(toV1.count) commands from v1simple.")
    console.print("Capture: \(capturePath)")
}

// MARK: - Dispatch

// Informational requests must finish before command validation or active handlers.
if args.command == "help" || args.bool("help") || args.bool("h") {
    runHelp()
    exit(0)
}
if args.command == "version" || args.bool("version") {
    console.print("v1replay \(toolVersion)")
    exit(0)
}

do {
    let ownerProcess = try parseProcessOwnerGuard(
        args.optionalString("owner-pid"),
        command: args.command
    )
    let handshakeNotificationHoldMs = try parseHandshakeNotificationHoldMilliseconds(
        args.optionalString("handshake-notification-hold-ms"),
        bench: args.command == "bench",
        handshakeOnly: args.bool("handshake-only")
    )
    let commandAckHoldMs = try parseCommandAckHoldMilliseconds(
        args.optionalString("command-ack-hold-ms"), bench: args.command == "bench"
    )
    if commandAckHoldMs != nil && handshakeNotificationHoldMs > 0 {
        throw ReplayError.message("command ACK and handshake notification faults must run separately")
    }
    switch args.command {
    case "crib":
        runCrib()
    case "export":
        try runExport()
    case "demo":
        try runPlay(idleOnly: false, synthetic: true)
    case "bench":
        try runPlay(
            idleOnly: false,
            bench: true,
            handshakeNotificationHoldMs: handshakeNotificationHoldMs,
            commandAckHoldMs: commandAckHoldMs,
            ownerProcess: ownerProcess
        )
    case "idle":
        try runPlay(idleOnly: true, ownerProcess: ownerProcess)
    case "proxy":
        try runProxy()
    default:
        if args.positional.isEmpty {
            runHelp()
        } else {
            try runPlay(idleOnly: false)
        }
    }
} catch let error as ReplayError {
    console.restore()
    FileHandle.standardError.write(Data(("v1replay: " + error.description + "\n").utf8))
    exit(2)
} catch {
    console.restore()
    FileHandle.standardError.write(Data(("v1replay: " + error.localizedDescription + "\n").utf8))
    exit(2)
}
