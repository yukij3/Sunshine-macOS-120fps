/*
 * SunshineMicrophone.c - CoreAudio AudioServerPlugIn that exposes a virtual microphone.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * The plug-in publishes two devices that share one clock and one ring buffer:
 *
 *   "Sunshine Microphone"       visible, input only  (what Mac apps record from)
 *   "Sunshine Microphone Feed"  hidden,  output only (what Sunshine writes PC mic audio to)
 *
 * Audio written to the feed at sample time T is read by the microphone at sample time T.
 * Every ring slot carries the sample time it was written for, so the microphone only ever
 * returns audio written for exactly the frame it is reading; anything else (never written,
 * written a ring lap ago, written before the feed stopped) reads as silence.
 *
 * The overall structure follows Apple's NullAudio AudioServerPlugIn sample.
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#pragma mark - Constants

#define kSampleRate          48000.0
#define kChannels            1u
#define kBytesPerFrame       (kChannels * (UInt32)sizeof(Float32))

/* Number of frames between zero time stamps (same value as NullAudio / BlackHole). */
#define kZeroTimeStampPeriod 16384u
/* Loopback ring: 49152 frames = 1.024 s at 48 kHz. */
#define kRingFrames          49152
/* Reported device latency and safety offset, in frames (1 ms and 2 ms). */
#define kLatencyFrames       48u
#define kSafetyOffsetFrames  96u
/* Both devices report the same clock domain so the HAL knows they are in sync. */
#define kClockDomain         0x53554E53u /* 'SUNS' */
/* kAudioDevicePropertyDeviceIsRunningSomewhere lives in the client header AudioHardware.h. */
#define kDeviceIsRunningSomewhere ((AudioObjectPropertySelector)'gone')

#define kManufacturer        CFSTR("Sunshine")
#define kMicName             CFSTR("Sunshine Microphone")
#define kMicUID              CFSTR("SunshineMicrophone_UID")
#define kMicModelUID         CFSTR("SunshineMicrophone_ModelUID")
#define kFeedName            CFSTR("Sunshine Microphone Feed")
#define kFeedUID             CFSTR("SunshineMicrophoneFeed_UID")
#define kFeedModelUID        CFSTR("SunshineMicrophoneFeed_ModelUID")

enum {
  kObjectID_PlugIn     = kAudioObjectPlugInObject,
  kObjectID_Mic        = 2,
  kObjectID_MicStream  = 3,
  kObjectID_Feed       = 4,
  kObjectID_FeedStream = 5,
};

#pragma mark - State

typedef struct {
  AudioObjectID deviceID;
  AudioObjectID streamID;
  CFStringRef name;
  CFStringRef uid;
  CFStringRef modelUID;
  bool isInput;           /* true: mic (input stream); false: feed (output stream) */
  _Atomic UInt32 ioCount; /* number of clients doing IO on this device */
} Device;

static Device gMic = {
  kObjectID_Mic, kObjectID_MicStream, kMicName, kMicUID, kMicModelUID, true, 0,
};
static Device gFeed = {
  kObjectID_Feed, kObjectID_FeedStream, kFeedName, kFeedUID, kFeedModelUID, false, 0,
};

static AudioServerPlugInHostRef gHost = NULL;
static _Atomic UInt32 gRefCount = 0;
static pthread_mutex_t gStateMutex = PTHREAD_MUTEX_INITIALIZER;
static dispatch_queue_t gNotifyQueue = NULL;

/* Shared clock. Only changed while no IO runs on either device. */
static Float64 gHostTicksPerFrame = 0.0;
static _Atomic UInt64 gAnchorHostTime = 0;

/* Shared loopback ring. Tag = sample time the slot was written for, or INT64_MIN. */
static _Atomic(Float32) gRing[kRingFrames];
static _Atomic(int64_t) gRingTag[kRingFrames];

static inline size_t RingIndex(int64_t sampleTime) {
  int64_t m = sampleTime % kRingFrames;
  return (size_t)(m < 0 ? m + kRingFrames : m);
}

