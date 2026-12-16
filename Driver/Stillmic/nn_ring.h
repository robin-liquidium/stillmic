// nn_ring.h — CoreAudio-free fixed circular buffer indexed by absolute sample time.
// Single-writer (output IO cycle) / single-reader (input IO cycle); the shared HAL
// clock keeps the reader trailing the writer. No locks, no allocation, no syscalls.
//
// Layout is INTERLEAVED: storage holds `capacityFrames * channels` floats laid out as
// [f0c0, f0c1, f1c0, f1c1, ...]. The driver passes the HAL's interleaved ioMainBuffer
// straight in/out.
#ifndef NN_RING_H
#define NN_RING_H
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>

typedef struct {
    float   *storage;        // caller-owned: capacityFrames * channels floats
    uint32_t capacityFrames; // MUST be a power of two
    uint32_t channels;
    // Seqlock sequence (odd while writer mutates slots, even when stable) plus the valid
    // sample window [validStart, writeEnd). Discontinuities advance validStart without racing
    // to clear slots a concurrent reader may still be copying.
    _Atomic uint64_t seq;
    _Atomic uint64_t validStart;
    _Atomic uint64_t writeEnd;
} nn_ring;

// Initialize. capacityFrames MUST be a power of two. Returns 0 on success, -1 on bad args.
int  nn_ring_init(nn_ring *r, float *storage, uint32_t capacityFrames, uint32_t channels);

// Zero the storage and reset the watermark.
void nn_ring_clear(nn_ring *r);

// Reset the watermark only (O(1), safe on StartIO because reads outside [earliest, writeEnd)
// and write gaps are explicitly zeroed).
void nn_ring_reset(nn_ring *r);

// Write `frames` interleaved frames starting at absolute sample time `sampleTime`,
// wrapping modulo capacity. Any gap between previous writeEnd and `sampleTime` is zeroed
// before publishing the new watermark so discontinuities never replay stale audio.
void nn_ring_write_at(nn_ring *r, uint64_t sampleTime, const float *src, uint32_t frames);

// Read `frames` interleaved frames starting at absolute sample time `sampleTime`,
// wrapping modulo capacity, into `dst` (length = frames * channels). Frames outside the valid
// window [writeEnd - capacity, writeEnd) are written as SILENCE rather than stale slot contents.
void nn_ring_read_at(nn_ring *r, uint64_t sampleTime, float *dst, uint32_t frames);

#endif
