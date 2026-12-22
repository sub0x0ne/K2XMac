#include "spu.h"
#include <thread>

int main() {
    mem_init();
    const auto ea = mem_alloc(0x10000, 0x10000);
    if (!ea) return 1;
    auto* t = spu_new("integration");
    auto& c = t->c;
    c.mfc = {0x100, 0, ea, 128, 3};
    st32(g_mem + ea, 0x12345678);
    kz::spu_mfc_command(c, 0x40); // GET
    if (ls32(*t, 0x100) != 0x12345678) return 2;
    ls_w32(*t, 0x104, 9);
    kz::spu_mfc_command(c, 0x20); // PUT
    kz::spu_wrch(c, 22, 1 << 3);
    kz::spu_wrch(c, 23, 2);
    if (kz::spu_rdch(c, 24) != (1 << 3) || ld32(g_mem + ea + 4) != 9) return 3;
    ls_w32(*t, 0x10c, 123);
    kz::spu_transfer(c, 0x20);
    if (ld32(g_mem + ea + 12) != 123) return 13;
    st32(g_mem + ea + 12, 124);
    kz::spu_transfer(c, 0x40);
    if (ls32(*t, 0x10c) != 124) return 14;
    PPUContext p{};
    lwarx(p, g_mem, ea);
    kz::spu_mfc_command(c, 0xd0); // GETLLAR
    if (kz::spu_rdch(c, 27) != 4) return 4;
    ls_w32(*t, 0x108, 55);
    kz::spu_mfc_command(c, 0xb4); // PUTLLC invalidates PPU reservation
    if (kz::spu_rdch(c, 27) != 0 || ld32(g_mem + ea + 8) != 55) return 5;
    stwcx(p, g_mem, ea, 99);
    if (p.cr[2]) return 6;
    kz::spu_mfc_command(c, 0xd0);
    if (kz::spu_rdch(c, 27) != 4) return 7;
    lwarx(p, g_mem, ea);
    stwcx(p, g_mem, ea, 42);
    if (!p.cr[2]) return 8;
    kz::spu_mfc_command(c, 0xb4);
    if (kz::spu_rdch(c, 27) != 1 || ld32(g_mem + ea) != 42) return 9;
    spu_reset(*t);
    c.mfc = {0x100, 0, ea, 128, 3};
    kz::spu_mfc_command(c, 0xd0);
    kz::spu_wrch(c, 1, SPU_EV_LOCKLINE);
    std::thread notifier([&] {
        while (!(kz::res_word(ea).load() & kz::kResWaiters)) std::this_thread::yield();
        PPUContext worker{};
        lwarx(worker, g_mem, ea);
        stwcx(worker, g_mem, ea, 77);
    });
    auto event = kz::spu_rdch(c, 0);
    notifier.join();
    if (event != SPU_EV_LOCKLINE || ld32(g_mem + ea) != 77) return 12;
    std::thread writer([&] { sleep_us(1000); spu_mbox_push(*t, 0x9876); });
    auto value = kz::spu_rdch(c, 29);
    writer.join();
    if (value != 0x9876 || kz::spu_rchcnt(c, 29)) return 10;
    spu_delete(t);
    return mem_free(ea) ? 0 : 11;
}
