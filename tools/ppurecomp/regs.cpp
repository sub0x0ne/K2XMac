// Registers in host variables (docs/ARCHITECTURE.md, "Registers").
//
// The plain translation works on the registers in PPUContext: every instruction loads and stores there, and around each call the compiler has to
// write all of them out. But a function shares only a few with its caller: arguments, results, the stack pointer. The calling convention says that r14-r31 and
// their like come back unchanged and that the others are lost. This file finds out, for the whole program, what each function really reads, what is read of what
// it leaves behind, and proves what it restores. The emitter then keeps the registers of a function in variables (L), and exchanges with the context only
//   at the start       what the function reads before it writes it (use)
//   before a call      what the callee reads and the context does not have yet
//   after a call       what is read later of the registers that calls change
//   at a return        results somebody reads, and registers that could not be proved to be restored
// Nothing is assumed of a function that does not follow the convention: a register that is read after a call is a result, one that is not restored is exchanged.
//
// Saved registers: "std r31,off(r1)" at the start of a function is not counted as reading r31. A caller keeps its r31 in a variable of its own, so what lies in the
// context, and what the function saves and loads again, is worth nothing to anybody.
#include "emit.h"
#include "regs.h"
#include <bit>
#include <cstring>
#include <functional>

using S = std::string;
static constexpr u32 F0 = 32, V0 = 64, C0 = 96;
static B range(u32 a, u32 b) { B s; for (u32 i = a; i <= b; i++) s.add(i); return s; }
static const B VOLATILE = B::of({ 0 }) | range(3, 12) | range(F0, F0 + 13) | range(V0, V0 + 19) | range(C0, C0 + 7) | range(C0 + 20, C0 + 31) | B::of({ LR, CTR, CA });
static const B SAVED = range(14, 31) | range(F0 + 14, F0 + 31) | range(V0 + 20, V0 + 31) | range(C0 + 8, C0 + 19); // r1 is dealt with by name; r2 and r13 never leave the context
static const B ARGS = range(3, 10) | range(F0 + 1, F0 + 13) | range(V0 + 2, V0 + 13) | B::of({ 1, LR });
static const B RESULTS = B::of({ 3, 4, F0 + 1, F0 + 2, V0 + 2 });
static const B EVERYTHING = VOLATILE | SAVED | B::of({ 1 });
static bool poison_; static const bool trace_ = getenv("KZ_PPU_ODD") != nullptr;

struct Ins { u32 at, w; B use, def; enum Kind : u8 { PLAIN, CALL, ICALL, SYSCALL, RETURN, TAIL, ITAIL, GOTO, SWITCH, STOP } kind = PLAIN; u32 to = 0; bool cond = false, dies = false; B skip, may; const struct Fn* fn = nullptr; }; // skip: read only to be put away, see "Saved registers". may: an argument put away, perhaps one that was never given (functions with a variable number)
// Who needs a register: sure: some instruction reads it. maybe: it may be an argument of an indirect call, whose target and so number of arguments nobody knows. What an earlier call
// has destroyed is no argument: there a maybe ends, except for the registers of a result, while a sure read makes it a result of that call.
struct Need { B sure, maybe; B all() const { return sure | maybe; } Need operator|(const Need& o) const { return { sure | o.sure, maybe | o.maybe }; } Need operator-(const B& o) const { return { sure - o, maybe - o }; } bool operator==(const Need&) const = default; };
struct Block { u32 first, last; std::vector<u32> next; Need live_in, live_out; B dirty; };
struct Fn {
    Func f; std::vector<Ins> ins; std::vector<Block> blocks; std::map<u32, u32> index; bool taken = false, special = false, hooked = false, import = false, returns = false, dead_end = false, entry = false; // returns: some way through it ends in a return
    Need use; B mod, results, writes, must; // use: reads of what comes in; mod: kept registers that may come back changed; results: what somebody reads after it; writes: registers of the context it may change; must: written on every way to a return
    // Reads that a call can serve. What else a function reads before it writes it was never set: variables without a value, on ways that are not taken. (A part of a function that is jumped to does get
    // such registers, see tail_use.) The routines that save a context find the return address in r0.
    Need passed() const;
};
Need Fn::passed() const { if (special) return use; return { use.sure & (RESULTS | SAVED | B::of({ 1, LR })), use.all() & ARGS }; } // an argument that cannot be the result of another call was set since the last one, or never
static std::map<u32, Fn> fns; static Need ind_use; static B ind_results, ind_mod;
void regs_poison() { poison_ = true; }

