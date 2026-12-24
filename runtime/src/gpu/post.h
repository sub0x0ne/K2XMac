// The engine's post effects as compute shaders. The engine describes them as a graph of nodes, each a list of jobs (tiles) for one SPU
// program; a node becomes one dispatch over the whole picture. See docs/POST.md.
#pragma once
#include "../runtime.h"
#include <atomic>
#include <string>
#include <vector>

namespace rsx {
struct Image; struct TexDesc;
struct PostNode { u32 op = 0, src = 0, ss = 0, sw = 0, sh = 0, dst = 0, ds = 0, w = 0, h = 0, src2 = 0, ss2 = 0, sh2 = 0, fuzz = 0, kind = 0; s32 param = -1; bool wide = false; }; // addresses in main memory, row lengths in bytes, sizes in pixels; param: index into PostPlan::params
struct PostPlan { std::vector<PostNode> nodes; std::vector<u32> params; std::string why; };                             // why: what could not be understood
// Adds the node at `node` to the plan. module: which program (the number in wwsNN) an SPU image in guest memory is. False: not supported, the SPUs have to do it.
bool post_parse(PostPlan& p, u32 node, int (*module)(u32 ea));
void post_submit(const PostPlan& p);                                       // any thread; the queue thread runs it when it meets the first draw that uses a result
void post_forget();                                                    // any thread: the SPUs do this frame, guest memory has the results again
Image* post_texture(const TexDesc& d, bool gamma);                     // queue thread: the result at this address, or nullptr
extern const bool post_check;                                          // KZ_POST_CHECK=1: the SPUs compute every frame too, and the results are compared
extern std::atomic<bool> post_on_gpu;                                  // the last frame's effects were submitted here
// Tests: one node at a time on given memory
// Effects the player switched off (POST PROCESSING), bits of post_off
enum : u32 { FX_MOTION = 1, FX_DOF = 2, FX_BLOOM = 4, FX_LENS = 8, FX_GRAIN = 16, FX_COLOR = 32, FX_VIGNETTE = 64 }; extern std::atomic<u32> post_off; // FX_COLOR, FX_VIGNETTE: draws of the RSX, state.cpp
void post_switch(PostPlan& p, u32 off);                                // the same plan without them
void post_run(const PostPlan& p, bool from_guest, float test_shape = 0, u32 test_scale = 1); std::vector<u8> post_read(u32 ea, u32 size), post_read_scaled(u32 ea, u32 size, u32 scale);
extern bool post_test_smooth; // the picture enlarged smoothly instead of in squares
bool post_hd_test(const PostPlan& p, u32 scale, float shape, std::vector<u8>& picture, std::vector<u8>& grain, u32& result, std::string& why, bool real = false); // the same graph on images (post_hd.cpp); BGRA, 640x360 times scale
}