static void RingInvalidate(void) {
  for (size_t i = 0; i < kRingFrames; ++i) {
    atomic_store_explicit(&gRingTag[i], INT64_MIN, memory_order_relaxed);
  }
  atomic_thread_fence(memory_order_release);
}

static Device *DeviceForID(AudioObjectID id) {
  if (id == kObjectID_Mic) return &gMic;
  if (id == kObjectID_Feed) return &gFeed;
  return NULL;
}

static Device *DeviceForStreamID(AudioObjectID id) {
  if (id == kObjectID_MicStream) return &gMic;
  if (id == kObjectID_FeedStream) return &gFeed;
  return NULL;
}

/* Whether the device's single stream is visible in the given scope. */
static bool StreamInScope(const Device *d, AudioObjectPropertyScope scope) {
  if (scope == kAudioObjectPropertyScopeGlobal) return true;
  if (scope == kAudioObjectPropertyScopeInput) return d->isInput;
  if (scope == kAudioObjectPropertyScopeOutput) return !d->isInput;
  return false;
}

static AudioStreamBasicDescription StreamFormat(void) {
  AudioStreamBasicDescription f;
  memset(&f, 0, sizeof(f));
  f.mSampleRate = kSampleRate;
  f.mFormatID = kAudioFormatLinearPCM;
  f.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
  f.mBytesPerPacket = kBytesPerFrame;
  f.mFramesPerPacket = 1;
  f.mBytesPerFrame = kBytesPerFrame;
  f.mChannelsPerFrame = kChannels;
  f.mBitsPerChannel = 32;
  return f;
}

#pragma mark - Notifications

static void NotifyRunningChanged(void *ctx) {
  AudioObjectID dev = (AudioObjectID)(uintptr_t)ctx;
  const AudioObjectPropertyAddress addrs[2] = {
    {kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
    {kDeviceIsRunningSomewhere, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
  };
  AudioServerPlugInHostRef host = gHost;
  if (host != NULL && host->PropertiesChanged != NULL) {
    host->PropertiesChanged(host, dev, 2, addrs);
  }
}

/* Sent asynchronously so the host is never re-entered from inside StartIO/StopIO. */
static void PostRunningChanged(AudioObjectID dev) {
  if (gNotifyQueue != NULL) {
    dispatch_async_f(gNotifyQueue, (void *)(uintptr_t)dev, NotifyRunningChanged);
  }
}

#pragma mark - Prototypes

static HRESULT Driver_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG Driver_AddRef(void *inDriver);
static ULONG Driver_Release(void *inDriver);
static OSStatus Driver_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus Driver_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
static OSStatus Driver_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus Driver_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Driver_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Driver_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static OSStatus Driver_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static Boolean Driver_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress);
static OSStatus Driver_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable);
static OSStatus Driver_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize);
static OSStatus Driver_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData);
static OSStatus Driver_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData);
static OSStatus Driver_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Driver_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Driver_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed);
static OSStatus Driver_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace);
static OSStatus Driver_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
static OSStatus Driver_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer);
static OSStatus Driver_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);

static AudioServerPlugInDriverInterface gInterface = {
  NULL,
  Driver_QueryInterface,
  Driver_AddRef,
  Driver_Release,
  Driver_Initialize,
  Driver_CreateDevice,
  Driver_DestroyDevice,
  Driver_AddDeviceClient,
  Driver_RemoveDeviceClient,
  Driver_PerformDeviceConfigurationChange,
  Driver_AbortDeviceConfigurationChange,
  Driver_HasProperty,
  Driver_IsPropertySettable,
  Driver_GetPropertyDataSize,
  Driver_GetPropertyData,
  Driver_SetPropertyData,
  Driver_StartIO,
  Driver_StopIO,
  Driver_GetZeroTimeStamp,
  Driver_WillDoIOOperation,
  Driver_BeginIOOperation,
  Driver_DoIOOperation,
  Driver_EndIOOperation,
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriverRef = &gInterfacePtr;

#pragma mark - Factory

__attribute__((visibility("default"))) void *SunshineMicrophone_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);

