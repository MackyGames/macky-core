// What a launcher knows and does. All the work is the helper's; this keeps its answers.
import SwiftUI

/// A copy of the game, as the helper describes it.
struct GameCopy: Equatable {
    var state: String, source: String, root: String, exe: String, origin: String
    var bytes: Int64
    var packs: [String]
    var packsUnknown: Bool                    // the store has not said yet which ones the player has
    var installed: Bool, unfinished: Bool
    var inPlace: Bool                         // its store's own folder: played from there, never copied nor deleted
    var playable: Bool { installed || (inPlace && state == "ok") }

    init(_ line: HelperLine) {
        state = line.text("state"); source = line.text("source"); root = line.text("root"); exe = line.text("exe"); origin = line.text("origin")
        bytes = line.number("bytes"); packs = line.list("packs"); packsUnknown = line.flag("packs_unknown")
        installed = line.flag("installed"); unfinished = line.flag("unfinished"); inPlace = line.flag("in_place")
    }
}

/// How far a long job is, and how long it has left once there is enough to tell.
struct HelperProgress {
    private(set) var done: Int64 = 0, total: Int64 = 0, detail = ""
    private var started = Date.now, first: Int64?
    private(set) var minutesLeft: Int?

    init() {}
    var fraction: Double? { total > 0 ? min(0.99, Double(done) / Double(total)) : nil }
    mutating func update(_ line: HelperLine) {
        guard line.number("total") > 0 else { return }
        done = line.number("done"); total = line.number("total"); detail = line.text("detail")
        if first == nil { first = done; started = .now }
        let elapsed = Date.now.timeIntervalSince(started), step = done - (first ?? 0)
        if elapsed > 8, step > 0 { minutesLeft = max(1, Int((Double(total - done) * elapsed / Double(step) / 60).rounded(.up))) }
    }
}

@MainActor @Observable final class GameModel {
    enum Page { case loading, wizard, launcher }
    /// Why the game can or cannot start, apart from what is left to prepare (`run`).
    enum Stage { case ready, offline, gone, steamClosed, playing, crashed }

    let game: GameLauncher
    let run: PrepareRun
    let update: AppUpdate
    let art = GameArt()
    private let helper: URL

    var page = Page.loading
    var step = WizardStep.welcome
    var stage = Stage.ready
    var section = LauncherSection.home { didSet { showsLegal = false } }
    /// The legal notice, over Settings.
    var showsLegal = false

    // Texts
    private(set) var texts: [String: String] = [:]
    private(set) var languages: [(String, String)] = []
    private(set) var systemLanguage = ""
    @ObservationIgnored private(set) var missing: Set<String> = []  // asked for and not there: a mistake, seen by --shots

    // Settings, as they are on disk
    private(set) var language = "en"
    private(set) var languageChoice = ""
    private(set) var fullscreen = false
    private(set) var surround = true
    private(set) var share = false
    private(set) var shareAsked = true
    private(set) var keepsLog = true
    private(set) var sendsReports = false      // failures go to us on their own, only with the player's yes
    private(set) var lastReport = ""           // file with what was sent last
    private(set) var updateChannel = "stable"  // "stable" (default) or "beta" (opt-in)
    private(set) var updatesEnabled = false    // true when Info.plist has MackyUpdateURL and MackyUpdateKey
    private(set) var root = ""
    private(set) var state = ""
    private var setupDone = false

    // Copies
    private(set) var found: [GameCopy] = []    // on this Mac, not ours
    var original: GameCopy?                    // the one being installed
    private(set) var ours: GameCopy?           // the installed one
    private(set) var steamHasLibrary = false
    private(set) var steamHasGame = false
    private var unpacked: String?              // what came out of a .zip, or of a download, deleted after the copy

    // Steam without Steam's client (LauncherSteamDownload.swift). The password and the code live here until they are used.
    let steamDownload = SteamDownloader()
    var steamUser = ""
    var steamPassword = ""
    var steamCode = ""
    var steamFolder = ""

    // Where
    var ownFolder: String?
    var chosenDisk = ""
    private(set) var disks = Disk.all
    var asksWhere = true

