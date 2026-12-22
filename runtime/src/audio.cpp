// cellAudio and cellAudioOut. A port is a ring of 256-sample blocks of big-endian floats in guest memory. Once per 5.33 ms the console
// takes the next block of each running port, stores its index where the game can read it, and sends an event to the registered queues.
//
// Order within a tick: take block n, publish index n, send the event. Writers therefore never touch a block that is still to be read:
// libmixer (0x7A4628) fills the published block itself, 8 blocks ahead of its next turn; the engine's sound core (0xB9B160) keeps a fixed lead.
#include "services.h"
#include "audio_out.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>

enum : u32 { E_ALREADY = 0x80310701, E_NOTINIT = 0x80310703, E_PARAM = 0x80310704, E_FULL = 0x80310705, E_RUNNING = 0x80310706, E_NOTOPEN = 0x80310707, E_NOTRUN = 0x80310708, E_QUEUE = 0x8031070D, E_TAG = 0x8031070F };
static constexpr int PORTS = 8, HISTORY = 256;
struct Port { bool open = false, run = false; u32 ch = 0, blocks = 0, data = 0, index = 0, room = 0; u64 tick = 0; float level = 1, now = 1; u64 stamp[HISTORY]; double power[BUS]; };
static std::mutex lock; static Port ports[PORTS]; static std::vector<u64> queues; static bool on = false;
static std::mutex lifecycle; // Keep a new init out until quit finishes joining the mixer without the port lock.

std::atomic<bool> audio_hush; // movie_pause.cpp: while set, everything runs but nothing is heard (a skipped film until it closes)
std::atomic<bool> audio_paused; // movie_pause.cpp: while set, no port advances and no event goes out; the game's sound, and a movie paced by it, stand still
static u64 now_us() { return kz_guest_us(); } // sys_time_get_system_time

static void render(float* bus, double out_time) {
    if (audio_paused.load(std::memory_order_relaxed)) return;
    u64 heard = now_us() + (u64)(out_time * 1e6); std::vector<u64> q; static u64 n;
    {
        std::lock_guard g(lock);
        for (auto& p : ports) {
            if (!p.run) continue; p.tick++; u32 b = (u32)(p.tick % p.blocks); const u8* s = P(p.data + b * p.ch * BLOCK * 4); float step = (p.level - p.now) / BLOCK;
            for (int f = 0; f < BLOCK; f++) { p.now += step; for (u32 c = 0; c < p.ch; c++, s += 4) { u32 w = ld32((u8*)s); float v; memcpy(&v, &w, 4); if (!(std::fabs(v) < 64)) v = 0; p.power[c] += v * v; bus[f * BUS + c] += v * p.now; } }
            p.now = p.level; p.stamp[p.tick % HISTORY] = heard; std::atomic_ref<u64>(*(u64*)P(p.index)).store(bs(u64(b)), std::memory_order_release);
        }
        q = queues;
        if (++n % 1875 == 0) for (int i = 0; i < PORTS; i++) if (ports[i].run) { // every 10 s: what reaches each port, in dB below full scale
            char t[200]; int k = 0; for (u32 c = 0; c < ports[i].ch; c++) { k += snprintf(t + k, sizeof t - k, " %.0f", 10 * std::log10(ports[i].power[c] / (1875.0 * BLOCK) + 1e-20)); ports[i].power[c] = 0; }
            AudioOutStats st = audio_out_stats(); kz_log("audio port %d (%u ch):%s dB; %llu underruns, buffer %.0f of %.0f frames, clock %+.0f ppm", i, ports[i].ch, t, st.underruns, st.level, st.target, st.period_ppm); }
    }
    if (audio_hush.load(std::memory_order_relaxed)) std::fill(bus, bus + BLOCK * BUS, 0.0f);
    for (u64 k : q) if (u32 id = event_queue_by_key(k)) event_queue_push(id, k, 0, 0, 0); // a full queue means the game is behind; the console drops the event too
}

