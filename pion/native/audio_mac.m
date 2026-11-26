#import <Cocoa/Cocoa.h>
#import <CoreAudio/CoreAudio.h>
#import <CoreAudio/AudioHardwareTapping.h>
#import <CoreAudio/CATapDescription.h>
#import <AVFoundation/AVFoundation.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "moonbit.h"

extern void rc_post_json(NSDictionary *event);
extern int32_t rc_ws_send_cstr(const char *utf8);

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

static pthread_mutex_t writerLock = PTHREAD_MUTEX_INITIALIZER;
static FILE *wavFile = NULL;
static NSString *wavPathStr = @"";
static uint64_t wavDataBytes = 0;
static uint64_t wavLastFlushBytes = 0;
static int wavStreamWs = 0;
static int wavTranslateMode = 0;
static int hasSysSource = 0;
static double resampPhaseSys = 0.0;
static double resampPhaseMic = 0.0;
static int wsDecimToggle = 0;
static uint8_t wsChunkBuf[4800];
static size_t wsChunkLen = 0;
static uint64_t wsBytesSinceCommit = 0;

#define MIC_RING_CAP 48000
static int16_t micRing[MIC_RING_CAP];
static uint32_t micRingHead = 0;
static uint32_t micRingTail = 0;

static void ensure_queue(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    audioQueue = dispatch_queue_create("com.recappi.pion.audio", DISPATCH_QUEUE_SERIAL);
  });
}

static void put_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFF);
  p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFF);
  p[1] = (uint8_t)((v >> 8) & 0xFF);
  p[2] = (uint8_t)((v >> 16) & 0xFF);
  p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void write_wav_header(FILE *f, uint32_t dataBytes) {
  uint8_t hdr[44];
  memcpy(hdr + 0, "RIFF", 4);
  put_le32(hdr + 4, 36 + dataBytes);
  memcpy(hdr + 8, "WAVE", 4);
  memcpy(hdr + 12, "fmt ", 4);
  put_le32(hdr + 16, 16);
  put_le16(hdr + 20, 1);
  put_le16(hdr + 22, 1);
  put_le32(hdr + 24, 48000);
  put_le32(hdr + 28, 96000);
  put_le16(hdr + 32, 2);
  put_le16(hdr + 34, 16);
  memcpy(hdr + 36, "data", 4);
  put_le32(hdr + 40, dataBytes);
  fseek(f, 0, SEEK_SET);
  fwrite(hdr, 1, 44, f);
  fseek(f, 0, SEEK_END);
}

static void flush_ws_chunk_locked(void) {
  if (wsChunkLen == 0) return;
  NSData *chunk = [NSData dataWithBytes:wsChunkBuf length:wsChunkLen];
  NSString *b64 = [chunk base64EncodedStringWithOptions:0];
  size_t sent = wsChunkLen;
  wsChunkLen = 0;
  if (b64.length > 0) {
    NSString *msg = wavTranslateMode
        ? [NSString stringWithFormat:@"{\"type\":\"session.input_audio_buffer.append\",\"audio\":\"%@\"}", b64]
        : [NSString stringWithFormat:@"{\"type\":\"input_audio_buffer.append\",\"audio\":\"%@\"}", b64];
    rc_ws_send_cstr(msg.UTF8String);
    if (!wavTranslateMode) {
      wsBytesSinceCommit += sent;
      if (wsBytesSinceCommit >= 67200) {
        wsBytesSinceCommit = 0;
        rc_ws_send_cstr("{\"type\":\"input_audio_buffer.commit\"}");
      }
    }
  }
}

static void emit_pcm48k_locked(const int16_t *pcm, size_t count) {
  if (count == 0) return;
  if (wavFile) {
    fwrite(pcm, sizeof(int16_t), count, wavFile);
    wavDataBytes += count * sizeof(int16_t);
    if (wavDataBytes - wavLastFlushBytes >= 192000) {
      wavLastFlushBytes = wavDataBytes;
      uint32_t clamped = wavDataBytes > 0xFFFFFF00ULL ? 0xFFFFFF00U : (uint32_t)wavDataBytes;
      write_wav_header(wavFile, clamped);
      fflush(wavFile);
    }
  }
  if (wavStreamWs) {
    for (size_t i = 0; i < count; i++) {
      wsDecimToggle = !wsDecimToggle;
      if (wsDecimToggle) {
        int16_t s = pcm[i];
        wsChunkBuf[wsChunkLen++] = (uint8_t)(s & 0xFF);
        wsChunkBuf[wsChunkLen++] = (uint8_t)((s >> 8) & 0xFF);
        if (wsChunkLen >= sizeof(wsChunkBuf)) {
          flush_ws_chunk_locked();
        }
      }
    }
  }
}