static bool starts_at(const S& s, size_t i, const char* w) { return !s.compare(i, strlen(w), w); }
static bool name_char(char c) { return isalnum((u8)c) || c == '_'; }
static u32 number(const S& s, size_t i) { return (u32)strtoul(s.c_str() + i, nullptr, 10); }
// Reads and writes of one statement, taken from the text that emit.cpp has made for it.
static void effects(const S& s, u32 w, B& use, B& def) {
    if ((w & 0xFC00FFFF) == 0x60000000 && (w >> 21 & 31) == (w >> 16 & 31)) return; // nop
    if (w >> 26 == 19 && (w >> 1 & 1023) == 0) { u32 a = w >> 18 & 7, d = w >> 23 & 7; use |= range(C0 + 4 * a, C0 + 4 * a + 3); def |= range(C0 + 4 * d, C0 + 4 * d + 3); return; } // mcrf
    size_t from = 0;
    while (from < s.size()) { // one part after the other, so that what a part reads of an earlier one does not count
        size_t end = s.find(';', from); if (end == S::npos) end = s.size(); B u, d; const S p = s.substr(from, end - from); from = end + 1;
        for (size_t i = 0; i < p.size(); i++) {
            if (i && name_char(p[i - 1])) continue;
            if (starts_at(p, i, "ctx.")) {
                size_t k = i + 4; u32 r = NONE;
                if (starts_at(p, k, "r[")) r = number(p, k + 2); else if (starts_at(p, k, "f[")) r = F0 + number(p, k + 2); else if (starts_at(p, k, "v[")) r = V0 + number(p, k + 2); else if (starts_at(p, k, "cr[")) r = C0 + number(p, k + 3);
                else if (starts_at(p, k, "lr")) r = LR; else if (starts_at(p, k, "ctr")) r = CTR; else if (starts_at(p, k, "xer_ca")) r = CA; else continue;
                if (r == 2 || r == 13) continue;
                size_t e = k; while (e < p.size() && (name_char(p[e]) || p[e] == '[' || p[e] == ']' || p[e] == '.')) e++;
                if (starts_at(p, e, " = ")) d.add(r); else u.add(r);
            } else {
                auto fn_is = [&](const char* n) { return starts_at(p, i, n) && p[i + strlen(n)] == '('; }; auto field = [&](u32 f) { d |= range(C0 + 4 * f, C0 + 4 * f + 3); };
                if (starts_at(p, i, "cmp<")) field(number(p, p.find("ctx, ", i) + 5)); else if (fn_is("fcmp")) field(number(p, p.find("ctx, ", i) + 5)); else if (fn_is("rc0") || fn_is("stwcx") || fn_is("stdcx")) field(0); else if (fn_is("cr6") || fn_is("cr6_bounds")) field(6);
                else if (fn_is("addc") || fn_is("sraw") || fn_is("srad") || fn_is("xer_set")) d.add(CA); else if (fn_is("adde")) u.add(CA), d.add(CA); else if (fn_is("xer_get")) u.add(CA);
                else if (fn_is("lswi") || fn_is("stswi")) { const u32 r = w >> 21 & 31, c = w >> 11 & 31; for (u32 k = 0; k < ((c ? c : 32) + 3) / 4; k++) (fn_is("lswi") ? d : u).add((r + k) & 31); }
                else if (fn_is("cr_get")) u |= range(C0, C0 + 31); else if (fn_is("cr_set")) { const u32 m = w >> 12 & 255; for (u32 k = 0; k < 8; k++) if (m >> (7 - k) & 1) field(k); }
            }
        }
        use |= u - def; def |= d;
    }
}

static void narrow_mfcr(Fn& n);
static void read_function(Fn& n, u32 start) {
    n.special = start == fn_setjmp || start == fn_longjmp || start == fn_save || start == fn_restore; n.hooked = hooked.count(start) != 0; const Func& f = n.f;
    for (u32 a : f.code) {
        Ins i; i.at = a; const u32 w = i.w = word(a); const u32 op = w >> 26;
        if (is_branch(w)) {
            const bool lk = w & 1; const u32 bo = w >> 21 & 31, bi = w >> 16 & 31; const bool always_ = always(w); i.cond = !always_;
            if (op != 18) { if (!(bo & 4)) i.use.add(CTR), i.def.add(CTR); if (!(bo & 16)) i.use.add(C0 + bi); }
            if (op == 16 || op == 18) {
                const u32 t = btarget(a, w);
                if (lk) { if (t == a + 4) i.def.add(LR); else { i.kind = Ins::CALL; i.to = t; } }
                else if (t >= f.start && t < f.end) { i.kind = Ins::GOTO; i.to = t; } else { i.kind = in_text(t) ? Ins::TAIL : Ins::STOP; i.to = t; }
            } else if ((w >> 1 & 1023) == 16) { if (lk) { i.kind = Ins::ICALL; i.use.add(LR); } else i.kind = Ins::RETURN; }
            else { i.use.add(CTR); i.kind = lk ? Ins::ICALL : tables.count(a) ? Ins::SWITCH : Ins::ITAIL; }
        } else if (op == 17) i.kind = Ins::SYSCALL;
        else { const S s = plain_text(a); effects(s, w, i.use, i.def); if (s.empty()) i.kind = Ins::STOP; }
        n.index[a] = (u32)n.ins.size(); n.ins.push_back(i);
    }
    for (auto& i : n.ins) if ((i.w & 0xFFE007FF) == 0x7FE00008) i.dies = true; // trap
    // blocks
    std::set<u32> heads(f.labels.begin(), f.labels.end()); heads.insert(f.start);
    for (size_t k = 0; k < n.ins.size(); k++) if (const u32 w = n.ins[k].w; w >> 26 == 36 && !(w & 0xFFFF)) // a word written to address 0 is how the engine's assertions stop the program
        for (size_t q = k; q-- > 0 && n.ins[q].kind == Ins::PLAIN && !f.labels.count(n.ins[q + 1].at);) { const u32 a = w >> 16 & 31; if (n.ins[q].w == (14u << 26 | a << 21)) { n.ins[k].dies = true; if (k + 1 < n.ins.size()) heads.insert(n.ins[k + 1].at); break; } if (n.ins[q].def.has(a)) break; }
    for (size_t k = 0; k < n.ins.size(); k++) if (n.ins[k].kind != Ins::PLAIN && k + 1 < n.ins.size()) heads.insert(n.ins[k + 1].at);
    for (size_t k = 0; k + 1 < n.ins.size(); k++) if (n.ins[k].dies || n.ins[k + 1].at != n.ins[k].at + 4) heads.insert(n.ins[k + 1].at);
    std::map<u32, u32> block_at; for (u32 k = 0; k < n.ins.size(); k++) if (!k || heads.count(n.ins[k].at)) { block_at[n.ins[k].at] = (u32)n.blocks.size(); n.blocks.push_back({ k, k, {}, {}, {}, {} }); } else n.blocks.back().last = k;
    for (auto& b : n.blocks) {
        const Ins& i = n.ins[b.last]; auto to = [&](u32 a) { if (auto q = block_at.find(a); q != block_at.end()) b.next.push_back(q->second); };
        if (i.kind == Ins::GOTO) to(i.to); if (i.kind == Ins::SWITCH) for (u32 t : tables.at(i.at).targets) if (t >= f.start && t < f.end) to(t);
        const bool on = i.kind == Ins::PLAIN || i.kind == Ins::CALL || i.kind == Ins::ICALL || i.kind == Ins::SYSCALL || i.cond; if (on) to(i.at + 4);
    }
    narrow_mfcr(n);
}
// mfcr copies all 32 bits, and what follows picks out one or two: only those are read.
static void narrow_mfcr(Fn& n) {
    for (auto& b : n.blocks) for (u32 k = b.first; k <= b.last; k++) {
        Ins& i = n.ins[k]; if (i.w >> 26 != 31 || (i.w >> 1 & 1023) != 19) continue; const u32 d = i.w >> 21 & 31; B bits; bool known = false;
        if (i.w >> 20 & 1) { const u32 m = i.w >> 12 & 255; for (u32 f = 0; f < 8; f++) if (m >> (7 - f) & 1) bits |= range(C0 + 4 * f, C0 + 4 * f + 3); known = true; } // mfocrf: one field
        else for (u32 q = k + 1; q <= b.last; q++) { const Ins& j = n.ins[q]; if (j.use.has(d)) { if (j.w >> 26 != 21 || (j.w >> 21 & 31) != d) break; const u32 sh = j.w >> 11 & 31, mb = j.w >> 6 & 31, me = j.w >> 1 & 31; for (u32 t = mb;; t = (t + 1) & 31) { bits.add(C0 + ((t + sh) & 31)); if (t == me) break; } } if (j.def.has(d)) { known = true; break; } if (j.kind != Ins::PLAIN) break; }
        if (known) i.use = i.use & bits;
    }
}
static bool runs_out(const Fn& n, const Block& b) { const Ins& i = n.ins[b.last]; return i.at + 4 == n.f.end && (i.kind == Ins::PLAIN || i.kind == Ins::CALL || i.kind == Ins::ICALL || i.kind == Ins::SYSCALL || i.cond); } // into the function behind it

