// Stillmic.c — "Stillmic" userspace CoreAudio AudioServerPlugIn (HAL plug-in).
//
// Original implementation written against the PUBLIC AudioServerPlugIn API
// (<CoreAudio/AudioServerPlugIn.h>). It is modeled on the structure of Apple's documented
// "Creating an Audio Server Driver Plug-in" sample (NullAudio) — API USAGE patterns only, not
// copied source — so it carries the project's MIT license, NOT the Apple Sample Code License,
// and is explicitly NOT derived from BlackHole (GPL-3.0; reference reading only).
//
// Topology (these UIDs MUST match Sources/Stillmic/main.swift):
//   • Visible INPUT-only device  "Stillmic"        (UID Stillmic:visible:48k2ch) → apps pick this.
//   • Hidden  OUTPUT-only device "Stillmic Engine" (UID Stillmic:engine:48k2ch) → the app renders here.
// Both devices share ONE loopback ring (nn_ring) and a per-device zero-timestamp clock
// (nn_clock) anchored to a SINGLE host-time captured on the 0->1 StartIO transition, so the
// engine's write sample-time axis and the mic's read sample-time axis coincide.
//
// Canonical buffer layout: ONE interleaved Float32 stereo stream [L0,R0,L1,R1,…]; ioMainBuffer
// is passed straight into nn_ring (channels=2) with no de/interleave.

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nn_ring.h"
#include "nn_clock.h"
#include "nn_shm.h"

#pragma mark - Shared contract constants

#define kApp_BundleID           "build.robin.stillmic"
#define kApp_TeamID             "5S5288W3R7"
#define kPlugIn_BundleID        "build.robin.stillmic.driver"
#define kManufacturerName       CFSTR("Robin Obermaier")

#define kDeviceName_Mic         CFSTR("Stillmic")
#define kDeviceName_Engine      CFSTR("Stillmic Engine")
#define kDeviceUID_Mic          CFSTR("Stillmic:visible:48k2ch")
#define kDeviceUID_Engine       CFSTR("Stillmic:engine:48k2ch")
#define kModelUID               CFSTR("Stillmic:model:1")

static const Float64 kSampleRate          = 48000.0;
static const UInt32  kChannels            = 2;
static const UInt32  kZeroTimeStampPeriod = 16384;  // >= 10923 required by AudioServerPlugIn.h
#define kRingFrames 16384u                          // power of two, 341 ms headroom at 48 kHz (128 KB)

enum {
    kObjectID_PlugIn               = kAudioObjectPlugInObject, // 1
    kObjectID_Device_Mic           = 2,
    kObjectID_Stream_Mic_Input     = 3,
    kObjectID_Device_Engine        = 4,
    kObjectID_Stream_Engine_Output = 5
};

#pragma mark - Plug-in state

static AudioServerPlugInHostRef gHost = NULL;

static pthread_mutex_t  gStateMutex         = PTHREAD_MUTEX_INITIALIZER;
static double           gHostTicksPerSecond = 0.0; // set once in Initialize, immutable after
static _Atomic uint32_t gMicIOCount         = 0;
static _Atomic uint32_t gEngineIOCount      = 0;

// Single atomic word: anchor is published on 0->1 StartIO and doubles as the monotonic seed.
static _Atomic uint64_t gAnchorHostTime     = 1;

static float            gRingStorage[kRingFrames * 2]; // interleaved stereo (fallback loopback)
static nn_ring          gRing;

// Single atomic descriptor bundles the SHM mapping, epoch, owner PID, and per-mapping stale flag.
typedef struct {
    const nn_shm_ring *ring;
    uint64_t epoch;
    pid_t owner;
    _Atomic bool stale;
} shm_slot_t;

static _Atomic(shm_slot_t *) gShmSlot          = NULL;
static _Atomic uint32_t      gShmReaders       = 0;
static uint64_t              gNextShmEpoch     = 1;
static uint64_t              gShmConsumerEpoch = 0;
static nn_shm_consumer       gShmConsumer;

extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
#define NN_CS_OPS_STATUS   0u
#define NN_CS_OPS_IDENTITY 11u
#define NN_CS_OPS_TEAMID   14u
#define NN_CS_VALID        0x00000001u
#define NN_CS_ADHOC        0x00000002u

typedef struct {
    uint32_t type;
    uint32_t length;
    char data[256];
} nn_cs_blob;

