#include "nn_clock.h"

void nn_clock_init(nn_clock *c, uint64_t anchorHostTime, double hostTicksPerSecond,
                   double sampleRate, uint32_t periodFrames) {
    c->anchorHostTime = anchorHostTime;
    c->hostTicksPerSecond = hostTicksPerSecond;
    c->sampleRate = sampleRate;
    c->periodFrames = periodFrames;
    atomic_store_explicit(&c->sampleTime, 0, memory_order_relaxed);
}

void nn_clock_compute_at(uint64_t anchorHostTime, double hostTicksPerSecond,
                         double sampleRate, uint32_t periodFrames, uint64_t currentHostTime,
                         uint64_t *outSampleTime, uint64_t *outHostTime) {
    if (sampleRate <= 0.0 || periodFrames == 0 || hostTicksPerSecond <= 0.0) {
        *outSampleTime = 0;
        *outHostTime = anchorHostTime;
        return;
    }
    const double periodTicks = ((double)periodFrames / sampleRate) * hostTicksPerSecond;
    uint64_t sample = 0;
    if (currentHostTime > anchorHostTime && periodTicks > 0.0) {
        double elapsed = (double)(currentHostTime - anchorHostTime);
        uint64_t periodIndex = (uint64_t)(elapsed / periodTicks);
        sample = periodIndex * (uint64_t)periodFrames;
    }
    double curHostOffset = ((double)sample / sampleRate) * hostTicksPerSecond;
    *outSampleTime = sample;
    *outHostTime = anchorHostTime + (uint64_t)curHostOffset;
}

// O(1), lock-free: compute the latest period boundary at/below `currentHostTime` directly.
// Never loops once per missed period and never regresses even under concurrent callers.
uint32_t nn_clock_get_zero_timestamp(nn_clock *c, uint64_t currentHostTime,
                                     uint64_t *outSampleTime, uint64_t *outHostTime) {
    if (c->sampleRate <= 0.0 || c->periodFrames == 0 || c->hostTicksPerSecond <= 0.0) {
        *outSampleTime = 0;
        *outHostTime = c->anchorHostTime;
        return 0;
    }
    const double periodTicks = ((double)c->periodFrames / c->sampleRate) * c->hostTicksPerSecond;
    uint64_t targetSample = 0;
    if (currentHostTime > c->anchorHostTime && periodTicks > 0.0) {
        double elapsed = (double)(currentHostTime - c->anchorHostTime);
        uint64_t periodIndex = (uint64_t)(elapsed / periodTicks);   // floor -> boundary at/below now
        targetSample = periodIndex * (uint64_t)c->periodFrames;
    }

    uint64_t prev = atomic_load_explicit(&c->sampleTime, memory_order_relaxed);
    uint64_t chosen = prev;
    for (;;) {
        if (targetSample <= prev) {
            chosen = prev;
            break;
        }
        if (atomic_compare_exchange_weak_explicit(&c->sampleTime, &prev, targetSample,
                                                  memory_order_relaxed, memory_order_relaxed)) {
            chosen = targetSample;
            break;
        }
    }

    uint32_t advanced = (uint32_t)((chosen - prev) / c->periodFrames);
    double curHostOffset = ((double)chosen / c->sampleRate) * c->hostTicksPerSecond;
    *outSampleTime = chosen;
    *outHostTime = c->anchorHostTime + (uint64_t)curHostOffset;
    return advanced;
}
