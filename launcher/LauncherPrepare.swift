// The preparation of a game as the player sees it: four steps (your copy, Apple's tools, prepare the game, play) over
// the longer list the helper works through (include/macky/step_list.hpp). A state of the launcher, not another window:
// the round button does the next step and `PrepareSteps` shows them all. Shared by every game and by MackyStore.
//
// Texts are macky-core's (`macky.launcher.*`, locale/*.strings); each launcher hands over its lookup.
import SwiftUI

/// What the player sees. The helper may have several steps for one of these.
enum PlayerStep: Int, CaseIterable, Identifiable {
    case copy, tools, prepare, play
    var id: Int { rawValue }
    static func of(_ name: String) -> PlayerStep {
        switch name {
        case "copy": .copy
        case "tools", "converter": .tools
        default: .prepare
        }
    }
}

/// One preparation: starts the helper, follows it and stops it. Everything it knows comes from the helper's lines.
@MainActor @Observable final class PrepareRun {
    enum Phase: Equatable {
        case unknown, needed, running, pausing, paused, ready
        case failed(code: String, detail: String)
    }
    enum RowState { case done, now, waiting, failed }

    private(set) var phase = Phase.unknown
    private(set) var names: [String] = []      // the helper's steps, in order
    private(set) var pending: [String] = []
    private(set) var current = ""
    private(set) var fraction: Double?         // of the current step, only with a real count
    private(set) var notice = ""               // done, but something was left out ("failed=3")

    private let helper: URL
    private let arguments: (_ command: String) -> [String]
    private(set) var isInstallingTools = false // Apple's window is open
    private(set) var isGettingConverter = false // Apple's page was opened
    private(set) var isOpeningSteam = false    // Steam was launched and we wait for it to come up
    private var triedAutoSteam = false
    private var run: HelperRun?
    private var watching = false                // the work is another launcher's (or MackyStore's): this one shows it
    @ObservationIgnored private var looking: Task<Void, Never>?

    /// `arguments`: the helper's own for "steps" (only says what is missing), "prepare" and "install_tools".
    init(helper: URL, arguments: @escaping (_ command: String) -> [String] = { [$0] }) {
        self.helper = helper
        self.arguments = arguments
    }

    var isReady: Bool { phase == .ready }
    var isWorking: Bool { phase == .running || phase == .pausing }
    /// Where the player is: the first step with something missing.
    var player: PlayerStep { isReady ? .play : PlayerStep.of(current.isEmpty ? pending.first ?? "" : current) }

    func state(of step: PlayerStep) -> RowState {
        if step == .play { return isReady ? .now : .waiting }
        if step == player { if case .failed = phase { return .failed } else { return .now } }
        return pending.contains { PlayerStep.of($0) == step } || names.isEmpty ? .waiting : .done
    }
    /// Relative duration weight of a helper step inside a player step, for the segmented progress bar.
    static func stepWeight(_ name: String) -> Double {
        switch name {
        case "steam_client": 4
        case "libraries": 12
        case "capture": 12
        case "translate": 58
        case "graphics": 14
        default: 15
        }
    }

    /// "Part 2 of 4": the helper's steps inside the player's one.
    var part: (Int, Int)? {
        let inside = names.filter { PlayerStep.of($0) == player }
        guard inside.count > 1, let i = inside.firstIndex(of: current) else { return nil }
        return (i + 1, inside.count)
    }

    /// Normalized positions (0 < m < 1) where each substep of the current player step ends, except the last.
    var segmentMarks: [Double] {
        let inside = names.filter { PlayerStep.of($0) == player }
        guard inside.count > 1 else { return [] }
        let total = inside.reduce(0.0) { $0 + Self.stepWeight($1) }
        guard total > 0 else { return [] }
        var acc = 0.0
        var marks: [Double] = []
        for s in inside.dropLast() {
            acc += Self.stepWeight(s)
            marks.append(acc / total)
        }
        return marks
    }

