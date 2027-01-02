// The launcher every MackyGames game shares: one layout (logo, round main button, sections and version at the
// left; one panel at the right). A game only brings its skin (colors, type, shapes, art) and its content.
// Nothing here knows how a game looks: every color, corner and font comes from LauncherSkin.
import SwiftUI

struct LauncherSkin {
    // Window
    var title: String               // shown instead of the logo when the player's copy is not there to read it from
    var logo: NSImage?
    var backdrop: NSImage?          // behind both panels, from the player's copy
    var backdropTint: [Color]       // over the backdrop, or alone without it; top to bottom
    // Panels
    var frame: [Color]              // the body of both panels, top to bottom
    var glow: Color                 // light behind the logo
    var outline: Color              // around panels, boxes and buttons
    var bevelLight: Color           // edge that catches the light
    var bevelDark: Color            // edge in the shade
    var corner: CGFloat = 18
    var bulge: CGFloat = 0          // how far each side curves out (0 = straight)
    // Boxes inside the panel
    var strip: Color                // sunk strip with the title
    var card: Color                 // box with rows
    var screen: Color               // box with a list
    var cardCorner: CGFloat = 9
    // Text
    var ink: Color
    var buttonInk: Color?           // on buttons and check marks, when they are light and the panel dark; nil = ink
    var onButton: Color { buttonInk ?? ink }
    var heading: (CGFloat) -> Font  // titles, buttons, names
    var text: (CGFloat) -> Font     // explanations
    // Controls
    var button: [Color]             // top to bottom
    var buttonOn: [Color]           // the chosen one, top to bottom
    var buttonOnEdge: Color
    var focus: Color                // ring of the control with the keyboard
    var on: [Color]                 // switches that are on, progress and check marks; top to bottom
    var off: Color
    var play: [Color]               // round button, center to edge
    var playGlyph: Color
    var danger: Color               // label of a button that deletes something
    var icon: (LauncherSection, Bool) -> LauncherIcon? = { _, _ in nil }
    var stone: StoneLook?           // everything carved in rock (LauncherStone.swift) instead of the shapes above; nil = drawn shapes
    var diskImage: DiskImageLook?   // the window of the .dmg, when the launcher's own colors are too dark for it; nil = those
    var titleInk: [Color] = []      // of the page titles, top to bottom; empty = ink
    var centersTitles = false       // on the panel itself, between two flourishes, without a strip
    var markInk: Color?             // on what is on, chosen or done; nil = onButton
    var tracking: CGFloat = 0       // space between letters
    var onMark: Color { markInk ?? onButton }
    fileprivate var onChosen: Color { stone == nil ? onMark : accent }  // on stone the light is around the letters, not under them
    var accent: Color { titleInk.first ?? on.first ?? ink }
}

/// Icon of a section: art of the player's copy, or a symbol when there is no copy to read it from.
enum LauncherIcon {
    case image(NSImage)
    case symbol(String)
}

/// A game without packs gives no label for `content`, and that section is not shown.
enum LauncherSection: String, CaseIterable, Identifiable {
    case home, content, copy, settings
    var id: String { rawValue }
}

/// What the round button does now.
enum MainAction: Equatable {
    case play, install, locate, retry, prepare
    case start  // the first run
    case openStore  // the store has to be open first
    case working(Double?)  // nil: no real count
    case pause(Double?)    // working, and it can be stopped
}

// MARK: Shapes

/// A rounded rectangle whose sides curve out, like the screen of an old television. bulge 0 = a plain one.
struct PanelShape: InsettableShape {
    var corner: CGFloat
    var bulge: CGFloat
    var inset: CGFloat = 0
    func inset(by amount: CGFloat) -> PanelShape { var s = self; s.inset += amount; return s }
    func path(in rect: CGRect) -> Path {
        let side = min(bulge, rect.height * 0.011)  // a low panel curves its short sides less, or they end in a point
        let r = rect.insetBy(dx: inset + side, dy: inset + bulge)  // the corners; the sides reach the rect
        let c = max(1, min(corner - inset, min(r.width, r.height) / 2)), b = bulge
        var p = Path()
        p.move(to: .init(x: r.minX + c, y: r.minY))
        p.addQuadCurve(to: .init(x: r.maxX - c, y: r.minY), control: .init(x: r.midX, y: r.minY - 2 * b))
        p.addQuadCurve(to: .init(x: r.maxX, y: r.minY + c), control: .init(x: r.maxX, y: r.minY))
        p.addQuadCurve(to: .init(x: r.maxX, y: r.maxY - c), control: .init(x: r.maxX + 2 * side, y: r.midY))
        p.addQuadCurve(to: .init(x: r.maxX - c, y: r.maxY), control: .init(x: r.maxX, y: r.maxY))
        p.addQuadCurve(to: .init(x: r.minX + c, y: r.maxY), control: .init(x: r.midX, y: r.maxY + 2 * b))
        p.addQuadCurve(to: .init(x: r.minX, y: r.maxY - c), control: .init(x: r.minX, y: r.maxY))
        p.addQuadCurve(to: .init(x: r.minX, y: r.minY + c), control: .init(x: r.minX - 2 * side, y: r.midY))
        p.addQuadCurve(to: .init(x: r.minX + c, y: r.minY), control: .init(x: r.minX, y: r.minY))
        p.closeSubpath()
        return p
    }
}

