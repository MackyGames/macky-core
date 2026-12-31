// Downloads a Windows game from Steam without Steam's client and without Rosetta: Valve's own SteamCMD needs Rosetta 2, and
// `steam://install` refuses Windows-only games on a Mac. We run the open-source SteamRE/DepotDownloader, a self-contained
// ARM64 program, fetched when it is needed, checked against a pinned SHA-256 and used only as an outside program: it is
// never bundled with, nor linked into, this code. The password goes to it once and is never saved nor logged.
import CryptoKit
import SwiftUI

// MARK: The tool

/// DepotDownloader, pinned to one release. Installed in the player's own Library, once.
struct SteamDownloadTool {
    static let version = "3.4.0"
    static let url = URL(string: "https://github.com/SteamRE/DepotDownloader/releases/download/DepotDownloader_3.4.0/DepotDownloader-macos-arm64.zip")!
    static let sha256 = "60e80c7c496f3f9a079cd3c62036b35d088c27bc0149baf38f009eb57a52f6a5"

    /// ~/Library/Application Support/MackyGames/tools/depotdownloader-3.4.0
    var folder = URL(filePath: NSHomeDirectory()).appending(path: "Library/Application Support/MackyGames/tools/depotdownloader-\(Self.version)")
    var executable: URL { folder.appending(path: "DepotDownloader") }
    var isInstalled: Bool { FileManager.default.isExecutableFile(atPath: executable.path) }

    static func hash(_ data: Data) -> String { SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined() }
    static func verifySha256(data: Data, expected: String = sha256) -> Bool { hash(data) == expected.lowercased() }

    enum Failure: Error, Equatable { case download, damaged, unzip }

    /// Fetches, checks and unpacks. Nothing is kept unless the hash matches. `fetch` is the download (replaced in tests).
    func install(fetch: @Sendable (URL) async throws -> Data = { try await URLSession.shared.data(from: $0).0 },
                 address: URL = Self.url, expected: String = Self.sha256) async throws {
        if isInstalled { return }
        let data: Data
        do { data = try await fetch(address) } catch { throw Failure.download }
        guard Self.verifySha256(data: data, expected: expected) else { throw Failure.damaged }
        let files = FileManager.default
        let work = files.temporaryDirectory.appending(path: "macky-depotdownloader-\(UUID().uuidString)")
        defer { try? files.removeItem(at: work) }
        do {
            let unpacked = work.appending(path: "out")
            try files.createDirectory(at: unpacked, withIntermediateDirectories: true)
            let zip = work.appending(path: "tool.zip")
            try data.write(to: zip)
            try await Self.unzip(zip, into: unpacked)
            let program = unpacked.appending(path: "DepotDownloader")
            guard files.fileExists(atPath: program.path) else { throw Failure.unzip }
            try files.setAttributes([.posixPermissions: 0o755], ofItemAtPath: program.path)
            try? files.removeItem(at: folder)
            try files.createDirectory(at: folder.deletingLastPathComponent(), withIntermediateDirectories: true)
            try files.moveItem(at: unpacked, to: folder)
        } catch let failure as Failure { throw failure } catch { throw Failure.unzip }
    }

    private static func unzip(_ zip: URL, into folder: URL) async throws {
        try await withCheckedThrowingContinuation { (done: CheckedContinuation<Void, Error>) in
            let process = Process()
            process.executableURL = URL(filePath: "/usr/bin/unzip")
            process.arguments = ["-o", "-q", zip.path, "-d", folder.path]
            process.terminationHandler = { $0.terminationStatus == 0 ? done.resume() : done.resume(throwing: Failure.unzip) }
            do { try process.run() } catch { done.resume(throwing: Failure.unzip) }
        }
    }
}

// MARK: Where Steam keeps its games

/// Finds the player's Steam library, so a download lands in `steamapps/common/<installDir>` and Steam sees it as its own.
struct SteamLibraryLocator {
    var home: String = NSHomeDirectory()

    var steamRoot: String { home + "/Library/Application Support/Steam" }
    var libraryFoldersFile: String { steamRoot + "/steamapps/libraryfolders.vdf" }

