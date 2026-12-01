import Foundation
import XCTest
@testable import v1replay

final class V1ReplayEvidenceTests: XCTestCase {
    func testCheckoutSearchStopsAtRootAcrossFoundationURLRepresentations() throws {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent(UUID().uuidString)
        let file = directory.appendingPathComponent("encounter.json")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        try Data().write(to: file)
        defer { try? FileManager.default.removeItem(at: directory) }

        let native = URL(fileURLWithPath: file.path)
            .standardizedFileURL.resolvingSymlinksInPath()
        let legacy = (NSURL(fileURLWithPath: file.path) as URL)
            .standardizedFileURL.resolvingSymlinksInPath()
        XCTAssertNil(ExternalInputPolicy.containingGitCheckout(native))
        XCTAssertNil(ExternalInputPolicy.containingGitCheckout(legacy))

        let marker = directory.appendingPathComponent(".git")
        try FileManager.default.createDirectory(at: marker, withIntermediateDirectories: false)
        XCTAssertEqual(ExternalInputPolicy.containingGitCheckout(native)?.path, directory.path)
        XCTAssertEqual(ExternalInputPolicy.containingGitCheckout(legacy)?.path, directory.path)

        try FileManager.default.removeItem(at: marker)
        XCTAssertTrue(FileManager.default.createFile(atPath: marker.path, contents: Data()))
        XCTAssertEqual(ExternalInputPolicy.containingGitCheckout(native)?.path, directory.path)
        XCTAssertEqual(ExternalInputPolicy.containingGitCheckout(legacy)?.path, directory.path)
    }

    private func legacySamples(_ times: [Double]) -> [[String: Any]] {
        let formatter = ISO8601DateFormatter()
        formatter.formatOptions = [.withInternetDateTime]
        return times.enumerated().map { index, time in
            ["timestamp": formatter.string(from: Date(timeIntervalSinceReferenceDate: time)),
             "strength": 1 + index % 8, "direction": "FRONT",
             "muteState": index == times.count - 1 ? "2" : "0"]
        }
    }

    private func loadExternal(_ samples: [[String: Any]]) throws -> Encounter {
        let input = FileManager.default.temporaryDirectory
            .appendingPathComponent(UUID().uuidString).appendingPathExtension("json")
        defer { try? FileManager.default.removeItem(at: input) }
        let data = try JSONSerialization.data(withJSONObject: [
            "band": "ka", "frequencyMHz": 34_700, "samples": samples
        ])
        try data.write(to: input)
        return try Encounter.loadExternal(path: input.path, mutedWhen: "2")
    }

    func testExternalInputRejectsStrengthOutsideProtocolBarRange() throws {
        for strength in [-1, 9] {
            let samples: [[String: Any]] = [[
                "offsetSeconds": 0.0,
                "strength": strength,
                "direction": "FRONT",
            ]]
            XCTAssertThrowsError(try loadExternal(samples)) { error in
                XCTAssertEqual((error as? ReplayError)?.description,
                               "external replay input contains an invalid strength")
            }
        }
    }

    func testExternalInputRejectsUnknownDirection() throws {
        let samples: [[String: Any]] = [[
            "offsetSeconds": 0.0,
            "strength": 4,
            "direction": "NOT_A_DIRECTION",
        ]]
        XCTAssertThrowsError(try loadExternal(samples)) { error in
            XCTAssertEqual((error as? ReplayError)?.description,
                           "external replay input contains an unknown direction")
        }
    }

