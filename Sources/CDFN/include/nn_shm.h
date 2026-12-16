// nn_shm.h — Lock-free POSIX shared-memory SPSC ring between Stillmic.app (RW writer)
// and Stillmic.driver (RO reader). Pure C11, CoreAudio-free, real-time safe.
// Each slot is an atomic 64-bit word packing (uint32_t sample_pos << 32 | float_bits)
// so a delayed reader can never emit an overwritten or mixed buffer even if the writer
// pauses mid-wrap before publishing write_pos.
#ifndef NN_SHM_H
#define NN_SHM_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define NN_SHM_MAGIC       0x534D5348u  // "SMSH"
#define NN_SHM_VERSION     2u
#define NN_SHM_RING_FRAMES 32768u       // power of two, ~682 ms mono @ 48 kHz
#define NN_SHM_RING_MASK   (NN_SHM_RING_FRAMES - 1u)
#define NN_SHM_PROP_SHMN   0x73686D6Eu  // 'shmn' custom CFString property on visible mic
#define NN_SHM_HEADER_SIZE 16384u       // one Apple Silicon page
#define NN_SHM_STALE_LIMIT 12000u       // 250 ms at 48 kHz with no writer progress -> silence

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity_frames;
    uint32_t reserved0;

    _Atomic uint32_t active;       // 1 while app is actively streaming, 0 when stopped
    _Atomic uint32_t generation;   // incremented on each pipeline start
    _Atomic uint32_t target_fill;  // nominal ring lead in mono frames
    _Atomic uint32_t drift_band;   // +/- drift hysteresis band in frames
    _Atomic uint32_t high_water;   // backlog threshold for instant stall snap
    uint32_t reserved1;
    _Atomic uint64_t write_pos;    // monotonic mono sample count written into slots[]

    uint8_t pad[NN_SHM_HEADER_SIZE - 48];
    // Position-tagged atomic samples: (uint64_t)(uint32_t)pos << 32 | float_bits.
    _Atomic uint64_t slots[NN_SHM_RING_FRAMES];
} nn_shm_ring;

_Static_assert(offsetof(nn_shm_ring, slots) == NN_SHM_HEADER_SIZE, "nn_shm_ring header must be 16 KB");
_Static_assert(sizeof(nn_shm_ring) == NN_SHM_HEADER_SIZE + NN_SHM_RING_FRAMES * sizeof(uint64_t), "nn_shm_ring size mismatch");

typedef struct {
    uint32_t last_gen;
    uint64_t read_pos;
    uint64_t last_write_pos;
    uint32_t stale_frames;
    bool has_started;
    bool primed;
    float fill_avg;
    float last;
} nn_shm_consumer;

static inline uint64_t nn_shm_pack(uint64_t pos, float sample) {
    uint32_t bits = 0;
    memcpy(&bits, &sample, sizeof(bits));
    return ((uint64_t)(uint32_t)pos << 32) | (uint64_t)bits;
}

static inline bool nn_shm_unpack(uint64_t packed, uint64_t expected_pos, float *out) {
    if ((uint32_t)(packed >> 32) != (uint32_t)expected_pos) return false;
    uint32_t bits = (uint32_t)packed;
    memcpy(out, &bits, sizeof(bits));
    return true;
}

static inline void nn_shm_init_writer(nn_shm_ring *shm, uint32_t target_fill, uint32_t drift_band, uint32_t high_water) {
    shm->magic = NN_SHM_MAGIC;
    shm->version = NN_SHM_VERSION;
    shm->capacity_frames = NN_SHM_RING_FRAMES;
    shm->reserved0 = 0;
    shm->reserved1 = 0;
    atomic_store_explicit(&shm->active, 0, memory_order_relaxed);
    atomic_store_explicit(&shm->target_fill, target_fill, memory_order_relaxed);
    atomic_store_explicit(&shm->drift_band, drift_band, memory_order_relaxed);
    atomic_store_explicit(&shm->high_water, high_water, memory_order_relaxed);
    atomic_store_explicit(&shm->write_pos, 0, memory_order_relaxed);
    const uint32_t gen = atomic_load_explicit(&shm->generation, memory_order_relaxed) + 1u;
    atomic_store_explicit(&shm->generation, gen, memory_order_release);
    atomic_store_explicit(&shm->active, 1, memory_order_release);
}

static inline void nn_shm_write(nn_shm_ring *shm, const float *mono, uint32_t n) {
    if (n == 0) return;
    uint64_t w = atomic_load_explicit(&shm->write_pos, memory_order_relaxed);
    const uint64_t new_w = w + n;
    if (n > NN_SHM_RING_FRAMES) {
        uint32_t skip = n - NN_SHM_RING_FRAMES;
        mono += skip;
        w += skip;
        n = NN_SHM_RING_FRAMES;
    }
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t pos = w + i;
        atomic_store_explicit(&shm->slots[pos & NN_SHM_RING_MASK], nn_shm_pack(pos, mono[i]), memory_order_relaxed);
    }
    atomic_store_explicit(&shm->write_pos, new_w, memory_order_release);
}

