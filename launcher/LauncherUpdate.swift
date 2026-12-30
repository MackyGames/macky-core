// The app updates itself (macky/app_update.hpp): it looks when it opens, says so in one line and the player decides when.
import SwiftUI

@MainActor @Observable final class AppUpdate {
    enum Phase: Equatable { case available, working(Double?), failed(String, String), installed }
    private(set) var version: String?  // the newer one; nil = nothing to say
    private(set) var phase = Phase.available
    private(set) var size: Int64 = 0
    private let helper: URL
    @ObservationIgnored private var run: HelperRun?
    @ObservationIgnored private var paused = false

    init(helper: URL) { self.helper = helper }

    var isWorking: Bool { if case .working = phase { true } else { false } }
    var fraction: Double? { if case .working(let f) = phase { f } else { nil } }

    /// Quiet: without network there is nothing the player has to do.
    func look(reset: Bool = false) async {
        guard !isWorking else { return }
        var found: (String, Int64)?
        _ = await HelperRun(helper: helper, arguments: ["update_check"]).finish { line in
            if line.text("result") == "update" { found = (line.text("version"), line.number("size")) }
        }
        if let found {
            version = found.0; size = found.1; phase = .available
        } else if reset {
            version = nil; size = 0; phase = .available
        }
    }
    func install(then done: @escaping @MainActor () -> Void) {
        guard !isWorking else { return }
        phase = .working(nil); paused = false
        let now = HelperRun(helper: helper, arguments: ["update"])
        run = now
        Task {
            let end = await now.finish { line in
                if line.text("state") == "running" { let total = line.number("total"); phase = .working(total > 0 ? Double(line.number("done")) / Double(total) : nil) }
            }
            run = nil
            switch end {
            case .done: phase = .installed; done()
            case .cancelled: phase = .available
            case .failed(let code, let detail): phase = paused ? .available : .failed(code, detail)
            }
        }
    }
    /// What was downloaded stays; the next time goes on from there.
    func pause() { paused = true; run?.cancel() }

    /// The new version opens in the place of this one.
    static func reopen() {
        let app = Bundle.main.bundleURL, options = NSWorkspace.OpenConfiguration()
        options.createsNewApplicationInstance = true
        NSWorkspace.shared.openApplication(at: app, configuration: options) { _, _ in Task { @MainActor in NSApp.terminate(nil) } }
    }

    static let examples: [(String, Phase)] = [("available", .available), ("working", .working(0.4)), ("failed", .failed("update_does_not_open", ""))]
    func show(_ phase: Phase?) { version = phase == nil ? nil : "0.2.0"; size = 48_000_000; self.phase = phase ?? .available }
}

struct UpdateRow: View {
    let skin: LauncherSkin
    let update: AppUpdate
    let text: LauncherText
    var blocked = false
    var then: @MainActor () -> Void = { AppUpdate.reopen() }

    private func t(_ key: String, _ values: String...) -> String { text("macky.launcher." + key, values) }
    private var detail: String {
        switch update.phase {
        case .available: t("update_detail", update.size.formatted(.byteCount(style: .file)))
        case .working(let f): f == nil ? t("update_checking") : t("update_downloading")
        case .failed("no_space", let megabytes): t("error_no_space", String(max(1, Int(((Double(megabytes) ?? 0) / 1000).rounded(.up)))))
        case .failed(let code, _): t("error_" + (["update_does_not_open", "update_network", "not_writable", "game_running"].contains(code) ? code : "update_damaged"))
        case .installed: t("update_checking")
        }
    }
    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            PanelRow(skin: skin, title: t("update_title", update.version ?? ""), detail: detail) {
                switch update.phase {
                case .available: Button(t("update")) { update.install(then: then) }.disabled(blocked)
                case .failed: Button(t("retry")) { update.install(then: then) }.disabled(blocked)
                case .working(let f) where f != nil: Button(t("pause")) { update.pause() }
                default: EmptyView()
                }
            }
            if update.isWorking {
                if let f = update.fraction { ProgressView(value: f).accessibilityLabel(detail) } else { ProgressView().accessibilityLabel(detail) }
            }
        }
    }
}

/// A row of a card: what it is, a line about it, and its control.
struct PanelRow<Control: View>: View {
    let skin: LauncherSkin
    let title: String, detail: String
    @ViewBuilder var control: () -> Control
    var body: some View {
        HStack(spacing: 14) {
            VStack(alignment: .leading, spacing: 2) {
                Text(title).font(skin.heading(13))
                Text(detail).font(skin.text(12)).fixedSize(horizontal: false, vertical: true)
            }
            Spacer(minLength: 0)
            control()
        }
        .padding(.vertical, 8)
    }
}
