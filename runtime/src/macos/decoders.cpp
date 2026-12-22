// Annex B access units -> AVCC samples -> unpadded NV12 for the shared converter.
#include "h264.h"
// CoreVideo transitively includes the legacy QuickDraw Picture declaration.
#define Picture QuickDrawPicture
#include <VideoToolbox/VideoToolbox.h>
#undef Picture
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>

namespace {
using Bytes = std::vector<uint8_t>;
constexpr OSType nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;

// Minimal RBSP bit reader for H.264 SPS and slice header POC extraction.
struct BitReader {
    Bytes rbsp;
    size_t bit = 0;
    bool ok = true;
    BitReader(const uint8_t* p, size_t n) {
        const size_t cap = std::min<size_t>(n, 128);
        rbsp.reserve(cap);
        for (size_t i = 0; i < cap; ++i) {
            if (i + 2 < n && p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 3) {
                rbsp.push_back(0); rbsp.push_back(0); i += 2;
            } else {
                rbsp.push_back(p[i]);
            }
        }
    }
    uint32_t u(int count) {
        uint32_t v = 0;
        for (int i = 0; i < count; ++i) {
            if ((bit >> 3) >= rbsp.size()) { ok = false; return 0; }
            v = (v << 1) | ((rbsp[bit >> 3] >> (7 - (bit & 7))) & 1u);
            ++bit;
        }
        return v;
    }
    uint32_t ue() {
        int zeros = 0;
        while (ok && zeros < 32 && u(1) == 0) ++zeros;
        if (!ok || zeros >= 32) { ok = false; return 0; }
        return zeros ? ((1u << zeros) - 1u) + u(zeros) : 0u;
    }
    int32_t se() {
        uint32_t v = ue();
        return (v & 1u) ? int32_t((v + 1u) >> 1) : -int32_t(v >> 1);
    }
};

template<class T> struct Owned {
    T ptr = nullptr;
    Owned() = default;
    Owned(const Owned&) = delete;
    Owned& operator=(const Owned&) = delete;
    ~Owned() { reset(); }
    void reset() { if (ptr) CFRelease(ptr); ptr = nullptr; }
};

// Recognize both start code lengths. The fourth zero (and any padding)
// is stripped from the preceding NAL by the caller.
size_t start(const uint8_t* d, size_t n, size_t i) {
    for (; i + 2 < n; ++i) if (!d[i] && !d[i + 1] && d[i + 2] == 1) return i;
    return n;
}

struct Result {
    Picture picture;
    OSStatus status = 0;
};

void decoded(void*, void* ref, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
    auto& result = *static_cast<Result*>(ref);
    result.status = status;
    if (status || !image || CVPixelBufferGetPixelFormatType(image) != nv12 ||
        CVPixelBufferGetPlaneCount(image) != 2 || CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return;
    auto& p = result.picture;
    p.width = int(CVPixelBufferGetWidth(image));
    p.height = int(CVPixelBufferGetHeight(image));
    auto copy = [&](size_t plane, size_t width, size_t height, Bytes& dest) {
        auto* src = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(image, plane));
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        if (!src || stride < width || CVPixelBufferGetHeightOfPlane(image, plane) < height) return;
        dest.resize(width * height);
        for (size_t i = 0; i < height; ++i) memcpy(dest.data() + i * width, src + i * stride, width);
    };
    copy(0, p.width, p.height, p.y);
    copy(1, (p.width + 1) / 2 * 2, (p.height + 1) / 2, p.uv);
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
}
}

struct H264Decoder::State {
    Bytes sps, pps;
    Owned<CMVideoFormatDescriptionRef> format;
    Owned<VTDecompressionSessionRef> session;
    char error[96];

    // H.264 SPS / POC state for B-frame display-order reordering.
    bool separate_colour_plane = false;
    bool frame_mbs_only = true;
    int log2_max_frame_num = 4;
    int poc_type = 0;
    int log2_max_poc_lsb = 4;
    size_t reorder_depth = 0;
    int prev_poc_msb = 0;
    int prev_poc_lsb = 0;
    int64_t next_seq = 0;
    std::multimap<int64_t, Picture> reorder;

