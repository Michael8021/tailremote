import AssistCore
import Foundation

/// Lets someone control this Mac with a connection code. The protocol is windows/assist, shared with
/// the Windows app; this starts and ends the host it asks for.
@MainActor
final class AssistService {
    enum State: Equatable {
        case idle, connecting, code(String), starting, active, offline, failed

        var isJoined: Bool { self == .starting || self == .active }
    }

    private(set) var state = State.idle
    var onChange: (() -> Void)?

    private struct Run {
        let id: UInt64
        let host: HostController
        let server: HostHTTPServer
    }
    private var raw: OpaquePointer?
    private var run: Run?
    private var activity: NSObjectProtocol?
    private let displays: PlatformDisplays
    private let makeServer: @MainActor (HostController) -> HostHTTPServer
    private let otherSessions: @MainActor () -> Int

    /// Nil when this build names no relay.
    init?(
        displays: PlatformDisplays,
        otherSessions: @escaping @MainActor () -> Int,
        makeServer: @escaping @MainActor (HostController) -> HostHTTPServer
    ) {
        guard let relay = tr_assist_server() else { return nil }
        self.displays = displays
        self.otherSessions = otherSessions
        self.makeServer = makeServer
        // Unretained: close() ends every callback before this object can go away.
        let callbacks = tr_assist_callbacks_t(
            user: Unmanaged.passUnretained(self).toOpaque(),
            changed: { AssistService.onMain($0) { $0.read() } },
            start_host: { user, id, token in
                let token = String(cString: token!)
                AssistService.onMain(user) { $0.startHost(id, token: token) }
            },
            stop_host: { user, id in AssistService.onMain(user) { $0.stopHost(id) } }
        )
        raw = tr_assist_create(relay, Host.current().localizedName ?? "Mac", callbacks)
    }

    private nonisolated static func onMain(_ user: UnsafeMutableRawPointer?, _ body: @escaping @MainActor (AssistService) -> Void) {
        let service = Unmanaged<AssistService>.fromOpaque(user!).takeUnretainedValue()
        DispatchQueue.main.async { MainActor.assumeIsolated { body(service) } }
    }

    var sessionCount: Int { run?.host.media.sessionCount ?? 0 }

    func start() {
        guard let raw else { return }
        tr_assist_start(raw)
        read()
    }

    func stop() {
        guard let raw else { return }
        tr_assist_stop(raw)
        read()
    }

    /// Also tells that the code can still be seen, so the window calls it while it is open.
    func read() {
        guard let raw else { return }
        var text = [CChar](repeating: 0, count: 8)
        let next: State
        switch tr_assist_read(raw, &text) {
        case TR_ASSIST_CONNECTING: next = .connecting
        case TR_ASSIST_CODE: next = .code(String(cString: text))
        case TR_ASSIST_STARTING: next = .starting
        case TR_ASSIST_ACTIVE: next = .active
        case TR_ASSIST_OFFLINE: next = .offline
        case TR_ASSIST_FAILED: next = .failed
        default: next = .idle
        }
        guard next != state else { return }
        state = next
        switch state {
        case .idle, .offline, .failed:
            if let activity { ProcessInfo.processInfo.endActivity(activity) }
            activity = nil
        default:
            // App Nap would slow down the reading, and the code would end while it can be seen.
            if activity == nil {
                activity = ProcessInfo.processInfo.beginActivity(options: .userInitiatedAllowingIdleSystemSleep, reason: "Remote assistance")
            }
        }
        onChange?()
    }

    /// When the app quits: the helper sees at once that the session is over.
    func close() {
        guard let raw else { return }
        self.raw = nil
        tr_assist_destroy(raw)
    }

    private func startHost(_ id: UInt64, token: String) {
        guard let raw else { return }
        let host = HostController(displays: displays, assisting: true)
        host.viewersElsewhere = otherSessions
        host.directConfig = DirectNetworkConfig(enabled: true, port: 0, token: token)
        host.media.openLink = { [weak self] in
            self?.raw.flatMap { tr_assist_link_open($0, id) }.map(AssistLink.init)
        }
        host.onWatched = { [weak self] watched in
            if let raw = self?.raw { tr_assist_host_watched(raw, id, watched) }
        }
        let server = makeServer(host)
        run = Run(id: id, host: host, server: server)
        Task {
            do {
                try await server.configureDirect(host.directConfig)
                let port = await server.directBoundPort
                guard run?.id == id, self.raw != nil else { return }
                tr_assist_host_ready(raw, id, port)
            } catch {
                NSLog("TailRemote assist: %@", error.localizedDescription)
                guard run?.id == id, self.raw != nil else { return }
                tr_assist_host_ready(raw, id, 0)
            }
        }
    }

    private func stopHost(_ id: UInt64) {
        guard let run, run.id == id else { return }
        self.run = nil
        run.host.directConfig.enabled = false
        run.host.media.endDirectViewers()
        Task {
            await run.server.stop()
            await run.host.waitForCancelledDisplayRestore()
            if otherSessions() == 0 { await displays.restoreMatchedModes() }
        }
    }
}
