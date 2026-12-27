// A whole launcher for a game that is played from where its store put it: home, copy, settings, the preparation and
// playing. The game brings a GameLauncher (its name, its helper and its skin) and calls `run()`; the helper answers
// steps, prepare, install_tools, play, settings, set language, texts and art (docs/launcher.md).
//   <launcher>                 opens it
//   <launcher> --shots <dir>   writes one picture per screen and state, and quits (design checks)
import SwiftUI

@MainActor struct GameLauncher {
    var title: String                       // the game's name, never translated
    var bundleIdentifier: String
    var helper: String                      // in Contents/Helpers
    var log: URL                            // of the last game
    var saves: (_ state: String) -> String  // folder with the saved games
    var appearance: NSAppearance.Name = .darkAqua
    /// Its look, with the pictures of the copy. `done`: how much of the preparation is finished, 0...1.
    var skin: (_ art: [String: NSImage], _ done: Double) -> LauncherSkin
    /// What the home shows when the game is ready.
    var picture: (_ art: [String: NSImage], _ skin: LauncherSkin) -> AnyView
}

@MainActor @Observable final class GameModel {
    enum Stage { case home, playing, storeClosed, crashed, failed }

    let game: GameLauncher
    let run: PrepareRun
    let update: AppUpdate
    private let helper: URL
    var section = LauncherSection.home
    fileprivate(set) var stage = Stage.home
    private(set) var texts: [String: String] = [:]
    private(set) var languages: [(String, String)] = []
    private(set) var systemLanguage = ""
    private(set) var language = "en"
    private(set) var languageChoice = ""
    private(set) var root = ""
    private(set) var state = ""
    private(set) var art: [String: NSImage] = [:]
    @ObservationIgnored private var process: Process?
    @ObservationIgnored fileprivate var window: GameWindow?

    init(_ game: GameLauncher) {
        self.game = game
        helper = Bundle.main.bundleURL.appending(path: "Contents/Helpers/\(game.helper)")
        run = PrepareRun(helper: helper)
        update = AppUpdate(helper: helper)
        run.say = { [weak self] run in
            guard let self else { return }
            AccessibilityNotification.Announcement(run.failure(self.text) ?? run.explanation(self.text)).post()
            if case .failed = run.phase { self.section = .home }
            if run.isReady { NSApp.requestUserAttention(.informationalRequest) }
        }
    }

    func text(_ key: String, _ values: [String] = []) -> String {
        var s = texts[key] ?? key
        for (i, v) in values.enumerated() { s = s.replacingOccurrences(of: "{\(i)}", with: v) }
        return s
    }
    var skin: LauncherSkin {
        let all = max(1, run.names.count), left = run.isReady ? 0 : run.names.isEmpty ? all : run.pending.count
        return game.skin(art, Double(all - left) / Double(all))
    }

    @discardableResult private func ask(_ arguments: [String], _ each: (HelperLine) -> Void = { _ in }) async -> HelperEnd {
        await HelperRun(helper: helper, arguments: arguments).finish(each)
    }
    private func read(_ line: HelperLine) {
        guard line.text("result") == "settings" else { return }
        root = line.text("root"); state = line.text("state_dir"); language = line.text("language"); languageChoice = line.text("language_choice")
    }
    private func loadTexts() async {
        var texts: [String: String] = [:], languages: [(String, String)] = []
        await ask(["texts", Bundle.main.resourceURL?.appending(path: "locale").path ?? ""]) { line in
            switch line.text("result") {
            case "text": texts[line.text("key")] = line.text("value")
            case "language": languages.append((line.text("code"), line.text("name")))
            case "system_language": systemLanguage = line.text("name")
            default: break
            }
        }
        self.texts = texts; self.languages = languages
        NSApp.mainMenu = makeMenu()
    }
    fileprivate func loadArt() async {
        var pictures: [String: NSImage] = [:]
        await ask(["art"]) { line in
            if let data = Data(base64Encoded: line.text("png")), let image = NSImage(data: data) { pictures[line.text("name")] = image }
        }
        if !pictures.isEmpty { art = pictures }
    }
    func open() async {
        await ask(["settings"], read)
        await loadTexts()
        Task { await loadArt() }
        await run.look()
        Task { await update.look() }
    }
    /// Without a window: what a new version has to manage before it takes the place of this one.
    func opens() async -> Bool {
        await ask(["settings"], read)
        await loadTexts()
        await run.look()
        return !texts.isEmpty && !state.isEmpty && !run.names.isEmpty
    }
    func setLanguage(_ code: String) {
        languageChoice = code
        Task { await ask(["set", "language", code], read); await loadTexts() }
    }
    /// The window came back: a store may have updated the game, a disk may be there again.
    func refresh() async {
        guard stage != .playing, !run.isWorking else { return }
        await ask(["settings"], read)
        await run.look()
    }

