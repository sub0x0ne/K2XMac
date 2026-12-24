// Programs and the pipelines made from them. Compilation runs on background threads; every pipeline ever used is remembered on disk
// and prepared at the next start, so a compile can only interrupt play the first time a combination appears.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <share.h>
#include <io.h>
#else
#include <chrono>
#include <pthread.h>
#include <sys/file.h>
#include <unistd.h>
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include "pipeline.h"
#include "watch.h"
#include "../gcm.h"
#include "../runtime.h"
#include "../cpus.h"
#include "../rsx_backend.h"
#include <array>
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace rsx {
extern u32 guest_tick; // memory.h
u64 stat_flips, stat_pipelines, stat_pipeline_stall_us; std::atomic<u64> stat_pipeline_stalls;

// ---- programs
static std::deque<VProg> vprogs; static std::deque<FProg> fprogs;      // only ever grow, so addresses stay valid
static std::unordered_map<u64, VProg*> vmap; static std::unordered_multimap<u64, FProg*> fmap; // fmap: by structure hash
static std::mutex prog_mutex;
static bool all_known;                                                   // the pack of the whole game is loaded (2,724 fragment programs)
static VProg* vprog_by_id(u32 id) { std::lock_guard g(prog_mutex); return &vprogs[id]; }
static FProg* fprog_by_id(u32 id) { std::lock_guard g(prog_mutex); return &fprogs[id]; }

VProg* vprog_get(const u8* code, u32 max) {
    u32 n = 0; while (n < max && !(code[n * 16 + 15] & 1)) n++;          // the last instruction carries the end bit
    u64 h = hash_bytes(code, std::min(n + 1, max) * 16); auto it = vmap.find(h); if (it != vmap.end()) return it->second;
    VpInfo info = vp_scan(code, max);
    std::lock_guard g(prog_mutex); vprogs.push_back({ (u32)vprogs.size(), h, { code, code + info.count * 16 }, std::move(info) }); return vmap[h] = &vprogs.back();
}
// Structure hash: the microcode with every inline constant zeroed. Programs that differ only in literals share it and are told
// apart by comparing the constants that are not patched.
static u64 structure_hash(const u8* code, const FpInfo& i, bool wide, std::vector<u8>& zeroed) {
    zeroed.assign(code, code + i.size); for (u16 q : i.consts) memset(&zeroed[q * 16], 0, 16);
    return hash_bytes(zeroed.data(), zeroed.size()) ^ (u64)wide << 63;
}
static FProg* fprog_add(const u8* code, FpInfo info, std::vector<u16> buffered, bool wide, bool known, u64 structure) {
    std::vector<u8> c(code, code + info.size); for (u16 q : buffered) memset(&c[q * 16], 0, 16);
    u64 h = hash_bytes(c.data(), c.size()) ^ (u64)wide << 63;
    for (auto [a, b] = fmap.equal_range(structure); a != b; ++a) if (a->second->hash == h && a->second->buffered == buffered) return a->second;
    std::lock_guard g(prog_mutex); fprogs.push_back({ (u32)fprogs.size(), h, std::move(c), std::move(info), std::move(buffered), wide, known });
    return fmap.emplace(structure, &fprogs.back())->second;
}
static bool same_program(const FProg& p, const u8* code) { // equal outside the buffered quads
    u32 at = 0; for (u16 q : p.buffered) { u32 e = q * 16; if (e > at && memcmp(code + at, &p.code[at], e - at)) return false; at = e + 16; }
    return at >= p.info.size || !memcmp(code + at, &p.code[at], p.info.size - at);
}
void programs_load(const char* path) {
    FILE* f = fopen(path, "rb"); if (!f) { kz_log("gpu: %s is missing: all inline shader constants go through buffers (tools/shaders/pack.py writes it)", path); return; }
    std::vector<u8> d; fseek(f, 0, SEEK_END); d.resize(ftell(f)); rewind(f); size_t got = fread(d.data(), 1, d.size(), f); fclose(f);
    if (got != d.size() || d.size() < 8 || memcmp(d.data(), "KZP1", 4)) kz_fatal(nullptr, "gpu: %s is damaged", path);
    u32 n; memcpy(&n, &d[4], 4); size_t at = 8; u32 kept = 0; std::vector<u8> z;
    for (u32 i = 0; i < n; i++) {
        u32 h[4]; if (at + 24 > d.size()) kz_fatal(nullptr, "gpu: %s is cut short", path);
        memcpy(h, &d[at], 16); at += 24; if (at + h[3] * 2ull + 2 + h[2] > d.size() + 2) kz_fatal(nullptr, "gpu: %s is cut short", path);
        std::vector<u16> q(h[3]); memcpy(q.data(), &d[at], h[3] * 2); at += (h[3] * 2 + 3) & ~3u; const u8* code = &d[at]; at += h[2]; if (!h[0]) continue;
        FpInfo info = fp_scan(code, h[2], h[1]); bool wide = h[1] & 0x40; u64 s = structure_hash(code, info, wide, z);
        fprog_add(code, std::move(info), std::move(q), wide, true, s); kept++;
    }
    all_known = kept >= 2500;
    kz_log("gpu: %u known fragment programs, %zu after removing patched constants", kept, fprogs.size());
}
const char* where_now();
static FProg* program_at(u32 ea, u32 control) {
    // Between two looks at the same address the microcode is the same as long as the engine has sent no new commands (guest_tick) and the queue itself has written nothing there.
    struct Last { FProg* p = nullptr; u32 tick = 0, gen = 0; }; static std::unordered_map<u64, Last> seen; bool wide = control & 0x40; Last& l = seen[(u64)wide << 32 | ea]; const u8* code = g_mem + ea; const bool now = l.p && l.tick == guest_tick && !rsx_capturing();
    const u32 gen = watch_gen(ea) + (l.p ? watch_gen(ea + l.p->info.size - 1) : 0); if (now && l.gen == gen) return l.p; l.tick = guest_tick; struct Keep { Last& l; u32 ea; ~Keep() { l.gen = watch_gen(ea) + (l.p ? watch_gen(ea + l.p->info.size - 1) : 0); } } keep{ l, ea };
    FProg*& s = l.p; if (s) { if (rsx_capturing()) rsx_capture_memory(ea, s->info.size); if (same_program(*s, code)) return s; }
    // The engine writes patched copies of its programs to new addresses all the time. Candidates are found by the first instruction, which holds no constant.
    static std::unordered_map<u64, std::vector<FProg*>> starts; u64 first; memcpy(&first, code, 8); u64 second; memcpy(&second, code + 8, 8); auto& cand = starts[(first ^ second * 0x9E3779B97F4A7C15ull) + wide];
    for (size_t i = 0; i < cand.size(); i++) if (same_program(*cand[i], code)) { s = cand[i]; if (i) std::swap(cand[i], cand[i - 1]); if (rsx_capturing()) rsx_capture_memory(ea, s->info.size); return s; }
    FpInfo info; try { info = fp_scan(code, 1024 * 16, control); } catch (Unhandled&) { if (all_known) return nullptr; throw; } if (rsx_capturing()) rsx_capture_memory(ea, info.size);
    static std::vector<u8> z; u64 h = structure_hash(code, info, wide, z); FProg* spare = nullptr;
    for (auto [a, b] = fmap.equal_range(h); a != b; ++a) { FProg* p = a->second; if (!p->known) spare = p; else if (same_program(*p, code)) { cand.push_back(p); return s = p; } }
    if (spare) return s = spare;                                         // an unknown program keeps all constants in the buffer, so equal structure is enough
    if (all_known) { // every program of the game is in the pack: what is not is memory that holds something else (docs/STATUS.md 21 December 2026). One that comes back unchanged is taken all the same
        struct Strange { u32 seen = 0, flip = ~0u; }; static std::unordered_map<u64, Strange> strange; static u32 total; Strange& t = strange[h]; if (t.flip != stat_flips) { t.flip = (u32)stat_flips; t.seen++; }
        total++; if (total <= 8 || !(total & total - 1)) kz_log("gpu: fragment program at %08X (%u bytes) is not one of the game's (%u so far, %s)", ea, info.size, total, where_now());
        if (t.seen < 4) return nullptr;
        try { FpOptions o{}; o.control = control; o.outputs = 1; fp_translate(code, info, info.consts, o); } catch (Unhandled&) { return nullptr; }
    }
    kz_log("gpu: fragment program at %08X (%u bytes, %zu constants) is not among the known ones (%s)", ea, info.size, info.consts.size(), where_now());
    std::vector<u16> all = info.consts; return s = fprog_add(code, std::move(info), std::move(all), wide, false, h);
}
// The engine builds a frame in blocks of 256 KB: commands from the front, its patched copies of programs from the back. A job goes on to a new block without copying a program again whose
// copy it still has in the old one, and the new block begins with a label (LABELS+480) that gives the old one back. The console's chip has read ahead by then: labels are written when the
// draws before them are finished. Here the queue can stand at that place waiting for the job, while another job already fills the old block; the first draw of the new one then found
// something else in place of its program (Corinth River, the building in front of the mounted gun; docs/STATUS.md 21 December 2026). So a copy is kept of what each address held when it was
// last used, and a draw that finds no program there gets it.
u32 program_blocks; u64 stat_programs_kept, stat_programs_lost;          // counts those labels; how often a kept copy was needed, and how often there was none
FProg* fprog_get(u32 ea, u32 control, const u8** code) {
    struct Kept { FProg* p = nullptr; u32 block = 0, tick = ~0u; std::vector<u8> consts; }; static std::unordered_map<u64, Kept> kept; static std::vector<u8> image;
    FProg* p = program_at(ea, control); if (code) *code = g_mem + ea; Kept& k = kept[(u64)(control & 0x40 ? 1 : 0) << 32 | ea];
    static const bool test = getenv("KZ_TEST_KEPT") != nullptr; if (test && p && k.p == p && k.tick == guest_tick) p = nullptr; // tests: as if the memory were lost after the first draw
    if (p) {
        if (k.p != p || k.tick != guest_tick) { k.p = p; k.tick = guest_tick; k.consts.resize(p->buffered.size() * 16); u8* o = k.consts.data(); for (u16 q : p->buffered) { memcpy(o, g_mem + ea + q * 16, 16); o += 16; } }
        k.block = program_blocks; return p;
    }
    if (!k.p || program_blocks - k.block > 2) { if (const u64 n = ++stat_programs_lost; !(n & n - 1)) kz_log("gpu: a draw without a program is left out (%llu so far)", n); return nullptr; }
    if (const u64 n = ++stat_programs_kept; !(n & n - 1)) kz_log("gpu: a program's memory was given to something else before its last draw: the copy kept of it is used (%llu times so far)", n);
    image = k.p->code; const u8* i = k.consts.data(); for (u16 q : k.p->buffered) { memcpy(&image[q * 16], i, 16); i += 16; } if (code) *code = image.data(); return k.p;
}
void fprog_constants(const FProg& p, const u8* code, u8* out) {
#if defined(__aarch64__)
    for (u16 q : p.buffered) { vst1q_u8(out, vrev16q_u8(vld1q_u8(code + q * 16))); out += 16; }
#else
    const __m128i order = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14); // big-endian halves, low half first
    for (u16 q : p.buffered) { _mm_storeu_si128((__m128i*)out, _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(code + q * 16)), order)); out += 16; }
