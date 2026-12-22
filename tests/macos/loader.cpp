#include "runtime.h"
#include <filesystem>
#include <cstdio>

int main(int argc, char** argv) {
    if (argc != 2 || !kz_game_attach(L"/nonexistent/kz-test.dylib")) return 1;
    const auto path = std::filesystem::path(argv[1]).wstring();
    if (auto error = kz_game_attach(path.c_str())) {
        std::fprintf(stderr, "%s\n", error);
        return 2;
    }
    if (!kz_func_table || *kz_game.func_table != kz_func_table || kz_func_count != 2 ||
        !kz_func_table[0] || kz_func_table[1] || !kz_func_table[8]) return 3;
    PPUContext c{};
    alignas(16) u8 data[16]{};
    kz_func_table[0](c, data);
    if (c.lr != 0x10010 || c.r[6] != 40 || data[3] != 40) return 4;
    if (!kz_game_attach(path.c_str())) return 5;
}