    // Work in progress
    private(set) var progress = HelperProgress()
    var asksToCancel = false
    private(set) var error = ""
    private(set) var failures = 0
    private(set) var report: URL?
    private(set) var reportFailed = false
    private(set) var withoutTools = false
    private var job: HelperRun?
    @ObservationIgnored private var process: Process?
    @ObservationIgnored private var waiting: Task<Void, Never>?
    @ObservationIgnored var window: GameWindow?

    init(_ game: GameLauncher) {
        self.game = game
        helper = Bundle.main.bundleURL.appending(path: "Contents/Helpers/\(game.helper)")
        run = PrepareRun(helper: helper)
        update = AppUpdate(helper: helper)
        run.say = { [weak self] run in self?.prepared(run) }
        run.needsSteamBeforePrepare = { [weak self] in self?.usesSteam ?? false }
        steamFolder = SteamLibraryLocator().defaultGameDirectory(installDir: game.resolvedSteamInstallDir)
        steamDownload.onFinished = { [weak self] folder in self?.adoptDownload(folder) }
    }

    // MARK: Texts

    /// The game's own text when it has one, or the one every launcher shares. {0}, {1}... are the values.
    func t(_ key: String, _ values: Any...) -> String { text("macky.launcher." + key, values.map { "\($0)" }) }
    func text(_ key: String, _ values: [String] = []) -> String {
        let own = key.replacingOccurrences(of: "macky.launcher.", with: game.prefix + ".launcher.")
        guard var s = texts[own] ?? texts[key] else { missing.insert(key); return key }
        for (i, v) in values.enumerated() { s = s.replacingOccurrences(of: "{\(i)}", with: v) }
        return s
    }
    var name: String { texts[game.prefix + ".launcher.name"] ?? game.title }
    func gigabytes(_ n: Int64) -> String {  // rounds down: never promises space that is not there
        "\((n / 1_000_000_000).formatted(.number.locale(Locale(identifier: language)))) GB"
    }
    func percent(_ n: Double) -> String { n.formatted(.percent.precision(.fractionLength(0)).locale(Locale(identifier: language))) }
    func short(_ path: String) -> String { path.replacingOccurrences(of: NSHomeDirectory(), with: "~") }
    func name(of copy: GameCopy) -> String { GameSource(rawValue: copy.source).flatMap { game.editions[$0] } ?? (copy.source == "pc" ? t("pc_install") : name) }

    /// The headings of the packs, in the order they appear.
    var packGroups: [String] { game.packs.reduce(into: []) { if !$0.contains($1.group) { $0.append($1.group) } } }

    /// How much of the preparation is finished, 0...1.
    var prepared: Double {
        if run.isReady { return 1 }
        guard !run.names.isEmpty else { return 0 }
        return (Double(run.names.count - run.pending.count) + (run.fraction ?? 0)) / Double(run.names.count)
    }
    /// Made again only when the art, the language or the percentage changes: cutting its pieces takes a while.
    var skin: LauncherSkin {
        let done = (prepared * 100).rounded(.down) / 100, key = "\(art.version) \(done) \(name)"
        if let last = lastSkin, last.0 == key { return last.1 }
        var s = game.skin(art, done)
        s.title = name
        lastSkin = (key, s)
        return s
    }
    @ObservationIgnored private var lastSkin: (String, LauncherSkin)?

    // MARK: Helper

    @discardableResult private func ask(_ arguments: [String], _ each: (HelperLine) -> Void = { _ in }) async -> HelperEnd {
        await HelperRun(helper: helper, arguments: arguments).finish(each)
    }
    /// Something long that the player can stop.
    private func work(_ arguments: [String]) async -> HelperEnd {
        let now = HelperRun(helper: helper, arguments: arguments)
        job = now
        progress = HelperProgress()
        defer { job = nil }
        return await now.finish { if $0.text("state") == "running" { progress.update($0) } }
    }
    func stopWork() { job?.cancel() }
    func quit() { stopWork(); steamDownload.cancel(); run.quit(); update.pause() }

