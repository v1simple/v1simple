import Foundation
import XCTest
@testable import v1replay

final class V1ExternalMultipleAlertTests: XCTestCase {
    private func row(_ frequency: Int = 34_700, band: String = "Ka",
                     bars: Int = 6, direction: String = "FRONT",
                     priority: Bool = true) -> [String: Any] {
        ["band": band, "frequencyMHz": frequency, "strength": bars,
         "direction": direction, "priority": priority]
    }

    private func load(_ samples: [[String: Any]], laserDisplayOnly: Bool? = nil) throws -> Encounter {
        let path = FileManager.default.temporaryDirectory
            .appendingPathComponent(UUID().uuidString).appendingPathExtension("json")
        defer { try? FileManager.default.removeItem(at: path) }
        var input: [String: Any] = ["band": "Ka", "frequencyMHz": 34_700, "samples": samples]
        if let laserDisplayOnly { input["laserDisplayOnly"] = laserDisplayOnly }
        try JSONSerialization.data(withJSONObject: input).write(to: path)
        return try Encounter.loadExternal(path: path.path, mutedWhen: "on")
    }

    private func sample(_ alerts: Any, offset: Double = 0, phase: Int = 0) -> [String: Any] {
        ["offsetSeconds": offset, "phaseIndex": phase, "muteState": "off", "alerts": alerts]
    }

    private func payload(_ bytes: [UInt8], file: StaticString = #filePath,
                         line: UInt = #line) -> [UInt8] {
        XCTAssertEqual(bytes.first, 0xAA, file: file, line: line)
        XCTAssertEqual(bytes.last, 0xAB, file: file, line: line)
        XCTAssertEqual(Int(bytes[4]), bytes.count - 6, file: file, line: line)
        XCTAssertEqual(bytes.dropLast(2).reduce(UInt8(0), &+), bytes[bytes.count - 2], file: file, line: line)
        return Array(bytes[5..<(bytes.count - 2)])
    }

    func testArrayPreservesTwoIndependentRowsAndOnePriorityDisplay() throws {
        let encounter = try load([sample([
            row(), row(34_850, bars: 3, direction: "REAR", priority: false),
        ])])
        let observed = try XCTUnwrap(encounter.samples.first)
        XCTAssertEqual(observed.alerts.map(\.frequencyMHz), [34_700, 34_850])
        XCTAssertEqual(observed.alerts.map(\.isPriority), [true, false])
        XCTAssertEqual(observed.alerts.map(\.direction), [.front, .rear])
        let control = V1.Session.ControlState(mode: .advancedLogic, mainVolume: 4,
            mutedVolume: 0, savedMainVolume: 4, savedMutedVolume: 0)
        let plan = V1.PlaybackPacketPlan(sample: observed, controlState: control,
            displayOn: true, muted: false, blinkBogey: false, blinkArrow: false)
        XCTAssertEqual(plan.emissions.map { $0.bytes[3] }, [0x43, 0x43, 0x31])
        XCTAssertEqual(payload(plan.alertTablePackets[0]), [0x12, 0x87, 0x8C, 0xAF, 0, 0x22, 0x80])
        XCTAssertEqual(payload(plan.alertTablePackets[1]), [0x22, 0x88, 0x22, 0, 0x9A, 0x82, 0])
        let display = payload(plan.displayPacket)
        XCTAssertEqual(Array(display.prefix(2)), [0x5B, 0x5B])
        XCTAssertEqual(display[3] & 0xE0, 0x20, "ID31 describes the priority, not a union of both directions")
        XCTAssertEqual(display[3] & 0x0F, 0x02)
    }

    func testHeldRowsCanReorderHandoffAndRetireWithoutChangingIdentity() throws {
        let front = row()
        let rear = row(34_850, bars: 3, direction: "REAR", priority: false)
        let weakFront = row(34_700, bars: 3, priority: false)
        let strongRear = row(34_850, bars: 6, direction: "REAR")
        let tables: [[[String: Any]]] = [[], [front], [front, rear], [rear, front],
                                        [strongRear, weakFront], [strongRear], []]
        let encounter = try load(tables.enumerated().map { sample($0.element,
            offset: Double($0.offset) * 120, phase: $0.offset) })
        XCTAssertEqual(encounter.changeIndices, Array(0...6))
        XCTAssertEqual(encounter.samples.map { $0.alerts.count }, [0, 1, 2, 2, 2, 1, 0])
        XCTAssertEqual(encounter.samples[3].priorityAlert?.frequencyMHz, 34_700)
        XCTAssertEqual(encounter.samples[4].priorityAlert?.frequencyMHz, 34_850)
        XCTAssertEqual(encounter.samples[4].priorityAlert?.direction, .rear)
        XCTAssertTrue(encounter.detectorModeCheckpoints.isEmpty)
        XCTAssertTrue(encounter.detectorMuteCheckpoints.isEmpty)
        XCTAssertTrue(encounter.detectorVolumeCheckpoints.isEmpty)
        let evidence = try XCTUnwrap(JSONSerialization.jsonObject(with: encounter.resolvedScenarioEvidenceData()) as? [String: Any])
        let samples = try XCTUnwrap(evidence["samples"] as? [[String: Any]])
        let alerts = try XCTUnwrap(samples[3]["alerts"] as? [[String: Any]])
        XCTAssertEqual(alerts.map { $0["frequencyMHz"] as? Int }, [34_850, 34_700])
        XCTAssertEqual(alerts.map { $0["priority"] as? Bool }, [false, true])
    }

