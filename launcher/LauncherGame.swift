// A whole launcher: the first run (LauncherWizard), the launcher after it (LauncherHome), the preparation and playing,
// all in one window. All of it is macky-core's. A game says who it is, which copies it takes, which settings it reads
// and how it looks (GameLauncher), and calls `run()`; everything it knows comes from its helper (docs/launcher.md).
//   <launcher>                 opens it
//   <launcher> --opens         0 if it can open; no window
//   <launcher> --shots <dir>   writes one picture per screen and state, and quits (design checks)
import DiskArbitration
import SwiftUI

/// Where a player's copy can come from. The screens of each one are the same in every game.
enum GameSource: String, CaseIterable {
    case steam, xbox, ea, pc, discs, appStore
    var symbol: String {
        switch self {
        case .steam: "gamecontroller.fill"
        case .xbox: "xbox.logo"
        case .ea: "doc.zipper"
        case .pc: "folder.fill"
        case .discs: "opticaldisc.fill"
        case .appStore: "apple.logo"
        }
    }
}

/// A setting that not every game reads. Language, failure log and legal notice are in all of them.
enum GameSetting { case fullscreen, surround, share, reports }

/// An expansion or another product inside the copy. `group`: the text of its heading.
struct GamePack: Identifiable {
    let id: String, name: String, group: String
}

extension EnvironmentValues {
    /// Around `picture`: something is advancing now, so it may move. Paused, done or in a capture, it stays still.
    @Entry var isWorking = false
}

/// How the player should read a picture that explains a state.
enum PictureMood { case looking, asking, waiting, missing }

@MainActor struct GameLauncher {
    var title: String                       // never translated here; a game with a name per language gives the text "name"
    var prefix: String                      // of its own texts: "<prefix>.launcher.<key>" wins over "macky.launcher.<key>"
    var helper: String                      // in Contents/Helpers
    var folder: String                      // its name in the player's disks and in the report: "The Sims 2"
    var appearance: NSAppearance.Name = .darkAqua
    // Copies
    var sources: [(source: GameSource, ready: Bool)]   // in order; the ones that are not ready are shown as "coming soon"
    var editions: [GameSource: String] = [:]           // the product's name in each store
    var steamApp = 0
    var steamGigabytes = 0
    var steamInstallDir: String? = nil                 // its folder in steamapps/common; nil: taken from the Steam edition's name
    var roomToPrepare: Int64 = 3_000_000_000           // over the size of a copy we install
    var packs: [GamePack] = []
    var packsAtHome = false                 // a few of them: home shows them, in place of a picture and of their own section
    // What it can do
    var settings: Set<GameSetting> = []
    var languageIsTheGames = false          // the language chosen here is also the game's
    var playsUnprepared = false             // slower, but it plays
    var mods: String?                       // the player's folder for them; nil: the launcher does not speak of mods
    var saves: (_ state: String) -> String  // folder with the saved games
    var legal: [String] = ["legal_trademarks"]
    // Its look, with the pictures of the player's copy
    var skin: (_ art: GameArt, _ done: Double) -> LauncherSkin
    /// The game itself. `done` < 1: still being copied or prepared.
    var picture: (_ art: GameArt, _ skin: LauncherSkin, _ done: Double) -> AnyView
    var thinking: (_ art: GameArt, _ skin: LauncherSkin, _ mood: PictureMood, _ symbol: String) -> AnyView = { _, skin, _, symbol in
        AnyView(SymbolPicture(skin: skin, picture: nil, symbol: symbol))
    }
    var packIcon: (_ art: GameArt, _ pack: GamePack, _ side: CGFloat) -> AnyView = { _, _, _ in AnyView(EmptyView()) }

    /// Folder name inside `steamapps/common`: the explicit one, else the Steam edition's name, else the game's title.
    var resolvedSteamInstallDir: String {
        steamInstallDir ?? SteamLibraryLocator.installDirectory(named: editions[.steam] ?? title)
    }

    var log: URL { URL(filePath: NSHomeDirectory()).appending(path: "Library/Logs/MackyGames/\(folder).log") }
    func offers(_ source: GameSource) -> Bool { sources.contains { $0.source == source && $0.ready } }
    /// Every copy it takes is played from its store's folder: nothing is copied, and there is nowhere to choose.
    var onlyInPlace: Bool { !sources.contains { $0.ready && $0.source != .steam && $0.source != .xbox } }
}