#endif
}

// ---- pipelines
struct Job { PipeKey key; Pipeline* pipe; std::atomic<int> state{ 0 }; }; // 0 waiting, 1 running, 2 finished
struct KeyHash { size_t operator()(const PipeKey& k) const { return hash_bytes(&k, sizeof k); } };
struct KeyEq { bool operator()(const PipeKey& a, const PipeKey& b) const { return !memcmp(&a, &b, sizeof a); } };
static std::unordered_map<PipeKey, Pipeline*, KeyHash, KeyEq> pipes;
static std::unordered_map<Pipeline*, Job*> jobs; static std::mutex job_mutex; static std::condition_variable job_cv, job_done; static std::deque<Job*> urgent, background;
static VkPipelineCache cache; static std::string dir; static std::atomic<u32> pending{ 0 }, unsaved{ 0 }; static FILE* key_file;

static VkShaderModule module_of(const u32* w, size_t n) {
    VkShaderModuleCreateInfo ci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO }; ci.codeSize = n * 4; ci.pCode = w;
    VkShaderModule m; VKC(vkCreateShaderModule(vk.dev, &ci, nullptr, &m)); return m;
}
static VkPipelineColorBlendAttachmentState blend_of(u32 b) {
    return { b & 1, (VkBlendFactor)(b >> 1 & 31), (VkBlendFactor)(b >> 6 & 31), (VkBlendOp)(b >> 11 & 7), (VkBlendFactor)(b >> 14 & 31), (VkBlendFactor)(b >> 19 & 31), (VkBlendOp)(b >> 24 & 7), b >> 27 & 15 };
}
struct Stages { // the parts that engine and helper pipelines share
    VkPipelineShaderStageCreateInfo st[2]{};
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO }; VkPipelineColorBlendAttachmentState at[4]{};
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipeline create(VkShaderModule v, VkShaderModule f, const TargetKey& t, const std::vector<VkDynamicState>& dyn, VkPipelineCache c) {
        for (int i = 0; i < 2; i++) { st[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO; st[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; st[i].module = i ? f : v; st[i].pName = "main"; }
        vp.viewportCount = vp.scissorCount = 1; rs.lineWidth = 1; ms.rasterizationSamples = (VkSampleCountFlagBits)t.samples;
        cb.attachmentCount = 0; for (u32 i = 0; i < 4; i++) if (t.color[i]) cb.attachmentCount = i + 1;
        cb.pAttachments = at; dy.dynamicStateCount = (u32)dyn.size(); dy.pDynamicStates = dyn.data();
        VkGraphicsPipelineCreateInfo ci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO }; ci.stageCount = 2; ci.pStages = st; ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp; ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds; ci.pColorBlendState = &cb; ci.pDynamicState = &dy; ci.layout = pipe_layout; ci.renderPass = render_pass(t);
        VkPipeline p; VKC(vkCreateGraphicsPipelines(vk.dev, c, 1, &ci, nullptr, &p)); return p;
    }
};
static std::array<std::vector<u32>, 2> translate(const PipeKey& k) { // throws Unhandled
    VProg* v = vprog_by_id(k.vprog); FProg* p = fprog_by_id(k.fprog);
    VpOptions vo; memcpy(vo.attr, k.attr, sizeof k.attr); vo.reads = k.reads; vo.points = k.points;
    FpOptions fo; fo.control = k.control; memcpy(fo.tex, k.tex, 16); fo.alpha_func = k.alpha_func; fo.srgb = k.srgb; fo.stipple = k.stipple; fo.point_sprite = k.sprite; fo.centroid = k.centroid; fo.samples = k.samples; fo.outputs = 0; for (int i = 0; i < 4; i++) if (k.color[i]) fo.outputs |= 1 << i;
    return { vp_translate(v->code.data(), v->info, vo), fp_translate(p->code.data(), p->info, p->buffered, fo) };
}
static VkPipeline build(const PipeKey& k) {
    VProg* v = vprog_by_id(k.vprog); FProg* p = fprog_by_id(k.fprog); VkShaderModule m[2];
    try { auto c = translate(k); for (int i = 0; i < 2; i++) m[i] = module_of(c[i].data(), c[i].size());
        if (static const char* const dump = getenv("KZ_SPV_DUMP"); dump) for (int i = 0; i < 2; i++) { char n[600]; snprintf(n, sizeof n, "%s/%016llX.%s.spv", dump, (unsigned long long)(i ? p->hash : v->hash), i ? "frag" : "vert"); if (FILE* f = fopen(n, "wb")) { fwrite(c[i].data(), 4, c[i].size(), f); fclose(f); } } // tests: the modules as SPIR-V (the last pipeline of a program wins)
    } catch (Unhandled& e) { kz_fatal(nullptr, "gpu: vertex program %016llX, fragment program %016llX: %s", v->hash, p->hash, e.what()); }
    Stages s; DrawState fx{}; memcpy(&fx.cull, k.fixed, sizeof k.fixed); static const VkPrimitiveTopology cls[] = { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    s.ia.topology = vk.eds ? cls[k.topology_class] : (VkPrimitiveTopology)fx.topology;
    s.rs.depthClampEnable = k.depth_clamp; s.rs.polygonMode = (VkPolygonMode)k.polygon; s.rs.cullMode = fx.cull; s.rs.frontFace = (VkFrontFace)fx.front; s.rs.depthBiasEnable = VK_TRUE;
    VkSampleMask mask = k.sample_mask; s.ms.pSampleMask = &mask; s.ms.alphaToCoverageEnable = k.alpha_to_coverage; s.ms.alphaToOneEnable = k.alpha_to_one;
    s.ds.depthTestEnable = fx.depth_test; s.ds.depthWriteEnable = fx.depth_write; s.ds.depthCompareOp = (VkCompareOp)fx.depth_func; s.ds.depthBoundsTestEnable = vk.feat.depthBounds ? fx.bounds_test : VK_FALSE; s.ds.stencilTestEnable = fx.stencil_test;
    for (int i = 0; i < 2; i++) { auto& o = i ? s.ds.back : s.ds.front; o.failOp = (VkStencilOp)fx.st_fail[i]; o.depthFailOp = (VkStencilOp)fx.st_zfail[i]; o.passOp = (VkStencilOp)fx.st_pass[i]; o.compareOp = (VkCompareOp)fx.st_func[i]; }
    TargetKey t; t.depth = k.depth; t.samples = k.samples & SAMPLES_COUNT; if (t.samples > 2 && k.samples & SAMPLES_MORE) { s.ms.sampleShadingEnable = VK_TRUE; s.ms.minSampleShading = .5f; } /* one run for two samples: Fp::pair */ for (int i = 0; i < 4; i++) if ((t.color[i] = k.color[i])) s.at[i] = blend_of(k.blend[i]);
    s.cb.logicOpEnable = k.logic != 0; s.cb.logicOp = (VkLogicOp)(k.logic ? k.logic - 1 : 0);
    std::vector<VkDynamicState> dy = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_LINE_WIDTH };
    if (vk.feat.depthBounds) dy.push_back(VK_DYNAMIC_STATE_DEPTH_BOUNDS);
    if (vk.eds) {
        dy.insert(dy.end(), { VK_DYNAMIC_STATE_CULL_MODE_EXT, VK_DYNAMIC_STATE_FRONT_FACE_EXT, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT, VK_DYNAMIC_STATE_STENCIL_OP_EXT });
        if (vk.feat.depthBounds) dy.push_back(VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE_EXT);
    }
    VkPipeline r = s.create(m[0], m[1], t, dy, cache); for (auto x : m) vkDestroyShaderModule(vk.dev, x, nullptr);
    return r;
}
static thread_local bool wanted_now; // the draw waits for it
static void run(Job* j) {
    static const int slow = [] { const char* e = getenv("KZ_SLOW_PIPELINES"); return e ? atoi(e) : 0; }();
    if (slow && wanted_now) std::this_thread::sleep_for(std::chrono::milliseconds(slow)); // tests: a driver that takes so many ms for a pipeline (AMD RX 6700 XT: 20 to 40, at times 600)
    VkPipeline p = build(j->key); j->pipe->p = p;
    { std::lock_guard g(job_mutex); j->state = 2; j->pipe->ready.store(true, std::memory_order_release); } job_done.notify_all(); unsaved++; pending--;
}
static void save_cache() {
    if (dir.empty() || !unsaved.exchange(0)) return;
    size_t n = 0; vkGetPipelineCacheData(vk.dev, cache, &n, nullptr); std::vector<u8> d(n); if (vkGetPipelineCacheData(vk.dev, cache, &n, d.data()) != VK_SUCCESS) return;
    std::string t = dir + "/driver_cache.tmp"; FILE* f = fopen(t.c_str(), "wb"); if (!f) return;
    bool ok = fwrite(d.data(), 1, n, f) == n; ok &= !fclose(f);
#ifdef _WIN32
    if (ok) MoveFileExA(t.c_str(), (dir + "/driver_cache.bin").c_str(), MOVEFILE_REPLACE_EXISTING);
#else
    if (ok) rename(t.c_str(), (dir + "/driver_cache.bin").c_str());
#endif
}
static std::mutex save_mutex; static bool stopping;
static void worker() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); SetThreadDescription(GetCurrentThread(), L"gpu pipelines");
#elif defined(__APPLE__)
    pthread_setname_np("gpu pipelines");
    pthread_set_qos_class_self_np(QOS_CLASS_DEFAULT, 0);
