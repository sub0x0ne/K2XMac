#include "../cpus.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#else
#include <thread>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#endif
#include <algorithm>
#include <cstdlib>
unsigned cpu_count() {
    static const unsigned n = [] {
#ifdef _WIN32
        if (const char* e = getenv("KZ_AFFINITY")) if (DWORD_PTR m = (DWORD_PTR)strtoull(e, nullptr, 16)) SetProcessAffinityMask(GetCurrentProcess(), m);
        if (const char* e = getenv("KZ_CPUS")) if (int v = atoi(e); v > 0) return (unsigned)v;
        DWORD_PTR p = 0, s = 0; GetProcessAffinityMask(GetCurrentProcess(), &p, &s); unsigned c = (unsigned)__popcnt64(p); return c ? c : 1u;
#else
        if (const char* e = getenv("KZ_CPUS")) if (int v = atoi(e); v > 0) return (unsigned)v;
        unsigned c = std::thread::hardware_concurrency(); return c ? c : 1u;
#endif
    }();
    return n;
}
#ifdef __APPLE__
unsigned pcore_count() {
    static const unsigned p = [] {
        uint32_t n = 0;
        size_t sz = sizeof(n);
        if (sysctlbyname("hw.perflevel0.physicalcpu", &n, &sz, nullptr, 0) == 0 && n > 0)
            return unsigned(n);
        return cpu_count();
    }();
    return std::min(p, cpu_count());
}
#endif
