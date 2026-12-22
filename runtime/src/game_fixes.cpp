// Faults of the game itself that the console never showed, mended here.
#include "gcm.h"
#include "runtime.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#ifdef KZ_HEADLESS
#define DECL_ORIG(name) static void name(PPUContext& ctx, u8* base) { static PPUFunc* f = kz_game_orig(#name); if (f) f(ctx, base); else kz_fatal(&ctx, "missing %s", #name); }
#define DECL_SUB(a) static void sub_##a(PPUContext& ctx, u8* base) { if (PPUFunc* f = kz_game_sub(0x##a)) f(ctx, base); else kz_fatal(&ctx, "missing sub_%s", #a); }
#else
#define DECL_ORIG(name) PPU_FUNC(name)
#define DECL_SUB(a) PPU_FUNC(sub_##a)
#endif

// ---- animation jobs that work with the skeleton of the figure before (v1.29; The Cruiser's Landing Bay above 30 frames a second, docs/STATUS.md 19 December 2026)
// The engine sends animation work to the SPUs as command lists (EDGE animation, job wws24, run by the WWS job manager). sub_006C9C70 queues a list's job
// and tells the job manager what to load for it: the job's code, and into buffer set 2 the 0x30 bytes of [list+70] followed by the skeleton [list+74], by
// way of a two-entry transfer list that it puts at list+80. It asks for that input to be kept (sub_007A84E0 with r8 = 2): the job manager then loads
// nothing if the job before on that SPU asked for the same address and size. But the address it compares is that of the transfer list, list+80, not what
// the list names. And the engine builds the list of a single figure in one fixed buffer per thread (sub_00640118: 0x01007DD0 + 0x7400 * thread), so the
// figures a thread works through one after the other all have their transfer list at the same address.
// Whenever one SPU ran the jobs of two such figures in a row, the second worked with the skeleton of the first. With the same skeleton, or one of as many
// joints, nothing or a wrong pose for a frame came of it. After the one figure of 102 joints in that cut scene, a figure of 91 had 102 joints and matrices
// written into its pose: the rest landed on whatever the heap had put behind, and the game stopped somewhere else a little later. Found with a page
// that cannot be written behind every pose and a record of each SPU's transfers (KZ_FREE_TRACE, tools/debug): the job before had loaded 35A91490 (0x1B00
// bytes), the job that stopped had loaded no skeleton, its list named 300CF080 (0x1890).
// Here that one input is not kept (r8 = 0, as the engine itself asks for the same kind of input in sub_00528E58), so every animation job loads the
// skeleton its list names: 6 KB more per job. KZ_ANIM_SKELETON=0: as the engine has it.
DECL_ORIG(orig_007A84E0); PPU_FUNC(sub_007A84E0);
static const bool skeleton_fix = [] { const char* e = getenv("KZ_ANIM_SKELETON"); return !e || *e != '0'; }();
static bool plain(u32 a) { return ((a >= 0x10000 && a < 0x01200000) || (a >= 0x20000000 && a < 0x2FFFFF00)) && !(a & 15); } // the image and main memory
PPU_FUNC(sub_007A84E0) { // (commands, buffer set, buffer, transfer list, its size, 2 = keep for the next job / 1 / 0, tag): "use buffer, filled by a transfer list"
    if ((u32)ctx.lr == 0x6C9E30 && (u32)ctx.r[7] == 0x10 && plain((u32)ctx.r[6])) { // from sub_006C9C70: the skeleton of an animation list
        // How often it mattered: lists whose transfer list is where the one before in that buffer was, with another skeleton.
        static std::atomic<u32> lists{ 0 }, other{ 0 }; struct Last { std::atomic<u32> at{ 0 }, skeleton{ 0 }; }; static Last last[16];
        const u32 at = (u32)ctx.r[6], skeleton = ld32(g_mem + at + 12), n = ++lists; Last* l = nullptr;
        for (Last& x : last) if (x.at.load(std::memory_order_relaxed) == at) { l = &x; break; }
        if (!l) { static std::atomic<u32> next{ 0 }; l = &last[next++ & 15]; l->at = at; l->skeleton = 0; }
        if (const u32 was = l->skeleton.exchange(skeleton); was && was != skeleton) other++;
        if (n == 1) kz_log(skeleton_fix ? "animation jobs: each loads the skeleton its list names" : "animation jobs: skeletons are kept from job to job, as the engine has it (KZ_ANIM_SKELETON=0)");
        if (n == 20000) kz_log("animation jobs: %u of %u lists had another skeleton than the list before at the same address", other.load(), n);
        if (skeleton_fix) ctx.r[8] &= ~2ull;
    }
    orig_007A84E0(ctx, base);
}

