#include "nn_ring.h"
#include <string.h>

static int is_pow2(uint32_t x) { return x != 0 && (x & (x - 1)) == 0; }

int nn_ring_init(nn_ring *r, float *storage, uint32_t capacityFrames, uint32_t channels) {
    if (!r || !storage || channels == 0 || !is_pow2(capacityFrames)) return -1;
    r->storage = storage;
    r->capacityFrames = capacityFrames;
    r->channels = channels;
    atomic_store_explicit(&r->seq, 0, memory_order_relaxed);
    atomic_store_explicit(&r->validStart, 0, memory_order_relaxed);
    atomic_store_explicit(&r->writeEnd, 0, memory_order_relaxed);
    return 0;
}

static inline void atomic_copy_to_storage(float *dst_floats, const float *src_floats, size_t count) {
    uint32_t *dst = (uint32_t *)dst_floats;
    const uint32_t *src = (const uint32_t *)src_floats;
    for (size_t i = 0; i < count; i++) {
        __atomic_store_n(&dst[i], src[i], __ATOMIC_RELAXED);
    }
}

static inline void atomic_copy_from_storage(float *dst_floats, const float *src_floats, size_t count) {
    uint32_t *dst = (uint32_t *)dst_floats;
    const uint32_t *src = (const uint32_t *)src_floats;
    for (size_t i = 0; i < count; i++) {
        dst[i] = __atomic_load_n(&src[i], __ATOMIC_RELAXED);
    }
}

void nn_ring_clear(nn_ring *r) {
    const uint64_t s = atomic_load_explicit(&r->seq, memory_order_relaxed);
    atomic_store_explicit(&r->seq, s + 1, memory_order_release);
    atomic_thread_fence(memory_order_release);
    const size_t total = (size_t)r->capacityFrames * r->channels;
    uint32_t *dst = (uint32_t *)r->storage;
    for (size_t i = 0; i < total; i++) __atomic_store_n(&dst[i], 0u, __ATOMIC_RELAXED);
    atomic_store_explicit(&r->validStart, 0, memory_order_relaxed);
    atomic_store_explicit(&r->writeEnd, 0, memory_order_relaxed);
    atomic_store_explicit(&r->seq, s + 2, memory_order_release);
}

void nn_ring_reset(nn_ring *r) {
    const uint64_t s = atomic_load_explicit(&r->seq, memory_order_relaxed);
    atomic_store_explicit(&r->seq, s + 1, memory_order_release);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&r->validStart, 0, memory_order_relaxed);
    atomic_store_explicit(&r->writeEnd, 0, memory_order_relaxed);
    atomic_store_explicit(&r->seq, s + 2, memory_order_release);
}

void nn_ring_write_at(nn_ring *r, uint64_t sampleTime, const float *src, uint32_t frames) {
    if (frames == 0) return;
    const uint32_t cap = r->capacityFrames;
    const uint32_t ch = r->channels;

    const uint64_t prevStart = atomic_load_explicit(&r->validStart, memory_order_relaxed);
    const uint64_t prevEnd = atomic_load_explicit(&r->writeEnd, memory_order_relaxed);
    const uint64_t end = sampleTime + frames;
    const uint64_t newEnd = end > prevEnd ? end : prevEnd;

    // On a discontinuity gap (or first write after reset), advance validStart to sampleTime so
    // skipped positions are outside [validStart, writeEnd) and never alias stale slots.
    uint64_t newStart = prevStart;
    if (prevEnd == 0 || sampleTime > prevEnd) {
        newStart = sampleTime;
    }
    if (newEnd > cap && newStart < newEnd - cap) {
        newStart = newEnd - cap;
    }

    uint64_t writeStart = sampleTime;
    uint32_t writeFrames = frames;
    if (writeFrames > cap) {
        uint32_t skip = writeFrames - cap;
        src += (size_t)skip * ch;
        writeStart += skip;
        writeFrames = cap;
    }

    // Odd sequence notifies any concurrent reader that slots/bounds are changing.
    const uint64_t s = atomic_load_explicit(&r->seq, memory_order_relaxed);
    atomic_store_explicit(&r->seq, s + 1, memory_order_release);
    atomic_thread_fence(memory_order_release);

    const uint32_t slot = (uint32_t)(writeStart & (cap - 1));
    uint32_t first = cap - slot;
    if (first > writeFrames) first = writeFrames;
    atomic_copy_to_storage(&r->storage[(size_t)slot * ch], src, (size_t)first * ch);
    const uint32_t second = writeFrames - first;
    if (second > 0) {
        atomic_copy_to_storage(r->storage, src + (size_t)first * ch, (size_t)second * ch);
    }

    atomic_store_explicit(&r->validStart, newStart, memory_order_relaxed);
    atomic_store_explicit(&r->writeEnd, newEnd, memory_order_relaxed);
    atomic_store_explicit(&r->seq, s + 2, memory_order_release);
}

void nn_ring_read_at(nn_ring *r, uint64_t sampleTime, float *dst, uint32_t frames) {
    if (frames == 0) return;
    const uint32_t cap = r->capacityFrames;
    const uint32_t ch = r->channels;
    const size_t frame_bytes = (size_t)ch * sizeof(float);

    // Bounded seqlock read with atomic element loads: zero C11 data races.
    for (int attempt = 0; attempt < 4; attempt++) {
        const uint64_t s1 = atomic_load_explicit(&r->seq, memory_order_acquire);
        if (s1 & 1u) continue;

        const uint64_t vStart = atomic_load_explicit(&r->validStart, memory_order_relaxed);
        const uint64_t end = atomic_load_explicit(&r->writeEnd, memory_order_relaxed);
        const uint64_t capEarliest = (end > cap) ? (end - cap) : 0;
        const uint64_t earliest = vStart > capEarliest ? vStart : capEarliest;
        const uint64_t readEnd = sampleTime + frames;

        const uint64_t copyStart = sampleTime > earliest ? sampleTime : earliest;
        const uint64_t copyEnd = readEnd < end ? readEnd : end;

        if (copyStart >= copyEnd) {
            atomic_thread_fence(memory_order_acquire);
            if (atomic_load_explicit(&r->seq, memory_order_relaxed) != s1) continue;
            memset(dst, 0, (size_t)frames * frame_bytes);
            return;
        }

        const uint32_t lead = (uint32_t)(copyStart - sampleTime);
        const uint32_t valid = (uint32_t)(copyEnd - copyStart);
        const uint32_t trail = frames - lead - valid;

        if (lead > 0) memset(dst, 0, (size_t)lead * frame_bytes);

        const uint32_t slot = (uint32_t)(copyStart & (cap - 1));
        uint32_t first = cap - slot;
        if (first > valid) first = valid;
        float *out = dst + (size_t)lead * ch;
        atomic_copy_from_storage(out, &r->storage[(size_t)slot * ch], (size_t)first * ch);
        const uint32_t second = valid - first;
        if (second > 0) {
            atomic_copy_from_storage(out + (size_t)first * ch, r->storage, (size_t)second * ch);
        }

        if (trail > 0) memset(out + (size_t)valid * ch, 0, (size_t)trail * frame_bytes);

        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&r->seq, memory_order_relaxed) == s1) return;
    }
    memset(dst, 0, (size_t)frames * frame_bytes);
}
