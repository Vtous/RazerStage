#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

// Factory UUID: B7E4C9A1-3F2D-4C8E-9A51-7D6E8F12A301
#define kRazerStage_FactoryUUID CFUUIDGetConstantUUIDWithBytes(NULL, \
    0xB7, 0xE4, 0xC9, 0xA1, 0x3F, 0x2D, 0x4C, 0x8E, \
    0x9A, 0x51, 0x7D, 0x6E, 0x8F, 0x12, 0xA3, 0x01)

#define kDeviceName         "Razer 双音响影院"
#define kDeviceManufacturer "RazerStage Audio"
#define kDeviceUID          "com.local.razerstage.device"
#define kDeviceModelUID     "com.local.razerstage.model"

// Custom CoreAudio property selector ('rsbf') to pull 6ch float32 audio chunks without an Input stream
#define kRazerStageProperty_AudioChunk ((AudioObjectPropertySelector)'rsbf')

enum {
    kObjectID_PlugIn               = kAudioObjectPlugInObject,
    kObjectID_Device               = 2,
    kObjectID_Stream_Output        = 4,
    kObjectID_Volume_Output_Master = 5,
    kObjectID_Mute_Output_Master   = 6
};

#define kNumChannels        6
#define kSampleRate         48000.0
#define kRingBufferFrames   16384
#define kRingBufferMask     (kRingBufferFrames - 1)
#define kMaxPullFrames      2048
#define kSafetyOffsetFrames 64
#define kMinVolumeDB        (-72.0f)
#define kMaxVolumeDB        (0.0f)

// Plugin state
static AudioServerPlugInHostRef gHost = NULL;
static pthread_mutex_t gStateMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gPullMutex  = PTHREAD_MUTEX_INITIALIZER;
static UInt32 gPlugInRefCount = 0;
static UInt32 gIOClientCount  = 0;

// Clock state
static UInt64 gAnchorHostTime = 0;
static Float64 gHostTicksPerFrame = 0.0;

// Volume & Mute state
static _Atomic float gVolumeScalar = 0.45f;
static _Atomic uint32_t gMuted = 0;

// Lock-free SPSC ring buffer written by WriteMix (RT thread), pulled via custom property
static float gRingAudio[kRingBufferFrames * kNumChannels];
static _Atomic uint64_t gWritePos = 0;
static uint64_t gPullReadPos = 0;
static float gPullScratch[kMaxPullFrames * kNumChannels];

static inline Float32 scalar_to_db(Float32 s) {
    if (s < 0.0f) s = 0.0f;
    if (s > 1.0f) s = 1.0f;
    return kMinVolumeDB + s * (kMaxVolumeDB - kMinVolumeDB);
}

static inline Float32 db_to_scalar(Float32 db) {
    if (db <= kMinVolumeDB) return 0.0f;
    if (db >= kMaxVolumeDB) return 1.0f;
    return (db - kMinVolumeDB) / (kMaxVolumeDB - kMinVolumeDB);
}

static AudioStreamBasicDescription make_stream_asbd(void) {
    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate       = kSampleRate;
    asbd.mFormatID         = kAudioFormatLinearPCM;
    asbd.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    asbd.mBytesPerPacket   = sizeof(float) * kNumChannels;
    asbd.mFramesPerPacket  = 1;
    asbd.mBytesPerFrame    = sizeof(float) * kNumChannels;
    asbd.mChannelsPerFrame = kNumChannels;
    asbd.mBitsPerChannel   = 32;
    return asbd;
}

