#include "pipeline.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/semaphore.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "dfn.h"
#include "nn_shm.h"

// Mono samples at 48 kHz between the mic thread (producer) and the engine thread (consumer).
enum { RING = 32768, RING_MASK = RING - 1, CHUNK = 1024, MODEL_DELAY_HOPS = 3, XFADE_SAMPLES = 128 };

struct nn_pipeline {
    char *weights_path;
    dfn_t *dfn;                   // allocated lazily on start, destroyed on stop
    AudioObjectID mic, visible, engine;
    AudioDeviceIOProcID mic_proc, engine_proc;
    AudioConverterRef converter;  // only when the mic is not 48 kHz
    nn_shm_ring *shm;             // non-NULL when streaming directly to Stillmic.driver over SHM

    _Atomic bool enabled;
    _Atomic int channel;          // 0 = mix first two channels, >= 1 = 1-based input channel
    bool was_enabled;             // worker thread only

    // Raw mono SPSC queue: mic_io (HAL RT thread) -> dedicated pre-warmed worker thread.
    // Allocated lazily on start and freed on stop so idle RAM stays near zero.
    float *in_ring;
    _Atomic uint64_t in_write_pos, in_read_pos;
    pthread_t worker;
    bool worker_started;
    semaphore_t in_sem, ready_sem;
    bool sems_init;
    _Atomic bool worker_stop;
    _Atomic bool worker_ready_ok;
    _Atomic bool io_stopping;
    _Atomic uint32_t io_inflight;

    // Worker thread state
    float hop[DFN_HOP];
    int hop_fill;
    float raw_delay[MODEL_DELAY_HOPS][DFN_HOP];  // 30 ms delay line to align bypass with model latency
    int raw_delay_i;
    const float *conv_in;
    UInt32 conv_in_frames;

    // Fallback SPSC ring (allocated ONLY when running against an older v1 driver without SHM,
    // or during offline unit tests).
    float *ring;
    _Atomic uint64_t write_pos, read_pos;

    // Engine thread (fallback only)
    int target_fill, drift_band, high_water;  // set before IO starts
    bool primed;
    float fill_avg;
    float last;
};

static void ring_write(nn_pipeline_t *p, const float *x, int n) {
    if (!p->ring) return;
    const uint64_t w = atomic_load_explicit(&p->write_pos, memory_order_relaxed);
    const uint64_t r = atomic_load_explicit(&p->read_pos, memory_order_acquire);
    if (w - r + (uint64_t)n > RING) return;  // consumer stopped: drop rather than overwrite
    const uint32_t slot = (uint32_t)(w & RING_MASK);
    int first = RING - (int)slot;
    if (first > n) first = n;
    memcpy(p->ring + slot, x, sizeof(float) * (size_t)first);
    const int second = n - first;
    if (second > 0) memcpy(p->ring, x + first, sizeof(float) * (size_t)second);
    atomic_store_explicit(&p->write_pos, w + (uint64_t)n, memory_order_release);
}

static void crossfade(float *out, const float *from, const float *to) {
    for (int i = 0; i < XFADE_SAMPLES; i++) {
        const float t = (float)i / (float)XFADE_SAMPLES;
        out[i] = from[i] * (1.f - t) + to[i] * t;
    }
}

static void push_48k(nn_pipeline_t *p, const float *x, int n) {
    while (n > 0) {
        int take = DFN_HOP - p->hop_fill;
        if (take > n) take = n;
        memcpy(p->hop + p->hop_fill, x, sizeof(float) * (size_t)take);
        p->hop_fill += take;
        x += take;
        n -= take;
        if (p->hop_fill == DFN_HOP) {
            p->hop_fill = 0;
            float raw_out[DFN_HOP];
            memcpy(raw_out, p->raw_delay[p->raw_delay_i], sizeof(raw_out));
            memcpy(p->raw_delay[p->raw_delay_i], p->hop, sizeof(p->hop));
            p->raw_delay_i = (p->raw_delay_i + 1) % MODEL_DELAY_HOPS;

            const bool on = atomic_load_explicit(&p->enabled, memory_order_relaxed);
            float out[DFN_HOP];
            if (on && p->dfn) {
                if (!p->was_enabled) dfn_reset(p->dfn);
                dfn_process(p->dfn, p->hop, out);
                if (!p->was_enabled) crossfade(out, raw_out, out);
            } else if (p->was_enabled && p->dfn) {
                float clean[DFN_HOP];
                dfn_process(p->dfn, p->hop, clean);
                memcpy(out, raw_out, sizeof(out));
                crossfade(out, clean, raw_out);
            } else {
                memcpy(out, raw_out, sizeof(out));
            }
            p->was_enabled = on;
            if (p->shm) {
                nn_shm_write(p->shm, out, DFN_HOP);
            } else {
                ring_write(p, out, DFN_HOP);
            }
        }
    }
}

