// The launcher after the first run: play, packs, the copy and the settings.
import SwiftUI

struct LauncherHome: View {
    @Bindable var model: GameModel
    let skin: LauncherSkin
    @State private var confirmsUninstall = false
    private var game: GameLauncher { model.game }
    private var installed: Set<String> { Set(model.ours?.packs ?? []) }
    private var away: Bool { [.offline, .gone].contains(model.stage) }
    private func t(_ key: String, _ values: Any...) -> String { model.text("macky.launcher." + key, values.map { "\($0)" }) }

    /// One button, always the next step: find the copy, prepare it, open its store, play.
    private var button: (label: String, action: MainAction, perform: () -> Void) {
        switch model.stage {
        case .playing: return (t("play"), .working(nil), {})  // seen until the game's window is ready
        case .offline, .gone: return (t("search_again"), .retry, { Task { await model.refresh() } })
        case .ready, .crashed, .steamClosed:
            if let next = model.run.button(model.text) { return next }
            if model.stage == .steamClosed, NSWorkspace.shared.urlForApplication(withBundleIdentifier: "com.valvesoftware.steam") == nil {
                return (t("open_steam"), .openStore, { PrepareRun.openSteam() })
            }
            return (t("play"), .play, { model.play() })
        }
    }
    private var labels: [LauncherSection: String] {
        var all: [LauncherSection: String] = [.home: t("home"), .copy: t("step_copy"), .settings: t("settings")]
        if !game.packs.isEmpty, !game.packsAtHome { all[.content] = t("packs") }
        return all
    }

    var body: some View {
        LauncherLayout(skin: skin, labels: labels, actionLabel: button.label,
                       version: t("version", Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? ""),
                       action: button.action, section: $model.section, perform: button.perform) {
            switch model.section {
            case .home: home
            case .content: content
            case .copy: yourCopy
            case .settings: if model.showsLegal { legal } else { settings }
            }
        }
        .modifier(PanelDialog(skin: skin, isShown: confirmsUninstall, title: t("uninstall_title"), message: t("uninstall_message"),
                              keep: PanelAction(t("cancel")) { confirmsUninstall = false },
                              destroy: PanelAction(t("uninstall")) { confirmsUninstall = false; model.uninstall() }))
        .task(id: model.stage) {  // Steam opened, or the disk is back: nothing to press
            while [.offline, .steamClosed].contains(model.stage), (try? await Task.sleep(for: .seconds(3))) != nil { await model.refresh() }
        }
    }

    private var steps: some View { PrepareSteps(skin: skin, run: model.run, text: model.text, openLog: { model.openLog() }) }

    /// Something broke, not a thing the player can fix by themself.
    private var hasFailed: Bool {
        if case .failed(let code, _) = model.run.phase { return !["no_space", "copy_missing", "tools_missing", "store_closed", "converter_missing", "converter_offline"].contains(code) }
        return false
    }

    // MARK: Home

