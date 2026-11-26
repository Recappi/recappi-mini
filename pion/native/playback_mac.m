#import <AVFoundation/AVFoundation.h>
#include <math.h>
#include "moonbit.h"

extern void rc_post_json(NSDictionary *event);

static AVAudioPlayer *player = nil;
static dispatch_source_t playTimer = nil;

static NSString *mb_to_ns(moonbit_bytes_t b) {
  int len = Moonbit_array_length(b);
  if (len <= 0) return @"";
  return [[NSString alloc] initWithBytes:b length:(NSUInteger)len encoding:NSUTF8StringEncoding] ?: @"";
}

static moonbit_bytes_t ns_to_mb(NSString *s) {
  NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding];
  moonbit_bytes_t out = moonbit_make_bytes((int)d.length, 0);
  if (d.length > 0) memcpy(out, d.bytes, d.length);
  return out;
}

static void emit_playback_state(void) {
  if (!player) {
    rc_post_json(@{@"do": @"playback", @"playing": @NO, @"pos_ms": @(0), @"dur_ms": @(0)});
    return;
  }
  rc_post_json(@{
    @"do": @"playback",
    @"playing": @(player.playing),
    @"pos_ms": @((int)(player.currentTime * 1000.0)),
    @"dur_ms": @((int)(player.duration * 1000.0))
  });
}

static NSArray<NSNumber *> *extract_peaks(NSURL *url) {
  NSMutableArray<NSNumber *> *peaks = [NSMutableArray arrayWithCapacity:64];
  NSError *err = nil;
  AVAudioFile *file = [[AVAudioFile alloc] initForReading:url error:&err];
  if (!file || file.length <= 0) {
    for (int i = 0; i < 64; i++) [peaks addObject:@(0.15)];
    return peaks;
  }
  AVAudioFrameCount total = (AVAudioFrameCount)MIN(file.length, (AVAudioFramePosition)48000 * 60 * 30);
  AVAudioFrameCount chunk = MAX((AVAudioFrameCount)1, total / 64);
  AVAudioPCMBuffer *buf = [[AVAudioPCMBuffer alloc] initWithPCMFormat:file.processingFormat frameCapacity:MIN(chunk, (AVAudioFrameCount)8192)];
  float maxPeak = 0.001f;
  float raw[64] = {0};
  for (int b = 0; b < 64; b++) {
    AVAudioFramePosition pos = (AVAudioFramePosition)b * (AVAudioFramePosition)chunk;
    if (pos >= file.length) break;
    file.framePosition = pos;
    AVAudioFrameCount toRead = MIN(buf.frameCapacity, (AVAudioFrameCount)(file.length - pos));
    if ([file readIntoBuffer:buf frameCount:toRead error:nil] && buf.floatChannelData && buf.frameLength > 0) {
      const float *ch = buf.floatChannelData[0];
      double sumSq = 0.0;
      for (AVAudioFrameCount i = 0; i < buf.frameLength; i++) {
        sumSq += (double)ch[i] * (double)ch[i];
      }
      float rms = sqrtf((float)(sumSq / (double)buf.frameLength));
      raw[b] = rms;
      if (rms > maxPeak) maxPeak = rms;
    }
  }
  for (int i = 0; i < 64; i++) {
    float norm = fminf(1.0f, fmaxf(0.08f, raw[i] / maxPeak));
    [peaks addObject:@((double)norm)];
  }
  return peaks;
}

void rc_play_stop(void) {
  if (playTimer) {
    dispatch_source_cancel(playTimer);
    playTimer = nil;
  }
  if (player) {
    [player stop];
    player = nil;
  }
  emit_playback_state();
}

moonbit_bytes_t rc_play_open(moonbit_bytes_t path) {
  rc_play_stop();
  NSString *p = mb_to_ns(path);
  NSURL *url = [NSURL fileURLWithPath:p];
  NSError *err = nil;
  AVAudioPlayer *ap = [[AVAudioPlayer alloc] initWithContentsOfURL:url error:&err];
  if (!ap) {
    return ns_to_mb(@"{\"ok\":false,\"dur_ms\":0,\"peaks\":[]}");
  }
  ap.enableRate = YES;
  [ap prepareToPlay];
  player = ap;

  playTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  dispatch_source_set_timer(playTimer, dispatch_time(DISPATCH_TIME_NOW, 0), 66 * NSEC_PER_MSEC, 16 * NSEC_PER_MSEC);
  dispatch_source_set_event_handler(playTimer, ^{
    if (player && player.playing) emit_playback_state();
  });
  dispatch_resume(playTimer);

  NSArray<NSNumber *> *peaks = extract_peaks(url);
  NSDictionary *res = @{
    @"ok": @YES,
    @"dur_ms": @((int)(ap.duration * 1000.0)),
    @"peaks": peaks
  };
  NSData *json = [NSJSONSerialization dataWithJSONObject:res options:0 error:nil];
  return ns_to_mb(json ? [[NSString alloc] initWithData:json encoding:NSUTF8StringEncoding] : @"{\"ok\":false}");
}

void rc_play_toggle(void) {
  if (!player) return;
  if (player.playing) [player pause];
  else [player play];
  emit_playback_state();
}

void rc_play_seek(int32_t ms) {
  if (!player) return;
  double sec = (double)(ms < 0 ? 0 : ms) / 1000.0;
  if (sec > player.duration) sec = player.duration;
  player.currentTime = sec;
  emit_playback_state();
}

void rc_play_set_rate(double rate) {
  if (!player) return;
  if (rate < 0.5) rate = 0.5;
  if (rate > 2.5) rate = 2.5;
  player.rate = (float)rate;
}
