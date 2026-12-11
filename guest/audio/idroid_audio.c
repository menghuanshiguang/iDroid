// SPDX-License-Identifier: GPL-3.0-or-later

// The phone's speaker, as the iOS audio server sees it: a CoreAudio server plug-in (the
// public AudioServerPlugIn interface) that audiomxd's HAL loads from
// /Library/Audio/Plug-Ins/HAL beside the firmware's own drivers. On a phone the built-in
// devices come from BuiltinAudioPlugin, over the kernel's IOAudio2 family; here there is no
// such hardware, and this driver stands for it: one output device, 48 kHz stereo, 16-bit.
//
// What the HAL mixes for the device is written, as it comes, to /dev/idroid-audio, which
// ikernel has in devfs and passes on to the host (kernel/hostlink.h): first what the
// samples are, then one write per IO cycle. The clock is the host's time; nothing paces
// the device but that.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <os/log.h>
#include <pthread.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

enum { kObjPlugIn = kAudioObjectPlugInObject, kObjDevice = 2, kObjStream = 3, kObjControl = 4 };

#define kDeviceUID CFSTR("Speaker")
#define kSampleRate 48000.0
#define kChannels 2
#define kBytesPerFrame (kChannels * 2)
// The device's clock: a time stamp every kPeriodFrames, counted from when IO started.
#define kPeriodFrames 4800

static os_log_t gLog;
static FILE* gProbe;  // /tmp/idroid-audio-probe.log: what the audio server asks of us
static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static UInt32 gRefCount;
static UInt32 gIOClients;          // guarded by gLock
static UInt64 gAnchorHostTime;     // guarded by gLock: host time of sample 0
static UInt64 gPeriods;            // guarded by gLock: time stamps given so far
static Float64 gHostTicksPerFrame;
static int gSpeaker = -1;          // /dev/idroid-audio
static int gVolumeDev = -1;        // /dev/idroid-volume: the speaker's volume, both ways
static Float32 gVolume = 0.5f;     // 0..1, as iOS has it; the host's Android plays at it
static pthread_mutex_t gVolumeLock = PTHREAD_MUTEX_INITIALIZER;

static const AudioStreamBasicDescription kFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = kBytesPerFrame,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = kBytesPerFrame,
    .mChannelsPerFrame = kChannels,
    .mBitsPerChannel = 16,
};

static const char* fourcc(UInt32 v, char out[5]);

// One line per distinct query: what the HAL (audiomxd) looks for decides how volume must be
// exposed (a control object, or the device's own scalar).
static void probe(const char* what, AudioObjectID object, const AudioObjectPropertyAddress* a, unsigned size) {
  if (!gProbe) return;
  static struct { AudioObjectID object; UInt32 selector, scope, element; } seen[256];
  static int n;
  for (int i = 0; i < n; ++i)
    if (seen[i].object == object && seen[i].selector == a->mSelector && seen[i].scope == a->mScope &&
        seen[i].element == a->mElement)
      return;
  if (n < 256) {
    seen[n].object = object;
    seen[n].selector = a->mSelector;
    seen[n].scope = a->mScope;
    seen[n].element = a->mElement;
    ++n;
  }
  char sel[5], scope[5];
  fprintf(gProbe, "%s obj=%u '%s' scope='%s' elem=%u size=%u\n", what, object, fourcc(a->mSelector, sel),
          fourcc(a->mScope, scope), a->mElement, size);
  fflush(gProbe);
}

static const char* fourcc(UInt32 v, char out[5]) {
  for (int i = 0; i < 4; ++i) {
    char c = (char)(v >> (24 - 8 * i));
    out[i] = (c >= 32 && c < 127) ? c : '.';
  }
  out[4] = 0;
  return out;
}

// ---- the speaker's volume ----

#define kVolumeMagic 0x4C564449  // 'IDVL'

