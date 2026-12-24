// The post effects above the console's size, on images. See post_hd.cpp and docs/POST.md.
#pragma once
#include "post.h"
#include "vk.h"
namespace rsx {
enum { P_FUZZY, P_HBLUR, P_VBLUR, P_MODULATE, P_ZERO, P_UPSAMPLE, P_MOTION, P_DOF, P_DOWNSAMPLE, P_CAPTURE, P_INTEGRATE, P_VIGNETTE, P_ILR, P_GRAIN }; // PostNode::op, in the order of post.cpp
constexpr u32 LEVELS = 5; // of the glow
struct HdPlan {
    static constexpr u32 LEVELS = rsx::LEVELS;
    u32 picture = 0, depth = 0, speed = 0, result = 0, grain = 0;             // addresses: what the RSX drew, and what its last draw reads
    bool motion = false, dof = false, bloom = false, lens = false; u32 grain_off = 0; // 1: no grain, 2: no reflections with it
    float fuzz[4]{}, bright[2]{}, by_depth[128]{}, by_light[128]{}, whole = 0, level[LEVELS][4]{}, used[LEVELS]{ 1, 1, 1, 1, 1 }; u32 lw[LEVELS]{}, lh[LEVELS]{}; // level: strengths, red green blue alpha; used: the part of the level before that is halved
};
bool hd_read(const PostPlan& p, HdPlan& o, std::string& why);          // false: not the graph this knows
void hd_run(const HdPlan& p, Image* picture, Image* depth, Image* speed, u32 S, float shape); // the three as drawn, S times the console's size
u32 hd_inner(u32 S); Image* hd_result(); Image* hd_grain();             // the results, ready to be sampled; the second is hd_inner(S) times the console's size
}