    func testExternalPhasesKeepClearAndBandChangesWithoutDetectorCheckpoints() throws {
        let samples: [[String: Any]] = [
            ["offsetSeconds": 0.0, "strength": 6, "direction": "FRONT",
             "active": false, "phaseIndex": 0],
            ["offsetSeconds": 120.0, "strength": 6, "direction": "FRONT",
             "band": "Ka", "frequencyGHz": 34.7, "phaseIndex": 1],
            ["offsetSeconds": 240.0, "strength": 6, "direction": "FRONT",
             "active": false, "phaseIndex": 2],
            ["offsetSeconds": 360.0, "strength": 6, "direction": "FRONT",
             "band": "K", "frequencyGHz": 24.15, "phaseIndex": 3],
        ]
        let encounter = try loadExternal(samples)
        XCTAssertEqual(encounter.samples.map(\.phase), ["external_0", "external_1", "external_2", "external_3"])
        XCTAssertEqual(encounter.samples.map { $0.alerts.count }, [0, 1, 0, 1])
        XCTAssertEqual(encounter.samples[1].priorityAlert?.band.mask, V1.Band.ka.mask)
        XCTAssertEqual(encounter.samples[1].priorityAlert?.frequencyMHz, 34700)
        XCTAssertEqual(encounter.samples[3].priorityAlert?.band.mask, V1.Band.k.mask)
        XCTAssertEqual(encounter.samples[3].priorityAlert?.frequencyMHz, 24150)
        XCTAssertEqual(encounter.changeIndices, [0, 1, 2, 3])
        XCTAssertTrue(encounter.detectorModeCheckpoints.isEmpty)
        XCTAssertTrue(encounter.detectorVolumeCheckpoints.isEmpty)
        XCTAssertTrue(encounter.detectorMuteCheckpoints.isEmpty)
        let control = V1.Session.ControlState(mode: .allBogeys, mainVolume: 4,
            mutedVolume: 0, savedMainVolume: 4, savedMutedVolume: 0)
        let clear = V1.PlaybackPacketPlan(sample: encounter.samples[0], controlState: control,
            displayOn: true, muted: false, blinkBogey: false, blinkArrow: false)
        XCTAssertEqual(clear.emissions.count, 2)
        XCTAssertEqual(clear.emissions[0].bytes[3], 0x43)
        XCTAssertEqual(clear.emissions[0].bytes[5], 0, "clear must be count zero, not a strength-zero alert")
        XCTAssertEqual(clear.emissions[1].bytes[3], 0x31)
    }

    func testExternalPhasesRejectUnknownBandAndInvalidPhaseIdentity() throws {
        for patch: [String: Any] in [["band": "unknown"], ["phaseIndex": -1], ["phaseIndex": 10000]] {
            let sample = ["offsetSeconds": 0.0, "strength": 6, "direction": "FRONT"]
                .merging(patch) { _, replacement in replacement }
            XCTAssertThrowsError(try loadExternal([sample]))
        }
    }

    func testExternalInputRejectsFrequencyConversionOverflow() throws {
        // Both an out-of-range integer conversion and overflow during GHz-to-MHz
        // scaling must be ordinary input errors, not process traps.
        for frequency in [1e16, Double.greatestFiniteMagnitude] {
            XCTAssertThrowsError(try loadExternal([[
                "offsetSeconds": 0.0, "strength": 4, "direction": "FRONT",
                "frequencyGHz": frequency,
            ]])) { error in
                XCTAssertEqual((error as? ReplayError)?.description,
                               "external replay input contains an invalid frequency")
            }
        }
    }

    func testExternalInputPreservesFrequencyRoundingClampingAndFallback() throws {
        let cases: [(Double, UInt16)] = [
            (34.7, 34_700), (34.7006, 34_701), (65.536, 65_535),
            (0, 34_700), (-1, 34_700),
        ]
        for (frequency, expectedMHz) in cases {
            let encounter = try loadExternal([[
                "offsetSeconds": 0.0, "strength": 4, "direction": "FRONT",
                "frequencyGHz": frequency,
            ]])
            XCTAssertEqual(encounter.samples.first?.priorityAlert?.frequencyMHz, expectedMHz)
        }
    }