    @ViewBuilder private var home: some View {
        switch model.stage {
        case .offline: status(t("offline_title", model.diskName), t("offline_text"), .asking, "externaldrive.badge.xmark")
        case .gone:
            status(t("gone_title"), t("gone_text"), .missing, "folder.badge.questionmark",
                   [PanelAction(t("pick_folder")) { model.locate() }, PanelAction(t("install_again")) { model.reinstall() }])
        case .crashed:
            // The way to the option, never a window that asks (ux/dark-patterns#nagging). "…": it does not send anything yet.
            let reports = game.settings.contains(.reports)
            status(t("crashed_title"), t(reports && model.sendsReports ? "crashed_reported" : "crashed_text"), .missing, "exclamationmark.triangle.fill",
                   (reports && !model.sendsReports ? [PanelAction(t("reports_row") + "…") { model.section = .settings }] : [])
                   + (model.keepsLog ? [PanelAction(t("make_report")) { model.section = .settings; model.makeReport() }] : []))
        case _ where !model.run.isReady && model.stage != .playing:
            PanelPage(skin: skin, title: t("step_prepare"), subtitle: t("needed")) {
                update
                steps
                game.picture(model.art, skin, model.prepared).environment(\.isWorking, model.run.isWorking)
                let more = (hasFailed ? [PanelAction(t("make_report")) { model.makeReport() }] : [])
                    + (game.playsUnprepared && !model.run.isWorking ? [PanelAction(t("play_slower")) { model.play(slower: true) }] : [])
                if !more.isEmpty { actions(more) }
            }
        case .steamClosed: status(t("steam_sign_in_title"), t("steam_sign_in_text"), .waiting, "person.crop.circle.badge.questionmark")
        case .ready, .playing:
            PanelPage(skin: skin, title: model.name, subtitle: game.packsAtHome ? PackTablets.summary(model, model.ours) : game.packs.isEmpty ? t("all_ready") : installed.isEmpty ? t("only_base") : t("pack_count", installed.count)) {
                update
                if game.packsAtHome { PackTablets(model: model, skin: skin, copy: model.ours) } else {
                    game.picture(model.art, skin, 1)
                    if !installed.isEmpty { summary }
                }
            }
            .task {  // the store takes a moment to answer after it opens
                while game.packsAtHome, model.ours?.packsUnknown == true, (try? await Task.sleep(for: .seconds(3))) != nil { await model.refresh() }
            }
        }
    }
    @ViewBuilder private var update: some View {
        if model.update.version != nil {
            PanelCard(skin: skin) { UpdateRow(skin: skin, update: model.update, text: model.text, blocked: model.run.isWorking || model.stage == .playing) }
        }
    }

    /// Why the game cannot start now. What fixes it is the round button; other ways out go under the picture.
    private func status(_ title: String, _ detail: String, _ mood: PictureMood, _ symbol: String, _ others: [PanelAction] = []) -> some View {
        PanelPage(skin: skin, title: title, subtitle: detail) {
            update
            game.thinking(model.art, skin, mood, symbol)
            if !others.isEmpty { actions(others) }
        }
    }
    private func actions(_ all: [PanelAction]) -> some View {
        HStack(spacing: 9) {
            Spacer()
            ForEach(all.indices, id: \.self) { i in Button(all[i].label, action: all[i].perform) }
        }
    }

