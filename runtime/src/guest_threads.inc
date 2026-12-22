// Shared thread registry, guest ABI and stack layout. Included by each host runtime.
// Thread stacks and TLS live outside the game's memory budget, as they do on the console.
static std::atomic<u32> stack_top{ 0xD0000000 };
static u32 stack_alloc(u32 n) {
    if (!n || n > 0x10000000) kz_fatal(nullptr, "invalid guest stack size");
    n = (n + 0xFFFF) & ~0xFFFFu;
    u32 a = stack_top.fetch_add(n + 0x10000); // unmapped gap between stacks
    if (a >= 0xDFFF0000 || n > 0xE0000000 - a) kz_fatal(nullptr, "out of guest stack space");
    mem_commit(a, n); return a;
}

// ---- TLS
static u32 tls_image, tls_filesz, tls_memsz;
void tls_configure(u32 i, u32 f, u32 m) {
    if (f > m || m > 0x10000000 - 0x30 || u64(i) + f > (1ull << 32))
        kz_fatal(nullptr, "invalid TLS image");
    tls_image = i; tls_filesz = f; tls_memsz = m;
}
u32 tls_create() {
    u32 a = stack_alloc(tls_memsz + 0x30);
    memcpy(g_mem + a + 0x30, g_mem + tls_image, tls_filesz);
    return a + 0x30 + 0x7000; // PPC64 ELF TLS bias
}

// ---- threads
static std::atomic<u32> next_thread{ 0x1000001 };
static std::mutex threads_lock;
static std::map<u64, GuestThread*> threads; // entries are kept for the life of the process
GuestThread* thread_self() { return tl_thread; }
GuestThread* thread_main() { std::lock_guard g(threads_lock); for (auto& [id, t] : threads) if (t->name == "main") return t; return nullptr; }
GuestThread* thread_find(u64 id) { std::lock_guard g(threads_lock); auto i = threads.find(id); return i == threads.end() ? nullptr : i->second; }

GuestThread* thread_new(u32 opd, u64 arg, s32 prio, u32 stack, const char* name, bool joinable) {
    auto* t = new GuestThread;
    t->id = next_thread++; t->opd = opd; t->arg = arg; t->prio = prio; t->name = name ? name : ""; t->joinable = joinable;
    t->stack_size = std::max(stack, 0x4000u); t->stack = stack_alloc(t->stack_size);
    PPUContext& c = t->ctx;
    c.thread = t;
    c.r[1] = t->stack + ((t->stack_size + 0xFFFF) & ~0xFFFFu) - 0x200;
    c.r[3] = arg;
    if (tls_memsz) c.r[13] = tls_create();
    { std::lock_guard g(threads_lock); threads[t->id] = t; }
    return t;
}

// ---- dispatch
void guest_call(PPUContext& ctx, u32 opd) {
    u32 code = ld32(g_mem + opd); u64 toc = ctx.r[2];
    ctx.r[2] = ld32(g_mem + opd + 4);
    u8* base = g_mem; KZ_CALL_INDIRECT(0, code);
    ctx.r[2] = toc;
}
