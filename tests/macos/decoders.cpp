#include "runtime.h"
#include "gcm.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

// Synthetic 64x48 red I,P,B (x264, AUD enabled, SEI removed) and first mono 48 kHz
// frame of a 1 kHz sine (FFmpeg ac3, 32 kbit/s). No encoder needed at test time.
static constexpr u8 red[] = {
  0x00, 0x00, 0x00, 0x01, 0x09, 0x10, 0x00, 0x00, 0x00, 0x01, 0x67, 0x64,
  0x00, 0x0a, 0xac, 0xe4, 0x11, 0xec, 0x04, 0x40, 0x00, 0x00, 0x03, 0x00,
  0x40, 0x00, 0x00, 0x0c, 0x03, 0xc4, 0x89, 0x44, 0x80, 0x00, 0x00, 0x00,
  0x01, 0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0, 0x00, 0x00, 0x01, 0x65, 0x88,
  0x84, 0x00, 0xcf, 0xfe, 0xdf, 0x32, 0xf8, 0x14, 0xcd, 0xc5, 0x89, 0xce,
  0xcc, 0x80, 0x5c, 0x9e, 0x94, 0xc2, 0x5c, 0x76, 0x37, 0x16, 0xbf, 0x83,
  0x02, 0x86, 0x21, 0xf0, 0x3e, 0xb7, 0xab, 0x81, 0x00, 0x00, 0x00, 0x01,
  0x09, 0x30, 0x00, 0x00, 0x01, 0x41, 0x9a, 0x29, 0xb1, 0x0a, 0xff, 0xfe,
  0x3a, 0x52, 0x00, 0x00, 0x00, 0x01, 0x09, 0x50, 0x00, 0x00, 0x01, 0x01,
  0x9e, 0x45, 0xe4, 0x2b, 0xff, 0x14, 0xb1
};
static constexpr u8 tone[] = {
  0x0b, 0x77, 0xaf, 0x79, 0x00, 0x40, 0x2f, 0x84, 0x2b, 0x02, 0x1b, 0xfb,
  0x87, 0x0d, 0xfb, 0xe3, 0x2f, 0xe7, 0xb4, 0x17, 0x5a, 0x31, 0xd9, 0xba,
  0x5f, 0xf0, 0x45, 0xc0, 0xe3, 0x14, 0xad, 0xbb, 0xad, 0x98, 0x5f, 0x2f,
  0x19, 0x5e, 0x25, 0xc4, 0x5a, 0x8c, 0xa8, 0xb6, 0x22, 0x2e, 0x47, 0x4d,
  0xd4, 0x70, 0x0d, 0x38, 0x09, 0x99, 0x44, 0x0f, 0xdc, 0x00, 0xd1, 0x3c,
  0x7f, 0x2e, 0xc4, 0x7a, 0xf9, 0x13, 0xe8, 0x6f, 0x9f, 0x3e, 0x82, 0x27,
  0x05, 0x77, 0xcf, 0x9f, 0x3d, 0x01, 0x8f, 0xfb, 0xae, 0x5e, 0xba, 0x0e,
  0x85, 0x6d, 0x50, 0x07, 0xb8, 0x04, 0x61, 0x90, 0x45, 0x12, 0x3b, 0xcb,
  0x40, 0x12, 0xe0, 0xb4, 0x96, 0xd4, 0x4c, 0xd0, 0xbc, 0xc5, 0x00, 0x63,
  0xfe, 0xeb, 0x97, 0xae, 0x83, 0xa1, 0x5b, 0x54, 0x01, 0xee, 0x01, 0x18,
  0x64, 0x11, 0x44, 0x8e, 0xf2, 0xc0, 0x5d, 0x45
};

static std::atomic<unsigned> messages;
static PPU_FUNC(callback) {
    CHECK(ctx.r[3] == ld32(base + 0x20100) && ctx.r[5] == 0 && ctx.r[6] == 42);
    CHECK(thread_self() && thread_self() == ctx.thread && ctx.r[4] <= 3);
    messages.fetch_or(1u << ctx.r[4]);
}

