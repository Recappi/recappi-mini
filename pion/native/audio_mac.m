#import <Cocoa/Cocoa.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <AVFoundation/AVFoundation.h>
#include <math.h>
#include <stdatomic.h>
#include "moonbit.h"

extern void rc_post_json(NSDictionary *event);

static dispatch_queue_t audioQueue;
static AudioObjectID tapID = kAudioObjectUnknown;
static AudioObjectID aggDeviceID = kAudioObjectUnknown;
static AudioDeviceIOProcID ioProcID = NULL;
static AVAudioEngine *micEngine = nil;
static dispatch_source_t meterTimer = nil;

static _Atomic int captureRunning = 0;
static _Atomic int capturePackets = 0;
static _Atomic int captureRate = 48000;
static _Atomic float latestRms = 0.0f;
static _Atomic float latestPeak = 0.0f;
static float bandBuf[16];
static NSString *activeBackend = @"Idle";

static void ensure_queue(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    audioQueue = dispatch_queue_create("com.recappi.pion.audio", DISPATCH_QUEUE_SERIAL);
  });
}

static void push_samples_f32(const float *samples, int frames, int channels, int stride) {
  if (!samples || frames <= 0) return;
  double sumSq = 0.0;
  float peak = 0.0f;
  int step = stride > 0 ? stride : (channels > 0 ? channels : 1);
  int count = frames;
  int bandSize = count / 16;
  if (bandSize < 1) bandSize = 1;

  for (int b = 0; b < 16; b++) {
    int start = (b * count) / 16;
    int end = ((b + 1) * count) / 16;
    if (end <= start) end = start + 1;
    if (end > count) end = count;
    double bSum = 0.0;
    for (int i = start; i < end; i++) {
      float v = samples[i * step];
      float av = fabsf(v);
      if (av > peak) peak = av;
      double sq = (double)v * (double)v;
      sumSq += sq;
      bSum += sq;
    }
    float bRms = sqrtf((float)(bSum / (double)(end - start)));
    float scaled = fminf(1.0f, bRms * 5.0f);
    bandBuf[b] = bandBuf[b] * 0.45f + scaled * 0.55f;
  }

  float rms = sqrtf((float)(sumSq / (double)count));
  float prevRms = atomic_load(&latestRms);
  float prevPeak = atomic_load(&latestPeak);
  atomic_store(&latestRms, fmaxf(rms, prevRms * 0.6f));
  atomic_store(&latestPeak, fmaxf(peak, prevPeak * 0.6f));
  atomic_fetch_add(&capturePackets, 1);
}