    private func read(_ line: HelperLine) {
        guard line.text("result") == "settings" else { return }
        fullscreen = line.flag("fullscreen"); surround = line.flag("surround"); share = line.flag("share"); shareAsked = line.flag("share_asked")
        keepsLog = line.flag("log"); root = line.text("root"); state = line.text("state_dir"); setupDone = line.flag("setup")
        language = line.text("language"); languageChoice = line.text("language_choice")
        sendsReports = line.flag("reports"); lastReport = line.text("last_report")
        updateChannel = line.text("update_channel") == "beta" ? "beta" : "stable"
        updatesEnabled = line.flag("updates_enabled")
    }
    private func set(_ key: String, _ value: String) async { await ask(["set", key, value], read) }

    func setFullscreen(_ on: Bool) { fullscreen = on; Task { await set("fullscreen", on ? "1" : "0") } }
    func setSurround(_ on: Bool) { surround = on; Task { await set("surround", on ? "1" : "0") } }
    func setShare(_ on: Bool) { share = on; shareAsked = true; Task { await set("share", on ? "1" : "0") }; if step == .share { step = .done } }
    func setReports(_ on: Bool) { sendsReports = on; Task { await set("reports", on ? "1" : "0") } }
    func setLog(_ on: Bool) { keepsLog = on; if !on { report = nil }; Task { await set("log", on ? "1" : "0") } }
    func setUpdateChannel(_ channel: String) {
        let value = channel == "beta" ? "beta" : "stable"
        updateChannel = value
        Task { await set("update_channel", value); await update.look(reset: true) }
    }
    func setLanguage(_ code: String) {
        languageChoice = code
        Task { await set("language", code); await loadTexts(); await loadArt() }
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
        NSApp.mainMenu = makeMenu()  // it speaks the same language
    }

    /// The pictures come from our copy or, before there is one, from the first one found.
    private func loadArt() async {
        let half = ours?.unfinished == true ? ours?.origin : nil  // half a copy may not have them yet
        guard let from = half ?? ours?.root ?? original?.root ?? found.first?.root else { return }
        var pictures: [String: NSImage] = [:]
        artRequest += 1
        let request = artRequest
        await ask(["art", from, language]) { line in
            if line.text("result") == "font", let data = Data(base64Encoded: line.text("data")) { art.add(font: line.text("name"), data) }
            if let data = Data(base64Encoded: line.text("png")), let image = NSImage(data: data) { pictures[line.text("name")] = image }
        }
        if request == artRequest, !pictures.isEmpty { art.set(pictures) }  // an older answer never wins
    }
    @ObservationIgnored private var artRequest = 0

    /// Pictures of every screen need a copy to show, even when none is installed.
    func loadForShots() async {
        updatesEnabled = true
        await scan()
        original = found.first { $0.source == "steam" } ?? found.first ?? ours
        if original != nil { prepareWhere(); if ours == nil { ours = original } }
        if chosenDisk.isEmpty { chosenDisk = disks.first?.id ?? "" }
        await loadArt()
    }

    // MARK: Opening

    func open() async {
        await ask(["settings"], read)
        await loadTexts()
        await refresh()
        sweepUnpacked()
        if !root.isEmpty || setupDone { await run.look() }
        Task { await update.look() }
        sendReports()
        if setupDone {
            page = .launcher                      // also when its disk or its folder is not there
        } else if let ours, ours.playable {
            // Copied, but closed before the end. What was being prepared goes straight to where it was.
            step = run.phase == .paused || run.isWorking || game.mods == nil ? .prepare : .mods
            page = .wizard
        } else if ours?.unfinished == true {
            step = .interrupted; page = .wizard
        } else {
            page = .wizard
            Task { await scan(); await loadArt() }  // the logo is the copy's own, as soon as there is one
            return
        }
        Task { await loadArt() }
    }
    /// Without a window: what a new version has to manage before it takes the place of this one.
    func opens() async -> Bool {
        await ask(["settings"], read)
        await loadTexts()
        await run.look()
        return !texts.isEmpty && !state.isEmpty && !run.names.isEmpty
    }

