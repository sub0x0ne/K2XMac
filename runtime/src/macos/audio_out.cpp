// CoreAudio (DefaultOutput AudioUnit) backend for cellAudio.
// A dedicated high-priority producer thread fetches 256-frame blocks at 48 kHz from the guest
// mixer, folds channels and applies the soft limiter, and pushes them into a lock-free SPSC ring
// buffer drained by CoreAudio's real-time render callback (zero locks or allocations on the RT
// thread). BlockClock smoothly locks the producer rate to the hardware device clock.
// Without an audio device (or when KZ_AUDIO_NULL=1 is set), the clock keeps running silently.
#include "audio_out.h"
#include "runtime.h"
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

static constexpr float M3 = 0.70710678f;

void mix_down(const float* bus, int channels, Downmix dm, int device, float* out, int frames) {
    for (int i = 0; i < frames; ++i, bus += BUS, out += device) {
        float c[BUS]{};
        int cc = channels;
        if (dm == Downmix::stereo || cc == 2) {
            c[0] = bus[0] + M3 * (bus[2] + bus[4] + bus[6]);
            c[1] = bus[1] + M3 * (bus[2] + bus[5] + bus[7]);
            cc = 2;
        } else if (cc == 6 || dm == Downmix::surround) {
            std::copy_n(bus, 6, c);
            if (dm == Downmix::surround) {
                c[4] += M3 * bus[6];
                c[5] += M3 * bus[7];
            }
            cc = 6;
        } else {
            std::copy_n(bus, BUS, c);
        }
        std::fill_n(out, device, 0.0f);
        if (device == 1) {
            out[0] = 0.5f * (c[0] + c[1]) + M3 * c[2] + 0.5f * M3 * (c[4] + c[5] + c[6] + c[7]);
            continue;
        }
        out[0] = c[0];
        out[1] = c[1];
        if (cc == 2) continue;
        if (device < 6) {
            out[0] += M3 * c[2];
            out[1] += M3 * c[2];
            const float l = M3 * (c[4] + c[6]);
            const float r = M3 * (c[5] + c[7]);
            if (device >= 4) {
                out[2] = l;
                out[3] = r;
            } else {
                out[0] += l;
                out[1] += r;
            }
            continue;
        }
        out[2] = c[2];
        out[3] = c[3];
        out[4] = c[4];
        out[5] = c[5];
        if (device >= 8) {
            // Console order: L R C LFE Ls Rs Lb Rb; standard 7.1 order swaps back and side.
            out[4] = c[6];
            out[5] = c[7];
            out[6] = c[4];
            out[7] = c[5];
        } else if (cc == 8) {
            out[4] += M3 * c[6];
            out[5] += M3 * c[7];
        }
    }
}

void Limiter::run(float* s, int frames, int ch) {
    float peak = 0;
    for (int i = 0; i < frames * ch; ++i) {
        float a = std::fabs(s[i]);
        if (!(a < 1e6f)) { s[i] = 0; a = 0; }
        peak = std::max(peak, a);
    }
    const float want = peak > 1.0f ? 1.0f / peak : 1.0f;
    const float from = gain;
    const float to = want < from ? want : std::min(want, from + (1.0f - from) * 0.027f + 1e-4f);
    if (from == 1.0f && to == 1.0f) return;
    const int ramp = want < from ? 32 : frames;
    for (int f = 0; f < frames; ++f) {
        const float g = f < ramp ? from + (to - from) * (f + 1) / ramp : to;
        for (int c = 0; c < ch; ++c)
            s[f * ch + c] = std::clamp(s[f * ch + c] * g, -1.0f, 1.0f);
    }
    gain = to;
}

double BlockClock::advance(double buffered, double target) {
    constexpr double nominal = double(BLOCK) / RATE;
    if (!primed) { level = buffered; primed = true; }
    level += (buffered - level) * 0.01;
    const double e = std::clamp((level - target) / RATE, -0.02, 0.02);
    const double p = nominal * (1.0 + std::clamp(e * 0.5, -0.005, 0.005));
    next += p;
    return p;
}

