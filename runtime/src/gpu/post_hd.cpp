// The post effects above the console's size, on images (glsl/post_hd.comp, docs/POST.md "On images"). post.cpp works the engine's graph off step by step in one buffer; here the graph is read as what it
// means, so that steps can be joined, and pictures that are blurred anyway are made no larger than their blur needs. A graph that is not the known one stays with post.cpp.
#include "post_hd.h"
#include "memory.h"
#include "../runtime.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace rsx {
#include "util_shaders.inc"
// ---- what the graph means
namespace {
enum What : u8 { NONE, PICTURE, DEPTH, SPEED, FUZZ_RAW, FUZZ_H, FUZZ_V, FUZZ, BLACK, FUZZ_BIG, SPEED_H1, SPEED_V1, SPEED_H2, SPEED_V2, SPEED_BIG, LAID, LAID_DONE, HALF, GLOW, GLOW_H, GLOW_V, GLOW_K, GLOW_SUM, SUM, SMALL, LENS_IN, LENS, LENS_H1, LENS_V1, LENS_H2, LENS_V2, SUM_ALL, QUARTER, GRAIN_OUT };
struct Known { u32 ea = 0, w = 0, h = 0; What what = NONE; u32 level = 0; };
}
bool hd_read(const PostPlan& p, HdPlan& o, std::string& why) {
    o = {}; std::vector<Known> all; auto word = [&](const PostNode& n, u32 k) { float f; memcpy(&f, &p.params[n.param + k], 4); return f; };
    auto find = [&](u32 ea, u32 w, u32 h, What outside) -> Known { for (size_t i = all.size(); i--;) { auto& a = all[i]; if (a.ea == ea && a.w == w && a.h >= h) return a; } (void)outside; return { ea, w, h, NONE, 0 }; };
    auto outside = [&](u32 ea, u32 w, u32 h, What as) { u32& mine = as == PICTURE ? o.picture : as == DEPTH ? o.depth : o.speed; const u32 fw = as == PICTURE ? 640 : 320, fh = as == PICTURE ? 360 : 180; if (w != fw || h != fh || (mine && mine != ea)) return false; mine = ea; return true; };
    u32 step = 0; auto no = [&](const char* what) { char b[96]; snprintf(b, sizeof b, "step %u (%s)", step, what); why = b; return false; }; bool ok = true;
    for (auto& n : p.nodes) {
        step++; const Known a = n.src ? find(n.src, n.sw, n.sh, NONE) : Known{}, b = n.src2 ? find(n.src2, n.w, n.sh2 ? n.sh2 : n.h, NONE) : Known{}; What out = NONE; u32 level = 0; const bool third = n.w == 320 && n.h == 180, full = n.w == 640 && n.h == 360, sixth = n.w == 160 && n.h == 90;
        switch (n.op) {
        case P_FUZZY: if (!third || a.what != NONE || !outside(n.src, n.sw, n.sh, DEPTH)) return no("blur amount"); for (u32 k = 0; k < 3; k++) o.fuzz[k] = word(n, k); out = FUZZ_RAW; break;
        case P_HBLUR: if (n.w != n.sw || n.h != n.sh) return no("blur across");
            if (a.what == FUZZ_RAW && n.kind == 2) out = FUZZ_H; else if (third && n.kind == 1 && !n.wide && a.what == NONE && outside(n.src, n.sw, n.sh, SPEED)) out = SPEED_H1; else if (a.what == SPEED_V1 && n.kind == 1) out = SPEED_H2;
            else if (a.what == GLOW && n.wide && !n.kind) out = GLOW_H, level = a.level; else if (a.what == LENS && !n.kind) out = LENS_H1; else if (a.what == LENS_V1 && !n.kind) out = LENS_H2; else return no("blur across"); break;
        case P_VBLUR: if (n.w != n.sw || n.h != n.sh) return no("blur down");
            if (a.what == FUZZ_H && n.kind == 2) out = FUZZ_V; else if (a.what == SPEED_H1 && n.kind == 1) out = SPEED_V1; else if (a.what == SPEED_H2 && n.kind == 1) out = SPEED_V2; else if (a.what == GLOW_H && n.wide && !n.kind) out = GLOW_V, level = a.level;
            else if (a.what == LENS_H1 && !n.kind) out = LENS_V1; else if (a.what == LENS_H2 && !n.kind) out = LENS_V2; else return no("blur down"); break;
        case P_MODULATE: if (a.what == FUZZ_V && !n.wide) { out = FUZZ; o.fuzz[3] = std::floor(word(n, 0) * 256.f) / 256.f; if (o.fuzz[3] > 1) return no("strength"); } else if (a.what == GLOW_V && n.wide) { out = GLOW_K; level = a.level; for (u32 k = 0; k < 4; k++) o.level[level][(k + 3) & 3] = std::floor(word(n, k) * 256.f) / 256.f; } else return no("strength"); break;
        case P_ZERO: if (!full && !third) return no("clear"); out = BLACK; break;
        case P_UPSAMPLE: if (a.what == FUZZ && full && n.kind == 4 && b.what == BLACK) out = FUZZ_BIG; else if (a.what == FUZZ && full && !n.kind) out = FUZZ_BIG; else if (a.what == SPEED_V2 && full && !n.kind) out = SPEED_BIG;
            else if (n.wide && n.kind == 4 && n.src2 == n.dst && b.what == GLOW_K && ((a.what == GLOW_K && a.level == LEVELS - 1) || a.what == GLOW_SUM) && a.level == b.level + 1) out = GLOW_SUM, level = b.level;
            else if (a.what == LENS_V2 && third && !n.wide && n.kind == 4 && b.what == SUM) { out = SUM_ALL; o.bloom = o.lens = true; } else if (a.what == LENS_V2 && third && !n.wide && !n.kind) { out = SUM_ALL; o.lens = true; }
            else if (full && !n.wide && n.kind == 2 && n.src2 == n.dst && (b.what == LAID || b.what == LAID_DONE || b.what == BLACK) && (a.what == SUM || a.what == SUM_ALL || a.what == BLACK)) { out = LAID_DONE; if (a.what == SUM) o.bloom = true; if (o.result) return no("a second result"); o.result = n.dst; } else return no("enlarge"); break;
        case P_MOTION: if (!full || a.what != NONE || !outside(n.src, n.sw, n.sh, PICTURE) || b.what != SPEED_BIG) return no("motion blur"); o.motion = true; out = LAID; break;
        case P_DOF: { const Known f = find(n.fuzz, n.w, n.h, NONE); if (!full || a.what != NONE || !outside(n.src, n.sw, n.sh, PICTURE) || f.what != FUZZ_BIG || (b.what != LAID && b.what != BLACK)) return no("depth of field"); o.dof = true; out = LAID; break; }
        case P_DOWNSAMPLE: if (third && !n.wide && a.what == NONE && outside(n.src, n.sw, n.sh, PICTURE)) out = HALF; else if (n.wide && a.what == GLOW_V && a.level + 1 < LEVELS) { out = GLOW; level = a.level + 1; o.lw[level] = n.w; o.lh[level] = n.h; o.used[level] = (float)n.sh / a.h; } else if (sixth && !n.wide && a.what == SUM) out = SMALL; else if (sixth && !n.wide && a.what == HALF) out = QUARTER; else return no("halve"); break;
        case P_CAPTURE: if (!third || a.what != HALF || b.what != NONE || !outside(n.src2, n.w, n.h, DEPTH)) return no("bloom capture"); o.bright[0] = word(n, 132); o.bright[1] = word(n, 133); for (u32 k = 0; k < 128; k++) o.by_depth[k] = (float)(p.params[n.param + k] >> 24) / 255.f; out = GLOW; o.lw[0] = n.w; o.lh[0] = n.h; break;
        case P_INTEGRATE: if (!third || a.what != GLOW_SUM || a.level) return no("bloom sum"); o.whole = word(n, 0) / 255.f; out = SUM; break;
        case P_VIGNETTE: if (!sixth || a.what != SMALL) return no("vignette"); out = LENS_IN; break;
        case P_ILR: if (!sixth || a.what != LENS_IN) return no("lens reflections"); out = LENS; break;
        case P_GRAIN: if (!sixth || a.what != QUARTER || b.what != LENS_IN) return no("grain weight"); for (u32 k = 0; k < 128; k++) o.by_light[k] = (float)(p.params[n.param + k] & 255); o.grain_off = n.kind; if (o.grain) return no("a second grain"); o.grain = n.dst; out = GRAIN_OUT; break;
        default: return no("unknown"); }
        const u32 e = n.dst + n.ds * n.h; std::erase_if(all, [&](auto& k) { const u32 z = k.ea + k.w * k.h * (k.what >= GLOW && k.what <= GLOW_SUM ? 8 : 4); return n.dst < z && k.ea < e; }); all.push_back({ n.dst, n.w, n.h, out, level }); }
    if (o.result && find(o.result, 640, 360, NONE).what != LAID_DONE) ok = false; if (o.grain && find(o.grain, 160, 90, NONE).what != GRAIN_OUT) ok = false;
    if (!ok || !o.result || !o.grain || !o.picture || !o.depth || (o.motion && !o.speed)) return no("no result"); for (u32 k = 1; k < LEVELS; k++) if (!o.lw[k]) return no("levels"); return true;
}