// What a call or a way out does to the registers, with what is known so far.
static const Fn* callee(u32 t) { auto i = fns.find(t); return i == fns.end() ? nullptr : &i->second; }
static Need after_skip(const Ins& i, const Need& l) { return (l - i.def) | Need{ i.use - i.skip - i.may, i.may }; }
static Need call_use(const Ins& i) { if (i.kind == Ins::SYSCALL) return { B::of({ 1, 11, LR }), range(3, 10) }; if (i.kind == Ins::ICALL) return ind_use | Need{ ind_mod }; return i.fn ? i.fn->passed() | Need{ i.fn->mod } : Need{}; }
static B call_mod(const Ins& i) { return i.kind == Ins::SYSCALL ? B{} : i.kind == Ins::ICALL ? ind_mod : i.fn ? i.fn->mod : B{}; }
static B call_must(const Ins& i) { return i.kind == Ins::CALL && i.fn ? i.fn->must : EVERYTHING; }
static Need tail_use(const Fn& n, u32 t) { if (!t) return ind_use | Need{ ind_mod | n.mod }; const Fn* c = callee(t); return c ? c->use | Need{ c->mod | n.mod | (n.results - c->must) } : Need{}; }
static bool comes_back(const Ins& i) { return !i.dies && (i.kind != Ins::CALL || i.cond || !i.fn || i.fn->returns); }

static Need before(const Fn& n, const Ins& i, const Need& live) { // live: after the instruction
    switch (i.kind) {
    case Ins::CALL: case Ins::ICALL: case Ins::SYSCALL: { const B lost = VOLATILE | call_mod(i), through = (live.sure & VOLATILE) - call_must(i); Need u = call_use(i) | Need{ through }; if (i.kind != Ins::SYSCALL) u.sure.del(LR), u.maybe.del(LR); return (live - lost) | u | Need{ i.use } | (i.cond ? live : Need{}); }
    case Ins::RETURN: return (i.cond ? live : Need{}) | Need{ n.results | n.mod | i.use };
    case Ins::TAIL: return (i.cond ? live : Need{}) | tail_use(n, i.to) | Need{ i.use };
    case Ins::ITAIL: return (i.cond ? live : Need{}) | tail_use(n, 0) | Need{ i.use };
    default: return after_skip(i, live);
    }
}
static B wanted(const Ins& i, const Need& live) { return (live.sure & (VOLATILE | call_mod(i))) | (live.maybe & (RESULTS | call_mod(i))); } // of what the call leaves
static Need block_out(const Fn& n, const Block& b) { Need o; if (!comes_back(n.ins[b.last])) return o; for (u32 x : b.next) o = o | n.blocks[x].live_in; if (runs_out(n, b)) o = o | tail_use(n, n.f.end);
    if (n.ins[b.last].kind == Ins::SWITCH) for (u32 t : tables.at(n.ins[b.last].at).targets) if (t < n.f.start || t >= n.f.end) o = o | tail_use(n, t); return o; }
static void liveness(Fn& n) {
    for (bool again = true; again;) { again = false;
        for (size_t k = n.blocks.size(); k--;) { Block& b = n.blocks[k]; b.live_out = block_out(n, b); Need l = b.live_out; for (u32 q = b.last + 1; q-- > b.first;) l = before(n, n.ins[q], l); if (!(l == b.live_in)) b.live_in = l, again = true; } }
}