    var hasLog: Bool { FileManager.default.fileExists(atPath: game.log.path) }
    func openLog() {
        let prepare = URL(filePath: state).appending(path: "prepare")
        // What went wrong while preparing is in its own folder; the game's log is of the last time it was played.
        NSWorkspace.shared.open(run.isReady && hasLog ? game.log : prepare)
    }
    func open(folder: String) { NSWorkspace.shared.open(URL(filePath: folder)) }

    func play() {
        guard process == nil else { return }
        let now = Process()
        now.executableURL = helper
        now.arguments = ["play"]
        try? FileManager.default.createDirectory(at: game.log.deletingLastPathComponent(), withIntermediateDirectories: true)
        FileManager.default.createFile(atPath: game.log.path, contents: nil, attributes: [.posixPermissions: 0o600])
        let output = (try? FileHandle(forWritingTo: game.log)) ?? .nullDevice
        now.standardOutput = output; now.standardError = output
        now.environment = ProcessInfo.processInfo.environment.merging(window?.environment ?? [:]) { $1 }
        now.terminationHandler = { _ in Task { @MainActor [self] in await self.ended() } }
        do { try now.run() } catch { stage = .failed; return }
        process = now
        stage = .playing; section = .home
        window?.follow(now)  // the helper becomes the game, so it keeps this process
        NSApp.setActivationPolicy(.accessory)  // one icon in the Dock: the game's
    }
    private func ended() async {
        let failed = process.map { $0.terminationReason == .uncaughtSignal || $0.terminationStatus != 0 } ?? false
        process = nil
        stage = .home
        if failed {
            // The helper says why the game did not even start; after that, it is the game's own end.
            let start = (try? FileHandle(forReadingFrom: game.log).read(upToCount: 4096)) ?? Data()
            let said = start.split(separator: 0x0A).prefix(3).compactMap { HelperLine(Data($0)) }.first { $0.text("step") == "play" }?.text("error")
            stage = said == "store_closed" ? .storeClosed : said == "not_ready" ? .home : .crashed
        }
        window?.stop()
        NSApp.setActivationPolicy(.regular)
        NSApp.windows.first { $0.contentView is NSHostingView<GameRoot> }?.makeKeyAndOrderFront(nil)
        NSApp.activate()
        await refresh()
    }

