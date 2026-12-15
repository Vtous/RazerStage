#include "audio_router.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <notify.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VIRTUAL_UID         "com.local.razerstage.device"
#define LEVIATHAN_UID       "BuiltInHeadphoneOutputDevice"
#define BUILTIN_SPEAKER_UID "BuiltInSpeakerDevice"
#define kRazerStageProperty_AudioChunk ((AudioObjectPropertySelector)'rsbf')
#define kAudioServicesProperty_AlertVolume ((AudioServicesPropertyID)'ssvl')

#define SAMPLE_RATE      48000.0f
#define RING_FRAMES      16384        // 341 ms stereo float32 (~128 KB per speaker)
#define RING_MASK        (RING_FRAMES - 1)
#define TAP_RING_FRAMES  8192         // 170 ms 6ch float32 (~192 KB, dynamically allocated only while active)
#define TAP_RING_MASK    (TAP_RING_FRAMES - 1)
#define BASE_FILL        1536.0       // ~32 ms smooth jitter/drift buffer

#define IDLE_SUSPEND_NS  (8ULL * 1000000000ULL) // 8s silence -> stop hardware streams & enter zero-CPU sleep
#define ACTIVE_POLL_US   14000                  // ~71 Hz while audio is actively playing (vs 250 Hz before)
#define SILENT_POLL_US   80000                  // ~12.5 Hz only if an app holds an open silent stream

typedef struct {
    float samples[RING_FRAMES * 2]; // interleaved stereo
    _Atomic uint64_t write_pos;
    double read_pos;
    bool primed;
    int fade_in_remaining;
    _Atomic float target_delay_frames;
} stereo_ring_t;

typedef struct {
    float *samples; // dynamically allocated [TAP_RING_FRAMES * 6] only when slot is in use
    _Atomic bool active;
    _Atomic uint64_t write_pos;
    _Atomic uint64_t read_pos;
    pthread_mutex_t mutex;
} tap_ring_t;

static stereo_ring_t gRingNommo;
static stereo_ring_t gRingLevi;
static tap_ring_t    gTapRings[RS_MAX_TAP_SLOTS];
static bool          gTapMutexesInited = false;

static pthread_mutex_t gCtrlMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gWakeMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  gWakeCond  = PTHREAD_COND_INITIALIZER;

static rs_state_callback_t gOnChange = NULL;

static AudioDeviceID gVirtualDev = kAudioObjectUnknown;
static _Atomic uint32_t gVirtualDevAtomic = kAudioObjectUnknown;
static AudioDeviceID gNommoDev   = kAudioObjectUnknown;
static AudioDeviceID gLeviDev    = kAudioObjectUnknown;
static AudioDeviceID gBuiltInDev = kAudioObjectUnknown;

static AudioDeviceIOProcID gNommoProc = NULL;
static AudioDeviceIOProcID gLeviProc  = NULL;
static bool gNommoRunning = false;
static bool gLeviRunning  = false;

static pthread_t gPullThread;
static bool gPullThreadCreated = false;
static _Atomic bool gPullThreadRunning = false;
static _Atomic bool gPullSleeping      = false;
static _Atomic bool gVirtualIORunning  = false;
static _Atomic bool gOutputsSuspended  = true;

static bool gRunning = false;
static bool gAlertUsesBuiltin = false;
static bool gVirtualListenersAttached = false;
static AudioDeviceID gListenedVirtualDev = kAudioObjectUnknown;

// Real-time atomic DSP parameters
static _Atomic float    gMasterVolScalar = 0.25f;
static _Atomic uint32_t gMasterMuted     = 0;
static _Atomic float    gNommoGain       = 1.0f;
static _Atomic float    gLeviGain        = 1.0f;
static _Atomic float    gDelayMs         = 0.0f;
static _Atomic int      gMode            = RS_MODE_CINEMA_31;

// DSP thread smoothed state & meters
static float gSmoothMaster = 0.0f;
static float gSmoothNommo  = 1.0f;
static float gSmoothLevi   = 1.0f;
static int   gSurroundHoldFrames = 0;
static _Atomic uint32_t gSurroundActive = 0;
static _Atomic float gPeakNommo = 0.0f;
static _Atomic float gPeakLevi  = 0.0f;

// Test tone state (4 segments: L -> C -> R -> Sync chord)
static _Atomic int gTestToneFrame = -1;
#define TEST_TONE_TOTAL_FRAMES (48000 * 3)

static void notify_ui(void);

static inline bool mode_needs_nommo(rs_mode_t m, bool testActive) {
    if (testActive) return true;
    return (m == RS_MODE_CINEMA_31 || m == RS_MODE_MUSIC_SYNC || m == RS_MODE_NOMMO_ONLY);
}

static inline bool mode_needs_levi(rs_mode_t m, bool testActive) {
    if (testActive) return true;
    return (m == RS_MODE_CINEMA_31 || m == RS_MODE_MUSIC_SYNC || m == RS_MODE_LEVI_ONLY);
}

static void wake_pull_thread(void) {
    pthread_mutex_lock(&gWakeMutex);
    pthread_cond_signal(&gWakeCond);
    pthread_mutex_unlock(&gWakeMutex);
}

static inline float soft_clip(float x) {
    if (x > 0.98f) return 0.98f + 0.02f * tanhf((x - 0.98f) * 50.0f);
    if (x < -0.98f) return -0.98f + 0.02f * tanhf((x + 0.98f) * 50.0f);
    return x;
}

static inline float master_scalar_to_linear(float scalar, bool muted) {
    if (muted || scalar <= 0.002f) return 0.0f;
    if (scalar >= 1.0f) return 1.0f;
    return scalar * scalar * scalar;
}

static void ring_reset(stereo_ring_t *r) {
    memset(r->samples, 0, sizeof(r->samples));
    atomic_store_explicit(&r->write_pos, 0, memory_order_release);
    r->read_pos = 0.0;
    r->primed = false;
    r->fade_in_remaining = 0;
}

static inline void ring_write_frame(stereo_ring_t *r, uint64_t pos, float l, float s_r) {
    uint32_t idx = (uint32_t)(pos & RING_MASK);
    r->samples[idx * 2]     = l;
    r->samples[idx * 2 + 1] = s_r;
}

static void ring_read_block(stereo_ring_t *r, AudioBufferList *outData, UInt32 frameCount) {
    uint64_t wpos = atomic_load_explicit(&r->write_pos, memory_order_acquire);
    double targetFill = BASE_FILL + (double)atomic_load_explicit(&r->target_delay_frames, memory_order_relaxed);
    if (targetFill < 512.0) targetFill = 512.0;
    if (targetFill > 10000.0) targetFill = 10000.0;

    if (!r->primed) {
        double availFromPos = (double)wpos - r->read_pos;
        if (availFromPos < targetFill) {
            for (UInt32 b = 0; b < outData->mNumberBuffers; b++) {
                memset(outData->mBuffers[b].mData, 0, outData->mBuffers[b].mDataByteSize);
            }
            return;
        }
        r->read_pos = (double)wpos - targetFill;
        r->primed = true;
        r->fade_in_remaining = 64;
    }

    double avail = (double)wpos - r->read_pos;
    if (avail < (double)frameCount + 16.0) {
        for (UInt32 b = 0; b < outData->mNumberBuffers; b++) {
            memset(outData->mBuffers[b].mData, 0, outData->mBuffers[b].mDataByteSize);
        }
        r->read_pos = (double)wpos;
        r->primed = false;
        return;
    }

    if (avail > targetFill + 6144.0) {
        r->read_pos = (double)wpos - targetFill;
        r->fade_in_remaining = 64;
        avail = targetFill;
    }

    double error = avail - targetFill;
    double step = 1.0 + error * 0.000015;
    if (step < 0.998) step = 0.998;
    if (step > 1.002) step = 1.002;

    bool interleaved = (outData->mNumberBuffers == 1 && outData->mBuffers[0].mNumberChannels >= 2);
    float *out0 = (outData->mNumberBuffers >= 1) ? (float *)outData->mBuffers[0].mData : NULL;
    float *out1 = (outData->mNumberBuffers >= 2) ? (float *)outData->mBuffers[1].mData : NULL;
    UInt32 stride = interleaved ? outData->mBuffers[0].mNumberChannels : 1;

    for (UInt32 i = 0; i < frameCount; i++) {
        uint64_t p0 = (uint64_t)r->read_pos;
        float frac = (float)(r->read_pos - (double)p0);
        uint32_t i0 = (uint32_t)(p0 & RING_MASK);
        uint32_t i1 = (uint32_t)((p0 + 1) & RING_MASK);

        float l  = r->samples[i0 * 2]     + frac * (r->samples[i1 * 2]     - r->samples[i0 * 2]);
        float rr = r->samples[i0 * 2 + 1] + frac * (r->samples[i1 * 2 + 1] - r->samples[i0 * 2 + 1]);

        if (r->fade_in_remaining > 0) {
            float fade = (64.0f - (float)r->fade_in_remaining) / 64.0f;
            l *= fade;
            rr *= fade;
            r->fade_in_remaining--;
        }

        if (interleaved && out0) {
            out0[i * stride]     = l;
            out0[i * stride + 1] = rr;
            for (UInt32 c = 2; c < stride; c++) out0[i * stride + c] = 0.0f;
        } else {
            if (out0) out0[i] = l;
            if (out1) out1[i] = rr;
        }

        r->read_pos += step;
    }
}

