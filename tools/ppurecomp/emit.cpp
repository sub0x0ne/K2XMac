// Instruction translator: one PowerPC/AltiVec instruction -> one C++ statement over kz/ppu_ops.h.
// An empty string means "not supported"; the caller reports it and emits kz_unimplemented.
#include "emit.h"
#include <atomic>
#include <cstdarg>
#include <mutex>
#include <thread>
using S = std::string;

std::set<u32> hooked;
S F(const char* f, ...) {
    char b[1024]; va_list v; va_start(v, f); int n = vsnprintf(b, sizeof b, f, v); va_end(v);
    if (n < 0 || n >= (int)sizeof b) { fprintf(stderr, "format overflow\n"); abort(); }
    return b;
}

unsigned jobs = 1;
void each(size_t n, size_t grain, const std::function<void(size_t)>& f) {
    std::atomic<size_t> next{ 0 };
    auto work = [&] { for (size_t a; (a = next.fetch_add(grain)) < n;) for (size_t i = a; i < std::min(n, a + grain); i++) f(i); };
    std::vector<std::thread> pool;
    for (size_t k = 1; k < std::min<size_t>(jobs, (n + grain - 1) / grain); k++) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
}

// one function at a time on each thread
static thread_local u32 cur;          // address being translated
static thread_local const Func* fn;
static thread_local bool has_setjmp;  // the function being emitted calls setjmp, so it must keep its host frame

static S R(u32 n) { return F("ctx.r[%u]", n); }
static S mask64(u32 mb, u32 me) { // PowerPC bit numbering, wraps when mb > me
    u64 a = ~0ull >> mb, b = ~0ull << (63 - me);
    return F("0x%llXull", (unsigned long long)(mb <= me ? a & b : a | b));
}
static S rc0(bool rc, const S& reg) { return rc ? " rc0(ctx, " + reg + ");" : ""; }

static S jump(u32 t) {
    if (t >= fn->start && t < fn->end) return F("goto L_%08X;", t);
    if (!in_text(t)) return F("kz_bad_jump(ctx, 0x%X, 0x%X);", cur, t);
    return F(has_setjmp ? "{ sub_%08X(ctx, base); return; }" : "[[clang::musttail]] return sub_%08X(ctx, base);", t);
}

static S branch(u32 w) {
    u32 op = w >> 26, xo = w >> 1 & 1023, bo = w >> 21 & 31, bi = w >> 16 & 31; bool lk = w & 1;
    S pre, act, c;
    if (op == 16 || op == 18) {
        u32 t = btarget(cur, w);
        if (!lk) act = jump(t);
        else if (t == cur + 4) act = "";                       // reads the program counter into LR
        else if (fn_setjmp && t == fn_setjmp)
            // the guest routine saves guest registers; _setjmp marks the matching host frame. After a longjmp, execution
            // resumes here with the guest registers already restored and r3 holding longjmp's value.
            act = F("void* jb = kz_jump_slot(ctx, (u32)ctx.r[3]); sub_%08X(ctx, base); _setjmp(*(jmp_buf*)jb);", t);
        else if (fn_restore && t == fn_restore)
            // Comes back when somebody restores the context that the function around this call has saved. The saved return address is that
            // function's own (the runtime checks it), so there it ends.
            act = F("sub_%08X(ctx, base); return;", t);
        else if (in_text(t)) act = F("sub_%08X(ctx, base);", t);
        else act = F("kz_bad_call(ctx, 0x%X, 0x%X);", cur, t);
    } else if (xo == 16) {                                      // bclr
        if (lk) { pre = "u32 t = (u32)ctx.lr; "; act = F("KZ_CALL_INDIRECT(0x%X, t);", cur); }
        else act = fn_longjmp && fn->start == fn_longjmp ? "kz_long_jump(ctx, jb);" : "return;";
    } else {                                                    // bcctr
        auto it = tables.find(cur);
        if (lk) act = F("KZ_CALL_INDIRECT(0x%X, ctx.ctr);", cur);
        else if (it == tables.end()) act = F("KZ_TAIL_INDIRECT(0x%X, ctx.ctr);", cur);
        else {
            std::set<u32> seen;
            act = "switch ((u32)ctx.ctr) { ";
            for (u32 t : it->second.targets) if (seen.insert(t).second) act += F("case 0x%X: ", t) + jump(t) + " ";
            act += F("default: kz_bad_jump(ctx, 0x%X, (u32)ctx.ctr); }", cur);
        }
    }
    if (lk) pre += F("ctx.lr = 0x%X; ", cur + 4);
    if (op != 18) {
        if (!(bo & 4)) { pre += "--ctx.ctr; "; c = bo & 2 ? "ctx.ctr == 0" : "ctx.ctr != 0"; }
        if (!(bo & 16)) { if (!c.empty()) c += " && "; c += F(bo & 8 ? "ctx.cr[%u]" : "!ctx.cr[%u]", bi); }
    }
    return "{ " + pre + (c.empty() ? act : "if (" + c + ") { " + act + " }") + " }";
}