namespace {
bool silent_env() {
    const char* e = std::getenv("KZ_AUDIO_NULL");
    return e && *e == '1';
}

int query_default_channels() {
    if (silent_env()) return 2;
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    AudioObjectPropertyAddress addr{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, nullptr, &size, &dev) != noErr ||
        dev == kAudioObjectUnknown)
        return 2;
    AudioObjectPropertyAddress cfg_addr{
        kAudioDevicePropertyStreamConfiguration,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyDataSize(dev, &cfg_addr, 0, nullptr, &size) != noErr || size == 0)
        return 2;
    std::vector<u8> raw(size);
    auto* list = reinterpret_cast<AudioBufferList*>(raw.data());
    if (AudioObjectGetPropertyData(dev, &cfg_addr, 0, nullptr, &size, list) != noErr)
        return 2;
    UInt32 total = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i)
        total += list->mBuffers[i].mNumberChannels;
    return total >= 8 ? 8 : total >= 6 ? 6 : 2;
}

// Single-producer, single-consumer lock-free ring buffer of interleaved float frames.
struct PcmRing {
    static constexpr u32 CAP = 16384; // power of two (~341 ms at 48 kHz)
    static constexpr u32 MASK = CAP - 1;
    std::vector<float> buf;
    int ch = 2;
    std::atomic<u64> rpos{0};
    std::atomic<u64> wpos{0};
    std::atomic<u64> underruns{0};
    std::atomic<u32> last_cb_frames{512};
    std::atomic<u32> peak_cb_frames{512};

    void init(int channels) {
        ch = channels;
        buf.assign(size_t(CAP) * ch, 0.0f);
        rpos.store(0, std::memory_order_relaxed);
        wpos.store(0, std::memory_order_relaxed);
        underruns.store(0, std::memory_order_relaxed);
        last_cb_frames.store(512, std::memory_order_relaxed);
        peak_cb_frames.store(512, std::memory_order_relaxed);
    }
    u32 buffered() const {
        const u64 w = wpos.load(std::memory_order_acquire);
        const u64 r = rpos.load(std::memory_order_acquire);
        return w > r ? u32(w - r) : 0;
    }
    bool write(const float* src, u32 frames) {
        const u64 w = wpos.load(std::memory_order_relaxed);
        const u64 r = rpos.load(std::memory_order_acquire);
        if (w - r + frames > CAP) return false;
        const u32 start = u32(w & MASK);
        const u32 first = std::min(frames, CAP - start);
        const u32 second = frames - first;
        if (src) {
            std::memcpy(buf.data() + size_t(start) * ch, src, size_t(first) * ch * sizeof(float));
            if (second) std::memcpy(buf.data(), src + size_t(first) * ch, size_t(second) * ch * sizeof(float));
        } else {
            std::memset(buf.data() + size_t(start) * ch, 0, size_t(first) * ch * sizeof(float));
            if (second) std::memset(buf.data(), 0, size_t(second) * ch * sizeof(float));
        }
        wpos.store(w + frames, std::memory_order_release);
        return true;
    }
    u32 read_rt(float* dst, u32 frames) {
        last_cb_frames.store(frames, std::memory_order_relaxed);
        u32 prev = peak_cb_frames.load(std::memory_order_relaxed);
        while (frames > prev && !peak_cb_frames.compare_exchange_weak(prev, frames, std::memory_order_relaxed)) {}
        const u64 r = rpos.load(std::memory_order_relaxed);
        const u64 w = wpos.load(std::memory_order_acquire);
        const u64 avail = w > r ? w - r : 0;
        const u32 take = u32(std::min<u64>(avail, frames));
        if (take) {
            const u32 start = u32(r & MASK);
            const u32 first = std::min(take, CAP - start);
            const u32 second = take - first;
            std::memcpy(dst, buf.data() + size_t(start) * ch, size_t(first) * ch * sizeof(float));
            if (second) std::memcpy(dst + size_t(first) * ch, buf.data(), size_t(second) * ch * sizeof(float));
            rpos.store(r + take, std::memory_order_release);
        }
        if (take < frames) {
            std::memset(dst + size_t(take) * ch, 0, size_t(frames - take) * ch * sizeof(float));
            underruns.fetch_add(1, std::memory_order_relaxed);
        }
        return take;
    }
};

struct CoreAudioDevice {
    AudioUnit unit = nullptr;
    PcmRing ring;
    int ch = 2;
    double latency = 0.0;
    bool open_ok = false;

