// The RSX as seen through its methods. Numbers are the hardware's: class NV4097 on subchannel 0 and the two-dimensional classes.
#pragma once
#include "memory.h"
#include "methods.h"

namespace rsx {
constexpr u32 LOCAL_EA = 0xC0000000;
u32 dma_ea(u32 dma, u32 offset, const char* what);                     // FEED0000 video memory, FEED0001 main memory; unmapped or unknown is fatal
void aside_write(u32 ea, u32 size, const char* what);                  // call before a transfer writes guest memory: see "the end of a frame, set aside" in state.cpp
void guest_write(u32 ea, u32 size);                                    // call before the renderer itself writes guest memory
bool transfer_method(u32 m, u32 v, bool run = true);                                  // transfer.cpp: the classes on subchannels 1 to 6; false when unknown

struct FrameStats { u32 draws, clears, passes, batches; u64 decode_ns; };
extern FrameStats frame_stats;

struct VulkanOptions { bool window = true, validate = false, load_programs = true; std::string cache_dir; u32 height = 720, width = 0; };                              // height: lines of the internal resolution
void backend_start(const VulkanOptions& o);                            // what rsx_init does, with explicit options; for tools and tests
void backend_method(u32 m, u32 v);
void backend_sync();
void backend_set_register(u32 m, u32 v);                               // stores a register without triggering anything
bool backend_is_trigger(u32 m);
void backend_flip(u32 offset, u32 pitch, u32 w, u32 h);
void backend_tick(int why);
void backend_report();
void backend_wait();                                                   // the GPU has finished everything
}
