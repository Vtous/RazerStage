#include "audio_router.h"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define VIRTUAL_UID   "com.local.razerstage.device"
#define LEVIATHAN_UID "BuiltInHeadphoneOutputDevice"
#define kRazerStageProperty_AudioChunk ((AudioObjectPropertySelector)'rsbf')

#define SAMPLE_RATE   48000.0f
#define RING_FRAMES   32768
#define RING_MASK     (RING_FRAMES - 1)
#define BASE_FILL     1536.0 // ~32ms smooth jitter/drift buffer

typedef struct {
    float samples[RING_FRAMES * 2]; // interleaved stereo
    _Atomic uint64_t write_pos;
    double read_pos;
    bool primed;
    int fade_in_remaining;
    _Atomic float target_delay_frames;
} stereo_ring_t;

static stereo_ring_t gRingNommo;
static stereo_ring_t gRingLevi;

static pthread_mutex_t gCtrlMutex = PTHREAD_MUTEX_INITIALIZER;
static rs_state_callback_t gOnChange = NULL;

static AudioDeviceID gVirtualDev = kAudioObjectUnknown;
static _Atomic uint32_t gVirtualDevAtomic = kAudioObjectUnknown;
static AudioDeviceID gNommoDev   = kAudioObjectUnknown;
static AudioDeviceID gLeviDev    = kAudioObjectUnknown;

static AudioDeviceIOProcID gNommoProc = NULL;
static AudioDeviceIOProcID gLeviProc  = NULL;

static pthread_t gPullThread;
static bool gPullThreadCreated = false;
static _Atomic bool gPullThreadRunning = false;

static bool gRunning = false;
static bool gVolumeListenerAttached = false;
static AudioDeviceID gListenedVirtualDev = kAudioObjectUnknown;

// Real-time atomic DSP parameters
static _Atomic float    gMasterVolScalar = 0.45f;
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

static inline float soft_clip(float x) {
    if (x > 0.98f) return 0.98f + 0.02f * tanhf((x - 0.98f) * 50.0f);
    if (x < -0.98f) return -0.98f + 0.02f * tanhf((x + 0.98f) * 50.0f);
    return x;
}

