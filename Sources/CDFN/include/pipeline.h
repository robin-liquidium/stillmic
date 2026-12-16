// Real-time path: physical mic -> DeepFilterNet3 -> Stillmic driver.
#ifndef NN_PIPELINE_H
#define NN_PIPELINE_H

#include <CoreAudio/CoreAudio.h>
#include <stdbool.h>

typedef struct nn_pipeline nn_pipeline_t;

nn_pipeline_t *nn_pipeline_create(const char *weights_path);
void nn_pipeline_destroy(nn_pipeline_t *p);

/// Starts audio IO. Prefers direct shared memory to `visible` when supported by the driver,
/// falling back to `engine` loopback for older drivers. Pass both 0 for capture-only benchmarking.
/// Returns noErr on success. Call from one non-real-time thread only.
OSStatus nn_pipeline_start(nn_pipeline_t *p, AudioObjectID mic, AudioObjectID visible, AudioObjectID engine);
void nn_pipeline_stop(nn_pipeline_t *p);

/// Returns true if the active pipeline is using direct driver shared memory (no Stillmic Engine IO).
bool nn_pipeline_using_shm(const nn_pipeline_t *p);

/// false passes the mic through unprocessed. Safe to call while running.
void nn_pipeline_set_enabled(nn_pipeline_t *p, bool enabled);

void nn_pipeline_set_aggressive(nn_pipeline_t *p, bool aggressive);

/// 0 mixes the first two input channels (default); 1..N selects that 1-based input channel.
/// Safe to call while running.
void nn_pipeline_set_channel(nn_pipeline_t *p, int channel);

/// Offline/test helpers for deterministic ring and buffering verification.
void nn_pipeline_configure_ring(nn_pipeline_t *p, int mic_burst, int engine_frames);
void nn_pipeline_feed_48k(nn_pipeline_t *p, const float *mono, int frames);
/// Pulls `frames` interleaved stereo samples. Returns 1 on underrun, 0 otherwise.
int nn_pipeline_pull_stereo(nn_pipeline_t *p, float *stereo_out, int frames);
int nn_pipeline_ring_fill(const nn_pipeline_t *p);

#endif
