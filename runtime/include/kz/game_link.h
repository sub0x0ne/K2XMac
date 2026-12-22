// The game module (k2xpc_game.dll, built from the player's EBOOT by the launcher) and the runtime (the exe) meet here.
// The runtime calls kz_game_link once, before anything runs: it hands over what the module needs from the exe that the
// module cannot import (the address of shared data), and receives the tables the recompilers wrote.
#pragma once
#include "base.h"

struct PPUContext; struct PPUFuncEntry; struct PPUImportEntry;
namespace kz { struct SpuProgram; }
using PPUFuncLinked = void(PPUContext& __restrict ctx, uint8_t* base);

// Changes whenever this description or the meaning of the generated code changes: the launcher rebuilds a module whose
// number differs, and the runtime refuses it.
constexpr uint32_t kGameLinkVersion = 2;

struct KzRuntimeLink {                     // from the runtime
    uint32_t version;
    void* res_table;                       // kz::res_table (reservation.h), one for both sides
    void (*res_wake)(void* word);
    void (*res_yield)();
};
struct KzGameInfo {                        // from the game module
    uint32_t version;
    const PPUFuncEntry* func_entries; uint32_t func_count;
    const PPUImportEntry* imports; uint32_t import_count;
    uint32_t text_begin, text_end;
    PPUFuncLinked*** func_table;           // where the module keeps its copy of kz_func_table: the runtime fills it in
    const kz::SpuProgram* const* spu_programs; uint32_t spu_program_count;
};

#if defined(__APPLE__) && defined(KZ_GAME_DLL)
extern "C" __attribute__((visibility("default"))) const KzGameInfo* kz_game_link(const KzRuntimeLink* rt);
#elif defined(KZ_GAME_DLL)
extern "C" __declspec(dllexport) const KzGameInfo* kz_game_link(const KzRuntimeLink* rt);
#else
extern "C" const KzGameInfo* kz_game_link(const KzRuntimeLink* rt);
#endif

#if defined(KZ_RUNTIME)
// The runtime reads the module's tables under their generated names
extern KzGameInfo kz_game;
#define kz_func_entries (kz_game.func_entries)
#define kz_func_count (kz_game.func_count)
#define kz_imports (kz_game.imports)
#define kz_import_count (kz_game.import_count)
#define kz_text_begin (kz_game.text_begin)
#define kz_text_end (kz_game.text_end)
#define kSpuPrograms (kz_game.spu_programs)
#define kSpuProgramCount (kz_game.spu_program_count)
#endif
