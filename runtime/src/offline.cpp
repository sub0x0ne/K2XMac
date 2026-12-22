// Everything that needed Sony's or the game's servers, and devices this port does not offer: network, PSN, browser, microphone, voice chat,
// keyboard and mouse. The services were shut down, so the console state reproduced here is "network cable unplugged, not signed in, nothing
// connected". Local set-up calls succeed as they do on an offline console; anything that would need the outside world returns the
// documented error for that state. No function in this file opens a socket or contacts anything.
#include "services.h"
#include "sysutil.h"
#include <atomic>
#include <map>
#include <mutex>
#include <set>

static void once(const char* f, u32 e) { static std::mutex m; static std::set<std::string> seen; std::lock_guard g(m); if (seen.insert(f).second) kz_log("offline: %s -> %08X", f, e); }
#define ANSWER(name, code) HLE(name) { once(#name, code); RET(code); }

// ---- cellNetCtl: the state is 0, disconnected
static std::mutex lock; static std::map<u32, std::pair<u32, u32>> handlers; static bool ctl_on;
HLE(cellNetCtlInit) { std::lock_guard g(lock); if (ctl_on) RET(0x80130102); ctl_on = true; RET(OK); }
HLE(cellNetCtlTerm) { std::lock_guard g(lock); if (!ctl_on) RET(0x80130101); ctl_on = false; handlers.clear(); RET(OK); }
HLE(cellNetCtlGetState) { { std::lock_guard g(lock); if (!ctl_on) RET(0x80130101); } if (!A32(0)) RET(0x80130107); st32(P(A(0)), 0); RET(OK); }
HLE(cellNetCtlGetInfo) { // (code, info*): the link state is known, everything else needs a connection
    { std::lock_guard g(lock); if (!ctl_on) RET(0x80130101); } if (A32(0) == 4) { st32(P(A(1)), 0); RET(OK); } once("cellNetCtlGetInfo", 0x80130108); RET(0x80130108);
}
HLE(cellNetCtlAddHandler) { std::lock_guard g(lock); if (!ctl_on) RET(0x80130101); for (u32 i = 0; i < 4; i++) if (!handlers.count(i)) { handlers[i] = { A32(0), A32(1) }; if (A32(2)) st32(P(A(2)), i); RET(OK); } RET(0x80130103); } // called on changes of state, of which there are none
HLE(cellNetCtlDelHandler) { std::lock_guard g(lock); RET(handlers.erase(A32(0)) ? OK : 0x80130104); }
// The sign-in dialog. With no network the console tells the player so and closes: loaded, finished, and after the unload the result "cancelled".
static std::atomic<int> dialog{ 0 };
HLE(cellNetCtlNetStartDialogLoadAsync) { if (dialog.exchange(1)) RET(0x80130193); kz_log("offline: the game asked to go online"); sysutil_event(0x0801, 0); sysutil_event(0x0802, 0); RET(OK); }
HLE(cellNetCtlNetStartDialogUnloadAsync) { if (!dialog.exchange(0)) RET(0x80130192); u32 o = A32(0); if (o) st32(P(o + 4), 0x80130190); sysutil_event(0x0803, 0); RET(OK); } // {u32 size, s32 result}

