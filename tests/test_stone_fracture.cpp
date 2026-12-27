// The fracture pattern of the stone loading screen: same seed, same wall; the pieces cover all of it without gaps;
// every crack appears within the progress of the loading, outwards, and around the bar and its text only when the wall opens.
#include "../src/boot_screen/stone_fracture.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>

using namespace macky::boot_screen::stone;

int main() {
    for (float aspect : {1.25f, 1.54f, 1.7778f, 2.37f}) {
        for (uint32_t seed : {1u, 7u, 20250u}) {
            const Fracture f = BuildFracture(aspect, .8f, seed), again = BuildFracture(aspect, .8f, seed);
            assert(f.shards.size() > 20 && !f.cracks.empty());
            assert(f.shards.size() == again.shards.size() && f.cracks.size() == again.cracks.size());
            for (size_t i = 0; i < f.cracks.size(); ++i) {
                const CrackSegment &c = f.cracks[i], &d = again.cracks[i];
                assert(c.a.x == d.a.x && c.a.y == d.a.y && c.ta == d.ta && c.tb == d.tb);
                assert(c.ta >= 0 && c.tb >= 0 && c.width > 0);
                // Free wall: cracked before the end. Around the bar and its text: only once the wall opens (> 1).
                if (c.a.y < .75f) assert(c.ta <= .93f);
                if (c.a.y >= .8f) assert(c.ta > 1);
                if (c.b.y >= .8f) assert(c.tb > 1);
            }
            double area = 0;
            for (const Shard& s : f.shards) {
                assert(s.outline.size() >= 3);
                double a = 0;
                for (size_t i = 0; i < s.outline.size(); ++i) {
                    const P2 p = s.outline[i], q = s.outline[(i + 1) % s.outline.size()];
                    assert(std::isfinite(p.x) && std::isfinite(p.y));
                    a += double(p.x) * q.y - double(q.x) * p.y;
                }
                area += std::fabs(a) / 2;
            }
            if (!(area > aspect * .985)) std::printf("aspect %.2f seed %u area %.4f\n", aspect, seed, area);
            assert(area > aspect * .985); // jagged borders may reach past the window, never short of it
        }
    }
    std::puts("stone_fracture OK");
}
