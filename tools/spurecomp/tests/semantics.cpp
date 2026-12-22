// SPU recompiler tests: instruction vectors, control flow, and real game functions against the reference model.
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include "kz/spu_ops.h"
#include "control_labels.h"
namespace kz { extern const SpuProgram kSpuProgram_test_ops, kSpuProgram_test_ctl, kSpuProgram_test_pic; }
using namespace kz;

// ---- a minimal runtime
struct Fatal : std::runtime_error { using runtime_error::runtime_error; };
struct Host {
    uint32_t reads = 0; std::vector<uint32_t> log;
    uint32_t stop_signal = 0, halt_pc = 0, extern_target = 0, int_calls = 0; bool exit_on_stop = false;
};
static Host host;
static std::string last_fatal;
namespace kz {
uint32_t spu_rdch(SpuContext&, uint32_t) { return ++host.reads * 0x9e3779b1u & 0x3f; }
uint32_t spu_rchcnt(SpuContext&, uint32_t) { return ++host.reads * 0x9e3779b1u & 0x3f; }
void spu_wrch(SpuContext&, uint32_t ch, uint32_t v) { host.log.insert(host.log.end(), {ch, v}); }
void spu_mfc_command(SpuContext& c, uint32_t v) {
    host.log.insert(host.log.end(), {21, v, c.mfc.lsa, c.mfc.eah, c.mfc.eal, c.mfc.size, c.mfc.tag});
}
uint32_t spu_stop(SpuContext&, uint32_t s, uint32_t, uint32_t next) { host.stop_signal = s; return host.exit_on_stop ? kSpuExit : next; }
uint32_t spu_halt(SpuContext&, uint32_t pc) { host.halt_pc = pc; return kSpuExit; }
uint32_t spu_extern_branch(SpuContext& c, uint32_t t) {
    host.extern_target = t; c.r[3] = _mm_add_epi32(c.r[3], _mm_set1_epi32(1000));
    return spu_word0(c.r[0]) & 0x3fffc;
}
void spu_lines_written(uint32_t, uint32_t) {}
uint32_t spu_interrupts_enabled(SpuContext&, uint32_t next) { host.int_calls++; return next; }
void spu_fatal(const SpuContext& c, uint32_t pc, const char* what) {
    char b[256]; snprintf(b, sizeof b, "%s:%05x: %s", c.program ? c.program->name : "?", pc, what);
    last_fatal = b; throw Fatal(b);
}
}

