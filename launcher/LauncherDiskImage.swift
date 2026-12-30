// The window of the .dmg a new player opens: the game's logo and two places with an arrow between them, drawn with the
// game's own skin. `<launcher> --disk-image <folder>` leaves background.png, background@2x.png and volume.iconset there and
// prints where the icons go; tools/macky_cli/release.py makes the .dmg with them. No words: it is one picture for every language, and
// Finder already writes the names of the app and of the Applications folder in the player's own.
import SwiftUI

enum DiskImageLayout {
    static let size = CGSize(width: 660, height: 420), icon: CGFloat = 128, text: CGFloat = 13
    static let app = CGPoint(x: 172, y: 256), applications = CGPoint(x: 488, y: 256)
    static let well = CGSize(width: 176, height: 184)
    static let label: CGFloat = 83                      // from the middle of the icon to the middle of its name

    static var json: String {
        func p(_ v: CGPoint) -> String { "[\(Int(v.x)), \(Int(v.y))]" }
        return "{\"size\": [\(Int(size.width)), \(Int(size.height))], \"icon\": \(Int(icon)), \"text\": \(Int(text)), \"app\": \(p(app)), \"applications\": \(p(applications))}"
    }
}

/// The colors of that window for a game whose launcher counts on pictures of the player's copy: here there is none.
struct DiskImageLook {
    var backdrop: [Color], arrow: [Color]               // top to bottom
    var well: Color, edge: Color                        // the place of an icon and its outline
    /// Under the names. Finder writes them in black or in white, so it needs 4.5:1 with both: a luminance of 0.18.
    var plate: Color
}

struct DiskImageBackground: View {
    typealias At = DiskImageLayout
    let skin: LauncherSkin

    var body: some View {
        ZStack {
            if let look = skin.diskImage { LinearGradient(colors: look.backdrop, startPoint: .top, endPoint: .bottom) } else { Backdrop(skin: skin) }
            if skin.stone != nil { Carved(.panel(frieze: skin.stone?.frieze == true)).padding(14) }
            Logo(skin: skin, textSize: 40).foregroundStyle(skin.ink).frame(width: 330, height: skin.stone == nil ? 140 : 84).position(x: At.size.width / 2, y: skin.stone == nil ? 90 : 100)
            place(At.app)
            place(At.applications)
            arrow.position(x: At.size.width / 2, y: At.app.y)
        }
        .frame(width: At.size.width, height: At.size.height)
        .clipped()
    }

    /// A sunk place for an icon, with a plate for its name. Finder writes the name in black or in white depending on the
    /// Mac, and nobody can choose: on this gray both have 4.5:1 (knowledge/macos-games/disk-image-installer.md).
    @ViewBuilder private func place(_ at: CGPoint) -> some View {
        Group {
            if skin.stone != nil { Carved(.well) } else {
                let shape = RoundedRectangle(cornerRadius: skin.cardCorner)
                shape.fill(skin.diskImage?.well ?? skin.card).overlay { shape.stroke(skin.diskImage?.edge ?? skin.outline, lineWidth: 1) }
            }
        }
        .frame(width: At.well.width, height: At.well.height).position(x: at.x, y: at.y + 12)
        RoundedRectangle(cornerRadius: 4).fill(skin.diskImage?.plate ?? Color(red: 0.49, green: 0.455, blue: 0.41))
            .frame(width: At.well.width - 16, height: 22).position(x: at.x, y: at.y + At.label)
    }

    @ViewBuilder private var arrow: some View {
        let shape = Image(systemName: "arrow.right").font(.system(size: 76, weight: .heavy))
        if let stone = skin.stone { CutThrough(stone: stone, glow: 9, depth: 1.4) { shape } } else {
            shape.foregroundStyle(LinearGradient(colors: skin.diskImage?.arrow ?? [skin.accent], startPoint: .top, endPoint: .bottom))
        }
    }
}

/// The icon of the mounted volume: the drive macOS gives every disk image, untouched, with the app's icon on it, so it
/// reads as a disk first and as this game after. The drive is read from the Mac that makes the .dmg; it is not in the repo.
struct VolumeIcon: View {
    static let drive = "/System/Library/Extensions/IOStorageFamily.kext/Contents/Resources/Removable.icns"
    let drive: NSImage, app: NSImage
    let side: CGFloat                                   // in points of the finished icon

    var body: some View {
        let icon = side * (side <= 32 ? 0.77 : 0.68)    // with the margin every icon has; bigger when small, or it cannot be told
        ZStack {
            Image(nsImage: drive).resizable().interpolation(.high)
            // Only the tile: the shadow that macOS leaves around an app's icon stays out. It covers the arrow of the drive.
            Image(nsImage: app).resizable().interpolation(.high).frame(width: icon, height: icon)
                .mask { RoundedRectangle(cornerRadius: icon * 0.18, style: .continuous).frame(width: icon * 0.805, height: icon * 0.805) }
                .offset(y: -side * 0.053)
        }
        .frame(width: side, height: side)
    }
}

extension GameLauncher {
    func drawDiskImage(_ skin: LauncherSkin, to folder: String) -> Bool {
        try? FileManager.default.createDirectory(atPath: folder, withIntermediateDirectories: true)
        func draw(_ view: some View, _ scale: CGFloat, _ name: String) -> Bool {
            let renderer = ImageRenderer(content: view.environment(\.displayScale, scale))
            renderer.scale = scale
            guard let picture = renderer.cgImage, let png = NSBitmapImageRep(cgImage: picture).representation(using: .png, properties: [:]) else { return false }
            return (try? png.write(to: URL(filePath: "\(folder)/\(name).png"))) != nil
        }
        let window = DiskImageBackground(skin: skin)
        guard draw(window, 1, "background"), draw(window, 2, "background@2x") else { return false }
        // Without one of the two the volume keeps the plain one.
        if let app = Bundle.main.image(forResource: Bundle.main.object(forInfoDictionaryKey: "CFBundleIconFile") as? String ?? "AppIcon"),
           let drive = NSImage(contentsOfFile: VolumeIcon.drive) {
            try? FileManager.default.createDirectory(atPath: folder + "/volume.iconset", withIntermediateDirectories: true)
            for side in [16, 32, 128, 256, 512] {
                for (scale, end) in [(1, ""), (2, "@2x")] {
                    guard draw(VolumeIcon(drive: drive, app: app, side: CGFloat(side)), CGFloat(scale), "volume.iconset/icon_\(side)x\(side)\(end)") else { return false }
                }
            }
        }
        print(DiskImageLayout.json)
        return true
    }
}