private func down(_ colors: [Color]) -> LinearGradient { LinearGradient(colors: colors, startPoint: .top, endPoint: .bottom) }

/// The molded body of a panel: gradient, lit upper edge, shaded lower edge, outline and shadow.
struct PanelBody: View {
    let skin: LauncherSkin
    var glows = false
    var glowAt = UnitPoint(x: 0.5, y: 0)
    var glowSize: CGFloat = 170
    var body: some View {
        if skin.stone != nil { slab } else { molded }
    }

    /// Cut from the wall behind it, so its veins depend on where it is.
    private var slab: some View {
        GeometryReader { g in
            Carved(.panel(frieze: skin.stone?.frieze == true && glows && g.size.height > 300), at: g.frame(in: .global).origin)
                .overlay {
                    if glows {
                        RadialGradient(colors: [skin.glow, skin.glow.opacity(0)], center: glowAt, startRadius: 0, endRadius: glowSize).padding(10).blendMode(.overlay)
                    }
                }
        }
    }

    private var molded: some View {
        let shape = PanelShape(corner: skin.corner, bulge: skin.bulge)
        return shape.fill(down(skin.frame))
            .overlay {
                if glows {
                    RadialGradient(colors: [skin.glow, skin.glow.opacity(0)], center: glowAt, startRadius: 0, endRadius: glowSize)
                        .clipShape(shape)
                }
            }
            .overlay { shape.inset(by: 2).stroke(down([skin.bevelLight, skin.bevelLight.opacity(0), skin.bevelDark]), lineWidth: 5).blur(radius: 2.5).clipShape(shape) }
            .overlay { shape.inset(by: 1.5).stroke(down([skin.bevelLight, skin.bevelLight.opacity(0.15)]), lineWidth: 1) }
            .overlay { shape.stroke(skin.outline, lineWidth: 1.5) }
            .compositingGroup()
            .shadow(color: .black.opacity(0.45), radius: 7, x: 2, y: 4)
    }
}

/// A box sunk into the panel: shade along the top, light along the bottom.
private struct Recess: View {
    let skin: LauncherSkin
    let fill: Color
    var corner: CGFloat
    var body: some View { if skin.stone != nil { Carved(.well) } else { drawn } }
    @ViewBuilder private var drawn: some View {
        let shape = RoundedRectangle(cornerRadius: corner, style: .circular)
        shape.fill(fill.shadow(.inner(color: skin.outline.opacity(0.55), radius: 2, x: 1, y: 2)))
            .overlay { shape.inset(by: 0.5).stroke(skin.outline, lineWidth: 1) }
            .background { shape.fill(skin.bevelLight).offset(x: 0.5, y: 1.5) }
    }
}

/// The ring of the control that has the keyboard: a light line between two dark ones, so it shows on any color.
private struct FocusRing<S: InsettableShape>: View {
    let skin: LauncherSkin
    let shape: S
    var body: some View {
        shape.inset(by: -4).stroke(skin.outline, lineWidth: 6)
        shape.inset(by: -4).stroke(skin.focus, lineWidth: 3)
    }
}

// MARK: Layout

struct LauncherLayout<Panel: View>: View {
    let skin: LauncherSkin
    let labels: [LauncherSection: String]
    let actionLabel: String
    let version: String
    let action: MainAction
    @Binding var section: LauncherSection
    var perform: () -> Void = {}
    @ViewBuilder var panel: () -> Panel
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        HStack(spacing: 8) {
            sidebar.frame(width: 212)
            panel()
                .padding(20 + skin.bulge)
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
                .background { PanelBody(skin: skin) }
        }
        .padding(.top, 34)  // the standard title bar
        .padding([.horizontal, .bottom], 12)
        .background { Backdrop(skin: skin) }
        .foregroundStyle(skin.ink)
        .font(skin.text(13))
    }

    private var sidebar: some View {
        VStack(spacing: 9) {
            logo.frame(height: 112).padding(.top, 14 + band)
            MainButton(skin: skin, action: action, label: actionLabel, perform: perform).padding(.top, 2).padding(.bottom, 14)
            ForEach(LauncherSection.allCases.filter { labels[$0] != nil }) { s in
                Button { withAnimation(reduceMotion ? nil : .easeOut(duration: 0.15)) { section = s } } label: {
                    HStack(spacing: 8) {
                        icon(s).frame(width: 30, height: 26).accessibilityHidden(true)
                        Text(labels[s] ?? s.rawValue).frame(maxWidth: .infinity, alignment: .leading)
                    }
                }
                .buttonStyle(SectionButtonStyle(skin: skin, selected: s == section))
                .accessibilityAddTraits(s == section ? .isSelected : [])
            }
            Spacer(minLength: 0)
            Text(version).font(skin.text(11)).multilineTextAlignment(.center).padding(.bottom, band > 0 ? band + 22 : 12)
        }
        .padding(.horizontal, 14 + skin.bulge)
        .frame(maxHeight: .infinity)
        .background { PanelBody(skin: skin, glows: true) }
    }

    @ViewBuilder private func icon(_ s: LauncherSection) -> some View {
        switch skin.icon(s, s == section) {
        case .image(let image): Image(nsImage: image).resizable().interpolation(.high).scaledToFit()
        case .symbol(let name): Image(systemName: name).font(.system(size: 15, weight: .bold))
        case nil: EmptyView()
        }
    }

    private var logo: some View { Logo(skin: skin) }
    private var band: CGFloat { skin.stone?.frieze == true ? 18 : 0 }  // what the frieze takes
}

