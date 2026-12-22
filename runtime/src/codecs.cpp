// cellVdec and cellAdec for the movie player that is built into the executable (0x9DBxxx..0x9F7xxx).
// The disc's movies are H.264 (h264.cpp) with AC-3 sound (ac3.cpp). Every decoder has its own thread, which decodes and then
// calls the player's callback, as on the console. Structure offsets were checked against the player: video 0x9F1968, 0x9F1DA0, 0x9F1ED0,
// 0x9F2480, 0x9F2868; audio 0x9EFF40, 0x9F03E8, 0x9F0510, 0x9F0858, 0x9F0F08.
#include "services.h"
#include "ac3.h"
#include "gcm.h"
#include "h264.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>

enum : u32 { V_ARG = 0x80610101, V_SEQ = 0x80610102, V_BUSY = 0x80610103, V_EMPTY = 0x80610104, A_SEQ = 0x80610002, A_ARG = 0x80610003, A_BUSY = 0x80610004, A_EMPTY = 0x80610005 };
enum { VM_AUDONE = 0, VM_PICOUT = 1, VM_SEQDONE = 2, VM_ERROR = 3, AM_AUDONE = 0, AM_PCMOUT = 1, AM_ERROR = 2, AM_SEQDONE = 3 };
static constexpr size_t QUEUE = 4, READY = 4;                            // access units waiting, decoded results waiting

struct Au { std::vector<u8> data; u32 addr = 0, size = 0, pts[2] = {}, dts[2] = {}; u64 user = 0; bool end = false; };
struct Out { u32 item = 0; Picture pic; std::vector<float> pcm; };
struct Codec {
    bool video = false; u32 id = 0, fn = 0, arg = 0; std::mutex m; std::condition_variable cv; std::deque<Au> in; std::deque<Out> out; bool seq = false, ending = false, close = false, done = false; u32 channels = 2; int order[6] = { 0, 1, 2, 3, 4, 5 }; u32 items[READY + 2] = {}; u32 next_item = 0; u64 count = 0;
};
static std::mutex lock; static std::map<u32, std::shared_ptr<Codec>> codecs; static u32 next_id = 0x56440001;
static std::shared_ptr<Codec> find(u32 id, bool video) { std::lock_guard g(lock); auto i = codecs.find(id); return i == codecs.end() || i->second->video != video ? nullptr : i->second; }
static void tell(PPUContext& ctx, Codec& c, u32 msg, u32 data) { guest_fn(ctx, c.fn, c.id, msg, data, c.arg); }

// Waits for room, queues one result and tells the player, which normally fetches it inside the callback.
static bool deliver(PPUContext& ctx, Codec& c, Out&& o, u32 msg) {
    { std::unique_lock l(c.m); c.cv.wait(l, [&] { return c.close || c.out.size() < READY; }); if (c.close) return false; c.out.push_back(std::move(o)); }
    tell(ctx, c, msg, 0); return true;
}
static u32 new_item(Codec& c, u32 bytes) { u32& a = c.items[c.next_item++ % (READY + 2)]; if (!a) a = svc_alloc(256, 16); memset(P(a), 0, bytes); return a; }