// ---- sockets. They can be created and configured, but no packet leaves or arrives.
enum : u32 { N_BADF = 9, N_INVAL = 22, N_AGAIN = 35, N_NETDOWN = 50, N_NETUNREACH = 51, N_NOTCONN = 57 };
struct Sock {
    int type;
    u16 port = 0;
    u32 ip = 0, protocol = 0;
    std::map<u32,u32> options;
}; static std::map<u32, Sock> socks; static u32 next_sock = 1;
static u32 errno_cell() { static thread_local u32 a; if (!a) a = svc_alloc(4, 4); return a; }
static void fail(PPUContext& ctx, const char* f, u32 e) { st32(P(errno_cell()), e); once(f, e); ctx.r[3] = (u64)-1; }
HLE(_sys_net_errno_loc) { ctx.r[3] = errno_cell(); }
HLE(sys_net_initialize_network_ex) { once("sys_net_initialize_network_ex", 0); RET(OK); }
HLE(sys_net_finalize_network) { std::lock_guard g(lock); socks.clear(); RET(OK); }
HLE(sys_net_free_thread_context) { RET(OK); }
HLE(sys_net_show_ifconfig) { kz_log("offline: no network interface"); RET(OK); }
HLE(socket) { std::lock_guard g(lock); u32 s = next_sock++; socks[s] = { (int)A32(1), 0, 0, A32(2) }; RET(s); } // (family, type, protocol)
HLE(socketclose) { std::lock_guard g(lock); if (!socks.erase(A32(0))) return fail(ctx, "socketclose", N_BADF); RET(OK); }
HLE(setsockopt) {
    std::lock_guard g(lock); auto i = socks.find(A32(0));
    if (i == socks.end()) return fail(ctx, "setsockopt", N_BADF);
    if (A32(1) == 0xffff && A32(3) && A32(4) == 4) i->second.options[A32(2)] = ld32(P(A32(3)));
    RET(OK);
}
#ifdef KZ_HEADLESS
HLE(getsockopt) {
    std::lock_guard g(lock); auto i = socks.find(A32(0));
    if (i == socks.end()) return fail(ctx, "getsockopt", N_BADF);
    if (!A32(3) || !A32(4) || ld32(P(A32(4))) < 4) return fail(ctx, "getsockopt", N_INVAL);
    if (A32(1) != 0xffff) return fail(ctx, "getsockopt", 42); // ENOPROTOOPT
    auto& s = i->second;
    u32 value = 0;
    if (A32(2) == 0x1008) value = s.type;
    else if (A32(2) == 0x1007) value = 0; // no pending asynchronous error
    else if (auto opt = s.options.find(A32(2)); opt != s.options.end()) value = opt->second;
    else if (A32(2) != 4) return fail(ctx, "getsockopt", 42);
    st32(P(A32(3)),value); st32(P(A32(4)),4); RET(OK);
}
HLE(getpeername) {
    std::lock_guard g(lock);
    fail(ctx, "getpeername", socks.contains(A32(0)) ? N_NOTCONN : N_BADF);
}
HLE(shutdown) {
    std::lock_guard g(lock);
    fail(ctx, "shutdown", !socks.contains(A32(0)) ? N_BADF : A32(1)>2 ? N_INVAL : N_NOTCONN);
}
HLE(gethostbyaddr) { once("gethostbyaddr", N_NETDOWN); ctx.r[3] = 0; }
HLE(sys_net_get_sockinfo) {
    std::lock_guard g(lock); auto i = socks.find(A32(0));
    if (i == socks.end()) return fail(ctx, "sys_net_get_sockinfo", N_BADF);
    if (!A32(1) || s32(A32(2)) < 1) return fail(ctx, "sys_net_get_sockinfo", N_INVAL);
    auto& s = i->second;
    auto* p = P(A32(1)); memset(p,0,36); // no queues or remote endpoint
    st32(p,i->first); st32(p+4,s.protocol); st32(p+16,s.ip); st32(p+20,s.port); RET(OK);
}
HLE(socketpoll) {
    const auto count = A32(1); const auto ms = s32(A32(2));
    if (count > 1024 || (count && !A32(0))) return fail(ctx, "socketpoll", N_INVAL);
    const auto start = kz_guest_us();
    for (;;) {
        u32 errors = 0;
        {
            std::lock_guard g(lock);
            for (u32 i=0; i<count; ++i) {
                auto* p = P(A32(0)+8*i);
                s32 fd = ld32(p);
                bool invalid = fd >= 0 && !socks.contains(fd);
                st16(p+6,invalid ? 0x20 : 0); // POLLNVAL
                errors += invalid;
            }
        }
        if (errors || !ms) RET(errors);
        u64 elapsed = kz_guest_us()-start;
        if (ms > 0 && elapsed >= u64(ms)*1000) RET(0);
        sleep_us(ms < 0 ? 10000 : std::min<u64>(10000,u64(ms)*1000-elapsed));
    }
}
#endif
HLE(bind) { std::lock_guard g(lock); auto i = socks.find(A32(0)); if (i == socks.end()) return fail(ctx, "bind", N_BADF); static u16 eph = 49152; u16 p = ld16(P(A(1) + 2)); i->second.port = p ? p : eph++; i->second.ip = ld32(P(A(1) + 4)); RET(OK); } // {u8 length, u8 family, u16 port, u32 address, ..}
HLE(getsockname) { std::lock_guard g(lock); auto i = socks.find(A32(0)); if (i == socks.end()) return fail(ctx, "getsockname", N_BADF); u32 o = A32(1); memset(P(o), 0, 16); st8(P(o), 16); st8(P(o + 1), 2); st16(P(o + 2), i->second.port); st32(P(o + 4), i->second.ip); if (A32(2)) st32(P(A(2)), 16); RET(OK); }
HLE(listen) { std::lock_guard g(lock); if (!socks.count(A32(0))) return fail(ctx, "listen", N_BADF); RET(OK); }
HLE(accept) { fail(ctx, "accept", N_AGAIN); }
HLE(connect) { fail(ctx, "connect", N_NETUNREACH); }
HLE(send) { fail(ctx, "send", N_NOTCONN); }
HLE(sendto) { fail(ctx, "sendto", N_NETUNREACH); }
HLE(recv) { fail(ctx, "recv", N_NOTCONN); }
HLE(recvfrom) { fail(ctx, "recvfrom", N_AGAIN); }
HLE(socketselect) { // (count, read*, write*, except*, {s64 seconds, s64 microseconds}*): nothing ever becomes ready, so it waits its time and reports none
    u64 us = 10000; if (u32 t = A32(4)) us = std::min<u64>(ld64(P(t)) * 1000000 + ld64(P(t + 8)), 1000000); ctx.r[11] = 141; ctx.r[3] = us; syscall_dispatch(ctx, base, 141);
    for (int i = 1; i < 4; i++) if (A32(i)) memset(P(A(i)), 0, 128); RET(0);
}
HLE(gethostbyname) { once("gethostbyname", 0); ctx.r[3] = 0; }
static bool parse_ip(u32 s, u32& ip) { unsigned v[4]; char end; if (sscanf((char*)P(s), "%u.%u.%u.%u%c", &v[0], &v[1], &v[2], &v[3], &end) != 4) return false; ip = 0; for (unsigned x : v) { if (x > 255) return false; ip = ip << 8 | x; } return true; }
HLE(inet_aton) { u32 ip; if (!parse_ip(A32(0), ip)) RET(0); st32(P(A(1)), ip); RET(1); }
HLE(inet_addr) { u32 ip; ctx.r[3] = parse_ip(A32(0), ip) ? ip : 0xFFFFFFFF; }