#endif
    for (;;) {
        Job* j; bool now; { std::unique_lock g(job_mutex); job_cv.wait(g, [] { return !urgent.empty() || !background.empty(); }); now = !urgent.empty(); auto& q = urgent.empty() ? background : urgent; j = q.front(); q.pop_front(); }
        int z = 0; if (j->state.compare_exchange_strong(z, 1)) { wanted_now = now; run(j); }
        if (!pending) { std::lock_guard g(save_mutex); if (!pending && !stopping) save_cache(); }
    }
}
static Pipeline* enqueue(const PipeKey& k, bool now) {
    auto* p = new Pipeline; auto* j = new Job; j->key = k; j->pipe = p; pipes[k] = p; pending++; stat_pipelines++;
    { std::lock_guard g(job_mutex); jobs[p] = j; (now ? urgent : background).push_back(j); } job_cv.notify_one(); return p;
}
static constexpr u32 RECORD_OLD = 0x314B505A, RECORD = 0x324B505A;         // the old one has no checksum
static u32 checksum(const u8* p, size_t n) { u32 h = 0x811C9DC5; for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x01000193; return h; }
// The list on disk knows the engine's two samples only, whatever MSAA the player uses: the rest follows from that (sampled).
static PipeKey plain(PipeKey k) {
    if (k.samples & SAMPLES_RAISED) { k.sample_mask = (u16)((k.sample_mask & raised_mask(1, k.samples & SAMPLES_COUNT) ? 1 : 0) | (k.sample_mask & raised_mask(2, k.samples & SAMPLES_COUNT) ? 2 : 0)); k.samples = 2; } k.samples &= SAMPLES_COUNT;
    for (u8& t : k.tex) if ((t & 7) == TK_QUINCUNX) t &= ~(TK_BOX | TK_SAMPLES); return k; }