// MARK: - Dynamic Tapped App Ring Buffer API (Zero RAM when idle!)

static void ensure_tap_mutexes_inited(void) {
    if (gTapMutexesInited) return;
    for (int i = 0; i < RS_MAX_TAP_SLOTS; i++) {
        pthread_mutex_init(&gTapRings[i].mutex, NULL);
        gTapRings[i].samples = NULL;
        atomic_store_explicit(&gTapRings[i].active, false, memory_order_relaxed);
        atomic_store_explicit(&gTapRings[i].write_pos, 0, memory_order_relaxed);
        atomic_store_explicit(&gTapRings[i].read_pos, 0, memory_order_relaxed);
    }
    gTapMutexesInited = true;
}

void router_tap_alloc_slot(int slot) {
    if (slot < 0 || slot >= RS_MAX_TAP_SLOTS) return;
    ensure_tap_mutexes_inited();
    tap_ring_t *tr = &gTapRings[slot];
    pthread_mutex_lock(&tr->mutex);
    if (!tr->samples) {
        tr->samples = (float *)calloc(TAP_RING_FRAMES * 6, sizeof(float));
    }
    atomic_store_explicit(&tr->write_pos, 0, memory_order_relaxed);
    atomic_store_explicit(&tr->read_pos, 0, memory_order_relaxed);
    atomic_store_explicit(&tr->active, tr->samples != NULL, memory_order_release);
    pthread_mutex_unlock(&tr->mutex);
}

void router_tap_free_slot(int slot) {
    if (slot < 0 || slot >= RS_MAX_TAP_SLOTS || !gTapMutexesInited) return;
    tap_ring_t *tr = &gTapRings[slot];
    pthread_mutex_lock(&tr->mutex);
    atomic_store_explicit(&tr->active, false, memory_order_release);
    if (tr->samples) {
        free(tr->samples);
        tr->samples = NULL;
    }
    atomic_store_explicit(&tr->write_pos, 0, memory_order_relaxed);
    atomic_store_explicit(&tr->read_pos, 0, memory_order_relaxed);
    pthread_mutex_unlock(&tr->mutex);
}

void router_tap_clear_slot(int slot) {
    if (slot < 0 || slot >= RS_MAX_TAP_SLOTS || !gTapMutexesInited) return;
    tap_ring_t *tr = &gTapRings[slot];
    uint64_t w = atomic_load_explicit(&tr->write_pos, memory_order_acquire);
    atomic_store_explicit(&tr->read_pos, w, memory_order_release);
}

void router_tap_push_6ch(int slot, const float *interleaved_6ch, uint32_t frame_count) {
    if (slot < 0 || slot >= RS_MAX_TAP_SLOTS || !interleaved_6ch || frame_count == 0 || !gTapMutexesInited) return;
    tap_ring_t *tr = &gTapRings[slot];
    if (!atomic_load_explicit(&tr->active, memory_order_acquire)) return;

    pthread_mutex_lock(&tr->mutex);
    if (tr->samples) {
        uint64_t w = atomic_load_explicit(&tr->write_pos, memory_order_relaxed);
        for (uint32_t i = 0; i < frame_count; i++) {
            uint32_t idx = (uint32_t)((w + i) & TAP_RING_MASK);
            memcpy(&tr->samples[idx * 6], &interleaved_6ch[i * 6], sizeof(float) * 6);
        }
        atomic_store_explicit(&tr->write_pos, w + frame_count, memory_order_release);
    }
    pthread_mutex_unlock(&tr->mutex);

    if (atomic_load_explicit(&gPullSleeping, memory_order_acquire)) {
        wake_pull_thread();
    }
}

static uint32_t tap_max_available(void) {
    if (!gTapMutexesInited) return 0;
    uint32_t maxA = 0;
    for (int s = 0; s < RS_MAX_TAP_SLOTS; s++) {
        if (!atomic_load_explicit(&gTapRings[s].active, memory_order_acquire)) continue;
        uint64_t w = atomic_load_explicit(&gTapRings[s].write_pos, memory_order_acquire);
        uint64_t r = atomic_load_explicit(&gTapRings[s].read_pos, memory_order_relaxed);
        if (w > r) {
            uint64_t diff = w - r;
            if (diff > TAP_RING_FRAMES - 1024) {
                r = w - 1024;
                atomic_store_explicit(&gTapRings[s].read_pos, r, memory_order_release);
                diff = 1024;
            }
            if ((uint32_t)diff > maxA) maxA = (uint32_t)diff;
        }
    }
    return maxA;
}