static inline void nn_shm_consumer_reset(nn_shm_consumer *c) {
    c->has_started = false;
    c->primed = false;
    c->fill_avg = 0.f;
    c->last = 0.f;
    c->stale_frames = 0;
    c->read_pos = 0;
    c->last_write_pos = 0;
}

// Pulls `frames` interleaved stereo samples from a read-only SHM mapping.
// Returns 1 on underrun (or stale/inactive/overwritten slot), 0 on normal output.
// Sets *out_stale to true if the writer appears dead/inactive for >250 ms.
static inline int nn_shm_pull_stereo(nn_shm_consumer *c, const nn_shm_ring *shm,
                                     float *dst, uint32_t frames, bool *out_stale) {
    if (frames == 0) return 0;
    if (atomic_load_explicit(&shm->active, memory_order_acquire) == 0) {
        nn_shm_consumer_reset(c);
        memset(dst, 0, (size_t)frames * 2 * sizeof(float));
        if (out_stale) *out_stale = true;
        return 1;
    }

    const uint32_t gen = atomic_load_explicit(&shm->generation, memory_order_acquire);
    if (gen != c->last_gen) {
        c->last_gen = gen;
        nn_shm_consumer_reset(c);
    }

    const uint64_t w = atomic_load_explicit(&shm->write_pos, memory_order_acquire);
    if (w == c->last_write_pos) {
        if (c->stale_frames < NN_SHM_STALE_LIMIT + frames) c->stale_frames += frames;
    } else {
        c->last_write_pos = w;
        c->stale_frames = 0;
    }
    if (c->stale_frames > NN_SHM_STALE_LIMIT) {
        c->primed = false;
        c->last = 0.f;
        memset(dst, 0, (size_t)frames * 2 * sizeof(float));
        if (out_stale) *out_stale = true;
        return 1;
    }
    if (out_stale) *out_stale = false;

    uint32_t target = atomic_load_explicit(&shm->target_fill, memory_order_relaxed);
    uint32_t band = atomic_load_explicit(&shm->drift_band, memory_order_relaxed);
    uint32_t hw = atomic_load_explicit(&shm->high_water, memory_order_relaxed);
    if (target < frames) target = frames;
    if (target > NN_SHM_RING_FRAMES / 2) target = NN_SHM_RING_FRAMES / 2;
    if (band > target / 2) band = target / 2;
    if (hw < target + frames) hw = target + frames;
    if (hw > NN_SHM_RING_FRAMES - frames) hw = NN_SHM_RING_FRAMES - frames;

    if (!c->primed) {
        if (!c->has_started) {
            if (w < target) {
                memset(dst, 0, (size_t)frames * 2 * sizeof(float));
                return 0;
            }
            c->read_pos = w - target;
            c->has_started = true;
        } else {
            // Re-priming after an underrun: never rewind read_pos into already-consumed audio.
            if (w < c->read_pos || (w - c->read_pos) < target) {
                memset(dst, 0, (size_t)frames * 2 * sizeof(float));
                return 0;
            }
            if (w - c->read_pos > target) {
                c->read_pos = w - target;
            }
        }
        c->primed = true;
        c->fill_avg = (float)(w - c->read_pos);
    }

    if (w < c->read_pos) {
        c->primed = false;
        c->last = 0.f;
        memset(dst, 0, (size_t)frames * 2 * sizeof(float));
        return 1;
    }

    uint64_t avail = w - c->read_pos;
    bool snapped = false;
    if (avail > hw) {
        c->read_pos = w - target;
        avail = target;
        c->fill_avg = (float)target;
        snapped = true;
    }

    c->fill_avg += 0.02f * ((float)avail - c->fill_avg);
    bool repeat = false;
    if (!snapped) {
        if (c->fill_avg > (float)(target + band) && avail > frames) {
            c->read_pos++;
            avail--;
        } else if (c->fill_avg < (float)(target - band)) {
            repeat = true;
        }
    }

    uint32_t i = 0;
    if (repeat) {
        dst[0] = dst[1] = c->last;
        i = 1;
    }
    const float snap_from = c->last;
    const uint32_t snap_fade = 32;
    for (; i < frames && avail > 0; i++, avail--, c->read_pos++) {
        const uint64_t packed = atomic_load_explicit(&shm->slots[c->read_pos & NN_SHM_RING_MASK], memory_order_relaxed);
        float s = 0.f;
        if (!nn_shm_unpack(packed, c->read_pos, &s)) {
            // Slot was overwritten mid-wrap before write_pos updated: silence & re-prime.
            memset(dst, 0, (size_t)frames * 2 * sizeof(float));
            c->primed = false;
            c->last = 0.f;
            return 1;
        }
        if (snapped && i < snap_fade) {
            const float t = (float)i / (float)snap_fade;
            s = snap_from * (1.f - t) + s * t;
        }
        dst[2 * i] = dst[2 * i + 1] = s;
        c->last = s;
    }

    if (i < frames) {
        memset(dst + 2 * i, 0, (size_t)(frames - i) * 2 * sizeof(float));
        c->primed = false;
        c->last = 0.f;
        return 1;
    }
    return 0;
}

#endif