// Authenticate caller via kernel csops (allowed by coreaudiod.sb without disk reads).
static bool is_authorized_stillmic_client(pid_t pid) {
    if (pid <= 0) return false;
    uint32_t status = 0;
    if (csops(pid, NN_CS_OPS_STATUS, &status, sizeof(status)) != 0) return false;
    if ((status & NN_CS_VALID) == 0) return false;

    nn_cs_blob id_blob;
    memset(&id_blob, 0, sizeof(id_blob));
    if (csops(pid, NN_CS_OPS_IDENTITY, &id_blob, sizeof(id_blob)) != 0) return false;
    id_blob.data[sizeof(id_blob.data) - 1] = '\0';
    if (strcmp(id_blob.data, kApp_BundleID) != 0) return false;

#ifdef STILLMIC_RELEASE_SIGNING
    if ((status & NN_CS_ADHOC) != 0) return false;
    nn_cs_blob team_blob;
    memset(&team_blob, 0, sizeof(team_blob));
    if (csops(pid, NN_CS_OPS_TEAMID, &team_blob, sizeof(team_blob)) != 0) return false;
    team_blob.data[sizeof(team_blob.data) - 1] = '\0';
    if (strcmp(team_blob.data, kApp_TeamID) != 0) return false;
#endif
    return true;
}

static bool is_valid_shm_name(const char *name) {
    if (strncmp(name, "/sm_", 4) != 0) return false;
    size_t len = strlen(name);
    if (len < 8 || len > 31) return false;
    for (size_t i = 4; i < len; i++) {
        char c = name[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
        if (!ok) return false;
    }
    return true;
}

// Replaces or detaches the SHM descriptor safely without racing DoIOOperation(ReadInput).
static void swap_shm_slot(shm_slot_t *next) {
    shm_slot_t *old = atomic_exchange_explicit(&gShmSlot, next, memory_order_seq_cst);
    if (old != NULL) {
        while (atomic_load_explicit(&gShmReaders, memory_order_seq_cst) != 0) {
            usleep(50);
        }
        munmap((void *)old->ring, sizeof(nn_shm_ring));
        free(old);
    }
}

static OSStatus set_shm_name(pid_t clientPid, CFStringRef cfName) {
    if (!is_authorized_stillmic_client(clientPid)) {
        return kAudioHardwareIllegalOperationError;
    }

    char name[64];
    if (!CFStringGetCString(cfName, name, sizeof(name), kCFStringEncodingUTF8)) {
        return kAudioHardwareIllegalOperationError;
    }

    pthread_mutex_lock(&gStateMutex);
    shm_slot_t *cur = atomic_load_explicit(&gShmSlot, memory_order_acquire);
    if (name[0] == '\0') {
        if (cur != NULL && cur->owner == clientPid) {
            swap_shm_slot(NULL);
        }
        pthread_mutex_unlock(&gStateMutex);
        return noErr;
    }

    if (!is_valid_shm_name(name)) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }

    int fd = shm_open(name, O_RDONLY, 0);
    if (fd < 0) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(nn_shm_ring)) {
        close(fd);
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }
    void *mapped = mmap(NULL, sizeof(nn_shm_ring), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }

    const nn_shm_ring *ring = (const nn_shm_ring *)mapped;
    if (ring->magic != NN_SHM_MAGIC || ring->version != NN_SHM_VERSION || ring->capacity_frames != NN_SHM_RING_FRAMES) {
        munmap(mapped, sizeof(nn_shm_ring));
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }

    shm_slot_t *slot = calloc(1, sizeof(*slot));
    if (!slot) {
        munmap(mapped, sizeof(nn_shm_ring));
        pthread_mutex_unlock(&gStateMutex);
        return kAudioHardwareIllegalOperationError;
    }
    slot->ring = ring;
    slot->epoch = gNextShmEpoch++;
    slot->owner = clientPid;
    atomic_init(&slot->stale, false);

    swap_shm_slot(slot);
    pthread_mutex_unlock(&gStateMutex);
    return noErr;
}

#pragma mark - Helpers

static double host_ticks_per_second(void) {
    // mach_absolute_time() * (numer/denom) = nanoseconds → ticks/sec = 1e9 * denom/numer.
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    return 1.0e9 * (double)tb.denom / (double)tb.numer;
}