static bool tap_has_audible_signal(void) {
    if (!gTapMutexesInited) return false;
    for (int s = 0; s < RS_MAX_TAP_SLOTS; s++) {
        if (!atomic_load_explicit(&gTapRings[s].active, memory_order_acquire)) continue;
        tap_ring_t *tr = &gTapRings[s];
        pthread_mutex_lock(&tr->mutex);
        bool audible = false;
        if (tr->samples) {
            uint64_t w = atomic_load_explicit(&tr->write_pos, memory_order_acquire);
            uint64_t r = atomic_load_explicit(&tr->read_pos, memory_order_relaxed);
            uint64_t avail = (w > r) ? (w - r) : 0;
            if (avail > 1024) avail = 1024;
            for (uint64_t i = 0; i < avail; i++) {
                uint32_t idx = (uint32_t)((r + i) & TAP_RING_MASK);
                const float *f = &tr->samples[idx * 6];
                if (fabsf(f[0]) > 1e-5f || fabsf(f[1]) > 1e-5f || fabsf(f[2]) > 1e-5f) {
                    audible = true;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&tr->mutex);
        if (audible) return true;
    }
    return false;
}

static void tap_sum_into_6ch(float *sum6, uint32_t frameCount) {
    memset(sum6, 0, sizeof(float) * 6 * frameCount);
    if (!gTapMutexesInited) return;

    for (int s = 0; s < RS_MAX_TAP_SLOTS; s++) {
        if (!atomic_load_explicit(&gTapRings[s].active, memory_order_acquire)) continue;
        tap_ring_t *tr = &gTapRings[s];
        pthread_mutex_lock(&tr->mutex);
        if (tr->samples) {
            uint64_t w = atomic_load_explicit(&tr->write_pos, memory_order_acquire);
            uint64_t r = atomic_load_explicit(&tr->read_pos, memory_order_relaxed);
            if (w > r) {
                uint64_t avail = w - r;
                if (avail > 4096) {
                    r = w - 1024;
                    avail = 1024;
                }
                uint32_t take = (avail < frameCount) ? (uint32_t)avail : frameCount;
                for (uint32_t i = 0; i < take; i++) {
                    uint32_t idx = (uint32_t)((r + i) & TAP_RING_MASK);
                    for (int c = 0; c < 6; c++) {
                        sum6[i * 6 + c] += tr->samples[idx * 6 + c];
                    }
                }
                atomic_store_explicit(&tr->read_pos, r + take, memory_order_release);
            }
        }
        pthread_mutex_unlock(&tr->mutex);
    }
}

// MARK: - DSP Matrix Processor (called from Pull Thread)

static float gTapSum6[2048 * 6];

static void process_dsp_frames(const float *in, UInt32 frameCount, bool inputIsValid, bool mixTappedApps) {
    if (frameCount > 2048) frameCount = 2048;

    if (mixTappedApps) {
        tap_sum_into_6ch(gTapSum6, frameCount);
    }

    float masterScalar = atomic_load_explicit(&gMasterVolScalar, memory_order_relaxed);
    bool masterMuted   = (atomic_load_explicit(&gMasterMuted, memory_order_relaxed) != 0);
    float targetMaster = master_scalar_to_linear(masterScalar, masterMuted);
    float targetNommo  = atomic_load_explicit(&gNommoGain, memory_order_relaxed);
    float targetLevi   = atomic_load_explicit(&gLeviGain, memory_order_relaxed);
    rs_mode_t mode     = (rs_mode_t)atomic_load_explicit(&gMode, memory_order_relaxed);
    int testFrame      = atomic_load_explicit(&gTestToneFrame, memory_order_relaxed);
    bool testActive    = (testFrame >= 0 && testFrame < TEST_TONE_TOTAL_FRAMES);

    bool needNommo = mode_needs_nommo(mode, testActive);
    bool needLevi  = mode_needs_levi(mode, testActive);

    bool blockHasSurround = false;
    for (UInt32 i = 0; i < frameCount; i++) {
        float c2 = (inputIsValid && in ? in[i * 6 + 2] : 0.0f) + (mixTappedApps ? gTapSum6[i * 6 + 2] : 0.0f);
        float c3 = (inputIsValid && in ? in[i * 6 + 3] : 0.0f) + (mixTappedApps ? gTapSum6[i * 6 + 3] : 0.0f);
        float c4 = (inputIsValid && in ? in[i * 6 + 4] : 0.0f) + (mixTappedApps ? gTapSum6[i * 6 + 4] : 0.0f);
        float c5 = (inputIsValid && in ? in[i * 6 + 5] : 0.0f) + (mixTappedApps ? gTapSum6[i * 6 + 5] : 0.0f);
        if (fabsf(c2) > 1e-4f || fabsf(c3) > 1e-4f || fabsf(c4) > 1e-4f || fabsf(c5) > 1e-4f) {
            blockHasSurround = true;
            break;
        }
    }
    if (blockHasSurround) {
        gSurroundHoldFrames = 48000 * 2;
    } else if (gSurroundHoldFrames > 0) {
        gSurroundHoldFrames -= (int)frameCount;
        if (gSurroundHoldFrames < 0) gSurroundHoldFrames = 0;
    }
    bool is51 = (gSurroundHoldFrames > 0);
    atomic_store_explicit(&gSurroundActive, is51 ? 1 : 0, memory_order_relaxed);

    uint64_t wNommo = atomic_load_explicit(&gRingNommo.write_pos, memory_order_relaxed);
    uint64_t wLevi  = atomic_load_explicit(&gRingLevi.write_pos, memory_order_relaxed);

    const float smoothAlpha = 0.0015f; // ~14ms silky volume ramp
    float blkPeakN = 0.0f;
    float blkPeakL = 0.0f;

    for (UInt32 i = 0; i < frameCount; i++) {
        gSmoothMaster += (targetMaster - gSmoothMaster) * smoothAlpha;
        gSmoothNommo  += (targetNommo  - gSmoothNommo)  * smoothAlpha;
        gSmoothLevi   += (targetLevi   - gSmoothLevi)   * smoothAlpha;

        float L = 0.0f, R = 0.0f, C = 0.0f, LFE = 0.0f, Ls = 0.0f, Rs = 0.0f;
        if (inputIsValid && in) {
            L   = in[i * 6 + 0];
            R   = in[i * 6 + 1];
            C   = in[i * 6 + 2];
            LFE = in[i * 6 + 3];
            Ls  = in[i * 6 + 4];
            Rs  = in[i * 6 + 5];
        }
        if (mixTappedApps) {
            L   += gTapSum6[i * 6 + 0];
            R   += gTapSum6[i * 6 + 1];
            C   += gTapSum6[i * 6 + 2];
            LFE += gTapSum6[i * 6 + 3];
            Ls  += gTapSum6[i * 6 + 4];
            Rs  += gTapSum6[i * 6 + 5];
        }

        float nL = 0.0f, nR = 0.0f;
        float lL = 0.0f, lR = 0.0f;

        if (testFrame >= 0 && testFrame < TEST_TONE_TOTAL_FRAMES) {
            float tSec = (float)testFrame / SAMPLE_RATE;
            float segLocal = -1.0f;
            int seg = -1;
            if (tSec >= 0.00f && tSec < 0.65f)      { seg = 0; segLocal = tSec - 0.00f; }
            else if (tSec >= 0.75f && tSec < 1.40f) { seg = 1; segLocal = tSec - 0.75f; }
            else if (tSec >= 1.50f && tSec < 2.15f) { seg = 2; segLocal = tSec - 1.50f; }
            else if (tSec >= 2.25f && tSec < 2.95f) { seg = 3; segLocal = tSec - 2.25f; }

            if (seg >= 0) {
                float env = 1.0f;
                if (segLocal < 0.02f) env = segLocal / 0.02f;
                else if (segLocal > 0.50f) env = fmaxf(0.0f, (0.65f - segLocal) / 0.15f);
                float amp = 0.35f * env;
                if (seg == 0) {
                    float s = amp * sinf(2.0f * (float)M_PI * 440.0f * segLocal);
                    nL = s; nR = 0.0f;
                } else if (seg == 1) {
                    float s = amp * sinf(2.0f * (float)M_PI * 554.37f * segLocal);
                    lL = s; lR = s;
                } else if (seg == 2) {
                    float s = amp * sinf(2.0f * (float)M_PI * 659.25f * segLocal);
                    nL = 0.0f; nR = s;
                } else if (seg == 3) {
                    float s = amp * 0.45f * (
                        sinf(2.0f * (float)M_PI * 440.0f * segLocal) +
                        sinf(2.0f * (float)M_PI * 554.37f * segLocal) +
                        sinf(2.0f * (float)M_PI * 659.25f * segLocal)
                    );
                    nL = s; nR = s; lL = s; lR = s;
                }
            }
            testFrame++;
            if (testFrame >= TEST_TONE_TOTAL_FRAMES) testFrame = -1;
        } else {
            switch (mode) {
                case RS_MODE_CINEMA_31:
                    if (is51) {
                        nL = L + 0.707f * Ls + 0.50f * LFE + 0.12f * C;
                        nR = R + 0.707f * Rs + 0.50f * LFE + 0.12f * C;
                        lL = 0.90f * C + 0.22f * L + 0.20f * LFE;
                        lR = 0.90f * C + 0.22f * R + 0.20f * LFE;
                    } else {
                        float mid  = 0.5f * (L + R);
                        float side = 0.5f * (L - R);
                        nL = 0.65f * mid + 1.05f * side;
                        nR = 0.65f * mid - 1.05f * side;
                        lL = 0.85f * mid + 0.15f * L;
                        lR = 0.85f * mid + 0.15f * R;
                    }
                    break;
                case RS_MODE_MUSIC_SYNC: {
                    float dL = L + 0.707f * C + 0.707f * Ls + 0.5f * LFE;
                    float dR = R + 0.707f * C + 0.707f * Rs + 0.5f * LFE;
                    nL = dL; nR = dR;
                    lL = dL; lR = dR;
                    break;
                }
                case RS_MODE_NOMMO_ONLY: {
                    nL = L + 0.707f * C + 0.707f * Ls + 0.5f * LFE;
                    nR = R + 0.707f * C + 0.707f * Rs + 0.5f * LFE;
                    break;
                }
                case RS_MODE_LEVI_ONLY: {
                    lL = L + 0.707f * C + 0.707f * Ls + 0.5f * LFE;
                    lR = R + 0.707f * C + 0.707f * Rs + 0.5f * LFE;
                    break;
                }
            }
        }

        if (gSmoothMaster > 1e-6f) {
            if (needNommo) {
                float mN = fmaxf(fabsf(nL * gSmoothNommo), fabsf(nR * gSmoothNommo));
                if (mN > blkPeakN) blkPeakN = mN;
            }
            if (needLevi) {
                float mL = fmaxf(fabsf(lL * gSmoothLevi), fabsf(lR * gSmoothLevi));
                if (mL > blkPeakL) blkPeakL = mL;
            }
        }

        if (needNommo) {
            float gN = gSmoothMaster * gSmoothNommo;
            ring_write_frame(&gRingNommo, wNommo++, soft_clip(nL * gN), soft_clip(nR * gN));
        }
        if (needLevi) {
            float gL = gSmoothMaster * gSmoothLevi;
            ring_write_frame(&gRingLevi, wLevi++, soft_clip(lL * gL), soft_clip(lR * gL));
        }
    }

    float prevN = atomic_load_explicit(&gPeakNommo, memory_order_relaxed);
    float prevL = atomic_load_explicit(&gPeakLevi,  memory_order_relaxed);
    atomic_store_explicit(&gPeakNommo, needNommo ? ((blkPeakN > prevN) ? blkPeakN : (prevN * 0.82f + blkPeakN * 0.18f)) : 0.0f, memory_order_relaxed);
    atomic_store_explicit(&gPeakLevi,  needLevi  ? ((blkPeakL > prevL) ? blkPeakL : (prevL * 0.82f + blkPeakL * 0.18f)) : 0.0f, memory_order_relaxed);

    if (testFrame != atomic_load_explicit(&gTestToneFrame, memory_order_relaxed)) {
        atomic_store_explicit(&gTestToneFrame, testFrame, memory_order_relaxed);
    }
    if (needNommo) {
        atomic_store_explicit(&gRingNommo.write_pos, wNommo, memory_order_release);
    }
    if (needLevi) {
        atomic_store_explicit(&gRingLevi.write_pos, wLevi, memory_order_release);
    }
}

// MARK: - Per-Mode Hardware Stream Control (Only run the speaker(s) actually needed!)

static void sync_streams_for_mode_locked(bool testActive) {
    if (!gRunning || atomic_load_explicit(&gOutputsSuspended, memory_order_relaxed)) return;
    rs_mode_t mode = (rs_mode_t)atomic_load_explicit(&gMode, memory_order_relaxed);
    bool wantNommo = mode_needs_nommo(mode, testActive);
    bool wantLevi  = mode_needs_levi(mode, testActive);

    if (gNommoDev != kAudioObjectUnknown && gNommoProc) {
        if (wantNommo && !gNommoRunning) {
            ring_reset(&gRingNommo);
            if (AudioDeviceStart(gNommoDev, gNommoProc) == noErr) {
                gNommoRunning = true;
            }
        } else if (!wantNommo && gNommoRunning) {
            AudioDeviceStop(gNommoDev, gNommoProc);
            gNommoRunning = false;
            atomic_store_explicit(&gPeakNommo, 0.0f, memory_order_relaxed);
        }
    }

    if (gLeviDev != kAudioObjectUnknown && gLeviProc) {
        if (wantLevi && !gLeviRunning) {
            ring_reset(&gRingLevi);
            if (AudioDeviceStart(gLeviDev, gLeviProc) == noErr) {
                gLeviRunning = true;
            }
        } else if (!wantLevi && gLeviRunning) {
            AudioDeviceStop(gLeviDev, gLeviProc);
            gLeviRunning = false;
            atomic_store_explicit(&gPeakLevi, 0.0f, memory_order_relaxed);
        }
    }
}

static void suspend_outputs_sync(void) {
    if (pthread_mutex_trylock(&gCtrlMutex) != 0) return;
    bool changed = false;
    if (gRunning && !atomic_load_explicit(&gOutputsSuspended, memory_order_relaxed)) {
        if (gNommoDev != kAudioObjectUnknown && gNommoProc && gNommoRunning) {
            AudioDeviceStop(gNommoDev, gNommoProc);
            gNommoRunning = false;
        }
        if (gLeviDev != kAudioObjectUnknown && gLeviProc && gLeviRunning) {
            AudioDeviceStop(gLeviDev, gLeviProc);
            gLeviRunning = false;
        }
        atomic_store_explicit(&gPeakNommo, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&gPeakLevi,  0.0f, memory_order_relaxed);
        atomic_store_explicit(&gOutputsSuspended, true, memory_order_release);
        changed = true;
    }
    pthread_mutex_unlock(&gCtrlMutex);
    if (changed) notify_ui();
}

static void resume_outputs_sync(bool testActive) {
    if (pthread_mutex_trylock(&gCtrlMutex) != 0) return;
    bool changed = false;
    if (gRunning) {
        if (atomic_load_explicit(&gOutputsSuspended, memory_order_relaxed)) {
            atomic_store_explicit(&gOutputsSuspended, false, memory_order_release);
            changed = true;
        }
        sync_streams_for_mode_locked(testActive);
    }
    pthread_mutex_unlock(&gCtrlMutex);
    if (changed) notify_ui();
}

static bool buffer_has_signal(const float *buf, uint32_t sampleCount) {
    if (!buf) return false;
    for (uint32_t i = 0; i < sampleCount; i++) {
        if (fabsf(buf[i]) > 1e-5f) return true;
    }
    return false;
}

static bool query_device_running_somewhere(AudioDeviceID dev) {
    if (dev == kAudioObjectUnknown) return false;
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyDeviceIsRunningSomewhere,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 val = 0;
    UInt32 sz = sizeof(val);
    if (AudioObjectGetPropertyData(dev, &addr, 0, NULL, &sz, &val) == noErr) {
        return val != 0;
    }
    return false;
}

static void *pullThreadMain(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    AudioObjectPropertyAddress chunkAddr = {
        kRazerStageProperty_AudioChunk,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };

    struct mach_timebase_info tb;
    mach_timebase_info(&tb);
    uint64_t lastDriverNs = 0;
    uint64_t lastDriverActiveNs = 0;
    uint64_t lastAudibleNs = mach_absolute_time() * tb.numer / tb.denom;
    bool prevTestActive = false;

    while (atomic_load_explicit(&gPullThreadRunning, memory_order_acquire)) {
        AudioDeviceID vdev = (AudioDeviceID)atomic_load_explicit(&gVirtualDevAtomic, memory_order_relaxed);
        uint64_t nowNs = mach_absolute_time() * tb.numer / tb.denom;
        bool virtRunning = atomic_load_explicit(&gVirtualIORunning, memory_order_acquire);
        int testFrameNow = atomic_load_explicit(&gTestToneFrame, memory_order_relaxed);
        bool testActive  = (testFrameNow >= 0 && testFrameNow < TEST_TONE_TOTAL_FRAMES);

        if (virtRunning) {
            lastDriverActiveNs = nowNs;
        }

        // Re-sync streams right after test tone ends (e.g., stop Nommo again if in LEVI_ONLY mode)
        if (prevTestActive && !testActive) {
            if (pthread_mutex_trylock(&gCtrlMutex) == 0) {
                sync_streams_for_mode_locked(false);
                pthread_mutex_unlock(&gCtrlMutex);
            }
        }
        prevTestActive = testActive;

        bool gotAudio = false;
        bool hasAudibleSignal = false;
        bool needMoreChunks = false;

        // Only query virtual driver via XPC when CoreAudio reports active IO (or 200ms drain tail)
        bool shouldPullDriver = (vdev != kAudioObjectUnknown) &&
                                (virtRunning || (lastDriverActiveNs > 0 && (nowNs - lastDriverActiveNs) < 200000000ULL));

        if (shouldPullDriver) {
            CFPropertyListRef plist = NULL;
            UInt32 size = sizeof(plist);
            OSStatus st = AudioObjectGetPropertyData(vdev, &chunkAddr, 0, NULL, &size, &plist);
            if (st == noErr && plist) {
                if (CFGetTypeID(plist) == CFDataGetTypeID()) {
                    CFDataRef data = (CFDataRef)plist;
                    CFIndex byteLen = CFDataGetLength(data);
                    UInt32 frames = (UInt32)(byteLen / (CFIndex)(6 * sizeof(float)));
                    if (frames > 0) {
                        const float *ptr = (const float *)CFDataGetBytePtr(data);
                        if (buffer_has_signal(ptr, frames * 6) || tap_has_audible_signal()) {
                            hasAudibleSignal = true;
                            if (atomic_load_explicit(&gOutputsSuspended, memory_order_acquire)) {
                                resume_outputs_sync(testActive);
                            }
                        }
                        if (!atomic_load_explicit(&gOutputsSuspended, memory_order_relaxed)) {
                            process_dsp_frames(ptr, frames, true, true);
                        }
                        lastDriverNs = nowNs;
                        gotAudio = true;
                        if (frames >= 2048) needMoreChunks = true;
                    }
                }
                CFRelease(plist);
            }
        }

        // Pull standalone tapped audio if virtual driver isn't actively clocking WriteMix
        if (!gotAudio && (nowNs - lastDriverNs) > 40000000ULL) {
            uint32_t tapAvail = tap_max_available();
            if (tapAvail >= 256) {
                if (tapAvail > 1024) tapAvail = 1024;
                if (tap_has_audible_signal()) {
                    hasAudibleSignal = true;
                    if (atomic_load_explicit(&gOutputsSuspended, memory_order_acquire)) {
                        resume_outputs_sync(testActive);
                    }
                }
                if (!atomic_load_explicit(&gOutputsSuspended, memory_order_relaxed)) {
                    process_dsp_frames(NULL, tapAvail, false, true);
                } else {
                    // Drain silent tap frames so tap ring doesn't stall
                    tap_sum_into_6ch(gTapSum6, tapAvail);
                }
                gotAudio = true;
            }
        }

        if (!gotAudio && testActive) {
            hasAudibleSignal = true;
            resume_outputs_sync(true);
            process_dsp_frames(NULL, 480, false, false);
            lastAudibleNs = nowNs;
            usleep(10000);
            continue;
        }

        if (hasAudibleSignal) {
            lastAudibleNs = nowNs;
        } else if (!atomic_load_explicit(&gOutputsSuspended, memory_order_relaxed) &&
                   (nowNs - lastAudibleNs) > IDLE_SUSPEND_NS) {
            // Stop hardware streams after 8s of silence -> frees USB/3.5mm RT callbacks & lets Nommo Pro standby
            suspend_outputs_sync();
        }

        if (!gotAudio && (nowNs - lastDriverNs) > 60000000ULL) {
            float pN = atomic_load_explicit(&gPeakNommo, memory_order_relaxed) * 0.85f;
            float pL = atomic_load_explicit(&gPeakLevi,  memory_order_relaxed) * 0.85f;
            atomic_store_explicit(&gPeakNommo, pN < 1e-4f ? 0.0f : pN, memory_order_relaxed);
            atomic_store_explicit(&gPeakLevi,  pL < 1e-4f ? 0.0f : pL, memory_order_relaxed);
        }

        if (needMoreChunks) {
            continue;
        }

        bool suspended = atomic_load_explicit(&gOutputsSuspended, memory_order_acquire);
        bool canDeepSleep = suspended &&
                            !atomic_load_explicit(&gVirtualIORunning, memory_order_acquire) &&
                            (lastDriverActiveNs == 0 || (nowNs - lastDriverActiveNs) >= 200000000ULL) &&
                            tap_max_available() == 0 &&
                            atomic_load_explicit(&gTestToneFrame, memory_order_relaxed) < 0;

        if (canDeepSleep) {
            // TRUE ZERO-CPU EVENT-DRIVEN SLEEP (0 XPC calls/sec, 0 wakeups/sec!)
            pthread_mutex_lock(&gWakeMutex);
            atomic_store_explicit(&gPullSleeping, true, memory_order_release);
            // Re-check wakeup conditions under lock to prevent lost wakeups
            bool stillIdle = atomic_load_explicit(&gPullThreadRunning, memory_order_acquire) &&
                             !atomic_load_explicit(&gVirtualIORunning, memory_order_acquire) &&
                             tap_max_available() == 0 &&
                             atomic_load_explicit(&gTestToneFrame, memory_order_relaxed) < 0;
            if (stillIdle) {
                pthread_cond_wait(&gWakeCond, &gWakeMutex);
            }
            atomic_store_explicit(&gPullSleeping, false, memory_order_release);
            pthread_mutex_unlock(&gWakeMutex);
            continue;
        }

        usleep(suspended ? SILENT_POLL_US : ACTIVE_POLL_US);
    }
    return NULL;
}

// MARK: - Output CoreAudio IO Callbacks

static OSStatus nommoIOProc(AudioDeviceID d, const AudioTimeStamp *now, const AudioBufferList *inData,
                            const AudioTimeStamp *inTime, AudioBufferList *outData,
                            const AudioTimeStamp *outTime, void *ctx) {
    (void)d; (void)now; (void)inData; (void)inTime; (void)outTime; (void)ctx;
    if (!outData || outData->mNumberBuffers == 0) return noErr;
    UInt32 ch = outData->mBuffers[0].mNumberChannels;
    if (ch == 0) return noErr;
    UInt32 frames = outData->mBuffers[0].mDataByteSize / (sizeof(float) * ch);
    ring_read_block(&gRingNommo, outData, frames);
    return noErr;
}

static OSStatus leviIOProc(AudioDeviceID d, const AudioTimeStamp *now, const AudioBufferList *inData,
                           const AudioTimeStamp *inTime, AudioBufferList *outData,
                           const AudioTimeStamp *outTime, void *ctx) {
    (void)d; (void)now; (void)inData; (void)inTime; (void)outTime; (void)ctx;
    if (!outData || outData->mNumberBuffers == 0) return noErr;
    UInt32 ch = outData->mBuffers[0].mNumberChannels;
    if (ch == 0) return noErr;
    UInt32 frames = outData->mBuffers[0].mDataByteSize / (sizeof(float) * ch);
    ring_read_block(&gRingLevi, outData, frames);
    return noErr;
}

// MARK: - CoreAudio Property Helpers

static bool get_cfstring_prop(AudioObjectID oid, AudioObjectPropertySelector sel, char *buf, size_t bufLen) {
    AudioObjectPropertyAddress addr = { sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    if (!AudioObjectHasProperty(oid, &addr)) return false;
    CFStringRef str = NULL;
    UInt32 size = sizeof(CFStringRef);
    if (AudioObjectGetPropertyData(oid, &addr, 0, NULL, &size, &str) != noErr || !str) return false;
    bool ok = CFStringGetCString(str, buf, (CFIndex)bufLen, kCFStringEncodingUTF8);
    CFRelease(str);
    return ok;
}

static int get_output_channel_count(AudioDeviceID dev) {
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyStreamConfiguration,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(dev, &addr, 0, NULL, &size) != noErr || size == 0) return 0;
    AudioBufferList *abl = (AudioBufferList *)malloc(size);
    if (!abl) return 0;
    int total = 0;
    if (AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, abl) == noErr) {
        for (UInt32 i = 0; i < abl->mNumberBuffers; i++) {
            total += (int)abl->mBuffers[i].mNumberChannels;
        }
    }
    free(abl);
    return total;
}

static void configure_hardware_device(AudioDeviceID dev) {
    if (dev == kAudioObjectUnknown) return;
    AudioObjectPropertyAddress srAddr = {
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    Float64 sr = 48000.0;
    AudioObjectSetPropertyData(dev, &srAddr, 0, NULL, sizeof(sr), &sr);

    // Use 512-frame (~10.67 ms) IO buffers to minimize RT callback wakeups without adding perceptible latency
    AudioObjectPropertyAddress bfAddr = {
        kAudioDevicePropertyBufferFrameSize,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectHasProperty(dev, &bfAddr)) {
        UInt32 frames = 512;
        AudioObjectSetPropertyData(dev, &bfAddr, 0, NULL, sizeof(frames), &frames);
    }
}

static void set_device_hardware_volume(AudioDeviceID dev, float scalar) {
    if (dev == kAudioObjectUnknown) return;
    AudioObjectPropertyAddress vAddr = {
        kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectHasProperty(dev, &vAddr)) {
        Float32 v = scalar;
        AudioObjectSetPropertyData(dev, &vAddr, 0, NULL, sizeof(v), &v);
    }
    AudioObjectPropertyAddress mAddr = {
        kAudioDevicePropertyMute,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    if (AudioObjectHasProperty(dev, &mAddr)) {
        UInt32 unmute = 0;
        AudioObjectSetPropertyData(dev, &mAddr, 0, NULL, sizeof(unmute), &unmute);
    }
}

static void sync_master_from_virtual_device(AudioDeviceID vdev) {
    if (vdev == kAudioObjectUnknown) return;
    AudioObjectPropertyAddress vAddr = {
        kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    Float32 vol = 0.45f;
    UInt32 size = sizeof(vol);
    if (AudioObjectGetPropertyData(vdev, &vAddr, 0, NULL, &size, &vol) == noErr) {
        atomic_store_explicit(&gMasterVolScalar, vol, memory_order_relaxed);
    }

    AudioObjectPropertyAddress mAddr = {
        kAudioDevicePropertyMute,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    UInt32 muted = 0;
    size = sizeof(muted);
    if (AudioObjectGetPropertyData(vdev, &mAddr, 0, NULL, &size, &muted) == noErr) {
        atomic_store_explicit(&gMasterMuted, muted ? 1 : 0, memory_order_relaxed);
    }
}

static void notify_ui(void) {
    rs_state_callback_t cb = gOnChange;
    if (cb) {
        dispatch_async(dispatch_get_main_queue(), ^{
            cb();
        });
    }
}

static OSStatus virtualVolumeListener(AudioObjectID oid, UInt32 nAddr, const AudioObjectPropertyAddress *addrs, void *ctx) {
    (void)nAddr; (void)addrs; (void)ctx;
    sync_master_from_virtual_device(oid);
    notify_ui();
    return noErr;
}

static OSStatus virtualRunningListener(AudioObjectID oid, UInt32 nAddr, const AudioObjectPropertyAddress *addrs, void *ctx) {
    (void)nAddr; (void)addrs; (void)ctx;
    bool running = query_device_running_somewhere(oid);
    atomic_store_explicit(&gVirtualIORunning, running, memory_order_release);
    if (running) {
        wake_pull_thread();
    }
    return noErr;
}

static OSStatus systemDevicesListener(AudioObjectID oid, UInt32 nAddr, const AudioObjectPropertyAddress *addrs, void *ctx) {
    (void)oid; (void)nAddr; (void)addrs; (void)ctx;
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        router_refresh_devices();
    });
    return noErr;
}

static void detach_virtual_listeners(void) {
    if (gVirtualListenersAttached && gListenedVirtualDev != kAudioObjectUnknown) {
        AudioObjectPropertyAddress vAddr = {
            kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
            kAudioDevicePropertyScopeOutput,
            kAudioObjectPropertyElementMain
        };
        AudioObjectPropertyAddress mAddr = {
            kAudioDevicePropertyMute,
            kAudioDevicePropertyScopeOutput,
            kAudioObjectPropertyElementMain
        };
        AudioObjectPropertyAddress rAddr = {
            kAudioDevicePropertyDeviceIsRunningSomewhere,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        AudioObjectRemovePropertyListener(gListenedVirtualDev, &vAddr, virtualVolumeListener, NULL);
        AudioObjectRemovePropertyListener(gListenedVirtualDev, &mAddr, virtualVolumeListener, NULL);
        AudioObjectRemovePropertyListener(gListenedVirtualDev, &rAddr, virtualRunningListener, NULL);
        gVirtualListenersAttached = false;
        gListenedVirtualDev = kAudioObjectUnknown;
    }
}

static void attach_virtual_listeners(AudioDeviceID vdev) {
    detach_virtual_listeners();
    if (vdev == kAudioObjectUnknown) return;
    AudioObjectPropertyAddress vAddr = {
        kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    AudioObjectPropertyAddress mAddr = {
        kAudioDevicePropertyMute,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    AudioObjectPropertyAddress rAddr = {
        kAudioDevicePropertyDeviceIsRunningSomewhere,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectAddPropertyListener(vdev, &vAddr, virtualVolumeListener, NULL);
    AudioObjectAddPropertyListener(vdev, &mAddr, virtualVolumeListener, NULL);
    AudioObjectAddPropertyListener(vdev, &rAddr, virtualRunningListener, NULL);
    atomic_store_explicit(&gVirtualIORunning, query_device_running_somewhere(vdev), memory_order_release);
    gListenedVirtualDev = vdev;
    gVirtualListenersAttached = true;
}

static void stop_io_locked(void) {
    if (gPullThreadCreated) {
        atomic_store_explicit(&gPullThreadRunning, false, memory_order_release);
        wake_pull_thread();
        pthread_join(gPullThread, NULL);
        gPullThreadCreated = false;
    }
    if (gNommoDev != kAudioObjectUnknown && gNommoProc) {
        if (gNommoRunning) {
            AudioDeviceStop(gNommoDev, gNommoProc);
            gNommoRunning = false;
        }
        AudioDeviceDestroyIOProcID(gNommoDev, gNommoProc);
        gNommoProc = NULL;
    }
    if (gLeviDev != kAudioObjectUnknown && gLeviProc) {
        if (gLeviRunning) {
            AudioDeviceStop(gLeviDev, gLeviProc);
            gLeviRunning = false;
        }
        AudioDeviceDestroyIOProcID(gLeviDev, gLeviProc);
        gLeviProc = NULL;
    }
    atomic_store_explicit(&gOutputsSuspended, true, memory_order_release);
    atomic_store_explicit(&gPullSleeping, false, memory_order_release);
    gRunning = false;
}

static void scan_devices_locked(AudioDeviceID *outVirtual, AudioDeviceID *outNommo,
                                AudioDeviceID *outLevi, AudioDeviceID *outBuiltIn) {
    *outVirtual = kAudioObjectUnknown;
    *outNommo   = kAudioObjectUnknown;
    *outLevi    = kAudioObjectUnknown;
    *outBuiltIn = kAudioObjectUnknown;

    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size) != noErr || size == 0) {
        return;
    }
    UInt32 count = size / sizeof(AudioDeviceID);
    AudioDeviceID *devs = (AudioDeviceID *)malloc(size);
    if (!devs) return;

    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, devs) == noErr) {
        for (UInt32 i = 0; i < count; i++) {
            char uid[256] = {0};
            char name[256] = {0};
            get_cfstring_prop(devs[i], kAudioDevicePropertyDeviceUID, uid, sizeof(uid));
            get_cfstring_prop(devs[i], kAudioObjectPropertyName, name, sizeof(name));

            if (strcmp(uid, VIRTUAL_UID) == 0) {
                *outVirtual = devs[i];
                continue;
            }
            if (get_output_channel_count(devs[i]) < 2) continue;

            if (strcmp(uid, LEVIATHAN_UID) == 0) {
                *outLevi = devs[i];
            } else if (strcmp(uid, BUILTIN_SPEAKER_UID) == 0) {
                *outBuiltIn = devs[i];
            } else if (strstr(name, "Nommo") != NULL) {
                *outNommo = devs[i];
            }
        }
    }
    free(devs);
}

static AudioDeviceID get_default_output_device(void) {
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, &dev);
    return dev;
}

static bool set_default_output_device(AudioDeviceID dev) {
    if (dev == kAudioObjectUnknown) return false;
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    return AudioObjectSetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, sizeof(dev), &dev) == noErr;
}

static bool set_default_system_output_device(AudioDeviceID dev) {
    if (dev == kAudioObjectUnknown) return false;
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyDefaultSystemOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    return AudioObjectSetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, sizeof(dev), &dev) == noErr;
}