static BOOL start_coreaudio_tap(NSString **errOut) {
  if (@available(macOS 14.2, *)) {
    CATapDescription *desc = [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:@[]];
    desc.name = @"Recappi Pion POC Tap";
    desc.muteBehavior = CATapUnmuted;
    desc.privateTap = YES;

    AudioObjectID newTap = kAudioObjectUnknown;
    OSStatus st = AudioHardwareCreateProcessTap(desc, &newTap);
    if (st != noErr || newTap == kAudioObjectUnknown) {
      if (errOut) *errOut = [NSString stringWithFormat:@"CoreAudio Process Tap status %d", (int)st];
      return NO;
    }
    tapID = newTap;

    CFStringRef uidRef = NULL;
    UInt32 uidSize = sizeof(uidRef);
    AudioObjectPropertyAddress uidAddr = {
      kAudioTapPropertyUID,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain
    };
    st = AudioObjectGetPropertyData(tapID, &uidAddr, 0, NULL, &uidSize, &uidRef);
    if (st != noErr || !uidRef) {
      if (errOut) *errOut = [NSString stringWithFormat:@"Read tap UID status %d", (int)st];
      return NO;
    }
    NSString *tapUID = (__bridge_transfer NSString *)uidRef;

    AudioStreamBasicDescription fmt = {};
    UInt32 fmtSize = sizeof(fmt);
    AudioObjectPropertyAddress fmtAddr = {
      kAudioTapPropertyFormat,
      kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain
    };
    if (AudioObjectGetPropertyData(tapID, &fmtAddr, 0, NULL, &fmtSize, &fmt) == noErr && fmt.mSampleRate > 0) {
      atomic_store(&captureRate, (int)fmt.mSampleRate);
    }

    NSDictionary *aggDesc = @{
      @(kAudioAggregateDeviceNameKey): @"Recappi Pion Audio Tap",
      @(kAudioAggregateDeviceUIDKey): [NSString stringWithFormat:@"com.recappi.pion.tap.%@", NSUUID.UUID.UUIDString],
      @(kAudioAggregateDeviceIsPrivateKey): @YES,
      @(kAudioAggregateDeviceTapListKey): @[
        @{
          @(kAudioSubTapUIDKey): tapUID,
          @(kAudioSubTapDriftCompensationKey): @YES,
        }
      ],
    };
    AudioObjectID newAgg = kAudioObjectUnknown;
    st = AudioHardwareCreateAggregateDevice((__bridge CFDictionaryRef)aggDesc, &newAgg);
    if (st != noErr || newAgg == kAudioObjectUnknown) {
      if (errOut) *errOut = [NSString stringWithFormat:@"Create aggregate device status %d", (int)st];
      return NO;
    }
    aggDeviceID = newAgg;

    int channels = fmt.mChannelsPerFrame > 0 ? (int)fmt.mChannelsPerFrame : 2;
    st = AudioDeviceCreateIOProcIDWithBlock(&ioProcID, aggDeviceID, audioQueue,
        ^(const AudioTimeStamp *inNow, const AudioBufferList *inInputData, const AudioTimeStamp *inInputTime,
          AudioBufferList *outOutputData, const AudioTimeStamp *inOutputTime) {
          (void)inNow; (void)inInputTime; (void)outOutputData; (void)inOutputTime;
          if (!inInputData || inInputData->mNumberBuffers == 0) return;
          const AudioBuffer *buf = &inInputData->mBuffers[0];
          if (!buf->mData || buf->mDataByteSize < sizeof(float)) return;
          int ch = buf->mNumberChannels > 0 ? (int)buf->mNumberChannels : channels;
          int frames = (int)(buf->mDataByteSize / (sizeof(float) * (size_t)ch));
          push_samples_f32((const float *)buf->mData, frames, ch, ch);
        });
    if (st != noErr) {
      if (errOut) *errOut = [NSString stringWithFormat:@"Create IOProc status %d", (int)st];
      return NO;
    }

    st = AudioDeviceStart(aggDeviceID, ioProcID);
    if (st != noErr) {
      if (errOut) *errOut = [NSString stringWithFormat:@"AudioDeviceStart status %d", (int)st];
      return NO;
    }
    return YES;
  }
  if (errOut) *errOut = @"macOS 14.2+ required for CoreAudio Process Tap";
  return NO;
}

static BOOL is_headless_audio(void) {
  const char *e = getenv("RECAPPI_HEADLESS");
  return e && e[0] && e[0] != '0';
}

static BOOL start_mic_engine(NSString **errOut) {
  AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
  if (is_headless_audio() && auth != AVAuthorizationStatusAuthorized) {
    if (errOut) *errOut = @"Microphone TCC permission not granted in headless mode";
    return NO;
  }
  AVAudioEngine *engine = [AVAudioEngine new];
  AVAudioInputNode *input = engine.inputNode;
  AVAudioFormat *fmt = [input outputFormatForBus:0];
  if (!fmt || fmt.channelCount == 0 || fmt.sampleRate <= 0) {
    if (errOut) *errOut = @"No active microphone input device";
    return NO;
  }
  atomic_store(&captureRate, (int)fmt.sampleRate);
  [input installTapOnBus:0 bufferSize:1024 format:fmt block:^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
    (void)when;
    if (!buffer.floatChannelData || buffer.frameLength == 0) return;
    push_samples_f32(buffer.floatChannelData[0], (int)buffer.frameLength, 1, 1);
  }];
  NSError *error = nil;
  if (![engine startAndReturnError:&error]) {
    if (errOut) *errOut = error.localizedDescription ?: @"AVAudioEngine start failed";
    return NO;
  }
  micEngine = engine;
  return YES;
}