static S trap(u32 to, bool dbl, const S& a, const S& b) {
    if (to == 31) return F("kz_trap(ctx, 0x%X);", cur);
    S t = dbl ? "(s64)" : "(s32)", u = dbl ? "(u64)" : "(u32)", c = "0";
    auto add = [&](u32 bit, const S& ty, const char* o) { if (to & bit) c += " || " + ty + a + " " + o + " " + ty + b; };
    add(16, t, "<"); add(8, t, ">"); add(4, t, "=="); add(2, u, "<"); add(1, u, ">");
    return "if (" + c + F(") kz_trap(ctx, 0x%X);", cur);
}

static S vec(u32 w) {
    u32 d = w >> 21 & 31, a = w >> 16 & 31, b = w >> 11 & 31, c = w >> 6 & 31, xo = w & 2047;
    S D = F("ctx.v[%u].i = ", d), A = F("ctx.v[%u].i", a), B = F("ctx.v[%u].i", b), C = F("ctx.v[%u].i", c);
    auto fv = [](const S& x) { return "vf(" + x + ")"; };
    auto i3 = [&](const char* f) { return D + f + "(" + A + ", " + B + ", " + C + ");"; };
    auto f2 = [&](const char* f) { return D + "vi(" + f + "(" + fv(A) + ", " + fv(B) + "));"; };
    auto mul = [&](const char* f, const char* e) { return D + f + "(" + e + "(" + A + "), " + e + "(" + B + "));"; };
    if (a == b && (xo == 1220 || xo == 1152 || xo == 1092 || xo == 1024 || xo == 1088)) return D + "_mm_setzero_si128();"; // a value against itself: how the compilers write zero. It reads nothing
    if (a == b && (xo == 6 || xo == 70 || xo == 134)) return D + "_mm_set1_epi32(-1);";
    switch (w & 63) {
    case 32: return i3("vmhaddshs");
    case 33: return i3("vmhraddshs");
    case 34: return D + "_mm_add_epi16(_mm_mullo_epi16(" + A + ", " + B + "), " + C + ");";
    case 36: return i3("vmsumubm");
    case 37: return i3("vmsummbm");
    case 38: return i3("vmsumuhm");
    case 39: return i3("vmsumuhs");
    case 40: return D + "_mm_add_epi32(_mm_madd_epi16(" + A + ", " + B + "), " + C + ");";
    case 41: return i3("vmsumshs");
    case 42: return i3("vsel");
    case 43: return i3("vperm");
    case 44: return D + F("_mm_alignr_epi8(%s, %s, %u);", A.c_str(), B.c_str(), 16 - (c & 15));
    case 46: return D + "vi(_mm_fmadd_ps(" + fv(A) + ", " + fv(C) + ", " + fv(B) + "));";
    case 47: return i3("vnmsubfp");
    }
    auto cmpr = [&](const S& m, bool bounds = false) {
        return "{ V m = " + m + "; " + D + "m;" + (w >> 10 & 1 ? bounds ? " cr6_bounds(ctx, m);" : " cr6(ctx, m);" : "") + " }";
    };
    auto ci = [&](const char* f, const char* p) { return cmpr(S(f) + "(" + p + "(" + A + "), " + p + "(" + B + "))"); };
    auto cf = [&](const char* f) { return cmpr(S("vi(") + f + "(" + fv(A) + ", " + fv(B) + "))"); };
    switch (xo & 1023) {
    case 6: return ci("_mm_cmpeq_epi8", "");
    case 70: return ci("_mm_cmpeq_epi16", "");
    case 134: return ci("_mm_cmpeq_epi32", "");
    case 198: return cf("_mm_cmpeq_ps");
    case 454: return cf("_mm_cmpge_ps");
    case 710: return cf("_mm_cmpgt_ps");
    case 518: return ci("_mm_cmpgt_epi8", "vxor80");
    case 582: return ci("_mm_cmpgt_epi16", "vsxh");
    case 646: return ci("_mm_cmpgt_epi32", "vsxw");
    case 774: return ci("_mm_cmpgt_epi8", "");
    case 838: return ci("_mm_cmpgt_epi16", "");
    case 902: return ci("_mm_cmpgt_epi32", "");
    case 966: return cmpr("vcmpbfp(" + A + ", " + B + ")", true);
    }
    static const std::map<u32, const char*> bin = {
        {0,"_mm_add_epi8"}, {64,"_mm_add_epi16"}, {128,"_mm_add_epi32"}, {384,"vaddcuw"}, {512,"_mm_adds_epu8"}, {576,"_mm_adds_epu16"}, {640,"vadduws"},
        {768,"_mm_adds_epi8"}, {832,"_mm_adds_epi16"}, {896,"vaddsws"}, {1024,"_mm_sub_epi8"}, {1088,"_mm_sub_epi16"}, {1152,"_mm_sub_epi32"},
        {1408,"vsubcuw"}, {1536,"_mm_subs_epu8"}, {1600,"_mm_subs_epu16"}, {1664,"vsubuws"}, {1792,"_mm_subs_epi8"}, {1856,"_mm_subs_epi16"}, {1920,"vsubsws"},
        {2,"_mm_max_epu8"}, {66,"_mm_max_epu16"}, {130,"_mm_max_epu32"}, {258,"_mm_max_epi8"}, {322,"_mm_max_epi16"}, {386,"_mm_max_epi32"},
        {514,"_mm_min_epu8"}, {578,"_mm_min_epu16"}, {642,"_mm_min_epu32"}, {770,"_mm_min_epi8"}, {834,"_mm_min_epi16"}, {898,"_mm_min_epi32"},
        {1026,"_mm_avg_epu8"}, {1090,"_mm_avg_epu16"}, {1154,"vavguw"}, {1282,"vavgsb"}, {1346,"vavgsh"}, {1410,"vavgsw"},
        {4,"vrlb"}, {68,"vrlh"}, {132,"vrlw"}, {260,"vslb"}, {324,"vslh"}, {388,"vslw"}, {452,"vsl"}, {516,"vsrb"}, {580,"vsrh"}, {644,"vsrw"}, {708,"vsr"},
        {772,"vsrab"}, {836,"vsrah"}, {900,"vsraw"}, {1028,"_mm_and_si128"}, {1156,"_mm_or_si128"}, {1220,"_mm_xor_si128"}, {1036,"vslo"}, {1100,"vsro"},
        {1544,"vsum4ubs"}, {1608,"vsum4shs"}, {1800,"vsum4sbs"}, {1672,"vsum2sws"}, {1928,"vsumsws"},
        {1034,"vmaxfp"}, {1098,"vminfp"}, {14,"vpkuhum"}, {78,"vpkuwum"}, {142,"vpkuhus"}, {206,"vpkuwus"}, {782,"vpkpx"} };
    // Operands swap because host lane order mirrors guest element order.
    static const std::map<u32, const char*> rev = {
        {1092,"_mm_andnot_si128"}, {12,"_mm_unpackhi_epi8"}, {76,"_mm_unpackhi_epi16"}, {140,"_mm_unpackhi_epi32"},
        {268,"_mm_unpacklo_epi8"}, {332,"_mm_unpacklo_epi16"}, {396,"_mm_unpacklo_epi32"},
        {270,"_mm_packus_epi16"}, {334,"_mm_packus_epi32"}, {398,"_mm_packs_epi16"}, {462,"_mm_packs_epi32"} };
    static const std::map<u32, const char*> un = { {266,"vrefp"}, {330,"vrsqrtefp"}, {394,"vexptefp"}, {458,"vlogefp"} };
    if (auto i = bin.find(xo); i != bin.end()) return D + i->second + "(" + A + ", " + B + ");";
    if (auto i = rev.find(xo); i != rev.end()) return D + i->second + "(" + B + ", " + A + ");";
    if (auto i = un.find(xo); i != un.end()) return D + i->second + "(" + B + ");";
    auto rnd = [&](const char* m) { return D + "vi(_mm_round_ps(" + fv(B) + ", " + m + " | _MM_FROUND_NO_EXC));"; };
    auto cvt = [&](const char* f) { return D + f + "(" + B + F(", %u);", a); };
    switch (xo) {
    case 10: return f2("_mm_add_ps");
    case 74: return f2("_mm_sub_ps");
    case 1284: return D + "vnot(_mm_or_si128(" + A + ", " + B + "));";
    case 8: return mul("_mm_mullo_epi16", "lo8u");
    case 264: return mul("_mm_mullo_epi16", "lo8s");
    case 520: return mul("_mm_mullo_epi16", "hi8u");
    case 776: return mul("_mm_mullo_epi16", "hi8s");
    case 72: return mul("_mm_mullo_epi32", "lo16u");
    case 328: return mul("_mm_mullo_epi32", "lo16s");
    case 584: return mul("_mm_mullo_epi32", "hi16u");
    case 840: return mul("_mm_mullo_epi32", "hi16s");
    case 522: return rnd("_MM_FROUND_TO_NEAREST_INT");
    case 586: return rnd("_MM_FROUND_TO_ZERO");
    case 650: return rnd("_MM_FROUND_TO_POS_INF");
    case 714: return rnd("_MM_FROUND_TO_NEG_INF");
    case 778: return cvt("vcfux");
    case 842: return cvt("vcfsx");
    case 906: return cvt("vctuxs");
    case 970: return cvt("vctsxs");
    case 524: return D + F("_mm_shuffle_epi8(%s, _mm_set1_epi8(%u));", B.c_str(), 15 - (a & 15));
    case 588: { u32 l = 2 * (7 - (a & 7)); return D + F("_mm_shuffle_epi8(%s, _mm_set1_epi16(0x%X));", B.c_str(), (l + 1) << 8 | l); }
    case 652: return D + F("_mm_shuffle_epi32(%s, 0x%02X);", B.c_str(), (3 - (a & 3)) * 0x55);
    case 780: return D + F("_mm_set1_epi8(%d);", sx(a, 5));
    case 844: return D + F("_mm_set1_epi16(%d);", sx(a, 5));
    case 908: return D + F("_mm_set1_epi32(%d);", sx(a, 5));
    case 526: return D + "_mm_cvtepi8_epi16(_mm_srli_si128(" + B + ", 8));";
    case 654: return D + "_mm_cvtepi8_epi16(" + B + ");";
    case 590: return D + "_mm_cvtepi16_epi32(_mm_srli_si128(" + B + ", 8));";
    case 718: return D + "_mm_cvtepi16_epi32(" + B + ");";
    case 846: return D + "vupkpx(_mm_srli_si128(" + B + ", 8));";
    case 974: return D + "vupkpx(" + B + ");";
    }
    return {};
}