static AudioStreamBasicDescription MakeASBD(void) {
    AudioStreamBasicDescription a;
    memset(&a, 0, sizeof(a));
    a.mSampleRate       = kSampleRate;
    a.mFormatID         = kAudioFormatLinearPCM;
    a.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked; // interleaved (NOT NonInterleaved)
    a.mBitsPerChannel   = 32;
    a.mChannelsPerFrame = kChannels;
    a.mFramesPerPacket  = 1;
    a.mBytesPerFrame    = kChannels * (UInt32)sizeof(Float32); // 8
    a.mBytesPerPacket   = a.mBytesPerFrame;                    // 8
    return a;
}

static bool isMicDevice(AudioObjectID o)    { return o == kObjectID_Device_Mic; }
static bool isEngineDevice(AudioObjectID o) { return o == kObjectID_Device_Engine; }
static bool isDevice(AudioObjectID o)       { return isMicDevice(o) || isEngineDevice(o); }
static bool isStream(AudioObjectID o)       { return o == kObjectID_Stream_Mic_Input || o == kObjectID_Stream_Engine_Output; }

// The single stream a device owns, filtered by scope. Returns count (0 or 1), fills out[0].
static UInt32 deviceStreamList(AudioObjectID dev, AudioObjectPropertyScope scope, AudioObjectID *out) {
    if (isMicDevice(dev)) {
        if (scope == kAudioObjectPropertyScopeOutput) return 0;
        out[0] = kObjectID_Stream_Mic_Input;
        return 1;
    }
    if (scope == kAudioObjectPropertyScopeInput) return 0;
    out[0] = kObjectID_Stream_Engine_Output;
    return 1;
}

#pragma mark - COM plumbing (forward decls)

static HRESULT  Stillmic_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG    Stillmic_AddRef(void *inDriver);
static ULONG    Stillmic_Release(void *inDriver);
static OSStatus Stillmic_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus Stillmic_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
static OSStatus Stillmic_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus Stillmic_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Stillmic_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Stillmic_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static OSStatus Stillmic_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static Boolean  Stillmic_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress);
static OSStatus Stillmic_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable);
static OSStatus Stillmic_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize);
static OSStatus Stillmic_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData);
static OSStatus Stillmic_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData);
static OSStatus Stillmic_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Stillmic_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Stillmic_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed);
static OSStatus Stillmic_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace);
static OSStatus Stillmic_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
static OSStatus Stillmic_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer);
static OSStatus Stillmic_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    Stillmic_QueryInterface,
    Stillmic_AddRef,
    Stillmic_Release,
    Stillmic_Initialize,
    Stillmic_CreateDevice,
    Stillmic_DestroyDevice,
    Stillmic_AddDeviceClient,
    Stillmic_RemoveDeviceClient,
    Stillmic_PerformDeviceConfigurationChange,
    Stillmic_AbortDeviceConfigurationChange,
    Stillmic_HasProperty,
    Stillmic_IsPropertySettable,
    Stillmic_GetPropertyDataSize,
    Stillmic_GetPropertyData,
    Stillmic_SetPropertyData,
    Stillmic_StartIO,
    Stillmic_StopIO,
    Stillmic_GetZeroTimeStamp,
    Stillmic_WillDoIOOperation,
    Stillmic_BeginIOOperation,
    Stillmic_DoIOOperation,
    Stillmic_EndIOOperation
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef        gDriverRef    = &gInterfacePtr;

#pragma mark - Factory (referenced by Info.plist CFPlugInFactories)

void *Stillmic_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);
void *Stillmic_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (inRequestedTypeUUID != NULL && CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        return gDriverRef;
    }
    return NULL;
}

#pragma mark - COM

static HRESULT Stillmic_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    if (inDriver != gDriverRef || outInterface == NULL) return kAudioHardwareIllegalOperationError;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    HRESULT result = E_NOINTERFACE;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        *outInterface = gDriverRef;
        Stillmic_AddRef(inDriver);
        result = S_OK;
    }
    CFRelease(requested);
    return result;
}

// Singleton — there is exactly one driver object for the lifetime of coreaudiod.
static ULONG Stillmic_AddRef(void *inDriver)  { (void)inDriver; return 1; }
static ULONG Stillmic_Release(void *inDriver) { (void)inDriver; return 1; }

#pragma mark - Lifecycle

static OSStatus Stillmic_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    gHost = inHost;
    pthread_mutex_lock(&gStateMutex);
    gHostTicksPerSecond = host_ticks_per_second();
    nn_ring_init(&gRing, gRingStorage, kRingFrames, kChannels);
    nn_ring_clear(&gRing);
    uint64_t now = mach_absolute_time();
    atomic_store_explicit(&gAnchorHostTime, now ? now : 1u, memory_order_release);
    pthread_mutex_unlock(&gStateMutex);
    return noErr;
}