static inline float master_scalar_to_linear(float scalar, bool muted) {
    if (muted || scalar <= 0.002f) return 0.0f;
    if (scalar >= 1.0f) return 1.0f;
    float db = -72.0f + scalar * 72.0f;
    return powf(10.0f, db / 20.0f);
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
    if (targetFill > 12000.0) targetFill = 12000.0;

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
        // Stream paused/stopped -> drain cleanly to silence and re-prime on resume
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

    // Gentle PI clock-drift compensation (±0.2% max)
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

// MARK: - DSP Matrix Processor (called from Pull Thread)

static void process_dsp_frames(const float *in, UInt32 frameCount, bool inputIsValid) {
    float targetMaster = master_scalar_to_linear(
        atomic_load_explicit(&gMasterVolScalar, memory_order_relaxed),
        atomic_load_explicit(&gMasterMuted, memory_order_relaxed) != 0
    );
    float targetNommo = atomic_load_explicit(&gNommoGain, memory_order_relaxed);
    float targetLevi  = atomic_load_explicit(&gLeviGain, memory_order_relaxed);
    rs_mode_t mode    = (rs_mode_t)atomic_load_explicit(&gMode, memory_order_relaxed);
    int testFrame     = atomic_load_explicit(&gTestToneFrame, memory_order_relaxed);

    bool blockHasSurround = false;
    if (inputIsValid && in) {
        for (UInt32 i = 0; i < frameCount; i++) {
            const float *f = &in[i * 6];
            if (fabsf(f[2]) > 1e-4f || fabsf(f[3]) > 1e-4f || fabsf(f[4]) > 1e-4f || fabsf(f[5]) > 1e-4f) {
                blockHasSurround = true;
                break;
            }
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

    const float smoothAlpha = 0.004f;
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

        float gN = gSmoothMaster * gSmoothNommo;
        float gL = gSmoothMaster * gSmoothLevi;

        // Pre-master channel-strip meter (active whenever master is unmuted & non-zero)
        if (gSmoothMaster > 1e-4f) {
            float mN = fmaxf(fabsf(nL * gSmoothNommo), fabsf(nR * gSmoothNommo));
            float mL = fmaxf(fabsf(lL * gSmoothLevi),  fabsf(lR * gSmoothLevi));
            if (mN > blkPeakN) blkPeakN = mN;
            if (mL > blkPeakL) blkPeakL = mL;
        }

        ring_write_frame(&gRingNommo, wNommo++, soft_clip(nL * gN), soft_clip(nR * gN));
        ring_write_frame(&gRingLevi,  wLevi++,  soft_clip(lL * gL), soft_clip(lR * gL));
    }

    float prevN = atomic_load_explicit(&gPeakNommo, memory_order_relaxed);
    float prevL = atomic_load_explicit(&gPeakLevi,  memory_order_relaxed);
    atomic_store_explicit(&gPeakNommo, (blkPeakN > prevN) ? blkPeakN : (prevN * 0.82f + blkPeakN * 0.18f), memory_order_relaxed);
    atomic_store_explicit(&gPeakLevi,  (blkPeakL > prevL) ? blkPeakL : (prevL * 0.82f + blkPeakL * 0.18f), memory_order_relaxed);

    if (testFrame != atomic_load_explicit(&gTestToneFrame, memory_order_relaxed)) {
        atomic_store_explicit(&gTestToneFrame, testFrame, memory_order_relaxed);
    }
    atomic_store_explicit(&gRingNommo.write_pos, wNommo, memory_order_release);
    atomic_store_explicit(&gRingLevi.write_pos,  wLevi,  memory_order_release);
}

static void *pullThreadMain(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    AudioObjectPropertyAddress chunkAddr = {
        kRazerStageProperty_AudioChunk,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };

    while (atomic_load_explicit(&gPullThreadRunning, memory_order_acquire)) {
        AudioDeviceID vdev = (AudioDeviceID)atomic_load_explicit(&gVirtualDevAtomic, memory_order_relaxed);
        bool gotAudio = false;

        if (vdev != kAudioObjectUnknown) {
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
                        process_dsp_frames(ptr, frames, true);
                        gotAudio = true;
                    }
                }
                CFRelease(plist);
            }
        }

        if (!gotAudio && atomic_load_explicit(&gTestToneFrame, memory_order_relaxed) >= 0) {
            // Synthesize 240 frames (5ms at 48kHz) for test chime when no app is playing
            process_dsp_frames(NULL, 240, false);
            usleep(5000);
        } else {
            if (!gotAudio) {
                // Decay LED meters smoothly to 0 during silence
                float pN = atomic_load_explicit(&gPeakNommo, memory_order_relaxed) * 0.85f;
                float pL = atomic_load_explicit(&gPeakLevi,  memory_order_relaxed) * 0.85f;
                atomic_store_explicit(&gPeakNommo, pN < 1e-4f ? 0.0f : pN, memory_order_relaxed);
                atomic_store_explicit(&gPeakLevi,  pL < 1e-4f ? 0.0f : pL, memory_order_relaxed);
            }
            usleep(4000); // 4ms poll interval
        }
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

static void set_device_sample_rate_48k(AudioDeviceID dev) {
    if (dev == kAudioObjectUnknown) return;
    AudioObjectPropertyAddress addr = {
        kAudioDevicePropertyNominalSampleRate,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    Float64 sr = 48000.0;
    AudioObjectSetPropertyData(dev, &addr, 0, NULL, sizeof(sr), &sr);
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

static OSStatus systemDevicesListener(AudioObjectID oid, UInt32 nAddr, const AudioObjectPropertyAddress *addrs, void *ctx) {
    (void)oid; (void)nAddr; (void)addrs; (void)ctx;
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        router_refresh_devices();
    });
    return noErr;
}

static void detach_volume_listener(void) {
    if (gVolumeListenerAttached && gListenedVirtualDev != kAudioObjectUnknown) {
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
        AudioObjectRemovePropertyListener(gListenedVirtualDev, &vAddr, virtualVolumeListener, NULL);
        AudioObjectRemovePropertyListener(gListenedVirtualDev, &mAddr, virtualVolumeListener, NULL);
        gVolumeListenerAttached = false;
        gListenedVirtualDev = kAudioObjectUnknown;
    }
}

static void attach_volume_listener(AudioDeviceID vdev) {
    detach_volume_listener();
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
    AudioObjectAddPropertyListener(vdev, &vAddr, virtualVolumeListener, NULL);
    AudioObjectAddPropertyListener(vdev, &mAddr, virtualVolumeListener, NULL);
    gListenedVirtualDev = vdev;
    gVolumeListenerAttached = true;
}

static void stop_io_locked(void) {
    if (gPullThreadCreated) {
        atomic_store_explicit(&gPullThreadRunning, false, memory_order_release);
        pthread_join(gPullThread, NULL);
        gPullThreadCreated = false;
    }
    if (gNommoDev != kAudioObjectUnknown && gNommoProc) {
        AudioDeviceStop(gNommoDev, gNommoProc);
        AudioDeviceDestroyIOProcID(gNommoDev, gNommoProc);
        gNommoProc = NULL;
    }
    if (gLeviDev != kAudioObjectUnknown && gLeviProc) {
        AudioDeviceStop(gLeviDev, gLeviProc);
        AudioDeviceDestroyIOProcID(gLeviDev, gLeviProc);
        gLeviProc = NULL;
    }
    gRunning = false;
}

static void scan_devices_locked(AudioDeviceID *outVirtual, AudioDeviceID *outNommo, AudioDeviceID *outLevi) {
    *outVirtual = kAudioObjectUnknown;
    *outNommo   = kAudioObjectUnknown;
    *outLevi    = kAudioObjectUnknown;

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
            } else if (strstr(name, "Nommo") != NULL) {
                *outNommo = devs[i];
            }
        }
    }
    free(devs);
}