static S fp(u32 w) {
    u32 op = w >> 26, d = w >> 21 & 31, a = w >> 16 & 31, b = w >> 11 & 31, c = w >> 6 & 31, xo = w >> 1 & 1023;
    bool s = op == 59;
    if (w & 1) return {}; // record forms copy FPSCR exception bits, which are not modelled
    S D = F("ctx.f[%u].d = ", d), DU = F("ctx.f[%u].u = ", d), A = F("ctx.f[%u].d", a), B = F("ctx.f[%u].d", b), C = F("ctx.f[%u].d", c), BU = F("ctx.f[%u].u", b);
    auto r = [&](const S& e) { return D + (s ? "to_s(" + e + ");" : e + ";"); };
    switch (w >> 1 & 31) {
    case 18: return r(A + " / " + B);
    case 20: return r(A + " - " + B);
    case 21: return r(A + " + " + B);
    case 22: return r("__builtin_sqrt(" + B + ")");
    case 24: return s ? r("1.0 / " + B) : "";
    case 25: return r(A + " * " + C);
    case 26: return r("1.0 / __builtin_sqrt(" + B + ")");
    case 23: return s ? "" : D + A + " >= 0.0 ? " + C + " : " + B + ";";
    case 28: case 29: case 30: case 31: // the negated forms round first and negate afterwards
        return D + (w & 4 ? "-" : "") + (s ? "fmas_(" : "fma_(") + A + ", " + C + (w & 2 ? ", " : ", -") + B + ");";
    }
    if (s) return {};
    u32 nib = 4 * (7 - (d >> 2));
    switch (xo) {
    case 0: case 32: return F("fcmp(ctx, %u, ", d >> 2) + A + ", " + B + ");";
    case 12: return D + "to_s(" + B + ");";
    case 14: return DU + "fctiw(" + B + ");";
    case 15: return DU + "fctiwz(" + B + ");";
    case 814: return DU + "fctid(" + B + ");";
    case 815: return DU + "fctidz(" + B + ");";
    case 846: return D + F("(double)ctx.f[%u].s;", b);
    case 40: return DU + BU + " ^ (1ull << 63);";
    case 72: return DU + BU + ";";
    case 136: return DU + BU + " | (1ull << 63);";
    case 264: return DU + BU + " & ~(1ull << 63);";
    case 583: return DU + "0xFFF8000000000000ull | ctx.fpscr;";
    case 711: {
        u32 fm = w >> 17 & 255, m = 0;
        for (int i = 0; i < 8; i++) if (fm >> i & 1) m |= 15u << (4 * i);
        return F("fpscr_set(ctx, (u32)ctx.f[%u].u, 0x%Xu);", b, m);
    }
    case 134: return F("fpscr_set(ctx, 0x%Xu, 0x%Xu);", (b >> 1) << nib, 15u << nib);
    case 38: return F("fpscr_set(ctx, ~0u, 0x%Xu);", 1u << (31 - d));
    case 70: return F("fpscr_set(ctx, 0, 0x%Xu);", 1u << (31 - d));
    }
    return {};
}

