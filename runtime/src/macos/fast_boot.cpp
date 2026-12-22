// Virtual in-memory PSARC overlay for faster boot to main menu (ported from K2XPC 1.0.4).
// Trims the 18 s intro skip timer to 0.5 s and the 5 s autosave notice to 2 s.
// Set KZ_SLOW_START=1 to keep the original console timings.
#include "fast_boot.h"
#include "../inflate.h"
#include "../services.h"
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <strings.h>

namespace {

bool slow_start() {
    static const bool on = [] {
        const char* e = std::getenv("KZ_SLOW_START");
        return e && *e == '1';
    }();
    return on;
}

u64 be(const u8* p, int n) {
    u64 v = 0;
    while (n--) v = (v << 8) | *p++;
    return v;
}
void put(u8* p, int n, u64 v) {
    while (n--) p[n] = (u8)v, v >>= 8;
}

bool replace_once(std::string& s, const std::string& from, const std::string& to) {
    const size_t at = s.find(from);
    if (at == std::string::npos || s.find(from, at + 1) != std::string::npos) return false;
    s.replace(at, from.size(), to);
    return true;
}

bool edit_intro(std::string& s) {
    if (s.find("function SetCanAdvanceFlag()") == std::string::npos) return false;
    return replace_once(s, "\"SetCanAdvanceFlag\", 18000)", "\"SetCanAdvanceFlag\", 500)");
}

bool edit_notice(std::string& s) {
    return replace_once(s, "\"NextPage()\", 5000)", "\"NextPage()\", 2000)");
}

std::mutex hidden_lock;
std::set<std::string> hidden;

std::string patch_name(const std::string& entry) {
    std::string s = "/DATA_PS3/" + entry;
    for (char& c : s) c = (char)std::toupper((unsigned char)c);
    unsigned char d[CC_MD5_DIGEST_LENGTH]{};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_MD5(s.data(), (CC_LONG)s.size(), d);
#pragma clang diagnostic pop
    std::string r;
    r.reserve(40);
    char b[3];
    for (unsigned char c : d) {
        std::snprintf(b, sizeof b, "%02X", c);
        r += b;
    }
    return r + ".PSPATCH";
}

bool patch_apply(std::vector<u8>& d, const std::vector<u8>& p) {
    if (p.empty()) return true;
    if (p.size() < 12) return false;
    const u32 head = (u32)be(&p[0], 4), count = (u32)be(&p[4], 4), size = (u32)be(&p[8], 4), data = 8 + head;
    if ((u64)data + count != p.size() || data < 12 || (data - 12) % 8) return false;
    std::vector<u8> out(size);
    const u32 runs = (data - 12) / 8;
    for (u32 i = 0; i < runs; i++) {
        const u32 at = (u32)be(&p[12 + i * 8], 4);
        const u32 from = (u32)be(&p[16 + i * 8], 4);
        const u32 start = at & 0x7FFFFFFF;
        const u32 end = i + 1 < runs ? (u32)be(&p[12 + (i + 1) * 8], 4) & 0x7FFFFFFF : size;
        if (start > end || end > size) return false;
        const u32 n = end - start;
        if (at >> 31) {
            if ((u64)from + n > d.size()) return false;
            std::memcpy(out.data() + start, d.data() + from, n);
        } else {
            if ((u64)from + n > count) return false;
            std::memcpy(out.data() + start, p.data() + data + from, n);
        }
    }
    d.swap(out);
    return true;
}

void as_updated(const std::string& entry, std::vector<u8>& d) {
    if (!fs_updated()) return;
    const std::string n = patch_name(entry);
    const std::filesystem::path dir = fs_update_root() / "USRDIR" / "patch_data_ps3";
    std::string lower = n;
    for (char& c : lower) c = (char)std::tolower((unsigned char)c);
    std::string mixed = n.substr(0, 32) + ".pspatch";
    std::error_code ec;
    std::filesystem::path f;
    for (const std::string* c : { (const std::string*)&mixed, (const std::string*)&lower, &n }) {
        if (std::filesystem::exists(dir / *c, ec)) { f = dir / *c; break; }
    }
    if (f.empty()) return;
    std::vector<u8> p;
    if (!read_file(f, p)) return;
    if (!patch_apply(d, p)) {
        kz_log("fast boot: update patch for %s did not apply; keeping original", entry.c_str());
        return;
    }
    std::lock_guard g(hidden_lock);
    hidden.insert(n);
}

struct Page {
    const char* file;
    bool (*edit)(std::string&);
};
constexpr Page pages[] = {
    { "/kin/menu/intro/introfmvmov.jsp", edit_intro },
    { "/kin/menu/intro/introsavewarning.jsp", edit_notice },
};

std::unique_ptr<ArchiveOverlay> build(const std::filesystem::path& file) {
    if (slow_start()) return nullptr;
    FILE* f = std::fopen(file.c_str(), "rb");
    if (!f) return nullptr;
    std::unique_ptr<FILE, int(*)(FILE*)> closer(f, std::fclose);

    if (fseeko(f, 0, SEEK_END) != 0) return nullptr;
    const off_t total_len = ftello(f);
    if (total_len < 32) return nullptr;
    std::rewind(f);

    u8 h[32];
    if (std::fread(h, 1, 32, f) != 32 ||
        std::memcmp(h, "PSAR", 4) || std::memcmp(h + 8, "zlib", 4) ||
        be(h + 16, 4) != 30 || (be(h + 28, 4) & 4))
        return nullptr;

    const u32 toc = (u32)be(h + 12, 4);
    const u32 count = (u32)be(h + 20, 4);
    const u32 block = (u32)be(h + 24, 4);
    if (block != 65536 || toc > (64u << 20) || 32 + (u64)count * 30 > toc) return nullptr;

    auto v = std::make_unique<ArchiveOverlay>();
    v->size = (u64)total_len;
    v->head.resize(toc);
    std::rewind(f);
    if (std::fread(v->head.data(), 1, toc, f) != toc) return nullptr;

    u8* e = v->head.data() + 32;
    u8* sizes = e + count * 30;
    const u32 blocks = (toc - 32 - count * 30) / 2;

    auto load = [&](const u8* t, std::vector<u8>& out) -> bool {
        u32 b = (u32)be(t + 16, 4);
        u64 left = be(t + 20, 5);
        const u64 at = be(t + 25, 5);
        out.clear();
        std::vector<u8> z;
        if (fseeko(f, (off_t)at, SEEK_SET) != 0) return false;
        for (; left; b++) {
            if (b >= blocks) return false;
            const u32 want = (u32)std::min<u64>(left, block);
            u32 n = (u32)be(sizes + b * 2, 2);
            if (!n) n = want;
            z.resize(n);
            if (std::fread(z.data(), 1, n, f) != n) return false;
            const size_t had = out.size();
            if (n > 1 && z[0] == 0x78) {
                if (!Inflate{ z.data(), z.data() + n, 0, 0, false, out }.run()) return false;
            } else {
                out.insert(out.end(), z.begin(), z.end());
            }
            if (out.size() - had != want) return false;
            left -= want;
        }
        return true;
    };

    std::vector<u8> names;
    if (!load(e, names)) return nullptr;

    std::vector<u16> added;
    auto store = [&](const u8* d, size_t len) {
        for (size_t o = 0; o < len; o += 65536) {
            const size_t n = std::min<size_t>(65536, len - o);
            if (n == 65536) {
                v->tail.insert(v->tail.end(), d + o, d + o + n);
                added.push_back(0);
                continue;
            }
            u32 s1 = 1, s2 = 0;
            for (size_t k = 0; k < n; k++) {
                s1 = (s1 + d[o + k]) % 65521;
                s2 = (s2 + s1) % 65521;
            }
            const u8 z[7] = { 0x78, 0x01, 1, (u8)n, (u8)(n >> 8), (u8)~n, (u8)(~n >> 8) };
            u8 sum[4];
            put(sum, 4, (s2 << 16) | s1);
            v->tail.insert(v->tail.end(), z, z + 7);
            v->tail.insert(v->tail.end(), d + o, d + o + n);
            v->tail.insert(v->tail.end(), sum, sum + 4);
            added.push_back((u16)(n + 11));
        }
    };

    const std::string all((const char*)names.data(), names.size());
    size_t p = 0;
    u32 changed = 0;
    for (u32 i = 1; i < count && p < all.size(); i++) {
        size_t q = all.find('\n', p);
        if (q == std::string::npos) q = all.size();
        std::string name = all.substr(p, q - p);
        p = q + 1;
        while (!name.empty() && (name.back() == '\r' || !name.back())) name.pop_back();

        auto ends = [&](const char* suf) {
            const size_t sl = std::strlen(suf);
            return name.size() >= sl && strcasecmp(name.c_str() + name.size() - sl, suf) == 0;
        };
        const Page* what = nullptr;
        for (const auto& pg : pages) {
            if (ends(pg.file)) { what = &pg; break; }
        }
        if (!what) continue;

        u8* t = e + i * 30;
        std::vector<u8> pd;
        if (!load(t, pd)) continue;
        as_updated(name, pd);
        std::string page((const char*)pd.data(), pd.size());
        if (!what->edit(page)) continue;
        if (page.size() % 65536 > 65000) page.append(65536 - page.size() % 65536 + 256, ' ');

        put(t + 16, 4, blocks + added.size());
        put(t + 20, 5, page.size());
        put(t + 25, 5, v->size + v->tail.size());
        store((const u8*)page.data(), page.size());
        changed++;
    }

    if (!changed) return nullptr;

    if (!added.empty()) {
        // The block-size table grows over the start of the data region, so relocate
        // only the few entries whose original offset overlaps the extended TOC.
        const u32 now = toc + (u32)added.size() * 2;
        for (u32 i = 0; i < count; i++) {
            u8* t = e + i * 30;
            const u64 at = be(t + 25, 5);
            u64 left = be(t + 20, 5), sz = 0;
            if (at >= now) continue;
            for (u32 b = (u32)be(t + 16, 4); left; b++) {
                if (b >= blocks) return nullptr;
                const u32 want = (u32)std::min<u64>(left, 65536);
                const u32 n = (u32)be(sizes + b * 2, 2);
                sz += n ? n : want;
                left -= want;
            }
            std::vector<u8> z((size_t)sz);
            if (fseeko(f, (off_t)at, SEEK_SET) != 0 || std::fread(z.data(), 1, z.size(), f) != z.size()) return nullptr;
            put(t + 25, 5, v->size + v->tail.size());
            v->tail.insert(v->tail.end(), z.begin(), z.end());
        }
        for (u16 n : added) {
            v->head.push_back((u8)(n >> 8));
            v->head.push_back((u8)n);
        }
        put(v->head.data() + 12, 4, now);
    }

    kz_log("fast boot: patched %u intro page(s) in %s (KZ_SLOW_START=1 to disable)",
           changed, file.filename().c_str());
    return v;
}

} // namespace