    /// The `"path"` entries of a `libraryfolders.vdf`, in order. VDF escapes `\` as `\\` and `"` as `\"`.
    static func parseLibraryPaths(_ vdf: String) -> [String] {
        var paths: [String] = []
        for raw in vdf.split(whereSeparator: \.isNewline) {
            let line = raw.trimmingCharacters(in: .whitespaces)
            guard line.hasPrefix("\"path\"") else { continue }
            let rest = line.dropFirst(6).drop { $0 == " " || $0 == "\t" }
            guard rest.first == "\"" else { continue }
            var value = "", escaped = false, closed = false
            for c in rest.dropFirst() {
                if escaped {
                    value.append(c == "n" ? "\n" : c == "t" ? "\t" : c); escaped = false
                } else if c == "\\" { escaped = true } else if c == "\"" { closed = true; break } else { value.append(c) }
            }
            if closed, !value.isEmpty { paths.append(value) }
        }
        return paths
    }

    /// Libraries listed by Steam, in order (empty when the file is missing or unreadable).
    func libraries() -> [String] {
        guard let text = try? String(contentsOfFile: libraryFoldersFile, encoding: .utf8) else { return [] }
        return Self.parseLibraryPaths(text)
    }

    /// The library a new game goes to: the default one if listed and present, else the first listed that exists and is
    /// writable (an unplugged SSD is skipped), else the default one.
    func preferredLibrary() -> String {
        let files = FileManager.default
        let usable = libraries().filter { files.fileExists(atPath: $0) && files.isWritableFile(atPath: $0) }
        if let own = usable.first(where: { URL(filePath: $0).standardizedFileURL.path == URL(filePath: steamRoot).standardizedFileURL.path }) { return own }
        return usable.first ?? steamRoot
    }

    /// `<library>/steamapps/common/<installDir>`
    func defaultGameDirectory(installDir: String) -> String {
        preferredLibrary() + "/steamapps/common/" + installDir
    }

    /// Steam's folder name for a product: no `:` or `/` (the store's title "Age of Mythology: Retold" is installed in "Age of Mythology Retold").
    static func installDirectory(named name: String) -> String {
        let cleaned = name.replacingOccurrences(of: ":", with: "").replacingOccurrences(of: "/", with: " ")
        return cleaned.split(separator: " ", omittingEmptySubsequences: true).joined(separator: " ")
    }
}

// MARK: The command

struct SteamDownloadCommand {
    let appId: Int, directory: String, username: String, password: String

    /// `-remember-password` is never passed: nothing of the account stays on this Mac.
    var arguments: [String] { ["-app", "\(appId)", "-os", "windows", "-dir", directory, "-username", username, "-password", password] }
    /// For any log: the password is hidden.
    var redactedDescription: String { "DepotDownloader " + arguments.enumerated().map { i, a in i > 0 && arguments[i - 1] == "-password" ? "***" : a }.joined(separator: " ") }
}

// MARK: What the tool says

enum SteamCodeKind: Equatable { case authenticator, email }
enum SteamDownloadFailure: Equatable { case credentials, code, noLicense, tool, other }

enum SteamDownloadEvent: Equatable {
    case progress(Double, String)       // 0...1 and what is being written
    case needsCode(SteamCodeKind)
    case needsMobileConfirmation
    case success
    case failure(SteamDownloadFailure)
}

enum SteamDownloadParser {
    static func parse(_ line: String) -> SteamDownloadEvent? {
        let text = line.trimmingCharacters(in: .whitespacesAndNewlines), lower = text.lowercased()
        guard !text.isEmpty else { return nil }
        if text.contains("Total downloaded:") { return .success }
        if lower.contains("invalidpassword") || lower.contains("accountlogondenied") || lower.contains("loginfailure") { return .failure(.credentials) }
        if lower.contains("twofactorcodemismatch") || lower.contains("invalidloginauthcode") { return .failure(.code) }
        if lower.contains("does not have license") || lower.contains("is not available") || lower.contains("accessdenied") { return .failure(.noLicense) }
        if lower.contains("auth code sent to the email") { return .needsCode(.email) }
        if lower.contains("2 factor auth code") || lower.contains("steam guard!") { return .needsCode(lower.contains("email") ? .email : .authenticator) }
        if lower.contains("enter the auth code") { return .needsCode(.email) }
        if lower.contains("use the steam mobile app to confirm") || lower.contains("waiting for confirmation") { return .needsMobileConfirmation }
        if let percent = progress(text) { return percent }
        if lower.hasPrefix("error") || lower.contains("unhandled exception") { return .failure(.other) }
        return nil
    }