static void video_main(PPUContext& ctx, Codec& c) {
    H264Decoder dec; const char* err = dec.open(); std::map<u64, Au> tags; u64 n = 0; if (err) kz_fatal(&ctx, "movies cannot be decoded: %s", err);
    auto emit = [&](Picture&& p) {
        Out o; o.item = new_item(c, 0x60); u32 a = o.item; Au t; if (auto i = tags.find(p.tag); i != tags.end()) { t = i->second; tags.erase(i); } while (!tags.empty() && tags.begin()->first + 64 < p.tag) tags.erase(tags.begin());
        // {codec 1 = H.264, address, size, u8 units, {pts}[2], {dts}[2], u64 user[2], status, attribute 0 = normal, picture info}. Picture info is not filled in: the player never reads it.
        st32(P(a), 1); st32(P(a + 4), t.addr); st32(P(a + 8), t.size); st8(P(a + 12), 1); st32(P(a + 16), t.pts[0]); st32(P(a + 20), t.pts[1]); st32(P(a + 24), ~0u); st32(P(a + 28), ~0u);
        st32(P(a + 32), t.dts[0]); st32(P(a + 36), t.dts[1]); st32(P(a + 40), ~0u); st32(P(a + 44), ~0u); st64(P(a + 48), t.user); st32(P(a + 72), a + 0x50);
        o.pic = std::move(p); deliver(ctx, c, std::move(o), VM_PICOUT);
    };
    auto& give = emit;
    for (;;) {
        Au u; { std::unique_lock l(c.m); c.cv.wait(l, [&] { return c.close || !c.in.empty(); }); if (c.close) return; u = std::move(c.in.front()); }
        if (u.end) {
            err = dec.finish(give);
            tags.clear(); { std::lock_guard l(c.m); c.in.pop_front(); c.seq = c.ending = false; } kz_log("movie video: sequence done after %llu pictures", n); n = 0; tell(ctx, c, VM_SEQDONE, 0); continue; }
        u64 tag = n++; Au meta; meta.addr = u.addr; meta.size = u.size; for (int i = 0; i < 2; i++) { meta.pts[i] = u.pts[i]; meta.dts[i] = u.dts[i]; } meta.user = u.user; tags[tag] = meta;
        err = dec.decode(u.data.data(), u.data.size(), tag, give); if (err) kz_log("movie video: access unit %llu: %s", tag, err);
        { std::lock_guard l(c.m); if (!c.in.empty()) c.in.pop_front(); } tell(ctx, c, VM_AUDONE, err ? 0x80610105 : 0);
    }
}
static void audio_main(PPUContext& ctx, Codec& c) {
    Ac3Decoder dec; u64 n = 0;
    for (;;) {
        Au u; { std::unique_lock l(c.m); c.cv.wait(l, [&] { return c.close || !c.in.empty(); }); if (c.close) return; u = std::move(c.in.front()); }
        if (u.end) { dec.reset(); { std::lock_guard l(c.m); c.in.pop_front(); c.seq = c.ending = false; } kz_log("movie sound: sequence done after %llu frames", n); n = 0; tell(ctx, c, AM_SEQDONE, 0); continue; }
        size_t at = 0; Ac3Frame f; const char* err = nullptr; std::vector<Out> outs;
        while (at < u.data.size()) {
            if (!ac3_header(&u.data[at], u.data.size() - at, f)) { if (!at) err = "not an AC-3 frame"; break; }
            std::vector<float> raw(1536 * 6); Out o; int dc = c.channels == 2 ? 2 : 6; err = dec.decode(&u.data[at], u.data.size() - at, dc, raw.data()); if (err) break; if (!n++) kz_log("movie sound: AC-3, %d channels, %d bytes per frame, decoded to %u", f.channels, f.bytes, c.channels);
            o.pcm.resize(1536 * c.channels); for (int i = 0; i < 1536; i++) for (int k = 0; k < (int)c.channels; k++) { int src = c.channels == 2 ? k : k < 6 ? c.order[k] : -1; o.pcm[i * c.channels + k] = src < 0 ? 0 : raw[i * dc + src]; }
            u32 a = o.item = new_item(c, 0x60), bytes = 1536 * c.channels * 4; // {handle, status, address, size, stream info*, pad, {address, size, pts, u64 user}}; the player reads the output size at +0x14 of the stream info
            st32(P(a), c.id); st32(P(a + 12), bytes); st32(P(a + 16), a + 0x30); st32(P(a + 24), u.addr); st32(P(a + 28), u.size); st32(P(a + 32), u.pts[0]); st32(P(a + 36), u.pts[1]); st64(P(a + 40), u.user); st32(P(a + 0x30 + 0x14), bytes);
            at += f.bytes; outs.push_back(std::move(o));
        }
        if (err) kz_log("movie sound: frame %llu: %s", n, err);
        { std::lock_guard l(c.m); if (!c.in.empty()) c.in.pop_front(); } tell(ctx, c, AM_AUDONE, 0); if (err) { tell(ctx, c, AM_ERROR, 0x80612500); continue; }
        for (auto& o : outs) if (!deliver(ctx, c, std::move(o), AM_PCMOUT)) return;
    }
}
static PPU_FUNC(codec_thread) { u32 id = A32(0); std::shared_ptr<Codec> c; { std::lock_guard g(lock); c = codecs[id]; } c->video ? video_main(ctx, *c) : audio_main(ctx, *c); { std::lock_guard l(c->m); c->done = true; } c->cv.notify_all(); ctx.r[3] = 0; }

