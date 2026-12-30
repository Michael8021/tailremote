import AppKit
import ServiceManagement

/// Removes everything the app put on this Mac, then the app itself, like the Windows versions do.
enum Uninstaller {
    static let bundleID = "com.reddawn.tailremote"

    @MainActor
    static func uninstall() async {
        try? await SMAppService.mainApp.unregister()
        try? await PrivilegedDaemonService.service.unregister()
        // While the app is still there: macOS looks its permissions up by it.
        await Task.detached { resetPermissions() }.value
        let app = Bundle.main.bundleURL
        let fm = FileManager.default
        let removable = app.pathExtension == "app" && fm.isWritableFile(atPath: app.path)
            && fm.isWritableFile(atPath: app.deletingLastPathComponent().path)
        do {
            try launchCleanup(app: removable ? app : nil)
        } catch {
            NSLog("TailRemote uninstall: %@", error.localizedDescription)
            return
        }
        // Without the rights to delete it, or opened from a disk image: the person sees where it is.
        if !removable { NSWorkspace.shared.activateFileViewerSelecting([app]) }
        NSApp.terminate(nil)
    }

    private static func resetPermissions() {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/tccutil")
        proc.arguments = ["reset", "All", bundleID]
        do {
            try proc.run()
            proc.waitUntilExit()
        } catch {
            NSLog("TailRemote permissions: %@", error.localizedDescription)
        }
    }

    /// What there may be besides the app and its preferences.
    static func leftovers(
        home: URL = FileManager.default.homeDirectoryForCurrentUser,
        temporary: URL = FileManager.default.temporaryDirectory
    ) -> [URL] {
        let library = home.appending(path: "Library")
        return [
            "Application Support/TailRemote", "Caches/\(bundleID)", "HTTPStorages/\(bundleID)",
            "HTTPStorages/\(bundleID).binarycookies", "Saved Application State/\(bundleID).savedState"
        ].map { library.appending(path: $0) } + [temporary.appending(path: "TailRemoteClipboard")]
    }

    /// Links to the command line tool, if they lead into this app.
    static func commandLinks(to app: URL, among candidates: [URL]? = nil) -> [URL] {
        let home = FileManager.default.homeDirectoryForCurrentUser
        let links = candidates ?? [
            URL(fileURLWithPath: "/opt/homebrew/bin/tailremote"), URL(fileURLWithPath: "/usr/local/bin/tailremote"),
            home.appending(path: ".local/bin/tailremote")
        ]
        return links.filter {
            (try? FileManager.default.destinationOfSymbolicLink(atPath: $0.path))?.hasPrefix(app.path + "/") == true
        }
    }

    /// The running app would write its files again, so this waits until it has quit.
    @discardableResult
    static func launchCleanup(
        app: URL?,
        leftovers: [URL] = leftovers(),
        links: [URL]? = nil,
        preferences: String = bundleID,
        pid: Int32 = ProcessInfo.processInfo.processIdentifier
    ) throws -> Process {
        let script = """
        PID="$1";PREFS="$2";shift 2
        ticks=0
        while /bin/kill -0 "$PID" 2>/dev/null; do
        ticks=$((ticks + 1))
        [ "$ticks" -ge 150 ] && exit 1
        /bin/sleep 0.2
        done
        /usr/bin/defaults delete "$PREFS" 2>/dev/null
        for path in "$@"; do
        case "$path" in /*/*) /bin/rm -rf -- "$path";; esac
        done
        # The system keeps an empty file of deleted preferences, which it may write a moment later.
        for _ in 1 2 3 4 5 6 7 8 9 10; do
        /bin/rm -f -- "$HOME/Library/Preferences/$PREFS.plist"
        /bin/sleep 0.5
        done
        """
        let paths = leftovers + (app.map { (links ?? commandLinks(to: $0)) + [$0] } ?? [])
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/bin/sh")
        proc.arguments = ["-c", script, "tailremote-uninstall", String(pid), preferences] + paths.map(\.path)
        proc.currentDirectoryURL = URL(fileURLWithPath: "/")
        try proc.run()
        return proc
    }
}
