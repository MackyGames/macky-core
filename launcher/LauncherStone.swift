// Everything of the launcher carved in one rock, for a skin with `stone`. Each piece is a short list of cuts (a box or
// a ring, how deep, how worn its edge is); Metal turns it into a relief with one light from the upper left, its real
// shadows and the gold light that comes out of what is lit. It is the rock of the loading wall: same grain, same colors
// and same light as src/boot_screen/stone_shaders.hpp. Pieces are drawn once per size and kept in memory.
import Metal
import SwiftUI

/// How a skin made of stone reads. Without a copy of the game it looks the same: nothing here comes from its pictures.
struct StoneLook {
    var light: [Color]              // the light behind the rock, on what is cut through: top to bottom
    var frieze = true               // a Greek key along the panels
}

/// What can be carved. Sizes come from the view that shows it.
enum StonePiece: Hashable {
    case wall                       // the rock itself, behind everything
    case panel(frieze: Bool)        // a dressed slab that stands out of the wall
    case block, main                // buttons: raised; the main one has a thread of light around it
    case chosen                     // pushed into the rock, with light in a slot at its left
    case well                       // sunk: boxes, fields
    case flat                       // only its outline: nothing to press
    case groove(lit: Bool)          // sunk and round: switches, bars
    case knob                       // round and raised
    case medallion                  // the round main button
    case ring                       // around the medallion: how far it is
    case token(lit: Bool)           // a small round one, with light around it
    case bead                       // round, full of light
    case opening                    // a hole broken in the slab: what is behind shows through
    case line                       // a chiseled line

    /// Room around it for its shadow or its light.
    var outset: CGFloat {
        switch self {
        case .wall, .opening, .line, .well, .flat: 0
        case .panel: 14
        case .medallion: 18
        default: 7
        }
    }
}

// MARK: Cuts

private struct Cut {
    var box: SIMD4<Float>           // x, y, w, h
    var form: SIMD4<Float>          // corner, bevel, height (> 0 raised, < 0 sunk), how worn the edge is
    var face: SIMD4<Float>          // tone, grain, light, half width of a ring (0 = the whole box)
    var kind: SIMD4<Float>          // x: 0 box, 1 straight Greek key, 2 round Greek key, 3 hole

    init(_ r: CGRect, corner: CGFloat = 0, bevel: CGFloat = 2, height: CGFloat = 0, worn: CGFloat = 0, tone: CGFloat = 1, grain: CGFloat = 1, light: CGFloat = 0, ring: CGFloat = 0, kind: Float = 0) {
        func f(_ v: CGFloat) -> Float { Float(v) }
        box = [f(r.minX), f(r.minY), f(r.width), f(r.height)]
        form = [f(min(corner, min(r.width, r.height) / 2)), f(bevel), f(height), f(worn)]
        face = [f(tone), f(grain), f(light), f(ring)]
        self.kind = [kind, 0, 0, 0]
    }
}

