#include <kz/ppu_ops.h>

extern const PPUFuncEntry KZ_SNIPPETS[];
static u32 exit_pc;
void kz_test_pc(PPUContext&, u32 pc) { exit_pc = pc; }

int main() {
    PPUContext ctx{};
    u8 mem[32]{};
    ctx.r[5] = 8;
    // li, addi, stw, lwz and a guaranteed tail call to the exit recorder.
    if (KZ_SNIPPETS[0].addr != 0x10000) return 1;
    KZ_SNIPPETS[0].fn(ctx, mem);
    if (exit_pc != 0x10010 || ctx.r[6] != 40 || mem[11] != 40 || mem[8]) return 2;

    // vaddubm: byte lanes wrap independently.
    for (int i = 0; i < 16; ++i) {
        ctx.v[2].b[i] = 250;
        ctx.v[3].b[i] = i;
    }
    if (KZ_SNIPPETS[1].addr != 0x10020) return 3;
    KZ_SNIPPETS[1].fn(ctx, mem);
    if (exit_pc != 0x10024) return 4;
    for (int i = 0; i < 16; ++i)
        if (ctx.v[1].b[i] != u8(250 + i)) return 5;
}
