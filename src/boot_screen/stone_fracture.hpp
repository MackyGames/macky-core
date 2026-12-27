#pragma once

// The fracture pattern of StoneScreen: a wall of `aspect` x 1 (y down) broken into pieces that share jagged edges.
// Pure geometry, deterministic for a seed.

#include <cstdint>
#include <vector>

namespace macky::boot_screen::stone {

struct P2 {
    float x = 0, y = 0;
};

// A straight piece of crack. The crack reaches a at progress ta and b at tb (0..1).
struct CrackSegment {
    P2 a, b;
    float ta = 0, tb = 0;
    float width = 1; // relative: main fissures are wide, the rest are hairlines
};

struct Shard {
    P2 center;
    std::vector<P2> outline; // closed, star-shaped around center
    float cracked = 1;       // progress at which its last edge is cracked
    float release = 2;       // progress at which it falls; > 1 = stays until the wall opens
    float random[4] = {};    // 0..1
};

struct Fracture {
    float aspect = 1;
    P2 origin;
    std::vector<Shard> shards;
    std::vector<CrackSegment> cracks;
};

// `quiet_below`: cracks reach nothing under this y before the wall opens (the bar and its text live there).
Fracture BuildFracture(float aspect, float quiet_below, uint32_t seed);

} // namespace macky::boot_screen::stone