    const char* bad(const char* op, OSStatus status) {
        snprintf(error, sizeof error, "VideoToolbox %s failed (%d)", op, int(status));
        return error;
    }
    void flush_reorder(const std::function<void(Picture&&)>& out) {
        for (auto& kv : reorder) out(std::move(kv.second));
        reorder.clear();
    }
    void parse_sps(const Bytes& nal) {
        separate_colour_plane = false;
        frame_mbs_only = true;
        log2_max_frame_num = 4;
        poc_type = 0;
        log2_max_poc_lsb = 4;
        reorder_depth = 0;
        if (nal.size() < 4) return;
        BitReader br(nal.data() + 1, nal.size() - 1);
        const uint32_t prof = br.u(8);
        br.u(8); // constraint flags
        br.u(8); // level_idc
        br.ue(); // seq_parameter_set_id
        if (prof == 100 || prof == 110 || prof == 122 || prof == 244 || prof == 44 ||
            prof == 83 || prof == 86 || prof == 118 || prof == 128 || prof == 138 ||
            prof == 139 || prof == 134 || prof == 135) {
            const uint32_t cf = br.ue();
            if (cf == 3) separate_colour_plane = br.u(1) != 0;
            br.ue(); br.ue(); br.u(1);
            if (br.u(1)) {
                const int lists = cf != 3 ? 8 : 12;
                for (int i = 0; i < lists && br.ok; ++i) {
                    if (!br.u(1)) continue;
                    const int sz = i < 6 ? 16 : 64;
                    int last = 8, next = 8;
                    for (int k = 0; k < sz && br.ok; ++k) {
                        if (next != 0) next = (last + br.se() + 256) % 256;
                        last = next ? next : last;
                    }
                }
            }
        }
        log2_max_frame_num = std::clamp<int>(int(br.ue()) + 4, 4, 16);
        poc_type = int(br.ue());
        if (poc_type == 0) {
            log2_max_poc_lsb = std::clamp<int>(int(br.ue()) + 4, 4, 16);
        } else if (poc_type == 1) {
            br.u(1); br.se(); br.se();
            const uint32_t n = br.ue();
            for (uint32_t i = 0; i < n && br.ok; ++i) br.se();
        }
        const uint32_t max_refs = br.ue();
        br.u(1); // gaps_in_frame_num_value_allowed_flag
        br.ue(); br.ue(); // width, height
        frame_mbs_only = br.u(1) != 0;
        if (br.ok && prof != 66 && poc_type != 2) {
            reorder_depth = std::clamp<size_t>(max_refs, 1, 4);
        }
    }
    int64_t parse_slice_poc(const uint8_t* nal, size_t len, bool is_idr) {
        if (poc_type != 0 || len < 2) return next_seq++;
        const uint32_t ref_idc = (nal[0] >> 5) & 3u;
        BitReader br(nal + 1, len - 1);
        br.ue(); // first_mb_in_slice
        br.ue(); // slice_type
        br.ue(); // pic_parameter_set_id
        if (separate_colour_plane) br.u(2);
        br.u(log2_max_frame_num); // frame_num
        if (!frame_mbs_only && br.u(1)) br.u(1); // field_pic_flag, bottom_field_flag
        if (is_idr) br.ue(); // idr_pic_id
        const int poc_lsb = int(br.u(log2_max_poc_lsb));
        if (!br.ok) return next_seq++;
        const int max_lsb = 1 << log2_max_poc_lsb;
        int poc_msb = prev_poc_msb;
        if (is_idr) {
            poc_msb = 0;
            prev_poc_msb = 0;
            prev_poc_lsb = 0;
        } else if (poc_lsb < prev_poc_lsb && (prev_poc_lsb - poc_lsb) >= max_lsb / 2) {
            poc_msb += max_lsb;
        } else if (poc_lsb > prev_poc_lsb && (poc_lsb - prev_poc_lsb) > max_lsb / 2) {
            poc_msb -= max_lsb;
        }
        if (ref_idc != 0) {
            prev_poc_msb = poc_msb;
            prev_poc_lsb = poc_lsb;
        }
        return int64_t(poc_msb) + poc_lsb;
    }
    void stop() {
        if (session.ptr) VTDecompressionSessionInvalidate(session.ptr);
        session.reset(); format.reset();
        prev_poc_msb = 0; prev_poc_lsb = 0; next_seq = 0;
    }
    ~State() { stop(); }
    const char* configure() {
        if (sps.empty() || pps.empty()) return "missing H.264 parameter sets";
        parse_sps(sps);
        const uint8_t* sets[] = {sps.data(), pps.data()};
        const size_t lengths[] = {sps.size(), pps.size()};
        OSStatus status = CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, 2, sets, lengths, 4, &format.ptr);
        if (status) return bad("format", status);
        Owned<CFNumberRef> pixel;
        pixel.ptr = CFNumberCreate(nullptr, kCFNumberSInt32Type, &nv12);
        const void* keys[] = {kCVPixelBufferPixelFormatTypeKey};
        const void* values[] = {pixel.ptr};
        Owned<CFDictionaryRef> attrs;
        attrs.ptr = CFDictionaryCreate(nullptr, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        VTDecompressionOutputCallbackRecord callback{decoded, nullptr};
        status = VTDecompressionSessionCreate(nullptr, format.ptr, nullptr, attrs.ptr, &callback, &session.ptr);
        if (status) { stop(); return bad("session", status); }
        return nullptr;
    }
};