extension StonePiece {
    /// The first cut is the body: outside it there is only shadow and light.
    fileprivate func cuts(_ size: CGSize) -> [Cut] {
        let all = CGRect(origin: .zero, size: size), round = size.height / 2
        func inner(_ by: CGFloat) -> CGRect { all.insetBy(dx: by, dy: by) }
        switch self {
        case .wall:
            return [Cut(inner(-40), tone: 0.86, grain: 1)]
        case .panel(let frieze):
            var c = [Cut(all, corner: 5, bevel: 4.5, height: 9, worn: 3.4, tone: 1.10, grain: 0.8),
                     Cut(inner(9), corner: 3, bevel: 2, height: -2.6, worn: 0.9, tone: 0.80, grain: 0.42)]
            if frieze {
                c.append(Cut(.init(x: 15, y: size.height - 29, width: size.width - 30, height: 14), height: -2.6, tone: 0.86, kind: 1))
                c.append(Cut(.init(x: 15, y: 15, width: size.width - 30, height: 14), height: -2.6, tone: 0.86, kind: 1))
            }
            return c
        case .block:
            return [Cut(all, corner: 4, bevel: 3, height: 4.2, worn: 1.6, tone: 1.06, grain: 0.42)]
        case .main:
            return [Cut(all, corner: 4, bevel: 3, height: 4.6, worn: 1.6, tone: 1.0, grain: 0.42),
                    Cut(inner(5.5), corner: 2.5, bevel: 1, height: -1.6, worn: 0.5, light: 1, ring: 0.9)]
        case .chosen:
            return [Cut(all, corner: 4, bevel: 3, height: -4.2, worn: 1.6, tone: 0.70, grain: 0.42),
                    Cut(.init(x: 6, y: 7, width: 3.6, height: max(6, size.height - 14)), corner: 1.8, bevel: 1, height: -1.5, worn: 0.8, light: 1.5)]
        case .well:
            return [Cut(all, corner: 4, bevel: 2.4, height: -3, worn: 1.4, tone: 0.60, grain: 0.34)]
        case .flat:
            return [Cut(inner(1.5), corner: 3, bevel: 1, height: -1.2, worn: 0.8, tone: 0.75, grain: 0.4, ring: 1)]
        case .groove(let lit):
            return [Cut(all, corner: round, bevel: 2.2, height: -3.4, worn: 1, tone: 0.42, grain: 0.4)]
                + (lit ? [Cut(inner(2.4), corner: round, bevel: 1.2, worn: 0.5, light: 1)] : [])
        case .knob:
            return [Cut(all, corner: round, bevel: 3.4, height: 4, worn: 0.8, tone: 1.22, grain: 0.4)]
        case .medallion:
            return [Cut(all, corner: round, bevel: 3, height: -4, worn: 1.6, tone: 0.5, grain: 0.5),
                    Cut(inner(2.6), corner: round, bevel: 1, height: 0, worn: 0.5, light: 1.4, ring: 1.3),   // light all around it
                    Cut(inner(5.4), corner: round, bevel: 3.2, height: 7, worn: 1.4, tone: 1.24, grain: 0.42),
                    Cut(inner(8.6), height: -1.6, kind: 2),
                    Cut(inner(17), corner: round, bevel: 2, height: -2.8, worn: 0.7, tone: 0.50, grain: 0.36)]
        case .ring:
            return [Cut(inner(2.6), corner: round, bevel: 1, height: -1, worn: 0.5, light: 1, ring: 2.2)]
        case .token(let lit):
            return [Cut(all, corner: round, bevel: 3, height: 3.6, worn: 1, tone: 0.98, grain: 0.42)]
                + (lit ? [Cut(inner(3.6), corner: round, bevel: 1, height: -1.4, worn: 0.4, light: 1, ring: 1)] : [])
        case .bead:
            return [Cut(all, corner: round, bevel: 2, height: -3, worn: 0.8, tone: 0.5, grain: 0.4),
                    Cut(inner(2), corner: round, bevel: 1, worn: 0.4, light: 1)]
        case .opening:
            return [Cut(all, corner: 3, bevel: 2, tone: 0.70, grain: 0.34),
                    Cut(inner(5), corner: 5, bevel: 4.5, height: -11, worn: 9, kind: 3)]
        case .line:
            return [Cut(all, bevel: size.height / 2, height: -size.height * 0.7, tone: 0.7, grain: 0.3)]
        }
    }
}

// MARK: The mason

@MainActor final class StoneMason {
    static let shared = StoneMason()
    private let device: MTLDevice?, queue: MTLCommandQueue?, pipeline: MTLComputePipelineState?
    private var done: [Key: CGImage] = [:], order: [Key] = []
    private struct Key: Hashable { let piece: StonePiece; let width: Int, height: Int, x: Int, y: Int, scale: CGFloat }

    private init() {
        let device = MTLCreateSystemDefaultDevice(), options = MTLCompileOptions()
        options.mathMode = .safe
        self.device = device
        queue = device?.makeCommandQueue()
        let kernel = try? device?.makeLibrary(source: stoneShader, options: options).makeFunction(name: "carve")
        pipeline = kernel.flatMap { try? device?.makeComputePipelineState(function: $0) }
    }