struct Backdrop: View {
    let skin: LauncherSkin
    var body: some View {
        Color.clear
            .overlay { if skin.stone != nil { Carved(.wall) } }
            .overlay { if let image = skin.backdrop { Image(nsImage: image).resizable().interpolation(.high).scaledToFill() } }
            .overlay { down(skin.backdropTint) }
            .clipped()
            .accessibilityHidden(true)
    }
}

struct Logo: View {
    let skin: LauncherSkin
    var textSize: CGFloat = 28
    var body: some View {
        if let image = skin.logo, let stone = skin.stone {  // its outline, cut in the rock: its own colors were made for a light sky
            CutThrough(stone: stone, glow: 5) { Image(nsImage: image).renderingMode(.template).resizable().interpolation(.high).scaledToFit() }
                .accessibilityElement(children: .ignore).accessibilityAddTraits(.isImage).accessibilityLabel(skin.title)
        } else if let image = skin.logo {
            Image(nsImage: image).resizable().interpolation(.high).scaledToFit().accessibilityLabel(skin.title)
        } else {
            Text(skin.title).font(skin.heading(textSize)).foregroundStyle(skin.stone == nil ? AnyShapeStyle(.foreground) : skin.titleStyle).multilineTextAlignment(.center).minimumScaleFactor(0.5)
        }
    }
}

// MARK: First run

/// A button of the row under a page.
struct PanelAction {
    let label: String
    var enabled = true
    let perform: () -> Void
    init(_ label: String, enabled: Bool = true, perform: @escaping () -> Void = {}) { self.label = label; self.enabled = enabled; self.perform = perform }
}

/// Before the first run: the game's logo, a greeting, one choice and one button, centered in a single panel.
struct WelcomeLayout<Choice: View>: View {
    let skin: LauncherSkin
    let title: String
    let message: String
    let start: PanelAction
    @ViewBuilder var choice: () -> Choice

    var body: some View {
        VStack(spacing: 0) {
            Spacer(minLength: 0)
            Logo(skin: skin, textSize: 60).frame(width: 330, height: 150)
            Text(title).font(skin.heading(26)).foregroundStyle(skin.titleStyle).padding(.top, 16).accessibilityAddTraits(.isHeader)
            Text(message).font(skin.text(15)).padding(.top, 5)
            choice().padding(.top, 24)
            Spacer(minLength: 0)
            MainButton(skin: skin, action: .start, label: start.label, perform: start.perform)
            Spacer(minLength: 0)
        }
        .multilineTextAlignment(.center)
        .padding(20 + skin.bulge)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background { PanelBody(skin: skin, glows: true, glowAt: .init(x: 0.5, y: 0.2), glowSize: 300) }
        .padding(.top, 34)
        .padding([.horizontal, .bottom], 12)
        .background { Backdrop(skin: skin) }
        .foregroundStyle(skin.ink)
        .font(skin.text(13))
    }
}

/// The first run: one step at a time in a single panel, with no sections. The launcher comes after it.
struct WizardLayout<Panel: View>: View {
    let skin: LauncherSkin
    let steps: [String]
    let current: Int                    // steps.count: all of them are done
    let progressLabel: String           // read by VoiceOver: "Step 2 of 5: Where"
    var back: PanelAction?              // at the left: the way back
    var others: [PanelAction] = []      // at the right, before the main one: other ways to go on
    var next: PanelAction?
    @ViewBuilder var panel: () -> Panel

