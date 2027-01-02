// The first run: which copy, where, copy, mods, prepare. It ends in the launcher (LauncherHome.swift). The screens are
// the same in every game; a game only says which copies it takes and whether it has mods (GameLauncher).
import SwiftUI

/// Every screen and state of the first run, in the order a player meets them.
enum WizardStep: String, CaseIterable {
    case welcome
    case searching, source, noneFound
    case steamMissing, steamWaiting, steamSignIn, gameMissing, steamDownloading, steamAccount, steamNative, eaGuide, pcGuide
    case checking, found
    case notTheGame, incomplete, badZip, modifiedFile, wrongVersion, noAccess
    case place, noRoom, badFolder
    case copying, stopped, interrupted
    case mods
    case prepare
    case share
    case done

    /// Whether a game can ever show it.
    @MainActor func isShown(in game: GameLauncher) -> Bool {
        switch self {
        case .steamAccount, .steamNative: game.steamApp > 0
        case .eaGuide: game.offers(.ea)
        case .pcGuide: game.offers(.pc)
        case .badZip, .place, .noRoom, .badFolder, .copying, .stopped, .interrupted: !game.onlyInPlace
        case .mods: game.mods != nil
        case .share: game.settings.contains(.share)
        default: true
        }
    }
    fileprivate enum Part { case copy, place, copying, mods, prepare, end }
    fileprivate var part: Part {
        switch self {
        case .place, .noRoom, .badFolder: .place
        case .copying, .stopped, .interrupted: .copying
        case .mods: .mods
        case .prepare: .prepare
        case .share, .done: .end
        default: .copy
        }
    }
}

/// What a state says and offers. `mood` and `symbol`: what the picture that explains it shows.
private struct Screen {
    var title: String, subtitle: String
    var back: PanelAction?
    var others: [PanelAction] = []
    var next: PanelAction?
    var mood = PictureMood.asking, symbol = ""
}

struct LanguagePicker: View {
    let model: GameModel, skin: LauncherSkin
    var body: some View {
        PanelPicker(skin: skin, label: model.t("language"), options: [("", model.t("follow_system", model.systemLanguage))] + model.languages,
                    setsFirstApart: true, selection: Binding(get: { model.languageChoice }, set: { model.setLanguage($0) }))
    }
}

struct LauncherWizard: View {
    let model: GameModel, skin: LauncherSkin
    private var game: GameLauncher { model.game }
    private var run: PrepareRun { model.run }
    private var step: WizardStep { model.step }
    private func t(_ key: String, _ values: Any...) -> String { model.text("macky.launcher." + key, values.map { "\($0)" }) }

    /// The whole road, always in view. A copy that stays in its place has the four steps of PlayerStep; one that is
    /// installed also has where it goes and its mods, and there Apple's tools are part of preparing.
    private var road: (names: [String], current: Int) {
        if game.onlyInPlace, game.mods == nil {
            let names = PlayerStep.allCases.map { t("step_\($0)") }
            return (names, step.part == .copy ? 0 : step.part == .end ? PlayerStep.play.rawValue : max(1, run.player.rawValue))
        }
        var parts: [(WizardStep.Part, String)] = [(.copy, "copy")]
        if !model.inPlace { parts += (model.asksWhere ? [(.place, "place")] : []) + [(.copying, "copying")] }
        if game.mods != nil { parts.append((.mods, "mods")) }
        parts.append((.prepare, "prepare_short"))
        return (parts.map { t("step_" + $0.1) }, parts.firstIndex { $0.0 == step.part } ?? (step.part == .end ? parts.count : 0))
    }