static void start_io_locked(void) {
    if (gVirtualDev == kAudioObjectUnknown) return;
    if (gNommoDev == kAudioObjectUnknown && gLeviDev == kAudioObjectUnknown) return;

    ring_reset(&gRingNommo);
    ring_reset(&gRingLevi);

    if (gNommoDev != kAudioObjectUnknown) {
        set_device_sample_rate_48k(gNommoDev);
        set_device_hardware_volume(gNommoDev, 1.0f);
    }
    if (gLeviDev != kAudioObjectUnknown) {
        set_device_sample_rate_48k(gLeviDev);
        set_device_hardware_volume(gLeviDev, 1.0f);
    }

    sync_master_from_virtual_device(gVirtualDev);
    atomic_store_explicit(&gVirtualDevAtomic, gVirtualDev, memory_order_release);

    bool anyStarted = false;
    if (gNommoDev != kAudioObjectUnknown) {
        if (AudioDeviceCreateIOProcID(gNommoDev, nommoIOProc, NULL, &gNommoProc) == noErr) {
            if (AudioDeviceStart(gNommoDev, gNommoProc) == noErr) anyStarted = true;
        }
    }
    if (gLeviDev != kAudioObjectUnknown) {
        if (AudioDeviceCreateIOProcID(gLeviDev, leviIOProc, NULL, &gLeviProc) == noErr) {
            if (AudioDeviceStart(gLeviDev, gLeviProc) == noErr) anyStarted = true;
        }
    }

    if (anyStarted) {
        atomic_store_explicit(&gPullThreadRunning, true, memory_order_release);
        if (pthread_create(&gPullThread, NULL, pullThreadMain, NULL) == 0) {
            gPullThreadCreated = true;
            gRunning = true;
        } else {
            atomic_store_explicit(&gPullThreadRunning, false, memory_order_release);
            stop_io_locked();
        }
    } else {
        stop_io_locked();
    }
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

// MARK: - Public API

bool router_init(rs_state_callback_t on_change) {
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

    AudioDeviceID v = kAudioObjectUnknown, n = kAudioObjectUnknown, l = kAudioObjectUnknown;
    scan_devices_locked(&v, &n, &l);
    gVirtualDev = v;
    atomic_store_explicit(&gVirtualDevAtomic, v, memory_order_release);
    gNommoDev = n;
    gLeviDev = l;

    if (gVirtualDev != kAudioObjectUnknown) {
        attach_volume_listener(gVirtualDev);
        Float32 safeVol = 0.45f;
        AudioObjectPropertyAddress vAddr = {
            kAudioHardwareServiceDeviceProperty_VirtualMainVolume,
            kAudioDevicePropertyScopeOutput,
            kAudioObjectPropertyElementMain
        };
        AudioObjectSetPropertyData(gVirtualDev, &vAddr, 0, NULL, sizeof(safeVol), &safeVol);
        start_io_locked();
        if (gRunning) {
            set_default_output_device(gVirtualDev);
        }
    }

    bool ok = gRunning;
    pthread_mutex_unlock(&gCtrlMutex);
    notify_ui();
    return ok;
}

void router_refresh_devices(void) {
    pthread_mutex_lock(&gCtrlMutex);
    AudioDeviceID v = kAudioObjectUnknown, n = kAudioObjectUnknown, l = kAudioObjectUnknown;
    scan_devices_locked(&v, &n, &l);

    bool changed = (v != gVirtualDev || n != gNommoDev || l != gLeviDev);
    if (changed || (!gRunning && v != kAudioObjectUnknown && (n != kAudioObjectUnknown || l != kAudioObjectUnknown))) {
        bool wasRunning = gRunning;
        stop_io_locked();
        detach_volume_listener();
        gVirtualDev = v;
        atomic_store_explicit(&gVirtualDevAtomic, v, memory_order_release);
        gNommoDev = n;
        gLeviDev = l;
        if (gVirtualDev != kAudioObjectUnknown) {
            attach_volume_listener(gVirtualDev);
            start_io_locked();
            if (!wasRunning && gRunning) {
                set_default_output_device(gVirtualDev);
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
    detach_volume_listener();
    atomic_store_explicit(&gVirtualDevAtomic, kAudioObjectUnknown, memory_order_release);

    if (gNommoDev != kAudioObjectUnknown) {
        set_device_hardware_volume(gNommoDev, 0.30f);
    }
    if (gLeviDev != kAudioObjectUnknown) {
        set_device_hardware_volume(gLeviDev, 0.25f);
    }

    if (restore_default_output && gVirtualDev != kAudioObjectUnknown && get_default_output_device() == gVirtualDev) {
        if (gNommoDev != kAudioObjectUnknown) {
            set_default_output_device(gNommoDev);
        } else if (gLeviDev != kAudioObjectUnknown) {
            set_default_output_device(gLeviDev);
        }
    }

    pthread_mutex_unlock(&gCtrlMutex);
}

bool router_set_as_default_output(void) {
    pthread_mutex_lock(&gCtrlMutex);
    bool ok = false;
    if (gVirtualDev != kAudioObjectUnknown) {
        ok = set_default_output_device(gVirtualDev);
    }
    pthread_mutex_unlock(&gCtrlMutex);
    notify_ui();
    return ok;
}

rs_router_state_t router_get_state(void) {
    rs_router_state_t s;
    memset(&s, 0, sizeof(s));

    pthread_mutex_lock(&gCtrlMutex);
    s.driver_present      = (gVirtualDev != kAudioObjectUnknown);
    s.driver_is_default   = (gVirtualDev != kAudioObjectUnknown && get_default_output_device() == gVirtualDev);
    s.nommo_connected     = (gNommoDev != kAudioObjectUnknown);
    s.leviathan_connected = (gLeviDev != kAudioObjectUnknown);
    s.running             = gRunning;
    pthread_mutex_unlock(&gCtrlMutex);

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
    atomic_store_explicit(&gMode, (int)mode, memory_order_relaxed);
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
    atomic_store_explicit(&gTestToneFrame, 0, memory_order_relaxed);
}