void nn_pipeline_feed_48k(nn_pipeline_t *p, const float *mono, int frames) {
    if (!p->shm && !p->ring) {
        p->ring = calloc(RING, sizeof(float));
        if (!p->ring) return;
    }
    if (atomic_load_explicit(&p->enabled, memory_order_relaxed) && !p->dfn && p->weights_path) {
        p->dfn = dfn_create(p->weights_path);
    }
    push_48k(p, mono, frames);
}

int nn_pipeline_ring_fill(const nn_pipeline_t *p) {
    const uint64_t w = atomic_load_explicit(&p->write_pos, memory_order_acquire);
    const uint64_t r = atomic_load_explicit(&p->read_pos, memory_order_acquire);
    return (int)(w - r);
}

void nn_pipeline_configure_ring(nn_pipeline_t *p, int burst, int engine_frames) {
    p->hop_fill = 0;
    memset(p->raw_delay, 0, sizeof(p->raw_delay));
    p->raw_delay_i = 0;
    p->was_enabled = atomic_load_explicit(&p->enabled, memory_order_relaxed);
    p->primed = false;
    p->fill_avg = 0.f;
    p->last = 0.f;
    atomic_store_explicit(&p->write_pos, 0, memory_order_relaxed);
    atomic_store_explicit(&p->read_pos, 0, memory_order_relaxed);

    if (burst <= DFN_HOP && engine_frames <= DFN_HOP) {
        // 1080 +/- 120 keeps avail strictly above one 480-sample hop on slow mic clocks,
        // avoiding periodic underruns while adding only ~7.5 ms over a 720-frame target.
        p->target_fill = 1080;
        p->drift_band = 120;
    } else {
        const int step = burst > engine_frames ? burst : engine_frames;
        p->target_fill = step + 2 * DFN_HOP;
        p->drift_band = DFN_HOP / 4;
    }
    int hw = p->target_fill + 4 * DFN_HOP;
    if (hw < p->target_fill * 2) hw = p->target_fill * 2;
    if (hw > RING - DFN_HOP) hw = RING - DFN_HOP;
    p->high_water = hw;
}