    var body: some View {
        VStack(spacing: skin.stone == nil ? 8 : 12) {  // a slab casts a shadow on the next one
            HStack(spacing: 18) {
                Logo(skin: skin, textSize: skin.stone == nil ? 28 : 21).frame(width: skin.stone != nil && skin.logo == nil ? 172 : 142, height: 76)
                stepper
            }
            .padding(.horizontal, 20 + skin.bulge).padding(.vertical, 5 + skin.bulge)
            .background { PanelBody(skin: skin, glows: true, glowAt: .init(x: 0.12, y: 0)) }
            VStack(spacing: 13) {
                panel().frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .topLeading)
                HStack(spacing: 9) {
                    if let back { Button(back.label, action: back.perform).keyboardShortcut(.cancelAction).disabled(!back.enabled) }
                    Spacer()
                    ForEach(others.indices, id: \.self) { i in Button(others[i].label, action: others[i].perform).disabled(!others[i].enabled) }
                    if let next {
                        Button(next.label, action: next.perform)
                            .buttonStyle(PanelButtonStyle(skin: skin, isMain: true)).keyboardShortcut(.defaultAction).disabled(!next.enabled)
                            .padding(.leading, 3)
                    }
                }
                .frame(minHeight: 36)
            }
            .padding(18 + skin.bulge)
            .background { PanelBody(skin: skin) }
        }
        .padding(.top, 34)
        .padding([.horizontal, .bottom], 12)
        .background { Backdrop(skin: skin) }
        .foregroundStyle(skin.ink)
        .font(skin.text(13))
    }

    /// Steps look like the skin's buttons: plain, chosen, and with the check mark of what is done.
    private var stepper: some View {
        HStack(alignment: .top, spacing: 0) {
            ForEach(steps.indices, id: \.self) { i in
                VStack(spacing: 4) {
                    if skin.stone != nil { StoneBadge(skin: skin, number: i + 1, state: i < current ? .done : i == current ? .now : .waiting, side: i == current ? 36 : 28).frame(height: 36) } else {
                    ZStack {
                        Circle().fill(down(i < current ? skin.on : i == current ? skin.buttonOn : skin.button))
                        Circle().inset(by: 1.5).stroke(.white.opacity(0.6), lineWidth: 1)
                        Circle().strokeBorder(skin.outline, lineWidth: 1.5)
                        if i == current { Circle().inset(by: -1.5).stroke(skin.buttonOnEdge, lineWidth: 3) }
                        if i < current { Image(systemName: "checkmark").font(.system(size: 12, weight: .black)) }
                        else { Text(verbatim: "\(i + 1)").font(skin.heading(i == current ? 17 : 14)) }
                    }
                    .foregroundStyle(i > current ? skin.onButton : skin.onMark)
                    .frame(width: i == current ? 36 : 28, height: i == current ? 36 : 28)
                    .frame(height: 36)
                    }
                    Text(steps[i]).font(i == current ? skin.heading(14) : skin.text(13)).lineLimit(2).multilineTextAlignment(.center)
                }
                .frame(maxWidth: .infinity)
                .background(alignment: .top) {
                    if i > 0 {
                        GeometryReader { g in  // from the step before to this one
                            if skin.stone != nil { Carved(.groove(lit: i <= current)).frame(width: max(0, g.size.width - 46), height: 7).offset(x: 23 - g.size.width / 2, y: 14.5) } else {
                            Capsule().fill(i <= current ? down(skin.on) : down([skin.off, skin.off]))
                                .overlay { Capsule().strokeBorder(skin.outline, lineWidth: 1) }
                                .frame(width: max(0, g.size.width - 46), height: 6).offset(x: 23 - g.size.width / 2, y: 15)
                            }
                        }
                    }
                }
            }
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(progressLabel)
    }
}

/// A question over everything else, drawn with the skin. The safe answer has the Return key and Escape.
struct PanelDialog: ViewModifier {
    let skin: LauncherSkin
    let isShown: Bool
    let title: String, message: String
    let keep: PanelAction
    let destroy: PanelAction
    func body(content: Content) -> some View {
        content
            .disabled(isShown).accessibilityHidden(isShown)
            .overlay {
                if isShown {
                    ZStack {
                        Color.black.opacity(0.5)
                        VStack(alignment: .leading, spacing: 14) {
                            VStack(alignment: .leading, spacing: 5) {
                                Text(title).font(skin.heading(18)).foregroundStyle(skin.titleStyle).accessibilityAddTraits(.isHeader)
                                Text(message).font(skin.text(13)).fixedSize(horizontal: false, vertical: true)
                            }
                            .padding(13).frame(maxWidth: .infinity, alignment: .leading)
                            .background { Recess(skin: skin, fill: skin.card, corner: skin.cardCorner) }
                            HStack(spacing: 9) {
                                Spacer()
                                Button(destroy.label, role: .destructive, action: destroy.perform)
                                Button(keep.label, action: keep.perform)
                                    .buttonStyle(PanelButtonStyle(skin: skin, isMain: true)).keyboardShortcut(.defaultAction)
                            }
                        }
                        .padding(18 + skin.bulge).frame(width: 430)
                        .background { PanelBody(skin: skin) }
                        .foregroundStyle(skin.ink)
                        .buttonStyle(PanelButtonStyle(skin: skin))
                    }
                    .onExitCommand(perform: keep.perform)
                    .accessibilityElement(children: .contain)
                    .accessibilityAddTraits(.isModal)
                }
            }
    }
}

/// One line that explains a problem next to what caused it.
struct PanelNote: View {
    let skin: LauncherSkin
    let text: String
    var body: some View {
        HStack(alignment: .firstTextBaseline, spacing: 7) {
            Image(systemName: "exclamationmark.triangle.fill").font(.system(size: 13, weight: .bold)).accessibilityHidden(true)
            Text(text).font(skin.text(13)).fixedSize(horizontal: false, vertical: true)
        }
    }
}

/// One of a few things to choose, with room to explain it. One that cannot be chosen says why in its detail.
struct PanelOption<Icon: View>: View {
    let skin: LauncherSkin
    let title: String
    let detail: String
    let selected: Bool
    var enabled = true
    let perform: () -> Void
    @ViewBuilder var icon: () -> Icon
    var body: some View {
        Button(action: perform) {
            HStack(spacing: 12) {
                icon().frame(width: 34, height: 34).opacity(enabled ? 1 : 0.5).accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 2) {
                    Text(title).font(skin.heading(14))
                    Text(detail).font(skin.text(12)).fixedSize(horizontal: false, vertical: true).multilineTextAlignment(.leading)
                }
                Spacer(minLength: 0)
                if selected { PanelCheck(skin: skin) }
            }
        }
        .buttonStyle(OptionStyle(skin: skin, selected: selected, enabled: enabled))
        .disabled(!enabled)
        .accessibilityAddTraits(selected ? .isSelected : [])
    }
}