    func testEmptyArrayAndThreeUniqueAlertsHaveExplicitCounts() throws {
        let encounter = try load([sample([]), sample([row(),
            row(34_850, direction: "REAR", priority: false),
            row(10_525, band: "X", direction: "SIDE", priority: false)], offset: 1)])
        XCTAssertTrue(encounter.samples[0].alerts.isEmpty)
        XCTAssertEqual(encounter.samples[1].alerts.count, 3)
    }

    func testArrayRejectsMalformedAmbiguousAndUnsupportedRows() throws {
        let secondary = row(34_850, direction: "REAR", priority: false)
        let duplicateAlias = row(34_700, band: "ka", direction: "REAR", priority: false)
        var missing = row()
        missing.removeValue(forKey: "frequencyMHz")
        let rowPatches: [[String: Any]] = [
            ["band": "unknown"], ["direction": "unknown"], ["frequencyMHz": -1],
            ["frequencyMHz": 65_536], ["frequencyMHz": 0], ["strength": -1], ["strength": 9],
            ["frequencyMHz": true], ["priority": 1], ["priority": "true"],
            ["junk": false], ["photoType": 0],
        ]
        let invalidArrays: [Any] = [NSNull(), ["not": "an array"], [row(), secondary, secondary, secondary],
                                   [secondary], [row(), row(34_850)], [row(), duplicateAlias], [missing]]
            + rowPatches.map { [row().merging($0) { _, replacement in replacement }] }
        for invalid in invalidArrays {
            XCTAssertThrowsError(try load([sample(invalid)]))
        }
        for scalar: [String: Any] in [["active": false], ["strength": 6], ["direction": "FRONT"],
                                     ["band": "Ka"], ["frequencyGHz": 34.7], ["active": NSNull()]] {
            XCTAssertThrowsError(try load([sample([row()]).merging(scalar) { _, replacement in replacement }]))
        }
    }

    func testLaserZeroIsPositiveAlertAndLegacyScalarBranchIsPreserved() throws {
        let laser = try load([sample([row(0, band: "Laser", bars: 8)])])
        XCTAssertEqual(laser.samples[0].alerts.count, 1)
        XCTAssertEqual(laser.samples[0].priorityAlert?.frequencyMHz, 0)
        XCTAssertEqual(laser.samples[0].priorityAlert?.band.mask, V1.Band.laser.mask)
        XCTAssertThrowsError(try load([sample([row(1, band: "Laser", bars: 8)])]))
        let old = try load([["offsetSeconds": 0, "strength": 6, "direction": "FRONT", "active": false],
                            ["offsetSeconds": 1, "strength": 3, "direction": "r", "frequencyGHz": 34.850]])
        XCTAssertEqual(old.samples.map { $0.alerts.count }, [0, 1])
        XCTAssertEqual(old.samples[1].priorityAlert?.frequencyMHz, 34_850)
        XCTAssertEqual(old.samples[1].priorityAlert?.direction, .rear)
        XCTAssertEqual(old.samples[1].priorityAlert?.isPriority, true)
    }

    func testExistingSessionFilterCanRetirePriorityAndPromoteRemainingRow() throws {
        let loaded = try load([sample([row(), row(24_125, band: "K", direction: "REAR", priority: false)])])
        var config = V1.Session.Config()
        config.userBytes = [0x7F, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF]
        let projected = V1.Session(config: config).projectedSample(loaded.samples[0])
        XCTAssertEqual(projected.alerts.count, 1)
        XCTAssertEqual(projected.priorityAlert?.frequencyMHz, 24_125)
        XCTAssertEqual(projected.priorityAlert?.direction, .rear)
    }

    func testDisplayOnlyLaserLeavesPriorRadarRowByteForByteIntact() throws {
        let radar = row(24_150, band: "K", direction: "REAR")
        let secondary = row(24_150, band: "K", direction: "REAR", priority: false)
        let laser = row(0, band: "Laser", bars: 8)
        let samples = [sample([radar]), sample([laser, secondary], offset: 1),
                       sample([laser], offset: 2)]
        let encounter = try load(samples, laserDisplayOnly: true).retimed(toHz: 3)
        let session = V1.Session(config: V1.Session.Config())
        let plans = encounter.samples.map {
            V1.PlaybackPacketPlan(sample: session.projectedSample($0), controlState: session.controlState,
                                  displayOn: true, muted: false, blinkBogey: false, blinkArrow: false)
        }
        XCTAssertEqual(plans[1].emissions.map { $0.bytes[3] }, [0x43, 0x31])
        XCTAssertEqual(plans[0].alertTablePackets, plans[1].alertTablePackets)
        XCTAssertEqual(payload(plans[1].alertTablePackets[0]).first, 0x11)
        XCTAssertEqual(payload(plans[1].alertTablePackets[0]).last, 0x80)
        XCTAssertEqual(payload(plans[2].alertTablePackets[0]).first, 0)
        for (index, count) in [(1, 2), (2, 1)] {
            let frame = payload(plans[index].displayPacket)
            XCTAssertEqual(frame[0], V1.bogeyGlyph(forCount: count))
            XCTAssertEqual(frame[3], 0x21)
        }
        let evidence = try XCTUnwrap(JSONSerialization.jsonObject(with: encounter.resolvedScenarioEvidenceData()) as? [String: Any])
        let events = try XCTUnwrap(evidence["samples"] as? [[String: Any]])
        XCTAssertTrue(events.allSatisfy { $0["laserDisplayOnly"] as? Bool == true })
        let legacy = try load(samples)
        XCTAssertEqual(legacy.samples[1].alertTableRows.count, 2)
        XCTAssertThrowsError(try load([sample([radar, row(0, band: "Laser", priority: false)])],
                                      laserDisplayOnly: true))
    }
}