    func testExternalInputAcceptsStrengthBoundsAndDirectionAliasesWithoutTranslation() throws {
        let cases: [(strength: Int, name: String, direction: V1.Direction)] = [
            (0, "f", .front),
            (8, "FRONT", .front),
            (0, "s", .side),
            (8, "SIDE", .side),
            (0, "r", .rear),
            (8, "REAR", .rear),
        ]
        let control = V1.Session.ControlState(
            mode: .advancedLogic, mainVolume: 4, mutedVolume: 0,
            savedMainVolume: 4, savedMutedVolume: 0
        )

        for testCase in cases {
            let encounter = try loadExternal([[
                "offsetSeconds": 0.0,
                "strength": testCase.strength,
                "direction": testCase.name,
            ]])
            let sample = try XCTUnwrap(encounter.samples.first)
            let alert = try XCTUnwrap(sample.priorityAlert)
            XCTAssertEqual(alert.strength, testCase.strength)
            XCTAssertEqual(alert.direction, testCase.direction)

            let evidence = try XCTUnwrap(
                JSONSerialization.jsonObject(with: encounter.resolvedScenarioEvidenceData())
                    as? [String: Any]
            )
            let evidenceSamples = try XCTUnwrap(evidence["samples"] as? [[String: Any]])
            let evidenceAlerts = try XCTUnwrap(evidenceSamples.first?["alerts"]
                as? [[String: Any]])
            XCTAssertEqual(evidenceAlerts.first?["strength"] as? Int, testCase.strength)
            XCTAssertEqual(evidenceAlerts.first?["direction"] as? String,
                           testCase.direction.label)

            let plan = V1.PlaybackPacketPlan(
                sample: sample,
                controlState: control,
                displayOn: true,
                muted: false,
                blinkBogey: false,
                blinkArrow: false
            )
            let row = try XCTUnwrap(plan.alertTablePackets.first)
            let rawStrength: UInt8 = testCase.strength == 0 ? 0x00 : 0xBD
            XCTAssertEqual(row[8], testCase.direction == .rear ? 0x00 : rawStrength)
            XCTAssertEqual(row[9], testCase.direction == .rear ? rawStrength : 0x00)
            XCTAssertEqual(row[10] & 0xE0, testCase.direction.rawValue)
            XCTAssertEqual(plan.displayPacket[7], testCase.strength == 0 ? 0x00 : 0xFF)
        }
    }

    func testLegacyInputRejectsBackwardsTimesBeforeSpreadingOrCheckpoints() throws {
        for times in [[1.0, 0.0], [0.0, 2.0, 1.0], [0.0, 2.0, 2.0, 1.0]] {
            XCTAssertThrowsError(try loadExternal(legacySamples(times))) { error in
                XCTAssertEqual((error as? ReplayError)?.description,
                               "external replay input has invalid timestamp timing")
            }
        }
    }

    func testLegacyInputPreservesEqualTimeSpreadingGapsAndSampleOrder() throws {
        let cases: [([Double], [Double])] = [
            ([5], [0]),
            ([7, 9, 12], [0, 2, 5]),
            ([4, 4, 4], [0, 1.0 / 3, 2.0 / 3]),
            ([0, 0, 0, 2, 2, 5, 5], [0, 1.0 / 3, 2.0 / 3, 2, 2.5, 5, 5.5])
        ]
        for (times, expected) in cases {
            let encounter = try loadExternal(legacySamples(times))
            XCTAssertEqual(encounter.samples.count, expected.count)
            for (index, sample) in encounter.samples.enumerated() {
                XCTAssertEqual(sample.offset, expected[index], accuracy: 0.000_001)
                XCTAssertEqual(sample.sourceIndex, index)
                XCTAssertEqual(sample.priorityAlert?.strength, 1 + index % 8)
                XCTAssertEqual(sample.muted, index == expected.count - 1)
            }
            XCTAssertEqual(encounter.detectorMuteCheckpoints.count, 1)
            XCTAssertEqual(encounter.detectorMuteCheckpoints.first?.replaySecond, expected.last)
        }
    }

    func testCompleteRelativeOffsetsKeepPrecedenceAndValidation() throws {
        var samples = legacySamples([1, 0])
        samples[0]["offsetSeconds"] = 0.4
        samples[1]["offsetSeconds"] = 0.6
        XCTAssertEqual(try loadExternal(samples).samples.map(\.offset), [0.4, 0.6])

        samples = legacySamples([0, 1])
        samples[0]["offsetSeconds"] = 0.0
        samples[1]["offsetSeconds"] = -1.0
        XCTAssertThrowsError(try loadExternal(samples)) { error in
            XCTAssertEqual((error as? ReplayError)?.description,
                           "external replay input has invalid relative timing")
        }
    }