    /// Weighted progress across all substeps of the current player step.
    var overallFraction: Double? {
        let inside = names.filter { PlayerStep.of($0) == player }
        guard inside.count > 1 else { return fraction }
        let totalWeight = inside.reduce(0.0) { $0 + Self.stepWeight($1) }
        guard totalWeight > 0 else { return fraction }
        let doneWeight = inside.filter { !pending.contains($0) }.reduce(0.0) { $0 + Self.stepWeight($1) }
        var totalDone = doneWeight
        if !current.isEmpty, inside.contains(current), pending.contains(current) {
            totalDone += Self.stepWeight(current) * (fraction ?? 0)
        }
        if doneWeight == 0, fraction == nil, isWorking { return nil }
        return min(1.0, totalDone / totalWeight)
    }

    /// Asks what is missing without doing anything. On every launch and every time the window comes back.
    func look() async {
        guard !isWorking else { return }
        let before = phase
        names = []; pending = []
        var known = false, last = ""
        _ = await HelperRun(helper: helper, arguments: arguments("steps")).finish { known = true; last = $0.text("run"); self.read($0) }
        guard !isWorking else { return }
        current = ""
        if known, pending.isEmpty { phase = .ready }
        else if last == "working" { start(); watching = run != nil }
        else if last == "stopped" { phase = .paused }
        else if case .failed = before {} else if before != .paused { phase = .needed }
    }

    func start() {
        guard run == nil, !isOpeningSteam else { return }
        triedAutoSteam = false
        if needsSteamBeforePrepare(), !steamRunning(), steamInstalled() {
            openSteamAndRun()
            return
        }
        runPrepareHelper()
    }
    private func openSteamAndRun() {
        guard run == nil else { return }
        looking?.cancel()
        watching = false; isGettingConverter = false
        phase = .running; isOpeningSteam = true; triedAutoSteam = true; fraction = nil; notice = ""
        launchSteam()
        say?(self)
        looking = Task {
            let clock = ContinuousClock()
            let deadline = clock.now + steamWaitLimit
            while !Task.isCancelled && !steamRunning() {
                if clock.now >= deadline { break }
                try? await Task.sleep(for: steamPoll)
            }
            if Task.isCancelled {
                isOpeningSteam = false
                if phase == .pausing { phase = .paused }
                return
            }
            if steamRunning() {
                if steamWarmup > .zero {
                    try? await Task.sleep(for: steamWarmup)
                    if Task.isCancelled {
                        isOpeningSteam = false
                        if phase == .pausing { phase = .paused }
                        return
                    }
                }
                isOpeningSteam = false
                looking = nil
                runPrepareHelper()
                return
            }
            isOpeningSteam = false
            looking = nil
            phase = .failed(code: "store_closed", detail: "")
            say?(self)
        }
    }
    private func runPrepareHelper() {
        guard run == nil else { return }
        looking?.cancel()
        watching = false; isGettingConverter = false; isOpeningSteam = false
        let now = HelperRun(helper: helper, arguments: arguments("prepare"))
        run = now
        phase = .running; fraction = nil; notice = ""
        Task {
            let end = await now.finish { self.read($0) }
            run = nil
            if end != .cancelled { fraction = nil }  // paused: how far it was stays in view
            switch end {
            case .done: phase = .ready; current = ""
            case .cancelled: phase = .paused
            case .failed(let code, let detail):
                if code == "store_closed", !triedAutoSteam, !steamRunning(), steamInstalled() {
                    openSteamAndRun()
                    return
                }
                phase = .failed(code: code, detail: detail)
            }
            say?(self)
        }
    }
    /// What is finished stays on disk; the helper ends the piece in hand and closes.
    func pause() {
        guard phase == .running else { return }
        if isOpeningSteam {
            isOpeningSteam = false
            looking?.cancel()
            looking = nil
            phase = .paused
            say?(self)
            return
        }
        phase = .pausing
        run?.cancel()
    }
    /// The app closes. Its own work stops; the one it was watching goes on.
    func quit() { watching ? run?.leave() : pause() }
    /// Apple's own installer asks for the approval. When the tools are there the preparation goes on by itself.
    func installTools() {
        looking?.cancel()
        isInstallingTools = true
        looking = Task {
            defer { isInstallingTools = false }
            _ = await HelperRun(helper: helper, arguments: arguments("install_tools")).finish()
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(4))
                guard !Task.isCancelled else { return }
                await look()
                if !pending.contains("tools") { return start() }
            }
        }
    }

    /// Apple's page in the player's browser: they sign in there and open what it downloads. When the converter is there the
    /// preparation goes on by itself.
    func getConverter() {
        looking?.cancel()
        looking = Task {
            guard let page = await findConverter() else {
                if !Task.isCancelled { phase = .failed(code: "converter_offline", detail: ""); say?(self) }
                return
            }
            guard !Task.isCancelled else { return }
            phase = .failed(code: "converter_missing", detail: "")
            isGettingConverter = true
            openPage(page)
            say?(self)
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(4))
                guard !Task.isCancelled else { return }
                await look()
                guard names.contains("converter") else { return }
                if !pending.contains("converter") { return start() }
            }
        }
    }
    @ObservationIgnored var findConverter: () async -> URL? = { await AppleConverter.find() }
    @ObservationIgnored var openPage: (URL) -> Void = { NSWorkspace.shared.open($0) }
    @ObservationIgnored var needsSteamBeforePrepare: () -> Bool = { false }
    @ObservationIgnored var steamInstalled: () -> Bool = { NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.valvesoftware.steam") != nil }
    @ObservationIgnored var steamRunning: () -> Bool = { !NSRunningApplication.runningApplications(withBundleIdentifier: "com.valvesoftware.steam").isEmpty }
    @ObservationIgnored var launchSteam: () -> Void = { PrepareRun.openSteam() }
    @ObservationIgnored var steamWaitLimit: Duration = .seconds(45)
    @ObservationIgnored var steamPoll: Duration = .seconds(1)
    @ObservationIgnored var steamWarmup: Duration = .seconds(2)

    /// VoiceOver hears each step begin and end, never the count.
    @ObservationIgnored var say: ((PrepareRun) -> Void)?

    private func read(_ line: HelperLine) {
        if line.text("result") == "steps" { names = line.list("names"); pending = line.list("pending"); return }
        let step = line.text("step")
        guard !step.isEmpty else { return }
        switch line.text("state") {
        case "running":
            if step != current { current = step; fraction = nil; say?(self) }
            fraction = line.fraction
        case "done":
            pending.removeAll { $0 == step }
            if !line.text("detail").isEmpty { notice = line.text("detail") }
        default: break
        }
    }
}