/// What the helper read from the player's copy: pictures and the game's own fonts. In memory only.
@MainActor @Observable final class GameArt {
    private var pictures: [String: NSImage] = [:]
    private var fonts: [String: CTFontDescriptor] = [:]
    private(set) var version = 0                         // changes with the pictures
    @ObservationIgnored private var faded: [String: NSImage] = [:]

    var isEmpty: Bool { pictures.isEmpty }
    subscript(_ name: String) -> NSImage? { pictures[name] }
    func set(_ new: [String: NSImage]) { pictures = new; faded = [:]; version += 1 }

    func add(font name: String, _ data: Data) { if let face = CTFontManagerCreateFontDescriptorFromData(data as CFData) { fonts[name] = face } }
    /// One of the game's own fonts, or nil without a copy.
    func font(_ name: String, _ size: CGFloat) -> Font? { fonts[name].map { Font(CTFontCreateWithFontDescriptor($0, size, nil)) } }

    /// The same picture with less color (0 = gray). Done once on the picture, not on every frame.
    func callAsFunction(_ name: String, saturation: Double) -> NSImage? {
        guard saturation < 1 else { return self[name] }
        let key = "\(name) \(saturation)"
        if let ready = faded[key] { return ready }
        guard let picture = self[name], let data = picture.tiffRepresentation, let input = CIImage(data: data) else { return nil }
        let output = input.applyingFilter("CIColorControls", parameters: [kCIInputSaturationKey: saturation])
        guard let image = CIContext().createCGImage(output, from: input.extent) else { return nil }
        let result = NSImage(cgImage: image, size: picture.size)
        faded[key] = result
        return result
    }
}

struct GameRoot: View {
    let model: GameModel
    var body: some View {
        let skin = model.skin
        Group {
            switch model.page {
            case .loading: Opening(skin: skin, text: model.texts.isEmpty ? "" : model.t("checking_title"))
            case .wizard: LauncherWizard(model: model, skin: skin)
            case .launcher: LauncherHome(model: model, skin: skin)
            }
        }
        .buttonStyle(PanelButtonStyle(skin: skin))
        .toggleStyle(PanelToggleStyle(skin: skin))
        .progressViewStyle(PanelProgressStyle(skin: skin))
        .tracking(skin.tracking)
        .frame(width: 860, height: 600)
        .environment(\.locale, Locale(identifier: model.language))
        .onReceive(NotificationCenter.default.publisher(for: NSApplication.didBecomeActiveNotification)) { _ in Task { await model.cameBack() } }
    }
}