static PipeKey raised(PipeKey k, u32 n, u32 resolve) { // the same draw with other MSAA
    if (n > 2 && k.samples == 2) { k.samples = (u8)(n | SAMPLES_RAISED); k.sample_mask = raised_mask(k.sample_mask, n); }
    for (u8& t : k.tex) { if (n > 2 && t & (TK_MS | TK_MSD)) k.samples |= SAMPLES_MORE; if ((t & 7) == TK_QUINCUNX && resolve) t |= resolve == 1 ? TK_BOX : TK_BOX | TK_SAMPLES; } return k; }
// The list is the same for every card: the engine's depth is written as D24S8. Cards without that format (AMD) draw with D32S8, and a pipeline made for the other one is of no use to them:
// the shipped list, made on an NVIDIA card, had them compile nearly all pipelines again while the game was played (RX 6700 XT: 747 in seven minutes, 20 to 40 ms each).
static PipeKey for_list(PipeKey k) { k = plain(k); if (k.depth == VK_FORMAT_D32_SFLOAT_S8_UINT) k.depth = VK_FORMAT_D24_UNORM_S8_UINT; return k; }
static PipeKey for_card(PipeKey k) {
    if (k.depth != VK_FORMAT_D24_UNORM_S8_UINT && k.depth != VK_FORMAT_D32_SFLOAT_S8_UINT) return k; k.depth = (u16)vk.depth24;
    if (vk.depth24 != VK_FORMAT_D24_UNORM_S8_UINT) for (u8& t : k.tex) if (t & TK_MSD) t &= ~TK_MSD;   // only a D24 depth is read from the multisampled image itself (surface_textures)
    return k; }
