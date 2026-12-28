// Enemy spawners whose place is gone (ported from upstream K2XPC 1.1.2).
// The campaign's scripts keep a list of spawners (gAIEmitters): each puts out another enemy as soon as one of its own is dead and its timer has run out. The place is a marker with a name, and markers
// belong to a part of the level. If such a part is unloaded while one of its spawners is still on, its enemies go with it, the spawner wants to replace them, the engine does not find the marker and stops the game on purpose.
// Tharsis Refinery gets there: whoever is seen on the cart ride and comes past the same place again has the script make the two spawners of the stairs a second time (S04_Processing, state 76036). It knows only the newer pair and switches
// that off; the older pair stays on, is saved with every checkpoint, and stops the game when the refinery is unloaded behind the player.
// A spawner like that waits here: its timer (B86380, HasElapsed) says "not yet" for as long as the marker is not there. Nothing in the script or in a save is changed, and with the marker loaded the engine answers for itself.
#include "runtime.h"
#include "services.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
constexpr u32 ELAPSED = 0xB86380, SCRIPT_CALL = 0x5595D8, RESOURCES = 0xF2A930; // SCRIPT_CALL: through it the script calls anything of an object of the engine
constexpr u32 GETFIELD = 0x3FD6F0, RAWGETI = 0x3FD780, OBJLEN = 0x3FCF10, TOOBJECT = 0x3F1928, GLOBALS = (u32)-10002; // Lua 5.1; numbers are floats
enum : u32 { BOOLEAN = 1, NUMBER = 3, STRING = 4, TABLE = 5 };
PPUFunc *elapsed_orig, *script_orig;
bool has_code(u32 f) { return kz_func_table && f >= kz_text_begin && f < kz_text_end && !(f & 3) && kz_func_table[(f - kz_text_begin) / 4] != nullptr; }
PPUFunc*& code(u32 f) { return kz_func_table[(f - kz_text_begin) / 4]; }
thread_local u32 script; // the script that is calling the engine right now

u32 word(const char* s) {
    static u32 at = svc_alloc(256, 16), used = 0;
    static struct { const char* s; u32 at; } had[16];
    static int n = 0;
    for (int i = 0; i < n; i++) if (!strcmp(had[i].s, s)) return had[i].at; // only the script's thread comes here
    const u32 a = at + used, size = (u32)strlen(s) + 1;
    if (n == 16 || used + size > 256) return at;
    memcpy(P(a), s, size); used += size; had[n++] = { s, a }; return a;
}

struct Stack { // the script's own stack; what is put on it goes again
    PPUContext& ctx; u8* base; const u32 L, top; GuestFrame frame;
    Stack(PPUContext& c, u8* b, u32 l) : ctx(c), base(b), L(l), top(ld32(P(l + 8))), frame(c, 32) {}
    ~Stack() { st32(P(L + 8), top); }
    u32 call(u32 f, u64 a = 0, u64 b = 0, u64 c = 0) { ctx.r[3] = a; ctx.r[4] = b; ctx.r[5] = c; code(f)(ctx, base); return (u32)ctx.r[3]; }
    u32 last(int k = 0) { return ld32(P(L + 8)) - 8 * (k + 1); }                               // {value, type}
    u32 type() { return ld32(P(last() + 4)); }
    u32 value() { return ld32(P(last())); }
    float number() { return type() == NUMBER ? (float)ldf32(P(last())) : 0.0f; }
    bool yes() { return type() > BOOLEAN || (type() == BOOLEAN && value()); }
    void drop(int n = 1) { st32(P(L + 8), ld32(P(L + 8)) - 8 * n); }
    bool field(u32 of, const char* name) { call(GETFIELD, L, (u64)(s64)(s32)of, word(name)); return true; } // on top
    void item(int i) { call(RAWGETI, L, (u64)(s64)-1, (u64)i); }                                // of the table on top
    int size() { return type() == TABLE ? (int)call(OBJLEN, L, (u64)(s64)-1) : 0; }
    bool marker(u32 name) { // as 2D49A8 looks: an area of that name, or a marker
        const u32 all = ld32(P(RESOURCES)); if (!all || call(0x589450, all, name)) return true;
        call(0x18708, frame.at, name); const u32 found = call(ld32(P(ld32(P(ld32(P(all)) + 108)))), all, frame.at); ctx.r[3] = frame.at; code(0x10BC8)(ctx, base); return found;
    }
};

bool place_gone(PPUContext& ctx, u8* base, u32 L, u32 timer) {
    Stack s(ctx, base, L); s.field(GLOBALS, "gAIEmitters"); const int n = s.size();
    for (int i = 1; i <= n && i < 1000; i++, s.drop()) {
        s.item(i); if (s.type() != TABLE) continue;
        s.field(-1, "spawnTimer"); const bool his = s.call(TOOBJECT, L, (u64)(s64)-1) == timer; s.drop(); if (!his) continue;
        s.field(-1, "isEnabled"); const bool on = s.yes(); s.drop(); if (!on) return false;
        s.field(-1, "markerIndex"); const int next = (int)s.number(); s.drop(); s.field(-1, "spawnSize"); const bool several = s.number() > 1; s.drop();
        s.field(-1, "spawnOnRandomMarker"); const bool any = s.yes(); s.drop(); s.field(-1, "spawnsSquads"); const bool squad = s.yes(); s.drop();
        s.field(-1, "spawnMarkers"); const int places = s.size(); const bool all = several || any || squad || next < 1 || next > places;
        for (int k = all ? 1 : next; k <= (all ? places : next); k++) {
            s.item(k); const u32 name = s.type() == STRING ? s.value() + 16 : 0; if (!name || s.marker(name)) { s.drop(); continue; }
            static u32 told[8]; static int count = 0; bool new_ = count < 8; for (int j = 0; j < count; j++) new_ &= told[j] != timer; // the first few, once each
            if (new_) { told[count++] = timer; kz_log("script: a spawner waits, its place %s is not loaded", (const char*)P(name)); }
            return true;
        }
        return false;
    }
    return false;
}