    /// Looks at our copy again.
    func refresh() async {
        guard !root.isEmpty else { ours = nil; if stage != .playing { stage = .ready }; return }
        let parts = root.split(separator: "/")
        if parts.count > 2, parts[0] == "Volumes", !FileManager.default.fileExists(atPath: "/Volumes/\(parts[1])") { ours = nil; stage = .offline; return }
        var copy: GameCopy?
        await ask(["check", root]) { line in
            if line.text("result") == "copy", line.text("state") != "not_the_game" { copy = GameCopy(line) }
        }
        ours = copy
        if stage != .playing, stage != .crashed || copy == nil { stage = copy == nil ? .gone : needsSteam ? .steamClosed : .ready }
    }
    /// The window came back: a store may have updated the game, a disk may be there again.
    func cameBack() async {
        guard page == .launcher, stage != .playing, !run.isWorking else { return }
        await ask(["settings"], read)
        await refresh()
        await run.look()
        Task { await update.look() }
    }
    private var usesSteam: Bool { ours?.source == "steam" || (ours == nil && game.steamApp > 0) }
    private var needsSteam: Bool { ours?.source == "steam" && ours?.inPlace == true && NSRunningApplication.runningApplications(withBundleIdentifier: "com.valvesoftware.steam").isEmpty }
    var diskName: String { root.split(separator: "/").dropFirst().first.map(String.init) ?? "" }

    func scan() async {
        var copies: [GameCopy] = []
        await ask(["scan"]) { line in
            switch line.text("result") {
            case "copy": let c = GameCopy(line); if !c.installed && !c.unfinished { copies.append(c) }
            case "steam": steamHasLibrary = line.flag("has_library"); steamHasGame = line.flag("downloaded")
            default: break
            }
        }
        found = copies.filter { $0.source == "steam" } + copies.filter { $0.source != "steam" }  // the first one is the one offered
    }

    // MARK: Which copy

    func search() {
        step = .searching
        Task { await scan(); step = found.isEmpty ? .noneFound : .source; if art.isEmpty { await loadArt() } }
    }

    func chooseSteam() {
        if let steam = found.first(where: { $0.source == "steam" }) { return choose(steam) }
        if NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.valvesoftware.steam") == nil { step = .steamMissing; return }
        step = steamHasLibrary ? .gameMissing : .steamSignIn
        if step == .steamSignIn { wait { [self] in await scan(); return steamHasLibrary } then: { [self] in chooseSteam() } }
    }
    func getSteam() {
        NSWorkspace.shared.open(URL(string: "https://store.steampowered.com/about/")!)
        step = .steamWaiting
        wait { NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.valvesoftware.steam") != nil } then: { [self] in chooseSteam() }
    }
    func installWithSteam() {
        NSWorkspace.shared.open(URL(string: "steam://install/\(game.steamApp)")!)
        step = .steamDownloading
        wait { [self] in await scan(); return steamHasGame } then: { [self] in chooseSteam() }
    }

    // MARK: Steam without Steam's client

    /// Only a game with a Steam app can be downloaded this way.
    var canDownloadFromSteam: Bool { game.steamApp > 0 }
    /// Updates over the copy already in Steam's folder: the tool downloads only the files that changed.
    func updateSteamGame() {
        if let root = original?.root, !root.isEmpty { steamFolder = root }
        askSteamAccount()
    }
    func askSteamAccount() { steamCode = ""; steamDownload.reset(); step = .steamAccount }
    func startSteamDownload() {
        let user = steamUser.trimmingCharacters(in: .whitespaces), password = steamPassword
        guard canDownloadFromSteam, !user.isEmpty, !password.isEmpty else { return }
        steamPassword = ""  // the tool has it from here on; nothing keeps it
        steamCode = ""
        try? FileManager.default.createDirectory(atPath: steamFolder, withIntermediateDirectories: true)
        step = .steamNative
        steamDownload.start(SteamDownloadCommand(appId: game.steamApp, directory: steamFolder, username: user, password: password, name: game.editions[.steam] ?? game.title))
    }
    func sendSteamCode() { steamDownload.send(code: steamCode); steamCode = "" }
    func cancelSteamDownload() { steamDownload.cancel(); steamPassword = ""; steamCode = ""; step = found.isEmpty ? .noneFound : .source }
    func pickSteamFolder() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true; panel.canChooseFiles = false; panel.canCreateDirectories = true
        guard panel.runModal() == .OK, FileManager.default.isWritableFile(atPath: panel.url?.path ?? "") else { return }
        steamFolder = panel.url!.appending(path: "\(game.folder) GameFiles").path
    }
    /// What was downloaded is checked like any copy; from there it is the normal road (found, copy, prepare).
    private func adoptDownload(_ folder: String) {
        Task {
            var copy: GameCopy?
            await ask(["check", folder]) { line in if line.text("result") == "copy" { copy = GameCopy(line) } }
            guard let copy else { steamDownload.reset(); step = .notTheGame; return }
            // `folder` is the player's own Steam game directory: it is never `unpacked`, so it is never deleted.
            choose(copy)
            if step == .found { if art.isEmpty { await loadArt() } } else { forgetUnpacked() }
        }
    }