static void apply_alert_device_locked(void) {
    if (gAlertUsesBuiltin && gBuiltInDev != kAudioObjectUnknown) {
        set_default_system_output_device(gBuiltInDev);
    } else if (gVirtualDev != kAudioObjectUnknown) {
        set_default_system_output_device(gVirtualDev);
    }
}

static void start_io_locked(void) {
    if (gVirtualDev == kAudioObjectUnknown) return;
    if (gNommoDev == kAudioObjectUnknown && gLeviDev == kAudioObjectUnknown) return;

    ring_reset(&gRingNommo);
    ring_reset(&gRingLevi);

    if (gNommoDev != kAudioObjectUnknown) {
        configure_hardware_device(gNommoDev);
        set_device_hardware_volume(gNommoDev, 1.0f);
    }
    if (gLeviDev != kAudioObjectUnknown) {
        configure_hardware_device(gLeviDev);
        set_device_hardware_volume(gLeviDev, 1.0f);
    }

    sync_master_from_virtual_device(gVirtualDev);
    atomic_store_explicit(&gVirtualDevAtomic, gVirtualDev, memory_order_release);

    bool anyPrepared = false;
    if (gNommoDev != kAudioObjectUnknown) {
        if (AudioDeviceCreateIOProcID(gNommoDev, nommoIOProc, NULL, &gNommoProc) == noErr) {
            anyPrepared = true;
        }
    }
    if (gLeviDev != kAudioObjectUnknown) {
        if (AudioDeviceCreateIOProcID(gLeviDev, leviIOProc, NULL, &gLeviProc) == noErr) {
            anyPrepared = true;
        }
    }

    if (anyPrepared) {
        gNommoRunning = false;
        gLeviRunning  = false;
        // Start suspended (zero-CPU sleep) until audio actually arrives!
        atomic_store_explicit(&gOutputsSuspended, true, memory_order_release);
        atomic_store_explicit(&gPullThreadRunning, true, memory_order_release);
        if (pthread_create(&gPullThread, NULL, pullThreadMain, NULL) == 0) {
            gPullThreadCreated = true;
            gRunning = true;
            if (atomic_load_explicit(&gVirtualIORunning, memory_order_acquire)) {
                wake_pull_thread();
            }
        } else {
            atomic_store_explicit(&gPullThreadRunning, false, memory_order_release);
            stop_io_locked();
        }
    } else {
        stop_io_locked();
    }
}