    /// "12.34% depot/file.dat": the number may sit at the start of the line only.
    private static func progress(_ text: String) -> SteamDownloadEvent? {
        guard let sign = text.firstIndex(of: "%"), let value = Double(text[..<sign].trimmingCharacters(in: .whitespaces)), (0...100).contains(value) else { return nil }
        return .progress(value / 100, text[text.index(after: sign)...].trimmingCharacters(in: .whitespaces))
    }
}

/// Splits what arrives in chunks into lines. A prompt has no end of line: what waits is kept apart to be read too.
struct SteamLineBuffer {
    private(set) var pending = ""
    mutating func discardPending() { pending = "" }
    mutating func add(_ data: Data) -> [String] {
        pending += String(decoding: data, as: UTF8.self)
        var lines: [String] = []
        while let end = pending.firstIndex(where: { $0 == "\n" || $0 == "\r" }) {
            lines.append(String(pending[..<end]))
            pending = String(pending[pending.index(after: end)...])
        }
        return lines
    }
}

// MARK: The download

@MainActor @Observable final class SteamDownloader {
    enum Phase: Equatable {
        case idle, fetchingTool, signingIn, needsCode(SteamCodeKind), needsMobile
        case downloading(Double?, String)
        case done(String)
        case failed(SteamDownloadFailure)
    }
    private(set) var phase = Phase.idle
    var isBusy: Bool { switch phase { case .idle, .done, .failed: false; default: true } }
    /// The folder, once everything was downloaded: the model checks it and goes on.
    @ObservationIgnored var onFinished: (String) -> Void = { _ in }

    @ObservationIgnored var tool = SteamDownloadTool()
    @ObservationIgnored private var process: Process?
    @ObservationIgnored private var input: FileHandle?
    @ObservationIgnored private var buffers = (out: SteamLineBuffer(), err: SteamLineBuffer())
    @ObservationIgnored private var outcome: SteamDownloadEvent?
    @ObservationIgnored private var stopped = false
    @ObservationIgnored private var task: Task<Void, Never>?

    /// `executable` replaces the tool (tests). The password is used here and kept nowhere.
    func start(_ command: SteamDownloadCommand, executable: URL? = nil) {
        guard !isBusy else { return }
        stopped = false; outcome = nil; buffers = (SteamLineBuffer(), SteamLineBuffer())
        phase = .fetchingTool
        let tool = tool
        task = Task {
            if executable == nil {
                do { try await tool.install() } catch { return fail(.tool) }
            }
            guard !stopped else { return }
            run(executable ?? tool.executable, command)
        }
    }

    private func fail(_ why: SteamDownloadFailure) { if !stopped { phase = .failed(why) } }

    private func run(_ program: URL, _ command: SteamDownloadCommand) {
        let now = Process(), out = Pipe(), err = Pipe(), stdin = Pipe()
        now.executableURL = program
        now.arguments = command.arguments
        now.standardOutput = out; now.standardError = err; now.standardInput = stdin
        out.fileHandleForReading.readabilityHandler = { [weak self] h in let d = h.availableData; Task { @MainActor in self?.feed(d, error: false) } }
        err.fileHandleForReading.readabilityHandler = { [weak self] h in let d = h.availableData; Task { @MainActor in self?.feed(d, error: true) } }
        now.terminationHandler = { [weak self] p in
            out.fileHandleForReading.readabilityHandler = nil; err.fileHandleForReading.readabilityHandler = nil
            let status = p.terminationStatus
            Task { @MainActor in self?.ended(status, to: command.directory) }
        }
        do { try now.run() } catch { return fail(.tool) }
        process = now; input = stdin.fileHandleForWriting
        phase = .signingIn
    }

    private func feed(_ data: Data, error: Bool) {
        guard !data.isEmpty, process != nil else { return }
        var lines = error ? buffers.err.add(data) : buffers.out.add(data)
        lines.append(error ? buffers.err.pending : buffers.out.pending)  // a prompt waits without an end of line
        for line in lines { if let event = SteamDownloadParser.parse(line) { apply(event) } }
    }

