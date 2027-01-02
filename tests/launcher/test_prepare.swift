// The shared wizard's logic against a pretend helper (a shell script that writes the lines of step_lines.hpp):
//   swiftc -swift-version 6 -parse-as-library launcher/*.swift tests/launcher/test_prepare.swift -o t && ./t
import SwiftUI

private let script = """
#!/bin/sh
d="$(dirname "$0")"
list() { p=""; for s in copy tools converter capture translate graphics; do [ -e "$d/$s" ] || p="$p,\\"$s\\""; done
  r=""; [ -e "$d/run" ] && r=',"run":"'"$(cat "$d/run")"'"'
  echo '{"result":"steps","names":["copy","tools","converter","capture","translate","graphics"],"pending":['"${p#,}"']'"$r"'}'; [ -z "$p" ]; }
case "$1" in
steps) list; exit 0;;
install_tools) touch "$d/tools"; echo '{"step":"install_tools","state":"done"}'; exit 0;;
esac
trap 'echo "{\\"step\\":\\"$s\\",\\"state\\":\\"cancelled\\"}"; exit 2' TERM
list
for s in copy tools converter capture translate graphics; do
  [ -e "$d/$s" ] && continue
  echo '{"step":"'$s'","state":"running"}'
  if [ $s = tools ]; then echo '{"step":"tools","state":"failed","error":"tools_missing"}'; exit 1; fi
  if [ $s = converter ]; then echo '{"step":"converter","state":"failed","error":"converter_missing"}'; exit 1; fi
  if [ $s = translate ]; then [ -e "$d/die" ] && { rm "$d/die"; kill -9 $$; }
    echo '{"step":"translate","state":"running","done":1,"total":4}'; for i in 1 2 3 4 5 6 7 8 9 10; do sleep 0.1; done; fi
  touch "$d/$s"
  [ $s = graphics ] && echo '{"step":"graphics","state":"done","detail":"failed=3"}' || echo '{"step":"'$s'","state":"done"}'
done
echo '{"result":"ready"}'
"""

@MainActor private var last: PrepareRun?