int nn_pipeline_pull_stereo(nn_pipeline_t *p, float *y, int frames) {
    if (!p->ring) {
        memset(y, 0, (size_t)frames * 2 * sizeof(float));
        return 0;
    }
    const uint64_t w = atomic_load_explicit(&p->write_pos, memory_order_acquire);
    uint64_t r = atomic_load_explicit(&p->read_pos, memory_order_relaxed);
    int avail = (int)(w - r);

    if (!p->primed) {
        if (avail < p->target_fill) {
            memset(y, 0, (size_t)frames * 2 * sizeof(float));
            return 0;
        }
        // Discard any startup backlog accumulated before the consumer started pulling.
        if (avail > p->target_fill) {
            r = w - (uint64_t)p->target_fill;
            avail = p->target_fill;
        }
        p->primed = true;
        p->fill_avg = (float)avail;
    }

    // If the consumer stalled and a large backlog built up, snap back to target_fill instead
    // of taking minutes to drain at 1 sample per callback.
    bool snapped = false;
    if (avail > p->high_water) {
        r = w - (uint64_t)p->target_fill;
        avail = p->target_fill;
        p->fill_avg = (float)avail;
        snapped = true;
    }

    // The mic and the driver run on different clocks. Slip one sample at a time so the fill level
    // stays near the target, which is inaudible compared with dropping whole buffers.
    p->fill_avg += 0.02f * ((float)avail - p->fill_avg);
    bool repeat = false;
    if (!snapped) {
        if (p->fill_avg > (float)(p->target_fill + p->drift_band) && avail > frames) {
            r++;
            avail--;
        } else if (p->fill_avg < (float)(p->target_fill - p->drift_band)) {
            repeat = true;
        }
    }

    int i = 0;
    if (repeat && frames > 0) {
        y[0] = y[1] = p->last;
        i = 1;
    }
    const float snap_from = p->last;
    const int snap_fade = 32;
    for (; i < frames && avail > 0; i++, avail--, r++) {
        float s = p->ring[r & RING_MASK];
        if (snapped && i < snap_fade) {
            const float t = (float)i / (float)snap_fade;
            s = snap_from * (1.f - t) + s * t;
        }
        y[2 * i] = y[2 * i + 1] = s;
        p->last = s;
    }
    int underrun = 0;
    if (i < frames) {  // underrun: fill with silence and re-prime
        memset(y + 2 * i, 0, (size_t)(frames - i) * 2 * sizeof(float));
        p->primed = false;
        p->last = 0.f;
        underrun = 1;
    }
    atomic_store_explicit(&p->read_pos, r, memory_order_release);
    return underrun;
}

static OSStatus conv_input(AudioConverterRef c, UInt32 *packets, AudioBufferList *data, AudioStreamPacketDescription **d, void *ctx) {
    (void)c;
    (void)d;
    nn_pipeline_t *p = ctx;
    if (p->conv_in_frames == 0) {
        *packets = 0;
        return 1;  // no more input for this callback; the converter keeps its state
    }
    if (*packets > p->conv_in_frames) *packets = p->conv_in_frames;
    data->mBuffers[0].mData = (void *)p->conv_in;
    data->mBuffers[0].mDataByteSize = *packets * (UInt32)sizeof(float);
    data->mBuffers[0].mNumberChannels = 1;
    p->conv_in += *packets;
    p->conv_in_frames -= *packets;
    return noErr;
}

static void in_ring_push(nn_pipeline_t *p, const float *x, UInt32 n) {
    if (n == 0) return;
    const uint64_t w = atomic_load_explicit(&p->in_write_pos, memory_order_relaxed);
    const uint64_t r = atomic_load_explicit(&p->in_read_pos, memory_order_acquire);
    if (w - r + (uint64_t)n > RING) return;  // worker stalled: drop rather than overwrite
    const uint32_t slot = (uint32_t)(w & RING_MASK);
    UInt32 first = RING - slot;
    if (first > n) first = n;
    memcpy(p->in_ring + slot, x, sizeof(float) * (size_t)first);
    const UInt32 second = n - first;
    if (second > 0) memcpy(p->in_ring, x + first, sizeof(float) * (size_t)second);
    atomic_store_explicit(&p->in_write_pos, w + (uint64_t)n, memory_order_release);
}

