#include "spurs.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <thread>

static std::atomic<unsigned> phase;
static u32 work(kz::SpuContext& c, u8*, u32) {
    volatile u32 local = 42;
    phase = 1;
    c.r[3] = kz::spu_pref(1); // yield this task with its stack live
    kz::spu_extern_branch(c, TASK_SYSCALL);
    if (local != 42 || kz::spu_word0(c.r[3]) != 0) std::abort();
    phase = 2;
    return TASK_RETURN;
}
static void call(const char* name, std::initializer_list<u64> args) {
    auto fn = import_lookup(name);
    if (!fn) { std::fprintf(stderr, "missing %s\n", name); std::exit(2); }
    PPUContext c{};
    std::copy(args.begin(), args.end(), c.r + 3);
    fn(c, g_mem);
    if (c.r[3]) { std::fprintf(stderr, "%s: %08x\n", name, u32(c.r[3])); std::exit(3); }
}
int main() {
    mem_init();
    constexpr u32 s = 0x20000, attr = 0x21000, ts = 0x22000, prio = 0x24000;
    constexpr u32 elf = 0x25000, save = 0x26000, pattern = 0x27000;
    mem_commit(s, 0x10000);
    const u16 index[] = {1};
    const kz::SpuFn fns[] = {work};
    const kz::SpuProgram task{"test", "", 0, LS_IMAGE, 16, 16, LS_IMAGE, 0, {42}, LS_IMAGE, 1, index, fns};
    const kz::SpuProgram* programs[] = {&task};
    kz_game.spu_programs = programs; kz_game.spu_program_count = 1;
    auto* e = g_mem + elf;
    st32(e, 0x7F454C46); e[4] = 1; e[5] = 2; st16(e+18, 23);
    st32(e+24, LS_IMAGE); st32(e+28, 52); st16(e+42, 32); st16(e+44, 1);
    st32(e+52, 1); st32(e+56, 96); st32(e+60, LS_IMAGE); st32(e+68, 16); st32(e+72, 16);
    std::memcpy(e+96, task.guid, 16);
    std::memset(g_mem+prio, 1, 8);
    call("_cellSpursAttributeInitialize", {attr, 1, 0, 2, 100, 100, 0});
    call("cellSpursInitializeWithAttribute", {s, attr});
    call("_cellSpursTasksetAttributeInitialize", {attr, 1, 0, 0, prio, 2});
    call("cellSpursCreateTasksetWithAttribute", {s, ts, attr});
    call("cellSpursCreateTask", {ts, 0, elf, save, 0x400, pattern, 0});
    while (phase != 2) std::this_thread::yield();
    call("cellSpursShutdownTaskset", {ts});
    call("cellSpursJoinTaskset", {ts});
    call("cellSpursFinalize", {s});
    return find_inst(s) ? 4 : 0;
}