static u32 codec_descriptor() { return native_descriptor(codec_thread); }

static void open(PPUContext& ctx, bool video) { // (type*, resources*, {callback, argument}*, handle*)
    u32 type = ld32(P(A(0))), cb = A32(2); if (!cb || !A32(3)) RET(video ? V_ARG : A_ARG);
    if (video ? type != 1 : type != 2) kz_fatal(&ctx, "%s decoder type %u; the disc's movies only need %s", video ? "video" : "audio", type, video ? "H.264 (1)" : "AC-3 (2)");
    auto c = std::make_shared<Codec>(); c->video = video; c->fn = ld32(P(cb)); c->arg = ld32(P(cb + 4)); { std::lock_guard g(lock); c->id = next_id++; codecs[c->id] = c; } st32(P(A(3)), c->id);
    static const u32 desc = codec_descriptor(); thread_start(thread_new(desc, c->id, 1001, 0x10000, video ? "movie video" : "movie sound", false)); RET(OK);
}
static void close(PPUContext& ctx, bool video) {
    auto c = find(A32(0), video); if (!c) RET(video ? V_ARG : A_ARG); { std::unique_lock l(c->m); c->close = true; c->cv.notify_all(); if (!c->cv.wait_for(l, std::chrono::seconds(5), [&] { return c->done; })) kz_fatal(&ctx, "movie decoder %08X does not stop", c->id); }
    std::lock_guard g(lock); codecs.erase(A32(0)); RET(OK);
}
static u32 start(Codec& c) { std::lock_guard l(c.m); if (c.seq && !c.ending) return c.video ? V_SEQ : A_SEQ; if (c.ending) return c.video ? V_BUSY : A_BUSY; c.seq = true; c.out.clear(); c.cv.notify_all(); return OK; }
static u32 end(Codec& c) { std::lock_guard l(c.m); if (!c.seq || c.ending) return c.video ? V_SEQ : A_SEQ; if (c.in.size() >= QUEUE) return c.video ? V_BUSY : A_BUSY; Au u; u.end = true; c.in.push_back(std::move(u)); c.ending = true; c.cv.notify_all(); return OK; }
static u32 feed(Codec& c, u32 a) { // the data is copied, so the player may reuse its buffer at any time
    std::lock_guard l(c.m); if (!c.seq || c.ending) return c.video ? V_SEQ : A_SEQ; if (c.in.size() >= QUEUE) return c.video ? V_BUSY : A_BUSY; Au u; u.addr = ld32(P(a)); u.size = ld32(P(a + 4)); if (!u.addr || !u.size || u.size > 8 << 20) return c.video ? V_ARG : A_ARG;
    u.pts[0] = ld32(P(a + 8)); u.pts[1] = ld32(P(a + 12)); if (c.video) { u.dts[0] = ld32(P(a + 16)); u.dts[1] = ld32(P(a + 20)); u.user = ld64(P(a + 24)); } else u.user = ld64(P(a + 16));
    u.data.assign(P(u.addr), P(u.addr) + u.size); c.in.push_back(std::move(u)); c.cv.notify_all(); return OK;
}
#define CODEC(v) auto c = find(A32(0), v); if (!c) RET(v ? V_ARG : A_ARG)

