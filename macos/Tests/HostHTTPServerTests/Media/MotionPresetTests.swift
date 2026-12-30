import XCTest
@testable import TailRemote

final class MotionPresetTests: XCTestCase {
    private func speed(now: Bool, mbps: Int, ms: Double, fps: Int = 60) -> Bool {
        TailRTCSession.motionPrefersSpeed(now: now, targetBps: mbps * 1_000_000, encodeNs: UInt64(ms * 1_000_000), fps: fps)
    }

    func testSlowLinkGetsSmallerFrames() {
        XCTAssertFalse(speed(now: true, mbps: 16, ms: 6))
        XCTAssertFalse(speed(now: false, mbps: 16, ms: 10))
        XCTAssertTrue(speed(now: true, mbps: 25, ms: 6))
        XCTAssertTrue(speed(now: false, mbps: 25, ms: 10))
    }

    func testEncoderThatBarelyKeepsUpStaysFast() {
        XCTAssertTrue(speed(now: true, mbps: 16, ms: 0))
        XCTAssertTrue(speed(now: true, mbps: 16, ms: 10))
        XCTAssertTrue(speed(now: false, mbps: 16, ms: 16))
        XCTAssertTrue(speed(now: true, mbps: 16, ms: 6, fps: 120))
        XCTAssertFalse(speed(now: true, mbps: 16, ms: 10, fps: 30))
    }

    func testSmallChangesDoNotFlipThePreset() {
        for current in [true, false] {
            XCTAssertEqual(speed(now: current, mbps: 22, ms: 8), current)
            XCTAssertEqual(speed(now: current, mbps: 16, ms: 12), current)
        }
    }
}