// MARK: - Public API

bool router_init(rs_state_callback_t on_change) {
    ensure_tap_mutexes_inited();
    pthread_mutex_lock(&gCtrlMutex);
    gOnChange = on_change;

    AudioObjectPropertyAddress devAddr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectPropertyAddress defAddr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectAddPropertyListener(kAudioObjectSystemObject, &devAddr, systemDevicesListener, NULL);
    AudioObjectAddPropertyListener(kAudioObjectSystemObject, &defAddr, systemDevicesListener, NULL);

    AudioDeviceID v = kAudioObjectUnknown, n = kAudioObjectUnknown, l = kAudioObjectUnknown, b = kAudioObjectUnknown;
    scan_devices_locked(&v, &n, &l, &b);
    gVirtualDev = v;
    atomic_store_explicit(&gVirtualDevAtomic, v, memory_order_release);
    gNommoDev = n;
    gLeviDev = l;
    gBuiltInDev = b;

    if (gVirtualDev != kAudioObjectUnknown) {
        attach_virtual_listeners(gVirtualDev);
        // Preserve existing virtual volume if reasonable; only clamp if uninitialized
        sync_master_from_virtual_device(gVirtualDev);
        Float32 curVol = atomic_load_explicit(&gMasterVolScalar, memory_order_relaxed);
        if (curVol <= 0.001f || curVol > 0.99f) {
            Float32 safeVol = 0.25f;
            AudioObjectPropertyAddress vAddr = {
                kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
                kAudioDevicePropertyScopeOutput,
                kAudioObjectPropertyElementMain
            };
            AudioObjectSetPropertyData(gVirtualDev, &vAddr, 0, NULL, sizeof(safeVol), &safeVol);
            atomic_store_explicit(&gMasterVolScalar, safeVol, memory_order_relaxed);
        }
        start_io_locked();
        if (gRunning) {
            set_default_output_device(gVirtualDev);
            apply_alert_device_locked();
        }
    }

    bool ok = gRunning;
    pthread_mutex_unlock(&gCtrlMutex);
    notify_ui();
    return ok;
}