int main() {
    mem_init(); mem_commit(0x20000, 0x10000);
    PPUFunc* table[] = {callback, nullptr, nullptr, nullptr, nullptr};
    const PPUImportEntry imports[] = {{"cellVdec", 0, 0, 0x10004}, {"cellGcmSys", 0, 0, 0x1000c}};
    kz_game.imports = imports; kz_game.import_count = 2;
    kz_game.text_begin = 0x10000; kz_game.text_end = 0x10014;
    kz_func_table = table;
    constexpr u32 cb = 0x20010, handle = 0x20100, type = 0x20200, attr = 0x20300;
    constexpr u32 au = 0x20400, data = 0x20500, params = 0x20600, item = 0x20700, dst = 0x21000;
    constexpr u64 user = 0x0123456789abcdefULL;
    st32(g_mem + 0x20000, 0x10000);
    st32(g_mem + cb, 0x20000); st32(g_mem + cb + 4, 42);
    PPUContext ctx{};
    auto call = [&](const char* name, std::initializer_list<u64> args) {
        auto fn = import_lookup(name); CHECK(fn);
        std::copy(args.begin(), args.end(), ctx.r + 3);
        fn(ctx, g_mem);
        return u32(ctx.r[3]);
    };
    for (bool video : {true, false}) {
        messages = 0;
        st32(g_mem + type, video ? 1 : 2);
        CHECK(!call(video ? "cellVdecQueryAttrEx" : "cellAdecQueryAttr", {type, attr}));
        CHECK(ld32(g_mem + attr) == (video ? 0x10000 : 0x1000));
        CHECK(!call(video ? "cellVdecOpenEx" : "cellAdecOpenEx", {type, 0, cb, handle}));
        u32 id = ld32(g_mem + handle);
        auto end = video ? "cellVdecEndSeq" : "cellAdecEndSeq";
        auto get = video ? "cellVdecGetPicItem" : "cellAdecGetPcmItem";
        CHECK(call(end, {id}) == (video ? 0x80610102 : 0x80610002));
        st8(g_mem + params + 13, 2);
        CHECK(!call(video ? "cellVdecStartSeq" : "cellAdecStartSeq", {id, params}));
        if (video) CHECK(!call("cellVdecSetFrameRate", {id, 1}));
        constexpr size_t offsets[] = {0, 80, 98, sizeof red};
        constexpr int order[] = {0, 2, 1};
        for (int i = 0; i < (video ? 3 : 1); ++i) {
            size_t bytes = video ? offsets[i+1] - offsets[i] : sizeof tone;
            memcpy(g_mem + data, video ? red + offsets[i] : tone, bytes);
            st32(g_mem + au, data); st32(g_mem + au + 4, bytes);
            st64(g_mem + au + 8, 90000 + order[i] * 3750);
            st64(g_mem + au + (video ? 24 : 16), user + i);
            CHECK(!(video ? call("cellVdecDecodeAu", {id, 0, au}) : call("cellAdecDecodeAu", {id, au})));
            memset(g_mem + data, 0, bytes);
        }
        CHECK(!call(end, {id}));
        unsigned done = video ? 4 : 8;
        for (int i = 0; i < 5000 && !(messages & done); ++i) sleep_us(1000);
        CHECK(messages == (done | 3));
        CHECK(!call(get, {id, item}));
        auto* info = g_mem + ld32(g_mem + item);
        CHECK(ld64(info + (video ? 16 : 32)) == 90000);
        CHECK(ld64(info + (video ? 48 : 40)) == user);
        if (video) {
            st32(g_mem + params, 1); st8(g_mem + params + 8, 0xab);
            CHECK(!call("cellVdecGetPicture", {id, params, dst}));
            for (int i = 0; i < 64 * 48; ++i) {
                auto* p = g_mem + dst + i * 4;
                CHECK(p[0] > 248 && p[1] < 5 && p[2] < 5 && p[3] == 0xab);
            }
            for (int i = 1; i < 3; ++i) {
                CHECK(!call(get, {id, item}));
                info = g_mem + ld32(g_mem + item);
                CHECK(ld64(info + 16) == 90000u + i * 3750);
                CHECK(ld64(info + 48) == user + order[i]);
                CHECK(!call("cellVdecGetPicture", {id, params, 0}));
            }
        } else {
            CHECK(ld32(info + 12) == 1536 * 8);
            CHECK(!call("cellAdecGetPcm", {id, dst}));
            double energy = 0;
            for (int i = 0; i < 1536; ++i) {
                auto* p = g_mem + dst + i * 8;
                CHECK(ld32(p) == ld32(p + 4));
                float sample = std::bit_cast<float>(ld32(p));
                energy += sample * sample;
            }
            // Reference mono energy 9.994, folded into each channel at -3 dB.
            CHECK(energy > 4.9 && energy < 5.1);
        }
        CHECK(call(get, {id, item}) == (video ? 0x80610104 : 0x80610005));
        if (video) {
            // Re-run the I,P,B sequence with invalid PTS (~0), as Killzone 2's AVI player sends:
            // POC reordering must still deliver display order (I, B, P -> user+0, user+2, user+1).
            messages = 0;
            CHECK(!call("cellVdecStartSeq", {id, params}));
            for (int i = 0; i < 3; ++i) {
                size_t bytes = offsets[i+1] - offsets[i];
                memcpy(g_mem + data, red + offsets[i], bytes);
                st32(g_mem + au, data); st32(g_mem + au + 4, bytes);
                st64(g_mem + au + 8, ~0ull);
                st64(g_mem + au + 24, user + i);
                CHECK(!call("cellVdecDecodeAu", {id, 0, au}));
            }
            CHECK(!call(end, {id}));
            for (int i = 0; i < 5000 && !(messages & done); ++i) sleep_us(1000);
            CHECK(messages == (done | 3));
            for (int i = 0; i < 3; ++i) {
                CHECK(!call(get, {id, item}));
                info = g_mem + ld32(g_mem + item);
                CHECK(ld64(info + 16) == ~0ull);
                CHECK(ld64(info + 48) == user + order[i]);
                CHECK(!call("cellVdecGetPicture", {id, params, 0}));
            }
            CHECK(call(get, {id, item}) == 0x80610104);
        }
        CHECK(!call(video ? "cellVdecClose" : "cellAdecClose", {id}));
    }
    // A later GCM callback must not reuse the codec's descriptor slot.
    const u32 descriptor = native_descriptor(callback);
    CHECK(ld32(g_mem + descriptor) == 0x10010 && table[4] == callback);
    CHECK(table[2] && table[2] != callback);
}