#ifndef kAudioVolumeControlClassID
#define kAudioVolumeControlClassID 'volm'
#endif
#ifndef kAudioLevelControlPropertyScalarValue
#define kAudioLevelControlPropertyScalarValue 'lvl '
#endif
#ifndef kAudioLevelControlPropertyDecibelValue
#define kAudioLevelControlPropertyDecibelValue 'dbvl'
#endif
#ifndef kAudioLevelControlPropertyDecibelRange
#define kAudioLevelControlPropertyDecibelRange 'dbdr'
#endif
#ifndef kAudioLevelControlPropertyConvertScalarToDecibels
#define kAudioLevelControlPropertyConvertScalarToDecibels 's2db'
#endif
#ifndef kAudioLevelControlPropertyConvertDecibelsToScalar
#define kAudioLevelControlPropertyConvertDecibelsToScalar 'db2s'
#endif
#ifndef kAudioControlPropertyScope
#define kAudioControlPropertyScope 'scp '
#endif
#ifndef kAudioControlPropertyElement
#define kAudioControlPropertyElement 'elmt'
#endif

// The iOS SDK's AudioHardware may not name these (they are macOS's spellings).
#ifndef kAudioObjectPropertyVolumeScalar
#define kAudioObjectPropertyVolumeScalar 'volm'
#endif
#ifndef kAudioObjectPropertyElementMain
#define kAudioObjectPropertyElementMain 0
#endif

static Float32 volume_to_db(Float32 v) {
  if (!(v > 0)) return -96.0f;
  if (v > 1) v = 1;
  double db = 20.0 * log10((double)v);
  return db < -96.0 ? -96.0f : (Float32)db;
}