/// Design checks only: the wizard in a state, without a helper.
extension PrepareRun {
    static let examples: [(String, Phase, Int, Double?)] = [
        ("needed", .needed, 0, nil), ("capture", .running, 4, nil), ("translate", .running, 5, 0.42), ("paused", .paused, 5, nil),
        ("tools", .failed(code: "tools_missing", detail: ""), 1, nil), ("converter", .failed(code: "converter_missing", detail: ""), 2, nil), ("no_page", .failed(code: "converter_offline", detail: ""), 2, nil),
        ("store", .failed(code: "store_closed", detail: ""), 4, nil),
        ("space", .failed(code: "no_space", detail: "2300"), 0, nil), ("failed", .failed(code: "build_failed", detail: ""), 5, nil), ("ready", .ready, 7, nil)]
    func show(_ phase: Phase, done: Int, fraction: Double?, getting: Bool = false) {
        isGettingConverter = getting
        names = ["copy", "tools", "converter", "libraries", "capture", "translate", "graphics"]
        pending = Array(names.dropFirst(done))
        self.phase = phase; self.fraction = fraction
        current = phase == .needed || phase == .ready ? "" : pending.first ?? ""
    }
}

/// How a launcher looks texts up: key and values for {0}, {1}.
typealias LauncherText = @MainActor (_ key: String, _ values: [String]) -> String

