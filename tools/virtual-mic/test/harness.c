/*
 * harness.c - loads SunshineMicrophone.driver in-process with a fake HAL host and
 * checks its devices, clock and loopback behaviour.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Usage: harness <path to SunshineMicrophone.driver/Contents/MacOS/SunshineMicrophone>
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define kIsRunningSomewhere ((AudioObjectPropertySelector)'gone')
#define kRingFrames 49152
#define kPeriod 16384

static int gFailures = 0;
static int gChecks = 0;

#define CHECK(cond, ...)                                    \
  do {                                                      \
    ++gChecks;                                              \
    if (!(cond)) {                                          \
      ++gFailures;                                          \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);  \
      fprintf(stderr, __VA_ARGS__);                         \
      fprintf(stderr, "\n");                                \
    }                                                       \
  } while (0)

#define SECTION(name) printf("-- %s\n", name)

/* ---------- fake host ---------- */

typedef struct {
  AudioObjectID object;
  AudioObjectPropertySelector selector;
} Change;

static pthread_mutex_t gChangesLock = PTHREAD_MUTEX_INITIALIZER;
static Change gChanges[256];
static int gChangeCount = 0;

static OSStatus Host_PropertiesChanged(AudioServerPlugInHostRef inHost, AudioObjectID inObjectID, UInt32 inNumberAddresses, const AudioObjectPropertyAddress *inAddresses) {
  (void)inHost;
  pthread_mutex_lock(&gChangesLock);
  for (UInt32 i = 0; i < inNumberAddresses && gChangeCount < 256; ++i) {
    gChanges[gChangeCount].object = inObjectID;
    gChanges[gChangeCount].selector = inAddresses[i].mSelector;
    ++gChangeCount;
  }
  pthread_mutex_unlock(&gChangesLock);
  return 0;
}
static OSStatus Host_CopyFromStorage(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef *out) { (void)h; (void)k; if (out) *out = NULL; return 0; }
static OSStatus Host_WriteToStorage(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef d) { (void)h; (void)k; (void)d; return 0; }
static OSStatus Host_DeleteFromStorage(AudioServerPlugInHostRef h, CFStringRef k) { (void)h; (void)k; return 0; }
static OSStatus Host_RequestDeviceConfigurationChange(AudioServerPlugInHostRef h, AudioObjectID d, UInt64 a, void *i) { (void)h; (void)d; (void)a; (void)i; return 0; }

static AudioServerPlugInHostInterface gHost = {
  Host_PropertiesChanged, Host_CopyFromStorage, Host_WriteToStorage,
  Host_DeleteFromStorage, Host_RequestDeviceConfigurationChange,
};

/* Wait up to 1 s for a change notification for (object, selector). Consumes it. */
static bool WaitForChange(AudioObjectID obj, AudioObjectPropertySelector sel) {
  for (int tries = 0; tries < 100; ++tries) {
    pthread_mutex_lock(&gChangesLock);
    for (int i = 0; i < gChangeCount; ++i) {
      if (gChanges[i].object == obj && gChanges[i].selector == sel) {
        gChanges[i] = gChanges[--gChangeCount];
        pthread_mutex_unlock(&gChangesLock);
        return true;
      }
    }
    pthread_mutex_unlock(&gChangesLock);
    usleep(10000);
  }
  return false;
}

static void ClearChanges(void) {
  pthread_mutex_lock(&gChangesLock);
  gChangeCount = 0;
  pthread_mutex_unlock(&gChangesLock);
}

/* ---------- driver helpers ---------- */

static AudioServerPlugInDriverRef D;

static OSStatus GetProp(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, UInt32 qSize, const void *q, UInt32 size, UInt32 *outSize, void *out) {
  AudioObjectPropertyAddress a = {sel, scope, kAudioObjectPropertyElementMain};
  return (*D)->GetPropertyData(D, obj, 0, &a, qSize, q, size, outSize, out);
}