static void volume_changed(void) {
  if (!gHost) return;
  // The device and the stream, and per channel as well: a listener is told the addresses it
  // asked about, not the property as a whole.
  AudioObjectPropertyAddress a[6] = {
      {kAudioObjectPropertyVolumeScalar, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
      {kAudioObjectPropertyVolumeScalar, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain},
      {kAudioObjectPropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 1},
      {kAudioObjectPropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 2},
  };
  gHost->PropertiesChanged(gHost, kObjDevice, 4, a);
  gHost->PropertiesChanged(gHost, kObjStream, 4, a);
  // The control the HAL looks for: its own level properties.
  AudioObjectPropertyAddress c[3] = {
      {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
      {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
      {kAudioControlPropertyScope, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
  };
  gHost->PropertiesChanged(gHost, kObjControl, 3, c);
}

// A record to the host: Android's media volume follows (it is the only gain: this driver
// lets the samples through as the mix makes them).
static void volume_report(void) {
  if (gVolumeDev < 0) return;
  Float32 v;
  pthread_mutex_lock(&gVolumeLock);
  v = gVolume;
  pthread_mutex_unlock(&gVolumeLock);
  uint8_t r[8];
  uint32_t magic = kVolumeMagic;
  memcpy(r, &magic, sizeof magic);
  memcpy(r + 4, &v, sizeof v);
  write(gVolumeDev, r, sizeof r);  // SIGPIPE is ignored here: a host that went gets EPIPE
}

// The host's records: a volume the app set (Android's, on its way in).
static void* volume_reader(void* arg) {
  uint8_t r[8];
  struct pollfd p = {gVolumeDev, POLLIN, 0};
  while (true) {
    int ready = poll(&p, 1, -1);
    if (ready < 0) {
      if (errno == EINTR) continue;  // a signal (a thread dump's) is not the link's end
      break;
    }
    ssize_t n = read(gVolumeDev, r, sizeof r);
    if (n == 0) break;
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN) continue;
      break;
    }
    if (n != (ssize_t)sizeof r) continue;
    uint32_t magic;
    memcpy(&magic, r, sizeof magic);
    if (magic != kVolumeMagic) continue;
    Float32 v;
    memcpy(&v, r + 4, sizeof v);
    if (!(v >= 0)) v = 0;
    if (v > 1) v = 1;
    bool changed = false;
    pthread_mutex_lock(&gVolumeLock);
    if (v != gVolume) {
      gVolume = v;
      changed = true;
    }
    pthread_mutex_unlock(&gVolumeLock);
    if (changed) volume_changed();
  }
  return NULL;
}

// ---- properties ----

// One value of a fixed size.
#define PUT(type, value)                                                \
  do {                                                                  \
    *outSize = sizeof(type);                                            \
    if (out) {                                                          \
      if (inSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
      *(type*)out = (value);                                            \
    }                                                                   \
    return kAudioHardwareNoError;                                       \
  } while (0)

// An array: all of it is the size; as many items as fit are given.
static OSStatus put_array(const void* items, UInt32 count, UInt32 item_size, UInt32 inSize, UInt32* outSize, void* out) {
  if (!out) {
    *outSize = count * item_size;
    return kAudioHardwareNoError;
  }
  UInt32 n = inSize / item_size;
  if (n > count) n = count;
  memcpy(out, items, (size_t)n * item_size);
  *outSize = n * item_size;
  return kAudioHardwareNoError;
}

// The value of a property, or with out == NULL its size; kAudioHardwareUnknownPropertyError
// for what the object does not have.
static OSStatus property(AudioObjectID object, const AudioObjectPropertyAddress* a, UInt32 qualifierSize,
                         const void* qualifier, UInt32 inSize, UInt32* outSize, void* out) {
  probe("get", object, a, inSize);
  const bool output_side = a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput;
  static const AudioObjectID kDevice[1] = {kObjDevice}, kStream[1] = {kObjStream};
  switch (object) {
    case kObjPlugIn:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("iDroid"));
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: return put_array(kDevice, 1, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioPlugInPropertyBoxList: return put_array(kDevice, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioPlugInPropertyTranslateUIDToBox: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioPlugInPropertyTranslateUIDToDevice: {
          bool ours = qualifierSize == sizeof(CFStringRef) && qualifier && *(CFStringRef*)qualifier &&
                      CFEqual(*(CFStringRef*)qualifier, kDeviceUID);
          PUT(AudioObjectID, ours ? kObjDevice : kAudioObjectUnknown);
        }
        case kAudioPlugInPropertyResourceBundle: PUT(CFStringRef, CFSTR(""));
      }
      break;
    case kObjDevice:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjPlugIn);
        case kAudioObjectPropertyName: PUT(CFStringRef, CFSTR("Speaker"));
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("iDroid"));
        case kAudioDevicePropertyDeviceUID: PUT(CFStringRef, kDeviceUID);
        case kAudioDevicePropertyModelUID: PUT(CFStringRef, CFSTR("iDroidAudio"));
        case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices: return put_array(kDevice, 1, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioObjectPropertyControlList: {
          static const AudioObjectID kControls[1] = {kObjControl};
          return put_array(kControls, 1, sizeof(AudioObjectID), inSize, outSize, out);
        }
        case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: {
          pthread_mutex_lock(&gLock);
          UInt32 running = gIOClients > 0;
          pthread_mutex_unlock(&gLock);
          PUT(UInt32, running);
        }
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: PUT(UInt32, output_side);
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset: PUT(UInt32, 0);
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams: return put_array(kStream, output_side, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioObjectPropertyVolumeScalar: {
          Float32 v;
          pthread_mutex_lock(&gVolumeLock);
          v = gVolume;
          pthread_mutex_unlock(&gVolumeLock);
          PUT(Float32, v);
        }
        case kAudioDevicePropertyNominalSampleRate: PUT(Float64, kSampleRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
          static const AudioValueRange kRates[1] = {{kSampleRate, kSampleRate}};
          return put_array(kRates, 1, sizeof(AudioValueRange), inSize, outSize, out);
        }
        case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, kPeriodFrames);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
          static const UInt32 kLeftRight[2] = {1, 2};
          *outSize = sizeof kLeftRight;
          if (out) {
            if (inSize < sizeof kLeftRight) return kAudioHardwareBadPropertySizeError;
            memcpy(out, kLeftRight, sizeof kLeftRight);
          }
          return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
          const UInt32 size = offsetof(AudioChannelLayout, mChannelDescriptions) + kChannels * sizeof(AudioChannelDescription);
          *outSize = size;
          if (out) {
            if (inSize < size) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout* layout = out;
            memset(layout, 0, size);
            layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            layout->mNumberChannelDescriptions = kChannels;
            layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
          }
          return kAudioHardwareNoError;
        }
      }
      break;
    case kObjControl:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: return put_array(kStream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: {
          Float32 v;
          pthread_mutex_lock(&gVolumeLock);
          v = gVolume;
          pthread_mutex_unlock(&gVolumeLock);
          PUT(Float32, v);
        }
        case kAudioLevelControlPropertyDecibelValue: {
          Float32 v;
          pthread_mutex_lock(&gVolumeLock);
          v = gVolume;
          pthread_mutex_unlock(&gVolumeLock);
          PUT(Float32, volume_to_db(v));
        }
        case kAudioLevelControlPropertyDecibelRange: {
          static const AudioValueRange kRange = {-96.0, 0.0};
          *outSize = sizeof kRange;
          if (out) {
            if (inSize < sizeof kRange) return kAudioHardwareBadPropertySizeError;
            memcpy(out, &kRange, sizeof kRange);
          }
          return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels: {
          if (qualifierSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
          Float32 v = *(const Float32*)qualifier;
          PUT(Float32, volume_to_db(v));
        }
        case kAudioLevelControlPropertyConvertDecibelsToScalar: {
          if (qualifierSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
          Float32 db = *(const Float32*)qualifier;
          Float32 v = db <= -96.0f ? 0.0f : (Float32)pow(10.0, db / 20.0);
          PUT(Float32, v > 1.0f ? 1.0f : v);
        }
        default: break;
      }
      break;
    case kObjStream:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: return put_array(kStream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioStreamPropertyIsActive: PUT(UInt32, 1);
        case kAudioStreamPropertyDirection: PUT(UInt32, 0);  // output
        case kAudioStreamPropertyTerminalType: PUT(UInt32, kAudioStreamTerminalTypeSpeaker);
        case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
        case kAudioObjectPropertyVolumeScalar: {
          Float32 v;
          pthread_mutex_lock(&gVolumeLock);
          v = gVolume;
          pthread_mutex_unlock(&gVolumeLock);
          PUT(Float32, v);
        }
        case kAudioStreamPropertyLatency: PUT(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: PUT(AudioStreamBasicDescription, kFormat);
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
          static const AudioStreamRangedDescription kFormats[1] = {{kFormat, {kSampleRate, kSampleRate}}};
          return put_array(kFormats, 1, sizeof(AudioStreamRangedDescription), inSize, outSize, out);
        }
      }
      break;
    default:
      return kAudioHardwareBadObjectError;
  }
  return kAudioHardwareUnknownPropertyError;
}

static bool settable(AudioObjectID object, AudioObjectPropertySelector selector) {
  if (object == kObjDevice)
    return selector == kAudioDevicePropertyNominalSampleRate || selector == kAudioObjectPropertyVolumeScalar;
  if (object == kObjControl)
    return selector == kAudioLevelControlPropertyScalarValue || selector == kAudioLevelControlPropertyDecibelValue;
  if (object == kObjStream)
    return selector == kAudioStreamPropertyIsActive || selector == kAudioStreamPropertyVirtualFormat ||
           selector == kAudioStreamPropertyPhysicalFormat || selector == kAudioObjectPropertyVolumeScalar;
  return false;
}

// What the server asks for and the device does not have, once each: how to learn what the
// layers above (Virtual Audio) expect of a built-in device.
static void note_unknown(AudioObjectID object, const AudioObjectPropertyAddress* a) {
  static UInt32 seen[64][2];
  static int count;
  pthread_mutex_lock(&gLock);
  bool is_new = count < 64;
  for (int i = 0; i < count && is_new; ++i) is_new = !(seen[i][0] == object && seen[i][1] == a->mSelector);
  if (is_new) {
    seen[count][0] = object;
    seen[count++][1] = a->mSelector;
  }
  pthread_mutex_unlock(&gLock);
  char sel[5], scope[5];
  if (is_new)
    os_log_debug(gLog, "object %u has no property '%{public}s' (scope '%{public}s', element %u)", object,
           fourcc(a->mSelector, sel), fourcc(a->mScope, scope), a->mElement);
}

static Boolean HasProperty(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                           const AudioObjectPropertyAddress* address) {
  UInt32 size = 0;
  bool has = property(object, address, 0, NULL, 0, &size, NULL) == kAudioHardwareNoError;
  if (!has) note_unknown(object, address);
  return has;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                   const AudioObjectPropertyAddress* address, Boolean* outIsSettable) {
  UInt32 size = 0;
  OSStatus err = property(object, address, 0, NULL, 0, &size, NULL);
  if (err == kAudioHardwareNoError) *outIsSettable = settable(object, address->mSelector);
  return err;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                    const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                                    const void* qualifier, UInt32* outDataSize) {
  return property(object, address, qualifierSize, qualifier, 0, outDataSize, NULL);
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize, const void* qualifier,
                                UInt32 inDataSize, UInt32* outDataSize, void* outData) {
  if (!outData) return kAudioHardwareIllegalOperationError;
  return property(object, address, qualifierSize, qualifier, inDataSize, outDataSize, outData);
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize, const void* qualifier,
                                UInt32 inDataSize, const void* inData) {
  probe("set", object, address, inDataSize);
  char sel[5];
  os_log_debug(gLog, "set '%{public}s' of object %u (%u bytes)", fourcc(address->mSelector, sel), object, inDataSize);
  if (!settable(object, address->mSelector)) return kAudioHardwareUnsupportedOperationError;
  switch (address->mSelector) {
    case kAudioLevelControlPropertyDecibelValue: {
      if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
      Float32 db = *(const Float32*)inData;
      Float32 v = db <= -96.0f ? 0.0f : (Float32)pow(10.0, db / 20.0);
      if (v > 1) v = 1;
      bool changed = false;
      pthread_mutex_lock(&gVolumeLock);
      if (v != gVolume) { gVolume = v; changed = true; }
      pthread_mutex_unlock(&gVolumeLock);
      if (changed) { volume_report(); volume_changed(); }
      return kAudioHardwareNoError;
    }
    case kAudioLevelControlPropertyScalarValue:
    case kAudioObjectPropertyVolumeScalar: {
      if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
      Float32 v = *(const Float32*)inData;
      if (!(v >= 0)) v = 0;
      if (v > 1) v = 1;
      bool changed = false;
      pthread_mutex_lock(&gVolumeLock);
      if (v != gVolume) {
        gVolume = v;
        changed = true;
      }
      pthread_mutex_unlock(&gVolumeLock);
      if (changed) {
        volume_report();   // the app's Android media volume follows
        volume_changed();  // and the guest's own listeners hear it
      }
      return kAudioHardwareNoError;
    }
    case kAudioDevicePropertyNominalSampleRate:
      if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
      return *(const Float64*)inData == kSampleRate ? kAudioHardwareNoError : kAudioHardwareIllegalOperationError;
    case kAudioStreamPropertyIsActive:
      return kAudioHardwareNoError;
    default: {  // the stream's format: there is one
      if (inDataSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
      const AudioStreamBasicDescription* f = inData;
      bool same = f->mSampleRate == kFormat.mSampleRate && f->mFormatID == kFormat.mFormatID &&
                  f->mFormatFlags == kFormat.mFormatFlags && f->mChannelsPerFrame == kFormat.mChannelsPerFrame &&
                  f->mBitsPerChannel == kFormat.mBitsPerChannel;
      if (!same)
        os_log(gLog, "format refused: %.0f Hz, flags %#x, %u channels, %u bits", f->mSampleRate, f->mFormatFlags,
               f->mChannelsPerFrame, f->mBitsPerChannel);
      return same ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
    }
  }
}

// ---- the driver ----

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface);
static ULONG AddRef(void* driver) {
  pthread_mutex_lock(&gLock);
  ULONG n = ++gRefCount;
  pthread_mutex_unlock(&gLock);
  return n;
}
static ULONG Release(void* driver) {
  pthread_mutex_lock(&gLock);
  ULONG n = gRefCount ? --gRefCount : 0;
  pthread_mutex_unlock(&gLock);
  return n;
}

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
  gHost = host;
  gProbe = fopen("/tmp/idroid-audio-probe.log", "a");
  if (gProbe) {
    fprintf(gProbe, "--- driver loaded, pid %d ---\n", (int)getpid());
    fflush(gProbe);
  }
  signal(SIGPIPE, SIG_IGN);
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  gHostTicksPerFrame = (1e9 / kSampleRate) * tb.denom / tb.numer;
  gSpeaker = open("/dev/idroid-audio", O_WRONLY | O_CLOEXEC);
  const UInt32 format[4] = {0x55414449 /* 'IDAU' */, (UInt32)kSampleRate, kChannels, 16};
  if (gSpeaker >= 0) write(gSpeaker, format, sizeof format);
  // The volume's records: a thread reads what the app sets, and every change here is
  // reported, the first one included (it is iOS's volume as the system starts).
  gVolumeDev = open("/dev/idroid-volume", O_RDWR | O_CLOEXEC);
  if (gVolumeDev >= 0) {
    pthread_t t;
    if (pthread_create(&t, NULL, volume_reader, NULL) == 0) pthread_detach(t);
    // Nothing is reported until the system sets the volume: a made-up default here would
    // set the phone's media volume to it (and unmute a phone the user muted).
  }
  os_log(gLog, "device '%{public}@', %.0f Hz, %d channels, 16-bit: %{public}s", kDeviceUID, kSampleRate, kChannels,
         gSpeaker >= 0 ? "ready" : "no /dev/idroid-audio, the sound goes nowhere");
  return kAudioHardwareNoError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef driver, CFDictionaryRef description,
                             const AudioServerPlugInClientInfo* client, AudioObjectID* outDevice) {
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef driver, AudioObjectID device) {
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                const AudioServerPlugInClientInfo* client) {
  return kAudioHardwareNoError;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                   const AudioServerPlugInClientInfo* client) {
  return kAudioHardwareNoError;
}
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                                 void* info) {
  return kAudioHardwareNoError;
}
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                               void* info) {
  return kAudioHardwareNoError;
}