    /// Asks every three seconds until it is so, while the same step is on screen.
    private func wait(until ready: @escaping @MainActor () async -> Bool, then: @escaping @MainActor () -> Void) {
        waiting?.cancel()
        let here = step
        waiting = Task {
            while !Task.isCancelled {
                try? await Task.sleep(for: .seconds(3))
                guard step == here, !Task.isCancelled else { return }
                if await ready() { return step == here ? then() : () }
            }
        }
    }

    /// A copy that is not whole, or of a version we do not know, says so before anything is copied.
    func choose(_ copy: GameCopy) {
        original = copy
        guard copy.state == "ok" else { return step = Self.problem(copy.state) }
        step = .found
        if copy.inPlace { asksWhere = false } else { prepareWhere() }
    }
    private static func problem(_ state: String?) -> WizardStep {
        switch state {
        case "incomplete": .incomplete
        case "updating": .steamDownloading
        case "not_for_players": .modifiedFile
        case "too_old", "too_new", "unsupported", "ea_unsupported", "disc_unsupported": .wrongVersion
        default: .notTheGame
        }
    }

    /// A store's copy is played from the store's folder: nothing to copy.
    func useInPlace() {
        guard let original, original.inPlace else { return }
        Task {
            await set("root", original.root)
            ours = original                   // just checked: reading the disk again would only make the player wait
            afterCopy()
            await loadArt()
        }
    }
    private func afterCopy() { if game.mods != nil { step = .mods } else { prepare() } }
    /// The copy chosen, or the installed one, stays where its store put it. Before choosing, the one offered counts.
    var inPlace: Bool { game.onlyInPlace || (original ?? ours ?? (step == .source ? found.first : nil))?.inPlace == true }