    func testPartialRelativeOffsetsUseAndValidateTheEntireTimestampSequence() throws {
        var samples = legacySamples([0, 2, 3])
        samples[0]["offsetSeconds"] = 999.0
        samples[2]["offsetSeconds"] = 0.1
        XCTAssertEqual(try loadExternal(samples).samples.map(\.offset), [0, 2, 3])

        samples = legacySamples([1, 0])
        samples[0]["offsetSeconds"] = 0.4
        XCTAssertThrowsError(try loadExternal(samples)) { error in
            XCTAssertEqual((error as? ReplayError)?.description,
                           "external replay input has invalid timestamp timing")
        }
        for timestamp in [nil, "not-a-timestamp"] as [String?] {
            samples = legacySamples([0, 1])
            samples[0]["offsetSeconds"] = 0.4
            samples[1]["timestamp"] = timestamp
            XCTAssertThrowsError(try loadExternal(samples)) { error in
                XCTAssertEqual((error as? ReplayError)?.description,
                               "external replay input needs relative offsets or parseable timestamps")
            }
        }
    }

    func testNotificationEventsJoinRepeatedPayloadsByAssignedSequences() throws {
        let payload = Data("abc".utf8)
        let first = ReplayNotificationIdentity(
            globalTxSequence: 17,
            stimulusSequence: 4,
            emissionOrdinal: 1,
            characteristic: "B2CE",
            payload: payload,
            intendedHostMonotonicNs: 900,
            requestedHostMonotonicNs: 1_000
        )
        let repeated = ReplayNotificationIdentity(
            globalTxSequence: 18,
            stimulusSequence: 5,
            emissionOrdinal: 0,
            characteristic: "B2CE",
            payload: payload,
            requestedHostMonotonicNs: 2_000
        )

        XCTAssertEqual(first.payloadHex, "616263")
        XCTAssertEqual(
            first.payloadSha256,
            "ba7816bf8f01cfea414140de5dae2223"
                + "b00361a396177a9cb410ff61f20015ad"
        )
        XCTAssertEqual(first.payloadFnv1a32, "1A47E90B")
        XCTAssertEqual(fnv1a32Hex(Data()), "811C9DC5")
        XCTAssertEqual(first.payloadSha256, repeated.payloadSha256)
        XCTAssertNotEqual(first.globalTxSequence, repeated.globalTxSequence)

        let requested = first.requestedEvent
        let accepted = first.acceptedEvent(
            attemptedHostMonotonicNs: 1_200,
            hostMonotonicNs: 1_250
        )
        let delayed = first.delayedEvent(
            attemptedHostMonotonicNs: 1_050,
            hostMonotonicNs: 1_100
        )
        let dropped = first.droppedEvent(hostMonotonicNs: 1_200)
        let skipped = first.skippedEvent(hostMonotonicNs: 1_225)
        XCTAssertEqual(requested.state, "notification_requested")
        XCTAssertEqual(accepted.state, "notification_accepted")
        XCTAssertEqual(delayed.state, "notification_delayed")
        XCTAssertEqual(dropped.state, "notification_dropped")
        XCTAssertEqual(skipped.state, "notification_skipped")
        XCTAssertEqual(requested.globalTxSequence, accepted.globalTxSequence)
        XCTAssertEqual(requested.stimulusSequence, 4)
        XCTAssertEqual(requested.emissionOrdinal, 1)
        XCTAssertEqual(requested.intendedHostMonotonicNs, 900)
        XCTAssertEqual(requested.hostMonotonicNs, 1_000)
        XCTAssertNil(requested.attemptedHostMonotonicNs)
        XCTAssertEqual(accepted.attemptedHostMonotonicNs, 1_200)
        XCTAssertEqual(delayed.attemptedHostMonotonicNs, 1_050)
        XCTAssertEqual(accepted.hostMonotonicNs, 1_250)

        for event in [requested, accepted] {
            let line = event.machineEventLine
            XCTAssertTrue(line.hasPrefix("V1REPLAY_EVENT {"))
            let json = String(line.dropFirst("V1REPLAY_EVENT ".count))
            let decoded = try XCTUnwrap(
                JSONSerialization.jsonObject(with: Data(json.utf8)) as? [String: Any]
            )
            XCTAssertEqual(decoded["globalTxSequence"] as? Int, 17)
            XCTAssertEqual(decoded["characteristic"] as? String, "B2CE")
            XCTAssertEqual(decoded["payloadFnv1a32"] as? String, "1A47E90B")
            XCTAssertEqual(decoded["payloadHex"] as? String, "616263")
            XCTAssertEqual(decoded["schemaVersion"] as? Int, 3)
        }
    }