// ---- which registers come back as they were
struct Val { u32 kind = 0; s32 off = 0; bool operator==(const Val&) const = default; }; // kind 0: anything; 1 + r: what register r held at the start, plus off (only r1 has an offset)
struct State { Val r[NREGS]; std::map<s32, Val> slot; bool set = false; };
static Val get(const State& s, u32 r) { return r < NREGS ? s.r[r] : Val{}; }
static void forget(State& s, const B& what) { for (u32 k = 0; k < 3; k++) for (u64 m = what.w[k]; m; m &= m - 1) s.r[64 * k + std::countr_zero(m)] = {}; }
static bool merge(State& to, const State& from) {
    if (!to.set) { to = from; to.set = true; return true; } bool ch = false;
    // One way has made room for an array and the other has not: either way the word at the stack pointer is the old one.
    auto chain = [](const State& s) { const Val v = get(s, 1); if (v.kind != 2) return v; auto q = s.slot.find(v.off); return q != s.slot.end() && q->second.kind == 2 ? Val{ 3000, q->second.off } : Val{}; };
    if (const Val x = get(to, 1), y = get(from, 1); !(x == y) && (x.kind == 3000 || y.kind == 3000) && chain(to) == chain(from) && chain(to).kind) { if (!(x == chain(to))) to.r[1] = chain(to), ch = true; State f = from; f.r[1] = chain(from); return merge(to, f) || ch; }
    for (u32 r = 0; r < NREGS; r++) if (to.r[r].kind && !(from.r[r] == to.r[r])) to.r[r] = {}, ch = true;
    for (auto i = to.slot.begin(); i != to.slot.end();) { auto q = from.slot.find(i->first); if (q == from.slot.end() || !(q->second == i->second)) i = to.slot.erase(i), ch = true; else ++i; }
    return ch;
}
static void step(State& s, const Ins& i) {
    const u32 w = i.w, op = w >> 26, d = w >> 21 & 31, a = w >> 16 & 31, b = w >> 11 & 31, xo = w >> 1 & 1023; const s32 si = (int16_t)w; const bool calls = i.kind == Ins::CALL || i.kind == Ins::ICALL || i.kind == Ins::SYSCALL;
    if (calls) { forget(s, VOLATILE | call_mod(i)); return; }
    auto set = [&](u32 r, Val v) { s.r[r] = v.kind ? v : Val{}; }; auto sp = [&](u32 r) { Val v = r ? get(s, r) : Val{}; return v.kind == 2 ? v : Val{}; }; // kind 2 = 1 + r1
    auto kill = [&](s32 o, s32 n) { for (auto q = s.slot.begin(); q != s.slot.end();) if (q->first < o + n && o < q->first + (q->second.kind > V0 && q->second.kind <= V0 + 32 ? 16 : 8)) q = s.slot.erase(q); else ++q; };
    auto store = [&](Val base, s32 o, Val v, s32 n) { if (base.kind != 2) return; kill(base.off + o, n); if (v.kind) s.slot[base.off + o] = v; }; auto load = [&](Val base, s32 o) { if (base.kind != 2) return Val{}; auto q = s.slot.find(base.off + o); return q == s.slot.end() ? Val{} : q->second; };
    if (op == 62 && (w & 3) < 2) { const s32 o = si & ~3; const Val bs = sp(a); store(bs, o, get(s, d), 8); if (w & 1) set(a, bs.kind ? Val{ 2, bs.off + o } : Val{}); return; }          // std, stdu
    if (op == 58 && (w & 3) == 0 && a && !si && get(s, a).kind == 3000) { set(d, Val{ 2, get(s, a).off }); return; }
    if (op == 58 && (w & 3) == 0) { set(d, load(sp(a), si & ~3)); return; }                                                                                                                    // ld
    if (op == 54) { store(sp(a), si, get(s, F0 + d), 8); return; } if (op == 50) { set(F0 + d, load(sp(a), si)); return; }                                                                      // stfd, lfd
    if (op == 36) { store(sp(a), si, get(s, d), 4); return; } if (op == 32) { set(d, load(sp(a), si)); return; }                                                                                // stw, lwz (the saved condition register)
    if (op == 15 && !a) { set(d, Val{ 1000, si * 65536 }); return; } if (op == 24 && (w & 0xFFFF)) { const Val v = get(s, d); set(a, v.kind == 1000 ? Val{ 1000, v.off | (s32)(w & 0xFFFF) } : Val{}); return; } // lis; ori
    if (op == 14 || op == 12) { if (!a && op == 14) { set(d, Val{ 1000, si }); return; } const Val v = get(s, a); set(d, v.kind == 2 || v.kind == 1000 ? Val{ v.kind, v.off + si } : Val{}); return; }                    // addi, li, addic
    if (op == 31 && xo == 444 && d == b && !(w & 1)) { set(a, get(s, d)); return; } if (op == 24 && !(w & 0xFFFF)) { set(a, get(s, d)); return; }                                                // mr; ori x,y,0
    if (op == 31 && (xo == 266 || xo == 10) && !(w & 1)) { Val x = get(s, a), y = get(s, b); set(d, x.kind == 2 && y.kind == 1000 ? Val{ 2, x.off + y.off } : y.kind == 2 && x.kind == 1000 ? Val{ 2, x.off + y.off } : Val{}); return; } // add
    if (op == 31 && (xo == 231 || xo == 487 || xo == 103 || xo == 359)) { Val x = a ? get(s, a) : Val{ 1000, 0 }, y = get(s, b); Val bs = x.kind == 2 && y.kind == 1000 ? Val{ 2, x.off + y.off } : y.kind == 2 && x.kind == 1000 ? Val{ 2, x.off + y.off } : Val{}; // stvx, lvx
        if (xo == 231 || xo == 487) store(bs, 0, get(s, V0 + d), 16); else set(V0 + d, load(bs, 0)); return; }
    if (op == 31 && xo == 181) { const Val x = get(s, a), y = get(s, b); const Val bs = x.kind == 2 && y.kind == 1000 ? Val{ 2, x.off + y.off } : Val{}; store(bs, 0, get(s, d), 8); // stdux: a large frame
        const Val v = get(s, d); set(a, bs.kind ? bs : a == 1 && v.kind == 2 ? Val{ 3000, v.off } : Val{}); return; } // ... or room for an array, by an amount known only when it runs: the word at the new stack pointer is the old one
    if (op == 31 && xo == 19) { bool all = true; for (u32 c = C0 + 8; c < C0 + 20; c++) all &= get(s, c).kind == 1 + c; set(d, all ? Val{ 2000, 0 } : Val{}); return; }                           // mfcr: holds the kept fields as they were
    if (op == 31 && xo == 144) { const Val v = get(s, d); for (u32 c = 0; c < 32; c++) if (w >> 12 & 1u << (7 - c / 4)) set(C0 + c, v.kind == 2000 && c >= 8 && c < 20 ? Val{ 1 + C0 + c, 0 } : Val{}); return; } // mtcrf
    // any other store to the stack that is written with a constant offset
    static const std::map<u32, s32> st = { { 37, 4 }, { 38, 1 }, { 39, 1 }, { 44, 2 }, { 45, 2 }, { 52, 4 }, { 53, 4 }, { 55, 8 } }; if (auto q = st.find(op); q != st.end()) { const Val bs = sp(a); if (bs.kind) kill(bs.off + si, q->second); }
    if (op == 47) { const Val bs = sp(a); if (bs.kind) kill(bs.off + si, 4 * (32 - d)); }
    forget(s, i.def);
}
// Marks the saves of registers that still hold what they held at the start, and works out mod and must.
static bool can_return(const Fn& n) {
    std::vector<bool> seen(n.blocks.size()); std::vector<u32> work{ 0 }; seen[0] = true;
    while (!work.empty()) { const Block& b = n.blocks[work.back()]; work.pop_back(); const Ins& i = n.ins[b.last]; bool on = comes_back(i); if (i.kind == Ins::RETURN || i.kind == Ins::ITAIL || (i.kind == Ins::TAIL && i.fn && i.fn->returns)) return true;
        if (i.kind == Ins::SWITCH) for (u32 t : tables.at(i.at).targets) if ((t < n.f.start || t >= n.f.end) && callee(t) && callee(t)->returns) return true; if (!on) continue; if (runs_out(n, b) && callee(n.f.end) && callee(n.f.end)->returns) return true; for (u32 x : b.next) if (!seen[x]) seen[x] = true, work.push_back(x); }
    return false;
}
static B restored(Fn& n, bool mark) {
    std::vector<State> in(n.blocks.size()); State s0; s0.set = true; for (u32 r = 0; r < NREGS; r++) if (SAVED.has(r) || ARGS.has(r) || (r >= C0 && r < C0 + 32)) s0.r[r] = { 1 + r, 0 }; in[0] = s0; std::vector<u32> work{ 0 }; B mod;
    auto leave = [&](const State& s) { for (u32 r = 0; r < NREGS; r++) if ((SAVED.has(r) || r == 1) && !(get(s, r) == Val{ 1 + r, 0 })) mod.add(r); };
    std::vector<bool> seen(n.blocks.size());
    while (!work.empty()) { const u32 k = work.back(); work.pop_back(); const Block& b = n.blocks[k]; State s = in[k]; for (u32 q = b.first; q <= b.last; q++) step(s, n.ins[q]); if (comes_back(n.ins[b.last])) for (u32 x : b.next) if (merge(in[x], s)) work.push_back(x); }
    for (u32 k = 0; k < n.blocks.size(); k++) { const Block& b = n.blocks[k]; if (!in[k].set) continue; State s = in[k];
        for (u32 q = b.first; q <= b.last; q++) { Ins& i = n.ins[q];
            if (mark) { const u32 op = i.w >> 26, d = i.w >> 21 & 31, a = i.w >> 16 & 31; u32 r = NONE; const Val bs = a ? get(s, a) : Val{}, bt = get(s, i.w >> 11 & 31);
                if (op == 62 && !(i.w & 3) && bs.kind == 2) r = d; else if (op == 54 && bs.kind == 2) r = F0 + d; else if (op == 31 && ((i.w >> 1 & 1023) == 231 || (i.w >> 1 & 1023) == 487) && (bs.kind == 2 || bt.kind == 2)) r = V0 + d;
                if (r != NONE && SAVED.has(r) && get(s, r) == Val{ 1 + r, 0 }) i.skip.add(r);
                if (r != NONE && r != 1 && ARGS.has(r) && get(s, r) == Val{ 1 + r, 0 } && !(op == 62 && a == d)) i.may.add(r);
                if (op == 31 && (i.w >> 1 & 1023) == 19 && !(i.w >> 11 & 1023)) for (u32 c = C0; c < C0 + 32; c++) if (get(s, c) == Val{ 1 + c, 0 }) i.skip.add(c); }
            step(s, i);
            auto out = [&](u32 t) { if (!t) { leave(s); mod |= ind_mod; return; } const Fn* c = callee(t); if (c) { leave(s); mod |= c->mod; } }; // a part of a function that others jump into restores nothing: its registers are exchanged
            if (i.kind == Ins::RETURN) leave(s); else if (i.kind == Ins::TAIL) out(i.to); else if (i.kind == Ins::ITAIL) out(0);
            else if (i.kind == Ins::SWITCH) for (u32 t : tables.at(i.at).targets) if (t < n.f.start || t >= n.f.end) out(t);
        }
        if (runs_out(n, b) && comes_back(n.ins[b.last])) { leave(s); if (const Fn* c = callee(n.f.end)) mod |= c->mod; }
    }
    return mod;
}
static B written(const Fn& n) { // on every way out
    std::vector<B> in(n.blocks.size(), EVERYTHING); in[0] = {}; B all = EVERYTHING; std::vector<u32> work; for (u32 k = 0; k < n.blocks.size(); k++) work.push_back((u32)n.blocks.size() - 1 - k); std::vector<bool> seen(n.blocks.size()); seen[0] = true;
    auto run = [&](u32 k, bool last) { const Block& b = n.blocks[k]; B m = in[k]; for (u32 q = b.first; q <= b.last; q++) { const Ins& i = n.ins[q];
            if (last) { if (i.kind == Ins::RETURN) all = all & m; else if (i.kind == Ins::TAIL) all = all & (m | (callee(i.to) ? callee(i.to)->must : B{})); else if (i.kind == Ins::ITAIL) all = all & (m | VOLATILE); else if (i.kind == Ins::SWITCH) for (u32 t : tables.at(i.at).targets) if (t < n.f.start || t >= n.f.end) all = all & (m | (callee(t) ? callee(t)->must : B{})); }
            if (!i.cond) { if (i.kind == Ins::CALL) m |= call_must(i) & VOLATILE; else if (i.kind == Ins::ICALL || i.kind == Ins::SYSCALL) m |= VOLATILE; } if (i.kind == Ins::PLAIN) m |= i.def; }
        if (last && runs_out(n, b)) all = all & (m | (callee(n.f.end) ? callee(n.f.end)->must : B{})); return m; };
    while (!work.empty()) { const u32 k = work.back(); work.pop_back(); if (!seen[k]) continue; const B m = run(k, false); for (u32 x : n.blocks[k].next) { const B y = seen[x] ? in[x] & m : m; if (!seen[x] || y != in[x]) { in[x] = y; seen[x] = true; work.push_back(x); } } }
    for (u32 k = 0; k < n.blocks.size(); k++) if (seen[k]) run(k, true);
    return all;
}