// ---- PSN: the library starts, the account is not signed in. 0x8002AA0C is "offline". Friend list, messages, tickets and lookups all need a sign-in.
static bool np_on; static constexpr u32 NP_OFFLINE = 0x8002AA0C;
HLE(sceNpInit) { if (np_on) RET(0x8002AA02); np_on = true; RET(OK); }
HLE(sceNpTerm) { if (!np_on) RET(0x8002AA01); np_on = false; RET(OK); }
// sceNpDrmIsAvailable(licensee key[16], path): may this content file be used. 1.29 asks it for its added data and DLC archives before
// mounting them. Nothing is decrypted and no licence is made up: a file that is not there is not available, an encrypted one
// (NPD: an EDAT or SDAT, which needs the console's licence) is not available either, and a plain file of the player's own copy is.
HLE(sceNpDrmIsAvailable) {
    if (!A32(1)) RET(0x80010006);                                   // no path to ask about
    std::filesystem::path h;
    if (!fs_guest_file(A32(1), h)) { kz_log("np drm: %s is not there", (const char*)P(A(1))); RET(0x80010006); }
#ifdef _WIN32
    FILE* f = _wfopen(h.c_str(), L"rb");
#else
    FILE* f = fopen(h.c_str(), "rb");
#endif
    if (!f) { kz_log("np drm: %s is not there", (const char*)P(A(1))); RET(0x80010006); }
    char m[4] = {}; const size_t n = fread(m, 1, 4, f); fclose(f);
    if (n == 4 && !memcmp(m, "NPD\0", 4)) { kz_log("np drm: %s is encrypted content: not available", (const char*)P(A(1))); RET(0x80010006); }
    kz_log("np drm: %s is a plain file of the player's copy: available", (const char*)P(A(1))); RET(OK);
}
ANSWER(sceNpManagerRegisterCallback, OK)                    // would be told about sign-in and sign-out
ANSWER(sceNpManagerUnregisterCallback, OK)
ANSWER(sceNpBasicRegisterContextSensitiveHandler, OK)
ANSWER(sceNpBasicUnregisterHandler, OK)
ANSWER(sceNpLookupInit, OK)
ANSWER(sceNpLookupTerm, OK)
#define NP(name) ANSWER(name, NP_OFFLINE)
NP(sceNpManagerGetNpId) NP(sceNpManagerGetOnlineName) NP(sceNpManagerGetAvatarUrl) NP(sceNpManagerGetAccountRegion) NP(sceNpManagerGetContentRatingFlag) NP(sceNpManagerGetChatRestrictionFlag)
NP(sceNpManagerRequestTicket2) NP(sceNpManagerGetTicket)
NP(sceNpBasicSetPresence) NP(sceNpBasicGetFriendListEntryCount) NP(sceNpBasicGetFriendListEntry) NP(sceNpBasicGetFriendPresenceByIndex) NP(sceNpBasicGetBlockListEntryCount) NP(sceNpBasicGetBlockListEntry)
NP(sceNpBasicAddFriend) NP(sceNpBasicAddBlockListEntry) NP(sceNpBasicAddPlayersHistory) NP(sceNpBasicAddPlayersHistoryAsync) NP(sceNpBasicSendMessageGui) NP(sceNpBasicRecvMessageAttachmentLoad) NP(sceNpFriendlist)
NP(sceNpLookupCreateTitleCtx) NP(sceNpLookupDestroyTitleCtx) NP(sceNpLookupCreateTransactionCtx) NP(sceNpLookupDestroyTransactionCtx) NP(sceNpLookupSetTimeout) NP(sceNpLookupAbortTransaction) NP(sceNpLookupNpIdAsync) NP(sceNpLookupPollAsync)
ANSWER(sceNpBasicGetEvent, 0x8002A66E)                      // no event waiting. The number is from memory, not from the game; the caller (0x4C3E20) only runs while signed in

