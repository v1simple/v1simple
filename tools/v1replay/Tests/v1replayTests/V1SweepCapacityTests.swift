import Foundation
import XCTest
@testable import v1replay

final class V1SweepCapacityTests: XCTestCase {
    private var sixSlots: [V1.Session.SweepDefinition] {
        [V1.Session.SweepDefinition(index: 0, lowerMHz: 24_050, upperMHz: 24_150),
         V1.Session.SweepDefinition(index: 1, lowerMHz: 34_100, upperMHz: 34_200)]
        + (2..<6).map { V1.Session.SweepDefinition(index: UInt8($0), lowerMHz: 0, upperMHz: 0) }
    }

    private func session() -> V1.Session {
        var config = V1.Session.Config()
        config.userBytes = [0x7F, 0xF7, 0xFF, 0xFF, 0xFF, 0xFF]
        config.sweepDefinitions = sixSlots
        return V1.Session(config: config)
    }

    func testConfiguredCapacityIsReturnedWithAllUnusedSlots() throws {
        var model = session()
        _ = model.receive(request(.reqMaxSweepIndex)) // Existing first-query rejection.
        let maximum = try XCTUnwrap(replies(model.receive(request(.reqMaxSweepIndex))).first)
        XCTAssertEqual(maximum, [0xAA, 0xD6, 0xEA, 0x20, 0x02, 0x05, 0x91, 0xAB])
        let definitions = replies(model.receive(request(.reqAllSweepDefinitions))).filter { $0[3] == 0x17 }
        XCTAssertEqual(definitions.count, 6)
        XCTAssertEqual(definitions.map { $0[5] }, [0x80, 0x81, 0x82, 0x83, 0x84, 0x85])
        XCTAssertTrue(definitions.suffix(4).allSatisfy { Array($0[6...9]) == [0, 0, 0, 0] })
    }

    func testSixSlotEditorBatchCommitsAtomicallyAndReadsBackEverySlot() throws {
        var model = session()
        let before = model.persistentState
        var target = sixSlots
        target[1] = V1.Session.SweepDefinition(index: 1, lowerMHz: 34_100, upperMHz: 34_300)
        for definition in target.dropLast() {
            XCTAssertTrue(model.receive(request(.reqWriteSweepDefinition, write(definition))).allSatisfy { $0.effects.isEmpty })
            XCTAssertEqual(model.persistentState, before)
        }
        let commit = replies(model.receive(request(.reqWriteSweepDefinition, write(target[5], commit: true))))
        XCTAssertEqual(commit, [[0xAA, 0xD6, 0xEA, 0x21, 0x02, 0x00, 0x8D, 0xAB]])
        XCTAssertEqual(model.storedSweepDefinitions, target)
        XCTAssertEqual(model.controlState, session().controlState)
        XCTAssertEqual(model.storedUserBytes, before.userBytes)
        let readback = replies(model.receive(request(.reqAllSweepDefinitions))).filter { $0[3] == 0x17 }
        XCTAssertEqual(readback, target.map {
            V1.sweepDefinitionPacket(header: .v1ToApp, index: $0.index,
                lowerMHz: $0.lowerMHz, upperMHz: $0.upperMHz, checksum: true)
        })
    }

    func testInvalidIndexAndRangeRefuseTheWholeBatch() throws {
        for defect in [V1.Session.SweepDefinition(index: 6, lowerMHz: 0, upperMHz: 0),
                       V1.Session.SweepDefinition(index: 1, lowerMHz: 34_300, upperMHz: 34_100)] {
            var model = session()
            let original = model.persistentState
            _ = model.receive(request(.reqWriteSweepDefinition, write(sixSlots[0])))
            let reply = try XCTUnwrap(replies(model.receive(request(.reqWriteSweepDefinition, write(defect, commit: true)))).first)
            XCTAssertEqual(reply[3], 0x21)
            XCTAssertEqual(reply[5], defect.index + 1)
            XCTAssertEqual(model.persistentState, original)
        }
    }