    private func apply(_ event: SteamDownloadEvent) {
        switch event {
        case .progress(let f, let what): if !isFinal { phase = .downloading(f, what) }
        case .needsCode(let kind): if phase != .needsCode(kind), !isFinal { phase = .needsCode(kind) }
        case .needsMobileConfirmation: if !isFinal { phase = .needsMobile }
        case .success, .failure: outcome = event
        }
    }
    private var isFinal: Bool { outcome != nil }

    /// The Steam Guard code, to the prompt that asked for it.
    func send(code: String) {
        guard case .needsCode = phase, let input else { return }
        let clean = code.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !clean.isEmpty else { return }
        try? input.write(contentsOf: Data((clean + "\n").utf8))
        buffers.out.discardPending(); buffers.err.discardPending()  // the prompt that was answered is not read again
        phase = .signingIn
    }

    private func ended(_ status: Int32, to directory: String) {
        process = nil; input = nil
        if stopped { return }
        switch outcome {
        case .success?: phase = .done(directory); onFinished(directory)
        case .failure(let why)?: phase = .failed(why)
        default: phase = status == 0 ? .done(directory) : .failed(.other)
            if status == 0 { onFinished(directory) }
        }
    }

    /// Stops cleanly: what was written stays, and the tool goes on from there next time.
    func cancel() {
        stopped = true
        task?.cancel()
        input?.closeFile()
        if let process, process.isRunning { process.terminate() }
        process = nil; input = nil
        phase = .idle
    }
    func reset() { if !isBusy { phase = .idle } }
}

// MARK: Screens

/// The account form. The password lives in the field only, and the model clears it as soon as the download starts.
struct SteamAccountForm: View {
    let model: GameModel, skin: LauncherSkin
    var body: some View {
        @Bindable var model = model
        VStack(alignment: .leading, spacing: 10) {
            PanelCard(skin: skin) {
                field(model.t("steam_username")) { TextField("", text: $model.steamUser).textContentType(.username) }
                PanelDivider(skin: skin)
                field(model.t("steam_password")) { SecureField("", text: $model.steamPassword).textContentType(.password) }
            }
            Text(model.t("steam_folder_label", model.short(model.steamFolder))).font(skin.text(12)).fixedSize(horizontal: false, vertical: true)
        }
        .textFieldStyle(.plain)
        .autocorrectionDisabled()
    }
    private func field<F: View>(_ label: String, @ViewBuilder _ control: () -> F) -> some View {
        HStack(spacing: 14) {
            Text(label).font(skin.heading(13)).frame(width: 150, alignment: .leading)
            control().font(skin.text(14)).accessibilityLabel(label)
        }
        .padding(.vertical, 9)
    }
}

/// While it works: what it is doing, a real bar when there is a count, and the code when Steam asks for it.
struct SteamProgressView: View {
    let model: GameModel, skin: LauncherSkin
    var body: some View {
        @Bindable var model = model
        let phase = model.steamDownload.phase
        VStack(alignment: .leading, spacing: 10) {
            PanelCard(skin: skin) {
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        Text(stage(phase)).font(skin.heading(13))
                        Spacer()
                        if case .downloading(let f?, _) = phase { Text(model.percent(f)).font(skin.text(13)).monospacedDigit() }
                    }
                    .accessibilityHidden(true)
                    if case .downloading(let f?, _) = phase { ProgressView(value: f).accessibilityLabel(stage(phase)).accessibilityValue(model.percent(f)) }
                    else if case .needsCode = phase {} else if case .needsMobile = phase {} else { ProgressView().accessibilityLabel(stage(phase)) }
                    if case .needsCode = phase {
                        HStack(spacing: 14) {
                            Text(model.t("steam_code_label")).font(skin.heading(13))
                            TextField("", text: $model.steamCode).textFieldStyle(.plain).font(skin.text(16)).accessibilityLabel(model.t("steam_code_label"))
                                .onSubmit { model.sendSteamCode() }
                        }
                    }
                }
                .padding(.vertical, 6)
            }
            if case .downloading(_, let what) = phase, !what.isEmpty { Text(what).font(skin.text(11)).lineLimit(1).truncationMode(.middle) }
        }
    }
    private func stage(_ phase: SteamDownloader.Phase) -> String {
        switch phase {
        case .idle, .fetchingTool: model.t("steam_stage_tool")
        case .signingIn, .needsCode, .needsMobile, .failed: model.t("steam_stage_signing_in")
        case .downloading: model.t("steam_stage_downloading")
        case .done: model.t("steam_checking_download")
        }
    }
}