void *SunshineMicrophone_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
  (void)inAllocator;
  if (inRequestedTypeUUID != NULL && CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
    return gDriverRef;
  }
  return NULL;
}

#pragma mark - IUnknown

static HRESULT Driver_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
  if (inDriver != gDriverRef || outInterface == NULL) return kAudioHardwareIllegalOperationError;
  CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
  if (requested == NULL) return kAudioHardwareIllegalOperationError;
  HRESULT result = E_NOINTERFACE;
  if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
    atomic_fetch_add(&gRefCount, 1);
    *outInterface = gDriverRef;
    result = S_OK;
  }
  CFRelease(requested);
  return result;
}

static ULONG Driver_AddRef(void *inDriver) {
  if (inDriver != gDriverRef) return 0;
  return atomic_fetch_add(&gRefCount, 1) + 1;
}

static ULONG Driver_Release(void *inDriver) {
  if (inDriver != gDriverRef) return 0;
  UInt32 cur = atomic_load(&gRefCount);
  while (cur > 0 && !atomic_compare_exchange_weak(&gRefCount, &cur, cur - 1)) {
  }
  return cur > 0 ? cur - 1 : 0;
}

#pragma mark - Basic operations

static OSStatus Driver_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  gHost = inHost;

  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  Float64 hostClockFrequency = ((Float64)tb.denom / (Float64)tb.numer) * 1000000000.0;
  gHostTicksPerFrame = hostClockFrequency / kSampleRate;

  if (gNotifyQueue == NULL) {
    gNotifyQueue = dispatch_queue_create("SunshineMicrophone.notify", DISPATCH_QUEUE_SERIAL);
  }
  RingInvalidate();
  return kAudioHardwareNoError;
}

static OSStatus Driver_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID) {
  (void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
  return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Driver_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
  (void)inDriver; (void)inDeviceObjectID;
  return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Driver_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo) {
  (void)inClientInfo;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  return DeviceForID(inDeviceObjectID) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

static OSStatus Driver_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo) {
  (void)inClientInfo;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  return DeviceForID(inDeviceObjectID) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

static OSStatus Driver_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo) {
  (void)inChangeAction; (void)inChangeInfo;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  return DeviceForID(inDeviceObjectID) ? kAudioHardwareNoError : kAudioHardwareBadDeviceError;
}

static OSStatus Driver_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo) {
  (void)inChangeAction; (void)inChangeInfo;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  return DeviceForID(inDeviceObjectID) ? kAudioHardwareNoError : kAudioHardwareBadDeviceError;
}

#pragma mark - Property helpers

/*
 * Property access is implemented once in GetProperty(): with outData == NULL it only
 * computes the size. Returns kAudioHardwareUnknownPropertyError for unsupported selectors.
 */

typedef struct {
  void *out;        /* NULL when only the size is wanted */
  UInt32 capacity;  /* inDataSize */
  UInt32 size;      /* resulting size */
} PropOut;

static OSStatus PutScalar(PropOut *p, const void *value, UInt32 size) {
  if (p->out != NULL) {
    if (p->capacity < size) return kAudioHardwareBadPropertySizeError;
    memcpy(p->out, value, size);
  }
  p->size = size;
  return kAudioHardwareNoError;
}

static OSStatus PutUInt32(PropOut *p, UInt32 v) { return PutScalar(p, &v, sizeof(v)); }
static OSStatus PutFloat64(PropOut *p, Float64 v) { return PutScalar(p, &v, sizeof(v)); }
static OSStatus PutObjectID(PropOut *p, AudioObjectID v) { return PutScalar(p, &v, sizeof(v)); }
static OSStatus PutString(PropOut *p, CFStringRef s) { return PutScalar(p, &s, sizeof(s)); }

