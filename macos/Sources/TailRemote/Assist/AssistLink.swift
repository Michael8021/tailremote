import AssistCore
import Foundation

/// What one media session of an assist run has beyond a Direct one (windows/assist/SessionLink.h).
/// It waits for the network, so all of it but `receive` runs on a queue of its own.
final class AssistLink: @unchecked Sendable {
    private let raw: OpaquePointer
    private let queue = DispatchQueue(label: "com.reddawn.tailremote.assist-link", qos: .userInitiated)

    init(_ raw: OpaquePointer) {
        self.raw = raw
    }

    deinit { tr_assist_link_destroy(raw) }

    func prepare(_ rtc: OpaquePointer) async {
        nonisolated(unsafe) let rtc = rtc
        await withCheckedContinuation { done in
            queue.async {
                tr_assist_link_prepare(self.raw, rtc)
                done.resume()
            }
        }
    }

    /// Nil when the answer does not fit.
    func complete(_ rtc: OpaquePointer, answer: String, offer: String) async -> String? {
        nonisolated(unsafe) let rtc = rtc
        return await withCheckedContinuation { done in
            queue.async {
                var buffer = [CChar](repeating: 0, count: answer.utf8.count + 4096)
                strlcpy(&buffer, answer, buffer.count)
                let fits = tr_assist_link_complete(self.raw, rtc, &buffer, buffer.count, offer)
                done.resume(returning: fits ? String(cString: buffer) : nil)
            }
        }
    }

    func receive(_ data: UnsafePointer<UInt8>?, _ size: Int) {
        tr_assist_link_receive(raw, data, size)
    }

    /// Ends the engine's session once nothing here uses it any more.
    func close(_ destroyEngine: @escaping () -> Void) {
        queue.async {
            tr_assist_link_stop(self.raw)
            destroyEngine()
        }
    }
}