extension PrepareRun {
    /// The round button: what it does, its label and its action. nil when the game can be played: that one is the launcher's.
    func button(_ text: LauncherText) -> (label: String, action: MainAction, perform: () -> Void)? {
        switch phase {
        case .ready: nil
        case .unknown: (text("macky.launcher.checking", []), .working(nil), {})
        case .needed: (text("macky.launcher.prepare", []), .prepare, { self.start() })
        case .running: (text("macky.launcher.pause", []), .pause(overallFraction ?? fraction), { self.pause() })
        case .pausing: (text("macky.launcher.pausing", []), .working(overallFraction ?? fraction), {})
        case .paused: (text("macky.launcher.continue", []), .prepare, { self.start() })
        case .failed("tools_missing", _): (text("macky.launcher.install_tools", []), .install, { self.installTools() })
        case .failed("converter_missing", _), .failed("converter_offline", _): (text("macky.launcher.get_converter", []), .install, { self.getConverter() })
        case .failed("store_closed", _): (text("macky.launcher.open_steam", []), .openStore, { self.openSteamAndRun() })
        case .failed: (text("macky.launcher.retry", []), .retry, { self.start() })
        }
    }

    static func openSteam() {
        guard let app = NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.valvesoftware.steam") else { return }
        NSWorkspace.shared.openApplication(at: app, configuration: .init())
    }

    func failure(_ text: LauncherText) -> String? {
        guard case .failed(let code, let detail) = phase else { return nil }
        if code == "converter_missing", isGettingConverter { return text("macky.launcher.converter_waiting_text", []) }
        let known = ["copy_missing", "copy_incomplete", "copy_updating", "copy_too_old", "copy_too_new", "copy_unsupported", "no_space",
                     "tools_missing", "store_closed", "converter_missing", "converter_offline", "steam_client_offline"]
        guard known.contains(code) else { return text("macky.launcher.error_other", []) }
        let gigabytes = String(max(1, ((Int(detail) ?? 0) + 999) / 1000))  // no_space brings the MB that are missing
        return text("macky.launcher.error_\(code)", code == "no_space" ? [gigabytes] : [])
    }
    /// What the current step is doing, for a person.
    func explanation(_ text: LauncherText) -> String {
        if isOpeningSteam { return text("macky.launcher.steam_waiting_title", []) }
        switch phase {
        case .ready: return text("macky.launcher.all_ready", [])
        case .paused: return text("macky.launcher.paused", [])
        default: break
        }
        switch isWorking ? current : "" {
        case "copy": return text("macky.launcher.doing_copy", [])
        case "tools": return text("macky.launcher.doing_tools", [])
        case "steam_client": return text("macky.launcher.doing_steam_client", [])
        case "capture": return text("macky.launcher.doing_capture", [])
        case "graphics": return text("macky.launcher.doing_graphics", [])
        case "": return text("macky.launcher.needed", [])
        default: return text("macky.launcher.doing_translate", [])
        }
    }
}

/// Every step: done, in progress and pending. For the home of a launcher that is not ready and for its Installation section.
struct PrepareSteps: View {
    let skin: LauncherSkin
    let run: PrepareRun
    let text: LauncherText
    var openLog: (() -> Void)?

    var body: some View {
        PanelCard(skin: skin) {
            ForEach(PlayerStep.allCases) { step in
                if step != .copy { PanelDivider(skin: skin).padding(.vertical, 8) }
                row(step)
            }
        }
    }