    var body: some View {
        let now = screen, road = road
        Group {
            if step == .welcome {
                WelcomeLayout(skin: skin, title: now.title, message: now.subtitle, start: now.next!) {
                    HStack(spacing: 9) {
                        symbol("globe").accessibilityHidden(true)  // found even by who cannot read the language on screen
                        Text(t("language")).font(skin.heading(14)).accessibilityHidden(true)
                        LanguagePicker(model: model, skin: skin)
                    }
                }
            } else {
                WizardLayout(skin: skin, steps: road.names, current: road.current,
                             progressLabel: road.current == road.names.count ? t("steps_done", road.names.count) : t("step_n", road.current + 1, road.names.count, road.names[road.current]),
                             back: now.back, others: now.others, next: now.next) {
                    PanelPage(skin: skin, title: now.title, subtitle: now.subtitle) { content }
                }
            }
        }
        .modifier(PanelDialog(skin: skin, isShown: model.asksToCancel, title: t("cancel_title"),
                              message: t("cancel_message", model.gigabytes(max(model.progress.done, model.ours?.bytes ?? 0))),
                              keep: PanelAction(t("keep_copying")) { model.asksToCancel = false },
                              destroy: PanelAction(t("erase_and_cancel")) { model.cancelCopy() }))
        .onChange(of: step) { if step != .prepare { AccessibilityNotification.Announcement(screen.title).post() } }  // the preparation speaks by itself
    }

    private func to(_ key: String, _ other: WizardStep) -> PanelAction { PanelAction(t(key)) { model.step = other } }
    private func act(_ key: String, enabled: Bool = true, _ perform: @escaping () -> Void = {}) -> PanelAction { PanelAction(t(key), enabled: enabled, perform: perform) }
    /// A state whose texts are "<name>_title" and "<name>_text".
    private func say(_ name: String, _ values: String..., back: PanelAction? = nil, others: [PanelAction] = [], next: PanelAction? = nil,
                     _ mood: PictureMood = .asking, _ symbol: String = "") -> Screen {
        Screen(title: t(name + "_title"), subtitle: model.text("macky.launcher.\(name)_text", values), back: back, others: others, next: next, mood: mood, symbol: symbol)
    }