private struct OptionStyle: ButtonStyle {
    let skin: LauncherSkin
    let selected: Bool
    let enabled: Bool
    func makeBody(configuration: Configuration) -> some View {
        WithFocus { focused in
            configuration.label
                .foregroundStyle(enabled ? skin.onButton : skin.ink)
                .padding(.horizontal, 13).padding(.vertical, 8)
                .frame(maxWidth: .infinity, minHeight: 50)
                .background {
                    if enabled { ButtonPlate(skin: skin, selected: selected, focused: focused, corner: skin.cardCorner) }
                    else if skin.stone != nil { Carved(.flat) }
                    else { Recess(skin: skin, fill: skin.card, corner: skin.cardCorner) }
                }
                .contentShape(RoundedRectangle(cornerRadius: skin.cardCorner))
        }
    }
}

// MARK: Buttons

private struct MainButton: View {
    let skin: LauncherSkin
    let action: MainAction
    let label: String
    let perform: () -> Void

    var body: some View {
        Button { if !action.isBusy { perform() } } label: { Text(label) }
            .buttonStyle(MainButtonStyle(skin: skin, action: action))
            .keyboardShortcut(.defaultAction)
            .accessibilityLabel(label)
            .accessibilityValue(percent)
    }

    private var percent: String {
        switch action {
        case .working(let done?), .pause(let done?): done.formatted(.percent.precision(.fractionLength(0)))
        default: ""
        }
    }
}

/// A glossy button in a dark socket.
private struct MainButtonStyle: ButtonStyle {
    let skin: LauncherSkin
    let action: MainAction

    private var symbol: String {
        switch action {
        case .play: "play.fill"
        case .start: "arrow.right"
        case .install: "arrow.down.to.line"
        case .locate: "magnifyingglass"
        case .retry: "arrow.clockwise"
        case .prepare: "hammer.fill"
        case .openStore: "arrow.up.forward"
        case .pause: "pause.fill"
        case .working: ""
        }
    }

    @ViewBuilder private var glyph: some View {
        if let stone = skin.stone { CutThrough(stone: stone) { Image(systemName: symbol).font(.system(size: 22, weight: .bold)) } }
        else { Image(systemName: symbol).font(.system(size: 24, weight: .bold)).foregroundStyle(skin.playGlyph) }
    }

    func makeBody(configuration: Configuration) -> some View {
        WithFocus { focused in
            VStack(spacing: 10) {
                ZStack {
                    if skin.stone != nil { Carved(.medallion) } else {
                        Circle().fill(down([skin.outline, skin.frame.last ?? skin.outline]))                 // socket
                        Circle().strokeBorder(down([skin.bevelDark, skin.bevelLight]), lineWidth: 1.5)
                    }
                    if case .working(let done) = action {
                        if skin.stone == nil { Circle().inset(by: 5).fill(skin.strip) }
                        if let done {
                            ring(done)
                            Text(done, format: .percent.precision(.fractionLength(0))).font(skin.heading(16)).foregroundStyle(skin.ink)
                        } else {
                            Image(systemName: "ellipsis").font(.system(size: 20, weight: .bold)).foregroundStyle(skin.ink)
                        }
                    } else {
                        if skin.stone == nil {
                            Circle().inset(by: 5).fill(RadialGradient(colors: skin.play, center: .init(x: 0.5, y: 0.62), startRadius: 3, endRadius: 39))
                            Circle().inset(by: 5).stroke(skin.outline, lineWidth: 1.5)
                            Ellipse().fill(down([.white.opacity(0.75), .white.opacity(0.05)])).frame(width: 43, height: 22).offset(y: -16)  // gloss
                        }
                        glyph
                            .offset(x: action == .play ? 1.2 : 0)  // its weight, not its box, in the center
                        if case .pause(let done?) = action { ring(done) }
                    }
                }
                .frame(width: 72, height: 72)
                .background { if focused { FocusRing(skin: skin, shape: Circle()) } }
                .brightness(configuration.isPressed ? -0.08 : 0)
                configuration.label.font(skin.heading(16)).foregroundStyle(skin.titleStyle)
            }
            .contentShape(Rectangle())
        }
    }
}

extension MainAction {
    /// Nothing to press now.
    var isBusy: Bool { if case .working = self { true } else { false } }
}

extension MainButtonStyle {
    @ViewBuilder fileprivate func ring(_ done: Double) -> some View {
        let part = Circle().inset(by: 4).trim(from: 0, to: done)
        if skin.stone != nil { Carved(.ring).mask { part.stroke(style: .init(lineWidth: 16)).rotationEffect(.degrees(-90)) } }
        else { part.stroke(down(skin.on), style: .init(lineWidth: 5, lineCap: .round)).rotationEffect(.degrees(-90)) }
    }
}

/// Reads the keyboard focus for a button style, which cannot do it by itself, and hides the system ring.
private struct WithFocus<Content: View>: View {
    @Environment(\.isFocused) private var focused
    @ViewBuilder let content: (Bool) -> Content
    var body: some View { content(focused).focusEffectDisabled() }
}