static void stop_unlocked(void) {
  atomic_store(&captureRunning, 0);
  if (meterTimer) {
    dispatch_source_cancel(meterTimer);
    meterTimer = nil;
  }
  if (ioProcID && aggDeviceID != kAudioObjectUnknown) {
    AudioDeviceStop(aggDeviceID, ioProcID);
    AudioDeviceDestroyIOProcID(aggDeviceID, ioProcID);
    ioProcID = NULL;
  }
  if (aggDeviceID != kAudioObjectUnknown) {
    AudioHardwareDestroyAggregateDevice(aggDeviceID);
    aggDeviceID = kAudioObjectUnknown;
  }
  if (tapID != kAudioObjectUnknown) {
    if (@available(macOS 14.2, *)) {
      AudioHardwareDestroyProcessTap(tapID);
    }
    tapID = kAudioObjectUnknown;
  }
  if (micEngine) {
    [micEngine.inputNode removeTapOnBus:0];
    [micEngine stop];
    micEngine = nil;
  }
}

void rc_audio_stop(void) {
  ensure_queue();
  dispatch_sync(audioQueue, ^{
    stop_unlocked();
  });
  rc_post_json(@{
    @"do": @"audio_status",
    @"active": @NO,
    @"backend": activeBackend,
    @"error": @""
  });
}

int32_t rc_audio_start(int32_t mode) {
  ensure_queue();
  __block BOOL ok = NO;
  __block NSString *errMsg = @"";
  dispatch_sync(audioQueue, ^{
    stop_unlocked();
    atomic_store(&capturePackets, 0);
    atomic_store(&latestRms, 0.0f);
    atomic_store(&latestPeak, 0.0f);
    memset(bandBuf, 0, sizeof(bandBuf));

    BOOL wantSys = (mode == 0 || mode == 1);
    BOOL wantMic = (mode == 0 || mode == 2);
    BOOL sysOk = NO, micOk = NO;
    NSString *sysErr = nil, *micErr = nil;

    if (wantSys) sysOk = start_coreaudio_tap(&sysErr);
    if (wantMic) micOk = start_mic_engine(&micErr);

    if (sysOk && micOk) {
      activeBackend = @"CoreAudio Tap + Mic";
      ok = YES;
    } else if (sysOk) {
      activeBackend = @"CoreAudio Process Tap";
      ok = YES;
    } else if (micOk) {
      activeBackend = @"AVAudioEngine Mic";
      ok = YES;
    } else {
      activeBackend = @"Unavailable";
      errMsg = sysErr ?: (micErr ?: @"Audio capture unavailable");
      stop_unlocked();
      ok = NO;
    }

    if (ok) {
      atomic_store(&captureRunning, 1);
      meterTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, audioQueue);
      dispatch_source_set_timer(meterTimer, dispatch_time(DISPATCH_TIME_NOW, 0), 50 * NSEC_PER_MSEC, 10 * NSEC_PER_MSEC);
      dispatch_source_set_event_handler(meterTimer, ^{
        if (!atomic_load(&captureRunning)) return;
        float rms = atomic_exchange(&latestRms, 0.0f);
        float peak = atomic_exchange(&latestPeak, 0.0f);
        int pkts = atomic_load(&capturePackets);
        int rate = atomic_load(&captureRate);
        NSMutableArray *bands = [NSMutableArray arrayWithCapacity:16];
        for (int i = 0; i < 16; i++) {
          bandBuf[i] *= 0.88f;
          [bands addObject:@((double)bandBuf[i])];
        }
        rc_post_json(@{
          @"do": @"audio",
          @"rms": @((double)rms),
          @"peak": @((double)peak),
          @"packets": @(pkts),
          @"rate": @(rate),
          @"backend": activeBackend,
          @"bands": bands
        });
      });
      dispatch_resume(meterTimer);
    }
  });

  rc_post_json(@{
    @"do": @"audio_status",
    @"active": @(ok),
    @"backend": activeBackend,
    @"error": errMsg
  });
  return ok ? 1 : 0;
}

int32_t rc_audio_smoke(int32_t mode, int32_t ms) {
  int started = rc_audio_start(mode);
  if (ms > 0) usleep((useconds_t)ms * 1000);
  int pkts = atomic_load(&capturePackets);
  int rate = atomic_load(&captureRate);
  float peak = atomic_load(&latestPeak);
  ensure_queue();
  dispatch_sync(audioQueue, ^{ stop_unlocked(); });
  printf("{\"ok\":%s,\"started\":%d,\"packets\":%d,\"rate\":%d,\"peak\":%.5f,\"backend\":\"%s\"}\n",
         (started && pkts > 0) ? "true" : "false", started, pkts, rate, peak, activeBackend.UTF8String);
  fflush(stdout);
  return pkts;
}