    private func row(_ step: PlayerStep) -> some View {
        let state = run.state(of: step), name = text("macky.launcher.step_\(step)", [])
        return HStack(alignment: .top, spacing: 13) {
            badge(step, state).accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 7) {
                HStack(alignment: .firstTextBaseline) {
                    Text(name).font(skin.heading(15))
                    Spacer(minLength: 8)
                    Text(status(state)).font(skin.text(13))
                }
                .frame(minHeight: 28)
                .accessibilityElement(children: .ignore)
                .accessibilityLabel(text("macky.launcher.step_n", [String(step.rawValue + 1), String(PlayerStep.allCases.count), name]))
                .accessibilityValue(status(state))
                if step == run.player, step != .play { current(step) }
            }
        }
        .opacity(state == .waiting ? 0.8 : 1)
    }

    /// The step in hand: what it does, how far it is, and the ways out.
    @ViewBuilder private func current(_ step: PlayerStep) -> some View {
        if let failure = run.failure(text) { PanelNote(skin: skin, text: failure) }
        else if run.phase != .needed { Text(run.explanation(text)).font(skin.text(13)).fixedSize(horizontal: false, vertical: true) }  // the page already says it
        if run.isWorking {
            // A bar that fills only with a real count; without one it only says that it goes on.
            let shown = run.overallFraction ?? run.fraction
            let marks = step == .prepare ? run.segmentMarks : []
            if let done = shown {
                if marks.isEmpty {
                    ProgressView(value: done).accessibilityLabel(run.explanation(text))
                } else {
                    ProgressView(value: done)
                        .progressViewStyle(PanelProgressStyle(skin: skin, marks: marks))
                        .accessibilityLabel(run.explanation(text))
                }
            } else {
                if marks.isEmpty {
                    ProgressView().accessibilityLabel(run.explanation(text))
                } else {
                    ProgressView()
                        .progressViewStyle(PanelProgressStyle(skin: skin, marks: marks))
                        .accessibilityLabel(run.explanation(text))
                }
            }
        }
        if case .failed("converter_missing", _) = run.phase {
            VStack(alignment: .leading, spacing: 5) {
                ForEach(1...3, id: \.self) { i in
                    Text(verbatim: "\(i). " + text("macky.launcher.converter_guide\(i)_title", []) + ". " + text("macky.launcher.converter_guide\(i)_text", []))
                        .font(skin.text(13)).fixedSize(horizontal: false, vertical: true)
                }
            }
        }
        HStack(spacing: 9) {
            if run.isWorking { Text(amount).font(skin.text(12)).monospacedDigit().accessibilityHidden(true) }
            Spacer(minLength: 0)
            // The next step is always the round button's. Here go only the other ways out.
            if case .failed(let code, _) = run.phase {
                if ["tools_missing", "store_closed", "converter_missing"].contains(code) { Button(text("macky.launcher.retry", [])) { run.start() } }
                else if let openLog, ["build_failed", "capture_failed", "helper_stopped", "graphics_unavailable"].contains(code) {
                    Button(text("macky.launcher.open_log", [])) { openLog() }
                }
            }
        }
    }
    private var amount: String {
        [run.part.map { text("macky.launcher.part", [String($0.0), String($0.1)]) }, (run.overallFraction ?? run.fraction)?.formatted(.percent.precision(.fractionLength(0)))]
            .compactMap { $0 }.joined(separator: " · ")
    }

    private func status(_ state: PrepareRun.RowState) -> String {
        switch state {
        case .done: text("macky.launcher.done", [])
        case .waiting: text("macky.launcher.waiting", [])
        case .failed: text("macky.launcher.stopped", [])
        case .now: run.isReady ? "" : text(run.isWorking ? "macky.launcher.now" : "macky.launcher.next", [])
        }
    }

    @ViewBuilder private func badge(_ step: PlayerStep, _ state: PrepareRun.RowState) -> some View {
        if skin.stone != nil { StoneBadge(skin: skin, number: step.rawValue + 1, state: state, side: 28) } else { drawnBadge(step, state) }
    }
    private func drawnBadge(_ step: PlayerStep, _ state: PrepareRun.RowState) -> some View {
        let colors = state == .done ? skin.on : state == .waiting ? skin.button : skin.buttonOn
        return ZStack {
            Circle().fill(LinearGradient(colors: colors, startPoint: .top, endPoint: .bottom))
            Circle().strokeBorder(skin.outline, lineWidth: 1.5)
            if state == .now || state == .failed { Circle().inset(by: -1.5).stroke(skin.buttonOnEdge, lineWidth: 2.5) }
            switch state {
            case .done: Image(systemName: "checkmark").font(.system(size: 12, weight: .black))
            case .failed: Image(systemName: "exclamationmark").font(.system(size: 13, weight: .black))
            default: Text(verbatim: "\(step.rawValue + 1)").font(skin.heading(14))
            }
        }
        .foregroundStyle(state == .waiting ? skin.onButton : skin.onMark)
        .frame(width: 28, height: 28)
    }
}