H264Decoder::H264Decoder() = default;
H264Decoder::~H264Decoder() = default;
const char* H264Decoder::open() {
    s_ = std::make_unique<State>(); // The session needs the first SPS/PPS.
    return nullptr;
}

const char* H264Decoder::decode(const uint8_t* d, size_t n, uint64_t tag, const std::function<void(Picture&&)>& out) {
    if (!s_) return "decoder is not open";
    auto& s = *s_;
    Bytes avcc;
    bool slice = false, parameters = false, is_idr = false;
    const uint8_t* first_slice = nullptr;
    size_t first_slice_len = 0;
    for (size_t pos = start(d, n, 0); pos < n;) {
        size_t first = pos + 3;
        pos = start(d, n, first);
        size_t end = pos;
        while (end > first && !d[end - 1]) --end;
        if (end <= first || end - first > UINT32_MAX || (d[first] & 0x80)) return "invalid H.264 NAL";
        uint8_t type = d[first] & 31;
        if (type == 7 || type == 8) {
            Bytes& stored = type == 7 ? s.sps : s.pps;
            Bytes current(d + first, d + end);
            if (stored != current) { s.flush_reorder(out); s.stop(); stored = std::move(current); }
            parameters = true;
            continue;
        }
        if (type >= 1 && type <= 5) {
            if (!slice) { first_slice = d + first; first_slice_len = end - first; is_idr = (type == 5); }
            slice = true;
        }
        uint32_t size = uint32_t(end - first);
        for (int shift = 24; shift >= 0; shift -= 8) avcc.push_back(uint8_t(size >> shift));
        avcc.insert(avcc.end(), d + first, d + end);
    }
    if (!slice) return parameters ? nullptr : "no H.264 slice";
    if (!s.session.ptr) if (auto err = s.configure()) return err;
    if (is_idr) s.flush_reorder(out);
    const int64_t poc = s.parse_slice_poc(first_slice, first_slice_len, is_idr);

    // Default synchronous decoding keeps the sample bytes and the callback
    // context live. Only invoke the guest callback back on the codec thread.
    Owned<CMBlockBufferRef> block;
    OSStatus status = CMBlockBufferCreateWithMemoryBlock(nullptr, avcc.data(), avcc.size(), kCFAllocatorNull,
                                                         nullptr, 0, avcc.size(), 0, &block.ptr);
    if (status) return s.bad("block", status);
    Owned<CMSampleBufferRef> sample;
    size_t size = avcc.size();
    status = CMSampleBufferCreateReady(nullptr, block.ptr, s.format.ptr, 1, 0, nullptr, 1, &size, &sample.ptr);
    if (status) return s.bad("sample", status);
    Result result;
    status = VTDecompressionSessionDecodeFrame(s.session.ptr, sample.ptr, 0, &result, nullptr);
    if (status || result.status) return s.bad("decode", status ? status : result.status);
    if (result.picture.y.empty() || result.picture.uv.empty()) return "no readable NV12 picture";
    result.picture.tag = tag;
    if (s.reorder_depth == 0) {
        out(std::move(result.picture));
    } else {
        s.reorder.emplace(poc, std::move(result.picture));
        while (s.reorder.size() > s.reorder_depth) {
            auto it = s.reorder.begin();
            out(std::move(it->second));
            s.reorder.erase(it);
        }
    }
    return nullptr;
}

const char* H264Decoder::finish(const std::function<void(Picture&&)>& out) {
    if (s_) { s_->flush_reorder(out); s_->stop(); s_->sps.clear(); s_->pps.clear(); }
    return nullptr;
}
