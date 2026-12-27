#pragma once

// Metal shaders of StoneScreen, compiled once when the screen is created.

namespace macky::boot_screen::stone {

inline constexpr const char* kShaders = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Uniforms {
    float4 bar;        // x, y, w, h of the groove, in wall units (height of the window = 1)
    float4 seg[16];    // start, end, fill, kind (0 waiting, 1 done, 2 active with a count, 3 active without one, 4 failed)
    float2 origin;     // where the wall was hit
    float aspect, px;  // size of a pixel in wall units
    float progress, time, opening; // opening: seconds since Open(), < 0 = closed
    float breath;      // 0..1, slow light while nothing can be counted
    float hero_aspect, hero_ready, hero_alpha, calm;
    float text_top, text_height, pt; // pt: a point in wall units
    int segments;
};
struct Vertex { packed_float3 p; packed_float2 n; uint shard; };
struct Piece { float4 offset; float4 axis; float2 center; float2 tilt; float fade; float hidden; float2 pad; };
struct Crack { float2 a, b; float ta, tb, width; };

// ---- noise ----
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
static float boxSdf(float2 p, float4 r, float rad) {
    float2 q = abs(p - r.xy - r.zw * .5) - r.zw * .5 + rad;
    return length(max(q, 0.)) + min(max(q.x, q.y), 0.) - rad;
}
// Greek key, one unit is 8 x 7 cells.
static float meander(float2 uv) {
    const uint rows[7] = {0xFF, 0x80, 0xBE, 0xA2, 0xBA, 0x82, 0xFE};
    float2 c = float2(fract(uv.x) * 8, uv.y * 7) - .5; float2 i = floor(c), f = smoothstep(.25, .75, fract(c)); float v[4];
    for (int k = 0; k < 4; ++k) {
        int x = (int(i.x) + (k & 1) + 8) % 8, y = int(i.y) + (k >> 1);
        v[k] = (y < 0 || y > 6) ? 0. : float((rows[y] >> (7 - x)) & 1);
    }
    return mix(mix(v[0], v[1], f.x), mix(v[2], v[3], f.x), f.y);
}
static float segmentGap(constant Uniforms& u, float x) { // 1 on the stone left between two stages
    float g = 0;
    for (int i = 1; i < u.segments; ++i) g = max(g, 1 - smoothstep(u.pt * 1.0, u.pt * 1.9, abs(x - (u.bar.x + u.bar.z * u.seg[i].x))));
    return g;
}
static float carvedBand(float2 p, constant Uniforms& u, float y0, float h) {
    float in = smoothstep(0., u.pt, p.y - y0) * smoothstep(0., u.pt, y0 + h - p.y);
    float key = meander(float2((p.x - u.aspect * .5) / (h * .62 * 8 / 7), (p.y - y0 - h * .19) / (h * .62)));
    float lines = max(1 - smoothstep(u.pt * .7, u.pt * 1.5, abs(p.y - y0)), 1 - smoothstep(u.pt * .7, u.pt * 1.5, abs(p.y - y0 - h)));
    return max(in * key, lines);
}
static float wallHeight(float2 p, constant Uniforms& u) {
    float h = fbm(p * 1.7 + 4.7, 4) * .10;
    float r = abs(fbm(p * 5.1 + 9.2, 5) * 2 - 1); h += r * .010;
    h += fbm(p * float2(30, 52), 4) * .0040;
    float chip = fbm(p * 7.3 + 50, 3); h -= smoothstep(.56, .70, chip) * .0050 * (.6 + .8 * fbm(p * 60, 2));
    h -= pits(p * 19) * .0011 * smoothstep(.4, .7, fbm(p * 4 + 80, 3)) + pits(p * 47 + 3.3) * .0008;
    float groove = 1 - smoothstep(-u.pt * 1.6, u.pt * .4, boxSdf(p, u.bar, u.bar.w * .35));
    h -= groove * (1 - segmentGap(u, p.x)) * .0062;
    h -= (carvedBand(p, u, u.pt * 12, u.pt * 32) + carvedBand(p, u, 1 - u.pt * 38, u.pt * 30)) * .0046;
    return h;
}

// Stone (normal.xy, tone, cavity) and cracks (distance, when), once per size.
kernel void bake(texture2d<float, access::write> stone [[texture(0)]], texture2d<float, access::write> cracks [[texture(1)]],
                 constant Uniforms& u [[buffer(0)]], constant Crack* c [[buffer(1)]], constant uint& n [[buffer(2)]],
                 uint2 id [[thread_position_in_grid]]) {
    float2 p = (float2(id) + .5) * u.px;
    float e = u.pt * .5, h = wallHeight(p, u);
    float2 g = float2(wallHeight(p + float2(e, 0), u) - h, wallHeight(p + float2(0, e), u) - h) / e;
    float tone = fbm(p * 3.1 + 20, 6) * .6 + fbm(p * 24 + 7, 4) * .28 + hash1(p * 911) * .12;
    float cavity = pits(p * 47 + 3.3) * .35 + smoothstep(.56, .70, fbm(p * 7.3 + 50, 3)) * .35;
    float vein = 1 - smoothstep(0., .035, abs(fbm(p * 1.9 + fbm(p * 4, 4) * .6 + 31, 5) - .5));
    stone.write(float4(g, tone - vein * .16, cavity), id);
    float best = 1e9; float3 r = float3(1, 9, 1);
    for (uint i = 0; i < n; ++i) {
        float2 ab = c[i].b - c[i].a, ap = p - c[i].a;
        float t = saturate(dot(ap, ab) / max(dot(ab, ab), 1e-12)), d = length(ap - ab * t), w = mix(c[i].ta, c[i].tb, t);
        if (d + w * .0025 < best) { best = d + w * .0025; r = float3(d, w, c[i].width); }
    }
    cracks.write(float4(r, 0), id);
}

struct Full { float4 pos [[position]]; float2 uv; };
vertex Full fullVertex(uint i [[vertex_id]]) {
    float2 p = float2((i << 1) & 2, i & 2); return {float4(p * 2 - 1, 0, 1) * float4(1, -1, 1, 1), p};
}
struct Stone { float4 pos [[position]]; float2 rest; float3 normal; float side; float depth; float fade [[flat]]; float2 tilt [[flat]]; };

vertex Stone stoneVertex(uint i [[vertex_id]], const device Vertex* v [[buffer(0)]], constant Uniforms& u [[buffer(1)]],
                         const device Piece* pieces [[buffer(2)]]) {
    Vertex a = v[i]; Piece s = pieces[a.shard]; Stone o;
    float2 rest = float2(a.p[0], a.p[1]);
    float3 q = float3(rest - s.center, a.p[2]), k = s.axis.xyz;
    float ca = cos(s.axis.w), sa = sin(s.axis.w);
    auto turn = [&](float3 x) { return x * ca + cross(k, x) * sa + k * dot(k, x) * (1 - ca); };
    float3 w = turn(q) + s.offset.xyz + float3(s.center, 0);
    o.side = length(float2(a.n[0], a.n[1]));
    o.normal = turn(o.side > .5 ? float3(a.n[0], a.n[1], 0) : float3(0, 0, 1));
    float persp = 1 / max(1 - w.z * .5, .05);
    float2 c = float2(u.aspect * .5, .5), xy = (w.xy - c) * persp + c;
    o.pos = float4(xy.x / u.aspect * 2 - 1, 1 - xy.y * 2, clamp(.5 - w.z * .2, 0., 1.), 1);
    if (s.hidden > .5) o.pos = float4(2, 2, 2, 1);
    o.rest = rest; o.depth = a.p[2]; o.fade = s.fade; o.tilt = s.tilt;
    return o;
}

static float crackOpen(float3 cr, constant Uniforms& u, float rough, thread float& width) {
    float reach = u.progress + max(u.opening, 0.) * 3.;
    float a = reach - cr.y;
    width = (smoothstep(0., .55, a) * .0044 * cr.z + .0006) * smoothstep(0., .04, a);
    float d = cr.x + (rough - .5) * .0016 * smoothstep(0., .3, a);
    return a <= 0 ? 0. : 1 - smoothstep(width - u.px * .7, width + u.px * .7, d);
}
static float2 heroUv(float2 p, constant Uniforms& u) { // cover
    float2 uv = p / float2(u.aspect, 1) - .5;
    uv *= u.aspect > u.hero_aspect ? float2(1, u.hero_aspect / u.aspect) : float2(u.aspect / u.hero_aspect, 1);
    return uv + .5;
}
constexpr sampler smp(filter::linear, mip_filter::linear, address::clamp_to_edge);

// The light behind the wall: the colour of the image itself, pushed towards gold.
static float3 lightAt(float2 p, constant Uniforms& u, texture2d<float> hero) {
    float3 gold = float3(1., .74, .36);
    float3 h = hero.sample(smp, heroUv(p, u), level(6)).rgb;
    float3 c = mix(gold, h / max(max(h.r, max(h.g, h.b)), .25), .42 * u.hero_ready);
    float core = exp(-dot(p - u.origin, p - u.origin) * 5.5);
    return mix(c, float3(1, .93, .74), core * .55);
}
static float power(constant Uniforms& u) {
    float o = max(u.opening, 0.);
    float burst = smoothstep(0., .45, o) * (1 - smoothstep(.5, 1.7, o)); // one single swell
    return (.62 + .38 * u.progress) * (1 + .16 * (u.breath - .5)) * (1 - .55 * smoothstep(.1, 1.2, o)) + burst * .12;
}

// Quarter size: only what shines. The wall is black and hides the light.
fragment float4 lightBack(Full in [[stage_in]], constant Uniforms& u [[buffer(0)]], texture2d<float> hero [[texture(2)]]) {
    float2 p = in.uv * float2(u.aspect, 1);
    float fall = .35 + .65 * exp(-length(p - u.origin) * 2.2);
    float gone = 1 - smoothstep(.9, 2.0, u.opening);
    return float4(lightAt(p, u, hero) * power(u) * fall * gone, 1);
}
fragment float4 lightStone(Stone in [[stage_in]], constant Uniforms& u [[buffer(0)]], texture2d<float> stone [[texture(0)]],
                           texture2d<float> cracks [[texture(1)]], texture2d<float> hero [[texture(2)]]) {
    float2 uv = in.rest / float2(u.aspect, 1); float w;
    float open = in.side > .5 ? 0. : crackOpen(cracks.sample(smp, uv).xyz, u, stone.sample(smp, uv).z, w);
    // Thin cracks are thinner than a pixel here: count the light they let through, not only the ones hit.
    float3 cr = cracks.sample(smp, uv).xyz; float a = u.progress + max(u.opening, 0.) * 3. - cr.y;
    if (in.side < .5 && a > 0) open = max(open, saturate(w / (u.px * 5)) * (1 - smoothstep(0., u.px * 5, cr.x)));
    return float4(lightAt(in.rest, u, hero) * power(u) * open, 1);
}
// Light travelling away from the impact point.
fragment float4 rays(Full in [[stage_in]], constant Uniforms& u [[buffer(0)]], constant float2& reach [[buffer(1)]],
                     texture2d<float> src [[texture(0)]]) {
    float2 o = u.origin / float2(u.aspect, 1), d = (o - in.uv) * reach.x; float3 c = 0; float total = 0;
    float j = hash1(in.pos.xy) ;
    for (int i = 0; i < 24; ++i) {
        float t = (float(i) + j) / 24., w = pow(1 - t, reach.y);
        c += src.sample(smp, in.uv + d * t, level(0)).rgb * w; total += w;
    }
    return float4(c / total, 1);
}

fragment float4 heroBack(Full in [[stage_in]], constant Uniforms& u [[buffer(0)]], texture2d<float> hero [[texture(2)]]) {
    float2 p = in.uv * float2(u.aspect, 1); float o = max(u.opening, 0.);
    float3 h = hero.sample(smp, heroUv(p, u), level(0)).rgb, soft = hero.sample(smp, heroUv(p, u), level(2.5)).rgb;
    float haze = u.calm > .5 ? .55 * (1 - smoothstep(0., .8, o)) : .80 * (1 - smoothstep(.2, 1.5, o));
    float3 lit = 1 - (1 - soft) * (1 - lightAt(p, u, hero) * power(u) * .55);
    float3 c = mix(mix(lightAt(p, u, hero), h, u.hero_ready), lit, haze);
    return float4(c, 1) * u.hero_alpha;
}

static float3 barLight(float2 p, constant Uniforms& u, float rough, thread float& on) {
    float x = (p.x - u.bar.x) / u.bar.z; on = 0; float3 c = 0;
    for (int i = 0; i < u.segments; ++i) {
        float4 s = u.seg[i]; if (x < s.x || x > s.y) continue;
        float k = (x - s.x) / max(s.y - s.x, 1e-5), soft = u.pt * 1.5 / (u.bar.z * max(s.y - s.x, 1e-5));
        float lit = 1 - smoothstep(s.z - soft, s.z + soft * .2, k); if (s.z >= 1) lit = 1; if (s.z <= 0) lit = 0;
        float flow = fbm(float2(p.x * 26 - u.time * .22 * (1 - u.calm), p.y * 60), 3);
        float3 gold = mix(float3(.93, .50, .13), float3(1., .88, .56), smoothstep(.25, .75, flow));
        if (s.w > 3.5) gold = float3(.52, .47, .42); // failed: closed, without light
        float tip = s.w > 1.5 && s.w < 2.5 && s.z > 0 ? exp(-abs(k - s.z) * u.bar.z * (s.y - s.x) / (u.pt * 9)) * .5 : 0.;
        c = gold * lit + float3(1, .9, .66) * tip * lit; on = lit;
        if (s.w > 2.5 && s.w < 3.5) { // no count: a soft light that comes and goes, no length to read
            float m = u.calm > .5 ? .40 - .15 * cos(u.time * 1.5708) : .22 + .5 * exp(-pow((fract(u.time * .28) * 1.5 - .25 - k) * 3.4, 2.));
            c = float3(1., .78, .42) * m; on = m;
        }
    }
    return c;
}

fragment float4 stoneFragment(Stone in [[stage_in]], constant Uniforms& u [[buffer(0)]], texture2d<float> stone [[texture(0)]],
                              texture2d<float> cracks [[texture(1)]], texture2d<float> hero [[texture(2)]],
                              texture2d<float> glow [[texture(3)]], texture2d<float> text [[texture(4)]]) {
    float2 uv = in.rest / float2(u.aspect, 1), screen = in.pos.xy * u.px;
    float4 s = stone.sample(smp, uv); float3 cr = cracks.sample(smp, uv).xyz;
    float w, open = crackOpen(cr, u, s.z, w);
    float a = u.progress + max(u.opening, 0.) * 3. - cr.y;
    float3 near = glow.sample(smp, screen / float2(u.aspect, 1), level(3)).rgb, wide = glow.sample(smp, screen / float2(u.aspect, 1), level(5)).rgb;
    float3 light = near * 1.3 + wide * 1.5;
    float3 base = mix(float3(.255, .232, .208), float3(.560, .515, .450), smoothstep(.22, .82, s.z)) * (1 - s.w * .45);

    if (in.side > .5) { // the thickness of a broken piece
        float4 q = stone.sample(smp, uv + in.depth * float2(.6, .8)); // its own grain, not the edge's stretched
        base = mix(float3(.235, .212, .190), float3(.520, .475, .415), smoothstep(.22, .82, q.z)) * (.8 + 6 * dot(q.xy, float2(.05)));
        float up = saturate(dot(in.normal, normalize(float3(-.4, -.8, .45))));
        float3 c = base * (.34 + .5 * up) + base * light * 1.6;
        return float4(c, 1) * in.fade;
    }
    float broken = smoothstep(0., .12, a);
    float2 g = float2(dfdx(cr.x), dfdy(cr.x)) / u.px; // away from the crack
    float edge = broken * (1 - smoothstep(w, w + .0045 + .004 * s.z, cr.x));
    float3 n = normalize(float3(-s.xy * 1.15 - g * edge * .75 + in.tilt, 1));
    if (u.opening > 0) n = normalize(n + float3(in.normal.xy, 0));
    float3 sun = normalize(float3(-.50, -.72, .62));
    float diff = saturate(dot(n, sun)), spec = pow(saturate(dot(n, normalize(sun + float3(0, 0, 1)))), 22.) * .10;
    float2 v = in.rest / float2(u.aspect, 1) - .5; float vig = 1 - dot(v, v) * .95;
    float3 c = base * (.20 + 1.12 * diff) * vig + spec * vig;
    float2 toward = u.origin - in.rest; toward /= max(length(toward), 1e-3);
    c += base * light * (1.25 + .9 * saturate(dot(n.xy, toward)));
    c *= 1 - broken * .55 * exp(-max(cr.x - w, 0.) / (.0022 + w * .5)) * (1 - open);

    // The bar: gold light at the bottom of its groove.
    float sd = boxSdf(in.rest, u.bar, u.bar.w * .35), on;
    if (sd < u.pt * 26) {
        float3 b = barLight(clamp(in.rest, u.bar.xy + 1e-4, u.bar.xy + u.bar.zw - 1e-4), u, s.z, on);
        float inside = (1 - smoothstep(-u.pt * 2.2, -u.pt * 1.0, sd)) * (1 - segmentGap(u, in.rest.x));
        c = mix(c, mix(c * .45, b, saturate(on * 1.15)), inside);
        // A thin worn edge around every stage: the whole length and the stages to come show without the light.
        float gapEdge = segmentGap(u, in.rest.x - u.pt * 1.1) + segmentGap(u, in.rest.x + u.pt * 1.1);
        float rim = max((1 - smoothstep(0., u.pt * .9, abs(sd + u.pt * 1.3))) * (1 - segmentGap(u, in.rest.x)), inside * saturate(gapEdge));
        c = mix(c, float3(.60, .555, .475), rim * .85);
        c += base * b * on * .55 * exp(-max(sd, 0.) / (u.pt * 7)) * (1 - inside);
    }
    // Text: the plaque behind it stays dark enough to read (≥ 4.5:1).
    float2 tuv = float2(uv.x, (in.rest.y - u.text_top) / u.text_height);
    if (tuv.y > 0 && tuv.y < 1) {
        float4 t = text.sample(smp, tuv);
        c = c * (1 - t.a) + t.rgb;
    }
    float3 beam = lightAt(in.rest, u, hero) * power(u);
    float hot = open * smoothstep(0., .03, a);
    c = mix(c, 1 - exp(-beam * float3(2.6, 2.1, 1.7)), hot);
    // Where the wall really gives way the hole is a hole: the image (or the game) shows through.
    float through = hot * smoothstep(.05, .5, u.opening);
    return float4(c, 1) * in.fade * (1 - through);
}

fragment float4 raysOver(Full in [[stage_in]], constant Uniforms& u [[buffer(0)]], texture2d<float> glow [[texture(3)]]) {
    float2 p = in.uv * float2(u.aspect, 1), d = p - u.origin;
    float ang = atan2(d.y, d.x), t = u.time * (1 - u.calm);
    float shafts = .55 + .9 * vnoise(float2(ang * 7 + 40, t * .16)) * vnoise(float2(ang * 17 - 9, 5 - t * .11)) * 2;
    float dusty = .82 + .36 * fbm(p * 3.2 + float2(t * .03, -t * .05), 4);
    float3 c = glow.sample(smp, in.uv, level(0)).rgb * shafts * dusty * (1.15 + .55 * u.progress) * (1 - .55 * smoothstep(0., .9, u.opening));
    // Over a hole there is no wall to scatter on: leave the image readable.
    c *= 1 - .62 * smoothstep(.25, 1.1, dot(glow.sample(smp, in.uv, level(1.5)).rgb, float3(.33)));
    c = 1 - exp(-c * 1.35);
    float bar = smoothstep(u.bar.y - u.pt * 52, u.bar.y - u.pt * 8, p.y) * step(u.opening, 0.); // the text stays readable
    return float4(c * (1 - .85 * bar), 0) * mix(1., u.hero_alpha, step(0., u.opening));
}

// Grit that falls from fresh cracks.
struct Grit { float4 pos [[position]]; float size [[point_size]]; float alpha [[flat]]; };
vertex Grit gritVertex(uint i [[vertex_id]], constant Uniforms& u [[buffer(0)]], constant Crack* c [[buffer(1)]], constant uint& n [[buffer(2)]]) {
    float period = 2.2 + 2.5 * hash1(float2(i, 3)), t = u.time / period + hash1(float2(i, 9)), life = fract(t) * period;
    float2 h = hash2(float2(i, floor(t))); Crack k = c[min(uint(h.x * n), n - 1)];
    float age = u.progress - k.ta;
    float2 p = k.a + float2((h.y - .5) * .02 * life, .05 * life + .26 * life * life);
    Grit g; g.alpha = age > 0 && age < .35 && life < 1.5 && u.opening < 0 ? (1 - life / 1.5) * smoothstep(0., .1, life) * .8 : 0.;
    g.pos = g.alpha > 0 ? float4(p.x / u.aspect * 2 - 1, 1 - p.y * 2, 0, 1) : float4(3, 3, 0, 1);
    g.size = (1. + 1.8 * h.y) * u.pt / u.px; return g;
}
fragment float4 gritFragment(Grit g [[stage_in]], float2 c [[point_coord]]) {
    float a = g.alpha * (1 - smoothstep(.25, .5, length(c - .5))); return float4(float3(.80, .66, .47) * a, a);
}
)MSL";

} // namespace macky::boot_screen::stone