// Static topology — devices are not created/destroyed at runtime.
static OSStatus Stillmic_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID) {
    (void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus Stillmic_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
    (void)inDriver; (void)inDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus Stillmic_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return noErr;
}
static OSStatus Stillmic_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return noErr;
}
static OSStatus Stillmic_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return noErr;
}
static OSStatus Stillmic_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return noErr;
}

#pragma mark - Property: size

static OSStatus Stillmic_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    if (inAddress == NULL || outDataSize == NULL) return kAudioHardwareIllegalOperationError;

    const AudioObjectPropertySelector sel = inAddress->mSelector;
    const AudioObjectPropertyScope    scope = inAddress->mScope;

    if (inObjectID == kObjectID_PlugIn) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:             *outDataSize = sizeof(AudioObjectID); return noErr;
            case kAudioObjectPropertyManufacturer:
            case kAudioPlugInPropertyResourceBundle:    *outDataSize = sizeof(CFStringRef);   return noErr;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList:        *outDataSize = 2 * sizeof(AudioObjectID); return noErr;
            case kAudioPlugInPropertyTranslateUIDToDevice: *outDataSize = sizeof(AudioObjectID); return noErr;
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (isDevice(inObjectID)) {
        AudioObjectID tmp[1];
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:                          *outDataSize = sizeof(AudioObjectID); return noErr;
            case kAudioObjectPropertyName:
            case kAudioObjectPropertyManufacturer:
            case kAudioDevicePropertyDeviceUID:
            case kAudioDevicePropertyModelUID:                       *outDataSize = sizeof(CFStringRef); return noErr;
            case kAudioDevicePropertyTransportType:
            case kAudioDevicePropertyClockDomain:
            case kAudioDevicePropertyDeviceIsAlive:
            case kAudioDevicePropertyDeviceIsRunning:
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            case kAudioDevicePropertyLatency:
            case kAudioDevicePropertySafetyOffset:
            case kAudioDevicePropertyIsHidden:
            case kAudioDevicePropertyZeroTimeStampPeriod:            *outDataSize = sizeof(UInt32); return noErr;
            case kAudioDevicePropertyNominalSampleRate:              *outDataSize = sizeof(Float64); return noErr;
            case kAudioDevicePropertyRelatedDevices:                *outDataSize = sizeof(AudioObjectID); return noErr;
            case kAudioObjectPropertyOwnedObjects:
            case kAudioDevicePropertyStreams:                       *outDataSize = deviceStreamList(inObjectID, scope, tmp) * sizeof(AudioObjectID); return noErr;
            case kAudioObjectPropertyControlList:                   *outDataSize = 0; return noErr;
            case kAudioDevicePropertyAvailableNominalSampleRates:  *outDataSize = sizeof(AudioValueRange); return noErr;
            case kAudioDevicePropertyPreferredChannelsForStereo:   *outDataSize = 2 * sizeof(UInt32); return noErr;
            case kAudioObjectPropertyCustomPropertyInfoList:
                *outDataSize = isMicDevice(inObjectID) ? sizeof(AudioServerPlugInCustomPropertyInfo) : 0;
                return noErr;
            default:
                if (sel == NN_SHM_PROP_SHMN && isMicDevice(inObjectID)) {
                    *outDataSize = sizeof(CFStringRef);
                    return noErr;
                }
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (isStream(inObjectID)) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass:
            case kAudioObjectPropertyClass:
            case kAudioObjectPropertyOwner:                  *outDataSize = sizeof(AudioObjectID); return noErr;
            case kAudioStreamPropertyIsActive:
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyTerminalType:
            case kAudioStreamPropertyStartingChannel:
            case kAudioStreamPropertyLatency:                *outDataSize = sizeof(UInt32); return noErr;
            case kAudioObjectPropertyOwnedObjects:           *outDataSize = 0; return noErr;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat:         *outDataSize = sizeof(AudioStreamBasicDescription); return noErr;
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats: *outDataSize = sizeof(AudioStreamRangedDescription); return noErr;
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

#pragma mark - Property: get

#define CLAMP_ARRAY(elemType, count) \
    UInt32 _avail = inDataSize / (UInt32)sizeof(elemType); \
    UInt32 _n = (_avail < (count)) ? _avail : (count);

// Scalar/CFString writes MUST validate the caller's buffer first. coreaudiod normally sizes the
// buffer from GetPropertyDataSize, but a short buffer would otherwise corrupt the daemon's heap —
// Apple's NullAudio guards EVERY branch this way. CFString copies are +1 retained for the HAL.
#define PUT_SCALAR(type, val) do { \
        if (inDataSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
        *(type *)outData = (val); *outDataSize = (UInt32)sizeof(type); return noErr; \
    } while (0)
#define PUT_CFSTRING(cf) do { \
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError; \
        *(CFStringRef *)outData = CFStringCreateCopy(NULL, (cf)); \
        *outDataSize = (UInt32)sizeof(CFStringRef); return noErr; \
    } while (0)

