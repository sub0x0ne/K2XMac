// Boundary between the command-queue reader (gcm.cpp) and the renderer.
#pragma once
#include <atomic>
#include "runtime.h"
u32 gcm_io_to_ea(u32 io_offset);       // 0 when unmapped
u32 gcm_local(u32 offset);             // video memory offset -> guest address
u32 gcm_report_ea(u32 dma, u32 offset); // where a GPU report goes
u64 gcm_time_ns();                     // GPU timestamp clock
u64 gcm_flips();
void input_soon();                       // gcm.cpp: just-in-time frame start wait (Reflex-style input delay reduction)
bool movie_video_active();             // codecs.cpp: pre-rendered FMV decoder is actively playing
void gcm_report();                     // method histogram, for diagnosis
u32 native_descriptor(PPUFunc* f);     // guest-callable descriptor for a native function

// Renderer side. All are called on the command-queue thread.
void rsx_init();
void rsx_method(u32 method, u32 value);
void rsx_sync();                       // everything submitted so far must be visible to the CPU before this returns
void rsx_flip(u32 offset, u32 pitch, u32 width, u32 height);
void rsx_tick(int why);                // see rsx_backend.h: the queue idles, has new commands, or passed a semaphore
// KZ_TIMELINE=flip: logs what the graphics queue waited for during the 6 frames after that flip. Values are shown as they are.
void timeline(const char* what, u32 a = 0, u32 b = 0);
void rsx_report_wait(u32 ea);                       // gpu/state.cpp: until the pixel count of the report at this address has arrived
inline std::atomic<bool> gcm_job_wait;   // the queue waits for commands that a job has to write
inline std::atomic<u32> gcm_gpu_frame_us{ 0 }; // recent GPU frame execution / wait time in us, for JIT pacing
inline std::atomic<u64> gcm_gpu_flip_seq{ 0 }; // incremented on each renderer flip
void rsx_methods(u32 m, const u32* be, u32 n, bool same); // the same for a whole packet
bool rsx_release(u32 ea, u32 value);   // false: nothing is outstanding, the caller stores the label; true: the renderer will, in order
bool rsx_aside_begin(const u32* pairs, u32 count); void rsx_aside_play(bool begin); // see gcm.cpp, "the end of a frame, set aside"
void rsx_report();                     // diagnosis at exit
void rsx_discard(u32 ea, u32 size);    // guest memory was released; any thread