    static OSStatus render_cb(void* ref, AudioUnitRenderActionFlags* flags,
                              const AudioTimeStamp*, UInt32, UInt32 frames,
                              AudioBufferList* io) {
        auto* self = static_cast<CoreAudioDevice*>(ref);
        if (!io || io->mNumberBuffers == 0 || !io->mBuffers[0].mData) return noErr;
        auto* out = static_cast<float*>(io->mBuffers[0].mData);
        const u32 bytes_per_frame = u32(self->ch) * sizeof(float);
        const u32 cap_frames = bytes_per_frame ? io->mBuffers[0].mDataByteSize / bytes_per_frame : 0;
        const u32 n = std::min<u32>(frames, cap_frames);
        const u32 take = self->ring.read_rt(out, n);
        if (take == 0 && flags)
            *flags |= kAudioUnitRenderAction_OutputIsSilence;
        return noErr;
    }

    bool open(int wanted_ch) {
        close();
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Output;
        desc.componentSubType = kAudioUnitSubType_DefaultOutput;
        desc.componentManufacturer = kAudioUnitManufacturer_Apple;
        AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
        if (!comp) return false;
        if (AudioComponentInstanceNew(comp, &unit) != noErr || !unit) {
            unit = nullptr;
            return false;
        }
        auto try_format = [&](int channels) -> bool {
            AudioStreamBasicDescription fmt{};
            fmt.mSampleRate = double(RATE);
            fmt.mFormatID = kAudioFormatLinearPCM;
            fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
            fmt.mBitsPerChannel = 32;
            fmt.mChannelsPerFrame = UInt32(channels);
            fmt.mFramesPerPacket = 1;
            fmt.mBytesPerFrame = UInt32(channels) * sizeof(float);
            fmt.mBytesPerPacket = fmt.mBytesPerFrame;
            return AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                                        kAudioUnitScope_Input, 0, &fmt, sizeof(fmt)) == noErr;
        };
        ch = (wanted_ch == 8 || wanted_ch == 6) ? wanted_ch : 2;
        if (!try_format(ch)) {
            ch = 2;
            if (!try_format(2)) { close(); return false; }
        }
        ring.init(ch);
        // Allow CoreAudio / AUHAL sample-rate conversion (e.g. 44.1 kHz / Bluetooth outputs) to
        // request larger slices without failing initialization or truncating buffers.
        UInt32 max_frames = 4096;
        AudioUnitSetProperty(unit, kAudioUnitProperty_MaximumFramesPerSlice,
                             kAudioUnitScope_Global, 0, &max_frames, sizeof(max_frames));
        AURenderCallbackStruct cb{ render_cb, this };
        if (AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback,
                                 kAudioUnitScope_Input, 0, &cb, sizeof(cb)) != noErr ||
            AudioUnitInitialize(unit) != noErr) {
            close();
            return false;
        }
        Float64 lat = 0.0;
        UInt32 lat_size = sizeof(lat);
        if (AudioUnitGetProperty(unit, kAudioUnitProperty_Latency,
                                 kAudioUnitScope_Global, 0, &lat, &lat_size) == noErr && lat >= 0.0)
            latency = lat;
        else
            latency = 0.01;
        open_ok = true;
        kz_log("audio: CoreAudio DefaultOutput, %d ch at %d Hz, latency %.1f ms",
               ch, RATE, latency * 1e3);
        return true;
    }

    bool start(u32 prefill_frames) {
        if (!open_ok || !unit) return false;
        ring.write(nullptr, prefill_frames);
        if (AudioOutputUnitStart(unit) != noErr) {
            close();
            return false;
        }
        return true;
    }

    void close() {
        if (unit) {
            AudioOutputUnitStop(unit);
            AudioUnitUninitialize(unit);
            AudioComponentInstanceDispose(unit);
            unit = nullptr;
        }
        open_ok = false;
    }

    ~CoreAudioDevice() { close(); }
};

struct Sink {
    std::atomic<bool> running{false};
    std::atomic<int> cfg_ch{2};
    std::atomic<Downmix> cfg_dm{Downmix::none};
    std::thread worker;
    std::mutex mutex;
    AudioOutStats stats{};

    void stop() {
        if (!running.exchange(false)) return;
        if (worker.joinable()) worker.join();
    }
    ~Sink() { stop(); }
};

Sink& sink() {
    static Sink instance;
    return instance;
}

struct MachClock {
    double ns_per_tick = 1.0;
    double ticks_per_s = 1e9;
    MachClock() {
        mach_timebase_info_data_t tb{};
        mach_timebase_info(&tb);
        if (tb.numer && tb.denom) {
            ns_per_tick = double(tb.numer) / double(tb.denom);
            ticks_per_s = 1e9 / ns_per_tick;
        }
    }
};