static S x31(u32 w) {
    u32 d = w >> 21 & 31, a = w >> 16 & 31, b = w >> 11 & 31, xo = w >> 1 & 1023, spr = a | b << 5; bool rc = w & 1, L = d & 1;
    S A = R(a), B = R(b), T = R(d), ea = a ? "(u32)(" + A + " + " + B + ")" : "(u32)" + B, p = "base + " + ea;
    auto RD = [&](const S& x) { return T + " = " + x + ";" + rc0(rc, T); };
    auto RA = [&](const S& x) { return A + " = " + x + ";" + rc0(rc, A); };
    auto f2 = [&](const char* f, const S& x, const S& y) { return S(f) + "(" + x + ", " + y + ")"; };
    auto upd = [&](const S& x) { return "{ u32 ea = " + ea + "; " + x + " " + A + " = ea; }"; };
    auto ld = [&](const char* f, const char* t = "") { return T + " = " + t + f + "(" + p + ");"; };
    auto ldu = [&](const char* f, const char* t = "") { return upd(T + " = " + t + f + "(base + ea);"); };
    auto st = [&](const char* f, const char* t) { return S(f) + "(" + p + ", " + t + T + ");"; };
    auto stu = [&](const char* f, const char* t) { return upd(S(f) + "(base + ea, " + t + T + ");"); };
    S Fd = F("ctx.f[%u].d", d), Vd = F("ctx.v[%u].i", d);
    auto lv = [&](const char* f) { return Vd + " = " + f + "(base, " + ea + ");"; };
    auto sv = [&](const char* f) { return S(f) + "(base, " + ea + ", " + Vd + ");"; };
    switch (xo) {
    case 0: return F(L ? "cmp<s64>(ctx, %u, (s64)%s, (s64)%s);" : "cmp<s32>(ctx, %u, (s32)%s, (s32)%s);", d >> 2, A.c_str(), B.c_str());
    case 32: return F(L ? "cmp<u64>(ctx, %u, %s, %s);" : "cmp<u32>(ctx, %u, (u32)%s, (u32)%s);", d >> 2, A.c_str(), B.c_str());
    case 4: return trap(d, false, A, B);
    case 68: return trap(d, true, A, B);
    case 8: return "{ u64 a = " + A + ", b = " + B + "; " + T + " = b - a; ctx.xer_ca = b >= a; }" + rc0(rc, T);
    case 10: return RD("addc(ctx, " + A + ", " + B + ")");
    case 136: return RD("adde(ctx, ~" + A + ", " + B + ")");
    case 138: return RD("adde(ctx, " + A + ", " + B + ")");
    case 200: return RD("adde(ctx, ~" + A + ", 0)");
    case 202: return RD("adde(ctx, " + A + ", 0)");
    case 232: return RD("adde(ctx, ~" + A + ", ~0ull)");
    case 234: return RD("adde(ctx, " + A + ", ~0ull)");
    case 40: return RD(a == b ? S("(u64)0") : B + " - " + A);
    case 104: return RD("0 - " + A);
    case 266: return RD(A + " + " + B);
    case 9: return RD(f2("mulhdu", A, B));
    case 73: return RD(f2("mulhd", A, B));
    case 233: return RD(A + " * " + B);
    case 11: return RD("((u64)(u32)" + A + " * (u32)" + B + ") >> 32");
    case 75: return RD("((s64)(s32)" + A + " * (s32)" + B + ") >> 32");
    case 235: return RD("(s64)(s32)" + A + " * (s32)" + B);
    case 457: return RD(f2("divdu", A, B));
    case 459: return RD(f2("divwu", A, B));
    case 489: return RD(f2("divd", A, B));
    case 491: return RD(f2("divw", A, B));
    case 28: return RA(T + " & " + B);
    case 60: return RA(T + " & ~" + B);
    case 444: return RA(T + " | " + B);
    case 412: return RA(T + " | ~" + B);
    case 316: return RA(d == b ? S("(u64)0") : T + " ^ " + B);
    case 284: return RA("~(" + T + " ^ " + B + ")");
    case 476: return RA("~(" + T + " & " + B + ")");
    case 124: return RA("~(" + T + " | " + B + ")");
    case 24: return RA(f2("slw", T, B));
    case 536: return RA(f2("srw", T, B));
    case 27: return RA(f2("sld", T, B));
    case 539: return RA(f2("srd", T, B));
    case 792: return RA("sraw(ctx, " + T + ", " + B + ")");
    case 794: return RA("srad(ctx, " + T + ", " + B + ")");
    case 824: return RA("sraw(ctx, " + T + F(", %u)", b));
    case 826: case 827: return RA("srad(ctx, " + T + F(", %u)", b | (w >> 1 & 1) << 5));
    case 26: return RA("(u64)__builtin_clzg((u32)" + T + ", 32)");
    case 58: return RA("(u64)__builtin_clzg((u64)" + T + ", 64)");
    case 922: return RA("(s64)(s16)" + T);
    case 954: return RA("(s64)(s8)" + T);
    case 986: return RA("(s64)(s32)" + T);
    case 19: return T + " = cr_get(ctx);";
    case 144: return "cr_set(ctx, (u32)" + T + F(", 0x%X);", w >> 12 & 255);
    case 339: return spr == 8 ? T + " = ctx.lr;" : spr == 9 ? T + " = ctx.ctr;" : spr == 1 ? T + " = xer_get(ctx);" : spr == 256 ? T + " = ctx.vrsave;" : "";
    case 467: return spr == 8 ? "ctx.lr = " + T + ";" : spr == 9 ? "ctx.ctr = " + T + ";" : spr == 1 ? "xer_set(ctx, " + T + ");" : spr == 256 ? "ctx.vrsave = (u32)" + T + ";" : "";
    case 371: return spr == 268 ? T + " = kz_timebase();" : spr == 269 ? T + " = kz_timebase() >> 32;" : "";
    case 598: case 854: return "__atomic_thread_fence(__ATOMIC_SEQ_CST);";
    case 54: case 86: case 246: case 278: case 982: return ";"; // cache hints: no effect on coherent host caches
    case 1014: return "__builtin_memset(base + (" + ea + " & ~127u), 0, 128);";
    case 20: return T + " = lwarx(ctx, base, " + ea + ");";
    case 84: return T + " = ldarx(ctx, base, " + ea + ");";
    case 150: return "stwcx(ctx, base, " + ea + ", (u32)" + T + ");";
    case 214: return "stdcx(ctx, base, " + ea + ", " + T + ");";
    case 87: return ld("ld8");
    case 279: return ld("ld16");
    case 343: return ld("ld16", "(s64)(s16)");
    case 23: return ld("ld32");
    case 341: return ld("ld32", "(s64)(s32)");
    case 21: return ld("ld64");
    case 534: return T + " = bs(ld32(" + p + "));";
    case 790: return T + " = bs(ld16(" + p + "));";
    case 532: return T + " = bs(ld64(" + p + "));";
    case 119: return ldu("ld8");
    case 311: return ldu("ld16");
    case 375: return ldu("ld16", "(s64)(s16)");
    case 55: return ldu("ld32");
    case 373: return ldu("ld32", "(s64)(s32)");
    case 53: return ldu("ld64");
    case 215: return st("st8", "(u8)");
    case 407: return st("st16", "(u16)");
    case 151: return st("st32", "(u32)");
    case 149: return st("st64", "");
    case 662: return "st32(" + p + ", bs((u32)" + T + "));";
    case 918: return "st16(" + p + ", bs((u16)" + T + "));";
    case 660: return "st64(" + p + ", bs(" + T + "));";
    case 247: return stu("st8", "(u8)");
    case 439: return stu("st16", "(u16)");
    case 183: return stu("st32", "(u32)");
    case 181: return stu("st64", "");
    case 597: return F("lswi(ctx, base, %u, (u32)%s, %u);", d, a ? A.c_str() : "0", b ? b : 32);
    case 725: return F("stswi(ctx, base, %u, (u32)%s, %u);", d, a ? A.c_str() : "0", b ? b : 32);
    case 535: return Fd + " = ldf32(" + p + ");";
    case 599: return Fd + " = ldf64(" + p + ");";
    case 567: return upd(Fd + " = ldf32(base + ea);");
    case 631: return upd(Fd + " = ldf64(base + ea);");
    case 663: return "stf32(" + p + ", " + Fd + ");";
    case 727: return "stf64(" + p + ", " + Fd + ");";
    case 695: return upd("stf32(base + ea, " + Fd + ");");
    case 759: return upd("stf64(base + ea, " + Fd + ");");
    case 983: return "st32(" + p + F(", (u32)ctx.f[%u].u);", d);
    case 6: return Vd + " = lvsl(" + ea + ");";
    case 38: return Vd + " = lvsr(" + ea + ");";
    case 7: case 39: case 71: case 103: case 359: return lv("lvx"); // element loads leave the other lanes undefined
    case 519: case 775: return lv("lvlx");
    case 551: case 807: return lv("lvrx");
    case 231: case 487: return sv("stvx");
    case 135: return sv("stvebx");
    case 167: return sv("stvehx");
    case 199: return sv("stvewx");
    case 647: case 903: return sv("stvlx");
    case 679: case 935: return sv("stvrx");
    }
    return {};
}