    func testResolvedScenarioEvidenceContainsUsedValuesButNoSourcePath() throws {
        let encounter = Encounter(
            origin: .externalInput,
            samples: [
                TimedSample(
                    offset: 0,
                    phase: "external",
                    muted: false,
                    alerts: [ReplayAlert(
                        band: .ka,
                        frequencyMHz: 34_700,
                        strength: 3,
                        direction: .front,
                        isPriority: true
                    )],
                    sourceIndex: 8
                ),
                TimedSample(
                    offset: 0.25,
                    phase: "external",
                    muted: true,
                    alerts: [ReplayAlert(
                        band: .k,
                        frequencyMHz: 24_150,
                        strength: 5,
                        direction: .rear,
                        isPriority: true
                    )],
                    sourceIndex: 9
                ),
            ]
        )
        let output = FileManager.default.temporaryDirectory
            .appendingPathComponent(UUID().uuidString)
            .appendingPathExtension("json")
        defer { try? FileManager.default.removeItem(at: output) }

        let summary = try encounter.writeResolvedScenarioEvidence(path: output.path)
        let data = try Data(contentsOf: output)
        let decoded = try XCTUnwrap(
            JSONSerialization.jsonObject(with: data) as? [String: Any]
        )
        let samples = try XCTUnwrap(decoded["samples"] as? [[String: Any]])

        XCTAssertEqual(summary.origin, "external")
        XCTAssertEqual(summary.sampleCount, 2)
        XCTAssertEqual(summary.byteCount, data.count)
        XCTAssertEqual(summary.sha256, sha256Hex(data))
        XCTAssertEqual(decoded["origin"] as? String, "external")
        XCTAssertEqual(samples[0]["sourceIndex"] as? Int, 8)
        XCTAssertEqual(samples[1]["offsetSeconds"] as? Double, 0.25)
        XCTAssertNil(decoded["sourcePath"])
        XCTAssertFalse(String(decoding: data, as: UTF8.self).contains(output.path))
        XCTAssertEqual(encounter.uniformCadenceHz, 4.0)
    }

    func testIrregularScenarioHasNoInventedFixedCadence() {
        let samples = [0.0, 0.2, 0.7].enumerated().map { index, offset in
            TimedSample(
                offset: offset,
                phase: "external",
                muted: false,
                alerts: [],
                sourceIndex: index
            )
        }
        XCTAssertNil(Encounter(origin: .externalInput, samples: samples).uniformCadenceHz)
    }

    func testManagedScenarioArgumentsRemainExplicit() {
        let parsed = Arguments([
            "bench",
            "--scenario", "external.json",
            "--scenario-evidence", "resolved.json",
            "--machine-events",
        ])
        XCTAssertEqual(parsed.command, "bench")
        XCTAssertEqual(parsed.optionalString("scenario"), "external.json")
        XCTAssertEqual(parsed.optionalString("scenario-evidence"), "resolved.json")
        XCTAssertTrue(parsed.bool("machine-events"))
        XCTAssertTrue(parsed.positional.isEmpty)
        XCTAssertEqual(
            ArrowBlinkProfile.scenario.sourceLabel(for: .externalInput),
            "resolved_scenario"
        )
        XCTAssertEqual(
            ArrowBlinkProfile.scenario.sourceLabel(for: .syntheticBench),
            "generated_multi_alert_assumption"
        )
    }
}
