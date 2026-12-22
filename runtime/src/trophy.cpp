// sceNpTrophy with local progress. Definitions come from the disc's TROPHY.TRP; what is unlocked is kept as one text line per trophy
// ("<id> <Unix time>") in userdata/dev_hdd0/home/00000001/trophy/<set>.txt. Nothing is sent anywhere.
#include "trophy_store.h"
#include "services.h"
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <mutex>

// ---- TROPHY.TRP: big-endian {u32 magic DCA24D00, u32 version, u64 size, u32 entries, u32 entry size, ..}, entries from 0x40: {char name[32], u64 offset, u64 size, u32 flags}
bool TrophyStore::file(const char* name, std::vector<u8>& out) const {
    std::ifstream f(trp_, std::ios::binary);
    u8 h[64];
    if (!f.read((char*)h, sizeof h) || ld32(h) != 0xDCA24D00) return false;
    u32 n = ld32(h + 16), es = ld32(h + 20);
    if (es < 48 || es > 256) return false;
    for (u32 i = 0; i < n; ++i) {
        u8 e[256];
        if (!f.read((char*)e, es)) return false;
        if (strncmp((char*)e, name, 32)) continue;
        u64 at = ld64(e + 32), sz = ld64(e + 40);
        if (sz > 64 << 20 || at > INT64_MAX || !f.seekg((s64)at)) return false;
        out.resize(sz);
        if (f.read((char*)out.data(), sz)) return true;
        out.clear();
        return false;
    }
    return false;
}
static std::string between(const std::string& s, const std::string& a, const std::string& b) { size_t i = s.find(a); if (i == s.npos) return ""; i += a.size(); size_t e = s.find(b, i); return e == s.npos ? "" : s.substr(i, e - i); }
static std::string unescape(std::string s) { static const char* m[][2] = { {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"} }; for (auto& r : m) for (size_t i; (i = s.find(r[0])) != s.npos;) s.replace(i, strlen(r[0]), r[1]); return s; }
static std::string icon_name(int id) { char n[16]; snprintf(n, sizeof n, "TROP%03d.PNG", id); return n; }

bool TrophyStore::load(const std::filesystem::path& trp, const std::filesystem::path& progress) {
    trp_ = trp; progress_ = progress; t_.clear(); std::vector<u8> d; if (!file("TROPCONF.SFM", d)) return false;
    auto each = [](const std::string& x, auto fn) { for (size_t i = 0; (i = x.find("<trophy id=\"", i)) != x.npos;) { size_t e = x.find("<trophy id=\"", i + 1); std::string s = x.substr(i, e == x.npos ? e : e - i); fn(atoi(s.c_str() + 12), s); i = e == x.npos ? x.size() : e; } };
    each(std::string(d.begin(), d.end()), [&](int id, const std::string& s) { Trophy t; std::string g = between(s, "ttype=\"", "\""); t.grade = g.empty() ? 'B' : g[0]; t.platinum = atoi(between(s, "pid=\"", "\"").c_str()); t.hidden = between(s, "hidden=\"", "\"") == "yes"; t_[id] = t; });
    if (file("TROP.SFM", d)) each(std::string(d.begin(), d.end()), [&](int id, const std::string& s) { if (auto i = t_.find(id); i != t_.end()) { i->second.name = unescape(between(s, "<name>", "</name>")); i->second.detail = unescape(between(s, "<detail>", "</detail>")); } });
    if (read_file(progress_, d)) { std::string s(d.begin(), d.end()); for (size_t i = 0; i < s.size();) { size_t e = std::min(s.find('\n', i), s.size()); int id; long long w; if (sscanf(s.substr(i, e - i).c_str(), "%d %lld", &id, &w) == 2 && t_.count(id) && w > 0) t_[id].when = w; i = e + 1; } }
    return !t_.empty();
}
bool TrophyStore::save() const { std::string s; for (auto& [id, t] : t_) if (t.when) s += std::to_string(id) + " " + std::to_string(t.when) + "\n"; std::error_code ec; std::filesystem::create_directories(progress_.parent_path(), ec); return replace_file(progress_, s.data(), s.size()); }
std::vector<u8> TrophyStore::icon(int id) const { std::vector<u8> d; file(icon_name(id).c_str(), d); return d; }
TrophyStore::Unlock TrophyStore::unlock(int id, long long now, int& plat) {
    plat = -1; auto i = t_.find(id); if (i == t_.end()) return Unlock::unknown; Trophy& t = i->second; if (t.grade == 'P') return Unlock::is_platinum; if (t.when) return Unlock::already;
    t.when = now; auto p = t_.find(t.platinum); bool all = p != t_.end() && !p->second.when; if (all) for (auto& [k, v] : t_) if (v.platinum == p->first && !v.when) all = false;
    if (all) p->second.when = now;
    if (!save()) { t.when = 0; if (all) p->second.when = 0; return Unlock::not_saved; }
    if (all) plat = p->first; return Unlock::ok;
}

// ---- sceNpTrophy
enum : u32 { T_ALREADY_INIT = 0x80022901, T_NOT_INIT = 0x80022902, T_NOT_REGISTERED = 0x80022904, T_ARGUMENT = 0x80022906, T_UNKNOWN_CTX = 0x8002290A, T_ABORTED = 0x8002290F, T_ABORT = 0x80022910, T_UNKNOWN_HANDLE = 0x80022911,
    T_PLATINUM = 0x80022914, T_ALREADY = 0x80022915, T_NO_CONF = 0x8002291B, T_UNKNOWN_ID = 0x80022921 };
static std::mutex lock; static bool on; static u32 next_id = 1; struct Ctx { std::string set; bool ready = false; TrophyStore store; }; static std::map<u32, Ctx> ctxs; static std::map<u32, bool> handles; // handle -> aborted
static std::mutex note_lock; static std::deque<TrophyNotice> notes;
bool trophy_take_notice(TrophyNotice& o) { std::lock_guard g(note_lock); if (notes.empty()) return false; o = std::move(notes.front()); notes.pop_front(); return true; }
static void notice(const TrophyStore& s, int id) { auto& t = s.all().at(id); kz_log("trophy %d unlocked (%c): %s", id, t.grade, t.name.c_str()); TrophyNotice n{ id, t.grade, t.name, t.detail, s.icon(id) }; std::lock_guard g(note_lock); notes.push_back(std::move(n)); if (notes.size() > 16) notes.pop_front(); }

HLE(sceNpTrophyInit) { std::lock_guard g(lock); if (on) RET(T_ALREADY_INIT); on = true; RET(OK); }
HLE(sceNpTrophyTerm) { std::lock_guard g(lock); if (!on) RET(T_NOT_INIT); on = false; ctxs.clear(); handles.clear(); RET(OK); }
HLE(sceNpTrophyCreateContext) { // (context*, {char id[9], zero, u8 number}*, signature*, options). The signature authenticates the set against PSN; locally it has no use.
    std::lock_guard g(lock); if (!on) RET(T_NOT_INIT); u32 c = A32(1); if (!A32(0) || !c) RET(T_ARGUMENT);
    // The set is a single component under both the disc and progress roots.
    for (u32 i = 0; i < 9; ++i) {
        u8 ch = ld8(P(c + i));
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_')) RET(T_ARGUMENT);
    }
    char s[16]; snprintf(s, sizeof s, "%.9s_%02u", (char*)P(c), ld8(P(c + 10)));
    u32 id = next_id++; ctxs[id].set = s; st32(P(A(0)), id); RET(OK);
}
HLE(sceNpTrophyCreateHandle) { std::lock_guard g(lock); if (!on) RET(T_NOT_INIT); if (!A32(0)) RET(T_ARGUMENT); u32 id = next_id++; handles[id] = false; st32(P(A(0)), id); RET(OK); }
HLE(sceNpTrophyDestroyContext) { std::lock_guard g(lock); RET(!on ? T_NOT_INIT : ctxs.erase(A32(0)) ? u32(OK) : T_UNKNOWN_CTX); }
HLE(sceNpTrophyDestroyHandle) { std::lock_guard g(lock); RET(!on ? T_NOT_INIT : handles.erase(A32(0)) ? u32(OK) : T_UNKNOWN_HANDLE); }
HLE(sceNpTrophyAbortHandle) { std::lock_guard g(lock); auto i = handles.find(A32(0)); if (i == handles.end()) RET(T_UNKNOWN_HANDLE); i->second = true; RET(OK); } // a later call with this handle stops; calls here take milliseconds
static u32 check(u32 c, u32 h, bool ready) { if (!on) return T_NOT_INIT; auto i = ctxs.find(c); if (i == ctxs.end()) return T_UNKNOWN_CTX; auto k = handles.find(h); if (k == handles.end()) return T_UNKNOWN_HANDLE; if (k->second) return T_ABORT; return ready && !i->second.ready ? T_NOT_REGISTERED : u32(OK); }
HLE(sceNpTrophyRegisterContext) { // (context, handle, status callback(context, status, done, total, argument), argument, options)
    // The console installs the set here and reports 0 not installed / 2 installed, then 4, 5, 6, 7 while working. The set is read straight from the disc, so it is always "installed".
    u32 c = A32(0), h = A32(1), fn = A32(2), arg = A32(3); { std::lock_guard g(lock); if (u32 e = check(c, h, false)) RET(e); }
    if (fn) { GuestFrame f(ctx, 16); if ((s32)guest_fn(ctx, fn, c, 2u, 0u, 0u, arg) < 0) RET(T_ABORTED); }
    std::lock_guard g(lock); Ctx& x = ctxs[c]; if (!x.store.load(fs_disc_root() / "PS3_GAME/TROPDIR" / x.set / "TROPHY.TRP", fs_user_root() / "dev_hdd0/home/00000001/trophy" / (x.set + ".txt"))) RET(T_NO_CONF);
    x.ready = true; int n = 0; for (auto& [k, t] : x.store.all()) n += t.when != 0; kz_log("trophies %s: %zu defined, %d unlocked", x.set.c_str(), x.store.all().size(), n); RET(OK);
}
HLE(sceNpTrophyGetTrophyUnlockState) { // (context, handle, u32 flags[4], count*)
    std::lock_guard g(lock); if (u32 e = check(A32(0), A32(1), true)) RET(e); u32 o = A32(2), b[4] = {}; if (!o || !A32(3)) RET(T_ARGUMENT); auto& all = ctxs[A32(0)].store.all();
    for (auto& [id, t] : all) if (t.when && id < 128) b[id >> 5] |= 1u << (id & 31); for (int i = 0; i < 4; i++) st32(P(o + i * 4), b[i]); st32(P(A(3)), (u32)all.size()); RET(OK);
}
HLE(sceNpTrophyUnlockTrophy) { // (context, handle, trophy, platinum*)
    std::lock_guard g(lock); if (u32 e = check(A32(0), A32(1), true)) RET(e); auto& s = ctxs[A32(0)].store; int id = (s32)A32(2), plat; auto r = s.unlock(id, time(nullptr), plat);
    if (r != TrophyStore::Unlock::ok) { kz_log("trophy %d: %s", id, r == TrophyStore::Unlock::already ? "already unlocked" : r == TrophyStore::Unlock::not_saved ? "progress could not be written" : "refused"); RET(r == TrophyStore::Unlock::already ? T_ALREADY : r == TrophyStore::Unlock::unknown ? T_UNKNOWN_ID : r == TrophyStore::Unlock::is_platinum ? T_PLATINUM : 0x80022909); }
    notice(s, id); if (plat >= 0) notice(s, plat); if (A32(3)) st32(P(A(3)), (u32)plat); RET(OK);
}