static S insn(u32 w) {
    u32 op = w >> 26, d = w >> 21 & 31, a = w >> 16 & 31, b = w >> 11 & 31, ui = w & 0xFFFF; s32 si = (int16_t)w;
    S A = R(a), T = R(d), Fd = F("ctx.f[%u].d", d);
    auto addr = [&](s32 o) { return a ? F("(u32)(%s + %d)", A.c_str(), o) : F("%uu", (u32)o); };
    S ea = addr(si), eds = addr(si & ~3), p = "base + " + ea;
    auto upd = [&](const S& x, const S& e) { return "{ u32 ea = " + e + "; " + x + " " + A + " = ea; }"; };
    auto logic = [&](const char* o, u32 v) { return A + " = " + T + F(" %s 0x%Xull;", o, v); };
    switch (op) {
    case 2: return trap(d, true, A, F("%d", si));
    case 3: return trap(d, false, A, F("%d", si));
    case 4: return vec(w);
    case 7: return T + " = " + A + F(" * (u64)(s64)%d;", si);
    case 8: return "{ u64 a = " + A + F(", b = (u64)(s64)%d; ", si) + T + " = b - a; ctx.xer_ca = b >= a; }";
    case 10: return F(d & 1 ? "cmp<u64>(ctx, %u, %s, %uull);" : "cmp<u32>(ctx, %u, (u32)%s, %uu);", d >> 2, A.c_str(), ui);
    case 11: return F(d & 1 ? "cmp<s64>(ctx, %u, (s64)%s, %d);" : "cmp<s32>(ctx, %u, (s32)%s, %d);", d >> 2, A.c_str(), si);
    case 12: case 13: return T + " = addc(ctx, " + A + F(", (u64)(s64)%d);", si) + rc0(op == 13, T);
    case 14: return T + " = " + (a ? A + " + " : S()) + F("(s64)%d;", si);
    case 15: return T + " = " + (a ? A + " + " : S()) + F("(s64)%d;", si * 65536);
    case 16: case 18: return branch(w);
    case 17: return "kz_syscall(ctx, base);";
    case 19: {
        u32 xo = w >> 1 & 1023;
        S X = F("ctx.cr[%u]", a), Y = F("ctx.cr[%u]", b), D = F("ctx.cr[%u] = ", d);
        switch (xo) {
        case 16: case 528: return branch(w);
        case 150: return "__atomic_signal_fence(__ATOMIC_SEQ_CST);";
        case 0: return F("{ u32 t; __builtin_memcpy(&t, &ctx.cr[%u], 4); __builtin_memcpy(&ctx.cr[%u], &t, 4); }", (a >> 2) * 4, (d >> 2) * 4);
        case 257: return D + X + " & " + Y + ";";
        case 449: return D + X + " | " + Y + ";";
        case 193: return a == b ? D + "0;" : D + X + " ^ " + Y + ";";
        case 225: return D + "!(" + X + " & " + Y + ");";
        case 33: return D + "!(" + X + " | " + Y + ");";
        case 289: return a == b ? D + "1;" : D + X + " == " + Y + ";";
        case 129: return D + X + " & !" + Y + ";";
        case 417: return D + X + " | !" + Y + ";";
        }
        return {};
    }
    case 20: case 21: case 23: {
        u32 mb = (w >> 6 & 31) + 32, me = (w >> 1 & 31) + 32;
        S n = op == 23 ? "(u32)" + R(b) : F("%u", b), e = "(rotl32x2(" + T + ", " + n + ") & " + mask64(mb, me) + ")";
        if (op == 20) e = "(" + A + " & ~" + mask64(mb, me) + ") | " + e;
        return A + " = " + e + ";" + rc0(w & 1, A);
    }
    case 24: return logic("|", ui);
    case 25: return logic("|", ui << 16);
    case 26: return logic("^", ui);
    case 27: return logic("^", ui << 16);
    case 28: return logic("&", ui) + rc0(true, A);
    case 29: return logic("&", ui << 16) + rc0(true, A);
    case 30: {
        u32 sh = b | (w >> 1 & 1) << 5, m = (w >> 6 & 31) | (w >> 5 & 1) << 5;
        S e, r;
        if (w >> 4 & 1) {
            r = "__builtin_rotateleft64(" + T + ", " + R(b) + " & 63)";
            u32 x = w >> 1 & 15;
            if (x == 8) e = r + " & " + mask64(m, 63); else if (x == 9) e = r + " & " + mask64(0, m); else return {};
        } else {
            r = "__builtin_rotateleft64(" + T + F(", %u)", sh);
            switch (w >> 2 & 7) {
            case 0: e = r + " & " + mask64(m, 63); break;
            case 1: e = r + " & " + mask64(0, m); break;
            case 2: e = r + " & " + mask64(m, 63 - sh); break;
            case 3: e = "(" + A + " & ~" + mask64(m, 63 - sh) + ") | (" + r + " & " + mask64(m, 63 - sh) + ")"; break;
            default: return {};
            }
        }
        return A + " = " + e + ";" + rc0(w & 1, A);
    }
    case 31: return x31(w);
    case 32: return T + " = ld32(" + p + ");";
    case 33: return upd(T + " = ld32(base + ea);", ea);
    case 34: return T + " = ld8(" + p + ");";
    case 35: return upd(T + " = ld8(base + ea);", ea);
    case 36: return "st32(" + p + ", (u32)" + T + ");";
    case 37: return upd("st32(base + ea, (u32)" + T + ");", ea);
    case 38: return "st8(" + p + ", (u8)" + T + ");";
    case 39: return upd("st8(base + ea, (u8)" + T + ");", ea);
    case 40: return T + " = ld16(" + p + ");";
    case 41: return upd(T + " = ld16(base + ea);", ea);
    case 42: return T + " = (s64)(s16)ld16(" + p + ");";
    case 43: return upd(T + " = (s64)(s16)ld16(base + ea);", ea);
    case 44: return "st16(" + p + ", (u16)" + T + ");";
    case 45: return upd("st16(base + ea, (u16)" + T + ");", ea);
    case 46: case 47: {
        S s = "{ u32 ea = " + ea + ";";
        for (u32 i = d; i < 32; i++) {
            u32 o = (i - d) * 4;
            s += op == 46 ? F(" ctx.r[%u] = ld32(base + (u32)(ea + %u));", i, o) : F(" st32(base + (u32)(ea + %u), (u32)ctx.r[%u]);", o, i);
        }
        return s + " }";
    }
    case 48: return Fd + " = ldf32(" + p + ");";
    case 49: return upd(Fd + " = ldf32(base + ea);", ea);
    case 50: return Fd + " = ldf64(" + p + ");";
    case 51: return upd(Fd + " = ldf64(base + ea);", ea);
    case 52: return "stf32(" + p + ", " + Fd + ");";
    case 53: return upd("stf32(base + ea, " + Fd + ");", ea);
    case 54: return "stf64(" + p + ", " + Fd + ");";
    case 55: return upd("stf64(base + ea, " + Fd + ");", ea);
    case 58:
        switch (w & 3) {
        case 0: return T + " = ld64(base + " + eds + ");";
        case 1: return upd(T + " = ld64(base + ea);", eds);
        case 2: return T + " = (s64)(s32)ld32(base + " + eds + ");";
        }
        return {};
    case 62:
        switch (w & 3) {
        case 0: return "st64(base + " + eds + ", " + T + ");";
        case 1: return upd("st64(base + ea, " + T + ");", eds);
        }
        return {};
    case 59: case 63: return fp(w);
    }
    return {};
}