static std::vector<uint8_t> read(const std::string& p) {
    std::ifstream f(p, std::ios::binary); if (!f) { printf("cannot open %s\n", p.c_str()); exit(2); }
    return {std::istreambuf_iterator<char>(f), {}};
}
static SpuVec be(const uint8_t* p) { return spu::rev(_mm_loadu_si128((const __m128i*)p)); }
static bool same(SpuVec a, SpuVec b) { return _mm_movemask_epi8(_mm_cmpeq_epi8(a, b)) == 0xffff; }
static std::string hex(SpuVec v) {
    alignas(16) uint32_t w[4]; _mm_store_si128((__m128i*)w, v);
    char b[40]; snprintf(b, sizeof b, "%08x %08x %08x %08x", w[3], w[2], w[1], w[0]); return b;
}
static uint32_t crc32(const void* d, size_t n) {
    static uint32_t t[256]; if (!t[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ c >> 1 : c >> 1; t[i] = c; }
    uint32_t c = ~0u; auto* p = (const uint8_t*)d; while (n--) c = t[(c ^ *p++) & 255] ^ c >> 8; return ~c;
}
static uint8_t* ls; static SpuContext ctx;
static int failures = 0, checks = 0;
static std::atomic<int> progress{0}; static std::string current;
static void fail(const std::string& s) { if (++failures <= 40) printf("FAIL %s\n", s.c_str()); }
#define CHECK(x) do { checks++; if (!(x)) fail(std::string(#x) + " line " + std::to_string(__LINE__)); } while (0)

static void vectors(const std::string& dir) {
    auto d = read(dir + "/semantics.bin");
    const size_t rec = 32 + 80; int lit = 0, rnd = 0; std::map<std::string, int> per;
    for (size_t o = 0; o + rec <= d.size(); o += rec) {
        uint32_t pc, kind; memcpy(&pc, &d[o], 4); memcpy(&kind, &d[o + 4], 4);
        const char* name = (const char*)&d[o + 8]; const uint8_t* v = &d[o + 32];
        spu_context_init(ctx, ls, nullptr);
        ctx.r[0] = spu_pref(0x200); ctx.r[10] = be(v); ctx.r[11] = be(v + 16); ctx.r[12] = be(v + 32); ctx.r[13] = be(v + 48);
        current = name; progress++;
        spu_run(ctx, kSpuProgram_test_ops, 0x1000, pc, 0x200);
        checks++; (kind ? rnd : lit)++;
        if (!same(ctx.r[13], be(v + 64)) && per[name]++ < 3)
            fail(std::string(name) + (kind ? " (random)" : " (hand-derived)") + " ra " + hex(be(v)) + " rb " + hex(be(v + 16)) + " rc " +
                 hex(be(v + 32)) + " rt " + hex(be(v + 48)) + "\n     got " + hex(ctx.r[13]) + " expected " + hex(be(v + 64)));
    }
    printf("vectors: %d hand-derived, %d random\n", lit, rnd);
}

static void estimates() {
    _mm_setcsr(kSpuMxcsr);
    double worst_r = 0, worst_s = 0, worst_r2 = 0, worst_s2 = 0;
    for (uint32_t k = 0; k < 1u << 22; k++) {
        uint32_t x = 0x3f000000u + (k << 2) + (k & 3);  // [0.5, 2): both exponent parities
        double v; { float f; memcpy(&f, &x, 4); v = f; }
        SpuVec a = _mm_set1_epi32((int)x), one = spu::fone();
        auto d = [](SpuVec q) { uint32_t w = spu_word0(q); float f; memcpy(&f, &w, 4); return (double)f; };
        SpuVec y = spu::fi(a, spu::frest(a)), t = spu::fnms(a, y, one), y2 = spu::fma(t, y, y);
        worst_r = std::max(worst_r, std::fabs(d(y) * v - 1)); worst_r2 = std::max(worst_r2, std::fabs(d(y2) * v - 1));
        SpuVec s = spu::fi(a, spu::frsqest(a)), ax = spu::fm(a, s), h = spu::fm(s, _mm_set1_epi32(0x3f000000));
        SpuVec s2 = spu::fma(spu::fnms(ax, s, one), h, s); double r = std::sqrt(v);
        worst_s = std::max(worst_s, std::fabs(d(s) * r - 1)); worst_s2 = std::max(worst_s2, std::fabs(d(s2) * r - 1));
    }
    _mm_setcsr(0x1f80);
    printf("estimates: frest+fi 2^%.2f, after Newton 2^%.2f; frsqest+fi 2^%.2f, after Newton 2^%.2f\n", std::log2(worst_r),
           std::log2(worst_r2), std::log2(worst_s), std::log2(worst_s2));
    CHECK(worst_r < std::ldexp(1, -11)); CHECK(worst_s < std::ldexp(1, -11));
    CHECK(worst_r2 < std::ldexp(1, -22)); CHECK(worst_s2 < std::ldexp(1, -22));
}

static SpuVec w4(uint32_t v) { return _mm_set1_epi32((int)v); }
static uint32_t g(int r) { return spu_word0(ctx.r[r]); }
static const SpuProgram* prog; static uint32_t load, delta;
static void start(std::initializer_list<uint32_t> args) {
    host = {}; spu_context_init(ctx, ls, nullptr); ctx.r[0] = spu_pref(0x200); ctx.r[1] = w4(0x3e000);
    int r = 3; for (uint32_t a : args) ctx.r[r++] = w4(a);
}
static uint32_t go(uint32_t fn) { progress++; current = std::string("control ") + prog->name + " " + std::to_string(fn) + " last " + std::to_string(ctx.depth); return spu_run(ctx, *prog, load, fn + delta, 0x200); }

#define CONTROL(NS) static void control_##NS() { using namespace NS; \
    prog = &kSpuProgram_##NS; load = NS::base == 0 ? 0x5670 : NS::base; delta = load - NS::base; memcpy(ls + load, image, size); \
    start({100}); CHECK(go(sum) == 0x200); CHECK(g(3) == 5050); \
    start({5}); go(rec); CHECK(g(3) == 15); CHECK(g(1) == 0x3e000); \
    start({4000}); go(rec); CHECK(g(3) == 4000u * 4001 / 2); CHECK(g(1) == 0x3e000);          /* deeper than kSpuMaxDepth */ \
    start({3000000}); go(pingpong); CHECK(g(3) == 3000000);                                   /* tail calls */ \
    for (uint32_t k = 0; k < 6; k++) { start({k}); go(table); CHECK(g(3) == (k == 0 ? 100u : k == 1 || k == 3 ? 101u : k == 2 ? 102u : ~0u)); } \
    start({1, add7 + delta}); go(icall); CHECK(g(3) == 8); \
    start({1, 0x2f00}); CHECK(go(icall) == 0x200); CHECK(g(3) == 1001); CHECK(host.extern_target == 0x2f00); \
    start({0}); go(lj); CHECK(g(3) == 18); \
    start({0}); go(mlink); CHECK(g(3) == 13); \
    memset(ls, 0, 64); ls[0x2f] = 0x5a; \
    start({0x40004, 0x01020304, 0, 0x20, 0x3fff0}); go(mem); \
    CHECK(ls[0x10] == 1 && ls[0x13] == 4 && ls[0x1c] == 1); /* address 0x40014 wraps to 0x10 */ \
    CHECK((g(5) >> 24) == ls[0x20]); CHECK(spu_word0(_mm_slli_si128(ctx.r[5], 12)) == 0x5a); /* 0x40024 -> 0x20 */ \
    CHECK((ls[0x3fff0] | ls[0x3fff1] | ls[0x3fffc]) == 0 && ls[0x3ffff] == 0x5a);            /* 0x7fff4 -> 0x3fff0 */ \
    start({0, 0xcafef00d}); go(memabs); CHECK(g(3) == 0xcafef00d && g(5) == 0xcafef00d); CHECK(ls[0x3ffe0] == 0xca && ls[0x3ffe3] == 0x0d); \
    CHECK(ls[data1 + delta] == 0xca); memcpy(ls + load, image, size); \
    start({0}); go(fold); CHECK(g(3) == 0x3f800000); CHECK(g(4) == 0x3f7fffff); CHECK(g(5) == 0); \
    /* taken branches leave their bit clear: brz brnz brhz brhnz biz binz bihz bihnz */ \
    start({0}); go(cond); CHECK(g(3) == 0xaa); start({1}); go(cond); CHECK(g(3) == 0x55); \
    start({0x10000}); go(cond); CHECK(g(3) == 0x99); \
    start({0}); go(bicond); CHECK(g(4) == 1); start({1}); go(bicond); CHECK(g(4) == 2); \
    start({8}); go(halt); CHECK(g(4) == 2); start({7}); CHECK(go(halt) == kSpuExit); CHECK(g(4) == 1 && host.halt_pc == halt + 4 + delta); \
    start({0}); go(stop_); CHECK(host.stop_signal == 0x123 && g(5) == 2); \
    start({0}); host.exit_on_stop = true; CHECK(go(stop_) == kSpuExit); CHECK(g(5) == 1); \
    start({11, 12, 13, 14, 15, 0x40}); go(chan); \
    CHECK((host.log == std::vector<uint32_t>{21, 0x40, 11, 12, 13, 14, 15, 28, g(4)})); CHECK(host.reads == 2); CHECK(_mm_extract_epi32(ctx.r[3], 0) == 0); \
    start({0x500}); ctx.r[6] = _mm_set1_epi64x(0x3ff0000000000000); ctx.r[7] = _mm_set1_epi64x(0x3cafffffffffffff); go(rmode); \
    CHECK(g(5) == 0x3ff00000 && _mm_extract_epi32(ctx.r[5], 2) == 0); CHECK(g(3) == 0x500); \
    start({0}); ctx.r[6] = _mm_set1_epi64x(0x3ff0000000000000); ctx.r[7] = _mm_set1_epi64x(0x3cafffffffffffff); go(rmode); \
    CHECK(_mm_extract_epi32(ctx.r[5], 2) == 1); \
    start({0}); ctx.int_enabled = 5; go(ints); CHECK(ctx.int_enabled == 1 && host.int_calls == 0); \
    start({0}); ctx.int_pending = 1; go(ints); CHECK(host.int_calls == 1); \
    start({0}); bool thrown = false; try { go(wild); } catch (const Fatal&) { thrown = true; } _mm_setcsr(0x1f80); \
    char want[64]; snprintf(want, sizeof want, "%s:%05x", #NS, data1 + 4 + delta); \
    CHECK(thrown && last_fatal.find(want) == 0); printf("  unknown target reported as: %s\n", last_fatal.c_str()); }
CONTROL(test_ctl)
CONTROL(test_pic)

#ifndef KZ_SYNTHETIC_ONLY
static void differential(const std::string& dir) {
    auto fill = read(dir + "/fill.bin"), d = read(dir + "/diff.bin"), eboot = read(std::string(KZ_EBOOT));
    const size_t rec = 32 + 4096; std::map<std::string, std::pair<int, int>> per; uint64_t insns = 0;
    auto t0 = std::chrono::steady_clock::now(); double run = 0; size_t n = 0;
    for (size_t o = 0; o + rec <= d.size(); o += rec, n++) {
        uint32_t h[8]; memcpy(h, &d[o], 32);
        const SpuProgram& p = *kSpuPrograms[h[0]];
        memcpy(ls, fill.data(), kSpuLsSize);
        memset(ls + h[1], 0, p.mem_size); memcpy(ls + h[1], &eboot[p.guest_addr - 0x10000], p.image_size);
        if (std::string(p.name).rfind("elf", 0) == 0) {  // segments are not contiguous in the file: use the program headers
            size_t e = p.guest_addr - 0x10000; while (memcmp(&eboot[e], "\x7f" "ELF", 4)) e -= 4;
            auto u = [&](size_t q) { return (uint32_t)eboot[q] << 24 | eboot[q + 1] << 16 | eboot[q + 2] << 8 | eboot[q + 3]; };
            memset(ls + h[1], 0, p.image_size);
            for (int k = 0; k < (eboot[e + 44] << 8 | eboot[e + 45]); k++) {
                size_t q = e + u(e + 28) + 32 * k;
                if (u(q) == 1) memcpy(ls + u(q + 8), &eboot[e + u(q + 4)], u(q + 16));
            }
        }
        host = {}; spu_context_init(ctx, ls, nullptr);
        ctx.srr0 = 0x200; for (int r = 0; r < 128; r++) ctx.r[r] = be(&d[o + 32 + 16 * r]);
        char where[64]; snprintf(where, sizeof where, "%s f_%05x run %zu", p.name, h[2], n); current = where; progress++;
        auto& c = per[p.name]; c.first++; insns += h[3]; checks++;
        std::string err;
        auto t1 = std::chrono::steady_clock::now();
        try { spu_run(ctx, p, h[1], h[2], 0x200); } catch (const Fatal& e) { err = e.what(); _mm_setcsr(0x1f80); }
        run += std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count();
        if (err.empty()) {
            for (int r = 0; r < 128 && err.empty(); r++) { SpuVec x = be(&d[o + 32 + 2048 + 16 * r]);
                if (!same(ctx.r[r], x)) err = "$" + std::to_string(r) + " got " + hex(ctx.r[r]) + " expected " + hex(x); }
            if (err.empty() && crc32(ls, kSpuLsSize) != h[6]) err = "local store differs";
            if (err.empty() && (host.reads != h[4] || crc32(host.log.data(), host.log.size() * 4) != h[5])) err = "channel traffic differs";
        }
        if (!err.empty()) { c.second++; fail(std::string(where) + ": " + err); }
    }
    printf("differential: %zu runs, %llu SPU instructions, %.3f s inside recompiled code\n", n, (unsigned long long)insns, run);
    for (auto& [k, v] : per) if (v.second) printf("  %s: %d of %d runs differ\n", k.c_str(), v.second, v.first);
}

// Repeats the longest real-code runs and reports SPU instructions per second inside recompiled code.
static void bench(const std::string& dir) {
    auto fill = read(dir + "/fill.bin"), d = read(dir + "/diff.bin"), eboot = read(std::string(KZ_EBOOT));
    const size_t rec = 32 + 4096; uint64_t insns = 0; double run = 0; int n = 0;
    for (size_t o = 0; o + rec <= d.size(); o += rec) {
        uint32_t h[8]; memcpy(h, &d[o], 32); const SpuProgram& p = *kSpuPrograms[h[0]];
        if (h[3] < 800 || std::string(p.name).rfind("elf", 0) == 0) continue;
        current = p.name; n++;
        for (int k = 0; k < 200; k++) {
            memcpy(ls, fill.data(), kSpuLsSize); memset(ls + h[1], 0, p.mem_size); memcpy(ls + h[1], &eboot[p.guest_addr - 0x10000], p.image_size);
            host = {}; spu_context_init(ctx, ls, nullptr); for (int r = 0; r < 128; r++) ctx.r[r] = be(&d[o + 32 + 16 * r]);
            auto t = std::chrono::steady_clock::now(); spu_run(ctx, p, h[1], h[2], 0x200);
            run += std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); insns += h[3]; progress++;
        }
    }
    printf("bench: %d runs x 200, %.0f million SPU instructions per second\n", n, insns / run / 1e6);
}

#endif

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    ls = (uint8_t*)_aligned_malloc(kSpuLsSize, 4096);
#else
    ls = (uint8_t*)std::aligned_alloc(4096, kSpuLsSize);
#endif
    if (!ls) return 2;
    memset(ls, 0, kSpuLsSize);
    std::string dir = argc > 1 ? argv[1] : KZ_TEST_DIR;
#ifndef KZ_SYNTHETIC_ONLY
    std::thread([] { for (int last = -1;;) { std::this_thread::sleep_for(std::chrono::seconds(20));
        int p = progress; if (p == last) { printf("HANG in %s\n", current.c_str()); _exit(3); } last = p; } }).detach();
    if (argc > 2) { bench(dir); fflush(stdout); _exit(0); }
#endif
    vectors(dir); estimates(); control_test_ctl(); control_test_pic();
#ifndef KZ_SYNTHETIC_ONLY
    differential(dir);
#endif
    printf("%d checks, %d failures\n", checks, failures);
    fflush(stdout); std::_Exit(failures != 0);
}