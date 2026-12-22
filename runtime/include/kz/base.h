// Shared by the runtime and the game code. The game code is built on the player's PC by the launcher (K2XPC), with clang's own
// headers only (no C or C++ library; -D__MM_MALLOC_H keeps out the one clang header that wants one): these headers use compiler
// built-ins instead of <cmath>, <bit> or <atomic>. The build stays hosted, so that clang treats _setjmp as the library's (it passes
// the frame Microsoft's longjmp unwinds to, and knows the call returns twice); -ffreestanding would lose that.
//   KZ_RUNTIME   the runtime (the exe, and the test programs)
//   KZ_GAME_DLL  the game module, a DLL without a C library that calls into the exe
#pragma once
#include <stdint.h>
#include <stddef.h>
#if defined(__APPLE__) && defined(__aarch64__)
#define SIMDE_ENABLE_NATIVE_ALIASES
#include <simde/x86/avx2.h>
#include <simde/x86/fma.h>
#define _MM_ROUND_NEAREST SIMDE_MM_ROUND_NEAREST
#define _MM_ROUND_TOWARD_ZERO SIMDE_MM_ROUND_TOWARD_ZERO
#define _MM_ROUND_UP SIMDE_MM_ROUND_UP
#define _MM_ROUND_DOWN SIMDE_MM_ROUND_DOWN
#include "arm_fp.h"
#else
#include <immintrin.h>
#endif

// The runtime's functions the game code calls: exported by the exe, imported by the game module
#if defined(__APPLE__)
#define KZ_RT __attribute__((visibility("default")))
#elif defined(KZ_GAME_DLL)
#define KZ_RT __declspec(dllimport)
#elif defined(KZ_RUNTIME)
#define KZ_RT __declspec(dllexport)
#else
#define KZ_RT
#endif
#if defined(__APPLE__) && defined(KZ_GAME_DLL)
#define PPU_ORIG(name) extern "C" __attribute__((visibility("default"))) void name(PPUContext& ctx, u8* base)
#else
#define PPU_ORIG(name) PPU_FUNC(name)
#endif

#if __has_include(<setjmp.h>)
#include <setjmp.h>
#else
// The layout and call of the Microsoft x64 C library's (16 blocks of 16 bytes); clang passes the frame itself, as for its own header.
struct alignas(16) KzJumpBlock { unsigned long long part[2]; };
typedef KzJumpBlock jmp_buf[16];
extern "C" int __cdecl _setjmp(jmp_buf);
#endif
