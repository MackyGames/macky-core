#include "stone_fracture.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <queue>
#include <random>
#include <utility>

namespace macky::boot_screen::stone {
namespace {

constexpr float kPi = 3.14159265f;
float Dist(P2 a, P2 b) { return std::hypot(a.x - b.x, a.y - b.y); }

using Key = size_t; // index of a vertex shared by the cells around it

// Keeps the side of the polygon nearer to `a` than to `b`.
std::vector<P2> ClipToNearer(const std::vector<P2>& poly, P2 a, P2 b) {
    const P2 m{(a.x + b.x) / 2, (a.y + b.y) / 2}, n{b.x - a.x, b.y - a.y};
    auto side = [&](P2 p) { return (p.x - m.x) * n.x + (p.y - m.y) * n.y; };
    std::vector<P2> out;
    for (size_t i = 0; i < poly.size(); ++i) {
        const P2 p = poly[i], q = poly[(i + 1) % poly.size()];
        const float sp = side(p), sq = side(q);
        if (sp <= 0) out.push_back(p);
        if ((sp < 0 && sq > 0) || (sp > 0 && sq < 0)) {
            const float t = sp / (sp - sq);
            out.push_back({p.x + (q.x - p.x) * t, p.y + (q.y - p.y) * t});
        }
    }
    return out;
}

} // namespace

Fracture BuildFracture(float aspect, float quiet_below, uint32_t seed) {
    Fracture f;
    f.aspect = aspect;
    f.origin = {aspect * 0.5f, 0.42f};
    std::mt19937 rng(seed);
    auto rnd = [&] { return static_cast<float>(rng() >> 8) / 16777216.0f; };

    // An impact: small pieces in the middle, larger ones outwards.
    std::vector<P2> sites{f.origin};
    const float reach = std::hypot(aspect * 0.5f, 0.6f) + 0.25f;
    int n = 6;
    for (float r = 0.055f; r < reach; r *= 1.52f, n += 2) {
        const float turn = rnd() * kPi;
        for (int i = 0; i < n; ++i) {
            const float a = turn + (static_cast<float>(i) + 0.75f * (rnd() - 0.5f)) * 2 * kPi / static_cast<float>(n);
            const float rr = r * (1 + 0.32f * (rnd() - 0.5f));
            const P2 p{f.origin.x + std::cos(a) * rr * 1.12f, f.origin.y + std::sin(a) * rr};
            if (p.x > -0.12f && p.x < aspect + 0.12f && p.y > -0.12f && p.y < 1.12f) sites.push_back(p);
        }
    }

    // Each cell computes its corners on its own: the ones that agree within rounding are the same vertex.
    std::vector<P2> vertices;
    auto KeyOf = [&vertices](P2 p) -> Key {
        for (size_t i = 0; i < vertices.size(); ++i)
            if (Dist(vertices[i], p) < 3e-4f) return i;
        vertices.push_back(p);
        return vertices.size() - 1;
    };

    const float o = 0.03f; // the wall is a little larger than the window
    std::vector<std::vector<Key>> cells;
    for (size_t i = 0; i < sites.size(); ++i) {
        std::vector<P2> cell{{-o, -o}, {aspect + o, -o}, {aspect + o, 1 + o}, {-o, 1 + o}};
        for (size_t j = 0; j < sites.size() && !cell.empty(); ++j)
            if (j != i) cell = ClipToNearer(cell, sites[i], sites[j]);
        std::vector<Key> clean;
        for (P2 p : cell)
            if (const Key k = KeyOf(p); clean.empty() || clean.back() != k) clean.push_back(k);
        while (clean.size() > 1 && clean.back() == clean.front()) clean.pop_back();
        if (clean.size() >= 3) cells.push_back(std::move(clean));
    }

    // Shared edges, each made jagged once (midpoint displacement).
    struct Edge {
        Key a, b;
        std::vector<P2> points; // a -> b
        float speed = 1, length = 0;
        bool border = false;
    };
    std::map<std::pair<Key, Key>, size_t> index;
    std::vector<Edge> edges;
    auto on_border = [&](P2 p, P2 q) {
        auto same = [&](float u, float v, float w) { return std::fabs(u - w) < 1e-4f && std::fabs(v - w) < 1e-4f; };
        return same(p.x, q.x, -o) || same(p.x, q.x, aspect + o) || same(p.y, q.y, -o) || same(p.y, q.y, 1 + o);
    };
    auto edge_of = [&](Key a, Key b) -> size_t {
        if (b < a) std::swap(a, b);
        const auto [it, fresh] = index.try_emplace({a, b}, edges.size());
        if (!fresh) return it->second;
        const P2 p = vertices[a], q = vertices[b];
        Edge e;
        e.a = a, e.b = b, e.border = on_border(p, q), e.length = Dist(p, q);
        e.points = {p, q};
        float jag = 0.30f; // broken stone: large angles first, small ones after
        while (!e.border && e.points.size() < 65 && e.length / static_cast<float>(e.points.size() - 1) > 0.014f) {
            std::vector<P2> finer;
            for (size_t i = 0; i + 1 < e.points.size(); ++i) {
                const P2 u = e.points[i], v = e.points[i + 1];
                const float k = (rnd() - 0.5f) * jag, t = 0.5f + (rnd() - 0.5f) * 0.3f;
                finer.push_back(u);
                finer.push_back({u.x + (v.x - u.x) * t - (v.y - u.y) * k, u.y + (v.y - u.y) * t + (v.x - u.x) * k});
            }
            finer.push_back(e.points.back());
            e.points = std::move(finer);
            jag *= 0.82f;
        }
        const float luck = rnd();
        e.speed = luck < 0.22f ? 0.38f : 0.7f + 1.3f * rnd(); // a few weak lines run ahead: the main fissures
        edges.push_back(std::move(e));
        return edges.size() - 1;
    };
    std::vector<std::vector<size_t>> cell_edges;
    for (const auto& cell : cells) {
        std::vector<size_t> list;
        for (size_t i = 0; i < cell.size(); ++i) list.push_back(edge_of(cell[i], cell[(i + 1) % cell.size()]));
        cell_edges.push_back(std::move(list));
    }

    // The width runs on from edge to edge: it belongs to the vertices. A few are where the wall gives way.
    std::vector<float> wide;
    for (size_t i = 0; i < vertices.size(); ++i) {
        const float luck = rnd();
        wide.push_back(luck < 0.25f ? 1.2f + 0.9f * rnd() : 0.2f + 0.7f * luck * rnd());
    }

    // When the crack reaches each vertex: shortest way from the impact along the edges.
    std::map<Key, std::vector<size_t>> around;
    for (size_t i = 0; i < edges.size(); ++i)
        if (!edges[i].border) around[edges[i].a].push_back(i), around[edges[i].b].push_back(i);
    std::map<Key, float> when;
    Key start{};
    float best = 1e9f;
    for (const auto& [k, list] : around)
        if (const float d = Dist(vertices[k], f.origin); d < best) best = d, start = k;
    std::priority_queue<std::pair<float, Key>, std::vector<std::pair<float, Key>>, std::greater<>> open;
    open.push({0.0f, start});
    while (!open.empty()) {
        const auto [t, k] = open.top();
        open.pop();
        if (!when.try_emplace(k, t).second) continue;
        for (size_t i : around[k]) {
            const Key other = edges[i].a == k ? edges[i].b : edges[i].a;
            if (!when.count(other)) open.push({t + edges[i].length * edges[i].speed, other});
        }
    }
    float last = 1e-6f;
    for (const auto& [k, t] : when)
        if (const P2 p = vertices[k]; p.x > 0 && p.x < aspect && p.y > 0 && p.y < quiet_below) last = std::max(last, t);
    auto shown = [&](float t) { return 0.015f + 0.9f * std::pow(std::min(t / last, 1.0f), 0.9f); };

    for (const Edge& e : edges) {
        if (e.border || !when.count(e.a) || !when.count(e.b)) continue;
        const float ta = when[e.a], tb = when[e.b];
        float s = 0, total = 0;
        for (size_t i = 0; i + 1 < e.points.size(); ++i) total += Dist(e.points[i], e.points[i + 1]);
        auto at = [&](float d, P2 p) {
            const float u = d / std::max(total, 1e-6f) * e.length * e.speed, v = (1 - d / std::max(total, 1e-6f)) * e.length * e.speed;
            const float t = shown(std::min(ta + u, tb + v));
            const float quiet = std::clamp((p.y - quiet_below + 0.05f) / 0.05f, 0.0f, 1.0f);
            return t + quiet * 1.05f;
        };
        for (size_t i = 0; i + 1 < e.points.size(); ++i) {
            const float d = Dist(e.points[i], e.points[i + 1]);
            f.cracks.push_back({e.points[i], e.points[i + 1], at(s, e.points[i]), at(s + d, e.points[i + 1]),
                                wide[e.a] + (wide[e.b] - wide[e.a]) * (s + d / 2) / std::max(total, 1e-6f)});
            s += d;
        }
    }

    for (size_t c = 0; c < cells.size(); ++c) {
        Shard s;
        float bottom = -1;
        for (size_t i = 0; i < cells[c].size(); ++i) {
            const Edge& e = edges[cell_edges[c][i]];
            const bool forward = cells[c][i] == e.a;
            const size_t m = e.points.size();
            for (size_t k = 0; k + 1 < m; ++k) s.outline.push_back(e.points[forward ? k : m - 1 - k]);
            if (when.count(e.a) && when.count(e.b)) {
                const float t = shown(0.5f * (when[e.a] + when[e.b] + e.length * e.speed));
                s.cracked = i == 0 ? t : std::max(s.cracked, t);
            }
        }
        for (P2 p : s.outline) {
            s.center.x += p.x / static_cast<float>(s.outline.size());
            s.center.y += p.y / static_cast<float>(s.outline.size());
            bottom = std::max(bottom, p.y);
        }
        for (float& r : s.random) r = rnd();
        const float d = Dist(s.center, f.origin);
        if (d < 0.27f && bottom < quiet_below) s.release = std::max(s.cracked + 0.05f, 0.34f + 2.1f * d + 0.12f * (s.random[0] - 0.5f));
        f.shards.push_back(std::move(s));
    }
    return f;
}

} // namespace macky::boot_screen::stone