void elapsed(PPUContext& ctx, u8* base) {
    const u32 timer = (u32)ctx.r[3]; elapsed_orig(ctx, base); if (!(u32)ctx.r[3] || !script) return;
    const PPUContext keep = ctx; const u32 L = script; script = 0; const bool gone = place_gone(ctx, base, L, timer); script = L; ctx = keep; if (gone) ctx.r[3] = 0;
}
void script_call(PPUContext& ctx, u8* base) { const u32 was = script; script = (u32)ctx.r[3]; script_orig(ctx, base); script = was; }

// The airlock at the end of the interrogation hall, the same level (upstream K2XPC issue 127).
// S06_Interogation goes on from state 67350, and from 67359, only when the player, Rico and Natko are in the trigger T_Airlock at the same moment, and waits for
// that without end. The two are sent into the area AirlockHold, which is a little larger: one who stops at its edge, in the doorway, never counts. After four seconds of that, with the player inside, he is sent on to the middle of the room with the
// order the script itself uses there. The check stays the game's own; nothing is written into the script, so nothing gets into a save. Whoever is still on his way or fighting elsewhere is left alone.
constexpr u32 GAME_TIME = 0x2B9B80, PUSHSTRING = 0x3FD220, LOADSTRING = 0x404180, PCALL = 0x404BE8; // GAME_TIME: every script asks for it in every update
constexpr int LOOK_MS = 500, PATIENCE = 8, AGAIN = 12; // in looks
PPUFunc* time_orig;

int run_lua(PPUContext& ctx, u8* base, u32 L, const char* text) { // the number the text returns; the stack is empty before and after
    static const u32 at = svc_alloc(1024, 16); Stack s(ctx, base, L); const u32 bottom = ld32(P(L + 12)); if (strlen(text) > 1023) return 0; memcpy(P(at), text, strlen(text) + 1);
    s.call(PUSHSTRING, L, at); if (s.call(LOADSTRING, L) != 1) { kz_log("script: the airlock's lines are not understood"); return 0; }
    memcpy(P(bottom), P(s.last()), 8); st32(P(L + 8), bottom + 8); const int n = (int)s.call(PCALL, L); // the function alone on the stack
    return n >= 2 && s.type() == NUMBER ? (int)s.number() : 0;
}

void airlock(PPUContext& ctx, u8* base, u32 L) {
    static int waited[2];
    {
        Stack s(ctx, base, L); s.field(GLOBALS, "S06_Interogation"); int state = 0;
        if (s.type() == TABLE) { s.field(-1, "currentStateID"); state = (int)s.number(); }
        if (state != 67350 && state != 67359) { waited[0] = waited[1] = 0; return; }
    }
    const int who = run_lua(ctx, base, L, "local p=GetPlayer() if not p or not p:IsInTrigger('T_Airlock') then return 0 end "
        "local function w(h) return h and not h:IsInTrigger('T_Airlock') and h:GetAIAreaName()=='AirlockHold' and not h:IsHealable() end return (w(Rico) and 1 or 0)+(w(Natko) and 2 or 0)");
    static const char* const name[2] = { "Rico", "Natko" };
    for (int i = 0; i < 2; i++) {
        if (!(who >> i & 1)) { waited[i] = 0; continue; }
        if (++waited[i] < PATIENCE) continue;
        waited[i] = PATIENCE - AGAIN; // again after six seconds, should it not have helped
        char b[400]; snprintf(b, sizeof b, "local h=%s h:ClearAreaFilter() h:StartPrioritizedCommandSequence('blind following') h:OrderMoveTo('MM_AIRLOCK','run_for_your_life') h:EndCommandSequence() return 1", name[i]);
        kz_log("script: %s stands in the doorway of the airlock and is sent inside%s", name[i], run_lua(ctx, base, L, b) ? "" : ": the order failed");
    }
}

void game_time(PPUContext& ctx, u8* base) {
    static u64 looked; static bool inside; const u32 L = (u32)ctx.r[3];
    if (const u64 t = (u64)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        !inside && t - looked >= LOOK_MS && ld32(P(L + 8)) == ld32(P(L + 12))) {
        looked = t; inside = true; const PPUContext keep = ctx; airlock(ctx, base, L); ctx = keep; inside = false;
    }
    time_orig(ctx, base);
}
} // namespace

void spawn_guard_init() {
    if (!mem_readable(ELAPSED) || !has_code(ELAPSED) || !has_code(SCRIPT_CALL)) return;
    if (ld32(P(ELAPSED)) != 0x3C8000B8) { kz_log("script: %06X is not what it should be: spawners do not wait", ELAPSED); return; }
    if (!has_code(GETFIELD) || !has_code(RAWGETI) || !has_code(OBJLEN) || !has_code(TOOBJECT) ||
        !has_code(0x589450) || !has_code(0x18708) || !has_code(0x10BC8)) return;
    elapsed_orig = code(ELAPSED); code(ELAPSED) = elapsed;
    script_orig = code(SCRIPT_CALL); code(SCRIPT_CALL) = script_call;
    if (getenv("KZ_NO_AIRLOCK")) return;
    if (has_code(GAME_TIME) && has_code(LOADSTRING) && has_code(PCALL) && has_code(PUSHSTRING)) {
        time_orig = code(GAME_TIME); code(GAME_TIME) = game_time;
    }
}
