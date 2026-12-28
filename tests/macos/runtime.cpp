#include "runtime.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)
static std::atomic<int> entered, passed;
static std::atomic<bool> locked, timed_out;
constexpr u32 mutex_addr = 0x20200, attr = 0x20300;
static constexpr u32 opd = 0x20000, image = 0x20100;
static PPU_FUNC(run) {
    auto* self = thread_self();
    REQUIRE(self && self == ctx.thread && thread_find(self->id) == self);
    REQUIRE(ctx.r[2] == 0x1234 && ctx.r[1] > self->stack);
    const auto arg = ctx.r[3];
    u8* tls = base + ctx.r[13] - 0x7000;
    REQUIRE(ld32(tls) == 0xfeedbeef && !ld32(tls + 4));
    st32(tls, arg);
    ++entered;
    ctx.r[11] = 147;
    kz_syscall(ctx, base);
    REQUIRE(ctx.r[3] == 79800000);
    ++passed;
    ctx.r[3] = self->id;
    ctx.r[11] = 44;
    kz_syscall(ctx, base);
    REQUIRE(u32(ctx.r[3]) == EDEADLK_);
    ctx.r[3] = ctx.r[13] - 0x7000 + 8;
    kz_import(ctx, base, 0);
    REQUIRE(ld64(tls + 8) == self->id && !ctx.r[3]);
    auto mutex_call = [&](const char* name, u64 timeout) {
        ctx.r[3] = mutex_addr; ctx.r[4] = timeout;
        import_lookup(name)(ctx, base);
        return u32(ctx.r[3]);
    };
    if (arg == 1) {
        st32(base + attr + 4, 0x20);
        REQUIRE(mutex_call("sys_lwmutex_create", attr) == OK);
        REQUIRE(mutex_call("sys_lwmutex_lock", 0) == OK);
        locked.store(true); locked.notify_all();
        timed_out.wait(false);
        sleep_us(1000);
        REQUIRE(mutex_call("sys_lwmutex_unlock", 0) == OK);
    } else {
        locked.wait(false);
        REQUIRE(mutex_call("sys_lwmutex_lock", 500) == ETIMEDOUT_);
        timed_out.store(true); timed_out.notify_all();
        REQUIRE(mutex_call("sys_lwmutex_lock", 0) == OK);
        REQUIRE(mutex_call("sys_lwmutex_unlock", 0) == OK);
        REQUIRE(mutex_call("sys_lwmutex_destroy", 0) == OK);
    }
    ctx.r[11] = 141; ctx.r[3] = 100;
    kz_syscall(ctx, base);
    REQUIRE(!ctx.r[3] && ld32(tls) == arg);
    if (arg == 2) { ctx.r[11] = 41; ctx.r[3] = 0x100000002ull; kz_syscall(ctx, base); std::abort(); }
    ctx.r[3] = arg;
}
static std::atomic<u32> stress_counter{0};
constexpr u32 stress_mtx = 0x20400, stress_attr = 0x20480;
static PPU_FUNC(stress_run) {
    auto mcall = [&](const char* name, u64 a1) {
        ctx.r[3] = stress_mtx; ctx.r[4] = a1;
        import_lookup(name)(ctx, base);
        return u32(ctx.r[3]);
    };
    for (int i = 0; i < 2000; ++i) {
        REQUIRE(mcall("sys_lwmutex_lock", 0) == OK);
        const u32 v = stress_counter.load(std::memory_order_relaxed);
        stress_counter.store(v + 1, std::memory_order_relaxed);
        REQUIRE(mcall("sys_lwmutex_unlock", 0) == OK);
    }
    ctx.r[3] = 0;
}
int main() {
    mem_init();
    mem_commit(opd, 0x10000);
    st32(g_mem + opd, 0x10000); st32(g_mem + opd + 4, 0x1234);
    st32(g_mem + image, 0xfeedbeef);
    tls_configure(image, 4, 32);
    PPUFunc* table[] = {run};
    const PPUImportEntry imports[] = {{"sysPrxForUser", 0x350D454E, 0, 0}};
    kz_game.imports = imports; kz_game.import_count = 1;
    kz_game.text_begin = 0x10000; kz_game.text_end = 0x10004;
    kz_func_table = table;
    kz_clock_stop(true);
    const auto us = kz_guest_us(), ticks = kz_timebase();
    sleep_us(2000);
    REQUIRE(kz_guest_us() == us && kz_timebase() == ticks);
    kz_clock_stop(false);
    sleep_us(2000);
    REQUIRE(kz_guest_us() >= us + 1900 && kz_timebase() > ticks);
    kz_freeze(true);
    auto* a = thread_new(opd, 1, 1000, 0x10000, "main", true);
    auto* b = thread_new(opd, 2, 1000, 0x10000, "worker", true);
    REQUIRE(a->ctx.r[13] != b->ctx.r[13] && a->stack != b->stack);
    thread_start(a); thread_start(b);
    while (entered != 2) std::this_thread::yield();
    sleep_us(1000);
    REQUIRE(!passed && !thread_self());
    kz_freeze(false);
    REQUIRE(thread_join(a) == OK && a->exit_code == 1 && !a->ctx.r[2]);
    REQUIRE(thread_join(b) == OK && b->exit_code == 0x100000002ull);
    REQUIRE(thread_join(a) == EINVAL_ && passed == 2);
    REQUIRE(ld32(g_mem + image) == 0xfeedbeef);

    // Contended lwmutex stress test: 4 guest threads locking/unlocking a shared counter
    // to verify the uncontended fast path + waiter-count wakeup never lose a wakeup.
    constexpr u32 stress_opd = 0x20020;
    static PPUFunc* table2[] = {run, stress_run};
    kz_func_table = table2;
    kz_game.text_end = 0x10008;
    st32(g_mem + stress_opd, 0x10004); st32(g_mem + stress_opd + 4, 0x1234);
    st32(g_mem + stress_attr + 4, 0x20);
    {
        PPUContext init_ctx{};
        init_ctx.r[3] = stress_mtx; init_ctx.r[4] = stress_attr;
        import_lookup("sys_lwmutex_create")(init_ctx, g_mem);
        REQUIRE(u32(init_ctx.r[3]) == OK);
    }
    decltype(a) workers[4];
    for (int i = 0; i < 4; ++i) {
        workers[i] = thread_new(stress_opd, u64(i), 1001, 0x10000, "lwstress", true);
        thread_start(workers[i]);
    }
    // Concurrently read kz_guest_us() across clock stop/resume to verify seqlock monotonicity.
    std::atomic<bool> stop_clock_test{false};
    std::thread reader([&] {
        u64 prev = kz_guest_us();
        while (!stop_clock_test.load(std::memory_order_relaxed)) {
            const u64 cur = kz_guest_us();
            REQUIRE(cur >= prev);
            prev = cur;
        }
    });
    for (int i = 0; i < 10; ++i) {
        kz_clock_stop(true);
        sleep_us(200);
        kz_clock_stop(false);
        sleep_us(200);
    }
    stop_clock_test.store(true, std::memory_order_relaxed);
    reader.join();
    for (int i = 0; i < 4; ++i) REQUIRE(thread_join(workers[i]) == OK && workers[i]->exit_code == 0);
    REQUIRE(stress_counter.load() == 8000);
    {
        PPUContext fin_ctx{};
        fin_ctx.r[3] = stress_mtx;
        import_lookup("sys_lwmutex_destroy")(fin_ctx, g_mem);
        REQUIRE(u32(fin_ctx.r[3]) == OK);
    }
}