    func testTransportResetCannotCommitAnEarlierPartialBatch() throws {
        var model = session()
        let original = model.persistentState
        for definition in sixSlots.prefix(2) {
            _ = model.receive(request(.reqWriteSweepDefinition, write(definition)))
        }
        model.resetTransport()
        let reply = try XCTUnwrap(replies(model.receive(request(.reqWriteSweepDefinition, write(sixSlots[5], commit: true)))).first)
        XCTAssertEqual(reply[5], 1) // The new batch is missing both required bands.
        XCTAssertEqual(model.persistentState, original)
    }

    func testSixSlotStateSurvivesPersistenceAndRegionResetKeepsCapacity() throws {
        let initial = session().persistentState
        let encoded = try JSONEncoder().encode(initial)
        let decoded = try JSONDecoder().decode(V1.Session.PersistentState.self, from: encoded)
        var config = V1.Session.Config()
        try V1.Session.applyPersistentState(decoded, to: &config)
        var restored = V1.Session(config: config)
        XCTAssertEqual(restored.persistentState, initial)
        var bytes = initial.userBytes
        bytes[1] ^= 1
        _ = restored.receive(request(.reqWriteUserBytes, bytes))
        XCTAssertEqual(restored.storedSweepDefinitions, sixSlots)
        _ = restored.receive(request(.reqMaxSweepIndex))
        XCTAssertEqual(try XCTUnwrap(replies(restored.receive(request(.reqMaxSweepIndex))).first)[5], 5)
    }

    func testPersistentCapacityAndIndexBoundsAreValidatedBeforeAdmission() throws {
        for definitions in [[], Array(sixSlots.prefix(1)),
                            (0..<65).map { V1.Session.SweepDefinition(index: UInt8($0), lowerMHz: 0, upperMHz: 0) },
                            [sixSlots[0], sixSlots[0]] ] {
            let initial = session().persistentState
            let invalid = V1.Session.PersistentState(schemaVersion: initial.schemaVersion,
                v1Version: initial.v1Version, mode: initial.mode, mainVolume: initial.mainVolume,
                mutedVolume: initial.mutedVolume, savedMainVolume: initial.savedMainVolume,
                savedMutedVolume: initial.savedMutedVolume, userBytes: initial.userBytes,
                sweepDefinitions: definitions)
            var config = V1.Session.Config()
            XCTAssertThrowsError(try V1.Session.applyPersistentState(invalid, to: &config))
            XCTAssertNil(config.sweepDefinitions)
        }
    }

    func testLargestSixBitCapacityKeepsItsLastUnusedSlot() throws {
        var config = V1.Session.Config()
        config.sweepDefinitions = sixSlots + (6..<64).map {
            V1.Session.SweepDefinition(index: UInt8($0), lowerMHz: 0, upperMHz: 0)
        }
        let original = V1.Session(config: config).persistentState
        var loaded = V1.Session.Config()
        try V1.Session.applyPersistentState(original, to: &loaded)
        var model = V1.Session(config: loaded)
        _ = model.receive(request(.reqMaxSweepIndex))
        XCTAssertEqual(replies(model.receive(request(.reqMaxSweepIndex))),
                       [[0xAA, 0xD6, 0xEA, 0x20, 0x02, 0x3F, 0xCB, 0xAB]])
        let definitions = replies(model.receive(request(.reqAllSweepDefinitions))).filter { $0[3] == 0x17 }
        XCTAssertEqual(definitions.count, 64)
        XCTAssertEqual(definitions.last?[5], 0xBF)
        XCTAssertEqual(model.persistentState, original)
    }

    private func request(_ id: V1.PacketID, _ payload: [UInt8] = []) -> [UInt8] {
        var packet: [UInt8] = [0xAA, 0xDA, 0xE6, id.rawValue, UInt8(payload.count + 1)] + payload
        packet.append(packet.reduce(UInt8(0), &+))
        packet.append(0xAB)
        return packet
    }

    private func write(_ definition: V1.Session.SweepDefinition, commit: Bool = false) -> [UInt8] {
        [definition.index | (commit ? 0x40 : 0), UInt8(definition.upperMHz >> 8), UInt8(definition.upperMHz & 255),
         UInt8(definition.lowerMHz >> 8), UInt8(definition.lowerMHz & 255)]
    }

    private func replies(_ outcomes: [V1.Session.CommandOutcome]) -> [[UInt8]] {
        outcomes.flatMap { $0.effects.compactMap { effect in
            if case .reply(let decision) = effect { return decision.bytes }
            return nil
        }}
    }
}
