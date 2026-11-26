#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <string>
#include <vector>
#include "moonbit.h"

extern "C" void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

namespace {

struct PlaybackState {
  std::vector<int16_t> pcm;
  int sample_rate = 48000;
  int channels = 1;
  int dur_ms = 0;
  std::atomic<int> playing{0};
  std::atomic<int> stop_req{0};
  std::atomic<int> cur_frame{0};
  std::atomic<double> rate{1.0};
  HANDLE thread = NULL;
  SRWLOCK lock = SRWLOCK_INIT;
};
static PlaybackState P;

static std::wstring utf8_to_wide(const std::string &s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

static void emit_state(void) {
  int playing = P.playing.load();
  int frame = P.cur_frame.load();
  int pos_ms = P.sample_rate > 0 ? (int)((int64_t)frame * 1000LL / P.sample_rate) : 0;
  char buf[128];
  snprintf(buf, sizeof buf, "{\"do\":\"playback\",\"playing\":%s,\"pos_ms\":%d,\"dur_ms\":%d}",
           playing ? "true" : "false", pos_ms, P.dur_ms);
  mb_post("rc", buf, strlen(buf), NULL, 0);
}

static bool decode_via_mf(const std::wstring &path, std::vector<int16_t> &out_pcm, int &out_rate) {
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  bool mf_ok = SUCCEEDED(MFStartup(MF_VERSION));
  IMFSourceReader *reader = NULL;
  IMFMediaType *req_type = NULL;
  bool ok = false;

  if (mf_ok && SUCCEEDED(MFCreateSourceReaderFromURL(path.c_str(), NULL, &reader)) &&
      SUCCEEDED(MFCreateMediaType(&req_type))) {
    req_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    req_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    req_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 1);
    req_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
    req_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    if (SUCCEEDED(reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, req_type))) {
      out_rate = 48000;
      out_pcm.clear();
      while (true) {
        DWORD flags = 0;
        IMFSample *sample = NULL;
        HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, NULL, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
          if (sample) sample->Release();
          break;
        }
        if (sample) {
          IMFMediaBuffer *buf = NULL;
          if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
            BYTE *data = NULL;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&data, NULL, &len)) && data && len >= 2) {
              size_t count = len / 2;
              const int16_t *sp = reinterpret_cast<const int16_t *>(data);
              out_pcm.insert(out_pcm.end(), sp, sp + count);
              buf->Unlock();
            }
            buf->Release();
          }
          sample->Release();
        }
        if (out_pcm.size() > (size_t)48000 * 60 * 60) break;
      }
      ok = !out_pcm.empty();
    }
  }
  if (req_type) req_type->Release();
  if (reader) reader->Release();
  if (mf_ok) MFShutdown();
  if (SUCCEEDED(co)) CoUninitialize();
  return ok;
}

static DWORD WINAPI play_thread(LPVOID) {
  WAVEFORMATEX wf;
  memset(&wf, 0, sizeof wf);
  wf.wFormatTag = WAVE_FORMAT_PCM;
  wf.nChannels = 1;
  wf.nSamplesPerSec = (DWORD)P.sample_rate;
  wf.wBitsPerSample = 16;
  wf.nBlockAlign = 2;
  wf.nAvgBytesPerSec = wf.nSamplesPerSec * 2;

  HWAVEOUT hwo = NULL;
  if (waveOutOpen(&hwo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
    P.playing.store(0);
    emit_state();
    return 0;
  }

  const int chunk_frames = 2400;
  std::vector<int16_t> chunk(chunk_frames);
  DWORD last_emit = GetTickCount();

  while (!P.stop_req.load()) {
    if (!P.playing.load()) {
      Sleep(25);
      continue;
    }
    int total = (int)P.pcm.size();
    int pos = P.cur_frame.load();
    if (pos >= total) {
      P.playing.store(0);
      P.cur_frame.store(0);
      emit_state();
      continue;
    }
    double r = P.rate.load();
    int out_n = 0;
    double idx = (double)pos;
    while (out_n < chunk_frames && (int)idx < total) {
      chunk[(size_t)out_n++] = P.pcm[(size_t)idx];
      idx += r;
    }
    P.cur_frame.store((int)idx);

    WAVEHDR hdr;
    memset(&hdr, 0, sizeof hdr);
    hdr.lpData = reinterpret_cast<LPSTR>(chunk.data());
    hdr.dwBufferLength = (DWORD)(out_n * 2);
    waveOutPrepareHeader(hwo, &hdr, sizeof hdr);
    waveOutWrite(hwo, &hdr, sizeof hdr);
    while (!(hdr.dwFlags & WHDR_DONE) && !P.stop_req.load()) Sleep(8);
    waveOutUnprepareHeader(hwo, &hdr, sizeof hdr);

    DWORD now = GetTickCount();
    if (now - last_emit >= 66) {
      last_emit = now;
      emit_state();
    }
  }

  waveOutReset(hwo);
  waveOutClose(hwo);
  return 0;
}

}  // namespace