// ---- the work
namespace {
enum { BLUR, BLUR_ALPHA, FUZZY, CAPTURE, UP_ADD, INTEGRATE, LENS_IN_, LENS_, ADD, GRAIN, FAR_SOURCE, FAR_BLUR, FINAL, HD_OPS };
struct Push { s32 w, h, n, at; float a, b, c, d; s32 flags, F; float rx, ry; };
struct Pass { u32 op; u32 stage; Image* in[5]; Image* out; bool wide; Push k; };
struct Kernel { u32 n; };
}
static VkDescriptorSetLayout set_layout; static VkPipelineLayout layout; static VkPipeline pipes[HD_OPS]; static VkSampler smooth, point; static Buffer params; static Image* dummy, * dummy_wide;
static constexpr u32 KERNELS = 80, KERNEL = 40, PAR = KERNELS + 6 * KERNEL; // of par.v: strengths, the two curves, six kernels
namespace { struct Set { u32 S = 0, T = 0; Image* v[2], * f[2], * b[HdPlan::LEVELS], * t[HdPlan::LEVELS], * u[HdPlan::LEVELS], * i[2], * l[2], * l0, * far[2]; Image* result, * grain; }; } static Set im; static std::vector<Image*> owned; static std::vector<Image*> fresh;
static Image* make(u32 w, u32 h, bool wide) { Image* i = image_create({ wide ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, 1, 1, false, false, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT }); fresh.push_back(i); return i; }
static void create() {
    VkDescriptorSetLayoutBinding b[8]{}; for (u32 k = 0; k < 8; k++) { b[k].binding = k; b[k].descriptorType = k < 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : k < 7 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; b[k].descriptorCount = 1; b[k].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT; }
    VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; li.bindingCount = 8; li.pBindings = b; VKC(vkCreateDescriptorSetLayout(vk.dev, &li, nullptr, &set_layout));
    VkPushConstantRange pc{ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push) }; VkPipelineLayoutCreateInfo pi{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }; pi.setLayoutCount = 1; pi.pSetLayouts = &set_layout; pi.pushConstantRangeCount = 1; pi.pPushConstantRanges = &pc; VKC(vkCreatePipelineLayout(vk.dev, &pi, nullptr, &layout));
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO }; si.magFilter = si.minFilter = VK_FILTER_LINEAR; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE; VKC(vkCreateSampler(vk.dev, &si, nullptr, &smooth));
    si.magFilter = si.minFilter = VK_FILTER_NEAREST; VKC(vkCreateSampler(vk.dev, &si, nullptr, &point));
    VkShaderModule m; VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO }; mi.codeSize = sizeof post_hd_comp; mi.pCode = post_hd_comp; VKC(vkCreateShaderModule(vk.dev, &mi, nullptr, &m));
    for (s32 k = 0; k < HD_OPS; k++) { VkSpecializationMapEntry e{ 0, 0, 4 }; VkSpecializationInfo sp{ 1, &e, 4, &k }; VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO }; ci.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }; ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; ci.stage.module = m; ci.stage.pName = "main"; ci.stage.pSpecializationInfo = &sp; ci.layout = layout; VKC(vkCreateComputePipelines(vk.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipes[k])); }
    vkDestroyShaderModule(vk.dev, m, nullptr); params = buffer_create(PAR * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false); dummy = make(1, 1, false); dummy_wide = make(1, 1, true);
}
static void images(const HdPlan& p, u32 S, u32 T) {
    if (im.S == S) return; for (Image* i : owned) image_release(i); owned.clear(); if (im.S) texture_epoch++; im = {}; im.S = S; im.T = T; auto own = [&](u32 w, u32 h, bool wide) { Image* i = make(w, h, wide); owned.push_back(i); return i; }; const u32 F = S > 4 ? 3 : 2;
    for (u32 k = 0; k < 2; k++) { im.v[k] = own(320 * T, 180 * T, false); im.f[k] = own(320 * T, 180 * T, false); im.i[k] = own(320 * T, 180 * T, false); im.l[k] = own(160 * T, 90 * T, false); } im.l0 = own(160 * T, 90 * T, false);
    for (u32 k = 0; k < HdPlan::LEVELS; k++) { im.b[k] = own(p.lw[k] * T, p.lh[k] * T, true); im.t[k] = own(p.lw[k] * T, p.lh[k] * T, true); im.u[k] = k && k < HdPlan::LEVELS - 1 ? own(p.lw[k] * T, p.lh[k] * T, true) : nullptr; }
    im.far[0] = own((640 * S + F - 1) / F, (360 * S + F - 1) / F, true); im.far[1] = own((640 * S + F - 1) / F, (360 * S + F - 1) / F, false); im.result = own(640 * S, 360 * S, false); im.grain = own(160 * T, 90 * T, false);
    kz_log("post effects: on images, the picture at %ux%u, what is blurred at %ux%u", 640 * S, 360 * S, 320 * T, 180 * T);
}
// The curve 1 6 15 20 15 6 1 through its points over T times the distance. part: how many pixels there are to one of the console's in this direction (ASPECT RATIO, see post.comp).
static Kernel kernel(float* at, u32 T, float part, bool pairs) {
    static const float W[5] = { 20, 15, 6, 1, 0 }; const float own = .25f / (T * T), R = part < 1 ? T * std::sqrt(std::max((1.5f + own) * part * part - own, .02f) / 1.5f) : (float)T; const int E = (int)std::ceil(4 * R) - 1; std::vector<float> g; float all = 0;
    for (int k = -E; k <= E; k++) { const float a = std::min(std::abs(k) / R, 3.9999f); const int i = (int)a; g.push_back(W[i] + (W[i + 1] - W[i]) * (a - i)); all += g.back(); }
    u32 n = 0; for (int k = 0; k < (int)g.size(); k++) { float x = (float)(k - E), w = g[k]; if (pairs && k + 1 < (int)g.size()) { x += g[k + 1] / (w + g[k + 1]); w += g[++k]; } if (n >= KERNEL) kz_fatal(nullptr, "post effects: a blur over %zu pixels", g.size());
        at[n * 4] = x; at[n * 4 + 1] = w / all; at[n * 4 + 2] = w / all * std::clamp(std::abs(x) / R, 1.f, 2.f); at[n * 4 + 3] = 0; n++; }
    if (part < 1 && !pairs) { // the outer ones of alpha count up to twice, so what they add up to depends on how finely the curve is drawn: with few points across (32:9) motion blur would be 2 to 3 % off. As strong as on 16:9
        float whole = 0, sum = 0, now = 0; for (int k = 1 - 4 * (int)T; k < 4 * (int)T; k++) { const float a = std::abs(k) / (float)T; const int i = (int)a; const float w = W[i] + (W[i + 1] - W[i]) * (a - i); whole += w; sum += w * std::clamp(a, 1.f, 2.f); }
        for (u32 k = 0; k < n; k++) now += at[k * 4 + 2]; for (u32 k = 0; k < n; k++) at[k * 4 + 2] *= sum / whole / now; }
    return { n };
}
u32 hd_inner(u32 S) { return S == 6 ? 3 : S == 4 ? 2 : S; }
void hd_run(const HdPlan& p, Image* picture, Image* depth, Image* speed, u32 S, float shape) {
    if (!layout) create(); const u32 T = hd_inner(S), F = S > 4 ? 3 : 2; images(p, S, T); const float px = std::min(1.f, 1.f / shape), py = std::min(1.f, shape); constexpr u32 L = HdPlan::LEVELS;
    static std::vector<float> par; par.assign(PAR * 4, 0); for (u32 k = 0; k < L; k++) memcpy(&par[k * 4], p.level[k], 16); for (u32 k = 0; k < 4; k++) par[L * 4 + k] = 1; memcpy(&par[32], p.by_depth, 512); memcpy(&par[160], p.by_light, 512);
    static_assert((160 + 128) / 4 <= KERNELS); u32 taps[6]; for (u32 k = 0; k < 6; k++) taps[k] = kernel(&par[(KERNELS + k * KERNEL) * 4], T, k & 1 ? py : px, k < 2).n; // 0, 1: pairs, for a picture of the same size; 2, 3: single, for one twice as large, and with the weights of alpha
    static std::vector<Pass> list; list.clear(); auto add = [&](u32 stage, u32 op, std::initializer_list<Image*> in, Image* out, Push k) { Pass x{ op, stage, {}, out, out->fmt == VK_FORMAT_R16G16B16A16_SFLOAT, k }; u32 n = 0; for (Image* i : in) x.in[n++] = i; x.k.w = (s32)out->w; x.k.h = (s32)out->h; list.push_back(x); };
    auto blur = [&](u32 stage, Image* a, Image* o, bool down, bool alpha = false, float gain = 1, float strength = 1, float used = 1) { const u32 which = (alpha || a->w != o->w ? 2 : 0) + (down ? 1 : 0); Push k{}; k.n = (s32)taps[which]; k.at = (s32)(KERNELS + which * KERNEL); k.a = down ? 0 : 1.f / o->w; k.b = down ? used / o->h : 0; k.c = gain; k.d = strength; k.flags = o->fmt == VK_FORMAT_R16G16B16A16_SFLOAT; k.rx = 1; k.ry = used; add(stage, alpha ? BLUR_ALPHA : BLUR, { a }, o, k); };
    const s32 in = (s32)(S / T), real = depth->fmt == VK_FORMAT_R32_SFLOAT ? 8 : 0; const bool glow = p.bloom || p.lens || !(p.grain_off & 2);
    if (p.motion) { blur(1, speed, im.v[0], false, true); blur(2, im.v[0], im.v[1], true, true); blur(3, im.v[1], im.v[0], false, true); blur(4, im.v[0], im.v[1], true, true); }
    if (p.dof) {
        Push k{}; k.n = in; k.a = p.fuzz[0]; k.b = p.fuzz[1]; k.c = p.fuzz[2]; k.flags = real; add(1, FUZZY, { depth }, im.f[0], k); blur(2, im.f[0], im.f[1], false, false, 2); blur(3, im.f[1], im.f[0], true, false, 2, p.fuzz[3]);
        k = {}; k.F = (s32)F; add(4, FAR_SOURCE, { picture, im.f[0] }, im.far[0], k); k.a = S * 255.f / (128.f * F); k.rx = px; k.ry = py; add(5, FAR_BLUR, { im.far[0], im.f[0] }, im.far[1], k); }
    u32 at = 24;
    if (glow) {
        Push k{}; k.n = in; k.at = 32; k.a = p.bright[0]; k.b = p.bright[1]; k.flags = real; add(1, CAPTURE, { picture, depth }, im.b[0], k); blur(2, im.b[0], im.t[0], false); blur(3, im.t[0], im.b[0], true); for (u32 q = 1; q < L; q++) { blur(2 + q * 2, im.b[q - 1], im.t[q], false, false, 1, 1, p.used[q]); blur(3 + q * 2, im.t[q], im.b[q], true); }
        u32 stage = 2 + L * 2; Image* sum = im.b[L - 1]; for (u32 q = L - 1; q-- > 1;) { k = {}; k.at = (s32)q; k.n = (s32)(q == L - 2 ? L - 1 : L); add(stage++, UP_ADD, { im.b[q], sum }, im.u[q], k); sum = im.u[q]; } k = {}; k.n = (s32)L; k.a = p.whole; add(stage++, INTEGRATE, { im.b[0], sum }, im.i[0], k);
        add(stage++, LENS_IN_, { im.i[0] }, im.l0, {}); at = stage;
        if (p.lens) { add(at++, LENS_, { im.l0 }, im.l[0], {}); for (u32 q = 0; q < 2; q++) { blur(at++, im.l[0], im.l[1], false); blur(at++, im.l[1], im.l[0], true); } k = {}; k.flags = (p.bloom ? 1 : 0) | 2; add(at++, ADD, { im.i[0], im.l[0] }, im.i[1], k); } }
    { Push k{}; k.n = 2 * in; k.at = 160; k.flags = (s32)p.grain_off; add(at, GRAIN, { picture, im.l0 }, im.grain, k); }
    { Push k{}; const float N = S > 2 ? 8 : 4; k.n = (s32)N * 2; k.a = 1120.f * S / (65536 * N) * (2 * N - 1); k.b = 629.6f * S / (65536 * N) * (2 * N - 1); k.c = S / 128.f; k.rx = px; k.ry = py; const bool light = p.bloom || p.lens; k.flags = (p.motion ? 1 : 0) | (p.dof ? 2 : 0) | (light ? 4 : 0); add(at + 1, FINAL, { picture, im.v[1], im.f[0], im.far[1], p.lens ? im.i[1] : im.i[0] }, im.result, k); }
    std::stable_sort(list.begin(), list.end(), [](auto& a, auto& b) { return a.stage < b.stage; });

    // descriptor sets, kept for the pictures they name: from frame to frame those are the same ones
    struct Sets { VkDescriptorPool pool; std::vector<VkDescriptorSet> s; }; static std::map<std::vector<u32>, Sets> kept; static std::vector<u32> key; key.clear(); for (auto& x : list) { key.push_back(x.op); for (Image* i : x.in) key.push_back(i ? i->uid : 0); key.push_back(x.out->uid); }
    if (!kept.count(key)) {
        if (kept.size() >= 8) { for (auto& [k, s] : kept) release_later([q = s.pool] { vkDestroyDescriptorPool(vk.dev, q, nullptr); }); kept.clear(); }
        const u32 n = (u32)list.size(); Sets s; VkDescriptorPoolSize ps[3] = { { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, n * 5 }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, n * 2 }, { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, n } }; VkDescriptorPoolCreateInfo po{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; po.maxSets = n; po.poolSizeCount = 3; po.pPoolSizes = ps; VKC(vkCreateDescriptorPool(vk.dev, &po, nullptr, &s.pool));
        std::vector<VkDescriptorSetLayout> l(n, set_layout); s.s.resize(n); VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO }; ai.descriptorPool = s.pool; ai.descriptorSetCount = n; ai.pSetLayouts = l.data(); VKC(vkAllocateDescriptorSets(vk.dev, &ai, s.s.data()));
        auto view = [](Image* i) { return image_view(i, VK_IMAGE_VIEW_TYPE_2D, i->fmt, VK_IMAGE_ASPECT_COLOR_BIT, SW_ID, 0, 1); };
        for (u32 q = 0; q < n; q++) { auto& x = list[q]; VkDescriptorImageInfo ii[7]; for (u32 k = 0; k < 5; k++) { Image* i = x.in[k] ? x.in[k] : dummy; const bool drawn = i == picture || i == depth || i == speed; ii[k] = { i->fmt == VK_FORMAT_R32_SFLOAT ? point : smooth, view(i), drawn ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL }; }
            ii[5] = { VK_NULL_HANDLE, view(x.wide ? dummy : x.out), VK_IMAGE_LAYOUT_GENERAL }; ii[6] = { VK_NULL_HANDLE, view(x.wide ? x.out : dummy_wide), VK_IMAGE_LAYOUT_GENERAL }; VkDescriptorBufferInfo bi{ params.b, 0, VK_WHOLE_SIZE };
            VkWriteDescriptorSet w[3]{}; for (auto& y : w) { y.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; y.dstSet = s.s[q]; } w[0].descriptorCount = 5; w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[0].pImageInfo = ii; w[1].dstBinding = 5; w[1].descriptorCount = 2; w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; w[1].pImageInfo = ii + 5; w[2].dstBinding = 7; w[2].descriptorCount = 1; w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[2].pBufferInfo = &bi; vkUpdateDescriptorSets(vk.dev, 3, w, 0, nullptr); }
        kept.emplace(key, std::move(s)); }
    const auto& sets = kept[key].s;

    pass_end(); for (Image* i : { picture, depth, speed }) if (i) image_use(i, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false); std::vector<VkImage> first; for (Image* i : fresh) if (i != im.result && i != im.grain) { first.push_back(i->i); i->layout = VK_IMAGE_LAYOUT_GENERAL; } fresh.clear();
    image_use(im.result, VK_IMAGE_LAYOUT_GENERAL, true); image_use(im.grain, VK_IMAGE_LAYOUT_GENERAL, true); for (Image* i : owned) i->last_batch = cur->id;
    cmd_fn([first = std::move(first), par = par](VkCommandBuffer cb) {
        for (VkImage i : first) { VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER }; b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT; b.newLayout = VK_IMAGE_LAYOUT_GENERAL; b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = i; b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b); }
        VkMemoryBarrier m{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; m.srcAccessMask = VK_ACCESS_SHADER_READ_BIT; m.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &m, 0, nullptr, 0, nullptr); vkCmdUpdateBuffer(cb, params.b, 0, par.size() * 4, par.data());
        // what the RSX drew: image_use has made it readable for fragment shaders, and here it is a compute shader that reads
        m.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT; m.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &m, 0, nullptr, 0, nullptr); }, "post begins", 20200);
    struct Go { u32 op; bool wait; VkDescriptorSet s; Push k; }; std::vector<Go> go; for (u32 q = 0; q < list.size(); q++) go.push_back({ list[q].op, q && list[q].stage != list[q - 1].stage, sets[q], list[q].k });
    auto run = [](VkCommandBuffer cb, const Go* g, size_t n) { u32 bound = ~0u; for (; n--; g++) {
        if (g->wait) { VkMemoryBarrier m{ VK_STRUCTURE_TYPE_MEMORY_BARRIER }; m.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; m.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT; vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &m, 0, nullptr, 0, nullptr); }
        if (bound != g->op) vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[bound = g->op]); vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &g->s, 0, nullptr); vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof g->k, &g->k); vkCmdDispatch(cb, (u32)(g->k.w + 7) / 8, (u32)(g->k.h + 7) / 8, 1); } };
    if (marks_on) { static const char* const N[] = { "BLUR", "BLUR_ALPHA", "FUZZY", "CAPTURE", "UP_ADD", "INTEGRATE", "LENS_IN", "LENS", "ADD", "GRAIN", "FAR_SOURCE", "FAR_BLUR", "FINAL" }; static std::map<std::string, u32> ids; for (auto& g : go) { char b[64]; snprintf(b, sizeof b, "post %s %dx%d", N[g.op], g.k.w, g.k.h); auto i = ids.emplace(b, 20201 + (u32)ids.size()).first; g.wait = true; cmd_fn([g, run](VkCommandBuffer cb) { run(cb, &g, 1); }, i->first.c_str(), i->second); } }
    else cmd_fn([go = std::move(go), run](VkCommandBuffer cb) { run(cb, go.data(), go.size()); }, "post effects", 20000);
    image_use(im.result, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false); image_use(im.grain, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false);
}
Image* hd_result() { return im.result; } Image* hd_grain() { return im.grain; }
}
