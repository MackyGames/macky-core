// Runs a game's helper and reads its lines (include/macky/step_lines.hpp). The same for every game's launcher.
import Foundation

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
                    rest.append(chunk)
                    while let end = rest.firstIndex(of: 0x0A) {
                        if let line = HelperLine(rest[rest.startIndex..<end]) { continuation.yield(line) }
                        rest = Data(rest[rest.index(after: end)...])
                    }
                }
                process.waitUntilExit()
                continuation.finish()
            }
        }
    }

    func cancel() { if process.isRunning { process.terminate() } }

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