// Forward declarations
static HRESULT RS_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG   RS_AddRef(void *inDriver);
static ULONG   RS_Release(void *inDriver);
static OSStatus RS_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus RS_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
static OSStatus RS_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus RS_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus RS_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus RS_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static OSStatus RS_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static Boolean  RS_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress);
static OSStatus RS_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable);
static OSStatus RS_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize);
static OSStatus RS_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData);
static OSStatus RS_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData);
static OSStatus RS_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus RS_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus RS_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed);
static OSStatus RS_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace);
static OSStatus RS_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
static OSStatus RS_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer);
static OSStatus RS_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL,
    RS_QueryInterface,
    RS_AddRef,
    RS_Release,
    RS_Initialize,
    RS_CreateDevice,
    RS_DestroyDevice,
    RS_AddDeviceClient,
    RS_RemoveDeviceClient,
    RS_PerformDeviceConfigurationChange,
    RS_AbortDeviceConfigurationChange,
    RS_HasProperty,
    RS_IsPropertySettable,
    RS_GetPropertyDataSize,
    RS_GetPropertyData,
    RS_SetPropertyData,
    RS_StartIO,
    RS_StopIO,
    RS_GetZeroTimeStamp,
    RS_WillDoIOOperation,
    RS_BeginIOOperation,
    RS_DoIOOperation,
    RS_EndIOOperation
};

static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;
static AudioServerPlugInDriverRef gDriverRef = &gDriverInterfacePtr;

void *RazerStageFactory(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        return gDriverRef;
    }
    return NULL;
}

static HRESULT RS_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    (void)inDriver;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    HRESULT res = E_NOINTERFACE;
    if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
        pthread_mutex_lock(&gStateMutex);
        gPlugInRefCount++;
        pthread_mutex_unlock(&gStateMutex);
        *outInterface = gDriverRef;
        res = S_OK;
    }
    CFRelease(req);
    return res;
}

static ULONG RS_AddRef(void *inDriver) {
    (void)inDriver;
    pthread_mutex_lock(&gStateMutex);
    ULONG r = ++gPlugInRefCount;
    pthread_mutex_unlock(&gStateMutex);
    return r;
}

static ULONG RS_Release(void *inDriver) {
    (void)inDriver;
    pthread_mutex_lock(&gStateMutex);
    ULONG r = (gPlugInRefCount > 0) ? --gPlugInRefCount : 0;
    pthread_mutex_unlock(&gStateMutex);
    return r;
}

static OSStatus RS_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    gHost = inHost;
    struct mach_timebase_info tb;
    mach_timebase_info(&tb);
    gHostTicksPerFrame = (1000000000.0 / kSampleRate) * ((Float64)tb.denom / (Float64)tb.numer);
    memset(gRingAudio, 0, sizeof(gRingAudio));
    atomic_store_explicit(&gWritePos, 0, memory_order_relaxed);
    gPullReadPos = 0;
    return kAudioHardwareNoError;
}

static OSStatus RS_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci, AudioObjectID *outID) {
    (void)d; (void)desc; (void)ci; (void)outID;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus RS_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID oid) {
    (void)d; (void)oid;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus RS_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID oid, const AudioServerPlugInClientInfo *ci) {
    (void)d; (void)oid; (void)ci;
    return kAudioHardwareNoError;
}
static OSStatus RS_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID oid, const AudioServerPlugInClientInfo *ci) {
    (void)d; (void)oid; (void)ci;
    return kAudioHardwareNoError;
}
static OSStatus RS_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID oid, UInt64 act, void *info) {
    (void)d; (void)oid; (void)act; (void)info;
    return kAudioHardwareNoError;
}
static OSStatus RS_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID oid, UInt64 act, void *info) {
    (void)d; (void)oid; (void)act; (void)info;
    return kAudioHardwareNoError;
}

// MARK: - Property Helpers per Object

static Boolean HasPlugInProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        default:
            return false;
    }
}

static Boolean HasDeviceProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioObjectPropertyCustomPropertyInfoList:
        case kRazerStageProperty_AudioChunk:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyPreferredChannelsForStereo:
        case kAudioDevicePropertyPreferredChannelLayout:
        case kAudioDevicePropertyZeroTimeStampPeriod:
            return true;
        default:
            return false;
    }
}

static Boolean HasStreamProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        default:
            return false;
    }
}

static Boolean HasVolumeProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyDecibelRange:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            return true;
        default:
            return false;
    }
}

static Boolean HasMuteProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        default:
            return false;
    }
}