// Real-time HAL callback: extract selected channel(s) into the raw SPSC ring and wake the
// dedicated pre-warmed processing thread. Zero Accelerate/BLAS/AudioConverter/TLV calls here.
static OSStatus mic_io(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in, const AudioTimeStamp *in_t,
                       AudioBufferList *out, const AudioTimeStamp *out_t, void *ctx) {
    (void)dev;
    (void)now;
    (void)in_t;
    (void)out;
    (void)out_t;
    nn_pipeline_t *p = ctx;
    atomic_fetch_add_explicit(&p->io_inflight, 1, memory_order_acquire);
    if (atomic_load_explicit(&p->io_stopping, memory_order_acquire) || !p->in_ring) {
        atomic_fetch_sub_explicit(&p->io_inflight, 1, memory_order_release);
        return noErr;
    }

    const int selected_ch = atomic_load_explicit(&p->channel, memory_order_relaxed);
    const float *chan[2] = {NULL, NULL};
    UInt32 stride[2] = {1, 1}, frames = 0;
    int nch = 0;
    bool selected_silent = false;

    if (selected_ch >= 1) {
        // Preserve every buffer's channel indices even if an earlier stream has mData == NULL.
        const float *first_ptr = NULL;
        UInt32 first_stride = 1, first_frames = 0;
        bool matched = false;
        int cur_ch = 0;
        for (UInt32 i = 0; i < in->mNumberBuffers; i++) {
            const AudioBuffer *b = &in->mBuffers[i];
            if (b->mNumberChannels == 0) continue;
            const UInt32 f = b->mDataByteSize / (b->mNumberChannels * (UInt32)sizeof(float));
            if (f > 0 && frames == 0) frames = f;
            if (b->mData && !first_ptr) {
                first_ptr = (const float *)b->mData;
                first_stride = b->mNumberChannels;
                first_frames = f;
            }
            if (selected_ch > cur_ch && selected_ch <= cur_ch + (int)b->mNumberChannels) {
                matched = true;
                if (b->mData) {
                    chan[0] = (const float *)b->mData + (selected_ch - cur_ch - 1);
                    stride[0] = b->mNumberChannels;
                    frames = f;
                    nch = 1;
                } else {
                    selected_silent = true;
                }
                break;
            }
            cur_ch += (int)b->mNumberChannels;
        }
        if (!matched && first_ptr) {
            chan[0] = first_ptr;
            stride[0] = first_stride;
            frames = first_frames;
            nch = 1;
        }
    } else {
        // Mix the first two channels, whether interleaved in one buffer or split across buffers.
        for (UInt32 i = 0; i < in->mNumberBuffers && nch < 2; i++) {
            const AudioBuffer *b = &in->mBuffers[i];
            if (!b->mData || b->mNumberChannels == 0) continue;
            const UInt32 f = b->mDataByteSize / (b->mNumberChannels * (UInt32)sizeof(float));
            if (nch == 0) frames = f;
            if (f < frames) frames = f;
            for (UInt32 c = 0; c < b->mNumberChannels && nch < 2; c++, nch++) {
                chan[nch] = (const float *)b->mData + c;
                stride[nch] = b->mNumberChannels;
            }
        }
    }
    if ((nch == 0 && !selected_silent) || frames == 0) {
        atomic_fetch_sub_explicit(&p->io_inflight, 1, memory_order_release);
        return noErr;
    }

    UInt32 pos = 0;
    float mono[CHUNK];
    while (pos < frames) {
        const UInt32 n = frames - pos < CHUNK ? frames - pos : CHUNK;
        const float *x;
        if (selected_silent) {
            memset(mono, 0, sizeof(float) * n);
            x = mono;
        } else if (nch == 1 && stride[0] == 1) {
            x = chan[0] + pos;
        } else {
            for (UInt32 i = 0; i < n; i++) {
                float s = chan[0][(pos + i) * stride[0]];
                if (nch == 2) s = 0.5f * (s + chan[1][(pos + i) * stride[1]]);
                mono[i] = s;
            }
            x = mono;
        }
        in_ring_push(p, x, n);
        pos += n;
    }
    semaphore_signal(p->in_sem);
    atomic_fetch_sub_explicit(&p->io_inflight, 1, memory_order_release);
    return noErr;
}

static void warm_up_converter(nn_pipeline_t *p);