void regs_add(u32 start, const Func& f, bool taken) { Fn& n = fns[start]; n.f = f; n.taken = taken; }
void regs_import(u32 stub, bool returns) { Fn& n = fns[stub]; n.import = true; n.taken = true; n.dead_end = !returns; }
void regs_entry(u32 fn) { fns[fn].entry = true; }
void regs_also_reads(u32 fn, u32 reg) { fns[fn].use.sure.add(reg); }

// What looks at one function at a time runs on all threads: it reads what is known of the others and writes to its own function only.
// Where an answer depends on the others', the answers of a round are put in place after it, so the result does not depend on the number of threads.
void regs_solve() {
    std::vector<std::pair<u32, Fn*>> all_fns; for (auto& [a, n] : fns) all_fns.push_back({ a, &n }); constexpr size_t GRAIN = 64;
    each(all_fns.size(), GRAIN, [&](size_t k) { if (!all_fns[k].second->import) read_function(*all_fns[k].second, all_fns[k].first); });
    for (auto& [a, n] : fns) {
        const Need may{ B::of({ 1, LR }), ARGS }; // the runtime's functions: how many arguments they look at is not known here
        if (n.import) { n.use = may; n.writes = EVERYTHING; n.must = EVERYTHING; } else if (n.special) { n.use.sure = B::of({ 0, 1, 3, 4, LR }); n.writes = EVERYTHING; n.must = EVERYTHING; } // seen from outside they keep the convention too
        else if (n.hooked) { n.use = n.use | may; n.writes = EVERYTHING; n.must = EVERYTHING; } else n.must = EVERYTHING;
        if (n.taken || n.hooked) n.results |= RESULTS;
    }
    for (auto& [a, n] : fns) for (auto& i : n.ins) if (i.kind == Ins::CALL || i.kind == Ins::TAIL) { i.fn = callee(i.to); if (!i.fn && in_text(i.to)) { fprintf(stderr, "%08X calls %08X, which is no function\n", i.at, i.to); exit(1); } }
    for (auto& [a, n] : fns) n.returns = (n.import && !n.dead_end) || n.special || n.hooked; for (bool again = true; again;) { again = false; for (auto& [a, n] : fns) if (!n.returns && !n.import && can_return(n)) n.returns = again = true; }
    if (getenv("KZ_PPU_ODD")) for (auto& [a, n] : fns) if (!n.import && !n.special) { const B m = restored(n, false); if ((m & (SAVED | B::of({ 1 }))).any()) printf("  %08X-%08X%s: %s\n", a, *n.f.code.rbegin(), n.taken ? " (address taken)" : "", names(m).c_str()); }
    // 1. Registers that come back as they were. Starts from "all of them" and takes back what cannot be shown, until nothing changes.
    std::vector<B> found(all_fns.size());
    for (bool again = true; again;) { again = false;
        each(all_fns.size(), GRAIN, [&](size_t k) { Fn& n = *all_fns[k].second; if (!n.import && !n.special && !n.entry) found[k] = restored(n, false); });
        for (size_t k = 0; k < all_fns.size(); k++) { Fn& n = *all_fns[k].second; if (!n.import && !n.special && !n.entry && found[k] != n.mod) { n.mod = found[k]; again = true; if (n.taken) ind_mod |= n.mod; } } }
    each(all_fns.size(), GRAIN, [&](size_t k) { Fn& n = *all_fns[k].second; if (!n.import && !n.special) restored(n, true); });
    for (bool again = true; again;) { again = false; for (auto& [a, n] : fns) if (!n.import && !n.special && !n.hooked) { const B m = written(n); if (m != n.must) { n.must = m; again = true; } } }
    // 2. What is read of what comes in, and after it returns. Both only grow.
    std::set<S> odd_results;
    for (int round = 0; ; round++) {
        bool again = false;
        for (auto& [a, n] : fns) if (!n.import) {
            liveness(n); const Need u = n.blocks[0].live_in;
            { const Need v = n.use | (n.special ? Need{ u.sure - SAVED - range(C0, C0 + 31) } : u); if (!(v == n.use)) { if (const B more = v.sure - n.use.sure - ARGS - ind_use.sure; trace_ && n.taken && more.any()) printf("  reads %08X: %s\n", a, names(more).c_str()); n.use = v; again = true; } }
            if (n.taken) { Need v = ind_use | Need{ B::of({ 1, LR }), n.use.all() & ARGS }; // whatever else is read was never set: C has no other way to pass anything to a function behind a pointer
                if (!(v == ind_use)) { ind_use = v; again = true; } const B q = n.results | ind_results; if (q != n.results) { n.results = q; again = true; } }
            auto wants = [&](u32 t, B r) { auto c = fns.find(t); if (c != fns.end() && (c->second.results | r) != c->second.results) { c->second.results |= r; again = true; } };
            for (auto& b : n.blocks) { Need l = b.live_out; for (u32 q = b.last + 1; q-- > b.first;) { const Ins& i = n.ins[q]; const B after = comes_back(i) ? wanted(i, l) : B{};
                    if (i.kind == Ins::CALL) { if (trace_ && (after - RESULTS - call_mod(i)).any()) odd_results.insert(F("  result of %08X at %08X: %s\n", i.to, i.at, names(after - RESULTS).c_str())); wants(i.to, after); } else if (i.kind == Ins::ICALL) { if (const B got = after & RESULTS; (ind_results | got) != ind_results) {  ind_results |= got; again = true; } } else if (i.kind == Ins::TAIL) wants(i.to, n.results); else if (i.kind == Ins::ITAIL) { if ((ind_results | (n.results & RESULTS)) != ind_results) { ind_results |= n.results & RESULTS; again = true; } }
                    else if (i.kind == Ins::SWITCH) for (u32 t : tables.at(i.at).targets) if (t < n.f.start || t >= n.f.end) wants(t, n.results);
                    l = before(n, i, l); }
                if (runs_out(n, b)) wants(n.f.end, n.results); }
        }
        if (!again) break;
    }
    for (auto& l : odd_results) printf("%s", l.c_str());
    // 3. Registers of the context that may be written: a variable that was equal to its register before a call may not be afterwards.
    for (bool again = true; again;) { again = false; for (auto& [a, n] : fns) if (!n.import && !n.special && !n.hooked) { B w = n.results | n.mod; for (auto& i : n.ins) { if (i.kind == Ins::CALL) { if (const Fn* c = callee(i.to)) w |= c->use.all() | c->mod | c->writes; w.add(LR); } else if (i.kind == Ins::ICALL || i.kind == Ins::ITAIL || i.kind == Ins::SYSCALL) w = EVERYTHING; else if (i.kind == Ins::TAIL || i.kind == Ins::SWITCH) w |= tail_use(n, i.to).all() | (i.kind == Ins::SWITCH ? EVERYTHING : callee(i.to) ? callee(i.to)->writes : B{}); }
            if (n.f.falls_out()) if (const Fn* c = callee(n.f.end)) w |= c->use.all() | c->mod | c->writes; if (w != n.writes) { n.writes = w; again = true; } } }
    size_t odd = 0, all = 0, saves = 0; B any; for (auto& [a, n] : fns) if (!n.import && !n.special) { all++; if ((n.mod & SAVED).any()) odd++, any |= n.mod; for (auto& i : n.ins) saves += i.skip.any(); }
    printf("registers: %zu functions, %zu do not restore all they should, %zu saves need no value; indirect calls read %s, give back %s, do not restore %s\n", all, odd, saves, names(ind_use.all()).c_str(), names(ind_results).c_str(), names(ind_mod).c_str());
}
S names(B s) { S o; static const char* k[] = { "r", "f", "v", "cr" }; for (u32 r = 0; r < NREGS; r++) if (s.has(r)) { u32 e = r; while (r < 128 && e + 1 < (r / 32 + 1) * 32 && s.has(e + 1)) e++; o += (o.empty() ? "" : " ") + (r < 128 ? k[r / 32] + std::to_string(r % 32) + (e > r ? "-" + std::to_string(e % 32) : "") : r == LR ? "lr" : r == CTR ? "ctr" : "ca"); r = e; } return o.empty() ? "nothing" : o; }

