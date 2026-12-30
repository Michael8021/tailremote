import Foundation
import XCTest
@testable import TailRemote

final class UninstallerTests: XCTestCase {
    func testCleanupWaitsForTheAppAndRemovesOnlyWhatBelongsToIt() throws {
        let fm = FileManager.default
        let root = fm.temporaryDirectory.appending(path: "TailRemote uninstall '\(UUID().uuidString)'")
        defer { try? fm.removeItem(at: root) }
        let home = root.appending(path: "home"), temporary = root.appending(path: "tmp")
        let app = root.appending(path: "Applications/TailRemote.app")
        try fm.createDirectory(at: app.appending(path: "Contents/MacOS"), withIntermediateDirectories: true)
        let leftovers = Uninstaller.leftovers(home: home, temporary: temporary)
        for url in leftovers { try fm.createDirectory(at: url, withIntermediateDirectories: true) }
        let other = home.appending(path: "Library/Application Support/Other")
        try fm.createDirectory(at: other, withIntermediateDirectories: true)
        let own = root.appending(path: "tailremote"), foreign = root.appending(path: "foreign")
        try fm.createSymbolicLink(at: own, withDestinationURL: app.appending(path: "Contents/MacOS/TailRemote"))
        try fm.createSymbolicLink(at: foreign, withDestinationURL: other)
        let links = Uninstaller.commandLinks(to: app, among: [own, foreign, root.appending(path: "none")])
        XCTAssertEqual(links, [own])

        let domain = "com.reddawn.tailremote.test.\(UUID().uuidString)"
        UserDefaults(suiteName: domain)?.set(true, forKey: "Seen")
        let running = Process()
        running.executableURL = URL(fileURLWithPath: "/bin/sleep")
        running.arguments = ["2"]
        try running.run()
        let cleanup = try Uninstaller.launchCleanup(
            app: app, leftovers: leftovers, links: links, preferences: domain, pid: running.processIdentifier
        )
        Thread.sleep(forTimeInterval: 0.6)
        XCTAssertTrue(fm.fileExists(atPath: app.path), "It must wait for the app to quit")
        running.waitUntilExit()
        cleanup.waitUntilExit()
        for url in leftovers + [app] { XCTAssertFalse(fm.fileExists(atPath: url.path), url.path) }
        XCTAssertNil(try? fm.destinationOfSymbolicLink(atPath: own.path))
        XCTAssertNotNil(try? fm.destinationOfSymbolicLink(atPath: foreign.path))
        XCTAssertTrue(fm.fileExists(atPath: other.path))
        let preferences = fm.homeDirectoryForCurrentUser.appending(path: "Library/Preferences/\(domain).plist")
        XCTAssertFalse(fm.fileExists(atPath: preferences.path))
        XCTAssertNil(CFPreferencesCopyAppValue("Seen" as CFString, domain as CFString))
    }
}
