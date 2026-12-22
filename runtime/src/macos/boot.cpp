#include "boot.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <vector>

namespace {
struct Segment {
    u64 offset, addr, file, mem;
    u32 flags;
    bool contains(u64 a, u64 n, bool initialized = false) const {
        return a >= addr && a + n <= addr + (initialized ? file : mem);
    }
};
}

// The module executes native code. Only data and the PPC64 function
// descriptor are taken from the big-endian executable; no guest page is executable.
const char* load_image(const char* path, BootImage& image) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input || input.tellg() < 0) return "cannot open ELF";
    const auto length = u64(input.tellg());
    auto read = [&](u64 off, u8* dst, u64 n) {
        return off <= length && n <= length - off && input.seekg(off) &&
               input.read(reinterpret_cast<char*>(dst), n);
    };
    alignas(8) u8 h[64];
    if (!read(0, h, 64) || std::memcmp(h, "\x7f" "ELF\2\2\1", 7) || ld16(h+16) != 2 ||
        ld16(h+18) != 21 || ld32(h+20) != 1 || ld16(h+52) != 64)
        return "expected big-endian PPC64 executable ELF header";
    const auto opd = ld64(h+24), phoff = ld64(h+32);
    const auto count = ld16(h+56);
    if (ld16(h+54) != 56 || !count || phoff < 64 || phoff > length || count > (length-phoff)/56)
        return "invalid ELF program headers";
    std::vector<Segment> loads;
    Segment tls{};
    bool have_tls = false;
    for (unsigned i = 0; i < count; ++i) {
        if (!read(phoff + 56ull*i, h, 56)) return "short ELF program headers";
        auto type = ld32(h);
        if (type != 1 && type != 7) continue;
        Segment s{ld64(h+8), ld64(h+16), ld64(h+32), ld64(h+40), ld32(h+4)};
        // Keep the null page, heap, mapped views, stacks and device windows reserved.
        if (s.file > s.mem || s.offset > length || s.file > length - s.offset ||
            s.addr > 0x20000000 || s.mem > 0x20000000 - s.addr || (s.mem && s.addr < 0x10000))
            return "invalid ELF segment bounds";
        if (!s.mem) continue;
        if (type == 1) loads.push_back(s);
        else {
            if (have_tls || s.mem > 0x0fff0000) return "invalid TLS segment";
            tls = s;
            have_tls = true;
        }
    }
    std::sort(loads.begin(), loads.end(), [](auto a, auto b) { return a.addr < b.addr; });
    const Segment* descriptor = nullptr;
    u64 end = 0;
    for (const auto& s : loads) {
        if (s.addr < end) return "overlapping load segments";
        end = s.addr + s.mem;
        if (opd <= UINT32_MAX && !(opd & 3) && s.contains(opd, 8, true)) descriptor = &s;
    }
    if (!descriptor || !read(descriptor->offset + (opd - descriptor->addr), h, 8))
        return "invalid PPC64 entry descriptor";
    const auto code = ld32(h);
    if ((code & 3) || !std::any_of(loads.begin(), loads.end(), [&](auto& s) {
            return (s.flags & 1) && s.contains(code, 4, true);
        })) return "entry outside executable segment";
    if (have_tls && !std::any_of(loads.begin(), loads.end(), [&](auto& s) {
            return s.contains(tls.addr, tls.mem) && (!tls.file || (s.contains(tls.addr, tls.file, true) &&
                   tls.offset == s.offset + (tls.addr - s.addr)));
        })) return "TLS image not backed by a load segment";
    // Fresh anonymous guest memory supplies the zero-filled BSS tail.
    for (auto& s : loads) {
        mem_commit(u32(s.addr), u32(s.mem));
        if (s.file && !read(s.offset, g_mem + s.addr, s.file)) return "short ELF segment read";
    }
    image = {u32(opd), code, u32(tls.addr), u32(tls.file), u32(tls.mem)};
    tls_configure(image.tls, image.filesz, image.memsz);
    std::printf("ELF: loads=%zu opd=0x%08X toc=0x%08X tls=%u/%u\n", loads.size(),
                image.opd, ld32(g_mem + image.opd + 4), image.filesz, image.memsz);
    return nullptr;
}

void boot_args(GuestThread& thread, const BootImage& image) {
    auto& r = thread.ctx.r;
    const u32 args = u32(r[1]) - 0x100;
    r[1] = args - 0x100;
    constexpr char path[] = "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN";
    std::memcpy(g_mem + args + 32, path, sizeof path);
    st64(g_mem + args, args + 32);
    st64(g_mem + args + 8, 0);
    st64(g_mem + args + 16, 0);
    r[3] = 1; r[4] = args; r[5] = args + 16; r[6] = 0;
    r[7] = thread.id; r[8] = image.tls; r[9] = image.filesz; r[10] = image.memsz;
    r[11] = image.opd; r[12] = 0x100000;
}

u32 report_imports() {
    u32 missing = 0;
    for (u32 i = 0; i < kz_import_count; ++i) {
        const auto& item = kz_imports[i];
        auto* name = import_name(item.nid);
        if (name && import_lookup(name)) continue;
        std::fprintf(stderr, "missing import %s:%08X (%s)\n", item.lib, item.nid, name ? name : "unknown");
        ++missing;
    }
    std::printf("module: functions=%u imports=%u missing=%u\n", kz_func_count, kz_import_count, missing);
    std::fflush(stdout);
    return missing;
}