void router_refresh_devices(void) {
    pthread_mutex_lock(&gCtrlMutex);
    AudioDeviceID v = kAudioObjectUnknown, n = kAudioObjectUnknown, l = kAudioObjectUnknown, b = kAudioObjectUnknown;
    scan_devices_locked(&v, &n, &l, &b);

    bool changed = (v != gVirtualDev || n != gNommoDev || l != gLeviDev || b != gBuiltInDev);
    if (changed || (!gRunning && v != kAudioObjectUnknown && (n != kAudioObjectUnknown || l != kAudioObjectUnknown))) {
        bool wasRunning = gRunning;
        stop_io_locked();
        detach_virtual_listeners();
        gVirtualDev = v;
        atomic_store_explicit(&gVirtualDevAtomic, v, memory_order_release);
        gNommoDev = n;
        gLeviDev = l;
        gBuiltInDev = b;
        if (gVirtualDev != kAudioObjectUnknown) {
            attach_virtual_listeners(gVirtualDev);
            start_io_locked();
            if (!wasRunning && gRunning) {
                set_default_output_device(gVirtualDev);
                apply_alert_device_locked();
            }
        }
    }
    pthread_mutex_unlock(&gCtrlMutex);
    notify_ui();
}

void router_shutdown(bool restore_default_output) {
    pthread_mutex_lock(&gCtrlMutex);
    AudioObjectPropertyAddress devAddr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectPropertyAddress defAddr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &devAddr, systemDevicesListener, NULL);
    AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &defAddr, systemDevicesListener, NULL);

    stop_io_locked();
    detach_virtual_listeners();
    atomic_store_explicit(&gVirtualDevAtomic, kAudioObjectUnknown, memory_order_release);

    for (int i = 0; i < RS_MAX_TAP_SLOTS; i++) {
        router_tap_free_slot(i);
    }

    if (gNommoDev != kAudioObjectUnknown) {
        set_device_hardware_volume(gNommoDev, 0.30f);
    }
    if (gLeviDev != kAudioObjectUnknown) {
        set_device_hardware_volume(gLeviDev, 0.25f);
    }

    if (restore_default_output && gVirtualDev != kAudioObjectUnknown && get_default_output_device() == gVirtualDev) {
        if (gNommoDev != kAudioObjectUnknown) {
            set_default_output_device(gNommoDev);
            set_default_system_output_device(gNommoDev);
        } else if (gLeviDev != kAudioObjectUnknown) {
            set_default_output_device(gLeviDev);
            set_default_system_output_device(gLeviDev);
        }
    }

    pthread_mutex_unlock(&gCtrlMutex);
}

