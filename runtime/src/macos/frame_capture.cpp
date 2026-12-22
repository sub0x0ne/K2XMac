#include "frame_capture.h"
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <atomic>
#include <charconv>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <unistd.h>

namespace {
std::atomic<unsigned> count{};
unsigned setting(const char* name) {
    const auto* s=std::getenv(name);
    if (!s) return 1;
    const auto* end=s+std::strlen(s);
    unsigned value=0;
    const auto result=std::from_chars(s,end,value);
    return result.ec==std::errc{} && result.ptr==end && value ? value : 1;
}
bool selected(unsigned index) {
    static const auto first=setting("KZ_CAPTURE_START"), step=setting("KZ_CAPTURE_STEP");
    return index>=first && (index-first)%step==0 && (index-first)/step<8;
}
bool encode_png(CFMutableDataRef png, const unsigned char* data, unsigned pitch, unsigned width, unsigned height) {
    auto provider = CGDataProviderCreateWithData(nullptr, data, size_t(pitch)*height, nullptr);
    auto space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    auto image = provider && space ? CGImageCreate(width, height, 8, 32, pitch, space,
        kCGBitmapByteOrder32Big | unsigned(kCGImageAlphaNoneSkipFirst), provider, nullptr, false,
        kCGRenderingIntentDefault) : nullptr;
    auto dest = image ? CGImageDestinationCreateWithData(png, CFSTR("public.png"), 1, nullptr) : nullptr;
    if (dest) CGImageDestinationAddImage(dest, image, nullptr);
    const bool ok = dest && CGImageDestinationFinalize(dest);
    if (dest) CFRelease(dest);
    if (image) CGImageRelease(image);
    if (space) CGColorSpaceRelease(space);
    if (provider) CGDataProviderRelease(provider);
    return ok;
}
}

bool mvk_capture_pending() {
    const char* dir=std::getenv("KZ_CAPTURE_DIR");
    return dir && *dir && selected(count.load()+1);
}

void mvk_capture_frame(const unsigned char* data, unsigned pitch, unsigned width, unsigned height) {
    const auto* dir = std::getenv("KZ_CAPTURE_DIR");
    if (!dir || !*dir || !data || !width || !height || width > pitch/4 || size_t(pitch)*height > 0x0f900000) return;
    const unsigned index = ++count;
    if (!selected(index)) return;

    std::error_code error;
    std::filesystem::create_directories(dir, error);
    if (error) {
        std::fprintf(stderr, "capture frame %u: %s: %s\n", index, dir, error.message().c_str());
        return;
    }
    auto png = CFDataCreateMutable(nullptr, 0);
    if (!png || !encode_png(png, data, pitch, width, height)) {
        if (png) CFRelease(png);
        std::fprintf(stderr, "capture frame %u: PNG encoding failed\n", index);
        return;
    }
    // Keep the descriptor from exclusive creation, even across concurrent runs.
    char name[40];
    std::snprintf(name, sizeof name, "frame-%06u-XXXXXX.png", index);
    auto path = (std::filesystem::path(dir) / name).string();
    const int fd = mkstemps(path.data(), 4);
    if (fd < 0) {
        std::fprintf(stderr, "capture frame %u: %s: %s\n", index, dir, std::strerror(errno));
    } else {
        const auto size = CFDataGetLength(png);
        const auto written = write(fd, CFDataGetBytePtr(png), size);
        if (close(fd) || written != size) {
            unlink(path.c_str());
            std::fprintf(stderr, "capture frame %u: write failed: %s\n", index, path.c_str());
        } else {
            std::fprintf(stderr, "capture frame %u: %ux%u %s\n", index, width, height, path.c_str());
        }
    }
    CFRelease(png);
}