static UInt32 GetU32(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) {
  UInt32 v = 0xDEADBEEF, sz = 0;
  OSStatus err = GetProp(obj, sel, scope, 0, NULL, sizeof(v), &sz, &v);
  CHECK(err == 0 && sz == sizeof(v), "GetU32(obj %u, '%.4s') err %d size %u", obj, (char *)&(UInt32){CFSwapInt32HostToBig(sel)}, (int)err, sz);
  return v;
}

static bool StrEq(AudioObjectID obj, AudioObjectPropertySelector sel, const char *expect) {
  CFStringRef s = NULL;
  UInt32 sz = 0;
  OSStatus err = GetProp(obj, sel, kAudioObjectPropertyScopeGlobal, 0, NULL, sizeof(s), &sz, &s);
  if (err != 0 || s == NULL) return false;
  char buf[256] = {0};
  CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8);
  CFRelease(s);
  return strcmp(buf, expect) == 0;
}

static UInt32 GetIDs(AudioObjectID obj, AudioObjectPropertySelector sel, AudioObjectPropertyScope scope, AudioObjectID *ids, UInt32 max) {
  AudioObjectPropertyAddress a = {sel, scope, kAudioObjectPropertyElementMain};
  UInt32 sz = 0;
  OSStatus err = (*D)->GetPropertyDataSize(D, obj, 0, &a, 0, NULL, &sz);
  CHECK(err == 0, "GetPropertyDataSize obj %u err %d", obj, (int)err);
  UInt32 got = 0;
  err = GetProp(obj, sel, scope, 0, NULL, max * sizeof(AudioObjectID), &got, ids);
  CHECK(err == 0, "GetIDs obj %u err %d", obj, (int)err);
  CHECK(got == sz, "size mismatch %u vs %u", got, sz);
  return got / sizeof(AudioObjectID);
}

static AudioObjectID TranslateUID(const char *uid) {
  CFStringRef s = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
  AudioObjectID id = 0xFFFF;
  UInt32 sz = 0;
  OSStatus err = GetProp(kAudioObjectPlugInObject, kAudioPlugInPropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, sizeof(s), &s, sizeof(id), &sz, &id);
  CFRelease(s);
  CHECK(err == 0, "TranslateUIDToDevice(%s) err %d", uid, (int)err);
  return id;
}

static UInt32 IsRunning(AudioObjectID dev) { return GetU32(dev, kAudioDevicePropertyDeviceIsRunning, kAudioObjectPropertyScopeGlobal); }
static UInt32 IsRunningSomewhere(AudioObjectID dev) { return GetU32(dev, kIsRunningSomewhere, kAudioObjectPropertyScopeGlobal); }

static AudioObjectID gMic, gFeed, gMicStream, gFeedStream;

static OSStatus DoIO(AudioObjectID dev, AudioObjectID stream, UInt32 op, int64_t sampleTime, float *buf, UInt32 frames) {
  AudioServerPlugInIOCycleInfo info;
  memset(&info, 0, sizeof(info));
  info.mNominalIOBufferFrameSize = frames;
  info.mInputTime.mSampleTime = (Float64)sampleTime;
  info.mOutputTime.mSampleTime = (Float64)sampleTime;
  info.mInputTime.mFlags = info.mOutputTime.mFlags = kAudioTimeStampSampleTimeValid;
  OSStatus err = (*D)->BeginIOOperation(D, dev, 1, op, frames, &info);
  if (err) return err;
  err = (*D)->DoIOOperation(D, dev, stream, 1, op, frames, &info, buf, NULL);
  if (err) return err;
  return (*D)->EndIOOperation(D, dev, 1, op, frames, &info);
}

static OSStatus WriteFeed(int64_t t, const float *src, UInt32 n) {
  float tmp[4096];
  memcpy(tmp, src, n * sizeof(float));
  return DoIO(gFeed, gFeedStream, kAudioServerPlugInIOOperationWriteMix, t, tmp, n);
}

static OSStatus ReadMic(int64_t t, float *dst, UInt32 n) {
  for (UInt32 i = 0; i < n; ++i) dst[i] = 12345.0f; /* garbage the driver must overwrite */
  return DoIO(gMic, gMicStream, kAudioServerPlugInIOOperationReadInput, t, dst, n);
}