bool router_set_as_default_output(void) {
    pthread_mutex_lock(&gCtrlMutex);
    bool ok = false;
    if (gVirtualDev != kAudioObjectUnknown) {
        ok = set_default_output_device(gVirtualDev);
        apply_alert_device_locked();
    }
    pthread_mutex_unlock(&gCtrlMutex);
    notify_ui();
    return ok;
}

rs_router_state_t router_get_state(void) {
    rs_router_state_t s;
    memset(&s, 0, sizeof(s));

    pthread_mutex_lock(&gCtrlMutex);
    s.driver_present          = (gVirtualDev != kAudioObjectUnknown);
    s.driver_is_default       = (gVirtualDev != kAudioObjectUnknown && get_default_output_device() == gVirtualDev);
    s.nommo_connected         = (gNommoDev != kAudioObjectUnknown);
    s.leviathan_connected     = (gLeviDev != kAudioObjectUnknown);
    s.builtin_speaker_present = (gBuiltInDev != kAudioObjectUnknown);
    s.alert_uses_builtin      = gAlertUsesBuiltin;
    s.running                 = gRunning;
    pthread_mutex_unlock(&gCtrlMutex);

    s.sleeping        = atomic_load_explicit(&gOutputsSuspended, memory_order_relaxed);
    s.surround_active = (atomic_load_explicit(&gSurroundActive, memory_order_relaxed) != 0);
    s.master_volume   = atomic_load_explicit(&gMasterVolScalar, memory_order_relaxed);
    s.master_muted    = (atomic_load_explicit(&gMasterMuted, memory_order_relaxed) != 0);
    s.nommo_gain      = atomic_load_explicit(&gNommoGain, memory_order_relaxed);
    s.leviathan_gain  = atomic_load_explicit(&gLeviGain, memory_order_relaxed);
    s.delay_ms        = atomic_load_explicit(&gDelayMs, memory_order_relaxed);
    s.mode            = (rs_mode_t)atomic_load_explicit(&gMode, memory_order_relaxed);
    s.peak_nommo      = atomic_load_explicit(&gPeakNommo, memory_order_relaxed);
    s.peak_leviathan  = atomic_load_explicit(&gPeakLevi, memory_order_relaxed);
    return s;
}