static Boolean RS_HasProperty(AudioServerPlugInDriverRef d, AudioObjectID oid, pid_t pid, const AudioObjectPropertyAddress *a) {
    (void)d; (void)pid;
    switch (oid) {
        case kObjectID_PlugIn:               return HasPlugInProperty(a);
        case kObjectID_Device:               return HasDeviceProperty(a);
        case kObjectID_Stream_Output:        return HasStreamProperty(a);
        case kObjectID_Volume_Output_Master: return HasVolumeProperty(a);
        case kObjectID_Mute_Output_Master:   return HasMuteProperty(a);
        default:                             return false;
    }
}

static OSStatus RS_IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID oid, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *outSettable) {
    (void)d; (void)pid;
    *outSettable = false;
    if (oid == kObjectID_Volume_Output_Master) {
        if (a->mSelector == kAudioLevelControlPropertyScalarValue ||
            a->mSelector == kAudioLevelControlPropertyDecibelValue) {
            *outSettable = true;
        }
    } else if (oid == kObjectID_Mute_Output_Master) {
        if (a->mSelector == kAudioBooleanControlPropertyValue) {
            *outSettable = true;
        }
    }
    return kAudioHardwareNoError;
}

static OSStatus RS_GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID oid, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qSize, const void *qData, UInt32 *outSize) {
    (void)d; (void)pid; (void)qSize; (void)qData;
    *outSize = 0;

    if (oid == kObjectID_PlugIn) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:
            case kAudioPlugInPropertyTranslateUIDToDevice:
                *outSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
            case kAudioPlugInPropertyResourceBundle:
                *outSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (oid == kObjectID_Device) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyRelatedDevices:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyDeviceIsAlive:
            case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertySafetyOffset:
            case kAudioDevicePropertyIsHidden:
            case kAudioDevicePropertyZeroTimeStampPeriod:
                *outSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyName:
            case kAudioObjectPropertyManufacturer:
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:
                *outSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyCustomPropertyInfoList:
                *outSize = sizeof(AudioServerPlugInCustomPropertyInfo);
                return kAudioHardwareNoError;
            case kRazerStageProperty_AudioChunk:
                *outSize = sizeof(CFPropertyListRef);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
                if (a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput) {
                    *outSize = 3 * sizeof(AudioObjectID);
                } else {
                    *outSize = 0;
                }
                return kAudioHardwareNoError;
            case kAudioObjectPropertyControlList:
                if (a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput) {
                    *outSize = 2 * sizeof(AudioObjectID);
                } else {
                    *outSize = 0;
                }
                return kAudioHardwareNoError;
            case kAudioDevicePropertyStreams:
                if (a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput) {
                    *outSize = 1 * sizeof(AudioObjectID);
                } else {
                    *outSize = 0;
                }
                return kAudioHardwareNoError;
            case kAudioDevicePropertyNominalSampleRate:
                *outSize = sizeof(Float64);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyAvailableNominalSampleRates:
                *outSize = sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyPreferredChannelsForStereo:
                *outSize = 2 * sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyPreferredChannelLayout:
                *outSize = sizeof(AudioChannelLayout);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (oid == kObjectID_Stream_Output) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioStreamPropertyIsActive:
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyTerminalType:
            case kAudioStreamPropertyStartingChannel:
            case kAudioStreamPropertyLatency:
                *outSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:
                *outSize = sizeof(AudioStreamBasicDescription);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats:
                *outSize = sizeof(AudioStreamRangedDescription);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (oid == kObjectID_Volume_Output_Master) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioControlPropertyScope:
            case kAudioControlPropertyElement:
                *outSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyScalarValue:
            case kAudioLevelControlPropertyDecibelValue:
            case kAudioLevelControlPropertyConvertScalarToDecibels:
            case kAudioLevelControlPropertyConvertDecibelsToScalar:
                *outSize = sizeof(Float32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyDecibelRange:
                *outSize = sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (oid == kObjectID_Mute_Output_Master) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:
            case kAudioControlPropertyScope:
            case kAudioControlPropertyElement:
            case kAudioBooleanControlPropertyValue:
                *outSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus RS_GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID oid, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qSize, const void *qData, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)d; (void)pid;

    if (oid == kObjectID_PlugIn) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
                *(AudioClassID *)outData = kAudioObjectClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                *(AudioClassID *)outData = kAudioPlugInClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *(AudioObjectID *)outData = kAudioObjectUnknown;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
                *(CFStringRef *)outData = CFSTR(kDeviceManufacturer);
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:
                *(AudioObjectID *)outData = kObjectID_Device;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                if (inDataSize < sizeof(AudioObjectID) || qSize < sizeof(CFStringRef) || !qData)
                    return kAudioHardwareBadPropertySizeError;
                CFStringRef uid = *(const CFStringRef *)qData;
                *(AudioObjectID *)outData = (uid && CFEqual(uid, CFSTR(kDeviceUID))) ? kObjectID_Device : kAudioObjectUnknown;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            case kAudioPlugInPropertyResourceBundle:
                *(CFStringRef *)outData = CFSTR("");
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (oid == kObjectID_Device) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
                *(AudioClassID *)outData = kAudioObjectClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                *(AudioClassID *)outData = kAudioDeviceClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *(AudioObjectID *)outData = kObjectID_PlugIn;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyName:
                *(CFStringRef *)outData = CFSTR(kDeviceName);
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyManufacturer:
                *(CFStringRef *)outData = CFSTR(kDeviceManufacturer);
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceUID:
                *(CFStringRef *)outData = CFSTR(kDeviceUID);
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyModelUID:
                *(CFStringRef *)outData = CFSTR(kDeviceModelUID);
                *outDataSize = sizeof(CFStringRef);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyTransportType:
                *(UInt32 *)outData = kAudioDeviceTransportTypeVirtual;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyRelatedDevices:
                *(AudioObjectID *)outData = kObjectID_Device;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyClockDomain:
                *(UInt32 *)outData = 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceIsAlive:
                *(UInt32 *)outData = 1;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceIsRunning:
                pthread_mutex_lock(&gStateMutex);
                *(UInt32 *)outData = (gIOClientCount > 0) ? 1 : 0;
                pthread_mutex_unlock(&gStateMutex);
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                *(UInt32 *)outData = (a->mScope == kAudioObjectPropertyScopeOutput) ? 1 : 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyLatency:
                *(UInt32 *)outData = 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertySafetyOffset:
                *(UInt32 *)outData = kSafetyOffsetFrames;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyIsHidden:
                *(UInt32 *)outData = 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyZeroTimeStampPeriod:
                *(UInt32 *)outData = kRingBufferFrames;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyCustomPropertyInfoList: {
                if (inDataSize < sizeof(AudioServerPlugInCustomPropertyInfo))
                    return kAudioHardwareBadPropertySizeError;
                AudioServerPlugInCustomPropertyInfo info;
                info.mSelector          = kRazerStageProperty_AudioChunk;
                info.mPropertyDataType  = kAudioServerPlugInCustomPropertyDataTypeCFPropertyList;
                info.mQualifierDataType = kAudioServerPlugInCustomPropertyDataTypeNone;
                *(AudioServerPlugInCustomPropertyInfo *)outData = info;
                *outDataSize = sizeof(AudioServerPlugInCustomPropertyInfo);
                return kAudioHardwareNoError;
            }
            case kRazerStageProperty_AudioChunk: {
                if (inDataSize < sizeof(CFPropertyListRef))
                    return kAudioHardwareBadPropertySizeError;
                pthread_mutex_lock(&gPullMutex);
                uint64_t w = atomic_load_explicit(&gWritePos, memory_order_acquire);
                uint64_t r = gPullReadPos;
                if (w < r || (w - r) > (uint64_t)(kRingBufferFrames - 2048)) {
                    // Catch up cleanly on startup or after long pause
                    r = (w > 512) ? (w - 512) : 0;
                }
                uint64_t avail = (w > r) ? (w - r) : 0;
                if (avail > kMaxPullFrames) {
                    avail = kMaxPullFrames;
                }
                CFDataRef data = NULL;
                if (avail > 0) {
                    for (uint64_t i = 0; i < avail; i++) {
                        uint32_t idx = (uint32_t)((r + i) & kRingBufferMask);
                        memcpy(&gPullScratch[i * kNumChannels], &gRingAudio[idx * kNumChannels], sizeof(float) * kNumChannels);
                    }
                    gPullReadPos = r + avail;
                    data = CFDataCreate(kCFAllocatorDefault,
                                        (const UInt8 *)gPullScratch,
                                        (CFIndex)(avail * kNumChannels * sizeof(float)));
                } else {
                    gPullReadPos = r;
                    data = CFDataCreate(kCFAllocatorDefault, NULL, 0);
                }
                pthread_mutex_unlock(&gPullMutex);
                *(CFPropertyListRef *)outData = data;
                *outDataSize = sizeof(CFPropertyListRef);
                return kAudioHardwareNoError;
            }
            case kAudioObjectPropertyOwnedObjects: {
                if (a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput) {
                    UInt32 n = inDataSize / sizeof(AudioObjectID);
                    AudioObjectID outs[3] = {
                        kObjectID_Stream_Output,
                        kObjectID_Volume_Output_Master,
                        kObjectID_Mute_Output_Master
                    };
                    if (n > 3) n = 3;
                    memcpy(outData, outs, n * sizeof(AudioObjectID));
                    *outDataSize = n * sizeof(AudioObjectID);
                } else {
                    *outDataSize = 0;
                }
                return kAudioHardwareNoError;
            }
            case kAudioObjectPropertyControlList: {
                if (a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput) {
                    UInt32 n = inDataSize / sizeof(AudioObjectID);
                    AudioObjectID ctrls[2] = {
                        kObjectID_Volume_Output_Master,
                        kObjectID_Mute_Output_Master
                    };
                    if (n > 2) n = 2;
                    memcpy(outData, ctrls, n * sizeof(AudioObjectID));
                    *outDataSize = n * sizeof(AudioObjectID);
                } else {
                    *outDataSize = 0;
                }
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyStreams: {
                if (a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput) {
                    if (inDataSize >= sizeof(AudioObjectID)) {
                        *(AudioObjectID *)outData = kObjectID_Stream_Output;
                        *outDataSize = sizeof(AudioObjectID);
                    } else {
                        *outDataSize = 0;
                    }
                } else {
                    *outDataSize = 0;
                }
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyNominalSampleRate:
                *(Float64 *)outData = kSampleRate;
                *outDataSize = sizeof(Float64);
                return kAudioHardwareNoError;
            case kAudioDevicePropertyAvailableNominalSampleRates: {
                AudioValueRange r = { kSampleRate, kSampleRate };
                *(AudioValueRange *)outData = r;
                *outDataSize = sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                UInt32 *ch = (UInt32 *)outData;
                ch[0] = 1;
                ch[1] = 2;
                *outDataSize = 2 * sizeof(UInt32);
                return kAudioHardwareNoError;
            }
            case kAudioDevicePropertyPreferredChannelLayout: {
                AudioChannelLayout layout;
                memset(&layout, 0, sizeof(layout));
                layout.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_5_1_A;
                memcpy(outData, &layout, sizeof(AudioChannelLayout));
                *outDataSize = sizeof(AudioChannelLayout);
                return kAudioHardwareNoError;
            }
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (oid == kObjectID_Stream_Output) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
                *(AudioClassID *)outData = kAudioObjectClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                *(AudioClassID *)outData = kAudioStreamClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *(AudioObjectID *)outData = kObjectID_Device;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyIsActive:
                *(UInt32 *)outData = 1;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyDirection:
                *(UInt32 *)outData = 0; // 0 = output only
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyTerminalType:
                *(UInt32 *)outData = kAudioStreamTerminalTypeSpeaker;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyStartingChannel:
                *(UInt32 *)outData = 1;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyLatency:
                *(UInt32 *)outData = 0;
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat: {
                AudioStreamBasicDescription asbd = make_stream_asbd();
                *(AudioStreamBasicDescription *)outData = asbd;
                *outDataSize = sizeof(AudioStreamBasicDescription);
                return kAudioHardwareNoError;
            }
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats: {
                AudioStreamRangedDescription rd;
                rd.mFormat = make_stream_asbd();
                rd.mSampleRateRange.mMinimum = kSampleRate;
                rd.mSampleRateRange.mMaximum = kSampleRate;
                *(AudioStreamRangedDescription *)outData = rd;
                *outDataSize = sizeof(AudioStreamRangedDescription);
                return kAudioHardwareNoError;
            }
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (oid == kObjectID_Volume_Output_Master) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
                *(AudioClassID *)outData = kAudioLevelControlClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                *(AudioClassID *)outData = kAudioVolumeControlClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *(AudioObjectID *)outData = kObjectID_Device;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioControlPropertyScope:
                *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput;
                *outDataSize = sizeof(AudioObjectPropertyScope);
                return kAudioHardwareNoError;
            case kAudioControlPropertyElement:
                *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
                *outDataSize = sizeof(AudioObjectPropertyElement);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyScalarValue:
                *(Float32 *)outData = atomic_load(&gVolumeScalar);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyDecibelValue:
                *(Float32 *)outData = scalar_to_db(atomic_load(&gVolumeScalar));
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            case kAudioLevelControlPropertyDecibelRange: {
                AudioValueRange r = { kMinVolumeDB, kMaxVolumeDB };
                *(AudioValueRange *)outData = r;
                *outDataSize = sizeof(AudioValueRange);
                return kAudioHardwareNoError;
            }
            case kAudioLevelControlPropertyConvertScalarToDecibels: {
                Float32 inS = *(Float32 *)outData;
                *(Float32 *)outData = scalar_to_db(inS);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            }
            case kAudioLevelControlPropertyConvertDecibelsToScalar: {
                Float32 inDB = *(Float32 *)outData;
                *(Float32 *)outData = db_to_scalar(inDB);
                *outDataSize = sizeof(Float32);
                return kAudioHardwareNoError;
            }
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (oid == kObjectID_Mute_Output_Master) {
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass:
                *(AudioClassID *)outData = kAudioBooleanControlClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyClass:
                *(AudioClassID *)outData = kAudioMuteControlClassID;
                *outDataSize = sizeof(AudioClassID);
                return kAudioHardwareNoError;
            case kAudioObjectPropertyOwner:
                *(AudioObjectID *)outData = kObjectID_Device;
                *outDataSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            case kAudioControlPropertyScope:
                *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput;
                *outDataSize = sizeof(AudioObjectPropertyScope);
                return kAudioHardwareNoError;
            case kAudioControlPropertyElement:
                *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
                *outDataSize = sizeof(AudioObjectPropertyElement);
                return kAudioHardwareNoError;
            case kAudioBooleanControlPropertyValue:
                *(UInt32 *)outData = atomic_load(&gMuted);
                *outDataSize = sizeof(UInt32);
                return kAudioHardwareNoError;
            default:
                return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static void notify_volume_changed(void) {
    if (!gHost) return;
    AudioObjectPropertyAddress addrs[2] = {
        { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
        { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain }
    };
    gHost->PropertiesChanged(gHost, kObjectID_Volume_Output_Master, 2, addrs);
}

static void notify_mute_changed(void) {
    if (!gHost) return;
    AudioObjectPropertyAddress addr = {
        kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    gHost->PropertiesChanged(gHost, kObjectID_Mute_Output_Master, 1, &addr);
}

static OSStatus RS_SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID oid, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qSize, const void *qData, UInt32 inDataSize, const void *inData) {
    (void)d; (void)pid; (void)qSize; (void)qData;

    if (oid == kObjectID_Volume_Output_Master) {
        if (a->mSelector == kAudioLevelControlPropertyScalarValue) {
            if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            Float32 v = *(const Float32 *)inData;
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            atomic_store(&gVolumeScalar, v);
            dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
                notify_volume_changed();
            });
            return kAudioHardwareNoError;
        }
        if (a->mSelector == kAudioLevelControlPropertyDecibelValue) {
            if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            Float32 db = *(const Float32 *)inData;
            atomic_store(&gVolumeScalar, db_to_scalar(db));
            dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
                notify_volume_changed();
            });
            return kAudioHardwareNoError;
        }
    }

    if (oid == kObjectID_Mute_Output_Master) {
        if (a->mSelector == kAudioBooleanControlPropertyValue) {
            if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            UInt32 m = (*(const UInt32 *)inData) ? 1 : 0;
            atomic_store(&gMuted, m);
            dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
                notify_mute_changed();
            });
            return kAudioHardwareNoError;
        }
    }

    return kAudioHardwareUnsupportedOperationError;
}

