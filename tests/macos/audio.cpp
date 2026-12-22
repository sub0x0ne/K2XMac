#include "runtime.h"
#include "audio_out.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

extern std::atomic<bool> audio_paused;

static PPU_FUNC(run) {
    auto call = [&](const char* name, std::initializer_list<u64> args = {}) {
        auto fn = import_lookup(name);
        if (!fn) { std::fprintf(stderr, "missing %s\n", name); std::exit(1); }
        std::copy(args.begin(), args.end(), ctx.r + 3);
        fn(ctx, base);
        return u32(ctx.r[3]);
    };
    auto sys = [&](u32 number, std::initializer_list<u64> args) {
        ctx.r[11] = number;
        std::copy(args.begin(), args.end(), ctx.r + 3);
        kz_syscall(ctx, base);
        return u32(ctx.r[3]);
    };
    constexpr u32 info = 0x20000;
    REQUIRE(call("cellAudioOutGetNumberOfDevice", {0}) == 1);
    REQUIRE(call("cellAudioOutGetNumberOfDevice", {1}) == 0);
    REQUIRE(call("cellAudioOutGetSoundAvailability", {0, 0, 4, 0}) == 2);
    REQUIRE(call("cellAudioOutGetSoundAvailability", {0, 1, 4, 0}) == 0);
    REQUIRE(call("cellAudioOutGetDeviceInfo", {0, 0, info}) == OK);
    REQUIRE(g_mem[info+9] == 2 && g_mem[info+10] == 4);
    st8(g_mem + info, 2);
    st8(g_mem + info + 1, 0);
    st32(g_mem + info + 12, 1);
    REQUIRE(call("cellAudioOutConfigure", {0, info, 0, 1}) == OK);
    REQUIRE(call("cellAudioQuit") == 0x80310703);
    audio_paused = true;
    REQUIRE(call("cellAudioInit") == OK);
    REQUIRE(call("cellAudioInit") == 0x80310701);
    constexpr u32 param = 0x20100, port = 0x20200, cfg = 0x20300, id = 0x20400, tag = 0x20500, stamp = 0x20600;
    constexpr u64 key = 0x8000CAFE02460300ull;
    REQUIRE(call("cellAudioSetNotifyEventQueue", {key}) == 0x8031070D);
    REQUIRE(sys(128, {id, 0, key, 32}) == OK);
    const auto q = ld32(base + id);
    REQUIRE(call("cellAudioSetNotifyEventQueue", {key}) == OK);
    REQUIRE(call("cellAudioSetNotifyEventQueue", {key}) == 0x8031070D);
    st64(base + param, 3);
    st64(base + param + 8, 8);
    REQUIRE(call("cellAudioPortOpen", {param, port}) == 0x80310704);
    st64(base + param, 8);
    REQUIRE(call("cellAudioPortOpen", {param, port}) == OK);
    const u32 p = ld32(base + port);
    auto status = [&] {
        REQUIRE(call("cellAudioGetPortConfig", {p, cfg}) == OK);
        return ld32(base + cfg + 4);
    };
    REQUIRE(status() == 1);
    const u32 index = ld32(base + cfg), data = ld32(base + cfg + 28);
    REQUIRE(index && data && ld64(base + cfg + 8) == 8 && ld64(base + cfg + 16) == 8);
    REQUIRE(ld32(base + cfg + 24) == 65536 && ld64(base + index) == 0);
    for (int i = 0; i < 8 * BLOCK; ++i) {
        auto* frame = base + data + i * BUS * 4;
        stf32(frame, 0.5);
        stf32(frame + 8, 0.25);   // centre folds into stereo
        stf32(frame + 12, 1.0);   // LFE is omitted
    }
    ctx.f[1].d = 0.5;
    REQUIRE(call("cellAudioSetPortLevel", {p}) == OK);
    REQUIRE(call("cellAudioPortStart", {p}) == OK && status() == 2);
    REQUIRE(call("cellAudioPortStart", {p}) == 0x80310706);
    REQUIRE(call("cellAudioGetPortBlockTag", {p, 1, tag}) == OK && ld64(base + tag) == 1);
    REQUIRE(call("cellAudioGetPortTimestamp", {p, 1, stamp}) == 0x8031070F);
    REQUIRE(sys(130, {q, 0, 15000}) == ETIMEDOUT_ && ld64(base + index) == 0);
    audio_paused = false;
    bool advanced = false;
    for (int i = 0; i < 7; ++i) {
        REQUIRE(sys(130, {q, 0, 500000}) == OK && ctx.r[4] == key);
        const auto block = bs(std::atomic_ref<u64>(*reinterpret_cast<u64*>(base + index)).load());
        REQUIRE(block < 8);
        advanced |= block != 0;
    }
    REQUIRE(advanced);
    REQUIRE(call("cellAudioGetPortTimestamp", {p, 1, stamp}) == OK);
    const u64 first = ld64(base + stamp);
    REQUIRE(call("cellAudioGetPortTimestamp", {p, 7, stamp}) == OK);
    const u64 elapsed = ld64(base + stamp) - first;
    REQUIRE(elapsed > 20000 && elapsed < 250000);
    const auto stats = audio_out_stats();
    const char* null_env = std::getenv("KZ_AUDIO_NULL");
    const bool expect_null = null_env && *null_env == '1';
    REQUIRE((!expect_null || !stats.device) && stats.blocks >= 6 && stats.channels >= 2);
    REQUIRE(std::fabs(stats.peak - (0.25f + 0.125f * std::sqrt(0.5f))) < 1e-6f);
    REQUIRE(call("cellAudioRemoveNotifyEventQueue", {key}) == OK);
    REQUIRE(call("cellAudioPortStop", {p}) == OK && status() == 1);
    REQUIRE(ld64(base + index) < 8);
    REQUIRE(call("cellAudioPortClose", {p}) == OK && status() == 0x1010);
    REQUIRE(call("cellAudioPortStart", {p}) == 0x80310707);
    REQUIRE(sys(129, {q, 0}) == OK);
    REQUIRE(call("cellAudioQuit") == OK);
    const auto blocks = audio_out_stats().blocks;
    sleep_us(15000);
    REQUIRE(audio_out_stats().blocks == blocks);
    REQUIRE(call("cellAudioInit") == OK);
    REQUIRE(call("cellAudioQuit") == OK);
}

int main() {
    const float bus[BUS] = {0.25f, 0, 0, 1, 0.5f, 0, 0, 0.5f};
    float out[BUS];
    mix_down(bus, 8, Downmix::none, 8, out, 1);
    REQUIRE(out[4] == 0 && out[5] == 0.5f && out[6] == 0.5f && out[7] == 0);
    mix_down(bus, 8, Downmix::surround, 6, out, 1);
    REQUIRE(out[4] == 0.5f && std::fabs(out[5] - std::sqrt(0.125f)) < 1e-6f);
    mix_down(bus, 6, Downmix::none, 2, out, 1);
    REQUIRE(std::fabs(out[0] - 0.25f - std::sqrt(0.125f)) < 1e-6f && out[1] == 0);
    mem_init();
    mem_commit(0x20000, 0x10000);
    constexpr u32 opd = 0x21000;
    st32(g_mem + opd, 0x10000);
    PPUFunc* table[] = {run};
    kz_func_table = table;
    kz_game.text_begin = 0x10000;
    kz_game.text_end = 0x10004;
    auto* t = thread_new(opd, 0, 1000, 0x10000, "audio-test", true);
    thread_start(t);
    REQUIRE(thread_join(t) == OK && t->exit_code == OK);
}