/* Arrays: return as many whole items as fit (HAL convention). */
static OSStatus PutArray(PropOut *p, const void *items, UInt32 count, UInt32 itemSize) {
  if (p->out != NULL) {
    UInt32 fit = p->capacity / itemSize;
    if (fit < count) count = fit;
    if (count > 0) memcpy(p->out, items, (size_t)count * itemSize);
  }
  p->size = count * itemSize;
  return kAudioHardwareNoError;
}

static OSStatus PlugInProperty(const AudioObjectPropertyAddress *a, UInt32 qSize, const void *q, PropOut *p) {
  const AudioObjectID devices[2] = {kObjectID_Mic, kObjectID_Feed};
  switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: return PutUInt32(p, kAudioObjectClassID);
    case kAudioObjectPropertyClass: return PutUInt32(p, kAudioPlugInClassID);
    case kAudioObjectPropertyOwner: return PutObjectID(p, kAudioObjectUnknown);
    case kAudioObjectPropertyManufacturer: return PutString(p, kManufacturer);
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
      return PutArray(p, devices, 2, sizeof(AudioObjectID));
    case kAudioPlugInPropertyBoxList:
      return PutArray(p, NULL, 0, sizeof(AudioObjectID));
    case kAudioPlugInPropertyTranslateUIDToBox:
      return PutObjectID(p, kAudioObjectUnknown);
    case kAudioPlugInPropertyTranslateUIDToDevice: {
      AudioObjectID result = kAudioObjectUnknown;
      if (p->out != NULL) {
        if (qSize != sizeof(CFStringRef) || q == NULL) return kAudioHardwareBadPropertySizeError;
        CFStringRef uid = *(const CFStringRef *)q;
        if (uid != NULL && CFEqual(uid, kMicUID)) result = kObjectID_Mic;
        else if (uid != NULL && CFEqual(uid, kFeedUID)) result = kObjectID_Feed;
      }
      return PutObjectID(p, result);
    }
    case kAudioPlugInPropertyResourceBundle: return PutString(p, CFSTR(""));
    default: return kAudioHardwareUnknownPropertyError;
  }
}

static OSStatus DeviceProperty(Device *d, const AudioObjectPropertyAddress *a, PropOut *p) {
  switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: return PutUInt32(p, kAudioObjectClassID);
    case kAudioObjectPropertyClass: return PutUInt32(p, kAudioDeviceClassID);
    case kAudioObjectPropertyOwner: return PutObjectID(p, kObjectID_PlugIn);
    case kAudioObjectPropertyName: return PutString(p, d->name);
    case kAudioObjectPropertyManufacturer: return PutString(p, kManufacturer);
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams:
      return PutArray(p, &d->streamID, StreamInScope(d, a->mScope) ? 1 : 0, sizeof(AudioObjectID));
    case kAudioObjectPropertyControlList:
      return PutArray(p, NULL, 0, sizeof(AudioObjectID));
    case kAudioDevicePropertyDeviceUID: return PutString(p, d->uid);
    case kAudioDevicePropertyModelUID: return PutString(p, d->modelUID);
    case kAudioDevicePropertyTransportType: return PutUInt32(p, kAudioDeviceTransportTypeVirtual);
    case kAudioDevicePropertyRelatedDevices:
      return PutArray(p, &d->deviceID, 1, sizeof(AudioObjectID));
    case kAudioDevicePropertyClockDomain: return PutUInt32(p, kClockDomain);
    case kAudioDevicePropertyDeviceIsAlive: return PutUInt32(p, 1);
    case kAudioDevicePropertyDeviceIsRunning:
    case kDeviceIsRunningSomewhere:
      return PutUInt32(p, atomic_load(&d->ioCount) > 0 ? 1 : 0);
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
      return PutUInt32(p, d->isInput ? 1 : 0);
    case kAudioDevicePropertyLatency: return PutUInt32(p, kLatencyFrames);
    case kAudioDevicePropertySafetyOffset: return PutUInt32(p, kSafetyOffsetFrames);
    case kAudioDevicePropertyNominalSampleRate: return PutFloat64(p, kSampleRate);
    case kAudioDevicePropertyAvailableNominalSampleRates: {
      AudioValueRange r = {kSampleRate, kSampleRate};
      return PutArray(p, &r, 1, sizeof(r));
    }
    case kAudioDevicePropertyIsHidden: return PutUInt32(p, d->isInput ? 0 : 1);
    case kAudioDevicePropertyPreferredChannelsForStereo: {
      UInt32 ch[2] = {1, 1};
      return PutScalar(p, ch, sizeof(ch));
    }
    case kAudioDevicePropertyPreferredChannelLayout: {
      AudioChannelLayout layout;
      memset(&layout, 0, sizeof(layout));
      layout.mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
      layout.mNumberChannelDescriptions = 1;
      layout.mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
      return PutScalar(p, &layout, (UInt32)sizeof(layout));
    }
    case kAudioDevicePropertyZeroTimeStampPeriod: return PutUInt32(p, kZeroTimeStampPeriod);
    case kAudioDevicePropertyClockIsStable: return PutUInt32(p, 1);
    default: return kAudioHardwareUnknownPropertyError;
  }
}

