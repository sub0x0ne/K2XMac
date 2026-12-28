// How many processors the game may use: those of its affinity mask. Every decision about threads asks here.
// Tests: KZ_AFFINITY=hex mask (set at the start, main.cpp) keeps the game on some of them; KZ_CPUS=n says another number than there are.
#pragma once
unsigned cpu_count();
#ifdef __APPLE__
unsigned pcore_count();
#endif