static OSStatus Stillmic_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)inDriver; (void)inClientProcessID;
    if (inAddress == NULL || outDataSize == NULL || outData == NULL) return kAudioHardwareIllegalOperationError;

    const AudioObjectPropertySelector sel   = inAddress->mSelector;
    const AudioObjectPropertyScope    scope = inAddress->mScope;

    if (inObjectID == kObjectID_PlugIn) {
        switch (sel) {
            case kAudioObjectPropertyBaseClass: PUT_SCALAR(AudioClassID, kAudioObjectClassID);
            case kAudioObjectPropertyClass:     PUT_SCALAR(AudioClassID, kAudioPlugInClassID);
            case kAudioObjectPropertyOwner:     PUT_SCALAR(AudioObjectID, kAudioObjectUnknown);
            case kAudioObjectPropertyManufacturer:   PUT_CFSTRING(kManufacturerName);
            case kAudioPlugInPropertyResourceBundle: PUT_CFSTRING(CFSTR(""));
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList: {
                AudioObjectID devs[2] = { kObjectID_Device_Mic, kObjectID_Device_Engine };
                CLAMP_ARRAY(AudioObjectID, 2);
                memcpy(outData, devs, _n * sizeof(AudioObjectID));
                *outDataSize = _n * sizeof(AudioObjectID);
                return noErr;
            }
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                if (inQualifierDataSize != sizeof(CFStringRef) || inQualifierData == NULL) return kAudioHardwareIllegalOperationError;
                if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                CFStringRef uid = *(const CFStringRef *)inQualifierData;
                if (uid == NULL) return kAudioHardwareIllegalOperationError; // don't CFEqual a NULL qualifier
                AudioObjectID match = kAudioObjectUnknown;
                if (CFEqual(uid, kDeviceUID_Mic))         match = kObjectID_Device_Mic;
                else if (CFEqual(uid, kDeviceUID_Engine)) match = kObjectID_Device_Engine;
                *(AudioObjectID *)outData = match;
                *outDataSize = sizeof(AudioObjectID);
                return noErr;
            }
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    if (isDevice(inObjectID)) {
        const bool mic = isMicDevice(inObjectID);
        switch (sel) {
            case kAudioObjectPropertyBaseClass: PUT_SCALAR(AudioClassID, kAudioObjectClassID);
            case kAudioObjectPropertyClass:     PUT_SCALAR(AudioClassID, kAudioDeviceClassID);
            case kAudioObjectPropertyOwner:     PUT_SCALAR(AudioObjectID, kObjectID_PlugIn);
            case kAudioObjectPropertyName:      PUT_CFSTRING(mic ? kDeviceName_Mic : kDeviceName_Engine);
            case kAudioObjectPropertyManufacturer: PUT_CFSTRING(kManufacturerName);
            case kAudioDevicePropertyDeviceUID: PUT_CFSTRING(mic ? kDeviceUID_Mic : kDeviceUID_Engine);
            case kAudioDevicePropertyModelUID:  PUT_CFSTRING(kModelUID);
            case kAudioDevicePropertyTransportType: PUT_SCALAR(UInt32, kAudioDeviceTransportTypeVirtual);
            case kAudioDevicePropertyClockDomain: PUT_SCALAR(UInt32, 0);
            case kAudioDevicePropertyDeviceIsAlive: PUT_SCALAR(UInt32, 1);
            case kAudioDevicePropertyDeviceIsRunning: {
                UInt32 count = atomic_load_explicit(mic ? &gMicIOCount : &gEngineIOCount, memory_order_acquire);
                PUT_SCALAR(UInt32, count > 0 ? 1 : 0);
            }
            // The hidden engine must NEVER be auto-selected as a default device, and the
            // visible mic is input-only (never a default output or system-output device).
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                PUT_SCALAR(UInt32, (UInt32)((mic && scope == kAudioObjectPropertyScopeInput) ? 1 : 0));
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                PUT_SCALAR(UInt32, 0);
            case kAudioDevicePropertyLatency:       PUT_SCALAR(UInt32, 0);
            case kAudioDevicePropertySafetyOffset:  PUT_SCALAR(UInt32, 0);
            case kAudioDevicePropertyIsHidden:      PUT_SCALAR(UInt32, (UInt32)(mic ? 0 : 1));
            case kAudioDevicePropertyZeroTimeStampPeriod: PUT_SCALAR(UInt32, kZeroTimeStampPeriod);
            case kAudioDevicePropertyNominalSampleRate: PUT_SCALAR(Float64, kSampleRate);
            case kAudioDevicePropertyRelatedDevices: {
                CLAMP_ARRAY(AudioObjectID, 1);
                if (_n >= 1) ((AudioObjectID *)outData)[0] = inObjectID;
                *outDataSize = _n * sizeof(AudioObjectID);
                return noErr;
            }
            case kAudioObjectPropertyOwnedObjects:
            case kAudioDevicePropertyStreams: {
                AudioObjectID streams[1];
                UInt32 count = deviceStreamList(inObjectID, scope, streams);
                CLAMP_ARRAY(AudioObjectID, count);
                memcpy(outData, streams, _n * sizeof(AudioObjectID));
                *outDataSize = _n * sizeof(AudioObjectID);
                return noErr;
            }
            case kAudioObjectPropertyControlList: *outDataSize = 0; return noErr;
            case kAudioDevicePropertyAvailableNominalSampleRates: {
                AudioValueRange r = { kSampleRate, kSampleRate };
                CLAMP_ARRAY(AudioValueRange, 1);
                if (_n >= 1) ((AudioValueRange *)outData)[0] = r;
                *outDataSize = _n * sizeof(AudioValueRange);
                return noErr;
            }
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                if (inDataSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
                ((UInt32 *)outData)[0] = 1; ((UInt32 *)outData)[1] = 2;
                *outDataSize = 2 * sizeof(UInt32);
                return noErr;
            }
            case kAudioObjectPropertyCustomPropertyInfoList: {
                if (!mic) { *outDataSize = 0; return noErr; }
                AudioServerPlugInCustomPropertyInfo info = {
                    NN_SHM_PROP_SHMN,
                    kAudioServerPlugInCustomPropertyDataTypeCFString,
                    kAudioServerPlugInCustomPropertyDataTypeNone
                };
                CLAMP_ARRAY(AudioServerPlugInCustomPropertyInfo, 1);
                if (_n >= 1) ((AudioServerPlugInCustomPropertyInfo *)outData)[0] = info;
                *outDataSize = _n * sizeof(AudioServerPlugInCustomPropertyInfo);
                return noErr;
            }
            default:
                if (sel == NN_SHM_PROP_SHMN && mic) {
                    const bool attached = atomic_load_explicit(&gShmSlot, memory_order_acquire) != NULL;
                    PUT_CFSTRING(attached ? CFSTR("1") : CFSTR(""));
                }
                return kAudioHardwareUnknownPropertyError;
        }
    }

    if (isStream(inObjectID)) {
        const bool input = (inObjectID == kObjectID_Stream_Mic_Input);
        switch (sel) {
            case kAudioObjectPropertyBaseClass: PUT_SCALAR(AudioClassID, kAudioObjectClassID);
            case kAudioObjectPropertyClass:     PUT_SCALAR(AudioClassID, kAudioStreamClassID);
            case kAudioObjectPropertyOwner:     PUT_SCALAR(AudioObjectID, input ? kObjectID_Device_Mic : kObjectID_Device_Engine);
            case kAudioStreamPropertyIsActive:  PUT_SCALAR(UInt32, 1);
            case kAudioStreamPropertyDirection: PUT_SCALAR(UInt32, (UInt32)(input ? 1 : 0)); // 1=input, 0=output
            case kAudioStreamPropertyTerminalType: PUT_SCALAR(UInt32, (UInt32)(input ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker));
            case kAudioStreamPropertyStartingChannel: PUT_SCALAR(UInt32, 1);
            case kAudioStreamPropertyLatency:   PUT_SCALAR(UInt32, 0);
            case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return noErr;
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat: {
                if (inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
                *(AudioStreamBasicDescription *)outData = MakeASBD();
                *outDataSize = sizeof(AudioStreamBasicDescription);
                return noErr;
            }
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats: {
                AudioStreamRangedDescription d;
                memset(&d, 0, sizeof(d));
                d.mFormat = MakeASBD();
                d.mSampleRateRange.mMinimum = kSampleRate;
                d.mSampleRateRange.mMaximum = kSampleRate;
                CLAMP_ARRAY(AudioStreamRangedDescription, 1);
                if (_n >= 1) ((AudioStreamRangedDescription *)outData)[0] = d;
                *outDataSize = _n * sizeof(AudioStreamRangedDescription);
                return noErr;
            }
            default: return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

#pragma mark - Property: has / settable / set

static Boolean Stillmic_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress) {
    UInt32 size = 0;
    // A property exists iff we can compute its size. Size never depends on qualifier values here.
    OSStatus err = Stillmic_GetPropertyDataSize(inDriver, inObjectID, inClientProcessID, inAddress, 0, NULL, &size);
    return err == noErr;
}

static OSStatus Stillmic_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable) {
    if (inAddress == NULL || outIsSettable == NULL) return kAudioHardwareIllegalOperationError;
    UInt32 size = 0;
    OSStatus err = Stillmic_GetPropertyDataSize(inDriver, inObjectID, inClientProcessID, inAddress, 0, NULL, &size);
    if (err != noErr) return err;

    switch (inAddress->mSelector) {
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioDevicePropertyNominalSampleRate:
            *outIsSettable = true; break;
        default:
            *outIsSettable = (inAddress->mSelector == NN_SHM_PROP_SHMN && isMicDevice(inObjectID));
            break;
    }
    return noErr;
}

static OSStatus Stillmic_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData) {
    (void)inDriver; (void)inQualifierDataSize; (void)inQualifierData;
    if (inAddress == NULL || inData == NULL) return kAudioHardwareIllegalOperationError;

    if (isMicDevice(inObjectID) && inAddress->mSelector == NN_SHM_PROP_SHMN) {
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        CFStringRef name = *(const CFStringRef *)inData;
        if (name == NULL) return kAudioHardwareIllegalOperationError;
        return set_shm_name(inClientProcessID, name);
    }

    // Single fixed format / sample rate — accept the canonical value, reject anything else
    // loudly rather than silently pretending to support an alternate rate.
    if (isDevice(inObjectID) && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        return (*(const Float64 *)inData == kSampleRate) ? noErr : kAudioHardwareIllegalOperationError;
    }
    if (isStream(inObjectID) && (inAddress->mSelector == kAudioStreamPropertyVirtualFormat || inAddress->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)inData;
        AudioStreamBasicDescription want = MakeASBD();
        // Validate the FULL canonical ASBD. Checking only rate/id/channels/bits would let a client
        // negotiate a NON-interleaved or differently-packed layout that DoIOOperation (which treats
        // ioMainBuffer as packed interleaved Float32) would then silently corrupt / channel-swap.
        bool ok = (f->mSampleRate       == want.mSampleRate) &&
                  (f->mFormatID         == want.mFormatID) &&
                  (f->mFormatFlags      == want.mFormatFlags) &&   // interleaved + float + packed
                  (f->mBitsPerChannel   == want.mBitsPerChannel) &&
                  (f->mChannelsPerFrame == want.mChannelsPerFrame) &&
                  (f->mFramesPerPacket  == want.mFramesPerPacket) &&
                  (f->mBytesPerFrame    == want.mBytesPerFrame) &&
                  (f->mBytesPerPacket   == want.mBytesPerPacket);
        return ok ? noErr : kAudioHardwareIllegalOperationError;
    }

    return kAudioHardwareUnknownPropertyError;
}

#pragma mark - IO

static OSStatus Stillmic_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inClientID;
    if (!isDevice(inDeviceObjectID)) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&gStateMutex);
    const uint32_t micCount = atomic_load_explicit(&gMicIOCount, memory_order_relaxed);
    const uint32_t engCount = atomic_load_explicit(&gEngineIOCount, memory_order_relaxed);
    if (micCount + engCount == 0) {
        if (gRing.storage == NULL) nn_ring_init(&gRing, gRingStorage, kRingFrames, kChannels);
        nn_ring_reset(&gRing);
        uint64_t now = mach_absolute_time();
        uint64_t prev = atomic_load_explicit(&gAnchorHostTime, memory_order_relaxed);
        if (now <= prev) now = prev + 1u;
        atomic_store_explicit(&gAnchorHostTime, now, memory_order_release);
    }
    if (isMicDevice(inDeviceObjectID)) {
        atomic_store_explicit(&gMicIOCount, micCount + 1, memory_order_release);
    } else {
        atomic_store_explicit(&gEngineIOCount, engCount + 1, memory_order_release);
    }
    pthread_mutex_unlock(&gStateMutex);
    return noErr;
}

