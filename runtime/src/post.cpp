// The engine's post effects (motion blur, depth of field, bloom, lens reflections, vignette, grain weight): its graph of SPU jobs goes to
// the GPU instead (gpu/post.cpp). What cannot be translated, and every frame while a capture is written, is left to the SPUs. docs/POST.md
#include "hle.h"
#include "runtime.h"
#include "gcm.h"
#include "spurs.h"
#include "rsx_backend.h"
#include "gpu/post.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <chrono>
#include <thread>
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#ifdef KZ_HEADLESS
static void call_sub(u32 addr, PPUContext& ctx, u8* base) {
    if (PPUFunc* f = kz_game_sub(addr)) f(ctx, base);
    else kz_fatal(&ctx, "post: missing guest function %08X", addr);
}
static void call_orig_0054CE18(PPUContext& ctx, u8* base) {
    static PPUFunc* f = kz_game_orig("orig_0054CE18");
    if (f) f(ctx, base);
    else kz_fatal(&ctx, "post: missing orig_0054CE18");
}
#define CALL_SUB(a) call_sub(0x##a, ctx, base)
#define CALL_ORIG_54CE18() call_orig_0054CE18(ctx, base)
#else
PPU_FUNC(sub_000622C0); PPU_FUNC(sub_00062070); PPU_FUNC(sub_000621A0); PPU_FUNC(sub_00061DF8); PPU_FUNC(sub_00061E20); PPU_FUNC(orig_0054CE18);
#define CALL_SUB(a) sub_##a(ctx, base)
#define CALL_ORIG_54CE18() orig_0054CE18(ctx, base)
#endif
namespace rsx { extern std::atomic<bool> kz_bug_key; }

static int module_number(u32 ea) { // the program behind an SPU image: 13 for wws13
    struct Known { u32 ea; int n; }; static std::vector<Known> all; for (auto& k : all) if (k.ea == ea) return k.n;
    const kz::SpuProgram* p = kz::spu_find_program(P(ea & ~15u)); const int n = p && !strncmp(p->name, "wws", 3) ? atoi(p->name + 3) : -1; all.push_back({ ea, n }); return n;
}
static u32 enabled_node(u32 k, u32 mask) { // 0: this effect is off
    const u32 world = ld32(P(0xF29454)), node = ld32(P(ld32(P(world + 1784)) + k * 4)); return ld32(P(node + 40)) & mask && !(ld32(P(node + 44)) & mask) ? node : 0;
}
static u32 node_count() { return ld32(P(ld32(P(0xF29454)) + 1780)); }
static void unlock(PPUContext& ctx, u8* base, u32 graph) { ctx.r[3] = 3; ctx.r[4] = ld64(base + graph + 536); ctx.r[5] = 8; CALL_SUB(00062070); } // the job that lets the command queue go on