// ---- web browser (used for the manual and the online services): creating one fails, after which the caller (0xADBA40) cleans up
HLE(cellWebBrowserConfig2) { memset(P(A(0)), 0, 64); RET(OK); } // the configuration is only ever read by cellWebBrowserCreate2; 64 bytes: the caller keeps its own data from +0x44 on
ANSWER(cellWebBrowserConfigSetFullScreen2, OK) ANSWER(cellWebBrowserConfigSetFunction2, OK) ANSWER(cellWebBrowserConfigSetTabCount2, OK) ANSWER(cellWebBrowserConfigSetHeapSize2, OK) ANSWER(cellWebBrowserConfigSetUnknownMIMETypeHook2, OK)
HLE(cellWebBrowserEstimate2) { st32(P(A(1)), 0x100000); RET(OK); } // the caller sets this much memory aside and gives it back when the creation fails
ANSWER(cellWebBrowserInitialize, 0x8002B901) ANSWER(cellWebBrowserCreate2, 0x8002B901) ANSWER(cellWebBrowserDestroy2, 0x8002B901) ANSWER(cellWebBrowserShutdown, 0x8002B901) // "not available"; the caller only tests for zero

// ---- microphone: none connected
static bool mic_on;
HLE(cellMicInit) { if (mic_on) RET(0x80140101); mic_on = true; RET(OK); }
HLE(cellMicEnd) { if (!mic_on) RET(0x80140103); mic_on = false; RET(OK); }
ANSWER(cellMicSetNotifyEventQueue, OK) ANSWER(cellMicRemoveNotifyEventQueue, OK) // would announce plugging and data
ANSWER(cellMicIsAttached, 0)
ANSWER(cellMicOpen, 0x8014010E) ANSWER(cellMicStart, 0x80140107) ANSWER(cellMicClose, 0x80140107) ANSWER(cellMicRead, 0x80140107) // no such device; not open

// ---- Speex job chain of the voice chat (0x75E6F0). It only runs on recorded or received speech. Attributes are kept by nobody; creating the chain is refused.
ANSWER(_cellSpursJobChainAttributeInitialize, OK) ANSWER(cellSpursJobChainAttributeSetName, OK) ANSWER(cellSpursJobChainAttributeSetHaltOnError, OK)
ANSWER(cellSpursCreateJobChainWithAttribute, 0x80410A09) ANSWER(cellSpursRunJobChain, 0x80410A0F) ANSWER(cellSpursJoinJobChain, 0x80410A0F) ANSWER(cellSpursJobChainGetError, 0x80410A0F) // not permitted; wrong state

// ---- keyboard and mouse: cellKbGetInfo and cellMouseGetInfo (input.cpp) report none, so these answer "no such device"
ANSWER(cellKbRead, 0x80121007) ANSWER(cellKbClearBuf, 0x80121007) ANSWER(cellKbSetCodeType, 0x80121007) ANSWER(cellKbSetReadMode, 0x80121007)
HLE(cellKbGetConfiguration) { memset(P(A(1)), 0, 12); once("cellKbGetConfiguration", 0x80121007); RET(0x80121007); }
HLE(cellKbCnvRawCode) { ctx.r[3] = (A32(3) & 0xFFFF) | 0x8000; } // (layout, modifiers, LEDs, raw code): "no character", the raw code with its marker bit
ANSWER(cellMouseGetData, 0x80121207) ANSWER(cellMouseClearBuf, 0x80121207)
ANSWER(cellKey2CharOpen, 0x80121306) ANSWER(cellKey2CharClose, 0x80121305) ANSWER(cellKey2CharSetMode, 0x80121305) ANSWER(cellKey2CharGetChar, 0x80121305) // not available; not open

// ---- process end: the console unloads its system libraries here; ours have nothing to unload
HLE(sys_prx_exitspawn_with_level) { kz_log("the game shuts down (level %u)", A32(0)); RET(OK); }