static OSStatus Stillmic_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inClientID;
    if (!isDevice(inDeviceObjectID)) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&gStateMutex);
    if (isMicDevice(inDeviceObjectID)) {
        uint32_t c = atomic_load_explicit(&gMicIOCount, memory_order_relaxed);
        if (c > 0) atomic_store_explicit(&gMicIOCount, c - 1, memory_order_release);
    } else {
        uint32_t c = atomic_load_explicit(&gEngineIOCount, memory_order_relaxed);
        if (c > 0) atomic_store_explicit(&gEngineIOCount, c - 1, memory_order_release);
    }
    pthread_mutex_unlock(&gStateMutex);
    return noErr;
}

// Wait-free on the real-time HAL thread: reads the single atomic anchor word (also used as seed).
static OSStatus Stillmic_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    (void)inDriver; (void)inClientID;
    if (!isDevice(inDeviceObjectID) || outSampleTime == NULL || outHostTime == NULL || outSeed == NULL) return kAudioHardwareIllegalOperationError;

    const uint64_t anchor = atomic_load_explicit(&gAnchorHostTime, memory_order_acquire);
    uint64_t st = 0, ht = 0;
    nn_clock_compute_at(anchor, gHostTicksPerSecond, kSampleRate, kZeroTimeStampPeriod, mach_absolute_time(), &st, &ht);

    *outSampleTime = (Float64)st;
    *outHostTime   = ht;
    *outSeed       = anchor;
    return noErr;
}