private struct ButtonPlate: View {
    let skin: LauncherSkin
    var selected = false
    var focused = false
    var corner: CGFloat
    var isMain = false                  // the one that goes on: chosen, but still to be pressed
    var body: some View {
        if skin.stone != nil {
            Carved(isMain ? .main : selected ? .chosen : .block)
                .background { if focused { FocusRing(skin: skin, shape: RoundedRectangle(cornerRadius: corner)) } }
        } else { drawn }
    }
    @ViewBuilder private var drawn: some View {
        let shape = RoundedRectangle(cornerRadius: corner)
        shape.fill(down(selected ? skin.buttonOn : skin.button))
            .overlay { shape.inset(by: 1.5).stroke(.white.opacity(0.6), lineWidth: 1) }
            .overlay { shape.strokeBorder(skin.outline, lineWidth: 1.5) }
            .overlay { if selected { shape.inset(by: -1).stroke(skin.buttonOnEdge, lineWidth: 2) } }
            .background { if focused { FocusRing(skin: skin, shape: shape) } }
    }
}

private struct SectionButtonStyle: ButtonStyle {
    let skin: LauncherSkin
    let selected: Bool
    func makeBody(configuration: Configuration) -> some View {
        WithFocus { focused in
            configuration.label
                .font(skin.heading(13)).foregroundStyle(selected ? skin.onChosen : skin.onButton)
                .lineLimit(2).multilineTextAlignment(.leading).minimumScaleFactor(0.85)
                .padding(.horizontal, skin.stone == nil ? 9 : 14)
                .frame(maxWidth: .infinity, minHeight: 40)
                .background { ButtonPlate(skin: skin, selected: selected, focused: focused, corner: skin.cardCorner) }
                .brightness(configuration.isPressed ? -0.08 : 0)
                .contentShape(RoundedRectangle(cornerRadius: skin.cardCorner))
        }
    }
}

/// Buttons inside the panel.
struct PanelButtonStyle: ButtonStyle {
    let skin: LauncherSkin
    var isMain = false  // the one that goes on
    @Environment(\.isEnabled) private var enabled
    func makeBody(configuration: Configuration) -> some View {
        WithFocus { focused in
            configuration.label
                .font(skin.heading(isMain ? 15 : 13)).lineLimit(1)
                .padding(.horizontal, (isMain ? 22 : 13) + (skin.stone == nil ? 0 : 3)).frame(minHeight: isMain ? 36 : 30)
                .foregroundStyle(configuration.role == .destructive ? skin.danger : !enabled ? skin.ink : isMain ? skin.onChosen : skin.onButton)
                .opacity(enabled ? 1 : 0.75)
                .background {
                    if enabled { ButtonPlate(skin: skin, selected: isMain, focused: focused, corner: skin.cardCorner, isMain: isMain) }
                    else if skin.stone != nil { Carved(.flat) }
                    else { RoundedRectangle(cornerRadius: skin.cardCorner).strokeBorder(skin.outline.opacity(0.6), lineWidth: 1) }  // flat: nothing to press
                }
                .brightness(configuration.isPressed ? -0.08 : 0)
                .contentShape(RoundedRectangle(cornerRadius: skin.cardCorner))
        }
    }
}

// MARK: Controls

/// Drawn, not a symbol: inside a menu's label a symbol is one more menu button for VoiceOver, also when it is hidden.
private struct DownArrow: Shape {
    func path(in r: CGRect) -> Path {
        Path { $0.addLines([CGPoint(x: r.minX, y: r.minY), CGPoint(x: r.maxX, y: r.minY), CGPoint(x: r.midX, y: r.maxY)]); $0.closeSubpath() }
    }
}

/// One of a long list: a sunk field that opens the standard menu.
struct PanelPicker<Value: Hashable>: View {
    let skin: LauncherSkin
    let label: String
    let options: [(Value, String)]
    var setsFirstApart = false          // a line after the first one: it is the automatic choice, not one of the list
    @Binding var selection: Value
    var body: some View {
        Menu {
            ForEach(options.indices, id: \.self) { i in
                Button { selection = options[i].0 } label: {
                    if selection == options[i].0 {
                        Label(options[i].1, systemImage: "checkmark")
                    } else {
                        Text(options[i].1)
                    }
                }
                if i == 0 && setsFirstApart { Divider() }
            }
        } label: {
            HStack(spacing: 10) {
                Text(options.first { $0.0 == selection }?.1 ?? "")
                DownArrow().frame(width: 8, height: 7)
            }
        }
        .menuStyle(.button).menuIndicator(.hidden).buttonStyle(FieldStyle(skin: skin)).fixedSize()
        .accessibilityLabel(label)
        .accessibilityValue(options.first { $0.0 == selection }?.1 ?? "")
    }
}

private struct FieldStyle: ButtonStyle {
    let skin: LauncherSkin
    func makeBody(configuration: Configuration) -> some View {
        WithFocus { focused in
            configuration.label
                .font(skin.heading(13)).foregroundStyle(skin.onButton).lineLimit(1)
                .padding(.horizontal, 11).frame(minHeight: 30)
                .background { Recess(skin: skin, fill: skin.button.first ?? skin.card, corner: skin.cardCorner) }
                .background { if focused { FocusRing(skin: skin, shape: RoundedRectangle(cornerRadius: skin.cardCorner)) } }
                .contentShape(RoundedRectangle(cornerRadius: skin.cardCorner))
        }
    }
}