static OSStatus StreamProperty(Device *d, const AudioObjectPropertyAddress *a, PropOut *p) {
  switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: return PutUInt32(p, kAudioObjectClassID);
    case kAudioObjectPropertyClass: return PutUInt32(p, kAudioStreamClassID);
    case kAudioObjectPropertyOwner: return PutObjectID(p, d->deviceID);
    case kAudioObjectPropertyOwnedObjects: return PutArray(p, NULL, 0, sizeof(AudioObjectID));
    case kAudioStreamPropertyIsActive: return PutUInt32(p, 1);
    case kAudioStreamPropertyDirection: return PutUInt32(p, d->isInput ? 1 : 0);
    case kAudioStreamPropertyTerminalType:
      return PutUInt32(p, d->isInput ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeLine);
    case kAudioStreamPropertyStartingChannel: return PutUInt32(p, 1);
    case kAudioStreamPropertyLatency: return PutUInt32(p, 0);
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: {
      AudioStreamBasicDescription f = StreamFormat();
      return PutScalar(p, &f, sizeof(f));
    }
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
      AudioStreamRangedDescription r;
      r.mFormat = StreamFormat();
      r.mSampleRateRange.mMinimum = kSampleRate;
      r.mSampleRateRange.mMaximum = kSampleRate;
      return PutArray(p, &r, 1, sizeof(r));
    }
    default: return kAudioHardwareUnknownPropertyError;
  }
}

static OSStatus GetProperty(AudioObjectID obj, const AudioObjectPropertyAddress *a, UInt32 qSize, const void *q, PropOut *p) {
  if (a == NULL) return kAudioHardwareIllegalOperationError;
  if (obj == kObjectID_PlugIn) return PlugInProperty(a, qSize, q, p);
  Device *d = DeviceForID(obj);
  if (d != NULL) return DeviceProperty(d, a, p);
  d = DeviceForStreamID(obj);
  if (d != NULL) return StreamProperty(d, a, p);
  return kAudioHardwareBadObjectError;
}

#pragma mark - Property operations

static Boolean Driver_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress) {
  (void)inClientProcessID;
  if (inDriver != gDriverRef || inAddress == NULL) return false;
  PropOut p = {NULL, 0, 0};
  /* TranslateUID needs a qualifier only when fetching data, so a size probe is enough. */
  return GetProperty(inObjectID, inAddress, 0, NULL, &p) == kAudioHardwareNoError;
}

static OSStatus Driver_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable) {
  (void)inClientProcessID;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  if (inAddress == NULL || outIsSettable == NULL) return kAudioHardwareIllegalOperationError;
  PropOut p = {NULL, 0, 0};
  OSStatus err = GetProperty(inObjectID, inAddress, 0, NULL, &p);
  if (err != kAudioHardwareNoError) return err;
  *outIsSettable = false; /* fixed format device: nothing is settable */
  return kAudioHardwareNoError;
}