static void Pattern(float *buf, UInt32 n, int64_t t) {
  for (UInt32 i = 0; i < n; ++i) buf[i] = (float)sin((double)(t + i) * 0.01) * 0.5f + 0.001f;
}

static bool AllZero(const float *b, UInt32 n) {
  for (UInt32 i = 0; i < n; ++i) if (b[i] != 0.0f) return false;
  return true;
}

static bool SameAs(const float *a, const float *b, UInt32 n) {
  return memcmp(a, b, n * sizeof(float)) == 0;
}

/* ---------- threaded real-time simulation ---------- */

static Float64 gTicksPerFrame;
static atomic_bool gStop;
static atomic_long gMatched, gMismatched, gSilentAfterWarmup;

static float ValueAt(int64_t t) { return (float)(t % 9973) / 9973.0f + 0.0001f; }

static int64_t NowSampleTime(AudioObjectID dev) {
  Float64 st; UInt64 ht, seed;
  (*D)->GetZeroTimeStamp(D, dev, 1, &st, &ht, &seed);
  UInt64 now = mach_absolute_time();
  return (int64_t)st + (int64_t)((Float64)(now - ht) / gTicksPerFrame);
}

static void *FeedThread(void *arg) {
  (void)arg;
  const UInt32 n = 512;
  float buf[512];
  int64_t next = NowSampleTime(gFeed) + 1024; /* output runs ahead of now */
  while (!atomic_load(&gStop)) {
    int64_t now = NowSampleTime(gFeed);
    while (next < now + 1024 + n) {
      for (UInt32 i = 0; i < n; ++i) buf[i] = ValueAt(next + i);
      DoIO(gFeed, gFeedStream, kAudioServerPlugInIOOperationWriteMix, next, buf, n);
      next += n;
    }
    usleep(2000);
  }
  return NULL;
}

static void *MicThread(void *arg) {
  (void)arg;
  const UInt32 n = 512;
  float buf[512];
  int64_t start = NowSampleTime(gMic);
  int64_t next = start - 1024 - n; /* input lags behind now */
  while (!atomic_load(&gStop)) {
    int64_t now = NowSampleTime(gMic);
    while (next + n + 1024 <= now) {
      DoIO(gMic, gMicStream, kAudioServerPlugInIOOperationReadInput, next, buf, n);
      for (UInt32 i = 0; i < n; ++i) {
        int64_t t = next + i;
        if (buf[i] == ValueAt(t)) atomic_fetch_add(&gMatched, 1);
        else if (buf[i] == 0.0f) { if (t > start + 4800) atomic_fetch_add(&gSilentAfterWarmup, 1); }
        else atomic_fetch_add(&gMismatched, 1);
      }
      next += n;
    }
    usleep(2000);
  }
  return NULL;
}

/* ---------- main ---------- */