extern "C" {

void rc_play_stop(void) {
  P.playing.store(0);
  P.stop_req.store(1);
  if (P.thread) {
    WaitForSingleObject(P.thread, 1500);
    CloseHandle(P.thread);
    P.thread = NULL;
  }
  P.stop_req.store(0);
  P.cur_frame.store(0);
  P.dur_ms = 0;
  P.pcm.clear();
  emit_state();
}

moonbit_bytes_t rc_play_open(moonbit_bytes_t path) {
  rc_play_stop();
  int len = Moonbit_array_length(path);
  std::string p(len > 0 ? reinterpret_cast<const char *>(path) : "", len > 0 ? (size_t)len : 0);
  std::vector<int16_t> samples;
  int rate = 48000;
  if (!decode_via_mf(utf8_to_wide(p), samples, rate)) {
    const char *fail = "{\"ok\":false,\"dur_ms\":0,\"peaks\":[]}";
    moonbit_bytes_t b = moonbit_make_bytes((int)strlen(fail), 0);
    memcpy(b, fail, strlen(fail));
    return b;
  }

  P.pcm = std::move(samples);
  P.sample_rate = rate;
  P.dur_ms = (int)((int64_t)P.pcm.size() * 1000LL / rate);
  P.cur_frame.store(0);
  P.playing.store(0);
  P.stop_req.store(0);
  P.thread = CreateThread(NULL, 0, play_thread, NULL, 0, NULL);

  float raw[64] = {0};
  float max_p = 0.001f;
  size_t total = P.pcm.size();
  for (int b = 0; b < 64; b++) {
    size_t s = (size_t)b * total / 64;
    size_t e = (size_t)(b + 1) * total / 64;
    if (e <= s) e = s + 1;
    if (e > total) e = total;
    double sum_sq = 0.0;
    size_t step = (e - s) > 2048 ? (e - s) / 2048 : 1;
    size_t cnt = 0;
    for (size_t i = s; i < e; i += step) {
      float v = P.pcm[i] / 32768.0f;
      sum_sq += (double)v * (double)v;
      cnt++;
    }
    raw[b] = cnt > 0 ? sqrtf((float)(sum_sq / (double)cnt)) : 0.0f;
    if (raw[b] > max_p) max_p = raw[b];
  }

  std::string json = "{\"ok\":true,\"dur_ms\":" + std::to_string(P.dur_ms) + ",\"peaks\":[";
  for (int i = 0; i < 64; i++) {
    float n = fminf(1.0f, fmaxf(0.08f, raw[i] / max_p));
    char nb[24];
    snprintf(nb, sizeof nb, "%s%.3f", i ? "," : "", (double)n);
    json += nb;
  }
  json += "]}";
  moonbit_bytes_t b = moonbit_make_bytes((int)json.size(), 0);
  memcpy(b, json.data(), json.size());
  return b;
}

void rc_play_toggle(void) {
  if (P.pcm.empty()) return;
  P.playing.store(P.playing.load() ? 0 : 1);
  emit_state();
}

void rc_play_seek(int32_t ms) {
  if (P.pcm.empty()) return;
  int64_t f = (int64_t)(ms < 0 ? 0 : ms) * P.sample_rate / 1000LL;
  if (f > (int64_t)P.pcm.size()) f = (int64_t)P.pcm.size();
  P.cur_frame.store((int)f);
  emit_state();
}

void rc_play_set_rate(double rate) {
  if (rate < 0.5) rate = 0.5;
  if (rate > 2.5) rate = 2.5;
  P.rate.store(rate);
}

}  // extern "C"