    private var summary: some View {
        Button { model.section = .content } label: {
            HStack(spacing: 6) {
                ForEach(game.packs.filter { installed.contains($0.id) }) { game.packIcon(model.art, $0, 28) }
                Spacer(minLength: 0)
            }
            .frame(height: 34).contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        .accessibilityElement(children: .ignore).accessibilityAddTraits(.isButton)
        .accessibilityLabel(t("see_packs", installed.count))
    }

    // MARK: Packs

    private var content: some View {
        PanelPage(skin: skin, title: t("packs"), subtitle: installed.isEmpty ? t("only_base") : t("packs_of", installed.count, game.packs.count)) {
            HStack(alignment: .top, spacing: 12) {
                ForEach(model.packGroups, id: \.self) { group in column(t(group), game.packs.filter { $0.group == group }) }
            }
        }
    }
    private func column(_ title: String, _ packs: [GamePack]) -> some View {
        PanelCard(skin: skin, isList: true) {
            Text(title).font(skin.heading(14)).padding(.bottom, 6).accessibilityAddTraits(.isHeader)
            ForEach(packs) { p in
                let on = installed.contains(p.id)
                HStack(spacing: 10) {
                    game.packIcon(model.art, p, 32).frame(width: 40).saturation(on ? 1 : 0).opacity(on ? 1 : 0.45)
                    VStack(alignment: .leading, spacing: 1) {
                        Text(p.name).font(skin.heading(13))
                        if !on { Text(t("not_in_copy")).font(skin.text(12)) }
                    }
                    Spacer(minLength: 0)
                    if on { PanelCheck(skin: skin) }
                }
                .frame(height: 48)
                .accessibilityElement(children: .ignore)
                .accessibilityLabel(on ? t("pack_included", p.name) : "\(p.name), \(t("not_in_copy"))")
            }
        }
    }

    // MARK: Your copy

    /// The files and the four steps, done, current and pending: the same list as while preparing.
    private var yourCopy: some View {
        let uninstall = switch model.uninstalling {
        case _ where away: "uninstall_away"
        case .idle: model.ours?.inPlace == true ? "uninstall_steam" : "uninstall_detail"
        case .running: "uninstall_running"
        case .failed: "uninstall_failed"
        }
        let blocked = away || model.stage == .playing || model.run.isWorking || model.uninstalling == .running
        return PanelPage(skin: skin, title: t("step_copy"), subtitle: model.ours.map(model.name(of:)) ?? "") {
            FittingScroll {
                VStack(alignment: .leading, spacing: 13) {
                    PanelCard(skin: skin) {
                        PanelRow(skin: skin, title: t("files_row"), detail: model.short(model.root)) { Button(t("open_game")) { model.openFolder(model.root) }.disabled(away) }
                        if game.mods != nil {
                            PanelDivider(skin: skin)
                            PanelRow(skin: skin, title: t("mods_row"), detail: t("mods_row_later")) { Button(t("open_mods")) { model.openMods() } }
                        }
                        PanelDivider(skin: skin)
                        PanelRow(skin: skin, title: t("saves_row"), detail: model.short(model.savesFolder)) {
                            Button(t("open_saves")) { model.openFolder(model.savesFolder) }.disabled(!FileManager.default.fileExists(atPath: model.savesFolder))
                        }
                        PanelDivider(skin: skin)
                        PanelRow(skin: skin, title: t("uninstall"), detail: t(uninstall)) {
                            Button(t("uninstall") + "…") { if model.ours?.inPlace == true { model.uninstall() } else { confirmsUninstall = true } }.disabled(blocked)
                        }
                    }
                    Text(t("installation")).font(skin.heading(16)).accessibilityAddTraits(.isHeader)
                    steps
                }
            }
        }
    }

    // MARK: Settings

    private var settings: some View {
        PanelPage(skin: skin, title: t("settings"), subtitle: t("settings_text")) {
            PanelCard(skin: skin) { FittingScroll { VStack(alignment: .leading, spacing: 0) { settingRows } } }  // long languages do not fit
            HStack(spacing: 9) {
                Text(t("in_game")).font(skin.text(12))
                Spacer(minLength: 0)
                Button(t("legal")) { model.showsLegal = true }
            }
        }
    }
    @ViewBuilder private var settingRows: some View {
        if game.settings.contains(.fullscreen) {
            PanelRow(skin: skin, title: t("open_in"), detail: t("open_in_detail")) {
                PanelChoice(skin: skin, label: t("open_in"), options: [(true, t("full_screen")), (false, t("window"))],
                            selection: Binding(get: { model.fullscreen }, set: { model.setFullscreen($0) }))
            }
            PanelDivider(skin: skin)
        }
        PanelRow(skin: skin, title: t("language"), detail: t(game.languageIsTheGames ? "language_detail" : "language_app_detail")) { LanguagePicker(model: model, skin: skin) }
        if game.settings.contains(.surround) {
            PanelDivider(skin: skin)
            toggle("surround", model.surround) { model.setSurround($0) }
        }
        if game.settings.contains(.share) {
            PanelDivider(skin: skin)
            toggle("share", model.share) { model.setShare($0) }
        }
        if model.updatesEnabled {
            PanelDivider(skin: skin)
            PanelRow(skin: skin, title: t("update_channel"),
                     detail: t(model.updateChannel == "beta" ? "update_channel_beta_detail" : "update_channel_stable_detail")) {
                PanelChoice(skin: skin, label: t("update_channel"),
                            options: [("stable", t("update_channel_stable")), ("beta", t("update_channel_beta"))],
                            selection: Binding(get: { model.updateChannel }, set: { model.setUpdateChannel($0) }))
            }
            if model.update.version != nil {
                PanelDivider(skin: skin)
                UpdateRow(skin: skin, update: model.update, text: model.text, blocked: model.run.isWorking || model.stage == .playing)
            }
        }
        PanelDivider(skin: skin)
        PanelRow(skin: skin, title: t("log_row"), detail: t("log_detail")) {
            HStack(spacing: 10) {
                Button(t("make_report")) { model.makeReport() }.disabled(!model.keepsLog)
                Toggle(t("log_row"), isOn: Binding(get: { model.keepsLog }, set: { model.setLog($0) })).labelsHidden()
            }
        }
        ReportRow(model: model, skin: skin)
        if game.settings.contains(.reports) {
            PanelDivider(skin: skin)
            PanelRow(skin: skin, title: t("reports_row"), detail: t("reports_detail")) {
                HStack(spacing: 10) {
                    if !model.lastReport.isEmpty { Button(t("reports_last")) { model.openFolder(model.lastReport) } }
                    Toggle(t("reports_row"), isOn: Binding(get: { model.sendsReports }, set: { model.setReports($0) })).labelsHidden()
                }
            }
        }
    }
    private func toggle(_ key: String, _ on: Bool, _ change: @escaping @MainActor @Sendable (Bool) -> Void) -> some View {
        PanelRow(skin: skin, title: t("\(key)_row"), detail: t("\(key)_detail")) {
            Toggle(t("\(key)_row"), isOn: Binding(get: { on }, set: change)).labelsHidden()
        }
    }

    private var legal: some View {
        PanelPage(skin: skin, title: t("legal"), subtitle: t("legal_affiliation")) {
            PanelCard(skin: skin) {
                VStack(alignment: .leading, spacing: 10) { ForEach(game.legal, id: \.self) { Text(t($0)) } }
                    .font(skin.text(13)).fixedSize(horizontal: false, vertical: true).frame(maxWidth: .infinity, alignment: .leading)
            }
            HStack {
                Spacer()
                Button(t("back")) { model.showsLegal = false }.keyboardShortcut(.cancelAction)
            }
        }
    }
}

/// Scrolls only when it does not fit, with room for the ring of the keyboard.
struct FittingScroll<Content: View>: View {
    @ViewBuilder var content: () -> Content
    var body: some View {
        ViewThatFits(in: .vertical) {
            content()
            ScrollView { content().padding(7) }.padding(-7)
        }
    }
}

/// A picture that fills its place. `without`: how much of its top is left out (its title, when it has one), from 0 to 1.
private struct Filling: View {
    let image: NSImage
    let without: Double
    var body: some View {
        GeometryReader { g in
            let shown = image.size.height * (1 - without)
            let scale = max(g.size.width / image.size.width, g.size.height / shown)
            let w = image.size.width * scale, h = image.size.height * scale
            Image(nsImage: image).resizable().interpolation(.high).frame(width: w, height: h)
                .offset(x: (g.size.width - w) / 2, y: without > 0 ? -h * without : (g.size.height - h) / 2)
        }
    }
}

/// The game's picture, darkened, with one symbol: for games without characters of their own to explain a state.
struct SymbolPicture: View {
    let skin: LauncherSkin
    let picture: NSImage?
    let symbol: String
    var without = 0.0
    var body: some View {
        if let stone = skin.stone, picture == nil {  // cut through the rock
            ZStack {
                Carved(.well)
                CutThrough(stone: stone, glow: 14) { Image(systemName: symbol).font(.system(size: 72, weight: .semibold)) }
            }
            .accessibilityHidden(true)
        } else { framed }
    }
    private var framed: some View {
        PanelPicture(skin: skin) {
            Color.black.overlay { if let picture { Filling(image: picture, without: without).opacity(0.35) } }
                .overlay {
                    Image(systemName: symbol).font(.system(size: 64, weight: .semibold)).foregroundStyle(skin.accent)
                        .shadow(color: .black, radius: 6, y: 2)
                }
        }
        .accessibilityHidden(true)
    }
}

/// The game's picture, gray until it is ready: `done` is how much of it has its color, from the left.
struct GamePicture: View {
    let skin: LauncherSkin
    let art: GameArt
    let name: String
    var done = 1.0
    var without = 0.0
    var body: some View {
        PanelPicture(skin: skin) {
            Color.black.overlay { layer(done < 1 ? 0 : 1) }
                .overlay {
                    if done > 0, done < 1 {
                        Color.clear.overlay { layer(1) }
                            .mask { LinearGradient(stops: [.init(color: .black, location: max(0, done - 0.06)), .init(color: .clear, location: done)], startPoint: .leading, endPoint: .trailing) }
                    }
                }
        }
        .accessibilityHidden(true)
    }
    @ViewBuilder private func layer(_ saturation: Double) -> some View {
        if let image = art(name, saturation: saturation) { Filling(image: image, without: without) }
    }
}