const MachClock& mach_clock() {
    static const MachClock c;
    return c;
}

double now_s() {
    return double(mach_absolute_time()) * mach_clock().ns_per_tick * 1e-9;
}

void sleep_until_s(double target_s) {
    const auto& mc = mach_clock();
    const uint64_t now_ticks = mach_absolute_time();
    const double wait = target_s - double(now_ticks) * mc.ns_per_tick * 1e-9;
    if (wait <= 0.0) return;
    // Cap each wait so audio_out_stop() exits promptly while still avoiding timer coalescing.
    const double capped = std::min(wait, 0.05);
    mach_wait_until(now_ticks + uint64_t(capped * mc.ticks_per_s));
}

bool promote_audio_realtime() {
    const auto& mc = mach_clock();
    const double ticks_per_ns = 1.0 / mc.ns_per_tick;
    // 256 frames @ 48 kHz = 5.333 ms nominal period. Request macOS real-time scheduling so
    // the producer thread is exempt from timer coalescing and CPU starvation under heavy load.
    thread_time_constraint_policy_data_t policy{};
    policy.period = uint32_t(5333333.0 * ticks_per_ns);
    policy.computation = uint32_t(1000000.0 * ticks_per_ns);
    policy.constraint = uint32_t(2500000.0 * ticks_per_ns);
    policy.preemptible = 1;
    return thread_policy_set(
        mach_thread_self(),
        THREAD_TIME_CONSTRAINT_POLICY,
        reinterpret_cast<thread_policy_t>(&policy),
        THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
}

OSStatus default_device_listener(AudioObjectID, UInt32, const AudioObjectPropertyAddress*, void* client) {
    static_cast<std::atomic<bool>*>(client)->store(true, std::memory_order_release);
    return noErr;
}
} // namespace

int audio_device_channels() {
    if (const char* e = std::getenv("KZ_AUDIO_CHANNELS"); e && *e) {
        const int v = std::atoi(e);
        return v >= 8 ? 8 : v >= 6 ? 6 : 2;
    }
    return query_default_channels();
}

void audio_out_config(int channels, Downmix downmix) {
    auto& s = sink();
    s.cfg_ch.store(channels, std::memory_order_relaxed);
    s.cfg_dm.store(downmix, std::memory_order_relaxed);
}

AudioOutStats audio_out_stats() {
    auto& s = sink();
    std::lock_guard guard(s.mutex);
    return s.stats;
}