    private var screen: Screen {
        let sources = act("back") { model.stopWork(); model.step = model.found.isEmpty ? .noneFound : .source }
        let welcome = to("back", .welcome), openSteam = act("open_steam") { PrepareRun.openSteam() }
        let pickOther = act("pick_other") { model.pick() }
        let pickFolder = act("pick_folder") { model.pickFolder() }
        let cancel = act("cancel") { model.asksToCancel = true }
        let offered = model.original ?? model.found.first
        let withSteam = act("install_with_steam") { model.installWithSteam() }, pickFolderZip = act("pick_folder") { model.pick() }
        let native = model.canDownloadFromSteam ? [act("download_without_steam") { model.askSteamAccount() }] : []
        return switch step {
        case .welcome: say("welcome", next: act("start") { model.search() })
        // Your copy
        case .searching, .source, .noneFound:
            Screen(title: t("source_title"), subtitle: t(step == .noneFound ? "none_found_text" : game.onlyInPlace ? "source_text_in_place" : "source_text"), back: welcome,
                   others: step == .searching ? [] : [act("search_again") { model.search() }],
                   next: act("review", enabled: step == .source && offered != nil) { if let offered { model.choose(offered) } })
        case .steamMissing: say("steam_missing", back: sources, others: native, next: act("get_steam") { model.getSteam() }, .waiting, "arrow.down.app.fill")
        case .steamWaiting: say("steam_waiting", back: sources, others: [act("open_page") { model.getSteam() }], .waiting, "arrow.down.app.fill")
        case .steamSignIn: say("steam_sign_in", back: sources, others: native, next: openSteam, .waiting, "person.crop.circle.badge.questionmark")
        // Where the game can be downloaded here, that is the main road; Steam's own client stays as the other one.
        case .gameMissing: say("game_missing", "\(game.steamGigabytes)", back: sources, others: model.canDownloadFromSteam ? [withSteam, pickFolderZip] : [pickFolderZip],
                               next: native.first ?? withSteam, .waiting, "arrow.down.circle.fill")
        case .steamAccount:
            say("steam_account", back: act("back") { model.step = .gameMissing }, others: [act("steam_choose_folder") { model.pickSteamFolder() }],
                next: act("steam_download", enabled: !model.steamUser.isEmpty && !model.steamPassword.isEmpty) { model.startSteamDownload() }, .asking, "person.crop.circle.fill")
        case .steamNative: nativeDownload
        case .steamDownloading: say("steam_downloading", back: sources, others: [openSteam], .looking, "arrow.down.circle.fill")
        case .eaGuide: say("ea", back: sources, next: act("pick_zip") { model.pick() }, .asking, "doc.zipper")
        case .pcGuide: say("pc", back: sources, next: act("pick_zip") { model.pick() }, .asking, "folder.fill")
        case .checking: say("checking", back: sources, .looking, "magnifyingglass")
        case .found: foundScreen(sources)
        case .notTheGame: say("not_the_game", back: sources, next: pickOther, .asking, "folder.badge.questionmark")
        case .incomplete:
            if model.inPlace {  // its store repairs it
                Screen(title: t("incomplete_title"), subtitle: t("error_copy_incomplete"), back: sources, others: [act("search_again") { model.search() }], next: openSteam, mood: .missing, symbol: "puzzlepiece.extension.fill")
            } else { say("incomplete", back: sources, next: pickOther, .missing, "puzzlepiece.extension.fill") }
        case .badZip: say(model.error == "no_space" ? "zip_no_room" : "bad_zip", back: sources, next: pickOther, .asking, "doc.zipper")
        case .modifiedFile: say("modified", back: sources, next: pickOther, .missing, "wrench.and.screwdriver.fill")
        case .wrongVersion:
            Screen(title: t("modified_title"), subtitle: t("error_copy_" + (["too_old", "too_new", "ea_unsupported", "disc_unsupported"].contains(model.original?.state) ? model.original!.state : "unsupported")), back: sources,
                   others: [act("search_again") { model.search() }], next: updateGame ?? (model.original?.state == "too_new" ? nil : openSteam), mood: .missing, symbol: "clock.arrow.circlepath")
        case .noAccess: say("no_access", back: sources, others: [act("open_privacy") { NSWorkspace.shared.open(URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_FilesAndFolders")!) }],
                            next: pickOther, .asking, "lock.fill")
        // Where
        case .place, .badFolder:
            say("place", model.gigabytes(model.original?.bytes ?? 0), model.gigabytes(model.needed), back: to("back", .found), others: [pickFolder],
                next: act("copy_here", enabled: step == .place && model.destination != nil) { model.copy() })
        case .noRoom:
            say("no_room", model.gigabytes(model.needed), back: to("back", .found), others: [pickFolder, act("search_again") { model.searchDisks() }], next: act("copy_here", enabled: false))
        // Copy
        case .copying: say("copying", back: cancel, others: [act("pause") { model.stopWork() }])
        case .stopped:
            say(["source_missing", "dest_missing"].contains(model.error) ? "stopped_disk" : "stopped", back: cancel, next: act("continue_copy") { model.resume() }, .asking, "externaldrive.badge.xmark")
        case .interrupted: say("interrupted", back: cancel, next: act("continue_copy") { model.resume() }, .missing, "clock.arrow.circlepath")
        // Mods
        case .mods: say("mods", next: act("prepare") { model.prepare() }, .looking, "paintbrush.pointed.fill")
        case .prepare: preparing
        // Its own moment, once everything is ready. Nothing is chosen beforehand and both answers look the same.
        case .share: say("share", others: [act("share_no") { model.setShare(false) }, act("share_yes") { model.setShare(true) }])
        case .done: Screen(title: t("done_title"), subtitle: t(model.withoutTools ? "done_slow_text" : "done_text"), next: act("play") { model.play() })
        }
    }

    /// One click to update an old Steam copy in place: only the changed files are downloaded.
    private var updateGame: PanelAction? {
        guard model.canDownloadFromSteam, model.original?.state == "too_old" || model.original?.source == "steam" else { return nil }
        return act("steam_update") { model.updateSteamGame() }
    }

    /// The download without Steam's client, in whatever state it is.
    private var nativeDownload: Screen {
        let cancel = act("cancel") { model.cancelSteamDownload() }
        switch model.steamDownload.phase {
        case .needsCode(.authenticator): return say("steam_code_app", back: cancel, next: act("steam_send_code", enabled: !model.steamCode.isEmpty) { model.sendSteamCode() }, .asking, "lock.shield.fill")
        case .needsCode(.email): return say("steam_code_email", back: cancel, next: act("steam_send_code", enabled: !model.steamCode.isEmpty) { model.sendSteamCode() }, .asking, "envelope.fill")
        case .needsMobile: return say("steam_mobile", back: cancel, .waiting, "iphone")
        case .failed(let why):
            let text = switch why {
            case .credentials: t("steam_failed_credentials")
            case .code: t("steam_failed_code")
            case .noLicense: t("steam_failed_license")
            case .tool: t("steam_failed_tool")
            case .other: t("steam_failed_other")
            }
            return Screen(title: t("steam_failed_title"), subtitle: text, back: cancel, next: act("retry") { model.askSteamAccount() }, mood: .missing, symbol: "exclamationmark.triangle.fill")
        default: return say("steam_native", back: cancel, .looking, "arrow.down.circle.fill")
        }
    }

    /// The preparation, in whatever state it is: the same button that the launcher has in its round one.
    private var preparing: Screen {
        let slower = game.playsUnprepared ? [act("play_slower") { Task { await model.finishSetup(slower: true) } }] : []
        let back: PanelAction? = run.isWorking ? nil : game.mods != nil ? to("back", .mods) : model.original != nil ? to("back", .found) : nil
        let retry = act("retry") { run.start() }
        let next = run.button(model.text).map { b in PanelAction(b.label, enabled: !b.action.isBusy, perform: b.perform) }
        let title = t("preparing_title"), failure = run.failure(model.text) ?? ""
        switch run.phase {
        case .failed("tools_missing", _) where run.isInstallingTools:
            return Screen(title: t("tools_waiting_title"), subtitle: t("tools_waiting_text"), back: back, others: slower, mood: .waiting, symbol: "wrench.adjustable.fill")
        case .failed("tools_missing", _):
            return Screen(title: t("tools_title"), subtitle: failure, back: back, others: slower, next: next, mood: .waiting, symbol: "wrench.adjustable.fill")
        case .failed("converter_missing", _) where run.isGettingConverter:
            return Screen(title: t("tools_waiting_title"), subtitle: failure, back: back, others: [retry], next: next, mood: .waiting, symbol: "wrench.adjustable.fill")
        case .failed("converter_missing", _), .failed("converter_offline", _):
            return Screen(title: t("tools_title"), subtitle: failure, back: back, others: [retry], next: next, mood: .waiting, symbol: "wrench.adjustable.fill")
        case .failed("store_closed", _):
            return Screen(title: t("steam_sign_in_title"), subtitle: failure, back: back, others: [retry], next: next, mood: .waiting, symbol: "person.crop.circle.badge.questionmark")
        case .failed(let code, _):
            let log = ["no_space", "copy_missing"].contains(code) ? [] : [act("open_log") { model.openLog() }, act("make_report") { model.makeReport() }]
            return Screen(title: t("failed_title"), subtitle: failure, back: back, others: log + (model.failures > 1 ? slower : []), next: next, mood: .asking, symbol: "exclamationmark.triangle.fill")
        case .running, .pausing: return Screen(title: title, subtitle: run.explanation(model.text), back: back, next: next)
        case .paused: return Screen(title: t("step_prepare"), subtitle: run.explanation(model.text), back: back, next: next)
        default: return Screen(title: title, subtitle: run.explanation(model.text), back: back, next: next)
        }
    }

    /// With only one disk with room there is nothing to choose: it is said, and it can be changed.
    private func foundScreen(_ back: PanelAction) -> Screen {
        guard let copy = model.original else { return say("checking", back: back) }
        var text = model.name(of: copy) + " · " + model.gigabytes(copy.bytes)
        if copy.packs.isEmpty, !game.packs.isEmpty, !game.packsAtHome { text += " · " + t("only_base") }
        let title = t("found_title")
        if copy.inPlace { return Screen(title: title, subtitle: text + ". " + t("steam_in_place"), back: back, next: act("go_on") { model.useInPlace() }) }
        if model.asksWhere { return Screen(title: title, subtitle: text, back: back, next: act("choose_place") { model.goToPlace() }) }
        text += ". " + t("goes_to", model.disks.first { $0.id == model.chosenDisk }?.name ?? "")
        return Screen(title: title, subtitle: text, back: back, others: [act("change_place") { model.goToPlace() }], next: act("copy_game") { model.copy() })
    }

    // MARK: What each state shows

    @ViewBuilder private var content: some View {
        switch step {
        case .searching, .source, .noneFound: sources
        case .checking: busy(t("reading_copy")); thinking
        case .found:
            if game.packsAtHome { PackTablets(model: model, skin: skin, copy: model.original) } else if let packs = model.original?.packs, !packs.isEmpty { PackGrid(model: model, skin: skin, packs: game.packs.filter { packs.contains($0.id) }) } else { picture(1) }
        case .steamWaiting: busy(t("looking_for_steam")); thinking
        case .steamDownloading: busy(t("waiting_for_steam")); thinking
        case .steamAccount: SteamAccountForm(model: model, skin: skin); thinking
        case .steamNative: SteamProgressView(model: model, skin: skin); thinking
        case .eaGuide: guide("ea"); thinking
        case .pcGuide: guide("pc"); thinking
        case .place, .noRoom, .badFolder: places
        case .copying:
            bar(copying, amount, model.progress.fraction)
            picture(model.progress.fraction ?? 0)
        case .stopped: bar(t("copy_paused"), amount, model.progress.fraction); thinking
        case .mods: modRows
        case .prepare: preparation
        case .share: sharing; picture(1)
        case .done: picture(1)
        default: thinking
        }
    }

    private func picture(_ done: Double) -> some View { game.picture(model.art, skin, done).environment(\.isWorking, run.isWorking || step == .copying) }
    private var thinking: some View { let s = screen; return game.thinking(model.art, skin, s.mood, s.symbol) }

    @ViewBuilder private var preparation: some View {
        switch run.phase {
        case .failed(let code, _):
            if code == "converter_missing" { guide("converter") } else if code == "converter_offline" {} else if code == "tools_missing" { if run.isInstallingTools { busy(t("installing_tools")) } } else { ReportRow(model: model, skin: skin) }
            thinking
        case .unknown, .needed, .ready: picture(model.prepared)
        case .running, .pausing, .paused:
            let shown = run.overallFraction ?? run.fraction
            let part = run.part.map { t("part", $0.0, $0.1) }, percent = shown.map(model.percent)
            if run.phase != .paused || shown != nil {  // after closing, how far it was is not known
                bar(run.phase == .paused ? t("stopped") : run.phase == .pausing ? t("pausing") : t("now"), [part, percent].compactMap { $0 }.joined(separator: " · "), shown, moves: run.isWorking, marks: run.segmentMarks)
            }
            picture(model.prepared)
        }
    }

    /// "Copying Seasons": the first folder of the file says which pack it is.
    private var copying: String {
        let folder = model.progress.detail
        let pack = game.packs.first { folder.contains("/\($0.id)/") || folder.hasPrefix("\($0.id)/") }
        return t("copying_what", pack?.name ?? (game.packs.isEmpty ? model.name : t("base_game")))
    }
    private var amount: String {
        let p = model.progress
        guard p.total > 0 else { return "" }
        return t("amount", (Double(p.done) / 1e9).formatted(.number.precision(.fractionLength(1)).locale(Locale(identifier: model.language))), model.gigabytes(p.total))
            + (p.minutesLeft.map { " · " + t("minutes_left", $0) } ?? "")
    }

    // MARK: Where the copy is

    private var sources: some View {
        VStack(alignment: .leading, spacing: 8) {  // the keyboard ring of one does not reach the next
            ForEach(game.sources, id: \.source) { source($0.source, ready: $0.ready) }
        }
        .disabled(step == .searching)
    }
    private func source(_ source: GameSource, ready: Bool) -> some View {
        let copy = model.found.first { $0.source == source.rawValue }
        let chosen = step == .source && copy != nil && (model.original ?? model.found.first)?.root == copy?.root
        let name = switch source {
        case .steam: "Steam"
        case .xbox: "Xbox · Microsoft Store"
        case .ea: "EA App"
        case .pc: t("pc_option")
        case .discs: t("discs_option")
        case .appStore: "Mac App Store"
        }
        let detail = switch source {
        case _ where !ready: (source == .appStore ? game.editions[source].map { $0 + " · " } ?? "" : "") + t("soon")
        case .steam where step == .searching: t("searching")
        case .pc: t("pc_detail")
        default: copy.map { model.name(of: $0) + " · " + model.gigabytes($0.bytes) } ?? t(source == .steam ? "steam_none" : "\(source)_none")
        }
        return PanelOption(skin: skin, title: source == .ea && copy == nil ? name + "…" : name, detail: detail, selected: chosen, enabled: ready, perform: {
            if let copy { model.original = copy; return }
            switch source {
            case .steam: model.chooseSteam()
            case .ea: model.step = .eaGuide
            case .pc: model.step = .pcGuide
            default: break
            }
        }) { symbol(source.symbol) }
    }

    /// How to take the game out of a PC: done over there, so it has to be readable at a glance.
    private func guide(_ kind: String) -> some View {
        PanelCard(skin: skin) {
            ForEach(1...3, id: \.self) { i in
                let title = t("\(kind)_guide\(i)_title"), text = t("\(kind)_guide\(i)_text")
                if i > 1 { PanelDivider(skin: skin) }
                HStack(spacing: 13) {
                    Text("\(i)").font(skin.heading(22)).frame(width: 26).accessibilityHidden(true)
                    PanelRow(skin: skin, title: title, detail: text) { EmptyView() }
                }
                .accessibilityElement(children: .ignore).accessibilityLabel("\(i). \(title). \(text)")
            }
        }
    }

    // MARK: Where it goes

    private var places: some View {
        VStack(alignment: .leading, spacing: 9) {
            ViewThatFits(in: .vertical) {  // a Mac can have many disks
                diskList
                ScrollView { diskList.padding(7) }.padding(-7)  // room for the ring of the keyboard
            }
            if step == .badFolder { PanelNote(skin: skin, text: t("bad_folder")) }
            else if step == .place, let place = model.place { Text(t("new_folder", model.short(place.home).replacingOccurrences(of: "/Volumes/", with: ""))).font(skin.text(13)) }
        }
    }
    private var diskList: some View {
        VStack(spacing: 9) {
            if let own = model.ownFolder {
                PanelOption(skin: skin, title: t("own_folder"), detail: model.short(own), selected: step == .place, perform: { model.step = .place }) { symbol("folder.fill") }
            }
            ForEach(model.disks) { d in
                let fits = model.fits(d), kind = t(d.kind == .card ? "disk_card" : d.kind == .internalDisk ? "disk_internal" : "disk_external")
                PanelOption(skin: skin, title: d.name, detail: t("disk_free", kind, model.gigabytes(d.free)) + (fits ? "" : ". " + t("disk_needs", model.gigabytes(model.needed))),
                            selected: step == .place && model.ownFolder == nil && model.chosenDisk == d.id, enabled: fits,
                            perform: { model.chosenDisk = d.id; model.ownFolder = nil; model.step = .place }) {
                    symbol(d.kind == .card ? "sdcard.fill" : d.kind == .internalDisk ? "internaldrive.fill" : "externaldrive.fill")
                }
            }
        }
    }

    // MARK: Mods and sharing

    @ViewBuilder private var modRows: some View {
        PanelCard(skin: skin) {
            PanelRow(skin: skin, title: t("mods_row"), detail: t("mods_row_detail")) { Button(t("open_mods")) { model.openMods() } }
            PanelDivider(skin: skin)
            PanelRow(skin: skin, title: t("replace_row"), detail: t(model.inPlace ? "replace_row_steam" : "replace_row_detail")) { Button(t("open_game")) { model.openFolder(model.root) } }
        }
        Text(t("mods_later")).font(skin.text(13))
        thinking
    }

    /// How sharing works, in the order it happens, so the player knows what a yes does.
    private var sharing: some View {
        PanelCard(skin: skin) {
            ForEach(Array(["cpu", "arrow.up.circle.fill", "person.3.fill"].enumerated()), id: \.offset) { i, icon in
                if i > 0 { PanelDivider(skin: skin) }
                HStack(spacing: 13) {
                    symbol(icon).frame(width: 42).accessibilityHidden(true)
                    PanelRow(skin: skin, title: t("share_how\(i + 1)_title"), detail: t("share_how\(i + 1)_text")) { EmptyView() }
                }
                .accessibilityElement(children: .combine)
            }
        }
    }

    // MARK: Pieces

    private func symbol(_ name: String) -> some View { Image(systemName: name).font(.system(size: 22, weight: .semibold)) }

    /// Fills only with a real count; without one it says that it goes on, and stopped it is empty.
    private func bar(_ what: String, _ amount: String, _ done: Double?, moves: Bool = true, marks: [Double] = []) -> some View {
        PanelCard(skin: skin) {
            VStack(alignment: .leading, spacing: 8) {
                HStack { Text(what).font(skin.heading(13)); Spacer(); Text(amount).font(skin.text(13)).monospacedDigit() }.accessibilityHidden(true)
                if let done = done ?? (moves ? nil : 0) {
                    if marks.isEmpty {
                        ProgressView(value: done).accessibilityLabel(what).accessibilityValue(amount)
                    } else {
                        ProgressView(value: done).progressViewStyle(PanelProgressStyle(skin: skin, marks: marks)).accessibilityLabel(what).accessibilityValue(amount)
                    }
                } else {
                    if marks.isEmpty {
                        ProgressView().accessibilityLabel(what)
                    } else {
                        ProgressView().progressViewStyle(PanelProgressStyle(skin: skin, marks: marks)).accessibilityLabel(what)
                    }
                }
            }
            .padding(.vertical, 6)
        }
    }
    private func busy(_ what: String) -> some View { bar(what, "", nil) }
}

/// The packs of a copy, by group.
struct PackGrid: View {
    let model: GameModel, skin: LauncherSkin
    let packs: [GamePack]
    var body: some View {
        VStack(spacing: 11) {
            ForEach(model.packGroups, id: \.self) { group in
                let inside = packs.filter { $0.group == group }
                if !inside.isEmpty {
                    PanelCard(skin: skin, isList: true) {
                        Text(model.t(group)).font(skin.heading(14)).padding(.bottom, 3).accessibilityAddTraits(.isHeader)
                        LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 6, alignment: .leading), count: 4), spacing: 2) {
                            ForEach(inside) { p in
                                HStack(spacing: 8) { model.game.packIcon(model.art, p, 32); Text(p.name).font(skin.heading(13)).lineLimit(2) }
                                    .frame(height: 44)
                                    .accessibilityElement(children: .ignore).accessibilityLabel(model.t("pack_included", p.name))
                            }
                        }
                    }
                }
            }
        }
    }
}

/// The report that was just made, and how to send it. Nothing until there is one.
struct ReportRow: View {
    let model: GameModel, skin: LauncherSkin
    var body: some View {
        if let report = model.report {
            PanelRow(skin: skin, title: model.t("report_ready"), detail: model.t("report_detail", report.lastPathComponent)) {
                HStack(spacing: 8) {
                    Button(model.t("show_in_finder")) { NSWorkspace.shared.activateFileViewerSelecting([report]) }
                    ShareLink(item: report) { Text(model.t("send")) }  // the macOS share menu: Mail, AirDrop, Messages
                }
            }
        } else if model.reportFailed { PanelNote(skin: skin, text: model.t("report_failed")) }
    }
}