// KZ_POST_CAPTURE=FROM,STEP,COUNT (flips): writes the memory before and after every node to build/runs/postcap/N.bin, for tests/post. Runs the nodes one by one on the SPUs.
static const char* capture = getenv("KZ_POST_CAPTURE"); static int cap_from, cap_step = 1, cap_count, cap_taken;
static void capture_frame(PPUContext& ctx, u8* base, u32 mask) {
    char n[96]; snprintf(n, sizeof n, "build/runs/postcap/%d.bin", cap_taken++); FILE* f = fopen(n, "wb"); if (!f) kz_fatal(nullptr, "cannot write %s", n); auto w32 = [&](u32 v) { fwrite(&v, 4, 1, f); }; auto mem = [&](u32 ea, u32 size) { w32('M'); w32(ea); w32(size); std::vector<u8> b(g_mem + ea, g_mem + ea + size); fwrite(b.data(), 1, size, f); }; // copied first: that fetches what the GPU still holds
    constexpr u32 LO = 0x219C0000, HI = 0x22000000; static std::vector<u8> was(HI - LO); mem(LO, HI - LO); memcpy(was.data(), g_mem + LO, HI - LO); w32('H'); w32(gcm_flips()); w32(mask); w32(node_count());
    for (u32 k = 0; k < node_count(); k++) {
        const u32 node = enabled_node(k, mask); if (!node) continue; const u32 nj = ld32(P(node + 28)), jobs = ld32(P(node + 32)); w32('N'); w32(node); fwrite(P(node), 1, 64, f);
        for (u32 j = 0; j < nj; j++) { const u64 e = ld64(P(jobs + j * 8)); const u32 len = (u32)(e >> 48 & 0xFFF), ea = (u32)e; w32('J'); w32(len); w32(ea); w32((u32)(e >> 32)); fwrite(P(ea), 1, len, f); }
        for (u32 j = 0; j < nj; j++) { const u64 e = ld64(P(jobs + j * 8)); const u32 ea = (u32)e, len = (u32)(e >> 48 & 0xFFF); for (u32 c = 0; c + 8 <= len; c += 8) { const u64 v = ld64(P(ea + c)); const u32 type = (u32)(v >> 41 & 7), at = (u32)v & ~15u, size = (u32)(v >> 50) * 16; if (type == 5) break; if (type != 2 || !size || !at) continue; w32('B'); w32(at); w32(size); fwrite(P(at), 1, size, f); } }
        st16(P(node), (u16)nj); ctx.r[3] = 3; ctx.r[4] = nj; CALL_SUB(00061DF8); st8(P(node + 2), (u8)ctx.r[3]); st8(P(node + 3), 8);
        for (u32 j = 0; j < nj; j++) { ctx.r[3] = 3; ctx.r[4] = ld64(P(jobs + j * 8)); CALL_SUB(00061E20); }
        ctx.r[3] = 3; ctx.r[4] = node; ctx.r[5] = 8; CALL_SUB(000621A0);
        for (u64 t = gcm_time_ns(); ld16(P(node)) && gcm_time_ns() - t < 200000000;) std::this_thread::yield(); std::this_thread::sleep_for(std::chrono::milliseconds(2)); // the last job's transfers
        for (u32 a = LO; a < HI;) { if (!memcmp(&was[a - LO], g_mem + a, 256)) { a += 256; continue; } u32 b = a; while (b < HI && memcmp(&was[b - LO], g_mem + b, 256)) b += 256; mem(a, b - a); memcpy(&was[a - LO], g_mem + a, b - a); a = b; }
    }
    w32('E'); fclose(f); kz_log("post effects: captured %s", n);
}

// 54CE18 (graph): waits for a free frame in the job queue, adds the jobs of every enabled node, then the one that unlocks the command queue.
// graph +228: which effects are on; +218: the last job. Nodes: *(F29454) + 6F4 {count, pointers}; node +1C number of jobs, +20 the jobs, +28 / +2C on with / off with these effects.
PPU_FUNC(sub_0054CE18) {
    static const bool off = [] { if (capture) sscanf(capture, "%d,%d,%d", &cap_from, &cap_step, &cap_count); const char* e = getenv("KZ_POST_GPU"), * g = getenv("KZ_GPU"); return (e && *e == '0') || (g && !strcmp(g, "null")); }();
    const u32 graph = (u32)ctx.r[3]; const u64 lr = ctx.lr, mask = ld32(P(graph + 552));
    if (capture && cap_taken < cap_count && gcm_flips() >= (u64)cap_from + cap_taken * cap_step) { rsx::post_forget(); ctx.r[3] = 3; CALL_SUB(000622C0); capture_frame(ctx, base, (u32)mask); unlock(ctx, base, graph); ctx.lr = lr; return; }
    if (off || capture || rsx_capturing() || rsx::kz_bug_key) { rsx::post_forget(); return CALL_ORIG_54CE18(); }
    static rsx::PostPlan plan; plan.nodes.clear(); plan.params.clear(); plan.why.clear(); bool ok = true; for (u32 k = 0; k < node_count() && ok; k++) if (const u32 node = enabled_node(k, (u32)mask)) ok = rsx::post_parse(plan, node, module_number);
    if (!ok || plan.nodes.empty()) { static u32 n; if (!ok && (++n <= 5 || n % 1000 == 0)) kz_log("post effects: left to the SPUs, %s (time %u)", plan.why.c_str(), n); rsx::post_forget(); return CALL_ORIG_54CE18(); }
    rsx::post_submit(plan); if (rsx::post_check) return CALL_ORIG_54CE18();
    ctx.r[3] = 3; CALL_SUB(000622C0); unlock(ctx, base, graph); ctx.lr = lr;
}