// ---- emission
static S slot(const char* where, u32 r) { if (r < 32) return F("%s.r[%u]", where, r); if (r < 64) return F("%s.f[%u].d", where, r - 32); if (r < 96) return F("%s.v[%u].i", where, r - 64); if (r < 128) return F("%s.cr[%u]", where, r - 96); return S(where) + (r == LR ? ".lr" : r == CTR ? ".ctr" : ".xer_ca"); }
static S move(const char* to, const char* from, B s) { S o; for (u32 r = 0; r < NREGS; r++) if (s.has(r)) o += slot(to, r) + " = " + slot(from, r) + "; "; return o; }
static S junk(const char* where, B s) { S o; if (poison_) for (u32 r = 0; r < NREGS; r++) if (s.has(r)) o += slot(where, r) + (r < 32 || r == LR || r == CTR ? F(" = 0xDEAD%04XDEAD%04Xull; ", r, r) : r < 64 ? S(" = -7.77e77; ") : r < 96 ? S(" = _mm_set1_epi32(0x7EADBEEF); ") : S(" = 1; ")); return o; }
// the statement in terms of the variables
static S local(S s) {
    auto all = [&](const char* a, const char* b) { for (size_t i = 0; (i = s.find(a, i)) != S::npos; i += strlen(b)) if (!i || !name_char(s[i - 1])) s.replace(i, strlen(a), b); };
    all("ctx.r[2]", "CTX.r[2]"); all("ctx.r[13]", "CTX.r[13]"); all("ctx.r[", "L.r["); all("ctx.f[", "L.f["); all("ctx.v[", "L.v["); all("ctx.cr[", "L.cr["); all("ctx.lr", "L.lr"); all("ctx.ctr", "L.ctr"); all("ctx.xer_ca", "L.xer_ca"); all("CTX.", "ctx.");
    for (const char* h : { "lswi", "stswi", "rc0", "fcmp", "cr6", "cr6_bounds", "addc", "adde", "sraw", "srad", "cr_get", "cr_set", "xer_get", "xer_set" }) all((S(h) + "(ctx").c_str(), (S(h) + "(L").c_str());
    for (const char* t : { "cmp<s32>", "cmp<u32>", "cmp<s64>", "cmp<u64>" }) all((S(t) + "(ctx").c_str(), (S(t) + "(L").c_str());
    all("stwcx(ctx,", "stwcx_l(ctx, L,"); all("stdcx(ctx,", "stdcx_l(ctx, L,"); return s;
}