int main(int argc, char **argv) {
  if (argc != 2) {
    fprintf(stderr, "usage: %s <driver executable>\n", argv[0]);
    return 2;
  }
  void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (lib == NULL) {
    fprintf(stderr, "dlopen failed: %s\n", dlerror());
    return 1;
  }
  typedef void *(*Factory)(CFAllocatorRef, CFUUIDRef);
  Factory create = (Factory)dlsym(lib, "SunshineMicrophone_Create");
  if (create == NULL) {
    fprintf(stderr, "factory SunshineMicrophone_Create not exported\n");
    return 1;
  }

  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  gTicksPerFrame = ((Float64)tb.denom / tb.numer) * 1e9 / 48000.0;

  SECTION("factory and interface");
  CFUUIDRef bogus = CFUUIDCreateFromString(NULL, CFSTR("00000000-1111-2222-3333-444444444444"));
  CHECK(create(NULL, bogus) == NULL, "factory accepted a wrong type UUID");
  CFRelease(bogus);
  void *obj = create(NULL, kAudioServerPlugInTypeUUID);
  CHECK(obj != NULL, "factory returned NULL");
  if (obj == NULL) return 1;
  AudioServerPlugInDriverInterface **iface = obj;
  void *ifaceOut = NULL;
  HRESULT hr = (*iface)->QueryInterface(obj, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), &ifaceOut);
  CHECK(hr == S_OK && ifaceOut == obj, "QueryInterface driver interface hr %d", (int)hr);
  D = ifaceOut;
  CHECK((*D)->Initialize(D, &gHost) == 0, "Initialize failed");

  SECTION("plug-in object");
  CHECK(GetU32(kAudioObjectPlugInObject, kAudioObjectPropertyClass, kAudioObjectPropertyScopeGlobal) == kAudioPlugInClassID, "plug-in class");
  AudioObjectID ids[8];
  UInt32 n = GetIDs(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, ids, 8);
  CHECK(n == 2, "device count %u", n);
  gMic = TranslateUID("SunshineMicrophone_UID");
  gFeed = TranslateUID("SunshineMicrophoneFeed_UID");
  CHECK(gMic != kAudioObjectUnknown && gFeed != kAudioObjectUnknown && gMic != gFeed, "UID translation mic %u feed %u", gMic, gFeed);
  CHECK(TranslateUID("nope") == kAudioObjectUnknown, "unknown UID should map to kAudioObjectUnknown");
  CHECK(n == 2 && ((ids[0] == gMic && ids[1] == gFeed) || (ids[0] == gFeed && ids[1] == gMic)), "device list contents");
  {
    UInt32 sz = 0;
    AudioObjectID one;
    OSStatus err = GetProp(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, 0, NULL, sizeof(one), &sz, &one);
    CHECK(err == 0 && sz == sizeof(one), "short array buffer should return one item");
  }

  SECTION("device properties");
  CHECK(GetU32(gMic, kAudioObjectPropertyClass, kAudioObjectPropertyScopeGlobal) == kAudioDeviceClassID, "mic class");
  CHECK(GetU32(gFeed, kAudioObjectPropertyClass, kAudioObjectPropertyScopeGlobal) == kAudioDeviceClassID, "feed class");
  CHECK(StrEq(gMic, kAudioObjectPropertyName, "Sunshine Microphone"), "mic name");
  CHECK(StrEq(gMic, kAudioObjectPropertyManufacturer, "Sunshine"), "mic manufacturer");
  CHECK(StrEq(gMic, kAudioDevicePropertyDeviceUID, "SunshineMicrophone_UID"), "mic UID");
  CHECK(StrEq(gMic, kAudioDevicePropertyModelUID, "SunshineMicrophone_ModelUID"), "mic model UID");
  CHECK(StrEq(gFeed, kAudioObjectPropertyName, "Sunshine Microphone Feed"), "feed name");
  CHECK(StrEq(gFeed, kAudioDevicePropertyDeviceUID, "SunshineMicrophoneFeed_UID"), "feed UID");
  CHECK(GetU32(gMic, kAudioDevicePropertyIsHidden, kAudioObjectPropertyScopeGlobal) == 0, "mic must be visible");
  CHECK(GetU32(gFeed, kAudioDevicePropertyIsHidden, kAudioObjectPropertyScopeGlobal) == 1, "feed must be hidden");
  CHECK(GetU32(gMic, kAudioDevicePropertyDeviceCanBeDefaultDevice, kAudioObjectPropertyScopeInput) == 1, "mic can be default");
  CHECK(GetU32(gMic, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kAudioObjectPropertyScopeInput) == 1, "mic can be default system");
  CHECK(GetU32(gFeed, kAudioDevicePropertyDeviceCanBeDefaultDevice, kAudioObjectPropertyScopeOutput) == 0, "feed can't be default");
  CHECK(GetU32(gFeed, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kAudioObjectPropertyScopeOutput) == 0, "feed can't be default system");
  CHECK(GetU32(gMic, kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal) == kAudioDeviceTransportTypeVirtual, "transport");
  CHECK(GetU32(gMic, kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal) == 1, "alive");
  UInt32 domMic = GetU32(gMic, kAudioDevicePropertyClockDomain, kAudioObjectPropertyScopeGlobal);
  UInt32 domFeed = GetU32(gFeed, kAudioDevicePropertyClockDomain, kAudioObjectPropertyScopeGlobal);
  CHECK(domMic != 0 && domMic == domFeed, "shared clock domain %u/%u", domMic, domFeed);
  UInt32 period = GetU32(gMic, kAudioDevicePropertyZeroTimeStampPeriod, kAudioObjectPropertyScopeGlobal);
  CHECK(period == kPeriod && GetU32(gFeed, kAudioDevicePropertyZeroTimeStampPeriod, kAudioObjectPropertyScopeGlobal) == period, "zts period");
  UInt32 lat = GetU32(gMic, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput);
  UInt32 safety = GetU32(gMic, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput);
  CHECK(lat + safety > 0 && lat + safety <= 480, "latency %u + safety %u frames should be a few ms", lat, safety);
  printf("   latency %u, safety offset %u frames, zts period %u\n", lat, safety, period);
  {
    Float64 sr = 0; UInt32 sz = 0;
    CHECK(GetProp(gMic, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, 0, NULL, sizeof(sr), &sz, &sr) == 0 && sr == 48000.0, "mic rate %f", sr);
    AudioValueRange r[4]; sz = 0;
    CHECK(GetProp(gFeed, kAudioDevicePropertyAvailableNominalSampleRates, kAudioObjectPropertyScopeGlobal, 0, NULL, sizeof(r), &sz, r) == 0 && sz == sizeof(AudioValueRange) && r[0].mMinimum == 48000.0 && r[0].mMaximum == 48000.0, "feed available rates");
    UInt8 tiny = 0;
    CHECK(GetProp(gMic, kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, 0, NULL, 1, &sz, &tiny) == kAudioHardwareBadPropertySizeError, "short scalar buffer must fail");
  }

  SECTION("streams and formats");
  CHECK(GetIDs(gMic, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput, ids, 8) == 1, "mic input streams");
  gMicStream = ids[0];
  CHECK(GetIDs(gMic, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, ids, 8) == 0, "mic must have no output streams");
  CHECK(GetIDs(gFeed, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, ids, 8) == 1, "feed output streams");
  gFeedStream = ids[0];
  CHECK(GetIDs(gFeed, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput, ids, 8) == 0, "feed must have no input streams");
  CHECK(GetU32(gMicStream, kAudioStreamPropertyDirection, kAudioObjectPropertyScopeGlobal) == 1, "mic stream is input");
  CHECK(GetU32(gFeedStream, kAudioStreamPropertyDirection, kAudioObjectPropertyScopeGlobal) == 0, "feed stream is output");
  CHECK(GetU32(gMicStream, kAudioObjectPropertyOwner, kAudioObjectPropertyScopeGlobal) == gMic, "mic stream owner");
  CHECK(GetU32(gFeedStream, kAudioObjectPropertyOwner, kAudioObjectPropertyScopeGlobal) == gFeed, "feed stream owner");
  AudioObjectID streams[2] = {gMicStream, gFeedStream};
  AudioObjectPropertySelector fmtSels[2] = {kAudioStreamPropertyVirtualFormat, kAudioStreamPropertyPhysicalFormat};
  for (int s = 0; s < 2; ++s) {
    for (int f = 0; f < 2; ++f) {
      AudioStreamBasicDescription d; UInt32 sz = 0;
      OSStatus err = GetProp(streams[s], fmtSels[f], kAudioObjectPropertyScopeGlobal, 0, NULL, sizeof(d), &sz, &d);
      CHECK(err == 0 && d.mSampleRate == 48000.0 && d.mFormatID == kAudioFormatLinearPCM &&
            (d.mFormatFlags & kAudioFormatFlagIsFloat) && (d.mFormatFlags & kAudioFormatFlagIsPacked) &&
            !(d.mFormatFlags & kAudioFormatFlagIsNonInterleaved) &&
            d.mChannelsPerFrame == 1 && d.mBitsPerChannel == 32 && d.mBytesPerFrame == 4 && d.mFramesPerPacket == 1,
            "stream %u format", streams[s]);
    }
    AudioStreamRangedDescription r[4]; UInt32 sz = 0;
    CHECK(GetProp(streams[s], kAudioStreamPropertyAvailableVirtualFormats, kAudioObjectPropertyScopeGlobal, 0, NULL, sizeof(r), &sz, r) == 0 && sz == sizeof(r[0]) && r[0].mFormat.mChannelsPerFrame == 1, "available formats");
  }

  SECTION("error paths");
  {
    AudioObjectPropertyAddress a = {kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CHECK(!(*D)->HasProperty(D, 999, 0, &a), "unknown object has no properties");
    AudioObjectPropertyAddress bad = {'zzzz', kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CHECK(!(*D)->HasProperty(D, gMic, 0, &bad), "unknown selector");
    CHECK((*D)->HasProperty(D, gMic, 0, &a), "mic has name");
    AudioObjectPropertyAddress tr = {kAudioPlugInPropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CHECK((*D)->HasProperty(D, kAudioObjectPlugInObject, 0, &tr), "plug-in has TranslateUIDToDevice");
    Boolean settable = true;
    AudioObjectPropertyAddress sr = {kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CHECK((*D)->IsPropertySettable(D, gMic, 0, &sr, &settable) == 0 && !settable, "sample rate not settable");
    Float64 rate = 44100.0;
    CHECK((*D)->SetPropertyData(D, gMic, 0, &sr, 0, NULL, sizeof(rate), &rate) != 0, "setting 44.1k must fail");
    rate = 48000.0;
    CHECK((*D)->SetPropertyData(D, gMic, 0, &sr, 0, NULL, sizeof(rate), &rate) == 0, "setting 48k is a no-op success");
    CHECK((*D)->StopIO(D, gMic, 1) != 0, "StopIO without StartIO must fail");
    CHECK((*D)->StartIO(D, 999, 1) != 0, "StartIO on unknown device must fail");
    Boolean will = true, inPlace = false;
    (*D)->WillDoIOOperation(D, gMic, 1, kAudioServerPlugInIOOperationWriteMix, &will, &inPlace);
    CHECK(!will, "mic must not do WriteMix");
    (*D)->WillDoIOOperation(D, gMic, 1, kAudioServerPlugInIOOperationReadInput, &will, &inPlace);
    CHECK(will && inPlace, "mic does ReadInput in place");
    (*D)->WillDoIOOperation(D, gFeed, 1, kAudioServerPlugInIOOperationReadInput, &will, &inPlace);
    CHECK(!will, "feed must not do ReadInput");
    (*D)->WillDoIOOperation(D, gFeed, 1, kAudioServerPlugInIOOperationWriteMix, &will, &inPlace);
    CHECK(will && inPlace, "feed does WriteMix in place");
    float b[8];
    CHECK(DoIO(gMic, gFeedStream, kAudioServerPlugInIOOperationReadInput, 0, b, 8) != 0, "stream/device mismatch must fail");
  }

  SECTION("running state is per device");
  ClearChanges();
  CHECK(IsRunning(gMic) == 0 && IsRunning(gFeed) == 0, "nothing running at start");
  CHECK(IsRunningSomewhere(gMic) == 0 && IsRunningSomewhere(gFeed) == 0, "nothing running somewhere at start");
  CHECK((*D)->StartIO(D, gFeed, 1) == 0, "StartIO feed");
  CHECK(IsRunningSomewhere(gFeed) == 1, "feed running somewhere");
  CHECK(IsRunningSomewhere(gMic) == 0, "feed IO must not make the mic look running");
  CHECK(WaitForChange(gFeed, kIsRunningSomewhere), "no IsRunningSomewhere notification for feed start");
  CHECK((*D)->StartIO(D, gMic, 1) == 0, "StartIO mic");
  CHECK(WaitForChange(gMic, kIsRunningSomewhere), "no IsRunningSomewhere notification for mic start");
  CHECK((*D)->StartIO(D, gMic, 2) == 0, "StartIO mic client 2");
  CHECK(IsRunning(gMic) == 1 && IsRunningSomewhere(gMic) == 1, "mic running");
  CHECK((*D)->StopIO(D, gMic, 2) == 0, "StopIO mic client 2");
  CHECK(IsRunningSomewhere(gMic) == 1, "mic still running with one client left");

  SECTION("clock");
  {
    Float64 st1, st2; UInt64 ht1, ht2, seed1, seed2;
    UInt64 before = mach_absolute_time();
    CHECK((*D)->GetZeroTimeStamp(D, gMic, 1, &st1, &ht1, &seed1) == 0, "GetZeroTimeStamp mic");
    CHECK((*D)->GetZeroTimeStamp(D, gFeed, 1, &st2, &ht2, &seed2) == 0, "GetZeroTimeStamp feed");
    CHECK(st1 == st2 && ht1 == ht2 && seed1 == seed2, "both devices share the clock");
    CHECK(ht1 <= before, "zero time stamp host time is not in the future");
    CHECK(fmod(st1, kPeriod) == 0.0, "sample time is a multiple of the period");
    CHECK(seed1 != 0, "seed");
    usleep((useconds_t)(kPeriod / 48000.0 * 1e6) + 60000);
    CHECK((*D)->GetZeroTimeStamp(D, gMic, 1, &st2, &ht2, &seed2) == 0, "GetZeroTimeStamp again");
    double dHostFrames = (double)(ht2 - ht1) / gTicksPerFrame;
    CHECK(st2 - st1 == kPeriod, "advanced by one period: %f", st2 - st1);
    CHECK(fabs(dHostFrames - (st2 - st1)) < 1.0, "host time delta matches sample delta (%f vs %f)", dHostFrames, st2 - st1);
    printf("   ts %0.f -> %0.f, host delta %.3f frames\n", st1, st2, dHostFrames);
  }

  SECTION("loopback");
  {
    float src[4096], dst[4096];
    int64_t T = 100000;
    Pattern(src, 512, T);
    CHECK(WriteFeed(T, src, 512) == 0, "write feed");
    CHECK(ReadMic(T, dst, 512) == 0, "read mic");
    CHECK(SameAs(src, dst, 512), "mic at T must return what the feed wrote at T");
    CHECK(ReadMic(T + 256, dst, 512) == 0, "overlapping read");
    CHECK(SameAs(src + 256, dst, 256) && AllZero(dst + 256, 256), "partial overlap: data then silence");
    CHECK(ReadMic(T + 5000, dst, 512) == 0 && AllZero(dst, 512), "never-written region reads silence");
    CHECK(ReadMic(T + kRingFrames, dst, 512) == 0 && AllZero(dst, 512), "same ring slots one lap later read silence (no stale audio)");
    int64_t W = (int64_t)kRingFrames * 5 - 300; /* straddles the ring wrap */
    Pattern(src, 1024, W);
    CHECK(WriteFeed(W, src, 1024) == 0, "write across wrap");
    CHECK(ReadMic(W, dst, 1024) == 0 && SameAs(src, dst, 1024), "read across ring wrap");
    /* Odd buffer sizes and fractional sample times as the HAL may pass. */
    Pattern(src, 333, 777777);
    CHECK(WriteFeed(777777, src, 333) == 0, "odd-size write");
    CHECK(ReadMic(777777, dst, 100) == 0 && SameAs(src, dst, 100), "odd-size read 1");
    CHECK(ReadMic(777877, dst, 233) == 0 && SameAs(src + 100, dst, 233), "odd-size read 2");
  }

  SECTION("feed stop -> silence");
  {
    float src[512], dst[512];
    int64_t T = 200000;
    Pattern(src, 512, T);
    WriteFeed(T, src, 512);
    CHECK((*D)->StopIO(D, gFeed, 1) == 0, "StopIO feed");
    CHECK(WaitForChange(gFeed, kIsRunningSomewhere), "no notification for feed stop");
    CHECK(IsRunningSomewhere(gFeed) == 0 && IsRunningSomewhere(gMic) == 1, "feed stopped, mic still running");
    CHECK(ReadMic(T, dst, 512) == 0 && AllZero(dst, 512), "data written before the feed stopped must not be heard");
    CHECK((*D)->StartIO(D, gFeed, 1) == 0, "restart feed");
    CHECK(ReadMic(T, dst, 512) == 0 && AllZero(dst, 512), "still silent after feed restart");
    Pattern(src, 512, T + 1000);
    WriteFeed(T + 1000, src, 512);
    CHECK(ReadMic(T + 1000, dst, 512) == 0 && SameAs(src, dst, 512), "loopback works again after restart");
  }

  SECTION("mic stopped -> feed writes discarded");
  {
    float src[512], dst[512];
    int64_t T = 300000;
    CHECK((*D)->StopIO(D, gMic, 1) == 0, "StopIO mic");
    CHECK(WaitForChange(gMic, kIsRunningSomewhere), "no notification for mic stop");
    CHECK(IsRunningSomewhere(gMic) == 0 && IsRunningSomewhere(gFeed) == 1, "mic stopped, feed still running");
    Pattern(src, 512, T);
    CHECK(WriteFeed(T, src, 512) == 0, "write while mic stopped");
    CHECK((*D)->StartIO(D, gMic, 1) == 0, "restart mic");
    CHECK(ReadMic(T, dst, 512) == 0 && AllZero(dst, 512), "writes made while the mic was stopped are discarded");
  }

  SECTION("full clock restart clears the ring");
  {
    float src[512], dst[512];
    Float64 st; UInt64 ht1, ht2, seed;
    (*D)->GetZeroTimeStamp(D, gMic, 1, &st, &ht1, &seed);
    int64_t T = 1000;
    Pattern(src, 512, T);
    WriteFeed(T, src, 512);
    CHECK((*D)->StopIO(D, gMic, 1) == 0 && (*D)->StopIO(D, gFeed, 1) == 0, "stop both");
    CHECK(IsRunningSomewhere(gMic) == 0 && IsRunningSomewhere(gFeed) == 0, "both stopped");
    usleep(5000);
    CHECK((*D)->StartIO(D, gMic, 1) == 0 && (*D)->StartIO(D, gFeed, 1) == 0, "start both");
    (*D)->GetZeroTimeStamp(D, gMic, 1, &st, &ht2, &seed);
    CHECK(ht2 > ht1 && st == 0.0, "clock re-anchored (st %f)", st);
    CHECK(ReadMic(T, dst, 512) == 0 && AllZero(dst, 512), "old session audio must not leak into the new one");
  }

  SECTION("real-time simulation (concurrent feed and mic threads, 1.5 s)");
  {
    atomic_store(&gStop, false);
    pthread_t a, b;
    pthread_create(&a, NULL, FeedThread, NULL);
    pthread_create(&b, NULL, MicThread, NULL);
    usleep(1500000);
    atomic_store(&gStop, true);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    long m = atomic_load(&gMatched), x = atomic_load(&gMismatched), s = atomic_load(&gSilentAfterWarmup);
    printf("   matched %ld frames, mismatched %ld, silent after warm-up %ld\n", m, x, s);
    CHECK(m > 48000, "too few frames looped back: %ld", m);
    CHECK(x == 0, "frames with wrong audio: %ld", x);
    CHECK(s == 0, "dropouts after warm-up: %ld", s);
  }

  SECTION("teardown");
  CHECK((*D)->StopIO(D, gMic, 1) == 0 && (*D)->StopIO(D, gFeed, 1) == 0, "final stop");
  CHECK(IsRunningSomewhere(gMic) == 0 && IsRunningSomewhere(gFeed) == 0, "nothing running at end");
  (*D)->Release(D);

  printf("%d checks, %d failures\n", gChecks, gFailures);
  printf(gFailures == 0 ? "PASS\n" : "FAIL\n");
  return gFailures == 0 ? 0 : 1;
}