static void *worker_main(void *ctx) {
    nn_pipeline_t *p = ctx;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    // Lazily create the engine, initialize single-threaded BLAS TLS, fault in model weights,
    // and prime the resampler ON THIS DEDICATED THREAD before AudioDeviceStart ever runs.
    if (!p->dfn) {
        p->dfn = dfn_create_unwarmed(p->weights_path);
    }
    if (!p->dfn) {
        atomic_store_explicit(&p->worker_ready_ok, false, memory_order_release);
        semaphore_signal(p->ready_sem);
        return NULL;
    }
    dfn_warm_up(p->dfn);
    warm_up_converter(p);
    atomic_store_explicit(&p->worker_ready_ok, true, memory_order_release);
    semaphore_signal(p->ready_sem);

    float raw[CHUNK], conv[CHUNK * 4];
    for (;;) {
        for (;;) {
            const uint64_t w = atomic_load_explicit(&p->in_write_pos, memory_order_acquire);
            const uint64_t r = atomic_load_explicit(&p->in_read_pos, memory_order_relaxed);
            const uint64_t avail = w - r;
            if (avail == 0) break;
            const UInt32 n = avail < CHUNK ? (UInt32)avail : CHUNK;
            const uint32_t slot = (uint32_t)(r & RING_MASK);
            UInt32 first = RING - slot;
            if (first > n) first = n;
            memcpy(raw, p->in_ring + slot, sizeof(float) * (size_t)first);
            const UInt32 second = n - first;
            if (second > 0) memcpy(raw + first, p->in_ring, sizeof(float) * (size_t)second);
            atomic_store_explicit(&p->in_read_pos, r + (uint64_t)n, memory_order_release);

            if (p->converter) {
                p->conv_in = raw;
                p->conv_in_frames = n;
                for (;;) {
                    UInt32 got = CHUNK * 4;
                    AudioBufferList o = {1, {{1, (UInt32)sizeof(conv), conv}}};
                    const OSStatus st = AudioConverterFillComplexBuffer(p->converter, conv_input, p, &got, &o, NULL);
                    if (got) push_48k(p, conv, (int)got);
                    if (st != noErr || got == 0) break;
                }
            } else {
                push_48k(p, raw, (int)n);
            }
        }
        if (atomic_load_explicit(&p->worker_stop, memory_order_acquire)) break;
        semaphore_wait(p->in_sem);
    }
    return NULL;
}

static OSStatus engine_io(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in, const AudioTimeStamp *in_t,
                          AudioBufferList *out, const AudioTimeStamp *out_t, void *ctx) {
    (void)dev;
    (void)now;
    (void)in;
    (void)in_t;
    (void)out_t;
    nn_pipeline_t *p = ctx;
    if (out->mNumberBuffers == 0 || !out->mBuffers[0].mData) return noErr;
    float *y = out->mBuffers[0].mData;  // driver format: interleaved stereo float
    const int frames = (int)(out->mBuffers[0].mDataByteSize / (2 * sizeof(float)));
    atomic_fetch_add_explicit(&p->io_inflight, 1, memory_order_acquire);
    if (atomic_load_explicit(&p->io_stopping, memory_order_acquire)) {
        memset(y, 0, (size_t)frames * 2 * sizeof(float));
    } else {
        nn_pipeline_pull_stereo(p, y, frames);
    }
    atomic_fetch_sub_explicit(&p->io_inflight, 1, memory_order_release);
    return noErr;
}

static Float64 device_rate(AudioObjectID dev) {
    AudioObjectPropertyAddress a = {kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    Float64 r = 0;
    UInt32 n = sizeof(r);
    AudioObjectGetPropertyData(dev, &a, 0, NULL, &n, &r);
    return r;
}

// Requests a buffer size and returns the one actually in effect, since the HAL may refuse or clamp it.
static UInt32 set_buffer_frames(AudioObjectID dev, AudioObjectPropertyScope scope, UInt32 frames) {
    AudioObjectPropertyAddress a = {kAudioDevicePropertyBufferFrameSize, scope, kAudioObjectPropertyElementMain};
    AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof(frames), &frames);
    UInt32 actual = frames, n = sizeof(actual);
    AudioObjectGetPropertyData(dev, &a, 0, NULL, &n, &actual);
    return actual;
}

static UInt32 get_buffer_frames(AudioObjectID dev, AudioObjectPropertyScope scope, UInt32 fallback) {
    AudioObjectPropertyAddress a = {kAudioDevicePropertyBufferFrameSize, scope, kAudioObjectPropertyElementMain};
    UInt32 actual = fallback, n = sizeof(actual);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &n, &actual) != noErr || actual == 0) return fallback;
    return actual;
}

