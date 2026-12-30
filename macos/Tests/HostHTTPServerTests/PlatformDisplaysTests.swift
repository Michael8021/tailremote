import CoreGraphics
import XCTest
@testable import TailRemote

final class PlatformDisplaysTests: XCTestCase {
    @MainActor
    func testLiveCoreGraphicsDisplayEnumerationAndStableIDFallback() throws {
        let displays = PlatformDisplays()
        let rows = displays.list()
        XCTAssertFalse(rows.isEmpty)

        let mainID = CGMainDisplayID()
        XCTAssertEqual(displays.resolve("main"), mainID)
        XCTAssertEqual(rows.first?["primary"] as? Bool, true)

        for row in rows {
            let id = try XCTUnwrap(row["id"] as? String)
            XCTAssertFalse(id.isEmpty)
            let name = try XCTUnwrap(row["name"] as? String)
            XCTAssertFalse(name.isEmpty)
            XCTAssertGreaterThan(row["width"] as? Int ?? 0, 0)
            XCTAssertGreaterThan(row["height"] as? Int ?? 0, 0)
            XCTAssertGreaterThan(row["pixelWidth"] as? Int ?? 0, 0)
            XCTAssertGreaterThan(row["pixelHeight"] as? Int ?? 0, 0)
            XCTAssertNotNil(displays.resolve(id))
        }

        let unmappedID: CGDirectDisplayID = 0x7FFF_FFFE
        let unmappedStable = displays.stableID(unmappedID)
        XCTAssertFalse(unmappedStable.isEmpty)
        XCTAssertEqual(displays.stableID(unmappedID), unmappedStable)
        XCTAssertNil(displays.resolve(unmappedStable))
    }

    @MainActor
    func testScreenAddedForMissingOneIsNotRemembered() async throws {
        let file = FileManager.default.temporaryDirectory.appending(path: "\(UUID().uuidString).json")
        defer { try? FileManager.default.removeItem(at: file) }
        let displays = PlatformDisplays(settingsURL: file)
        var removed = 0
        displays.applyVirtualHook = { _, _, _, rate in rate }
        displays.removeVirtualHook = { removed += 1 }

        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false, temporary: true)
        XCTAssertNil(SettingsStore.readDictionary(from: file)["virtualDisplay"])
        await displays.restoreMatchedModes()
        XCTAssertEqual(removed, 1)

        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false, temporary: true)
        try await displays.setVirtual(width: 1920, height: 1080, hiDPI: false)
        await displays.restoreMatchedModes()
        XCTAssertEqual(removed, 1)
        XCTAssertNotNil(SettingsStore.readDictionary(from: file)["virtualDisplay"])
    }
}