static std::unordered_map<PipeKey, bool, KeyHash, KeyEq> on_disk;
static void key_write(const PipeKey& k) { // {RECORD, vertex bytes, fragment bytes, buffered count and flags, checksum of the rest}, key, vertex code, fragment code, buffered quads
    if (!key_file) return; on_disk[k] = true;
    VProg& v = vprogs[k.vprog]; FProg& f = fprogs[k.fprog]; u32 h[5] = { RECORD, (u32)v.code.size(), (u32)f.code.size(), (u32)f.buffered.size() | (u32)f.wide << 30 | (u32)f.known << 31 };
    std::vector<u8> b; auto put = [&](const void* p, size_t n) { b.insert(b.end(), (const u8*)p, (const u8*)p + n); }; put(h, 20); put(&k, sizeof k); put(v.code.data(), v.code.size()); put(f.code.data(), f.code.size()); put(f.buffered.data(), f.buffered.size() * 2);
    h[4] = checksum(b.data() + 20, b.size() - 20) ^ h[1] ^ h[2] << 8 ^ h[3]; memcpy(&b[16], &h[4], 4); fwrite(b.data(), 1, b.size(), key_file); fflush(key_file);
}
Pipeline* pipeline_get(const PipeKey& k) {
    static PipeKey last; static Pipeline* lp; if (lp && !memcmp(&last, &k, sizeof k)) return lp;
    auto it = pipes.find(k); last = k; if (it != pipes.end()) return lp = it->second;
    lp = enqueue(k, true); if (const PipeKey p = for_list(k); !on_disk.count(p)) key_write(p); return lp;
}
VkPipeline pipeline_wait(Pipeline* p) { // called by the recorder: the draw cannot be skipped
    Job* j; { std::lock_guard g(job_mutex); j = jobs[p]; } const u64 s = gcm_time_ns(); int z = 0;
    if (j->state.compare_exchange_strong(z, 1)) { wanted_now = true; run(j); wanted_now = false; } else { std::unique_lock g(job_mutex); job_done.wait(g, [&] { return j->state == 2; }); }
    stat_pipeline_stalls++; stat_pipeline_stall_us += (gcm_time_ns() - s) / 1000; return p->p;
}
void pipelines_for(u32 n, u32 resolve) {
    if (n == 2 && !resolve) return; std::vector<PipeKey> l; u32 c = 0; for (auto& [k, p] : pipes) if (const PipeKey q = plain(k); !memcmp(&q, &k, sizeof k)) if (const PipeKey r = raised(k, n, resolve); memcmp(&r, &k, sizeof k) && !pipes.count(r)) l.push_back(r);
    for (auto& k : l) { enqueue(k, false); c++; } if (c) kz_log("gpu: preparing %u pipelines for the new antialiasing", c);
}
u32 pipeline_pending() { return pending; }
void pipeline_save() { std::lock_guard g(save_mutex); if (cache) save_cache(); }
static constexpr u32 KEY_VERSION = 1u << 16 | (u32)sizeof(PipeKey);       // raise the high half when the meaning of a key changes
void pipeline_init(const std::string& d, u32 threads) {
    dir = d; std::vector<u8> data;
    auto read = [&](const char* n) { data.clear(); if (dir.empty()) return; if (FILE* f = fopen((dir + n).c_str(), "rb")) { fseek(f, 0, SEEK_END); data.resize(ftell(f)); rewind(f); data.resize(fread(data.data(), 1, data.size(), f)); fclose(f); } };
    read("/driver_cache.bin"); VkPipelineCacheCreateInfo ci{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO }; ci.initialDataSize = data.size(); ci.pInitialData = data.data(); // the driver ignores data of another driver
    if (const VkResult e = vkCreatePipelineCache(vk.dev, &ci, nullptr, &cache); e != VK_SUCCESS) { kz_log("gpu: the driver refuses driver_cache.bin (%d, %zu bytes): it is damaged and is built anew", (int)e, data.size()); ci.initialDataSize = 0; ci.pInitialData = nullptr; VKC(vkCreatePipelineCache(vk.dev, &ci, nullptr, &cache)); }
    u32 n = threads ? threads : std::max(1u, cpu_count() / 2 - 1); for (u32 i = 0; i < n; i++) std::thread(worker).detach();
    if (dir.empty()) return;
    // One running game writes the list; further ones only read it.
    const std::string path = dir + "/pipelines.bin"; read("/pipelines.bin"); if (FILE* f = fopen(path.c_str(), "ab")) fclose(f);
#ifdef _WIN32
    key_file = _fsopen(path.c_str(), "r+b", _SH_DENYWR);
#else
    key_file = fopen(path.c_str(), "r+b");
    if (key_file && flock(fileno(key_file), LOCK_EX | LOCK_NB) != 0) { fclose(key_file); key_file = nullptr; }
#endif
    u32 v = 0, count = 0, bad = 0, old = 0; if (data.size() >= 4) memcpy(&v, data.data(), 4); std::vector<PipeKey> keys; std::vector<u8> z; bool known = v == KEY_VERSION;
    for (size_t at = known ? 4 : data.size(); at + 20 + sizeof(PipeKey) <= data.size();) { // whatever is damaged is left out: the search goes on byte by byte until the next record
        u32 h[5]; memcpy(h, &data[at], 20); const bool o = h[0] == RECORD_OLD; const size_t head = o ? 16 : 20; u32 nb = h[3] & 0xFFFF; const u64 size = head + sizeof(PipeKey) + h[1] + (u64)h[2] + nb * 2ull;
        if ((h[0] != RECORD && !o) || h[1] > 65536 || h[2] > 1 << 20 || at + size > data.size() || (!o && (checksum(&data[at + 20], (size_t)size - 20) ^ h[1] ^ h[2] << 8 ^ h[3]) != h[4])) { bad += h[0] == RECORD || o; at++; continue; }
        PipeKey k; memcpy(&k, &data[at + head], sizeof k); const u8* vc = &data[at + head + sizeof k], * fc = vc + h[1]; std::vector<u16> q(nb); memcpy(q.data(), fc + h[2], nb * 2); bool wide = h[3] >> 30 & 1;
        try { k.vprog = vprog_get(vc, h[1] / 16)->id; FpInfo info = fp_scan(fc, h[2], wide ? 0x40 : 0); u64 s = structure_hash(fc, info, wide, z); FProg* fp = fprog_add(fc, std::move(info), std::move(q), wide, h[3] >> 31, s); if (all_known && !fp->known) { bad++; at += (size_t)size; continue; } /* damaged programs that earlier versions remembered */ k.fprog = fp->id; if (o) { old++; translate(k); } } catch (Unhandled&) { bad++; at++; continue; }
        { // lists from before every enabled target got the program's output (the sky writes targets 1 to 3 and leaves 0 at zero): the target in the gap
            const u32 om = fprogs[k.fprog].info.out_mask; int top = -1; for (int i = 0; i < 4; i++) if (k.color[i]) top = i;
            for (int i = 0; i < top; i++) if (!k.color[i] && !(om >> i & 1)) { k.color[i] = k.color[top]; k.blend[i] = blend_bits(false, 0, 0, 0, 0, 0, 0, k.blend[top] >> 27); } }
        const PipeKey l = for_list(k); if (!on_disk.count(l)) { on_disk[l] = true; keys.push_back(l); } // a list from before has both formats
        if (const PipeKey c = for_card(k); !pipes.count(c)) { enqueue(c, false); count++; } at += (size_t)size;
    }
    // Lists made before the lights read the multisampled surfaces themselves (TK_MS): the same programs in that form. The engine keeps the depth on unit 9 and the rest of the
    // G-buffer on 10 to 12; passes over the whole picture have the depth on 0 or 1.
    std::vector<PipeKey> more; for (const PipeKey& k : keys) { PipeKey m = k; for (int n = 0; n < 16; n++) if (m.tex[n] & TK_SAMPLES && !(m.tex[n] & (TK_MS | TK_MSD))) m.tex[n] |= n == 9 || n < 2 ? TK_MSD : n >= 10 && n <= 12 ? TK_MS : 0; if (memcmp(&m, &k, sizeof m)) { if (const PipeKey c = for_card(m); !pipes.count(c)) { enqueue(c, false); count++; } if (!on_disk.count(m)) { on_disk[m] = true; more.push_back(m); } } }
    if (count) kz_log("gpu: preparing %u pipelines from earlier runs%s", count, vk.depth24 == VK_FORMAT_D24_UNORM_S8_UINT ? "" : ", with 32-bit depth"); if (bad) kz_log("gpu: %u damaged entries in %s are left out", bad, path.c_str());
    if (!key_file) { kz_log("gpu: %s is in use by another game, this one only reads it", path.c_str()); return; }
    if (!known || bad || old) {
#ifdef _WIN32
        _chsize_s(_fileno(key_file), 0);
#else
        if (ftruncate(fileno(key_file), 0) != 0) {}
#endif
        rewind(key_file); v = KEY_VERSION; fwrite(&v, 4, 1, key_file); for (auto& k : keys) key_write(k); fflush(key_file);
    } else fseek(key_file, 0, SEEK_END);
    for (auto& k : more) key_write(k); fflush(key_file);
}