void audio_out_start(std::function<void(float*, double)> render) {
    auto& s = sink();
    if (s.running.exchange(true)) return;
    {
        std::lock_guard guard(s.mutex);
        s.stats = {};
        s.stats.channels = audio_device_channels();
    }
    s.worker = std::thread([&s, render = std::move(render)] {
        pthread_setname_np("audio out");
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        promote_audio_realtime();

        const char* me = std::getenv("KZ_MUTE");
        const bool mute = me && *me == '1';
        if (mute) kz_log("audio: muted by KZ_MUTE=1");
        const char* df = std::getenv("KZ_AUDIO_DUMP");
        FILE* dump = df ? std::fopen(df, "wb") : nullptr;
        if (dump) kz_log("audio: writing the 8-channel mix to %s (32-bit float, 48 kHz)", df);

        CoreAudioDevice dev;
        bool have = false;
        int reserve = 512; // ~10.7 ms jitter reserve on top of one callback + 1.5 blocks
        int smooth_period = 512;
        u64 period_decay_ticks = 0;
        std::atomic<bool> device_changed{false};
        const AudioObjectPropertyAddress default_dev_addr{
            kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        bool listener_added = false;

        auto open_device = [&]() {
            have = dev.open(audio_device_channels());
            if (have) {
                const u32 pre = u32(smooth_period) + BLOCK + u32(reserve);
                have = dev.start(pre);
            }
            if (!have)
                kz_log("audio: no CoreAudio output device available, clock runs silently");
        };

        if (silent_env()) {
            kz_log("audio: silent sink (KZ_AUDIO_NULL=1), %d frames at %d Hz", BLOCK, RATE);
        } else {
            open_device();
            listener_added = AudioObjectAddPropertyListener(
                kAudioObjectSystemObject, &default_dev_addr, default_device_listener, &device_changed) == noErr;
        }

        Limiter lim;
        BlockClock clock;
        AudioOutStats st{};
        std::vector<float> bus(BLOCK * BUS);
        std::vector<float> out(BLOCK * BUS);
        u64 seen_underruns = 0;
        clock.start(now_s());

        while (s.running.load(std::memory_order_relaxed)) {
            if (!silent_env() && device_changed.exchange(false, std::memory_order_acquire)) {
                kz_log("audio: default output device changed, reopening CoreAudio");
                dev.close();
                open_device();
                seen_underruns = 0;
                clock.primed = false;
                clock.start(now_s());
            }

            const double t = now_s();
            const double wait = clock.next - t;
            if (wait > 0.0) {
                sleep_until_s(clock.next);
            } else if (wait < -0.1) {
                st.late++;
                clock.start(now_s());
            }

            int period = BLOCK;
            if (have) {
                const u32 last_cb = dev.ring.last_cb_frames.load(std::memory_order_relaxed);
                const u32 peak_cb = dev.ring.peak_cb_frames.exchange(last_cb, std::memory_order_relaxed);
                const int cb = int(std::max(last_cb, peak_cb));
                if (cb > smooth_period) {
                    smooth_period = cb;
                    period_decay_ticks = 0;
                } else if (++period_decay_ticks >= 187 && smooth_period > cb) {
                    // Decay slowly (~1 s) so variable-size 44.1 kHz / Bluetooth callbacks don't oscillate target.
                    smooth_period = std::max(cb, smooth_period - 32);
                    period_decay_ticks = 0;
                }
                period = smooth_period;
            }
            double target = double(period) + BLOCK * 1.5 + reserve;
            u32 buf = have ? dev.ring.buffered() : 0;

            if (have) {
                const u64 cur_u = dev.ring.underruns.load(std::memory_order_relaxed);
                if (cur_u != seen_underruns) {
                    seen_underruns = cur_u;
                    st.underruns++;
                    if (st.underruns <= 10 || st.underruns % 100 == 0)
                        kz_log("audio: underrun #%llu at block %llu", st.underruns, st.blocks);
                    reserve = std::min(reserve + 128, 1536);
                    target = double(period) + BLOCK * 1.5 + reserve;
                    // Pad just enough to clear the immediate callback without injecting huge silence bursts;
                    // BlockClock will smoothly rebuild the remaining reserve.
                    const u32 max_pad = u32(std::min<int>(period + BLOCK * 2, 1024));
                    const u32 want_pad = std::min(max_pad, u32(std::max(0.0, target - BLOCK - double(buf))));
                    if (want_pad) dev.ring.write(nullptr, want_pad);
                    buf = dev.ring.buffered();
                    clock.primed = false;
                }
            }

            std::fill(bus.begin(), bus.end(), 0.0f);
            render(bus.data(), have ? double(buf) / RATE + dev.latency : 0.0);
            if (dump) std::fwrite(bus.data(), sizeof(float), bus.size(), dump);

            const int dev_ch = have ? dev.ch : 2;
            const int cfg_ch = s.cfg_ch.load(std::memory_order_relaxed);
            const Downmix cfg_dm = s.cfg_dm.load(std::memory_order_relaxed);
            mix_down(bus.data(), cfg_ch, cfg_dm, dev_ch, out.data(), BLOCK);

            float peak = 0.0f;
            for (int i = 0; i < BLOCK * dev_ch; ++i)
                peak = std::max(peak, std::fabs(out[i]));

            if (have) {
                lim.run(out.data(), BLOCK, dev_ch);
                if (!dev.ring.write(mute ? nullptr : out.data(), BLOCK)) {
                    // Ring momentarily full (e.g. device suspended); drop block and resync clock.
                    clock.primed = false;
                }
                buf = dev.ring.buffered();
            }

            const double p = clock.advance(have ? double(buf) : target, target);
            st.blocks++;
            st.level = clock.level;
            st.target = target;
            st.period_ppm = (p * RATE / BLOCK - 1.0) * 1e6;
            st.channels = dev_ch;
            st.engine_period = period;
            st.device = have;
            st.peak = peak;
            {
                std::lock_guard guard(s.mutex);
                s.stats = st;
            }
        }

        if (listener_added)
            AudioObjectRemovePropertyListener(
                kAudioObjectSystemObject, &default_dev_addr, default_device_listener, &device_changed);
        dev.close();
        if (dump) std::fclose(dump);
    });
}

void audio_out_stop() { sink().stop(); }