static OSStatus Driver_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize) {
  (void)inClientProcessID;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  if (outDataSize == NULL) return kAudioHardwareIllegalOperationError;
  PropOut p = {NULL, 0, 0};
  OSStatus err = GetProperty(inObjectID, inAddress, inQualifierDataSize, inQualifierData, &p);
  if (err == kAudioHardwareNoError) *outDataSize = p.size;
  return err;
}

static OSStatus Driver_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
  (void)inClientProcessID;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  if (outDataSize == NULL || outData == NULL) return kAudioHardwareIllegalOperationError;
  PropOut p = {outData, inDataSize, 0};
  OSStatus err = GetProperty(inObjectID, inAddress, inQualifierDataSize, inQualifierData, &p);
  if (err == kAudioHardwareNoError) *outDataSize = p.size;
  return err;
}

static OSStatus Driver_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData) {
  (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  if (inAddress == NULL || inData == NULL) return kAudioHardwareIllegalOperationError;
  PropOut probe = {NULL, 0, 0};
  OSStatus err = GetProperty(inObjectID, inAddress, 0, NULL, &probe);
  if (err != kAudioHardwareNoError) return err;

  /* Accept "setting" the only supported rate / format so clients that always set it work. */
  if (DeviceForID(inObjectID) != NULL && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
    if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
    return *(const Float64 *)inData == kSampleRate ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
  }
  if (DeviceForStreamID(inObjectID) != NULL &&
      (inAddress->mSelector == kAudioStreamPropertyVirtualFormat || inAddress->mSelector == kAudioStreamPropertyPhysicalFormat)) {
    if (inDataSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
    const AudioStreamBasicDescription *f = inData;
    AudioStreamBasicDescription ours = StreamFormat();
    bool same = f->mSampleRate == ours.mSampleRate && f->mFormatID == ours.mFormatID &&
                f->mFormatFlags == ours.mFormatFlags && f->mBytesPerFrame == ours.mBytesPerFrame &&
                f->mChannelsPerFrame == ours.mChannelsPerFrame && f->mBitsPerChannel == ours.mBitsPerChannel;
    return same ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
  }
  return kAudioHardwareUnsupportedOperationError;
}

#pragma mark - IO operations

static OSStatus Driver_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
  (void)inClientID;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  Device *d = DeviceForID(inDeviceObjectID);
  if (d == NULL) return kAudioHardwareBadDeviceError;

  bool becameRunning = false;
  pthread_mutex_lock(&gStateMutex);
  UInt32 count = atomic_load(&d->ioCount);
  if (count == UINT32_MAX) {
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareIllegalOperationError;
  }
  if (atomic_load(&gMic.ioCount) == 0 && atomic_load(&gFeed.ioCount) == 0) {
    /* Shared clock (re)starts from scratch: drop everything in the ring. */
    RingInvalidate();
    atomic_store(&gAnchorHostTime, mach_absolute_time());
  }
  atomic_store(&d->ioCount, count + 1);
  becameRunning = (count == 0);
  pthread_mutex_unlock(&gStateMutex);

  if (becameRunning) PostRunningChanged(d->deviceID);
  return kAudioHardwareNoError;
}

static OSStatus Driver_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
  (void)inClientID;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  Device *d = DeviceForID(inDeviceObjectID);
  if (d == NULL) return kAudioHardwareBadDeviceError;

  bool becameStopped = false;
  pthread_mutex_lock(&gStateMutex);
  UInt32 count = atomic_load(&d->ioCount);
  if (count == 0) {
    pthread_mutex_unlock(&gStateMutex);
    return kAudioHardwareIllegalOperationError;
  }
  atomic_store(&d->ioCount, count - 1);
  becameStopped = (count == 1);
  /* Feed gone: audio it wrote ahead of the mic must not be played later. */
  if (becameStopped && !d->isInput) RingInvalidate();
  pthread_mutex_unlock(&gStateMutex);

  if (becameStopped) PostRunningChanged(d->deviceID);
  return kAudioHardwareNoError;
}

