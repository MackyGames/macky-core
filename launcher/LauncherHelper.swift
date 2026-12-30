// Runs a game's helper and reads its lines (include/macky/step_lines.hpp). The same for every game's launcher.
import AppKit

/// One line of the helper.
struct HelperLine: @unchecked Sendable {  // JSON values only: never changed after parsing
    private let fields: [String: Any]

    init?(_ data: Data) {
        guard let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else { return nil }
        fields = object
    }
    func text(_ key: String) -> String { fields[key] as? String ?? "" }
    func flag(_ key: String) -> Bool { fields[key] as? Bool ?? false }
    func number(_ key: String) -> Int64 { (fields[key] as? NSNumber)?.int64Value ?? 0 }
    func list(_ key: String) -> [String] { fields[key] as? [String] ?? [] }

    /// Part done, only when the helper gave a real count. Never 1: "done" says that.
    var fraction: Double? {
        let total = number("total")
        return total > 0 ? min(0.99, Double(number("done")) / Double(total)) : nil
    }
}

enum HelperEnd: Equatable, Sendable {
    case done
    case cancelled
    case failed(code: String, detail: String)
}

/// One run of the helper. `cancel()` asks it to stop; what it finished stays on disk for the next run.
final class HelperRun: Sendable {
    let lines: AsyncStream<HelperLine>
    private let process: Process

    init(helper: URL, arguments: [String]) {
        let process = Process(), pipe = Pipe()
        process.executableURL = helper
        process.arguments = arguments
        process.standardOutput = pipe
        process.standardInput = FileHandle.nullDevice
        self.process = process
        lines = AsyncStream { continuation in
            do { try process.run() } catch { return continuation.finish() }
            Thread.detachNewThread {
                var rest = Data()
                while case let chunk = pipe.fileHandleForReading.availableData, !chunk.isEmpty {
                    // Only what just came is searched: a picture is a line of several megabytes.
                    var from = chunk.startIndex
                    while let end = chunk[from...].firstIndex(of: 0x0A) {
                        rest.append(chunk[from..<end])
                        if let line = HelperLine(rest) { continuation.yield(line) }
                        rest = Data()
                        from = chunk.index(after: end)
                    }
                    rest.append(chunk[from...])
                }
                process.waitUntilExit()
                continuation.finish()
            }
        }
    }

    func cancel() { if process.isRunning { process.terminate() } }
    /// Ends a run that only watches another one, which goes on: `cancel()` would stop that one too.
    func leave() { if process.isRunning { kill(process.processIdentifier, SIGKILL) } }

    /// Reads to the end. A helper that stops without its last line counts as failed: nothing is taken for done.
    @MainActor func finish(_ each: (HelperLine) -> Void = { _ in }) async -> HelperEnd {
        let stopped = HelperEnd.failed(code: "helper_stopped", detail: "")
        var end = stopped, isList = false  // a list of steps ends with its own line, not with the last step's
        for await line in lines {
            switch line.text("state") {
            case "running": end = stopped; each(line)  // a step ended and another began: this one counts now
            case "done" where !line.text("step").isEmpty: if !isList { end = .done }; each(line)
            case "cancelled": end = .cancelled
            case "failed": end = .failed(code: line.text("error"), detail: line.text("detail"))
            default:
                if line.text("result") == "steps" { isList = true }
                if line.text("result") == "ready" { end = .done }
                each(line)
            }
        }
        return end
    }
}

/// Where every MackyGames game installs its copy: <disk>/Library/Application Support/MackyGames/<Game>/Game, and in the
/// player's own Library on this Mac's disk. The game's settings live one level up, so uninstalling never touches them.
struct GamePlace {
    let disk: String, game: String  // disk: "/" or "/Volumes/<name>"
    /// What the player is told.
    var home: String { (disk == "/" ? NSHomeDirectory() : disk) + "/Library/Application Support/MackyGames/" + game }
    var folder: String { home + "/Game" }

    /// The folders above the copy. Nothing is created for a disk that is not connected.
    func prepare() {
        guard FileManager.default.fileExists(atPath: disk) else { return }
        try? FileManager.default.createDirectory(atPath: home, withIntermediateDirectories: true)
    }
}

/// The game takes the place of the launcher's window, so the player sees one window (macky/window_layer.hpp).
@MainActor final class GameWindow {
    private let window: NSWindow
    private var observers: [any NSObjectProtocol] = []

    init(over window: NSWindow) { self.window = window }

    /// Goes into the game's environment.
    var environment: [String: String] {
        let f = window.frame
        return ["MACKY_LAUNCHER_WINDOW": "\(f.minX) \(f.minY) \(f.width) \(f.height)"]
    }
    /// Call it right after the game starts. The launcher's window stays until the game's is drawn over it.
    func follow(_ game: Process) {
        stop()
        observers = [("shown", false), ("closing", true)].map { name, comesBack in
            DistributedNotificationCenter.default().addObserver(forName: .init("com.mackygames.game-window-\(name)"), object: String(game.processIdentifier), queue: .main) { [weak self] _ in
                MainActor.assumeIsolated { comesBack ? self?.show() : self?.hide() }
            }
        }
    }
    func hide() { window.orderOut(nil) }
    func show() { if !window.isVisible { window.orderFront(nil) } }
    /// The game ended, however it did.
    func stop() { observers.forEach(DistributedNotificationCenter.default().removeObserver); observers = [] }
}