@main @MainActor struct Test {
    static func check(_ ok: Bool, _ what: String) {
        guard ok else { print("FAILED: \(what)"); exit(1) }
    }
    static func until(_ what: String, _ ok: () -> Bool) async {
        for _ in 0..<400 { if ok() { return }; try? await Task.sleep(for: .milliseconds(25)) }
        check(false, "\(what) [\(last?.phase as Any) \(last?.current as Any) \(last?.pending as Any)]")
    }
    static func main() async throws {
        let folder = FileManager.default.temporaryDirectory.appending(path: "macky-wizard-\(UUID())")
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: folder) }
        let helper = folder.appending(path: "helper")
        try script.write(to: helper, atomically: true, encoding: .utf8)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: helper.path)
        let text: LauncherText = { key, values in ([key] + values).joined(separator: " ") }

        check(GameModel.playersTurn.contains("tools_missing") && GameModel.playersTurn.contains("steam_client_offline") && !GameModel.playersTurn.contains("build_failed"), "what the player solves is not a failure to report")
        let run = PrepareRun(helper: helper)
        last = run
        var said: [String] = []
        run.say = { said.append($0.failure(text) ?? $0.explanation(text)) }
        await run.look()
        check(run.phase == .needed && run.player == .copy, "first look: everything is missing")
        check(run.button(text)?.action == .prepare, "the button prepares")

        run.start()
        await until("Apple's tools are missing") { run.phase == .failed(code: "tools_missing", detail: "") }
        check(run.state(of: .copy) == .done && run.state(of: .tools) == .failed && run.state(of: .prepare) == .waiting, "rows after a failure")
        check(run.button(text)?.action == .install, "the button installs the tools")

        // Approved in Apple's window: it goes on by itself.
        run.installTools()
        await until("Apple's converter is missing") { run.phase == .failed(code: "converter_missing", detail: "") }
        check(run.state(of: .tools) == .failed && run.button(text)?.label == "macky.launcher.get_converter", "the button gets the converter")

        check(run.failure(text) == "macky.launcher.error_converter_missing" && !run.isGettingConverter, "says why before the button")

        // Without internet it says so, and the same button tries again.
        run.findConverter = { nil }
        run.getConverter()
        await until("no internet") { run.phase == .failed(code: "converter_offline", detail: "") }
        check(run.button(text)?.label == "macky.launcher.get_converter", "the button tries the page again")

        // The address of the file is the one that opens; installed, it goes on by itself.
        let apple = "https://developer.apple.com/services-account/download?path=/a.pkg"
        try (apple + "\n").write(to: folder.appending(path: "address"), atomically: true, encoding: .utf8)
        run.findConverter = { await AppleConverter.find(folder.appending(path: "address")) }
        var opened: [String] = [], told = ""
        run.openPage = { opened.append($0.absoluteString); told = run.failure(text) ?? ""; FileManager.default.createFile(atPath: folder.appending(path: "converter").path, contents: nil) }
        run.getConverter()
        await until("goes on to translate by itself") { run.current == "translate" && run.fraction == 0.25 }
        check(opened == [apple], "opens the address of the file, once")
        check(told == "macky.launcher.converter_waiting_text" && !run.isGettingConverter, "waits for Apple's installer, and only until it is there")
        for bad in ["", "http://developer.apple.com/a", "https://developer.apple.com.evil.com/a", "https://me@developer.apple.com/a", "https://evil.com/a", "file:///a"] {
            check(AppleConverter.address(in: bad) == nil, "refused: \(bad)")
        }
        let ours = URL(filePath: #filePath).deletingLastPathComponent().appending(path: "../../config/metal-shader-converter.txt")
        check(AppleConverter.address(in: try String(contentsOf: ours, encoding: .utf8)) != nil, "the address in config/ is good")
        check(run.part.map { $0.0 == 2 && $0.1 == 3 } == true, "part 2 of 3")
        let marks = run.segmentMarks
        check(marks.count == 2 && marks[0] > 0 && marks[0] < marks[1] && marks[1] < 1
              && abs(marks[0] - 12.0 / 84.0) < 0.001 && abs(marks[1] - (12.0 + 58.0) / 84.0) < 0.001,
              "segment marks for [capture, translate, graphics]")
        let expectedOverall = (12.0 + 58.0 * 0.25) / 84.0
        check(run.overallFraction.map { abs($0 - expectedOverall) < 0.001 } == true, "overall fraction during translate")
        if case .pause(let f?) = run.button(text)?.action {
            check(abs(f - expectedOverall) < 0.001, "the button pauses with overall fraction")
        } else {
            check(false, "the button pauses")
        }
        run.pause()
        check(run.phase == .pausing, "pausing")
        await until("paused") { run.phase == .paused }
        check(run.state(of: .prepare) == .now && run.state(of: .tools) == .done, "rows while paused")
        await run.look()
        check(run.phase == .paused, "looking again keeps the pause")

        // Killed in the middle: never taken for done, though a step before it was.
        FileManager.default.createFile(atPath: folder.appending(path: "die").path, contents: nil)
        try FileManager.default.removeItem(at: folder.appending(path: "capture"))
        run.start()
        await until("killed") { run.phase == .failed(code: "helper_stopped", detail: "") }
        check(run.button(text)?.action == .retry, "the button tries again")
        run.start()
        await until("ready") { run.isReady }
        check(run.notice == "failed=3" && run.button(text) == nil && run.player == .play, "ready to play")
        check(PlayerStep.allCases.dropLast().allSatisfy { run.state(of: $0) == .done }, "every row done")
        check(said.contains("macky.launcher.doing_translate") && said.contains("macky.launcher.paused") && said.last == "macky.launcher.all_ready", "VoiceOver")

        // Another launch: nothing is missing, nothing is shown.
        let next = PrepareRun(helper: helper)
        await next.look()
        check(next.isReady, "ready from the first look")

        // Paused in another launcher: this one offers to go on. Working in another one: it is shown, and quitting leaves it.
        try FileManager.default.removeItem(at: folder.appending(path: "translate"))
        try "stopped".write(to: folder.appending(path: "run"), atomically: true, encoding: .utf8)
        let other = PrepareRun(helper: helper)
        last = other
        await other.look()
        check(other.phase == .paused, "paused elsewhere")
        try "working".write(to: folder.appending(path: "run"), atomically: true, encoding: .utf8)
        let third = PrepareRun(helper: helper)
        last = third
        await third.look()
        await until("shows the work of another") { third.phase == .running && third.fraction == 0.25 }
        third.quit()
        await until("left") { !third.isWorking }

        // Proactive Steam open before prepare: launches Steam, waits, then prepares without ever hitting store_closed.
        try? FileManager.default.removeItem(at: folder.appending(path: "run"))
        FileManager.default.createFile(atPath: folder.appending(path: "translate").path, contents: nil)
        try? FileManager.default.removeItem(at: folder.appending(path: "capture"))
        let steamRun = PrepareRun(helper: helper)
        last = steamRun
        var steamUp = false
        var steamLaunches = 0
        var sawStoreClosed = false
        var steamSaid: [String] = []
        steamRun.needsSteamBeforePrepare = { true }
        steamRun.steamInstalled = { true }
        steamRun.steamRunning = { steamUp }
        steamRun.launchSteam = { steamLaunches += 1 }
        steamRun.steamWaitLimit = .seconds(5)
        steamRun.steamPoll = .milliseconds(20)
        steamRun.steamWarmup = .zero
        steamRun.say = { r in
            if case .failed("store_closed", _) = r.phase { sawStoreClosed = true }
            steamSaid.append(r.failure(text) ?? r.explanation(text))
        }
        await steamRun.look()
        check(steamRun.phase == .needed, "proactive steam: starts needed")
        steamRun.start()
        check(steamLaunches == 1, "proactive steam: launches Steam once")
        check(steamRun.isOpeningSteam && steamRun.explanation(text) == "macky.launcher.steam_waiting_title", "proactive steam: shows waiting for Steam")
        steamUp = true
        await until("proactive steam: finishes prepare") { steamRun.isReady }
        check(!sawStoreClosed && !steamRun.isOpeningSteam, "proactive steam: never failed with store_closed")
        check(steamSaid.first == "macky.launcher.steam_waiting_title", "proactive steam: announced waiting")

        // Timeout if Steam never opens: falls cleanly to store_closed.
        try? FileManager.default.removeItem(at: folder.appending(path: "capture"))
        let timeoutRun = PrepareRun(helper: helper)
        last = timeoutRun
        var timeoutLaunches = 0
        timeoutRun.needsSteamBeforePrepare = { true }
        timeoutRun.steamInstalled = { true }
        timeoutRun.steamRunning = { false }
        timeoutRun.launchSteam = { timeoutLaunches += 1 }
        timeoutRun.steamWaitLimit = .milliseconds(80)
        timeoutRun.steamPoll = .milliseconds(20)
        timeoutRun.steamWarmup = .zero
        await timeoutRun.look()
        timeoutRun.start()
        await until("steam timeout: store_closed") { timeoutRun.phase == .failed(code: "store_closed", detail: "") }
        check(timeoutLaunches == 1 && !timeoutRun.isOpeningSteam, "steam timeout: launched once and cleared flag")

        print("launcher wizard: ok")
    }
}
