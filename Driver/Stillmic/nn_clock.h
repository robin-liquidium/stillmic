// nn_clock.h — CoreAudio-free zero-timestamp math for a fixed-period virtual device.
#ifndef NN_CLOCK_H
#define NN_CLOCK_H
#include <stdatomic.h>
#include <stdint.h>

typedef struct {
    uint64_t anchorHostTime;     // host ticks at the moment IO started
    double   hostTicksPerSecond; // mach timebase: ticks per second
    double   sampleRate;         // e.g. 48000.0
    uint32_t periodFrames;       // ring period in frames
    _Atomic uint64_t sampleTime; // running monotonic zero-timestamp sample position
} nn_clock;

void nn_clock_init(nn_clock *c, uint64_t anchorHostTime, double hostTicksPerSecond,
                   double sampleRate, uint32_t periodFrames);

// Pure stateless timestamp derivation from an immutable anchor snapshot.
void nn_clock_compute_at(uint64_t anchorHostTime, double hostTicksPerSecond,
                         double sampleRate, uint32_t periodFrames, uint64_t currentHostTime,
                         uint64_t *outSampleTime, uint64_t *outHostTime);

// Given the current host time, advance monotonically to the latest period boundary at or before it.
// Lock-free and safe to call from real-time HAL threads. Returns periods advanced this call.
uint32_t nn_clock_get_zero_timestamp(nn_clock *c, uint64_t currentHostTime,
                                     uint64_t *outSampleTime, uint64_t *outHostTime);
#endif
