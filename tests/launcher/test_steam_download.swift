// The download of a Steam game without Steam's client: parser, command, the tool's hash and a pretend DepotDownloader.
//   swiftc -swift-version 6 -parse-as-library launcher/*.swift tests/launcher/test_steam_download.swift -o t && ./t
import SwiftUI

/// Asks for a code with no end of line, as the real tool does, reads it from stdin, then writes progress.
private let script = """
#!/bin/sh
echo "Logging into Steam3 as someone"
printf 'STEAM GUARD! Please enter your 2 factor auth code from your authenticator app: '
read code
[ "$code" = "12345" ] || { echo "Login Failure: TwoFactorCodeMismatch"; exit 1; }
echo "Use the Steam Mobile App to confirm your sign in..."
echo " 12.50% depot/a.dat"
echo " 80.00% depot/b.dat"
echo "Total downloaded: 100 bytes"
"""

@main @MainActor struct Test {
    static func check(_ ok: Bool, _ what: String) {
        guard ok else { print("FAILED: \(what)"); exit(1) }
    }
    static func until(_ what: String, _ ok: () -> Bool) async {
        for _ in 0..<400 { if ok() { return }; try? await Task.sleep(for: .milliseconds(25)) }
        check(false, what)
    }

    static func main() async throws {
        // The tool: pinned hash.
        let data = Data("not the tool".utf8)
        check(SteamDownloadTool.sha256.count == 64, "pinned hash")
        check(SteamDownloadTool.verifySha256(data: data, expected: SteamDownloadTool.hash(data)), "same bytes pass")
        check(!SteamDownloadTool.verifySha256(data: data), "other bytes fail the pinned hash")
        check(SteamDownloadTool.hash(Data()) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "SHA-256 of nothing")
        let scratch = FileManager.default.temporaryDirectory.appending(path: "macky-steam-\(UUID())")
        try FileManager.default.createDirectory(at: scratch, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: scratch) }
        let tool = SteamDownloadTool(folder: scratch.appending(path: "tools/dd"))
        do { try await tool.install(fetch: { _ in data }); check(false, "a wrong hash is refused") } catch { check(error as? SteamDownloadTool.Failure == .damaged, "damaged") }
        check(!tool.isInstalled, "nothing kept after a refusal")
        do { try await tool.install(fetch: { _ in throw URLError(.notConnectedToInternet) }); check(false, "offline") } catch { check(error as? SteamDownloadTool.Failure == .download, "offline is a download failure") }
        // A real zip, with its own hash: unpacked, executable.
        let src = scratch.appending(path: "src")
        try FileManager.default.createDirectory(at: src, withIntermediateDirectories: true)
        try "#!/bin/sh\n".write(to: src.appending(path: "DepotDownloader"), atomically: true, encoding: .utf8)
        let zip = scratch.appending(path: "t.zip")
        let made = Process()
        made.executableURL = URL(filePath: "/usr/bin/zip"); made.arguments = ["-q", "-j", zip.path, src.appending(path: "DepotDownloader").path]
        try made.run(); made.waitUntilExit()
        let zipped = try Data(contentsOf: zip)
        try await tool.install(fetch: { _ in zipped }, expected: SteamDownloadTool.hash(zipped))
        check(tool.isInstalled, "installed and executable")

        // The command never keeps the password in what is printed, and never remembers it.
        let command = SteamDownloadCommand(appId: 1234, directory: "/tmp/x", username: "ana", password: "s3cret")
        check(command.arguments == ["-app", "1234", "-os", "windows", "-dir", "/tmp/x", "-username", "ana", "-password", "s3cret"], "arguments")
        check(!command.arguments.contains("-remember-password"), "never remembers the password")
        check(!command.redactedDescription.contains("s3cret") && command.redactedDescription.hasSuffix("-password ***"), "redacted")

        // The parser.
        typealias E = SteamDownloadEvent
        check(SteamDownloadParser.parse(" 45.67% depot/file.bin") == E.progress(0.4567, "depot/file.bin"), "progress")
        check(SteamDownloadParser.parse("100.00% x") == E.progress(1, "x"), "progress 100")
        check(SteamDownloadParser.parse("STEAM GUARD! Please enter your 2 factor auth code from your authenticator app: ") == E.needsCode(.authenticator), "authenticator")
        check(SteamDownloadParser.parse("STEAM GUARD! Please enter the auth code sent to the email at a***@b.com: ") == E.needsCode(.email), "email")
        check(SteamDownloadParser.parse("Please enter the auth code sent to the email at x") == E.needsCode(.email), "email code")
        check(SteamDownloadParser.parse("Use the Steam Mobile App to confirm your sign in...") == E.needsMobileConfirmation, "mobile")
        check(SteamDownloadParser.parse("Total downloaded: 5 GB (5 GB) in 3 minutes") == E.success, "success")
        for bad in ["Login Failure: InvalidPassword", "AccountLogonDenied", "Unable to login: LoginFailure"] { check(SteamDownloadParser.parse(bad) == E.failure(.credentials), bad) }
        for bad in ["Account does not have license for app 1", "App 1 is not available from this account", "AccessDenied"] { check(SteamDownloadParser.parse(bad) == E.failure(.noLicense), bad) }
        check(SteamDownloadParser.parse("Error: boom") == E.failure(.other), "generic failure")
        check(SteamDownloadParser.parse("Logging in…") == nil && SteamDownloadParser.parse("") == nil && SteamDownloadParser.parse("101% no") == nil, "noise is ignored")
        var buffer = SteamLineBuffer()
        check(buffer.add(Data("a\nb".utf8)) == ["a"] && buffer.pending == "b", "a line waits for its end")

        // A pretend tool, end to end: prompt without a new line, code on stdin, progress, done.
        let fake = scratch.appending(path: "fake")
        try script.write(to: fake, atomically: true, encoding: .utf8)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: fake.path)
        let downloader = SteamDownloader()
        var finished: String?
        downloader.onFinished = { finished = $0 }
        downloader.start(command, executable: fake)
        await until("asks for the code") { downloader.phase == .needsCode(.authenticator) }
        downloader.send(code: "12345")
        await until("done") { finished != nil }
        check(finished == "/tmp/x" && downloader.phase == .done("/tmp/x"), "hands the folder back")

        // A wrong code is a failure of its own, and cancel leaves nothing running.
        let again = SteamDownloader()
        again.start(command, executable: fake)
        await until("asks again") { again.phase == .needsCode(.authenticator) }
        again.send(code: "00000")
        await until("code refused") { again.phase == .failed(.code) }
        let slow = scratch.appending(path: "slow")
        try "#!/bin/sh\nsleep 30\n".write(to: slow, atomically: true, encoding: .utf8)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: slow.path)
        let third = SteamDownloader()
        third.start(command, executable: slow)
        await until("signing in") { third.phase == .signingIn }
        third.cancel()
        check(third.phase == .idle && !third.isBusy, "cancelled")
        try await Task.sleep(for: .milliseconds(300))
        check(third.phase == .idle, "cancel is not turned into a failure")
        print("steam download: ok")
    }
}
