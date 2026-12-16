#include "../../Sources/CDFN/include/nn_shm.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); failures++; } } while (0)

static void test_roundtrip_and_inactive(void) {
    nn_shm_ring *shm = calloc(1, sizeof(*shm));
    nn_shm_init_writer(shm, 1080, 120, 3000);

    nn_shm_consumer c;
    memset(&c, 0, sizeof(c));
    float out[480 * 2];
    bool stale = false;

    // Before target_fill is reached, output is silence and not stale.
    float hop[480];
    for (int i = 0; i < 480; i++) hop[i] = 0.25f;
    nn_shm_write(shm, hop, 480);
    CHECK(nn_shm_pull_stereo(&c, shm, out, 480, &stale) == 0, "pre-prime pull succeeds");
    CHECK(!stale, "active writer is not stale");
    CHECK(out[0] == 0.f && out[959] == 0.f, "pre-prime output is silence");

    // Reach target_fill (1440 >= 1080) and pull audio.
    nn_shm_write(shm, hop, 480);
    nn_shm_write(shm, hop, 480);
    CHECK(nn_shm_pull_stereo(&c, shm, out, 480, &stale) == 0, "primed pull succeeds");
    CHECK(fabsf(out[0] - 0.25f) < 1e-6f && fabsf(out[1] - 0.25f) < 1e-6f, "stereo mirrors mono");

    // Stopping writer (active = 0) immediately yields silence and marks stale.
    atomic_store_explicit(&shm->active, 0, memory_order_release);
    CHECK(nn_shm_pull_stereo(&c, shm, out, 480, &stale) == 1, "inactive writer returns underrun");
    CHECK(stale, "inactive writer marks stale");
    CHECK(out[0] == 0.f && out[959] == 0.f, "inactive writer outputs silence");
    free(shm);
}

static void test_stale_crash_timeout(void) {
    nn_shm_ring *shm = calloc(1, sizeof(*shm));
    nn_shm_init_writer(shm, 1080, 120, 3000);
    float hop[480];
    for (int i = 0; i < 480; i++) hop[i] = 0.5f;
    for (int k = 0; k < 4; k++) nn_shm_write(shm, hop, 480);

    nn_shm_consumer c;
    memset(&c, 0, sizeof(c));
    float out[480 * 2];
    bool stale = false;

    // Simulate writer dying (active stays 1, write_pos freezes).
    // Once buffered audio is consumed and underrun occurs, subsequent pulls must NEVER rewind
    // and replay already-consumed speech before the 250 ms stale timeout.
    bool saw_underrun = false;
    for (int k = 0; k < 30; k++) {
        int u = nn_shm_pull_stereo(&c, shm, out, 480, &stale);
        if (saw_underrun) {
            CHECK(out[0] == 0.f && out[959] == 0.f, "re-priming with frozen writer must not replay speech");
        }
        if (u != 0) saw_underrun = true;
    }
    CHECK(saw_underrun, "frozen writer eventually underruns");
    CHECK(stale, "frozen writer marks stale after >250 ms");
    CHECK(out[0] == 0.f && out[959] == 0.f, "frozen writer outputs silence");
    free(shm);
}

static void test_mid_wrap_overwrite_rejected(void) {
    nn_shm_ring *shm = calloc(1, sizeof(*shm));
    nn_shm_init_writer(shm, 1080, 120, 3000);
    float hop[480];
    for (int i = 0; i < 480; i++) hop[i] = 0.5f;
    for (int k = 0; k < 3; k++) nn_shm_write(shm, hop, 480);

    nn_shm_consumer c;
    memset(&c, 0, sizeof(c));
    float out[480 * 2];
    CHECK(nn_shm_pull_stereo(&c, shm, out, 480, NULL) == 0, "initial prime succeeds");
    // Simulate a producer mid-wrap overwriting slot at c.read_pos BEFORE publishing write_pos.
    uint64_t next_pos = c.read_pos + NN_SHM_RING_FRAMES;
    atomic_store_explicit(&shm->slots[c.read_pos & NN_SHM_RING_MASK], nn_shm_pack(next_pos, 0.99f), memory_order_relaxed);
    CHECK(nn_shm_pull_stereo(&c, shm, out, 480, NULL) == 1, "mismatched position tag triggers underrun");
    CHECK(out[0] == 0.f && out[959] == 0.f, "mismatched position tag outputs silence");
    free(shm);
}

static void test_stall_snap_and_drift(void) {
    nn_shm_ring *shm = calloc(1, sizeof(*shm));
    nn_shm_consumer c;
    float out[512 * 2];
    float hop[480];
    for (int i = 0; i < 480; i++) hop[i] = 0.1f;

    // 1. Stall backlog recovery: 50 hops written while consumer stalled -> instant snap.
    nn_shm_init_writer(shm, 1080, 120, 3000);
    memset(&c, 0, sizeof(c));
    for (int k = 0; k < 3; k++) nn_shm_write(shm, hop, 480);
    nn_shm_pull_stereo(&c, shm, out, 480, NULL);
    for (int k = 0; k < 50; k++) nn_shm_write(shm, hop, 480);
    CHECK(nn_shm_pull_stereo(&c, shm, out, 480, NULL) == 0, "stall recovery pull succeeds");
    uint64_t remaining = atomic_load(&shm->write_pos) - c.read_pos;
    CHECK(remaining <= 1080, "stall recovery snaps backlog immediately");

    // 2. Clock drift simulation: 10 minutes across +/-100 ppm and 480/512 buffers -> 0 underruns.
    const double ppms[] = {-100.0, -20.0, 20.0, 100.0};
    const uint32_t cons_sizes[] = {480, 512};
    for (int ci = 0; ci < 2; ci++) {
        uint32_t cf = cons_sizes[ci];
        uint32_t target = cf <= 480 ? 1080 : cf + 2 * 480;
        for (int pi = 0; pi < 4; pi++) {
            memset(shm, 0, sizeof(*shm));
            nn_shm_init_writer(shm, target, 120, target + 4 * 480);
            memset(&c, 0, sizeof(c));

            double micStep = 480.0 / (48000.0 * (1.0 + ppms[pi] * 1e-6));
            double conStep = (double)cf / 48000.0;
            double nextMic = 0.0, nextCon = 0.0;
            bool primed = false;
            int underruns = 0;
            while (nextMic < 600.0 || nextCon < 600.0) {
                if (nextMic <= nextCon) {
                    nn_shm_write(shm, hop, 480);
                    nextMic += micStep;
                } else {
                    int u = nn_shm_pull_stereo(&c, shm, out, cf, NULL);
                    if (primed && u != 0) underruns++;
                    if (!primed && c.primed) primed = true;
                    nextCon += conStep;
                }
            }
            CHECK(underruns == 0, "SHM clock drift must have zero underruns");
        }
    }
    free(shm);
}

int main(void) {
    test_roundtrip_and_inactive();
    test_stale_crash_timeout();
    test_mid_wrap_overwrite_rejected();
    test_stall_snap_and_drift();
    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("nn_shm: all tests passed\n");
    return 0;
}
