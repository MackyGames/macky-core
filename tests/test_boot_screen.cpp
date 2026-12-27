// Tests of the generic boot screen: renders into plain memory (no window needed).
#include "macky/boot_screen.hpp"

#include <cassert>
#include <cmath>
#include <cstring>
#include <iostream>
#include <vector>

using namespace macky::boot_screen;

namespace {

constexpr uint32_t kW = 640, kH = 400;

struct Frame {
    std::vector<uint32_t> px;
    Frame() : px(static_cast<size_t>(kW) * kH, 0) {}
    uint32_t at(uint32_t x, uint32_t y) const { return px[static_cast<size_t>(y) * kW + x]; }
};

Frame Draw(const Style& style, const State& state, float scale = 1.0f) {
    Frame f;
    Render(style, state, kW, kH, f.px.data(), kW * 4, scale);
    return f;
}

size_t Diff(const Frame& a, const Frame& b) {
    size_t n = 0;
    for (size_t i = 0; i < a.px.size(); ++i) n += a.px[i] != b.px[i];
    return n;
}

Style MakeStyle() {
    Style s;
    s.title = "Test Game";
    s.subtitle = "MackyGames";
    return s;
}

void TestPaintsOpaqueBackground() {
    const Frame f = Draw(MakeStyle(), State{"Preparing", "/Users/x/Game", 0.5f, 0.0f});
    // Every pixel is fully opaque (alpha in the top byte of BGRA little-endian) and the
    // background is not a flat color.
    for (uint32_t p : f.px) assert((p >> 24) == 0xFF);
    assert(f.at(2, 2) != f.at(kW / 2, kH / 2));
}

void TestProgressAndTextChangeTheImage() {
    const Style s = MakeStyle();
    const Frame a = Draw(s, State{"Preparing", "", 0.0f, 0.0f});
    const Frame b = Draw(s, State{"Preparing", "", 0.6f, 0.0f});
    const Frame c = Draw(s, State{"Other text", "", 0.0f, 0.0f});
    const Frame d = Draw(s, State{"Preparing", "", 0.0f, 0.0f});
    assert(Diff(a, b) > 1000);   // bar fill + cleared tiles
    assert(Diff(a, c) > 100);    // status text
    assert(Diff(a, d) == 0);     // deterministic
    // Out-of-range values clamp instead of misbehaving.
    assert(Diff(Draw(s, State{"", "", 5.0f, 9.0f}), Draw(s, State{"", "", 1.0f, 1.0f})) == 0);
    assert(Diff(Draw(s, State{"", "", -3.0f, -1.0f}), Draw(s, State{"", "", 0.0f, 0.0f})) == 0);
}

void TestLogoCallback() {
    Style s = MakeStyle();
    int calls = 0;
    LogoArea seen;
    s.draw_logo = [&](const LogoArea& area) {
        ++calls;
        seen = area;
    };
    Draw(s, State{"x", "y", 0.3f, 0.0f}, 2.0f);
    assert(calls == 1);
    assert(seen.cg_context != nullptr);
    assert(seen.scale == 2.0);
    assert(seen.width > 0 && seen.height > seen.width);
    // Centered horizontally, inside the buffer.
    assert(seen.cx == kW / 2.0 && seen.cy > 0 && seen.cy < kH);
}

void TestPaletteIsUsed() {
    Style s = MakeStyle();
    const Frame navy = Draw(s, State{"", "", 0.0f, 0.0f});
    s.palette.bg_bottom = s.palette.bg_middle = s.palette.bg_top = {0.9f, 0.1f, 0.1f, 1.0f};
    s.palette.glow.a = 0.0f;
    const Frame red = Draw(s, State{"", "", 0.0f, 0.0f});
    const uint32_t p = red.at(2, 2); // BGRA: B G R A
    const uint32_t r = (p >> 16) & 0xFF, b = p & 0xFF;
    assert(r > 200 && b < 60);
    assert(Diff(navy, red) > kW * kH / 2);
}

void TestEdgeCases() {
    const Style s = MakeStyle();
    State st{"Preparing", "/very/long/path/that/keeps/going/and/going/and/going/and/going/and/going/and/going/forever/and/ever", 0.2f, 0.0f};
    Render(s, st, kW, kH, nullptr, kW * 4, 1.0f);                // null buffer: no crash
    std::vector<uint32_t> buf(16, 0);
    Render(s, st, 0, 0, buf.data(), 0, 1.0f);                    // empty size: nothing drawn
    for (uint32_t p : buf) assert(p == 0);
    Draw(s, st, 0.0f);                                           // bad scales fall back to 1
    Draw(s, st, -1.0f);
    Style grid = s;
    grid.cols = 0;
    grid.rows = 1000; // clamped
    Draw(grid, st);
    Render(s, st, 40, 30, std::vector<uint32_t>(40 * 30).data(), 40 * 4, 1.0f); // tiny window
    Style no_title;
    Draw(no_title, State{});                                     // empty texts
}

// One bar split into stages: each stage moves it, a stage without a count shows life, and a hint is one more line.
void TestStages() {
    const Style s = MakeStyle();
    State st{"Preparing", "", 0.3f, 0.0f};
    const Frame plain = Draw(s, st);
    st.stages.resize(2);
    st.stages[0].end = st.stages[1].start = 0.5f;
    st.stages[1].end = 1.0f;
    st.stages[0].state = macky::progress::StageState::Active;
    st.stages[0].counted = true;
    st.stages[0].fill = 0.6f;
    const Frame counted = Draw(s, st);
    assert(Diff(plain, counted) > 0);
    st.stages[0].counted = false;
    st.reduce_motion = true;
    const Frame calm0 = Draw(s, st);
    st.time_s = 2.0;
    const Frame calm2 = Draw(s, st);
    assert(Diff(calm0, calm2) > 0); // still alive with Reduce Motion
    for (double t = 0; t < 8; t += 0.1) {
        const float f = CalmFade(t);
        assert(f >= 0.2499f && f <= 0.5501f && std::fabs(CalmFade(t + 1.0 / 30) - f) < 0.02f); // no flashes
    }
    State counted_line{"Preparing\u2026"};
    assert(StatusLine(counted_line) == "Preparing\u2026");
    counted_line.count = "3 of 9";
    assert(StatusLine(counted_line) == "Preparing \u00B7 3 of 9");
    st.hint = "Press Space";
    assert(Diff(calm2, Draw(s, st)) > 0);
}

void TestSameInputSameOutputAcrossScales() {
    const Style s = MakeStyle();
    const State st{"a", "b", 0.4f, 0.5f};
    Frame x1 = Draw(s, st, 1.0f);
    Frame x2 = Draw(s, st, 2.0f);
    assert(Diff(x1, x2) > 0); // the scale changes the layout
}

void TestFullRenderHook() {
    Style s = MakeStyle();
    const State st{"hook", "d", 0.4f, 0.2f};
    const Frame generic = Draw(s, st, 2.0f);

    int calls = 0;
    RenderTarget seen;
    State seen_state;
    s.render = [&](const RenderTarget& t, const State& state) {
        ++calls;
        seen = t;
        seen_state = state;
        auto* px = static_cast<uint32_t*>(t.pixels);
        for (uint32_t y = 0; y < t.height; ++y)
            for (uint32_t x = 0; x < t.width; ++x) px[y * (t.pitch_bytes / 4) + x] = 0xFF123456;
    };
    const Frame hooked = Draw(s, st, 2.0f);
    assert(calls == 1);
    assert(seen.width == kW && seen.height == kH && seen.pitch_bytes == kW * 4 && seen.scale == 2.0f);
    assert(seen_state.status == "hook" && seen_state.progress == 0.4f);
    for (uint32_t p : hooked.px) assert(p == 0xFF123456); // the game owns every pixel
    // Bad arguments never reach the hook.
    Render(s, st, kW, kH, nullptr, kW * 4, 1.0f);
    Frame scratch;
    Render(s, st, 0, 0, scratch.px.data(), 0, 1.0f);
    assert(calls == 1);
    // Without the hook the generic drawing is untouched.
    s.render = nullptr;
    assert(Diff(Draw(s, st, 2.0f), generic) == 0);
}

} // namespace

int main() {
    TestPaintsOpaqueBackground();
    TestProgressAndTextChangeTheImage();
    TestLogoCallback();
    TestPaletteIsUsed();
    TestEdgeCases();
    TestSameInputSameOutputAcrossScales();
    TestStages();
    TestFullRenderHook();
    std::cout << "[test_boot_screen] All boot screen tests passed.\n";
    return 0;
}
