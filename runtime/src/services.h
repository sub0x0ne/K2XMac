// Shared by the native system-service files (save data, audio, codecs, trophies, offline network, dialogs).
#pragma once
#include "hle.h"
#include <filesystem>
#include <string>
#include <vector>

std::filesystem::path fs_user_root();                                  // <port>/userdata
std::filesystem::path fs_disc_root();                                  // the folder that holds PS3_GAME
std::filesystem::path fs_update_root();                                // the update's folder (BCES00081 or BCUS98116: PARAM.SFO, USRDIR); empty without one
const char* fs_title_id();                                             // the update's TITLE_ID: where it is on the console's drive, /dev_hdd0/game/<id>
bool fs_updated();
bool fs_guest_file(uint32_t guest_path, std::filesystem::path& host); // a game file on the host (false: not a file the game can have)
bool sfo_parse(const std::vector<u8>& d, const char* key, std::vector<u8>& out);
bool read_file(const std::filesystem::path& p, std::vector<u8>& out);
bool write_file_synced(const std::filesystem::path& p, const void* d, size_t n);   // data has reached the disk when this returns true
bool replace_file(const std::filesystem::path& p, const void* d, size_t n);        // write to a temporary, then rename over p

u32 svc_alloc(u32 size, u32 align);                                    // guest-visible memory owned by the services; zeroed, never freed, not in the game's budget

// Room on the calling guest thread's stack for structures handed to guest callbacks.
struct GuestFrame {
    PPUContext& c; u64 old; u32 at;
    GuestFrame(PPUContext& ctx, u32 bytes) : c(ctx), old(ctx.r[1]) {
        u32 sp = ((u32)old - bytes - 0x80) & ~0xFu; st64(P(sp), old); c.r[1] = sp; at = sp + 0x70; memset(P(at), 0, bytes);
    }
    ~GuestFrame() { c.r[1] = old; }
};
template <class... T> u64 guest_fn(PPUContext& ctx, u32 opd, T... a) { int i = 3; ((ctx.r[i++] = (u64)a), ...); guest_call(ctx, opd); return ctx.r[3]; }

u32 system_psid(u32 out);                                              // 16 bytes that identify this installation to the game; random, kept in userdata
u32 event_queue_by_key(u64 key);                                       // 0 when there is none (imports.cpp)
u32 event_queue_push(u32 id, u64 source, u64 d1, u64 d2, u64 d3);