bool regs_emit(S& o, const Func& f) {
    Fn& n = fns.at(f.start); if (n.special) return false; liveness(n); bool has_setjmp = false; for (auto& i : n.ins) has_setjmp |= fn_setjmp && i.kind == Ins::CALL && i.to == fn_setjmp;
    o += F(n.hooked ? "PPU_ORIG(orig_%08X) {\n" : "PPU_FUNC(sub_%08X) {\n", f.start); // sub_X is then a function of the runtime (runtime/src), which may call orig_X
    // where the variables may be newer than the context
    auto flow = [&](const Ins& i, B d, const Need& after) { // d: before. after: live after it
        switch (i.kind) {
        case Ins::CALL: case Ins::ICALL: case Ins::SYSCALL: { const B u = call_use(i).all() | ((after.sure & VOLATILE) - call_must(i)); B wr = i.kind == Ins::CALL && i.fn ? i.fn->writes : EVERYTHING; if (!(i.fn && i.fn->special)) wr.del(1); B x = ((d - u) | wr) - (VOLATILE | call_mod(i)); return i.cond ? x | d : x; }
        default: return d | i.def; } };
    for (auto& b : n.blocks) b.dirty = {};
    for (bool again = true; again;) { again = false; for (auto& b : n.blocks) { std::vector<Need> after(b.last - b.first + 1); Need l = b.live_out; for (u32 q = b.last + 1; q-- > b.first;) { after[q - b.first] = l; const Ins& i = n.ins[q]; l = before(n, i, l); } B d = b.dirty; for (u32 q = b.first; q <= b.last; q++) d = flow(n.ins[q], d, after[q - b.first]); for (u32 x : b.next) if ((n.blocks[x].dirty | d) != n.blocks[x].dirty) n.blocks[x].dirty |= d, again = true; } }
    const B in = n.blocks[0].live_in.all();
    o += "  PPUContext L; L.xer_so = 0; L.xer_ov = 0; " + S("__builtin_memset(L.cr, 0, 32); ") + junk("L", (EVERYTHING - in) - range(C0, C0 + 31)) + move("L", "ctx", in) + "\n";
    for (auto& b : n.blocks) {
        std::vector<Need> after(b.last - b.first + 1); Need l = b.live_out; for (u32 q = b.last + 1; q-- > b.first;) { after[q - b.first] = l; const Ins& i = n.ins[q]; l = before(n, i, l); }
        B d = b.dirty;
        for (u32 q = b.first; q <= b.last; q++) {
            const Ins& i = n.ins[q]; const u32 a = i.at; const Need live = after[q - b.first]; if (f.labels.count(a)) o += F("L_%08X:;\n", a);
            auto leave = [&](B what) { return move("ctx", "L", d & what) + junk("ctx", (VOLATILE | SAVED) - what - B::of({ LR })); };
            S pre, act, c; const u32 w = i.w, op = w >> 26, bo = w >> 21 & 31, bi = w >> 16 & 31;
            if (is_branch(w) && op != 18) { if (!(bo & 4)) { pre += "--L.ctr; "; c = bo & 2 ? "L.ctr == 0" : "L.ctr != 0"; } if (!(bo & 16)) { if (!c.empty()) c += " && "; c += F(bo & 8 ? "L.cr[%u]" : "!L.cr[%u]", bi); } }
            auto tail = [&](u32 t) { if (t >= f.start && t < f.end) return F("goto L_%08X;", t); if (!in_text(t)) return F("kz_bad_jump(ctx, 0x%X, 0x%X);", a, t); return leave(tail_use(n, t).all()) + F(has_setjmp ? "sub_%08X(ctx, base); return;" : "[[clang::musttail]] return sub_%08X(ctx, base);", t); };
            // setjmp comes back again later, with the registers it has saved from the context
            auto call = [&](const S& what) { const bool twice = i.kind == Ins::CALL && i.to == fn_setjmp; const B u = call_use(i).all() | ((live.sure & VOLATILE) - call_must(i)) | (twice ? live.all() : B{}); B send = d & u; if (i.kind != Ins::SYSCALL) send.del(LR); const B back = comes_back(i) ? wanted(i, live) | (twice ? live.all() : B{}) : B{}; return move("ctx", "L", send) + junk("ctx", (VOLATILE | SAVED) - u - B::of({ LR })) + (i.kind == Ins::SYSCALL ? S() : F("ctx.lr = 0x%X; ", a + 4)) + what + " " + junk("L", (VOLATILE - back) - range(C0, C0 + 31)) + move("L", "ctx", back); };
            switch (i.kind) {
            case Ins::PLAIN: o += "  " + (is_branch(w) ? F("L.lr = 0x%X;", a + 4) : local(plain_text(a))) + "\n"; break;
            case Ins::STOP: o += "  " + (is_branch(w) ? S() : local(plain_text(a))) + (is_branch(w) ? F("kz_bad_jump(ctx, 0x%X, 0x%X);", a, i.to) : F(" kz_unimplemented(ctx, 0x%X, 0x%08X);", a, w)) + "\n"; break;
            case Ins::SYSCALL: o += "  { " + call("kz_syscall(ctx, base);") + "}\n"; break;
            case Ins::GOTO: act = tail(i.to); break;
            case Ins::CALL:
                if (!in_text(i.to)) act = F("kz_bad_call(ctx, 0x%X, 0x%X);", a, i.to);
                else if (i.to == fn_setjmp) act = call(F("void* jb = kz_jump_slot(ctx, (u32)ctx.r[3]); sub_%08X(ctx, base); _setjmp(*(jmp_buf*)jb);", i.to));
                else if (i.to == fn_restore) { act = call(F("sub_%08X(ctx, base);", i.to)) + "return;"; } // comes back when somebody restores the context that this function has saved, with the registers of its caller
                else act = call(F("sub_%08X(ctx, base);", i.to));
                break;
            case Ins::ICALL: act = call(F((w >> 1 & 1023) == 16 ? "KZ_CALL_INDIRECT(0x%X, L.lr);" : "KZ_CALL_INDIRECT(0x%X, L.ctr);", a)); break;
            case Ins::RETURN: act = leave(n.results | n.mod | B::of({ 1 })) + "return;"; break; // the stack pointer is always put back: the runtime calls functions one after the other on the same context, and a caller need not write it again
            case Ins::TAIL: act = tail(i.to); break;
            case Ins::ITAIL: act = leave(tail_use(n, 0).all()) + F("KZ_TAIL_INDIRECT(0x%X, L.ctr);", a); break;
            case Ins::SWITCH: { std::set<u32> seen; act = "switch ((u32)L.ctr) { "; for (u32 t : tables.at(a).targets) if (seen.insert(t).second) act += F("case 0x%X: { ", t) + tail(t) + " } "; act += F("default: kz_bad_jump(ctx, 0x%X, (u32)L.ctr); }", a); break; }
            }
            if (!act.empty()) o += "  { " + pre + (c.empty() ? act : "if (" + c + ") { " + act + " }") + " }\n";
            d = flow(i, d, live);
        }
        if (runs_out(n, b)) o += "  { " + (in_text(f.end) ? move("ctx", "L", d & tail_use(n, f.end).all()) + F(has_setjmp ? "sub_%08X(ctx, base); return;" : "[[clang::musttail]] return sub_%08X(ctx, base);", f.end) : F("kz_bad_jump(ctx, 0x%X, 0x%X);", f.end - 4, f.end)) + " }\n";
    }
    o += "}\n\n"; return true;
}