std::string plain_text(u32 a) { cur = a; return insn(word(a)); } // not for branches

void emit(S& o, const Func& f) {
    fn = &f;
    has_setjmp = false;
    if (fn_setjmp) for (u32 a : f.code) { u32 w = word(a); has_setjmp |= (w >> 26 == 18 || w >> 26 == 16) && (w & 1) && btarget(a, w) == fn_setjmp; }
    if (hooked.count(f.start)) o += F("PPU_ORIG(orig_%08X) {\n", f.start); // sub_X is then a function of the runtime (runtime/src), which may call orig_X
    else o += F("PPU_FUNC(sub_%08X) {\n", f.start);
    if (fn_longjmp && f.start == fn_longjmp) o += "  u32 jb = (u32)ctx.r[3];\n";
    // The runtime pairs every guest context with a host stack (runtime/src/fiber.cpp). Declared here and not in a header, because only these two functions need it.
    if (fn_save && f.start == fn_save) o += "  kz_context_saved(ctx, (u32)ctx.r[3]);\n";
    if (fn_restore && f.start == fn_restore) o += F("  ctx.r[3] = kz_context_switch(ctx, base, (u32)ctx.r[3], sub_%08X);\n", f.start);
    for (u32 a : f.code) {
        cur = a;
        u32 w = word(a);
        if (f.labels.count(a)) o += F("L_%08X:\n", a);
        S s = insn(w);
        if (s.empty()) { { static std::mutex m; std::lock_guard g(m); unhandled[a] = w; } s = F("kz_unimplemented(ctx, 0x%X, 0x%08X);", a, w); }
        o += "  " + s + "\n";
    }
    if (f.falls_out()) o += "  " + (in_text(f.end) ? jump(f.end) : F("kz_bad_jump(ctx, 0x%X, 0x%X);", cur, f.end)) + "\n";
    o += "}\n\n";
}