// ---- particles that live for less than a frame of the console: the muzzle flashes (v1.29; docs/STATUS.md 21 December 2026)
// A shot restarts the weapon's FireParticles, FirstPersonFireParticles or FirstPersonZoomedFireParticles (sub_001F8710 -> sub_001F6E98 -> sub_004DCD38). Of
// the layers of such an effect the smoke lives 0.1 to 0.4 s, but the flash itself (the arms, the core, the sparks) 0.01 to 0.03 s. A particle is drawn once
// with the age 0 and is gone at the first step in which it is older than its life. On the console a step is 1/30 s, so every flash was seen for one whole
// frame, 1/30 s, as it is at the age 0. At 120 frames a second it is seen for 1/120 s, and the rest of the shot is only the glow of the fire light.
// So a layer that lives less than 1/30 s gets a life of 0.0285 s (short enough that steps of uneven length do not add a frame), with the size and the
// colour it has at the age 0 all along (the speed must stay: the arms are drawn out along it, slowed down they are blobs): one frame at 30, two
// at 60, four at 120. At 30 frames a second the picture stays what it is. Every effect goes through here when it starts, so this holds for all weapons.
// The layers: the resource [system+130] and its [+C9C] others at [+CA0]. In each: +18 the life, +1C its variation, +28 the speed; +B0 and +240 24 times
// {life, speed, size, limit} and their variations; +A4C the size over the life, 7 pieces of {value, slope, end} and the last value; +AAC the colour over
// the life, 32 times. KZ_FLASH_HOLD=0: as the engine has it.
DECL_ORIG(orig_004DCD38); PPU_FUNC(sub_004DCD38);
static float guest_f(u32 a) { const u32 v = ld32(g_mem + a); float f; memcpy(&f, &v, 4); return f; }
static void guest_f(u32 a, float f) { u32 v; memcpy(&v, &f, 4); st32(g_mem + a, v); }
static void hold_layer(u32 r) {
    constexpr float FRAME = 1.0f / 30, LIFE = 0.0285f; const float life = guest_f(r + 0x18), var = guest_f(r + 0x1C); if (!(life > 0 && var >= 0 && life + var < FRAME) || life == LIFE) return;
    const float size = guest_f(r + 0xA4C); for (u32 i = 0; i < 7; i++) { guest_f(r + 0xA4C + i * 12, size); guest_f(r + 0xA50 + i * 12, 0); } guest_f(r + 0xAA0, size);
    const u32 colour = ld32(g_mem + r + 0xAAC); for (u32 i = 1; i < 32; i++) st32(g_mem + r + 0xAAC + i * 4, colour);
    for (u32 i = 0; i < 24; i++) { guest_f(r + 0xB0 + i * 16, LIFE); guest_f(r + 0x240 + i * 16, 0); }
    guest_f(r + 0x1C, 0); guest_f(r + 0x18, LIFE);
    static std::atomic<u32> n{ 0 }; if (const u32 k = ++n; k == 1 || getenv("KZ_FLASH_LOG")) kz_log("muzzle flashes: %.3f s of life made 1/30 s, layer %08X (%u so far)", life, r, k);
}
PPU_FUNC(sub_004DCD38) { // (particle system): starts it anew
    static const bool on = [] { const char* e = getenv("KZ_FLASH_HOLD"); return !e || *e != '0'; }();
    const auto object = [](u32 a) { return a >= 0x20000000 && a < 0x40000000 && !(a & 3); };
    if (const u32 res = on ? ld32(g_mem + (u32)ctx.r[3] + 0x130) : 0; object(res)) {
        hold_layer(res); const u32 count = ld32(g_mem + res + 0xC9C), list = ld32(g_mem + res + 0xCA0);
        if (object(list) && count <= 64) for (u32 i = 0; i < count; i++) if (const u32 r = ld32(g_mem + list + i * 4); object(r)) hold_layer(r);
    }
    orig_004DCD38(ctx, base);
}

// ---- surround sound: the channels of the mix (v1.29; docs/STATUS.md 21 December 2026)
// The synth ("Snd.NextSynth") keeps its output channels in a block of 256 bytes at 01092D80: +14 their number, +1C and +20 a mask (42 front left and right,
// E7 5.1, FF 7.1). Its SPU job reads the block when it starts and writes all of it back when it ends. The library starts in stereo with the first job, and
// right after that the game sets 5.1 or 7.1 (sub_00658B58 -> sub_009A6B60 -> sub_009BA668). Here that first job is still running then, and its old copy
// comes back over the new mask: sounds are panned around the listener, but only the two front channels are mixed. The library does remember the number of
// channels that was set (01092C80 +AC). So before a job starts, when none is running, the block is compared with it and set again if a job has undone it.
// KZ_SURROUND_FIX=0: as the engine has it.
DECL_ORIG(orig_009BC6C0); PPU_FUNC(sub_009BC6C0); DECL_SUB(009BA668);
PPU_FUNC(sub_009BC6C0) { // (): hands the prepared mix to the SPUs
    static const bool on = [] { const char* e = getenv("KZ_SURROUND_FIX"); return !e || *e != '0'; }();
    const u32 set = on ? ld32(g_mem + 0x01092C80 + 0xAC) : 0, mask = set == 8 ? 0xFF : set == 6 ? 0xE7 : set == 4 ? 0x66 : set == 2 ? 0x42 : 0;
    if (const u32 has = ld32(g_mem + 0x01092D80 + 0x20); mask && has != mask) {
        PPUContext c = ctx; c.r[3] = set / 2 - 1; sub_009BA668(c, base);
        kz_log("surround: the mix had channel mask %02X, set to %02X for %u channels", has, ld32(g_mem + 0x01092D80 + 0x20), set);
    }
    orig_009BC6C0(ctx, base);
}

// ---- Reflex-style just-in-time frame start (v1.29; K2XPC 1.0.4)
// Called on the main thread right before the first-person camera updates its view from input.
// Waits until just before the releasing vertical blank so controller input is sampled as late as possible.
DECL_ORIG(orig_006977E0); PPU_FUNC(sub_006977E0);
PPU_FUNC(sub_006977E0) {
    input_soon();
    orig_006977E0(ctx, base);
}