static void feed_writer_f32(const float *samples, int frames, int stride, int srcRate, BOOL isMic) {
  if (!samples || frames <= 0 || srcRate <= 0) return;
  pthread_mutex_lock(&writerLock);
  if (!wavFile && !wavStreamWs) {
    pthread_mutex_unlock(&writerLock);
    return;
  }
  double ratio = (double)srcRate / 48000.0;
  double *phasePtr = isMic ? &resampPhaseMic : &resampPhaseSys;
  double pos = *phasePtr;
  int16_t tmp[1024];
  size_t outN = 0;

  while (pos < (double)frames) {
    int idx = (int)pos;
    float s0 = samples[idx * stride];
    float s1 = (idx + 1 < frames) ? samples[(idx + 1) * stride] : s0;
    float frac = (float)(pos - (double)idx);
    float v = s0 + (s1 - s0) * frac;
    int32_t q = (int32_t)(v * 32767.0f);
    if (q > 32767) q = 32767;
    if (q < -32768) q = -32768;

    if (isMic && hasSysSource) {
      uint32_t next = (micRingHead + 1) % MIC_RING_CAP;
      if (next != micRingTail) {
        micRing[micRingHead] = (int16_t)q;
        micRingHead = next;
      }
    } else {
      if (!isMic && micRingTail != micRingHead) {
        int32_t mixed = q + (int32_t)micRing[micRingTail];
        micRingTail = (micRingTail + 1) % MIC_RING_CAP;
        if (mixed > 32767) mixed = 32767;
        if (mixed < -32768) mixed = -32768;
        q = mixed;
      }
      tmp[outN++] = (int16_t)q;
      if (outN == 1024) {
        emit_pcm48k_locked(tmp, outN);
        outN = 0;
      }
    }
    pos += ratio;
  }
  if (outN > 0) emit_pcm48k_locked(tmp, outN);
  *phasePtr = pos - (double)frames;
  pthread_mutex_unlock(&writerLock);
}

static void push_samples_f32(const float *samples, int frames, int channels, int stride, int srcRate, BOOL isMic) {
  if (!samples || frames <= 0) return;
  double sumSq = 0.0;
  float peak = 0.0f;
  int step = stride > 0 ? stride : (channels > 0 ? channels : 1);
  int count = frames;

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

  feed_writer_f32(samples, frames, step, srcRate, isMic);
}

