// Host side of cellAudio: paces 256-frame blocks of the console's 8-channel bus.
#pragma once
#include <kz/ppu_ops.h>
#include <functional>

static constexpr int BLOCK = 256, RATE = 48000, BUS = 8;                // bus order: L R C LFE Ls Rs Lb Rb
enum class Downmix { none = 0, stereo = 1, surround = 2 };              // cellAudioOutConfigure's downMixer

// One block: bus -> what the console would send for this configuration (2, 6 or 8 channels) -> the device's channels.
void mix_down(const float* bus, int console_ch, Downmix dm, int device_ch, float* out, int frames);

// Keeps peaks at or below full scale without hard clipping: the gain drops within a block and recovers over about 0.2 s.
struct Limiter { float gain = 1; void run(float* s, int frames, int ch); };

// The block clock. It follows the device: the period is nudged so that the amount of buffered audio stays at its target, so nothing has to be
// resampled and nothing drifts. step() returns the time of the next block in seconds after `now`.
struct BlockClock {
    double next = 0, level = 0; bool primed = false;
    void start(double now) { next = now; primed = false; }
    double advance(double buffered, double target);                    // buffered and target in frames; returns the period used, in seconds
};

struct AudioOutStats {
    unsigned long long blocks, underruns, late;
    double level, target, period_ppm;
    int channels, engine_period;
    bool device;
#ifdef __APPLE__
    float peak; // Last block's stereo peak, so the silent sink's actual mix can be checked.
#endif
};
int audio_device_channels();                                            // channels of the current default device's mix format; 2 when there is none
void audio_out_start(std::function<void(float* bus, double out_time)> render); // render fills one zeroed bus block; out_time: seconds from now until it is heard
void audio_out_stop();
void audio_out_config(int console_ch, Downmix dm);
AudioOutStats audio_out_stats();