// MARK: - IO Operations (Output-Only!)

static OSStatus RS_StartIO(AudioServerPlugInDriverRef d, AudioObjectID oid, UInt32 clientID) {
    (void)d; (void)oid; (void)clientID;
    pthread_mutex_lock(&gStateMutex);
    if (gIOClientCount == 0) {
        gAnchorHostTime = mach_absolute_time();
        memset(gRingAudio, 0, sizeof(gRingAudio));
        atomic_store_explicit(&gWritePos, 0, memory_order_release);
        pthread_mutex_lock(&gPullMutex);
        gPullReadPos = 0;
        pthread_mutex_unlock(&gPullMutex);
    }
    gIOClientCount++;
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus RS_StopIO(AudioServerPlugInDriverRef d, AudioObjectID oid, UInt32 clientID) {
    (void)d; (void)oid; (void)clientID;
    pthread_mutex_lock(&gStateMutex);
    if (gIOClientCount > 0) {
        gIOClientCount--;
    }
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareNoError;
}

static OSStatus RS_GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID oid, UInt32 clientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    (void)d; (void)oid; (void)clientID;
    UInt64 now = mach_absolute_time();
    Float64 ticksPerPeriod = gHostTicksPerFrame * (Float64)kRingBufferFrames;
    UInt64 periods = (now >= gAnchorHostTime) ? (UInt64)((Float64)(now - gAnchorHostTime) / ticksPerPeriod) : 0;
    *outSampleTime = (Float64)(periods * (UInt64)kRingBufferFrames);
    *outHostTime   = gAnchorHostTime + (UInt64)((Float64)periods * ticksPerPeriod);
    *outSeed       = 1;
    return kAudioHardwareNoError;
}