static OSStatus Driver_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
  (void)inClientID;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  if (DeviceForID(inDeviceObjectID) == NULL) return kAudioHardwareBadDeviceError;
  if (outSampleTime == NULL || outHostTime == NULL || outSeed == NULL) return kAudioHardwareIllegalOperationError;

  /* Stateless: the latest period boundary at or before now, from the shared anchor. */
  UInt64 anchor = atomic_load_explicit(&gAnchorHostTime, memory_order_relaxed);
  UInt64 now = mach_absolute_time();
  Float64 ticksPerPeriod = gHostTicksPerFrame * (Float64)kZeroTimeStampPeriod;
  UInt64 periods = now > anchor ? (UInt64)((Float64)(now - anchor) / ticksPerPeriod) : 0;

  *outSampleTime = (Float64)periods * (Float64)kZeroTimeStampPeriod;
  *outHostTime = anchor + (UInt64)((Float64)periods * ticksPerPeriod);
  *outSeed = 1;
  return kAudioHardwareNoError;
}

static OSStatus Driver_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace) {
  (void)inClientID;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  Device *d = DeviceForID(inDeviceObjectID);
  if (d == NULL) return kAudioHardwareBadDeviceError;
  if (outWillDo == NULL || outWillDoInPlace == NULL) return kAudioHardwareIllegalOperationError;
  bool will = d->isInput ? inOperationID == kAudioServerPlugInIOOperationReadInput
                         : inOperationID == kAudioServerPlugInIOOperationWriteMix;
  *outWillDo = will;
  *outWillDoInPlace = true;
  return kAudioHardwareNoError;
}

static OSStatus Driver_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
  (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  return DeviceForID(inDeviceObjectID) ? kAudioHardwareNoError : kAudioHardwareBadDeviceError;
}

static OSStatus Driver_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer) {
  (void)inClientID; (void)ioSecondaryBuffer;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  Device *d = DeviceForID(inDeviceObjectID);
  if (d == NULL) return kAudioHardwareBadDeviceError;
  if (inStreamObjectID != d->streamID) return kAudioHardwareBadStreamError;
  if (inIOCycleInfo == NULL || ioMainBuffer == NULL) return kAudioHardwareIllegalOperationError;

  Float32 *buf = (Float32 *)ioMainBuffer;
  const UInt32 frames = inIOBufferFrameSize;

  if (d->isInput && inOperationID == kAudioServerPlugInIOOperationReadInput) {
    const int64_t t0 = (int64_t)llround(inIOCycleInfo->mInputTime.mSampleTime);
    if (atomic_load_explicit(&gFeed.ioCount, memory_order_acquire) == 0) {
      memset(buf, 0, (size_t)frames * kBytesPerFrame);
      return kAudioHardwareNoError;
    }
    for (UInt32 i = 0; i < frames; ++i) {
      const int64_t t = t0 + (int64_t)i;
      const size_t idx = RingIndex(t);
      if (atomic_load_explicit(&gRingTag[idx], memory_order_acquire) == t) {
        buf[i] = atomic_load_explicit(&gRing[idx], memory_order_relaxed);
      } else {
        buf[i] = 0.0f;
      }
    }
  } else if (!d->isInput && inOperationID == kAudioServerPlugInIOOperationWriteMix) {
    /* Nobody is recording: discard. */
    if (atomic_load_explicit(&gMic.ioCount, memory_order_acquire) == 0) return kAudioHardwareNoError;
    const int64_t t0 = (int64_t)llround(inIOCycleInfo->mOutputTime.mSampleTime);
    for (UInt32 i = 0; i < frames; ++i) {
      const int64_t t = t0 + (int64_t)i;
      const size_t idx = RingIndex(t);
      atomic_store_explicit(&gRing[idx], buf[i], memory_order_relaxed);
      atomic_store_explicit(&gRingTag[idx], t, memory_order_release);
    }
  }
  return kAudioHardwareNoError;
}

static OSStatus Driver_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
  (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
  if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
  return DeviceForID(inDeviceObjectID) ? kAudioHardwareNoError : kAudioHardwareBadDeviceError;
}