/// One of two or three: every option in view, the chosen one marked as the sections are.
struct PanelChoice<Value: Hashable>: View {
    let skin: LauncherSkin
    let label: String
    let options: [(Value, String)]
    @Binding var selection: Value
    var body: some View {
        HStack(spacing: 6) {
            ForEach(options, id: \.0) { value, name in
                Button(name) { selection = value }
                    .buttonStyle(ChoiceStyle(skin: skin, selected: value == selection))
                    .accessibilityAddTraits(value == selection ? .isSelected : [])
            }
        }
        .fixedSize()
        .accessibilityElement(children: .contain)
        .accessibilityLabel(label)
    }
}

private struct ChoiceStyle: ButtonStyle {
    let skin: LauncherSkin
    let selected: Bool
    func makeBody(configuration: Configuration) -> some View {
        WithFocus { focused in
            configuration.label
                .font(skin.heading(13)).lineLimit(1).foregroundStyle(selected ? skin.onChosen : skin.onButton)
                .padding(.horizontal, skin.stone == nil ? 11 : 17).frame(minHeight: 30)
                .background { ButtonPlate(skin: skin, selected: selected, focused: focused, corner: skin.cardCorner) }
                .brightness(configuration.isPressed ? -0.08 : 0)
                .contentShape(RoundedRectangle(cornerRadius: skin.cardCorner))
        }
    }
}

/// A switch that shows its state by color, position and mark, also while the window is not the active one.
struct PanelToggleStyle: ToggleStyle {
    let skin: LauncherSkin
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    func makeBody(configuration: Configuration) -> some View {
        let on = configuration.isOn
        Button { withAnimation(reduceMotion ? nil : .easeOut(duration: 0.15)) { configuration.isOn.toggle() } } label: { EmptyView() }
            .buttonStyle(SwitchStyle(skin: skin, on: on))
            .accessibilityRepresentation { Toggle(isOn: configuration.$isOn) { configuration.label } }
    }
}

private struct SwitchStyle: ButtonStyle {
    let skin: LauncherSkin
    let on: Bool
    func makeBody(configuration: Configuration) -> some View {
        WithFocus { focused in
            let shape = RoundedRectangle(cornerRadius: 14, style: .circular)
            shape.fill(skin.stone != nil ? AnyShapeStyle(.clear) : on ? AnyShapeStyle(down(skin.on)) : AnyShapeStyle(skin.off))
                .overlay { if skin.stone != nil { Carved(.groove(lit: on)) } else { shape.inset(by: 0.75).stroke(skin.outline, lineWidth: 1.5) } }
                .overlay(alignment: on ? .leading : .trailing) {
                    Image(systemName: on ? "checkmark" : "xmark").font(.system(size: 11, weight: .black))
                        .foregroundStyle(on ? skin.onMark : .white).padding(.horizontal, 9)
                }
                .overlay(alignment: on ? .trailing : .leading) {
                    if skin.stone != nil { Carved(.knob).frame(width: 28) }
                    else { Circle().fill(down([.white, skin.button.last ?? .white])).overlay { Circle().strokeBorder(skin.outline, lineWidth: 1.5) } }
                }
                .frame(width: 54, height: 28)
                .background { if focused { FocusRing(skin: skin, shape: shape) } }
                .contentShape(shape)
        }
    }
}