    /// The standard menu, so Cmd+Q, Cmd+W and Cmd+H work.
    private func makeMenu() -> NSMenu {
        let bar = NSMenu(), app = NSMenu(), window = NSMenu(title: text("macky.launcher.window"))
        app.addItem(withTitle: text("macky.launcher.menu_hide", [game.title]), action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        app.addItem(.separator())
        app.addItem(withTitle: text("macky.launcher.menu_quit", [game.title]), action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        window.addItem(withTitle: text("macky.launcher.menu_minimize"), action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        window.addItem(withTitle: text("macky.launcher.menu_close"), action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        for menu in [app, window] { let item = NSMenuItem(); item.submenu = menu; bar.addItem(item) }
        return bar
    }
}

struct GameRoot: View {
    @Bindable var model: GameModel
    private var skin: LauncherSkin { model.skin }
    private func t(_ key: String, _ values: String...) -> String { model.text("macky.launcher." + key, values) }

    private var button: (label: String, action: MainAction, perform: () -> Void) {
        if let step = model.run.button(model.text) { return (step.label, step.action, step.perform) }
        if model.stage == .storeClosed { return (t("open_steam"), .openStore, { PrepareRun.openSteam(); model.stage = .home }) }
        if model.update.isWorking { return (t("updating"), .working(model.update.fraction), {}) }  // not over a game that is open
        return (t("play"), .play, { model.play() })
    }

    var body: some View {
        let main = button
        LauncherLayout(skin: skin, labels: [.home: t("home"), .copy: t("step_copy"), .settings: t("settings")],
                       actionLabel: main.label, version: t("version", Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? ""),
                       action: main.action, section: $model.section, perform: main.perform) {
            switch model.section {
            case .home, .content: home
            case .copy: copy
            case .settings: settings
            }
        }
        .buttonStyle(PanelButtonStyle(skin: skin))
        .toggleStyle(PanelToggleStyle(skin: skin))
        .progressViewStyle(PanelProgressStyle(skin: skin))
        .frame(width: 860, height: 600)
        .environment(\.locale, Locale(identifier: model.language))
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in Task { await model.refresh() } }
    }

    private var steps: some View { PrepareSteps(skin: skin, run: model.run, text: model.text, openLog: { model.openLog() }) }

    @ViewBuilder private var home: some View {
        if !model.run.isReady {
            PanelPage(skin: skin, title: t("step_prepare"), subtitle: t("needed")) { steps }
        } else {
            PanelPage(skin: skin, title: model.game.title, subtitle: subtitle) {
                model.game.picture(model.art, skin)
                if model.update.version != nil {
                    PanelCard(skin: skin) { UpdateRow(skin: skin, update: model.update, text: model.text, blocked: model.stage == .playing) }
                }
                if model.stage == .crashed || model.stage == .failed {
                    HStack { Spacer(); Button(t("open_log")) { model.openLog() } }
                }
            }
        }
    }
    private var subtitle: String {
        switch model.stage {
        case .storeClosed: t("error_store_closed")
        case .crashed, .failed: t("crashed_title") + ". " + t("crashed_text")
        default: t("all_ready")
        }
    }

    private var copy: some View {
        PanelPage(skin: skin, title: t("step_copy")) {
            PanelCard(skin: skin) {
                PanelRow(skin: skin, title: t("files_row"), detail: model.root.isEmpty ? t("error_copy_missing") : short(model.root)) {
                    if !model.root.isEmpty { Button(t("open_folder")) { model.open(folder: model.root) } }
                }
                PanelDivider(skin: skin)
                PanelRow(skin: skin, title: t("saves_row"), detail: short(model.game.saves(model.state))) {
                    Button(t("open_folder")) { model.open(folder: model.game.saves(model.state)) }
                        .disabled(!FileManager.default.fileExists(atPath: model.game.saves(model.state)))
                }
            }
            Text(t("installation")).font(skin.heading(15)).accessibilityAddTraits(.isHeader)
            steps
        }
    }
    private func short(_ path: String) -> String { path.replacingOccurrences(of: NSHomeDirectory(), with: "~") }

    private var settings: some View {
        PanelPage(skin: skin, title: t("settings")) {
            PanelCard(skin: skin) {
                PanelRow(skin: skin, title: t("language"), detail: t("language_app_detail")) {
                    PanelPicker(skin: skin, label: t("language"), options: [("", t("follow_system", model.systemLanguage))] + model.languages, setsFirstApart: true,
                                selection: Binding(get: { model.languageChoice }, set: { model.setLanguage($0) }))
                }
                if model.update.version != nil {
                    PanelDivider(skin: skin)
                    UpdateRow(skin: skin, update: model.update, text: model.text, blocked: model.run.isWorking || model.stage == .playing)
                }
                PanelDivider(skin: skin)
                PanelRow(skin: skin, title: t("log_row"), detail: t("log_detail")) {
                    Button(t("open_log")) { model.openLog() }.disabled(!model.hasLog)
                }
            }
        }
    }
}

@MainActor private final class LauncherDelegate: NSObject, NSApplicationDelegate {
    let model: GameModel
    init(_ model: GameModel) { self.model = model }
    func applicationDidFinishLaunching(_ notification: Notification) {
        let window = makeWindow(model)
        model.window = GameWindow(over: window)
        Task {
            await model.open()
            window.makeKeyAndOrderFront(nil)
            NSApp.activate()
        }
    }
    /// Closing the window quits, but not while the game it started is open.
    func applicationShouldTerminateAfterLastWindowClosed(_ app: NSApplication) -> Bool { model.stage != .playing }
    /// What is being prepared keeps what it finished, and the next time goes on from there.
    func applicationWillTerminate(_ notification: Notification) { model.run.pause(); model.update.pause() }
}

@MainActor private func makeWindow(_ model: GameModel) -> NSWindow {
    let w = NSWindow(contentRect: .init(x: 0, y: 0, width: 860, height: 600), styleMask: [.titled, .closable, .miniaturizable, .fullSizeContentView],
                     backing: .buffered, defer: false)
    w.title = model.game.title
    w.titleVisibility = .hidden  // the logo says it; VoiceOver still reads the title
    w.titlebarAppearsTransparent = true
    w.appearance = NSAppearance(named: model.game.appearance)
    let host = NSHostingView(rootView: GameRoot(model: model))
    host.safeAreaRegions = []
    host.sizingOptions = []
    w.contentView = host
    w.isReleasedWhenClosed = false
    w.center()
    return w
}

extension GameLauncher {
    func run() {
        let app = NSApplication.shared, model = GameModel(self), arguments = CommandLine.arguments
        if let i = arguments.firstIndex(of: "--shots"), i + 1 < arguments.count {
            app.setActivationPolicy(.prohibited)
            Task { await shots(model, to: arguments[i + 1]); exit(0) }
            app.run()
        }
        if arguments.contains("--opens") {
            app.setActivationPolicy(.prohibited)
            Task { let ok = await model.opens(); _ = makeWindow(model); exit(ok ? 0 : 1) }
            app.run()
        }
        let delegate = LauncherDelegate(model)
        app.delegate = delegate
        app.setActivationPolicy(.regular)
        app.run()
        withExtendedLifetime(delegate) {}
    }

    private func shots(_ model: GameModel, to folder: String) async {
        try? FileManager.default.createDirectory(atPath: folder, withIntermediateDirectories: true)
        await model.open()
        await model.loadArt()
        let window = makeWindow(model)
        window.setFrameOrigin(.init(x: -5000, y: -5000))
        window.orderBack(nil)
        func shot(_ name: String) async {
            try? await Task.sleep(for: .milliseconds(250))
            let view = window.contentView!.superview!  // with the title bar
            guard let rep = view.bitmapImageRepForCachingDisplay(in: view.bounds) else { return }
            view.cacheDisplay(in: view.bounds, to: rep)
            try? rep.representation(using: .png, properties: [:])?.write(to: URL(filePath: "\(folder)/\(name).png"))
        }
        await shot("now-home")
        for (name, phase, done, fraction) in PrepareRun.examples {
            model.run.show(phase, done: done, fraction: fraction)
            await shot("home-\(name)")
        }
        for section in [LauncherSection.copy, .settings] { model.section = section; await shot(section.rawValue) }
        model.section = .home
        for (name, phase) in AppUpdate.examples { model.update.show(phase); await shot("home-update-\(name)") }
        model.update.show(nil)
        for stage in [GameModel.Stage.storeClosed, .crashed] { model.stage = stage; await shot("home-\(stage)") }
    }
}