// ---- render passes and framebuffers. Contents are always loaded and stored: what the engine no longer needs is not known here.
VkRenderPass render_pass(const TargetKey& k) {
    static std::mutex m; static std::map<TargetKey, VkRenderPass> all; std::lock_guard g(m); VkRenderPass& r = all[k]; if (r) return r;
    VkAttachmentDescription a[5]{}; VkAttachmentReference c[4], z; u32 n = 0, nc = 0;
    auto att = [&](u16 f, VkImageLayout l) { a[n].format = (VkFormat)f; a[n].samples = (VkSampleCountFlagBits)k.samples; a[n].loadOp = a[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a[n].storeOp = a[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE; a[n].initialLayout = a[n].finalLayout = l; return VkAttachmentReference{ n++, l }; };
    for (u32 i = 0; i < 4; i++) if (k.color[i]) { c[i] = att(k.color[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); nc = i + 1; } else c[i] = { VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
    if (k.depth) z = att(k.depth & ~(DEPTH_READ_ONLY | DEPTH_GENERAL), k.depth & DEPTH_GENERAL ? VK_IMAGE_LAYOUT_GENERAL : k.depth & DEPTH_READ_ONLY ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkSubpassDescription s{}; s.colorAttachmentCount = nc; s.pColorAttachments = c; s.pDepthStencilAttachment = k.depth ? &z : nullptr;
    const VkPipelineStageFlags st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const VkAccessFlags wr = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, rd = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    VkSubpassDependency d[2] = { { VK_SUBPASS_EXTERNAL, 0, st, st, wr, wr | rd, 0 }, { 0, VK_SUBPASS_EXTERNAL, st, st, wr, wr | rd, 0 } };
    VkRenderPassCreateInfo ci{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO }; ci.attachmentCount = n; ci.pAttachments = a; ci.subpassCount = 1; ci.pSubpasses = &s; ci.dependencyCount = 2; ci.pDependencies = d;
    VKC(vkCreateRenderPass(vk.dev, &ci, nullptr, &r)); return r;
}
struct FbKey { VkRenderPass rp; VkImageView v[5]; u32 w, h; bool operator<(const FbKey& o) const { return memcmp(this, &o, sizeof *this) < 0; } };
static std::map<FbKey, VkFramebuffer> fbs;
VkFramebuffer framebuffer(VkRenderPass rp, const VkImageView* v, u32 n, u32 w, u32 h) {
    FbKey k; memset(&k, 0, sizeof k); k.rp = rp; memcpy(k.v, v, n * sizeof *v); k.w = w; k.h = h; VkFramebuffer& f = fbs[k]; if (f) return f;
    VkFramebufferCreateInfo ci{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO }; ci.renderPass = rp; ci.attachmentCount = n; ci.pAttachments = v; ci.width = w; ci.height = h; ci.layers = 1; VKC(vkCreateFramebuffer(vk.dev, &ci, nullptr, &f)); return f;
}
void framebuffers_drop(Image* i) {
    for (auto it = fbs.begin(); it != fbs.end();) {
        bool hit = false; for (auto& [k, v] : i->views) hit |= std::find(it->first.v, it->first.v + 5, v) != it->first.v + 5;
        if (!hit) { ++it; continue; }
        VkFramebuffer f = it->second; release_later([f] { vkDestroyFramebuffer(vk.dev, f, nullptr); }); it = fbs.erase(it);
    }
}

// ---- samplers and texture sets
VkSampler sampler_get(const SamplerKey& k) {
    static std::map<SamplerKey, VkSampler> all; VkSampler& s = all[k]; if (s) return s;
    static const VkSamplerAddressMode w[] = { VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER }; // RSX numbers 1..4
    static const VkBorderColor b[] = { VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE };
    VkSamplerCreateInfo ci{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO }; ci.magFilter = k.mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; ci.minFilter = k.min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; ci.mipmapMode = k.mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = w[k.wrap[0]]; ci.addressModeV = w[k.wrap[1]]; ci.addressModeW = w[k.wrap[2]]; ci.borderColor = b[k.border]; ci.mipLodBias = k.bias / 256.f;
    ci.minLod = k.mip ? k.lod_min / 256.f : 0; ci.maxLod = k.mip ? std::max(k.lod_max, k.lod_min) / 256.f : 0.25f; // 0.25 keeps the choice between the min and mag filters while staying on level 0
    if (k.aniso > 1 && vk.feat.samplerAnisotropy) { ci.anisotropyEnable = VK_TRUE; ci.maxAnisotropy = std::min<float>(k.aniso, vk.props.limits.maxSamplerAnisotropy); }
    if (k.compare) { ci.compareEnable = VK_TRUE; ci.compareOp = (VkCompareOp)(k.compare - 1); }
    VKC(vkCreateSampler(vk.dev, &ci, nullptr, &s)); return s;
}
VkDescriptorSet texture_set(const TexBind* t, u32 mask) {
    if (!mask) return VK_NULL_HANDLE;
    static constexpr u32 PER_POOL = 4096; struct Entry { VkDescriptorSet set; u64 used; };
    static std::unordered_map<u64, Entry> sets; static std::vector<VkDescriptorSet> spare;
    u64 raw[49]; u32 n = 0; raw[n++] = mask; for (u32 m = mask; m; m &= m - 1) { u32 i = __builtin_ctz(m); raw[n++] = t[i].uid | (u64)t[i].layout << 32; raw[n++] = (u64)t[i].view; raw[n++] = (u64)t[i].sampler; }
    u64 k = hash_bytes(raw, n * 8); auto it = sets.find(k); if (it != sets.end()) { it->second.used = cur->id; return it->second.set; }
    if (spare.empty()) { // recycle sets that have not been used for a while before growing
        if (sets.size() >= PER_POOL) for (auto i = sets.begin(); i != sets.end();) if (i->second.used + 200 < cur->id && i->second.used <= batch_finished()) { spare.push_back(i->second.set); i = sets.erase(i); } else ++i;
        if (spare.empty()) {
            VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, PER_POOL * 16 }; VkDescriptorPoolCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; ci.maxSets = PER_POOL; ci.poolSizeCount = 1; ci.pPoolSizes = &ps; VkDescriptorPool p; VKC(vkCreateDescriptorPool(vk.dev, &ci, nullptr, &p));
            std::vector<VkDescriptorSetLayout> l(PER_POOL, set_tex); spare.resize(PER_POOL); VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO }; ai.descriptorPool = p; ai.descriptorSetCount = PER_POOL; ai.pSetLayouts = l.data(); VKC(vkAllocateDescriptorSets(vk.dev, &ai, spare.data()));
        }
    }
    // A template: the driver gets one packed list instead of sixteen separate writes. The engine's light probes need several hundred new sets per frame.
    static const VkDescriptorUpdateTemplate all16 = [] { VkDescriptorUpdateTemplateEntry e{ 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0, sizeof(VkDescriptorImageInfo) }; VkDescriptorUpdateTemplateEntry es[16]; for (u32 i = 0; i < 16; i++) { es[i] = e; es[i].dstBinding = i; es[i].offset = i * sizeof(VkDescriptorImageInfo); }
        VkDescriptorUpdateTemplateCreateInfo ci{ VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO }; ci.descriptorUpdateEntryCount = 16; ci.pDescriptorUpdateEntries = es; ci.templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET; ci.descriptorSetLayout = set_tex;
        VkDescriptorUpdateTemplate t; VKC(vkCreateDescriptorUpdateTemplate(vk.dev, &ci, nullptr, &t)); return t; }();
    VkDescriptorSet s = spare.back(); spare.pop_back(); VkDescriptorImageInfo ii[16]; u32 c = 0;
    // Every binding is written, the unused ones with a view this set needs anyway: a recycled set must not keep views that were destroyed since.
    for (u32 any = __builtin_ctz(mask); c < 16; c++) { const TexBind& b = t[mask >> c & 1 ? c : any]; ii[c] = { b.sampler, b.view, b.layout }; }
    vkUpdateDescriptorSetWithTemplate(vk.dev, s, all16, ii); sets[k] = { s, cur->id }; return s;
}

// ---- helper pipelines
#include "util_shaders.inc"
VkPipeline util_pipeline(Util u, const TargetKey& t, u32 masks, bool depth_write, u32 stencil_write) {
    struct K { TargetKey t; u32 u, masks, z, s; bool operator<(const K& o) const { return memcmp(this, &o, sizeof *this) < 0; } }; static std::map<K, VkPipeline> all;
    K k; memset(&k, 0, sizeof k); k.t = t; k.u = u; k.masks = masks; k.z = depth_write; k.s = stencil_write; VkPipeline& p = all[k]; if (p) return p;
    static const std::pair<const u32*, size_t> src[U_COUNT] = { { ms_to_texel_frag, std::size(ms_to_texel_frag) }, { depth_to_texel_frag, std::size(depth_to_texel_frag) }, { ms_depth_to_texel_frag, std::size(ms_depth_to_texel_frag) }, { depth16_to_texel_frag, std::size(depth16_to_texel_frag) }, { ms_depth16_to_texel_frag, std::size(ms_depth16_to_texel_frag) }, { texel_to_ms_frag, std::size(texel_to_ms_frag) }, { texel_to_depth_frag, std::size(texel_to_depth_frag) }, { texel_to_stencil_frag, std::size(texel_to_stencil_frag) }, { texel_resize_frag, std::size(texel_resize_frag) }, { solid_frag, std::size(solid_frag) }, { solid4_frag, std::size(solid4_frag) }, { overlay_frag, std::size(overlay_frag) } };
    static VkShaderModule vs = module_of(full_vert, std::size(full_vert)), fs[U_COUNT]; if (!fs[u]) fs[u] = module_of(src[u].first, src[u].second);
    Stages s; s.ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; bool per_sample = t.samples > 1 && u >= U_TEXEL_TO_MS && u <= U_TEXEL_TO_STENCIL;
    if (per_sample && !vk.feat.sampleRateShading) kz_fatal(nullptr, "gpu: %s lacks sample rate shading, needed to load a multisampled surface", vk.props.deviceName);
    s.ms.sampleShadingEnable = per_sample; s.ms.minSampleShading = 1; s.ds.depthTestEnable = s.ds.depthWriteEnable = depth_write; s.ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    s.ds.stencilTestEnable = stencil_write != 0; s.ds.front = s.ds.back = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xFF, stencil_write, 0xFF };
    for (int i = 0; i < 4; i++) s.at[i].colorWriteMask = masks >> (4 * i) & 15;
    if (u == U_OVERLAY) { auto& a = s.at[0]; a.blendEnable = VK_TRUE; a.srcColorBlendFactor = a.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE; a.dstColorBlendFactor = a.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; a.colorBlendOp = a.alphaBlendOp = VK_BLEND_OP_ADD; }
    return p = s.create(vs, fs[u], t, { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR }, VK_NULL_HANDLE);
}
}

// ---- K2XPC's first launch (kz2 --prepare-shaders): every pipeline in cache_dir/pipelines.bin compiled into the driver's cache before
// the game first runs, with no window. The game then finds them all in the cache instead of compiling while it plays.
namespace rsx {
int prepare_pipelines(const char* cache_dir, const char* programs, u32 threads, void (*progress)(u32 done, u32 total)) {
    InitOptions o; o.window = false; o.cache_dir = cache_dir; vk_init(o);
    programs_load(programs); const u64 before = stat_pipelines; pipeline_init(cache_dir, threads ? threads : std::max(1u, std::thread::hardware_concurrency())); // nothing else runs: all of them
    const u32 total = (u32)(stat_pipelines - before);              // queued; some are already being compiled
    for (u32 left; (left = pipeline_pending()) > 0; std::this_thread::sleep_for(std::chrono::milliseconds(100))) if (progress) progress(total - left, total);
    if (progress) progress(total, total);
    pipeline_save(); vk_shutdown(); return (int)total;
}
}
