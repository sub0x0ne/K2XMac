#include "runtime.h"
#include <dlfcn.h>
#include <filesystem>
#include <memory>
#include <new>

KzGameInfo kz_game{};
PPUFunc** kz_func_table = nullptr;
static void* kz_game_image = nullptr;

PPUFunc* kz_game_orig(const char* name) {
    return kz_game_image ? reinterpret_cast<PPUFunc*>(dlsym(kz_game_image, name)) : nullptr;
}
PPUFunc* kz_game_sub(u32 addr) {
    if (!kz_func_table || addr < kz_text_begin || addr >= kz_text_end || (addr & 3)) return nullptr;
    return kz_func_table[(addr - kz_text_begin) / 4];
}

// Startup only. The table and the image it refers to live for the process lifetime.
const char* kz_game_attach(const wchar_t* module) {
    if (kz_func_table) return "a module is already attached";
    std::unique_ptr<void, decltype(&dlclose)> image(nullptr, dlclose);
    if (module) {
        image.reset(dlopen(std::filesystem::path(module).c_str(), RTLD_NOW | RTLD_LOCAL));
        if (!image) return dlerror();
    }
    auto link = reinterpret_cast<decltype(&kz_game_link)>(
        dlsym(module ? image.get() : RTLD_DEFAULT, "kz_game_link"));
    if (!link) return "missing kz_game_link";
    const KzRuntimeLink rt{kGameLinkVersion, kz::res_table,
        reinterpret_cast<void (*)(void*)>(kz::res_wake), kz::res_yield};
    const auto* g = link(&rt);
    if (!g || g->version != kGameLinkVersion) return "incompatible module version";
    if (!g->func_table || !g->func_entries || g->text_end <= g->text_begin ||
        ((g->text_begin | g->text_end) & 3)) return "invalid module layout";
    const auto count = (g->text_end - g->text_begin) / 4;
    if (g->func_count > count) return "invalid function count";
    std::unique_ptr<PPUFunc*[]> table(new (std::nothrow) PPUFunc*[count]{});
    if (!table) return "out of memory";
    for (u32 i = 0; i < g->func_count; ++i) {
        const auto& entry = g->func_entries[i];
        if (!entry.fn || (entry.addr & 3) || entry.addr < g->text_begin || entry.addr >= g->text_end)
            return "invalid function entry";
        auto& slot = table[(entry.addr - g->text_begin) / 4];
        if (slot) return "duplicate function entry";
        slot = entry.fn;
    }
    kz_game = *g;
    *g->func_table = kz_func_table = table.release();
    kz_game_image = image.release();
    return nullptr;
}