static OSStatus RS_WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID oid, UInt32 clientID, UInt32 opID, Boolean *outWillDo, Boolean *outInPlace) {
    (void)d; (void)oid; (void)clientID;
    if (opID == kAudioServerPlugInIOOperationWriteMix) {
        *outWillDo = true;
        *outInPlace = true;
    } else {
        *outWillDo = false;
        *outInPlace = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus RS_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID oid, UInt32 cid, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *ci) {
    (void)d; (void)oid; (void)cid; (void)op; (void)n; (void)ci;
    return kAudioHardwareNoError;
}

static OSStatus RS_DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID oid, AudioObjectID sid, UInt32 cid, UInt32 op, UInt32 frameCount, const AudioServerPlugInIOCycleInfo *ci, void *ioMain, void *ioSec) {
    (void)d; (void)oid; (void)sid; (void)cid; (void)ci; (void)ioSec;

    if (op == kAudioServerPlugInIOOperationWriteMix) {
        const float *src = (const float *)ioMain;
        uint64_t w = atomic_load_explicit(&gWritePos, memory_order_relaxed);
        for (UInt32 i = 0; i < frameCount; i++) {
            uint32_t idx = (uint32_t)((w + i) & kRingBufferMask);
            memcpy(&gRingAudio[idx * kNumChannels], &src[i * kNumChannels], sizeof(float) * kNumChannels);
        }
        atomic_store_explicit(&gWritePos, w + frameCount, memory_order_release);
        return kAudioHardwareNoError;
    }

    return kAudioHardwareNoError;
}

static OSStatus RS_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID oid, UInt32 cid, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *ci) {
    (void)d; (void)oid; (void)cid; (void)op; (void)n; (void)ci;
    return kAudioHardwareNoError;
}