static BOOL start_coreaudio_tap(NSString **errOut) {
  if (@available(macOS 14.2, *)) {
    CATapDescription *desc = [[CATapDescription alloc] initStereoGlobalTapButExcludeProcesses:@[]];
    desc.name = @"Recappi Pion Tap";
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
    int tapRate = 48000;
    if (AudioObjectGetPropertyData(tapID, &fmtAddr, 0, NULL, &fmtSize, &fmt) == noErr && fmt.mSampleRate > 0) {
      tapRate = (int)fmt.mSampleRate;
      atomic_store(&captureRate, tapRate);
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
          push_samples_f32((const float *)buf->mData, frames, ch, ch, tapRate, NO);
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
  int micRate = (int)fmt.sampleRate;
  atomic_store(&captureRate, micRate);
  [input installTapOnBus:0 bufferSize:1024 format:fmt block:^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
    (void)when;
    if (!buffer.floatChannelData || buffer.frameLength == 0) return;
    push_samples_f32(buffer.floatChannelData[0], (int)buffer.frameLength, 1, 1, micRate, YES);
  }];
  NSError *error = nil;
  if (![engine startAndReturnError:&error]) {
    if (errOut) *errOut = error.localizedDescription ?: @"AVAudioEngine start failed";
    return NO;
  }
  micEngine = engine;
  return YES;
}

static void finalize_writer(NSString **savedPathOut, int64_t *durMsOut, int64_t *bytesOut) {
  pthread_mutex_lock(&writerLock);
  if (wavStreamWs) flush_ws_chunk_locked();
  wavStreamWs = 0;
  NSString *path = wavPathStr;
  uint64_t dataBytes = wavDataBytes;
  if (wavFile) {
    uint32_t clamped = dataBytes > 0xFFFFFF00ULL ? 0xFFFFFF00U : (uint32_t)dataBytes;
    write_wav_header(wavFile, clamped);
    fflush(wavFile);
    fclose(wavFile);
    wavFile = NULL;
  }
  wavPathStr = @"";
  wavDataBytes = 0;
  wavLastFlushBytes = 0;
  wsChunkLen = 0;
  wsBytesSinceCommit = 0;
  micRingHead = 0;
  micRingTail = 0;
  pthread_mutex_unlock(&writerLock);

  if (savedPathOut) *savedPathOut = path;
  if (durMsOut) *durMsOut = (int64_t)((dataBytes / 2ULL) * 1000ULL / 48000ULL);
  if (bytesOut) *bytesOut = (int64_t)(dataBytes > 0 ? dataBytes + 44 : 0);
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
  __block NSString *savedPath = @"";
  __block int64_t durMs = 0;
  __block int64_t totalBytes = 0;
  dispatch_sync(audioQueue, ^{
    stop_unlocked();
    finalize_writer(&savedPath, &durMs, &totalBytes);
  });
  rc_post_json(@{
    @"do": @"audio_status",
    @"active": @NO,
    @"backend": activeBackend,
    @"error": @""
  });
  if (savedPath.length > 0) {
    rc_post_json(@{
      @"do": @"audio_stopped",
      @"wav_path": savedPath,
      @"duration_ms": @(durMs),
      @"bytes": @(totalBytes)
    });
  }
}

static int32_t start_internal(int32_t mode, NSString *wavPath, int32_t streamWs, int32_t translateMode) {
  ensure_queue();
  __block BOOL ok = NO;
  __block NSString *errMsg = @"";
  dispatch_sync(audioQueue, ^{
    stop_unlocked();
    finalize_writer(NULL, NULL, NULL);
    atomic_store(&capturePackets, 0);
    atomic_store(&latestRms, 0.0f);
    atomic_store(&latestPeak, 0.0f);
    memset(bandBuf, 0, sizeof(bandBuf));

    pthread_mutex_lock(&writerLock);
    resampPhaseSys = 0.0;
    resampPhaseMic = 0.0;
    wsDecimToggle = 0;
    wsChunkLen = 0;
    wsBytesSinceCommit = 0;
    micRingHead = 0;
    micRingTail = 0;
    wavStreamWs = streamWs ? 1 : 0;
    wavTranslateMode = translateMode ? 1 : 0;
    if (wavPath.length > 0) {
      NSString *dir = wavPath.stringByDeletingLastPathComponent;
      if (dir.length > 0) {
        [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
      }
      wavFile = fopen(wavPath.UTF8String, "wb+");
      if (wavFile) {
        write_wav_header(wavFile, 0);
        wavPathStr = [wavPath copy];
      }
    }
    pthread_mutex_unlock(&writerLock);

    BOOL wantSys = (mode == 0 || mode == 1);
    BOOL wantMic = (mode == 0 || mode == 2);
    BOOL sysOk = NO, micOk = NO;
    NSString *sysErr = nil, *micErr = nil;

    if (wantSys) sysOk = start_coreaudio_tap(&sysErr);
    hasSysSource = sysOk ? 1 : 0;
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
      finalize_writer(NULL, NULL, NULL);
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

int32_t rc_audio_start_wav(int32_t mode, moonbit_bytes_t wav_path, int32_t stream_ws, int32_t translate_mode) {
  int len = Moonbit_array_length(wav_path);
  NSString *p = len > 0
      ? ([[NSString alloc] initWithBytes:wav_path length:(NSUInteger)len encoding:NSUTF8StringEncoding] ?: @"")
      : @"";
  return start_internal(mode, p, stream_ws, translate_mode);
}

int32_t rc_audio_start(int32_t mode) {
  return start_internal(mode, @"", 0, 0);
}

int32_t rc_audio_smoke(int32_t mode, int32_t ms) {
  int started = rc_audio_start(mode);
  if (ms > 0) usleep((useconds_t)ms * 1000);
  int pkts = atomic_load(&capturePackets);
  int rate = atomic_load(&captureRate);
  float peak = atomic_load(&latestPeak);
  ensure_queue();
  dispatch_sync(audioQueue, ^{
    stop_unlocked();
    finalize_writer(NULL, NULL, NULL);
  });
  printf("{\"ok\":%s,\"started\":%d,\"packets\":%d,\"rate\":%d,\"peak\":%.5f,\"backend\":\"%s\"}\n",
         (started && pkts > 0) ? "true" : "false", started, pkts, rate, peak, activeBackend.UTF8String);
  fflush(stdout);
  return pkts;
}
