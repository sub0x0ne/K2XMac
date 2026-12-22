// Offscreen capture contract: no AppKit session or guest module required.
#include "macos/frame_capture.h"
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <unistd.h>

namespace fs = std::filesystem;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "check failed: %s\n", #x); std::exit(1); } } while (0)

int main() {
    std::string pattern = (fs::temp_directory_path() / "kz-capture.XXXXXX").string();
    CHECK(mkdtemp(pattern.data()));
    fs::path root(pattern), dir = root / "frames";
    fs::current_path(root);
    // Two rows of ARGB with deliberately non-opaque alpha and coloured padding.
    const unsigned char argb[] = {0,255,0,0, 1,0,255,0, 0,7,8,9,
                                  2,0,0,255, 3,255,255,255, 0,9,8,7};
    unsetenv("KZ_CAPTURE_DIR");
    mvk_capture_frame(argb,12,2,2);
    setenv("KZ_CAPTURE_DIR","",1);
    mvk_capture_frame(argb,12,2,2);
    CHECK(fs::is_empty(root));
    setenv("KZ_CAPTURE_DIR",dir.c_str(),1);
    setenv("KZ_CAPTURE_START","3",1);
    setenv("KZ_CAPTURE_STEP","2",1);
    mvk_capture_frame(nullptr,12,2,2);
    mvk_capture_frame(argb,4,2,2);
    mvk_capture_frame(argb,12,2,0);
    CHECK(!fs::exists(dir));
    mvk_capture_frame(argb,12,2,2);
    mvk_capture_frame(argb,12,2,2);
    CHECK(!fs::exists(dir));
    mvk_capture_frame(argb,12,2,2);
    CHECK(fs::is_directory(dir) && !fs::is_empty(dir));
    auto first = fs::directory_iterator(dir)->path();
    CHECK(first.extension() == ".png");
    CHECK(first.filename().string().starts_with("frame-000003-"));
    auto url = CFURLCreateFromFileSystemRepresentation(nullptr,(const UInt8*)first.c_str(),std::strlen(first.c_str()),false);
    auto source = CGImageSourceCreateWithURL(url,nullptr);
    CHECK(source);
    auto image = CGImageSourceCreateImageAtIndex(source,0,nullptr);
    CHECK(image && CGImageGetWidth(image)==2 && CGImageGetHeight(image)==2);
    unsigned char rgba[16]{};
    auto space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    auto ctx = CGBitmapContextCreate(rgba,2,2,8,8,space,kCGImageAlphaPremultipliedLast);
    CHECK(ctx);
    CGContextDrawImage(ctx,CGRectMake(0,0,2,2),image);
    const unsigned char expected[] = {255,0,0,255, 0,255,0,255, 0,0,255,255, 255,255,255,255};
    CHECK(!std::memcmp(rgba,expected,sizeof rgba));
    CGContextRelease(ctx); CGColorSpaceRelease(space); CGImageRelease(image); CFRelease(source); CFRelease(url);
    for (int i=0; i<20; ++i) mvk_capture_frame(argb,12,2,2);
    CHECK(std::distance(fs::directory_iterator(dir),fs::directory_iterator{})==8);
    for (const auto& entry : fs::directory_iterator(dir)) {
        auto n=std::stoi(entry.path().filename().string().substr(6,6));
        CHECK(n>=3 && n<=17 && n%2==1);
    }
    fs::current_path(root.parent_path());
    fs::remove_all(root);
}