HLE(cellAudioInit) {
    std::lock_guard start(lifecycle);
    std::lock_guard g(lock);
    if (on) RET(E_ALREADY);
    audio_out_start(render);
    on = true;
    RET(OK);
}
HLE(cellAudioQuit) {
    std::lock_guard stop(lifecycle);
    {
        std::lock_guard g(lock);
        if (!on) RET(E_NOTINIT);
        on = false;
        for (auto& p : ports) p.open = p.run = false;
        queues.clear();
    }
    audio_out_stop();
    RET(OK);
}
HLE(cellAudioPortOpen) { // ({u64 channels, u64 blocks, u64 attributes, f32 level}*, port*)
    u32 a = A32(0); if (!a || !A32(1)) RET(E_PARAM); u64 ch = ld64(P(a)), bl = ld64(P(a + 8)), at = ld64(P(a + 16)); u32 w = ld32(P(a + 24)); float lv; memcpy(&lv, &w, 4);
    if ((ch != 2 && ch != 8) || (bl != 8 && bl != 16 && bl != 32)) RET(E_PARAM); if (at & ~0x1010ull) kz_fatal(&ctx, "audio port attributes %llX", at); // 0x10 system music, 0x1000 level given
    std::lock_guard g(lock); if (!on) RET(E_NOTINIT);
    for (int i = 0; i < PORTS; i++) {
        Port& p = ports[i]; if (p.open) continue; u32 need = (u32)(ch * bl * BLOCK * 4);
        if (!p.index) p.index = svc_alloc(16, 16); if (p.room < need) { p.data = svc_alloc(need, 0x10000); p.room = need; } memset(P(p.data), 0, need); st64(P(p.index), 0);
        p.open = true; p.run = false; p.ch = (u32)ch; p.blocks = (u32)bl; p.tick = 0; p.level = p.now = at & 0x1000 ? lv : 1; for (double& d : p.power) d = 0;
        st32(P(A(1)), i); kz_log("audio port %d: %llu channels, %llu blocks, attributes %llX", i, ch, bl, at); RET(OK);
    }
    RET(E_FULL);
}
#define PORT Port* p; std::lock_guard g(lock); if (!on) RET(E_NOTINIT); if (A32(0) >= PORTS) RET(E_PARAM); p = &ports[A32(0)]; if (!p->open) RET(E_NOTOPEN)
HLE(cellAudioGetPortConfig) { // {u32 index address, u32 status, u64 channels, u64 blocks, u32 bytes, u32 data address}
    u32 o = A32(1); if (!o) RET(E_PARAM); std::lock_guard g(lock); if (!on) RET(E_NOTINIT); if (A32(0) >= PORTS) RET(E_PARAM); Port& p = ports[A32(0)]; memset(P(o), 0, 32);
    if (!p.open) { st32(P(o + 4), 0x1010); RET(OK); } // closed
    st32(P(o), p.index); st32(P(o + 4), p.run ? 2 : 1); st64(P(o + 8), p.ch); st64(P(o + 16), p.blocks); st32(P(o + 24), p.ch * p.blocks * BLOCK * 4); st32(P(o + 28), p.data); RET(OK);
}
HLE(cellAudioPortStart) { PORT; if (p->run) RET(E_RUNNING); p->run = true; kz_log("audio port %u runs", A32(0)); RET(OK); }
HLE(cellAudioPortStop) { PORT; if (!p->run) RET(E_NOTRUN); p->run = false; RET(OK); }
HLE(cellAudioPortClose) { PORT; p->open = p->run = false; kz_log("audio port %u closed", A32(0)); RET(OK); }
HLE(cellAudioSetPortLevel) { PORT; float v = (float)ctx.f[1].d; if (!(v >= 0 && v <= 1)) RET(E_PARAM); p->level = v; RET(OK); }
// A tag names one turn of a block: the tick at which the block will be taken next. Its time is when that block leaves the speakers.
HLE(cellAudioGetPortBlockTag) { PORT; if (A(1) >= p->blocks) RET(E_PARAM); if (!p->run) RET(E_NOTRUN); u64 d = (A(1) + p->blocks - p->tick % p->blocks) % p->blocks; st64(P(A(2)), p->tick + (d ? d : p->blocks)); RET(OK); }
HLE(cellAudioGetPortTimestamp) { PORT; if (!p->run) RET(E_NOTRUN); u64 t = A(1); if (!t || t > p->tick || p->tick - t >= HISTORY) RET(E_TAG); st64(P(A(2)), p->stamp[t % HISTORY]); RET(OK); }
HLE(cellAudioSetNotifyEventQueue) { // (key the queue was created with)
    std::lock_guard g(lock); if (!on) RET(E_NOTINIT); bool ok = event_queue_by_key(A(0)) != 0; for (u64 k : queues) ok &= k != A(0); kz_log("audio: events to queue with key %llX%s", A(0), ok ? "" : " REFUSED"); if (!ok) RET(E_QUEUE); queues.push_back(A(0)); RET(OK);
}
HLE(cellAudioRemoveNotifyEventQueue) { std::lock_guard g(lock); if (!on) RET(E_NOTINIT); for (size_t i = 0; i < queues.size(); i++) if (queues[i] == A(0)) { queues.erase(queues.begin() + i); RET(OK); } RET(E_QUEUE); }

// ---- cellAudioOut. The primary output offers uncompressed sound with as many channels as the host sink has. Compressed formats
// (Dolby Digital, DTS) are not offered, and there is no secondary output (a USB headset that gets its own sound).
HLE(cellAudioOutGetSoundAvailability) { // (output, coding type, sample rates, option) -> channels, 0 = not possible
    if (A32(0) || A32(1)) RET(0); bool r48 = A32(2) & 4; const int offered = audio_device_channels(); kz_log("audio output: %d channels", offered); RET(r48 ? offered : 0);
}
HLE(cellAudioOutGetNumberOfDevice) { RET(A32(0) == 0 ? 1 : A32(0) == 1 ? 0 : (s32)0x8002B242); }
HLE(cellAudioOutGetDeviceInfo) { // (output, device, {u8 port type, mode count, state, reserved[3], u16 latency, {u8 type, channels, rates, reserved, u32 layout}[16]}*)
    if (A32(0) || A32(1)) RET(0x8002B246); u32 o = A32(2); memset(P(o), 0, 136); int ch = audio_device_channels();
    st8(P(o + 1), 1); st8(P(o + 9), (u8)ch); st8(P(o + 10), 4); st32(P(o + 12), ch == 8 ? 4 : ch == 6 ? 2 : 1); RET(OK); // layout numbers are not verified; the one caller (0x4BFC80) ignores the answer
}
HLE(cellAudioOutConfigure) { // (output, {u8 channels, coding type, reserved[10], u32 down-mixer}*, option, wait)
    u32 c = A32(1); if (A32(0) == 1) RET(0x8002B246); if (A32(0) || !c) RET(0x8002B242); u32 ch = ld8(P(c)), enc = ld8(P(c + 1)), dm = ld32(P(c + 12));
    if (enc || (ch != 2 && ch != 6 && ch != 8) || dm > 2) { kz_log("audio output: %u channels, coding %u, down-mixer %u refused", ch, enc, dm); RET(0x8002B244); }
    audio_out_config((int)ch, (Downmix)dm); kz_log("audio output: configured for %u channels, down-mixer %u", ch, dm); RET(OK);
}