    /// `at`: where it is in the rock, so that neighbors do not have the same veins.
    func carve(_ piece: StonePiece, size: CGSize, at: CGPoint, scale: CGFloat) -> CGImage? {
        guard let device, let queue, let pipeline, size.width >= 1, size.height >= 1 else { return nil }
        let out = piece.outset, w = Int(((size.width + 2 * out) * scale).rounded()), h = Int(((size.height + 2 * out) * scale).rounded())
        let key = Key(piece: piece, width: w, height: h, x: Int(at.x), y: Int(at.y), scale: scale)
        if let ready = done[key] { return ready }
        var cuts = piece.cuts(size)
        var about: [SIMD4<Float>] = [[Float(at.x), Float(at.y), Float(out), Float(1 / scale)], [Float(size.width), Float(size.height), Float(cuts.count), piece == .wall ? 1 : 0]]
        let row = w * 4
        guard let pixels = device.makeBuffer(length: row * h, options: .storageModeShared), let commands = queue.makeCommandBuffer(), let e = commands.makeComputeCommandEncoder() else { return nil }
        var width = UInt32(w)
        e.setComputePipelineState(pipeline)
        e.setBuffer(pixels, offset: 0, index: 0)
        e.setBytes(&about, length: 32, index: 1)
        e.setBytes(&cuts, length: MemoryLayout<Cut>.stride * cuts.count, index: 2)
        e.setBytes(&width, length: 4, index: 3)
        e.dispatchThreads(.init(width: w, height: h, depth: 1), threadsPerThreadgroup: .init(width: 16, height: 16, depth: 1))
        e.endEncoding()
        commands.commit()
        commands.waitUntilCompleted()
        guard commands.status == .completed, let data = CFDataCreate(nil, pixels.contents().assumingMemoryBound(to: UInt8.self), row * h), let provider = CGDataProvider(data: data),
              let image = CGImage(width: w, height: h, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: row, space: CGColorSpace(name: CGColorSpace.sRGB)!,
                                  bitmapInfo: .init(rawValue: CGImageAlphaInfo.premultipliedLast.rawValue), provider: provider, decode: nil, shouldInterpolate: true, intent: .defaultIntent) else { return nil }
        done[key] = image
        order.append(key)
        if order.count > 160 { done[order.removeFirst()] = nil }
        return image
    }
}

/// A carved piece as big as its place.
struct Carved: View {
    let piece: StonePiece
    var at = CGPoint.zero
    @Environment(\.displayScale) private var scale
    init(_ piece: StonePiece, at: CGPoint = .zero) { self.piece = piece; self.at = at }
    var body: some View {
        GeometryReader { g in
            let out = piece.outset
            // Other sizes are other places of the rock, so two buttons are never the same stone.
            let place = CGPoint(x: at.x + (g.size.width * 7).truncatingRemainder(dividingBy: 613), y: at.y + (g.size.width * 13).truncatingRemainder(dividingBy: 487))
            if let image = StoneMason.shared.carve(piece, size: g.size, at: place, scale: scale) {
                Image(decorative: image, scale: scale).resizable()
                    .frame(width: g.size.width + 2 * out, height: g.size.height + 2 * out).offset(x: -out, y: -out)
            }
        }
        .allowsHitTesting(false).accessibilityHidden(true)
    }
}

/// A symbol cut through the rock: the light comes out of it.
struct CutThrough<Content: View>: View {
    let stone: StoneLook
    var glow: CGFloat = 8
    var depth: CGFloat = 1
    @ViewBuilder let content: () -> Content
    var body: some View {
        let light = LinearGradient(colors: stone.light, startPoint: .top, endPoint: .bottom)
        content().foregroundStyle(light.shadow(.inner(color: .black.opacity(0.6), radius: 1.2 * depth, x: depth, y: 1.6 * depth)))
            .background { content().foregroundStyle(stone.light.last ?? .orange).blur(radius: glow).opacity(glow < 8 ? 0.45 : 1) }
            .background { content().foregroundStyle(.black.opacity(0.75)).offset(x: -0.8, y: -1).blur(radius: 0.6) }
    }
}

/// The same symbol only carved: no light comes out of it.
struct Engraved<Content: View>: View {
    @ViewBuilder let content: () -> Content
    var body: some View {
        content().foregroundStyle(Color(white: 0.07).opacity(0.62).shadow(.inner(color: .black.opacity(0.8), radius: 1.4, x: 1.2, y: 1.8)))
            .background { content().foregroundStyle(.white.opacity(0.30)).offset(x: 0.8, y: 1).blur(radius: 0.3) }
    }
}

/// A step: a stone with its number, with light around it while it is the one in hand, full of light when done.
struct StoneBadge: View {
    let skin: LauncherSkin, number: Int, state: PrepareRun.RowState, side: CGFloat
    var body: some View {
        ZStack {
            Carved(state == .done ? .bead : .token(lit: state != .waiting))
            switch state {
            case .done: Image(systemName: "checkmark").font(.system(size: 12, weight: .black)).foregroundStyle(skin.onMark)
            case .failed: Image(systemName: "exclamationmark").font(.system(size: 13, weight: .black)).foregroundStyle(skin.accent)
            default: Text(verbatim: "\(number)").font(skin.heading(side > 30 ? 16 : 14)).foregroundStyle(state == .now ? skin.accent : skin.onButton)
            }
        }
        .frame(width: side, height: side)
    }
}

// MARK: Shader