private struct Opening: View {
    let skin: LauncherSkin, text: String
    var body: some View {
        VStack(spacing: 20) {
            Logo(skin: skin, textSize: 60).frame(width: 330, height: 150)
            if !text.isEmpty {
                Text(text).font(skin.text(15))
                ProgressView().frame(width: 260).accessibilityLabel(text)
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background { PanelBody(skin: skin, glows: true, glowAt: .init(x: 0.5, y: 0.4), glowSize: 300) }
        .padding(.top, 34)
        .padding([.horizontal, .bottom], 12)
        .background { Backdrop(skin: skin) }
        .foregroundStyle(skin.ink)
    }
}

@MainActor private final class LauncherDelegate: NSObject, NSApplicationDelegate {
    let model: GameModel
    init(_ model: GameModel) { self.model = model }
    func applicationDidFinishLaunching(_ notification: Notification) {
        let window = makeWindow(model)
        model.window = GameWindow(over: window)
        let show = { @MainActor in window.makeKeyAndOrderFront(nil); NSApp.activate() }
        // Usually it opens on its first screen. When the copy takes longer to answer (macOS asks for permission to read
        // an external disk, or the disk is waking up) the window says what it is doing.
        let waiting = Task { try await Task.sleep(for: .seconds(0.7)); show() }
        Task {
            await model.open()
            waiting.cancel()
            if !window.isVisible { show() }
        }
    }
    /// Closing the window quits, but not while the game it started is open.
    func applicationShouldTerminateAfterLastWindowClosed(_ app: NSApplication) -> Bool { model.stage != .playing }
    /// What is being copied or prepared keeps what it finished, and the next time goes on from there.
    func applicationWillTerminate(_ notification: Notification) { model.quit() }
}

@MainActor private func makeWindow(_ model: GameModel) -> NSWindow {
    let w = NSWindow(contentRect: .init(x: 0, y: 0, width: 860, height: 600), styleMask: [.titled, .closable, .miniaturizable, .fullSizeContentView],
                     backing: .buffered, defer: false)
    w.title = model.name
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
            Task { await shots(model, to: arguments[i + 1]); exit(model.missing.isEmpty ? 0 : 1) }
            app.run()
        }
        if let i = arguments.firstIndex(of: "--disk-image"), i + 1 < arguments.count {  // LauncherDiskImage.swift
            app.setActivationPolicy(.prohibited)
            exit(drawDiskImage(skin(GameArt(), 1), to: arguments[i + 1]) ? 0 : 1)
        }
        // An update asks the new version this before it takes the place of the old one (macky/app_update.hpp).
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
        await model.loadForShots()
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
        model.page = .launcher
        await shot("now")
        model.page = .loading
        await shot("opening")
        model.page = .wizard
        for (n, step) in WizardStep.allCases.filter({ $0.isShown(in: self) }).enumerated() {
            model.step = step
            let name = String(format: "%02d-%@", n + 1, step.rawValue)
            guard step == .prepare else { await shot(name); continue }
            for (state, phase, done, fraction) in PrepareRun.examples where phase != .ready && phase != .needed {
                model.run.show(phase, done: done, fraction: fraction)
                await shot("\(name)-\(state)")
            }
            model.run.show(.failed(code: "converter_missing", detail: ""), done: 2, fraction: nil, getting: true)
            await shot("\(name)-converter-waiting")
        }
        model.page = .launcher
        for (state, phase, done, fraction) in PrepareRun.examples {
            model.run.show(phase, done: done, fraction: fraction)
            await shot("launcher-\(state)")
        }
        for stage in [GameModel.Stage.offline, .gone, .steamClosed, .crashed] { model.stage = stage; await shot("launcher-\(stage)") }
        model.stage = .ready
        for (name, phase) in AppUpdate.examples { model.update.show(phase); await shot("launcher-update-\(name)") }
        model.update.show(nil)
        for section in LauncherSection.allCases.dropFirst() where section != .content || (!packs.isEmpty && !packsAtHome) { model.section = section; await shot("launcher-\(section.rawValue)") }
        model.showsLegal = true  // the last section is Settings
        await shot("launcher-legal")
        for key in model.missing.sorted() { print("missing text: \(key)") }
    }
}

/// Real disks of this Mac with their real free space.
struct Disk: Identifiable {
    enum Kind { case card, internalDisk, external }
    let id: String, name: String, free: Int64, kind: Kind

    /// The connection says it is an SD card; "removable" does not, because USB sticks are removable too.
    private static func isCard(_ u: URL) -> Bool {
        guard let session = DASessionCreate(nil), let disk = DADiskCreateFromVolumePath(nil, session, u as CFURL),
              let about = DADiskCopyDescription(disk) as? [String: Any] else { return false }
        return about[kDADiskDescriptionDeviceProtocolKey as String] as? String == "Secure Digital"
    }
    static var all: [Disk] {
        let keys: [URLResourceKey] = [.volumeLocalizedNameKey, .volumeAvailableCapacityForImportantUsageKey, .volumeAvailableCapacityKey, .volumeIsInternalKey, .volumeIsReadOnlyKey]
        return (FileManager.default.mountedVolumeURLs(includingResourceValuesForKeys: keys, options: .skipHiddenVolumes) ?? []).compactMap { u in
            guard let v = try? u.resourceValues(forKeys: Set(keys)), v.volumeIsReadOnly != true || u.path == "/" else { return nil }
            let free = max(v.volumeAvailableCapacityForImportantUsage ?? 0, Int64(v.volumeAvailableCapacity ?? 0))
            return Disk(id: u.path, name: v.volumeLocalizedName ?? u.lastPathComponent, free: free, kind: isCard(u) ? .card : v.volumeIsInternal == true ? .internalDisk : .external)
        }
    }
}