void ArchiveOverlay::apply(u64 at, u8* out, u64 n) const {
    if (at < head.size()) {
        std::memcpy(out, head.data() + at, (size_t)std::min<u64>(n, head.size() - at));
    }
    if (at + n > size) {
        const u64 from = std::max(at, size), o = from - size;
        if (o < tail.size()) {
            std::memcpy(out + (from - at), tail.data() + o,
                        (size_t)std::min<u64>(at + n - from, tail.size() - o));
        }
    }
}

const ArchiveOverlay* fast_boot_overlay(const std::filesystem::path& file) {
    static std::mutex m;
    static std::map<std::filesystem::path, std::unique_ptr<ArchiveOverlay>> known;
    std::lock_guard g(m);
    auto it = known.find(file);
    if (it == known.end()) it = known.emplace(file, build(file)).first;
    return it->second.get();
}

bool fast_boot_hides(const char* name) {
    if (!name) return false;
    std::string u(name);
    for (char& c : u) c = (char)std::toupper((unsigned char)c);
    std::lock_guard g(hidden_lock);
    return hidden.count(u) != 0;
}

std::string fast_boot_version_tag(const std::filesystem::path& file) {
    const ArchiveOverlay* o = fast_boot_overlay(file);
    if (!o) return "original";
    u64 h = 14695981039346656037ull;
    for (const auto* vec : { &o->head, &o->tail }) {
        for (u8 b : *vec) h = (h ^ b) * 1099511628211ull;
    }
    return std::to_string(h);
}