private let stoneShader = """
#include <metal_stdlib>
using namespace metal;
struct Cut { float4 box, form, face, kind; };

// ---- The rock: the same noise and heights as the loading wall (stone_shaders.hpp). Change them together. ----
static float hash1(float2 p) { p = fract(p * float2(123.34, 456.21)); p += dot(p, p + 45.32); return fract(p.x * p.y); }
static float2 hash2(float2 p) { return float2(hash1(p), hash1(p + 17.17)); }
static float vnoise(float2 p) {
    float2 i = floor(p), f = fract(p); f = f * f * (3 - 2 * f);
    return mix(mix(hash1(i), hash1(i + float2(1, 0)), f.x), mix(hash1(i + float2(0, 1)), hash1(i + 1), f.x), f.y);
}
static float fbm(float2 p, int n) {
    float v = 0, a = .5; float2x2 r = float2x2(.8, .6, -.6, .8);
    for (int i = 0; i < n; ++i) { v += a * vnoise(p); p = r * p * 2.03 + 3.1; a *= .5; }
    return v;
}
static float pits(float2 p) {
    float2 i = floor(p), f = fract(p); float d = 1;
    for (int y = -1; y <= 1; ++y) for (int x = -1; x <= 1; ++x) {
        float2 g = float2(x, y), h = hash2(i + g);
        d = min(d, length(g + h - f) / (.18 + .5 * h.x * h.y));
    }
    return 1 - smoothstep(.35, 1., d);
}
static float grain(float2 p) {
    float h = fbm(p * 1.7 + 4.7, 4) * .10;
    float r = abs(fbm(p * 5.1 + 9.2, 5) * 2 - 1); h += r * .010;
    h += fbm(p * float2(30, 52), 4) * .0040;
    float chip = fbm(p * 7.3 + 50, 3); h -= smoothstep(.56, .70, chip) * .0050 * (.6 + .8 * fbm(p * 60, 2));
    return h - pits(p * 19) * .0011 * smoothstep(.4, .7, fbm(p * 4 + 80, 3)) - pits(p * 47 + 3.3) * .0008;
}
static float meander(float2 uv) {
    const uint rows[7] = {0xFF, 0x80, 0xBE, 0xA2, 0xBA, 0x82, 0xFE};
    float2 c = float2(fract(uv.x) * 8, uv.y * 7) - .5; float2 i = floor(c), f = smoothstep(.25, .75, fract(c)); float v[4];
    for (int k = 0; k < 4; ++k) {
        int x = (int(i.x) + (k & 1) + 8) % 8, y = int(i.y) + (k >> 1);
        v[k] = (y < 0 || y > 6) ? 0. : float((rows[y] >> (7 - x)) & 1);
    }
    return mix(mix(v[0], v[1], f.x), mix(v[2], v[3], f.x), f.y);
}

// ---- Cuts. Everything here is in points. ----
static float sdf(constant Cut& c, float2 p, float worn) {
    float2 q = abs(p - c.box.xy - c.box.zw * .5) - c.box.zw * .5 + c.form.x;
    float d = length(max(q, 0.)) + min(max(q.x, q.y), 0.) - c.form.x + worn * c.form.w;
    return c.face.w > 0 ? abs(d) - c.face.w : d;
}
// How much of a cut there is at a point: 0 outside, 1 past its bevel.
static float inside(constant Cut& c, float2 p, float worn) {
    if (c.kind.x == 1) { // a whole number of keys, so that it ends as it begins
        float h = c.box.w, unit = h * 8 / 7, n = max(1., round(c.box.z / unit));
        float2 uv = (p - c.box.xy) / float2(c.box.z / n, h);
        return uv.x < 0 || uv.x > n ? 0. : meander(uv);
    }
    if (c.kind.x == 2) {
        float2 d = p - c.box.xy - c.box.zw * .5; float r = c.box.z * .5, h = 7, n = round((r - h * .5) * 6.2832 / (h * 8 / 7));
        return meander(float2((atan2(d.y, d.x) / 6.2832 + .5) * n, (r - length(d)) / h));
    }
    return smoothstep(0., 1., saturate(-sdf(c, p, worn) / c.form.y));
}
static float wear(float2 rock) { return fbm(rock * .11, 3) - .5 + .9 * smoothstep(.60, .74, fbm(rock * .045 + 9, 3)); }
static float height(constant Cut* c, int n, float2 p, float worn) {
    float h = 0;
    for (int i = 0; i < n; ++i) h += c[i].form.z * inside(c[i], p, worn);
    return h;
}

kernel void carve(device uchar4* out [[buffer(0)]], constant float4* about [[buffer(1)]], constant Cut* c [[buffer(2)]], constant uint& width [[buffer(3)]],
                  uint2 id [[thread_position_in_grid]]) {
    float px = about[0].w; int n = int(about[1].z); bool wall = about[1].w > 0;
    float2 p = (float2(id) + .5) * px - about[0].z, rock = p + about[0].xy, w = rock / 600; // the wall is 1 high in a window of 600
    float worn = wear(rock), h = height(c, n, p, worn), e = .5;

    float tone = 1, rough = 1, light = 0, spill = 0, hole = 0;
    for (int i = 0; i < n; ++i) {
        float k = inside(c[i], p, worn);
        if (c[i].kind.x == 3) hole = smoothstep(px, -px, sdf(c[i], p, worn) + 1.5);
        if (c[i].kind.x == 1 || c[i].kind.x == 2) { tone *= mix(1., .72, k); continue; }
        if (c[i].face.z > 0) {
            float d = sdf(c[i], p, worn);
            light = max(light, smoothstep(px * .7, -px * .7, d) * min(c[i].face.z, 1.));
            spill += c[i].face.z * exp(-max(d, 0.) / 6.);
        } else { tone = mix(tone, c[i].face.x, k); rough = mix(rough, c[i].face.y, k); light *= 1 - k * step(0., c[i].form.z) * step(1., float(i)); }
    }

    // The relief: the cuts and the rock's own grain.
    float2 g = float2(height(c, n, p + float2(e, 0), wear(rock + float2(e, 0))) - height(c, n, p - float2(e, 0), wear(rock - float2(e, 0))),
                      height(c, n, p + float2(0, e), wear(rock + float2(0, e))) - height(c, n, p - float2(0, e), wear(rock - float2(0, e)))) / (2 * e);
    float ew = e / 600, g0 = grain(w);
    float2 gg = float2(grain(w + float2(ew, 0)) - g0, grain(w + float2(0, ew)) - g0) / ew;
    float3 normal = normalize(float3(-gg * 1.15 * rough - g * .85, 1)), sun = normalize(float3(-.50, -.72, .62));
    float diffuse = saturate(dot(normal, sun)), shine = pow(saturate(dot(normal, normalize(sun + float3(0, 0, 1)))), 22.) * .10;

    // Its shadow, following the light over the cuts.
    float shade = 0;
    for (int i = 1; i <= 14; ++i) {
        float t = float(i) * .9; float2 q = p + normalize(sun.xy) * t;
        shade = max(shade, saturate((height(c, n, q, wear(rock + normalize(sun.xy) * t)) - h - t * .62) * .55));
    }

    float s = fbm(w * 3.1 + 20, 6) * .6 + fbm(w * 24 + 7, 4) * .28 + hash1(w * 911) * .12;
    s -= (1 - smoothstep(0., .035, abs(fbm(w * 1.9 + fbm(w * 4, 4) * .6 + 31, 5) - .5))) * .16;
    float cavity = pits(w * 47 + 3.3) * .35 + smoothstep(.56, .70, fbm(w * 7.3 + 50, 3)) * .35;
    float3 base = mix(float3(.255, .232, .208), float3(.560, .515, .450), smoothstep(.22, .82, mix(.52, s, .35 + .65 * rough))) * (1 - cavity * .45 * rough) * tone;
    float3 color = base * (.20 + 1.12 * diffuse * (1 - .72 * shade)) + shine * (1 - shade);

    // The light behind the rock.
    float flow = fbm(float2(rock.x * .045, rock.y * .1), 3);
    float3 gold = mix(float3(.96, .62, .22), float3(1., .90, .62), smoothstep(.25, .75, flow));
    color += base * gold * min(spill, 2.) * .62 * (1 - light);
    color = mix(color, gold, light);

    float body = wall ? 1. : smoothstep(px * .7, -px * .7, sdf(c[0], p, worn)), alpha = body;
    float dark = shade * .62;                                   // on what is under it
    float glow = min(spill, 1.6) * .30 * smoothstep(1., .1, max(sdf(c[0], p, worn), 0.) / max(about[0].z, 1.)); // gone before the picture ends
    float3 under = gold * glow; float underA = 1 - (1 - dark) * (1 - glow);
    if (c[0].form.z < 0 || c[0].face.w > 0) underA = glow;      // a sunk piece throws no shadow out of it
    color = mix(under, saturate(color), body); alpha = mix(underA, 1., body);
    if (hole > 0) { color *= 1 - hole; alpha = mix(alpha, shade * .8, hole); }
    if (wall) { float2 v = p / about[1].xy - .5; color *= 1 - dot(v, v) * .95; }
    float4 result = float4(min(color, alpha), alpha);
    out[id.y * width + id.x] = uchar4(saturate(result) * 255 + .5);
}
"""