    /// A folder or a .zip the player picked.
    func pick() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.allowedContentTypes = game.onlyInPlace ? [.folder] : [.folder, .zip]
        guard panel.runModal() == .OK, let url = panel.url else { return }
        step = .checking
        Task {
            var folder = url.path
            guard FileManager.default.isReadableFile(atPath: folder) else { step = .noAccess; return }
            if url.pathExtension.lowercased() == "zip" {
                forgetUnpacked()
                guard let place = unpackFolder(for: url) else { error = "no_space"; step = .badZip; return }
                switch await work(["unpack", url.path, place]) {
                case .done: unpacked = place; folder = place
                case .cancelled: step = .source; return
                case .failed(let code, _): error = code; step = .badZip; return
                }
            }
            var copy: GameCopy?
            await ask(["check", folder]) { line in if line.text("result") == "copy" { copy = GameCopy(line) } }
            if let copy { choose(copy) } else { step = .notTheGame }
            if step == .found { if art.isEmpty { await loadArt() } } else { forgetUnpacked() }
        }
    }

    /// On the disk the game will most likely go to (the same choice as prepareWhere), so the copy is only a move.
    private func unpackFolder(for zip: URL) -> String? {
        let size = (try? zip.resourceValues(forKeys: [.fileSizeKey]).fileSize).map(Int64.init) ?? 0
        let room = Disk.all.filter { $0.free > size * 2 }
        let own = room.first { $0.id == "/" && $0.free > size * 2 + game.roomToPrepare + 20_000_000_000 }
        guard let disk = own ?? room.max(by: { $0.free < $1.free }) else { return nil }
        return Self.unpackBase(disk.id) + "/.\(game.prefix)-unpacked-" + UUID().uuidString
    }
    private static func unpackBase(_ disk: String) -> String { disk == "/" ? NSHomeDirectory() + "/Library/Caches/MackyGames" : disk }
    /// The disk a path is on: the longest mount point that holds it.
    private func disk(of path: String) -> String? {
        disks.map(\.id).filter { $0 == "/" || path == $0 || path.hasPrefix($0 + "/") }.max { $0.count < $1.count }
    }
    /// Leftovers of a .zip from a launcher that was closed or failed, except the one a half copy still reads from.
    private func sweepUnpacked() {
        let keep = ours?.unfinished == true ? ours?.origin : nil, prefix = ".\(game.prefix)-unpacked-"
        let volumes = ((try? FileManager.default.contentsOfDirectory(atPath: "/Volumes")) ?? []).map { "/Volumes/" + $0 }
        let bases = [Self.unpackBase("/")] + volumes
        Task.detached(priority: .background) {
            let files = FileManager.default
            for base in bases {
                for name in (try? files.contentsOfDirectory(atPath: base)) ?? [] where name.hasPrefix(prefix) {
                    let path = base + "/" + name
                    if let keep, keep == path || keep.hasPrefix(path + "/") { continue }
                    try? files.removeItem(atPath: path)
                }
            }
        }
    }
    private func forgetUnpacked() {
        if let unpacked { try? FileManager.default.removeItem(atPath: unpacked) }
        unpacked = nil
    }

    // MARK: Where

    /// The copy plus what preparing it takes.
    var needed: Int64 { (original?.bytes ?? 0) + game.roomToPrepare }
    /// What came out of a .zip on this disk is moved, not copied: its bytes are already taken.
    func needed(on d: Disk) -> Int64 { unpacked.flatMap(disk(of:)) == d.id ? game.roomToPrepare : needed }
    func fits(_ d: Disk) -> Bool { d.free > needed(on: d) }

    func prepareWhere() {
        disks = Disk.all
        ownFolder = nil
        let room = disks.filter(fits)
        asksWhere = room.count != 1
        // This Mac's own disk if the game leaves it room to breathe; if not, the one with the most space.
        if let own = room.first(where: { $0.id == "/" }), own.free > needed(on: own) + 20_000_000_000 { chosenDisk = own.id }
        else { chosenDisk = room.max { $0.free < $1.free }?.id ?? "" }
    }
    var destination: String? { ownFolder ?? place?.folder }
    /// Where the game goes on this disk: the same place for every MackyGames game.
    var place: GamePlace? { ownFolder == nil ? disks.first { $0.id == chosenDisk }.map { GamePlace(disk: $0.id, game: game.folder) } : nil }
    func goToPlace() { asksWhere = true; step = chosenDisk.isEmpty ? .noRoom : .place }
    func searchDisks() { prepareWhere(); goToPlace() }

    func pickFolder() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true; panel.canChooseFiles = false; panel.canCreateDirectories = true
        guard panel.runModal() == .OK, let url = panel.url else { return }
        guard FileManager.default.isWritableFile(atPath: url.path) else { step = .badFolder; return }
        ownFolder = url.appending(path: game.folder).path
        step = .place
    }

    // MARK: Copy

    func copy() {
        guard let original, let destination else { return }
        step = .copying
        Task {
            root = destination
            place?.prepare()
            // What came out of a .zip is not needed afterwards: on the same disk it is moved, not written twice.
            let end = await work(["copy", original.root, destination, original.source] + (unpacked != nil ? ["--move"] : []))
            asksToCancel = false
            switch end {
            case .done:
                forgetUnpacked()
                await refresh()
                afterCopy()
                await loadArt()
            case .cancelled:
                if erasesAfterStop { await erase(); step = asksWhere ? .place : .found } else { step = .interrupted }
            case .failed(let code, _):
                error = code
                step = code == "no_space" ? .noRoom : code == "not_writable" ? .badFolder : .stopped
            }
            erasesAfterStop = false
        }
    }
    private var erasesAfterStop = false

    func resume() {
        guard let ours, original == nil else { return copy() }
        // The launcher was closed: the original is the one the copy was started from.
        Task {
            await ask(["check", ours.origin]) { line in if line.text("result") == "copy", line.text("state") == "ok" { original = GameCopy(line) } }
            original?.source = ours.source
            guard original != nil else { error = "source_missing"; step = .stopped; return }
            ownFolder = ours.root
            copy()
        }
    }
    func cancelCopy() {
        if job != nil { erasesAfterStop = true; stopWork() } else { Task { asksToCancel = false; await erase(); original = nil; forgetUnpacked(); search() } }
    }
    /// false: some of it is still there, and we still know where.
    @discardableResult private func erase() async -> Bool {
        guard !root.isEmpty else { return true }
        guard ours?.inPlace != true else { return false }  // the store's folder is not ours to delete
        if case .failed(let code, _) = await ask(["remove", root]), code != "dest_missing" { return false }
        await set("root", "")
        ours = nil
        return true
    }

    // MARK: Prepare and play

    /// The last step of the first run: it starts by itself, and what is already done is not done again.
    func prepare() {
        step = .prepare
        Task {
            await run.look()
            if run.isReady { await finishSetup(slower: false) } else { run.start() }
        }
    }
    /// The preparation ended, stopped or began another part.
    private func prepared(_ run: PrepareRun) {
        AccessibilityNotification.Announcement(run.failure(text) ?? run.explanation(text)).post()
        if case .failed(let code, let detail) = run.phase {
            failures += 1; section = .home
            if !Self.playersTurn.contains(code) { tellFailure(["step", run.current.isEmpty ? "prepare" : run.current, code, "", detail]) }
        }
        guard run.isReady else { return }
        failures = 0
        NSApp.requestUserAttention(.informationalRequest)
        if page == .wizard, step == .prepare { Task { await finishSetup(slower: false) } }
        else { Task { await refresh() } }
    }
    func finishSetup(slower: Bool) async {
        withoutTools = slower
        await set("setup", "1")
        step = !game.settings.contains(.share) || shareAsked ? .done : .share
    }

    /// `slower`: without waiting for the preparation.
    func play(slower: Bool = false) {
        guard process == nil, stage != .playing, uninstalling != .running else { return }
        page = .launcher; section = .home
        Task {
            stage = .ready
            await refresh()
            if stage == .steamClosed, NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.valvesoftware.steam") != nil {
                stage = .playing
                PrepareRun.openSteam()
                let deadline = ContinuousClock.now + .seconds(45)
                while needsSteam, ContinuousClock.now < deadline {
                    try? await Task.sleep(for: .seconds(1))
                }
                guard !needsSteam else { stage = .steamClosed; return }
                try? await Task.sleep(for: .seconds(2))
                stage = .ready
                await refresh()
            }
            guard stage == .ready else { return }
            start(slower: slower || withoutTools)
        }
    }

    private func start(slower: Bool) {
        let now = Process()
        now.executableURL = helper
        now.arguments = slower ? ["play", "slower"] : ["play"]
        var output = FileHandle.nullDevice
        if keepsLog {
            try? FileManager.default.createDirectory(at: game.log.deletingLastPathComponent(), withIntermediateDirectories: true)
            FileManager.default.createFile(atPath: game.log.path, contents: nil, attributes: [.posixPermissions: 0o600])
            output = (try? FileHandle(forWritingTo: game.log)) ?? output
        }
        now.standardOutput = output; now.standardError = output
        now.environment = ProcessInfo.processInfo.environment.merging(window?.environment ?? [:]) { $1 }
        now.terminationHandler = { _ in Task { @MainActor [self] in await self.ended() } }
        do { try now.run() } catch { stage = .crashed; tellFailure(["crash", "play", "cannot_start"]); return }
        process = now
        stage = .playing
        window?.follow(now)  // the helper becomes the game, so it keeps this process
        NSApp.setActivationPolicy(.accessory)  // one icon in the Dock: the game's
    }
    private func ended() async {
        // 75, 76: the helper did not start the game (macky/launcher_helper.hpp, PlayRefused). After that, it is the game's own end.
        let signal = process?.terminationReason == .uncaughtSignal, status = process?.terminationStatus ?? 0
        process = nil
        stage = !signal && [0, 75, 76].contains(status) ? .ready : .crashed
        if stage == .crashed { tellFailure(["crash", "play", "\(signal ? "signal" : "exit")_\(status)", keepsLog ? game.log.path : ""]) }
        window?.stop()
        NSApp.setActivationPolicy(.regular)
        NSApp.windows.first { $0.contentView is NSHostingView<GameRoot> }?.makeKeyAndOrderFront(nil)
        NSApp.activate()
        await ask(["settings"], read)
        await refresh()
        await run.look()
    }

    // MARK: Our copy

    var savesFolder: String { game.saves(state) }
    func openFolder(_ path: String) { NSWorkspace.shared.open(URL(filePath: path)) }
    func openMods() {
        guard let mods = game.mods else { return }
        try? FileManager.default.createDirectory(atPath: mods, withIntermediateDirectories: true)
        openFolder(mods)
    }
    /// What went wrong while preparing is in its own folder; the game's log is of the last time it was played.
    func openLog() { openFolder(state + "/prepare") }
    func locate() {
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true; panel.canChooseFiles = false
        guard panel.runModal() == .OK, let url = panel.url else { return }
        Task {
            var ok = false
            await ask(["check", url.path]) { line in ok = ok || GameCopy(line).playable }
            if ok { await set("root", url.path); await refresh(); await run.look(); await loadArt() }
        }
    }
    enum Uninstall { case idle, running, failed }
    private(set) var uninstalling = Uninstall.idle
    func uninstall() {
        // The store removes what the store installed, and it asks the player first.
        if ours?.inPlace == true { NSWorkspace.shared.open(URL(string: "steam://uninstall/\(game.steamApp)")!); return }
        uninstalling = .running
        Task {
            guard await erase() else { uninstalling = .failed; return }
            uninstalling = .idle
            await set("setup", "0")
            original = nil
            page = .wizard
            search()
        }
    }
    func reinstall() { Task { await set("setup", "0"); await set("root", ""); ours = nil; original = nil; page = .wizard; search() } }

    // MARK: Report

    /// What the player has to solve, not us: nothing failed.
    static let playersTurn: Set<String> = ["tools_missing", "converter_missing", "converter_offline", "steam_client_offline", "store_closed", "no_space"]
    /// Only with "Send failure reports" on, and the helper checks it again (macky/reports.hpp).
    private func tellFailure(_ what: [String]) {
        guard game.settings.contains(.reports), sendsReports else { return }
        Task { await ask(["failure"] + what) { if $0.text("result") == "reports" { lastReport = $0.text("last_report") } } }
    }
    /// What could not be sent the last time.
    private func sendReports() {
        guard game.settings.contains(.reports), sendsReports else { return }
        Task { await ask(["send_reports"]) { if $0.text("result") == "reports" { lastReport = $0.text("last_report") } } }
    }

    func makeReport() {
        Task {
            let desktop = FileManager.default.urls(for: .desktopDirectory, in: .userDomainMask)[0]
            let day = Date.now.formatted(.iso8601.year().month().day())
            let zip = desktop.appending(path: "\(game.folder) - \(t("report_file")) \(day) \(Int(Date.now.timeIntervalSince1970) % 86400).zip")
            let end = await ask(["report", game.log.path, zip.path])
            report = end == .done ? zip : nil
            reportFailed = end != .done
        }
    }

    /// The standard menu, so Cmd+Q, Cmd+W and Cmd+H work.
    private func makeMenu() -> NSMenu {
        let bar = NSMenu(), app = NSMenu(), window = NSMenu(title: t("window"))
        app.addItem(withTitle: t("menu_hide", name), action: #selector(NSApplication.hide(_:)), keyEquivalent: "h")
        app.addItem(.separator())
        app.addItem(withTitle: t("menu_quit", name), action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        window.addItem(withTitle: t("menu_minimize"), action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        window.addItem(withTitle: t("menu_close"), action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        for menu in [app, window] { let item = NSMenuItem(); item.submenu = menu; bar.addItem(item) }
        return bar
    }
}
