// H.264 through Media Foundation on Windows or VideoToolbox on macOS. Input is one access unit at a time with start codes.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

struct Picture { int width = 0, height = 0; uint64_t tag = 0; std::vector<uint8_t> y, uv; }; // NV12 without padding; tag of the access unit it came from

class H264Decoder {
public:
    H264Decoder(); ~H264Decoder();
    const char* open();                                                       // nullptr, or what went wrong
    const char* decode(const uint8_t* d, size_t n, uint64_t tag, const std::function<void(Picture&&)>& out); // Media Foundation reorders; on macOS the service reorders using PTS
    const char* finish(const std::function<void(Picture&&)>& out);            // delivers what is left; the next access unit starts a new sequence
private:
    struct State; std::unique_ptr<State> s_;
};

enum class PicFormat { argb = 0, rgba = 1, uyvy = 2, yuv420 = 3 };           // cellVdec's formatType; names give the order of bytes in memory
size_t picture_bytes(const Picture& p, PicFormat f);
void picture_convert(const Picture& p, PicFormat f, bool bt709, uint8_t alpha, uint8_t* out); // studio-range video to full-range RGB