static OSStatus Stillmic_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace) {
    (void)inDriver; (void)inClientID;
    // Direction-specific, mirroring DoIOOperation: the mic only reads input, the engine only
    // writes its mix. (Claiming both on both devices is harmless but misrepresents the topology.)
    bool will = (isMicDevice(inDeviceObjectID)    && inOperationID == kAudioServerPlugInIOOperationReadInput) ||
                (isEngineDevice(inDeviceObjectID) && inOperationID == kAudioServerPlugInIOOperationWriteMix);
    if (outWillDo)        *outWillDo = will;
    if (outWillDoInPlace) *outWillDoInPlace = true;
    return noErr;
}

static OSStatus Stillmic_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return noErr;
}

// Real-time path: NO allocation / locks / syscalls. gRing is lock-free; the shared
// nn_clock keeps the mic read trailing the engine write on a common sample-time axis.
static OSStatus Stillmic_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer) {
    (void)inDriver; (void)inStreamObjectID; (void)inClientID; (void)ioSecondaryBuffer;
    if (ioMainBuffer == NULL || inIOCycleInfo == NULL) return noErr;

    if (isEngineDevice(inDeviceObjectID) && inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        double sd = inIOCycleInfo->mOutputTime.mSampleTime;
        if (!(sd >= 0.0)) sd = 0.0;
        nn_ring_write_at(&gRing, (uint64_t)sd, (const float *)ioMainBuffer, inIOBufferFrameSize);
        return noErr;
    }

    if (isMicDevice(inDeviceObjectID) && inOperationID == kAudioServerPlugInIOOperationReadInput) {
        atomic_fetch_add_explicit(&gShmReaders, 1, memory_order_seq_cst);
        shm_slot_t *slot = atomic_load_explicit(&gShmSlot, memory_order_seq_cst);
        if (slot != NULL) {
            if (slot->epoch != gShmConsumerEpoch) {
                gShmConsumerEpoch = slot->epoch;
                gShmConsumer.last_gen = 0;
                nn_shm_consumer_reset(&gShmConsumer);
            }
            bool stale = false;
            nn_shm_pull_stereo(&gShmConsumer, slot->ring, (float *)ioMainBuffer, inIOBufferFrameSize, &stale);
            atomic_store_explicit(&slot->stale, stale, memory_order_relaxed);
        } else {
            double sd = inIOCycleInfo->mInputTime.mSampleTime;
            if (!(sd >= 0.0)) sd = 0.0;
            nn_ring_read_at(&gRing, (uint64_t)sd, (float *)ioMainBuffer, inIOBufferFrameSize);
        }
        atomic_fetch_sub_explicit(&gShmReaders, 1, memory_order_release);
        return noErr;
    }

    return noErr;
}

static OSStatus Stillmic_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return noErr;
}