static bool driver_supports_shm(AudioObjectID visible) {
    if (visible == 0) return false;
    AudioObjectPropertyAddress addr = {NN_SHM_PROP_SHMN, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    return AudioObjectHasProperty(visible, &addr);
}

static bool attach_driver_shm(nn_pipeline_t *p, AudioObjectID visible) {
    if (visible == 0) return false;

    uint64_t rnd = 0;
    arc4random_buf(&rnd, sizeof(rnd));
    char name[32];
    snprintf(name, sizeof(name), "/sm_%016llx", (unsigned long long)rnd);

    mode_t old_umask = umask(0);
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0644);
    umask(old_umask);
    if (fd < 0) return false;

    if (ftruncate(fd, (off_t)sizeof(nn_shm_ring)) != 0) {
        close(fd);
        shm_unlink(name);
        return false;
    }

    void *mapped = mmap(NULL, sizeof(nn_shm_ring), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        shm_unlink(name);
        return false;
    }

    nn_shm_ring *shm = (nn_shm_ring *)mapped;
    memset(shm, 0, sizeof(*shm));
    nn_shm_init_writer(shm, (uint32_t)p->target_fill, (uint32_t)p->drift_band, (uint32_t)p->high_water);

    CFStringRef cfName = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    AudioObjectPropertyAddress addr = {NN_SHM_PROP_SHMN, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    OSStatus st = cfName ? AudioObjectSetPropertyData(visible, &addr, 0, NULL, sizeof(CFStringRef), &cfName)
                         : kAudioHardwareIllegalOperationError;
    if (cfName) CFRelease(cfName);

    // Unlink immediately so no other process can discover or open the segment.
    shm_unlink(name);

    if (st != noErr) {
        munmap(mapped, sizeof(nn_shm_ring));
        return false;
    }
    p->shm = shm;
    p->visible = visible;
    return true;
}

static void detach_driver_shm(nn_pipeline_t *p) {
    if (!p->shm) return;
    atomic_store_explicit(&p->shm->active, 0, memory_order_release);
    if (p->visible != 0) {
        CFStringRef empty = CFSTR("");
        AudioObjectPropertyAddress addr = {NN_SHM_PROP_SHMN, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        AudioObjectSetPropertyData(p->visible, &addr, 0, NULL, sizeof(CFStringRef), &empty);
    }
    munmap(p->shm, sizeof(nn_shm_ring));
    p->shm = NULL;
    p->visible = 0;
}

// IOProcs normally receive native 32-bit float. Refuse anything else instead of playing garbage.
static bool input_is_float32(AudioObjectID dev) {
    AudioObjectPropertyAddress a = {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain};
    AudioObjectID stream = 0;
    UInt32 n = sizeof(stream);
    if (AudioObjectGetPropertyData(dev, &a, 0, NULL, &n, &stream) != noErr || n < sizeof(stream)) return false;
    if (stream == 0) return false;
    AudioObjectPropertyAddress f = {kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioStreamBasicDescription d;
    n = sizeof(d);
    if (AudioObjectGetPropertyData(stream, &f, 0, NULL, &n, &d) != noErr) return false;
    return d.mFormatID == kAudioFormatLinearPCM && (d.mFormatFlags & kAudioFormatFlagIsFloat) && d.mBitsPerChannel == 32;
}

// Prime the resampler off the real-time thread so any internal filter allocations happen before AudioDeviceStart.
static void warm_up_converter(nn_pipeline_t *p) {
    if (!p->converter) return;
    float silence[CHUNK] = {0};
    float out[CHUNK * 4];
    p->conv_in = silence;
    p->conv_in_frames = CHUNK;
    UInt32 got = CHUNK * 4;
    AudioBufferList o = {1, {{1, (UInt32)sizeof(out), out}}};
    AudioConverterFillComplexBuffer(p->converter, conv_input, p, &got, &o, NULL);
    AudioConverterReset(p->converter);
    p->conv_in = NULL;
    p->conv_in_frames = 0;
}

nn_pipeline_t *nn_pipeline_create(const char *weights_path) {
    if (!dfn_validate_weights(weights_path)) return NULL;
    nn_pipeline_t *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->weights_path = strdup(weights_path);
    if (!p->weights_path) {
        free(p);
        return NULL;
    }
    atomic_init(&p->enabled, true);
    atomic_init(&p->channel, 0);
    nn_pipeline_configure_ring(p, DFN_HOP, DFN_HOP);
    return p;
}

void nn_pipeline_destroy(nn_pipeline_t *p) {
    if (!p) return;
    nn_pipeline_stop(p);
    free(p->weights_path);
    free(p);
}

bool nn_pipeline_using_shm(const nn_pipeline_t *p) {
    return p && p->shm != NULL;
}

void nn_pipeline_set_enabled(nn_pipeline_t *p, bool enabled) { atomic_store(&p->enabled, enabled); }

void nn_pipeline_set_channel(nn_pipeline_t *p, int channel) {
    atomic_store_explicit(&p->channel, channel < 0 ? 0 : channel, memory_order_relaxed);
}

OSStatus nn_pipeline_start(nn_pipeline_t *p, AudioObjectID mic, AudioObjectID visible, AudioObjectID engine) {
    nn_pipeline_stop(p);
    if (p->mic_proc || p->engine_proc) return kAudioHardwareUnspecifiedError;
    p->hop_fill = 0;
    memset(p->raw_delay, 0, sizeof(p->raw_delay));
    p->raw_delay_i = 0;
    p->was_enabled = atomic_load(&p->enabled);
    p->primed = false;
    p->fill_avg = 0.f;
    p->last = 0.f;
    atomic_store(&p->write_pos, 0);
    atomic_store(&p->read_pos, 0);
    atomic_store(&p->in_write_pos, 0);
    atomic_store(&p->in_read_pos, 0);
    atomic_store(&p->worker_stop, false);
    atomic_store(&p->io_stopping, false);

    const Float64 rate = device_rate(mic);
    if (rate <= 0) return kAudioHardwareBadDeviceError;
    if (!input_is_float32(mic)) return kAudioDeviceUnsupportedFormatError;
    if (rate != 48000.0) {
        AudioStreamBasicDescription in = {rate, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked, 4, 1, 4, 1, 32, 0};
        AudioStreamBasicDescription o = in;
        o.mSampleRate = 48000.0;
        const OSStatus st = AudioConverterNew(&in, &o, &p->converter);
        if (st != noErr) return st;
    }

    // One hop per callback keeps wake-ups and latency low. The HAL clamps to the device's range.
    const UInt32 mic_frames = set_buffer_frames(mic, kAudioObjectPropertyScopeInput, (UInt32)(DFN_HOP * rate / 48000.0 + 0.5));
    const int burst = (int)((double)mic_frames * 48000.0 / rate + 0.5);

    OSStatus st = noErr;

    if (!p->in_ring) {
        p->in_ring = calloc(RING, sizeof(float));
        if (!p->in_ring) {
            st = kAudioHardwareUnspecifiedError;
            goto fail;
        }
    }

    // Prefer direct shared memory when supported by the driver (eliminates Stillmic Engine IO).
    // Only fall back to Stillmic Engine when the driver does not advertise the SHM property (v1).
    if (visible && driver_supports_shm(visible)) {
        const int vis_frames = (int)get_buffer_frames(visible, kAudioObjectPropertyScopeInput, DFN_HOP);
        nn_pipeline_configure_ring(p, burst, vis_frames);
        if (p->target_fill + DFN_HOP > RING) {
            st = kAudioDeviceUnsupportedFormatError;
            goto fail;
        }
        if (!attach_driver_shm(p, visible)) {
            st = kAudioHardwareIllegalOperationError;
            goto fail;
        }
    } else if (engine) {
        const int engine_frames = (int)set_buffer_frames(engine, kAudioObjectPropertyScopeOutput, DFN_HOP);
        nn_pipeline_configure_ring(p, burst, engine_frames);
        if (p->target_fill + DFN_HOP > RING) {
            st = kAudioDeviceUnsupportedFormatError;
            goto fail;
        }
        if (!p->ring) {
            p->ring = calloc(RING, sizeof(float));
            if (!p->ring) {
                st = kAudioHardwareUnspecifiedError;
                goto fail;
            }
        }
    } else if (visible) {
        st = kAudioHardwareBadDeviceError;
        goto fail;
    }

    // Spawn and pre-warm the dedicated inference thread BEFORE starting CoreAudio IO.
    if (!p->sems_init) {
        if (semaphore_create(mach_task_self(), &p->in_sem, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) {
            st = kAudioHardwareUnspecifiedError;
            goto fail;
        }
        if (semaphore_create(mach_task_self(), &p->ready_sem, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) {
            semaphore_destroy(mach_task_self(), p->in_sem);
            st = kAudioHardwareUnspecifiedError;
            goto fail;
        }
        p->sems_init = true;
    }
    atomic_store_explicit(&p->worker_ready_ok, false, memory_order_relaxed);
    if (pthread_create(&p->worker, NULL, worker_main, p) != 0) {
        st = kAudioHardwareUnspecifiedError;
        goto fail;
    }
    p->worker_started = true;
    semaphore_wait(p->ready_sem);
    if (!atomic_load_explicit(&p->worker_ready_ok, memory_order_acquire)) {
        st = kAudioHardwareUnspecifiedError;
        goto fail;
    }

    st = AudioDeviceCreateIOProcID(mic, mic_io, p, &p->mic_proc);
    if (st != noErr) goto fail;
    p->mic = mic;

    if (!p->shm && engine) {
        st = AudioDeviceCreateIOProcID(engine, engine_io, p, &p->engine_proc);
        if (st != noErr) goto fail;
        p->engine = engine;
        st = AudioDeviceStart(engine, p->engine_proc);
        if (st != noErr) goto fail;
    }

    st = AudioDeviceStart(mic, p->mic_proc);
    if (st != noErr) goto fail;
    return noErr;

fail:
    nn_pipeline_stop(p);
    return st;
}

static bool hal_teardown_ok(OSStatus st) {
    return st == noErr || st == kAudioHardwareBadDeviceError || st == kAudioHardwareBadObjectError;
}

void nn_pipeline_stop(nn_pipeline_t *p) {
    atomic_store_explicit(&p->io_stopping, true, memory_order_release);
    bool io_detached = true;

    if (p->mic_proc) {
        const OSStatus st1 = AudioDeviceStop(p->mic, p->mic_proc);
        const OSStatus st2 = AudioDeviceDestroyIOProcID(p->mic, p->mic_proc);
        if (hal_teardown_ok(st1) && hal_teardown_ok(st2)) {
            p->mic_proc = NULL;
        } else {
            io_detached = false;
        }
    }
    if (p->engine_proc) {
        const OSStatus st1 = AudioDeviceStop(p->engine, p->engine_proc);
        const OSStatus st2 = AudioDeviceDestroyIOProcID(p->engine, p->engine_proc);
        if (hal_teardown_ok(st1) && hal_teardown_ok(st2)) {
            p->engine_proc = NULL;
        } else {
            io_detached = false;
        }
    }

    // Wait briefly for any in-flight HAL callback to observe io_stopping and exit.
    for (int i = 0; i < 200 && atomic_load_explicit(&p->io_inflight, memory_order_acquire) != 0; i++) {
        usleep(1000);
    }
    const bool callbacks_quiesced = io_detached && atomic_load_explicit(&p->io_inflight, memory_order_acquire) == 0;

    if (p->worker_started) {
        atomic_store_explicit(&p->worker_stop, true, memory_order_release);
        semaphore_signal(p->in_sem);
        pthread_join(p->worker, NULL);
        p->worker_started = false;
    }
    if (p->sems_init && callbacks_quiesced) {
        semaphore_destroy(mach_task_self(), p->in_sem);
        semaphore_destroy(mach_task_self(), p->ready_sem);
        p->sems_init = false;
    }
    detach_driver_shm(p);
    if (p->converter) {
        AudioConverterDispose(p->converter);
        p->converter = NULL;
    }
    if (!p->mic_proc) p->mic = 0;
    if (!p->engine_proc) p->engine = 0;
    p->visible = 0;
    // Only the worker thread touches p->dfn, so destroying it after pthread_join is always safe.
    if (p->dfn) {
        dfn_destroy(p->dfn);
        p->dfn = NULL;
    }
    if (callbacks_quiesced) {
        if (p->in_ring) {
            free(p->in_ring);
            p->in_ring = NULL;
        }
        if (p->ring) {
            free(p->ring);
            p->ring = NULL;
        }
    }
    malloc_zone_pressure_relief(NULL, 0);
}