void router_set_master_volume(float scalar) {
    if (scalar < 0.0f) scalar = 0.0f;
    if (scalar > 1.0f) scalar = 1.0f;
    atomic_store_explicit(&gMasterVolScalar, scalar, memory_order_relaxed);

    pthread_mutex_lock(&gCtrlMutex);
    if (gVirtualDev != kAudioObjectUnknown) {
        AudioObjectPropertyAddress vAddr = {
            kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
            kAudioDevicePropertyScopeOutput,
            kAudioObjectPropertyElementMain
        };
        Float32 v = scalar;
        AudioObjectSetPropertyData(gVirtualDev, &vAddr, 0, NULL, sizeof(v), &v);
    }
    pthread_mutex_unlock(&gCtrlMutex);
}

void router_set_master_mute(bool muted) {
    atomic_store_explicit(&gMasterMuted, muted ? 1 : 0, memory_order_relaxed);
    pthread_mutex_lock(&gCtrlMutex);
    if (gVirtualDev != kAudioObjectUnknown) {
        AudioObjectPropertyAddress mAddr = {
            kAudioDevicePropertyMute,
            kAudioDevicePropertyScopeOutput,
            kAudioObjectPropertyElementMain
        };
        UInt32 m = muted ? 1 : 0;
        AudioObjectSetPropertyData(gVirtualDev, &mAddr, 0, NULL, sizeof(m), &m);
    }
    pthread_mutex_unlock(&gCtrlMutex);
}

void router_set_mode(rs_mode_t mode) {
    atomic_store_explicit(&gMode, (int)mode, memory_order_release);
    pthread_mutex_lock(&gCtrlMutex);
    bool testActive = (atomic_load_explicit(&gTestToneFrame, memory_order_relaxed) >= 0);
    sync_streams_for_mode_locked(testActive);
    pthread_mutex_unlock(&gCtrlMutex);
}

void router_set_nommo_gain(float gain) {
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.5f) gain = 1.5f;
    atomic_store_explicit(&gNommoGain, gain, memory_order_relaxed);
}

void router_set_leviathan_gain(float gain) {
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.5f) gain = 1.5f;
    atomic_store_explicit(&gLeviGain, gain, memory_order_relaxed);
}

void router_set_delay_ms(float delay_ms) {
    if (delay_ms < -60.0f) delay_ms = -60.0f;
    if (delay_ms > 60.0f) delay_ms = 60.0f;
    atomic_store_explicit(&gDelayMs, delay_ms, memory_order_relaxed);

    if (delay_ms < 0.0f) {
        atomic_store_explicit(&gRingNommo.target_delay_frames, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&gRingLevi.target_delay_frames, (-delay_ms) * (SAMPLE_RATE / 1000.0f), memory_order_relaxed);
    } else {
        atomic_store_explicit(&gRingNommo.target_delay_frames, delay_ms * (SAMPLE_RATE / 1000.0f), memory_order_relaxed);
        atomic_store_explicit(&gRingLevi.target_delay_frames, 0.0f, memory_order_relaxed);
    }
}

void router_play_test_tone(void) {
    atomic_store_explicit(&gTestToneFrame, 0, memory_order_release);
    wake_pull_thread();
}

void router_set_alert_use_builtin_speaker(bool use_builtin) {
    pthread_mutex_lock(&gCtrlMutex);
    gAlertUsesBuiltin = use_builtin;
    apply_alert_device_locked();
    pthread_mutex_unlock(&gCtrlMutex);
    notify_ui();
}

float router_get_system_alert_volume(void) {
    Float32 vol = 0.5f;
    UInt32 size = sizeof(vol);
    if (AudioServicesGetProperty(kAudioServicesProperty_AlertVolume, 0, NULL, &size, &vol) == noErr) {
        if (vol < 0.0f) vol = 0.0f;
        if (vol > 1.0f) vol = 1.0f;
        return vol;
    }
    CFPropertyListRef val = CFPreferencesCopyValue(
        CFSTR("com.apple.sound.beep.volume"),
        kCFPreferencesAnyApplication,
        kCFPreferencesCurrentUser,
        kCFPreferencesCurrentHost
    );
    if (val) {
        if (CFGetTypeID(val) == CFNumberGetTypeID()) {
            CFNumberGetValue((CFNumberRef)val, kCFNumberFloat32Type, &vol);
        }
        CFRelease(val);
    }
    return vol;
}

void router_set_system_alert_volume(float scalar) {
    if (scalar < 0.0f) scalar = 0.0f;
    if (scalar > 1.0f) scalar = 1.0f;

    Float32 v = scalar;
    AudioServicesSetProperty(kAudioServicesProperty_AlertVolume, 0, NULL, sizeof(v), &v);

    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberFloat32Type, &v);
    if (num) {
        CFPreferencesSetValue(
            CFSTR("com.apple.sound.beep.volume"),
            num,
            kCFPreferencesAnyApplication,
            kCFPreferencesCurrentUser,
            kCFPreferencesCurrentHost
        );
        CFPreferencesSynchronize(
            kCFPreferencesAnyApplication,
            kCFPreferencesCurrentUser,
            kCFPreferencesCurrentHost
        );
        CFRelease(num);
    }
    notify_post("com.apple.sound.beep.volume");
}
