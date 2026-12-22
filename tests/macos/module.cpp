// Metadata for synthetic PPU snippets. No title code or data.
#include <kz/ppu_context.h>
#include <kz/spu_context.h>
#ifdef KZ_RUNTIME_FIXTURE
const u32 kz_func_count = 5, kz_text_begin = 0x10000, kz_text_end = 0x100a0;
const PPUImportEntry kz_imports[] = {{"sysPrxForUser", 0x350D454E, 0, 0},
#ifdef KZ_MISSING_IMPORT
    {"test", 0xdeadbeef, 0, 0},
#endif
};
const u32 kz_import_count = sizeof(kz_imports) / sizeof(*kz_imports);
#else
const u32 kz_func_count = 2, kz_text_begin = 0x10000, kz_text_end = 0x10024;
const PPUImportEntry kz_imports[] = {{}};
const u32 kz_import_count = 0;
#endif
namespace kz {
const SpuProgram* const kSpuPrograms[] = {nullptr};
const uint32_t kSpuProgramCount = 0;
}
void kz_test_pc(PPUContext& c, u32 pc) { c.lr = pc; }