static OSStatus StartIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  if (device != kObjDevice) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  if (gIOClients++ == 0) {
    gPeriods = 0;
    gAnchorHostTime = mach_absolute_time();
  }
  UInt32 n = gIOClients;
  pthread_mutex_unlock(&gLock);
  os_log(gLog, "IO started (client %u, %u running)", client, n);
  return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  if (device != kObjDevice) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  if (gIOClients) --gIOClients;
  UInt32 n = gIOClients;
  pthread_mutex_unlock(&gLock);
  os_log(gLog, "IO stopped (client %u, %u running)", client, n);
  return kAudioHardwareNoError;
}

// The clock: sample kPeriodFrames * n was at the anchor plus n periods of host time.
static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                 Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed) {
  if (device != kObjDevice) return kAudioHardwareBadObjectError;
  const Float64 ticks_per_period = gHostTicksPerFrame * kPeriodFrames;
  pthread_mutex_lock(&gLock);
  UInt64 now = mach_absolute_time();
  if (gAnchorHostTime + (UInt64)((gPeriods + 1) * ticks_per_period) <= now) ++gPeriods;
  *outSampleTime = (Float64)(gPeriods * kPeriodFrames);
  *outHostTime = gAnchorHostTime + (UInt64)(gPeriods * ticks_per_period);
  *outSeed = 1;
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                  UInt32 operation, Boolean* outWillDo, Boolean* outWillDoInPlace) {
  *outWillDo = operation == kAudioServerPlugInIOOperationWriteMix;
  *outWillDoInPlace = true;
  return kAudioHardwareNoError;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                 UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle) {
  return kAudioHardwareNoError;
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream,
                              UInt32 client, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle,
                              void* mainBuffer, void* secondaryBuffer) {
  if (operation != kAudioServerPlugInIOOperationWriteMix || stream != kObjStream) return kAudioHardwareNoError;
  // The mix, in the stream's format. A write that is not taken (nobody reads fast enough)
  // is a cycle lost: this thread does not wait.
  if (gSpeaker >= 0) write(gSpeaker, mainBuffer, (size_t)frames * kBytesPerFrame);
  return kAudioHardwareNoError;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 operation,
                               UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle) {
  return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation,
};
static AudioServerPlugInDriverInterface* gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriver = &gInterfacePtr;

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface) {
  CFUUIDRef wanted = CFUUIDCreateFromUUIDBytes(NULL, iid);
  bool ours = CFEqual(wanted, IUnknownUUID) || CFEqual(wanted, kAudioServerPlugInDriverInterfaceUUID);
  CFRelease(wanted);
  if (!ours) {
    *outInterface = NULL;
    return E_NOINTERFACE;
  }
  AddRef(driver);
  *outInterface = gDriver;
  return S_OK;
}

// The factory named in Info.plist (CFPlugInFactories).
void* IDroidAudio_Create(CFAllocatorRef allocator, CFUUIDRef requestedType) {
  if (!CFEqual(requestedType, kAudioServerPlugInTypeUUID)) return NULL;
  if (!gLog) gLog = os_log_create("dev.idroid.audio", "driver");
  return gDriver;
}
