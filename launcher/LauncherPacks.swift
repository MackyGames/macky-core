// The expansions of a game, each on its own tablet, for a game with a few of them (`packsAtHome`). What the player has
// is lit from behind the rock and says so; the rest is only carved.
import SwiftUI

struct PackTablets: View {
    let model: GameModel, skin: LauncherSkin
    let copy: GameCopy?

    static func summary(_ model: GameModel, _ copy: GameCopy?) -> String {
        copy?.packsUnknown != false ? model.t("packs_ask_store") : model.t("packs_owned", copy?.packs.count ?? 0, model.game.packs.count)
    }

    var body: some View {
        VStack(spacing: 12) {  // the first group is the big one
            ForEach(Array(model.packGroups.enumerated()), id: \.element) { row, group in
                HStack(spacing: 12) {
                    ForEach(model.game.packs.filter { $0.group == group }) { tablet($0, tall: row == 0) }
                }
                .frame(maxHeight: row == 0 ? .infinity : 92)
            }
        }
    }

    private func tablet(_ pack: GamePack, tall: Bool) -> some View {
        let known = copy?.packsUnknown == false, on = known && copy?.packs.contains(pack.id) == true
        let layout = tall ? AnyLayout(VStackLayout(spacing: 10)) : AnyLayout(HStackLayout(spacing: 14))
        return layout {
            GeometryReader { g in symbol(pack, min(g.size.width, g.size.height), on).frame(maxWidth: .infinity, maxHeight: .infinity) }
                .frame(maxWidth: tall ? .infinity : 62)
            VStack(alignment: tall ? .center : .leading, spacing: 4) {
                Text(pack.name).font(skin.heading(tall ? 16 : 14)).lineLimit(2).minimumScaleFactor(0.85)
                if known { state(on) }
            }
            .multilineTextAlignment(tall ? .center : .leading)
            .frame(maxWidth: .infinity, alignment: tall ? .center : .leading)
        }
        .padding(.horizontal, 14).padding(.vertical, tall ? 18 : 14)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background { Carved(.well) }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(known ? "\(pack.name), \(model.t(on ? "pack_on" : "pack_off"))" : pack.name)
    }
    @ViewBuilder private func symbol(_ pack: GamePack, _ side: CGFloat, _ on: Bool) -> some View {
        let icon = model.game.packIcon(model.art, pack, side)
        if on, let stone = skin.stone { CutThrough(stone: stone, glow: 10, depth: side > 80 ? 2 : 1) { icon } } else { Engraved { icon } }
    }
    private func state(_ on: Bool) -> some View {
        HStack(spacing: 5) {
            Image(systemName: on ? "checkmark.circle.fill" : "lock.fill").font(.system(size: 12, weight: .bold)).foregroundStyle(on ? skin.accent : skin.ink)
            Text(model.t(on ? "pack_on" : "pack_off")).font(skin.text(13))
        }
    }
}