// The decoders bring their own memory, so the player is asked for the smallest block it can hand out.
#ifdef KZ_HEADLESS
static std::atomic<int> vdec_open{ 0 };
static std::atomic<u64> vdec_active_ns{ 0 };
static void movie_picture() { vdec_active_ns.store(gcm_time_ns(), std::memory_order_relaxed); }
static void movie_video(bool open) {
    if (open) {
        movie_picture();
        vdec_open.fetch_add(1, std::memory_order_relaxed);
    } else {
        int cur = vdec_open.load(std::memory_order_relaxed);
        while (cur > 0 && !vdec_open.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed)) {}
    }
}
bool movie_video_active() {
    if (vdec_open.load(std::memory_order_relaxed) <= 0) return false;
    const u64 last = vdec_active_ns.load(std::memory_order_relaxed);
    const u64 now = gcm_time_ns();
    return now >= last && (now - last) < 1500000000ull;
}
#else
void movie_video(bool open); void movie_picture(); // movie_pause.cpp
#endif
HLE(cellVdecQueryAttrEx) { if (ld32(P(A(0))) != 1) kz_fatal(&ctx, "video decoder type %u", ld32(P(A(0)))); u32 o = A32(1); st32(P(o), 0x10000); st8(P(o + 4), QUEUE); st32(P(o + 8), 0x280000); st32(P(o + 12), 0x260000); RET(OK); } // {memory, u8 queue length, version upper, lower}; the player reads the first field only
HLE(cellVdecOpenEx) { open(ctx, true); if (ctx.r[3] == OK) movie_video(true); }
HLE(cellVdecClose) { close(ctx, true); if (ctx.r[3] == OK) movie_video(false); }
HLE(cellVdecStartSeq) { CODEC(true); RET(start(*c)); }
HLE(cellVdecEndSeq) { CODEC(true); RET(end(*c)); }
HLE(cellVdecSetFrameRate) { CODEC(true); kz_log("movie video: frame rate code %X", A32(1)); RET(OK); } // pictures carry their own times; the code only helps the console plan ahead
HLE(cellVdecDecodeAu) { CODEC(true); if (A32(1)) kz_fatal(&ctx, "video decoding mode %u", A32(1)); const u32 r = feed(*c, A32(2)); if (r == OK) movie_picture(); RET(r); }
HLE(cellVdecGetPicItem) { CODEC(true); std::lock_guard l(c->m); if (c->out.empty()) RET(V_EMPTY); st32(P(A(1)), c->out.front().item); RET(OK); }
HLE(cellVdecGetPicture) { // (handle, {s32 format, s32 colour matrix, u8 alpha}*, buffer or 0 to drop the picture)
    CODEC(true); Picture p; { std::lock_guard l(c->m); if (c->out.empty()) RET(V_EMPTY); p = std::move(c->out.front().pic); c->out.pop_front(); c->cv.notify_all(); } u32 f = ld32(P(A(1))), m = ld32(P(A(1) + 4)); movie_picture(); if (!A32(2)) RET(OK);
    if (f > 3 || m > 1) RET(V_ARG); if (!c->count++) kz_log("movie video: %dx%d, picture format %u, colour matrix %u, to %08X", p.width, p.height, f, m, A32(2)); picture_convert(p, (PicFormat)f, m == 1, ld8(P(A(1) + 8)), P(A(2))); RET(OK);
}

HLE(cellAdecQueryAttr) { u32 t = ld32(P(A(0))); if (t != 2) kz_fatal(&ctx, "audio decoder type %u; the disc's movies only need AC-3 (2)", t); u32 o = A32(1); st32(P(o), 0x1000); st32(P(o + 4), 0x280000); st32(P(o + 8), 0x260000); RET(OK); }
HLE(cellAdecOpenEx) { open(ctx, false); }
HLE(cellAdecClose) { close(ctx, false); }
HLE(cellAdecStartSeq) { // (handle, {u8 range mode, u8 coding mode, u8 LFE, pad, f32 range scale[2], u8 ?, u8 output channels, u8[3], f32 output gain, s32 channel order[6]}*), offsets from 0x9F0CFC and 0x9F0D74
    CODEC(false); u32 p = A32(1), ch = ld8(P(p + 13)); if (ch != 2 && ch != 6) kz_fatal(&ctx, "AC-3 decoder asked for %u channels", ch); c->channels = ch; for (int i = 0; i < 6; i++) { u32 o = ld32(P(p + 24 + i * 4)); if (o > 5) RET(A_ARG); c->order[i] = (int)o; }
    kz_log("movie sound: %u channels wanted", ch); RET(start(*c));
}
HLE(cellAdecEndSeq) { CODEC(false); RET(end(*c)); }
HLE(cellAdecDecodeAu) { CODEC(false); RET(feed(*c, A32(1))); }
HLE(cellAdecGetPcmItem) { CODEC(false); std::lock_guard l(c->m); if (c->out.empty()) RET(A_EMPTY); st32(P(A(1)), c->out.front().item); RET(OK); }
HLE(cellAdecGetPcm) { CODEC(false); std::vector<float> s; { std::lock_guard l(c->m); if (c->out.empty()) RET(A_EMPTY); s = std::move(c->out.front().pcm); c->out.pop_front(); c->cv.notify_all(); } if (u32 o = A32(1)) for (size_t i = 0; i < s.size(); i++) { u32 w; memcpy(&w, &s[i], 4); st32(P(o + (u32)i * 4), w); } RET(OK); }