struct PanelProgressStyle: ProgressViewStyle {
    let skin: LauncherSkin
    var marks: [Double] = []
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @ViewBuilder private var trough: some View {
        if skin.stone != nil { Carved(.groove(lit: false)) } else { Recess(skin: skin, fill: skin.off, corner: 8) }
    }
    private var fill: some View {
        Capsule().fill(down(skin.on))
            .overlay(alignment: .top) { Capsule().fill(.white.opacity(0.55)).frame(height: 3).padding(.horizontal, 5).padding(.top, 2) }
    }
    func makeBody(configuration: Configuration) -> some View {
        trough
            .overlay(alignment: .leading) {
                if skin.stone != nil { Carved(.groove(lit: true)).mask(alignment: .leading) { lit(configuration.fractionCompleted) } } else {
                GeometryReader { g in
                    if let done = configuration.fractionCompleted {
                        fill.frame(width: max(g.size.height, g.size.width * done))
                    } else {
                        // How much is left is not known: a piece that goes back and forth, or a still one with Reduce Motion.
                        TimelineView(.animation(minimumInterval: 1 / 30, paused: reduceMotion)) { t in
                            let turn = reduceMotion ? 0.5 : (1 - cos(t.date.timeIntervalSinceReferenceDate * 2)) / 2
                            fill.frame(width: g.size.width * 0.3).offset(x: g.size.width * 0.7 * turn)
                        }
                    }
                }
                .padding(2)
                }
            }
            .overlay {
                if !marks.isEmpty { dividers }
            }
            .frame(height: 16)
    }
    private var dividers: some View {
        GeometryReader { g in
            ZStack(alignment: .leading) {
                ForEach(Array(marks.enumerated()), id: \.offset) { _, m in
                    let x = g.size.width * m
                    if skin.stone != nil {
                        HStack(spacing: 0) {
                            Rectangle().fill(skin.outline).frame(width: 2)
                            Rectangle().fill(skin.bevelLight).frame(width: 1)
                        }
                        .padding(.vertical, 2)
                        .offset(x: x - 1)
                    } else {
                        HStack(spacing: 0) {
                            Rectangle().fill(.white.opacity(0.75)).frame(width: 1.5)
                            Rectangle().fill(skin.bevelDark.opacity(0.35)).frame(width: 1)
                        }
                        .padding(.vertical, 2)
                        .offset(x: x - 1)
                    }
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .leading)
        }
        .allowsHitTesting(false)
    }
    /// The groove is full of light behind the rock; this is how much of it is open.
    private func lit(_ done: Double?) -> some View {
        GeometryReader { g in
            if let done {
                Rectangle().frame(width: max(g.size.height, g.size.width * done) + 8).offset(x: -8).blur(radius: 1.5)
            } else {
                TimelineView(.animation(minimumInterval: 1 / 30, paused: reduceMotion)) { t in
                    let turn = reduceMotion ? 0.5 : (1 - cos(t.date.timeIntervalSinceReferenceDate * 2)) / 2
                    LinearGradient(colors: [.clear, .black, .black, .clear], startPoint: .leading, endPoint: .trailing)
                        .frame(width: g.size.width * 0.4).offset(x: g.size.width * 0.6 * turn)
                }
            }
        }
        .padding(.vertical, -8)
    }
}

/// "Yes, this one is there."
struct PanelCheck: View {
    let skin: LauncherSkin
    var body: some View {
        Image(systemName: "checkmark").font(.system(size: 9, weight: .black)).foregroundStyle(skin.onMark)
            .frame(width: 18, height: 18)
            .background {
                if skin.stone != nil { Carved(.bead) }
                else { Circle().fill(down(skin.on)).overlay { Circle().strokeBorder(skin.outline, lineWidth: 1.5) } }
            }
    }
}

// MARK: Content

/// Title, optional line under it and content: every section starts the same way.
struct PanelPage<Content: View>: View {
    let skin: LauncherSkin
    let title: String
    var subtitle: String?
    @ViewBuilder var content: () -> Content
    var body: some View {
        VStack(alignment: .leading, spacing: 13) {
            if skin.centersTitles {
                VStack(spacing: 5) {
                    HStack(spacing: 14) { line; name(25).layoutPriority(1); line }
                    if let subtitle { Text(subtitle).font(skin.text(13)).fixedSize(horizontal: false, vertical: true) }
                }
                .multilineTextAlignment(.center).frame(maxWidth: .infinity)
            } else {
                VStack(alignment: .leading, spacing: 3) {
                    name(20)
                    if let subtitle { Text(subtitle).font(skin.text(13)).fixedSize(horizontal: false, vertical: true) }
                }
                .padding(.horizontal, 13).padding(.vertical, 9)
                .frame(maxWidth: .infinity, alignment: .leading)
                .background { Recess(skin: skin, fill: skin.strip, corner: 4) }
            }
            content()
        }
    }
    private func name(_ size: CGFloat) -> some View { Text(title).font(skin.heading(size)).foregroundStyle(skin.titleStyle).accessibilityAddTraits(.isHeader) }
    @ViewBuilder private var line: some View { if skin.stone != nil { Carved(.line).frame(height: 4) } }  // chiseled at both sides
}

extension LauncherSkin {
    fileprivate var titleStyle: AnyShapeStyle {
        if titleInk.isEmpty { return AnyShapeStyle(ink) }
        if stone == nil { return AnyShapeStyle(down(titleInk)) }
        return AnyShapeStyle(down(titleInk).shadow(.inner(color: .black.opacity(0.4), radius: 0.5, x: 0.5, y: 0.7)).shadow(.drop(color: .black.opacity(0.8), radius: 1.4, x: -0.6, y: -0.8)))  // gilded letters, cut in
    }
}

struct PanelCard<Content: View>: View {
    let skin: LauncherSkin
    var isList = false  // a list of things, not settings
    @ViewBuilder var content: () -> Content
    var body: some View {
        VStack(alignment: .leading, spacing: 0, content: content)
            .padding(.horizontal, 13).padding(.vertical, 9)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background { Recess(skin: skin, fill: isList ? skin.screen : skin.card, corner: skin.cardCorner) }
    }
}

/// A groove between two rows.
struct PanelDivider: View {
    let skin: LauncherSkin
    var body: some View {
        VStack(spacing: 0) { if skin.stone != nil { Carved(.line).frame(height: 3) } else { skin.outline.opacity(0.7).frame(height: 1); skin.bevelLight.frame(height: 1) } }.accessibilityHidden(true)
    }
}

/// A picture sunk into the panel.
struct PanelPicture<Content: View>: View {
    let skin: LauncherSkin
    @ViewBuilder var content: () -> Content
    var body: some View { if skin.stone != nil { opening } else { framed } }
    /// The slab is broken there, and it is seen through the hole.
    private var opening: some View {
        content().clipShape(Rectangle().inset(by: 3)).overlay { Carved(.opening) }.allowsHitTesting(false)
    }
    private var framed: some View {
        let shape = RoundedRectangle(cornerRadius: skin.cardCorner)
        return content().clipShape(shape)
            .overlay { shape.strokeBorder(skin.outline, lineWidth: 1.5) }
            .overlay { shape.inset(by: 1.5).stroke(LinearGradient(colors: [.black.opacity(0.45), .clear], startPoint: .top, endPoint: .center), lineWidth: 4).blur(radius: 2).clipShape(shape) }
            .background { shape.fill(skin.bevelLight).offset(x: 0.5, y: 1.5) }
            .allowsHitTesting(false)  // clipping hides what a filled image overflows, but it would still take the clicks of its neighbors
    }
}
