#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include <string>

extern "C" void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

namespace {

struct WasapiCaptureState {
  HANDLE stop_ev = NULL;
  HANDLE thread = NULL;
  int mode = 0;
  std::atomic<int> running{0};
  std::atomic<int> packets{0};
  std::atomic<int> rate{48000};
  std::atomic<float> rms{0.0f};
  std::atomic<float> peak{0.0f};
  float bands[16] = {0};
  SRWLOCK band_lock = SRWLOCK_INIT;
  std::string backend = "Idle";
  std::string last_error;
};

static WasapiCaptureState G;

static void post_str(const std::string &s) {
  mb_post("rc", s.data(), s.size(), NULL, 0);
}

static void analyze_samples(const BYTE *data, UINT32 frames, const WAVEFORMATEX *wf, bool silent) {
  if (frames == 0) return;
  bool is_float = (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
  if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
    const WAVEFORMATEXTENSIBLE *ex = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wf);
    is_float = (ex->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
  }
  int ch = wf->nChannels > 0 ? (int)wf->nChannels : 1;
  int bits = wf->wBitsPerSample;

  double sum_sq = 0.0;
  float peak = 0.0f;
  float local_bands[16] = {0};

  if (!silent && data) {
    for (int b = 0; b < 16; b++) {
      UINT32 start = (UINT32)((uint64_t)b * frames / 16);
      UINT32 end = (UINT32)((uint64_t)(b + 1) * frames / 16);
      if (end <= start) end = start + 1;
      if (end > frames) end = frames;
      double bsum = 0.0;
      for (UINT32 i = start; i < end; i++) {
        float v = 0.0f;
        if (is_float && bits == 32) {
          v = reinterpret_cast<const float *>(data)[i * ch];
        } else if (bits == 16) {
          v = reinterpret_cast<const int16_t *>(data)[i * ch] / 32768.0f;
        }
        float av = fabsf(v);
        if (av > peak) peak = av;
        double sq = (double)v * (double)v;
        sum_sq += sq;
        bsum += sq;
      }
      float brms = sqrtf((float)(bsum / (double)(end - start)));
      local_bands[b] = fminf(1.0f, brms * 5.0f);
    }
  }

  float rms = sqrtf((float)(sum_sq / (double)frames));
  float prev_rms = G.rms.load();
  float prev_peak = G.peak.load();
  G.rms.store(fmaxf(rms, prev_rms * 0.6f));
  G.peak.store(fmaxf(peak, prev_peak * 0.6f));
  G.packets.fetch_add(1);

  AcquireSRWLockExclusive(&G.band_lock);
  for (int i = 0; i < 16; i++) {
    G.bands[i] = G.bands[i] * 0.45f + local_bands[i] * 0.55f;
  }
  ReleaseSRWLockExclusive(&G.band_lock);
}

static void emit_meter_json(const char *backend_name) {
  float rms = G.rms.exchange(0.0f);
  float peak = G.peak.exchange(0.0f);
  int pkts = G.packets.load();
  int rate = G.rate.load();
  float snap[16];
  AcquireSRWLockExclusive(&G.band_lock);
  for (int i = 0; i < 16; i++) {
    G.bands[i] *= 0.88f;
    snap[i] = G.bands[i];
  }
  ReleaseSRWLockExclusive(&G.band_lock);

  char buf[768];
  int o = snprintf(buf, sizeof buf,
      "{\"do\":\"audio\",\"rms\":%.5f,\"peak\":%.5f,\"packets\":%d,\"rate\":%d,\"backend\":\"%s\",\"bands\":[",
      (double)rms, (double)peak, pkts, rate, backend_name);
  for (int i = 0; i < 16; i++) {
    o += snprintf(buf + o, sizeof buf - (size_t)o, "%s%.4f", i ? "," : "", (double)snap[i]);
  }
  o += snprintf(buf + o, sizeof buf - (size_t)o, "]}");
  mb_post("rc", buf, (size_t)o, NULL, 0);
}

static DWORD WINAPI capture_thread(LPVOID) {
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  IMMDeviceEnumerator *en = NULL;
  IMMDevice *sys_dev = NULL, *mic_dev = NULL;
  IAudioClient *sys_cli = NULL, *sil_cli = NULL, *mic_cli = NULL;
  IAudioRenderClient *sil_ren = NULL;
  IAudioCaptureClient *sys_cap = NULL, *mic_cap = NULL;
  WAVEFORMATEX *sys_wf = NULL, *mic_wf = NULL;
  UINT32 sil_frames = 0;

  auto cleanup = [&]() {
    if (sys_cli) { sys_cli->Stop(); sys_cli->Release(); }
    if (sil_cli) { sil_cli->Stop(); sil_cli->Release(); }
    if (mic_cli) { mic_cli->Stop(); mic_cli->Release(); }
    if (sil_ren) sil_ren->Release();
    if (sys_cap) sys_cap->Release();
    if (mic_cap) mic_cap->Release();
    if (sys_wf) CoTaskMemFree(sys_wf);
    if (mic_wf) CoTaskMemFree(mic_wf);
    if (sys_dev) sys_dev->Release();
    if (mic_dev) mic_dev->Release();
    if (en) en->Release();
    if (SUCCEEDED(co)) CoUninitialize();
  };

  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&en)))) {
    G.last_error = "MMDeviceEnumerator unavailable";
    G.running.store(0);
    post_str("{\"do\":\"audio_status\",\"active\":false,\"backend\":\"Unavailable\",\"error\":\"MMDeviceEnumerator unavailable\"}");
    cleanup();
    return 0;
  }

  bool want_sys = (G.mode == 0 || G.mode == 1);
  bool want_mic = (G.mode == 0 || G.mode == 2);
  bool sys_ok = false, mic_ok = false;

  if (want_sys && SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &sys_dev)) &&
      SUCCEEDED(sys_dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&sys_cli)) &&
      SUCCEEDED(sys_cli->GetMixFormat(&sys_wf)) && sys_wf) {
    // Silent render client keeps WASAPI loopback pumping continuous packets even during silence.
    if (SUCCEEDED(sys_dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&sil_cli)) &&
        SUCCEEDED(sil_cli->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, sys_wf, NULL)) &&
        SUCCEEDED(sil_cli->GetBufferSize(&sil_frames)) &&
        SUCCEEDED(sil_cli->GetService(IID_PPV_ARGS(&sil_ren)))) {
      BYTE *sd = NULL;
      if (SUCCEEDED(sil_ren->GetBuffer(sil_frames, &sd))) {
        sil_ren->ReleaseBuffer(sil_frames, AUDCLNT_BUFFERFLAGS_SILENT);
      }
      sil_cli->Start();
    }
    if (SUCCEEDED(sys_cli->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000, 0, sys_wf, NULL)) &&
        SUCCEEDED(sys_cli->GetService(IID_PPV_ARGS(&sys_cap))) &&
        SUCCEEDED(sys_cli->Start())) {
      G.rate.store((int)sys_wf->nSamplesPerSec);
      sys_ok = true;
    }
  }

  if (want_mic && SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, eConsole, &mic_dev)) &&
      SUCCEEDED(mic_dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&mic_cli)) &&
      SUCCEEDED(mic_cli->GetMixFormat(&mic_wf)) && mic_wf) {
    if (SUCCEEDED(mic_cli->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, mic_wf, NULL)) &&
        SUCCEEDED(mic_cli->GetService(IID_PPV_ARGS(&mic_cap))) &&
        SUCCEEDED(mic_cli->Start())) {
      if (!sys_ok) G.rate.store((int)mic_wf->nSamplesPerSec);
      mic_ok = true;
    }
  }

  if (!sys_ok && !mic_ok) {
    G.backend = "Unavailable";
    G.last_error = "No WASAPI loopback or capture endpoint";
    G.running.store(0);
    post_str("{\"do\":\"audio_status\",\"active\":false,\"backend\":\"Unavailable\",\"error\":\"No WASAPI loopback or capture endpoint\"}");
    cleanup();
    return 0;
  }

  G.backend = (sys_ok && mic_ok) ? "WASAPI Loopback + Mic" : (sys_ok ? "WASAPI System Loopback" : "WASAPI Microphone");
  char status_buf[256];
  snprintf(status_buf, sizeof status_buf,
           "{\"do\":\"audio_status\",\"active\":true,\"backend\":\"%s\",\"error\":\"\"}", G.backend.c_str());
  mb_post("rc", status_buf, strlen(status_buf), NULL, 0);

  DWORD last_emit = GetTickCount();
  while (WaitForSingleObject(G.stop_ev, 10) == WAIT_TIMEOUT) {
    if (sil_cli && sil_ren && sil_frames > 0) {
      UINT32 pad = 0;
      if (SUCCEEDED(sil_cli->GetCurrentPadding(&pad)) && pad < sil_frames) {
        UINT32 avail = sil_frames - pad;
        BYTE *sd = NULL;
        if (avail > 0 && SUCCEEDED(sil_ren->GetBuffer(avail, &sd))) {
          sil_ren->ReleaseBuffer(avail, AUDCLNT_BUFFERFLAGS_SILENT);
        }
      }
    }

    if (sys_cap && sys_wf) {
      UINT32 pkt = 0;
      while (SUCCEEDED(sys_cap->GetNextPacketSize(&pkt)) && pkt > 0) {
        BYTE *data = NULL;
        UINT32 frames = 0;
        DWORD flags = 0;
        if (FAILED(sys_cap->GetBuffer(&data, &frames, &flags, NULL, NULL))) break;
        analyze_samples(data, frames, sys_wf, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0);
        sys_cap->ReleaseBuffer(frames);
      }
    }

    if (mic_cap && mic_wf) {
      UINT32 pkt = 0;
      while (SUCCEEDED(mic_cap->GetNextPacketSize(&pkt)) && pkt > 0) {
        BYTE *data = NULL;
        UINT32 frames = 0;
        DWORD flags = 0;
        if (FAILED(mic_cap->GetBuffer(&data, &frames, &flags, NULL, NULL))) break;
        analyze_samples(data, frames, mic_wf, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0);
        mic_cap->ReleaseBuffer(frames);
      }
    }

    DWORD now = GetTickCount();
    if (now - last_emit >= 50) {
      last_emit = now;
      emit_meter_json(G.backend.c_str());
    }
  }

  cleanup();
  return 0;
}

}  // namespace

extern "C" {

void rc_audio_stop(void) {
  if (G.stop_ev) SetEvent(G.stop_ev);
  if (G.thread) {
    WaitForSingleObject(G.thread, 2000);
    CloseHandle(G.thread);
    G.thread = NULL;
  }
  if (G.stop_ev) {
    CloseHandle(G.stop_ev);
    G.stop_ev = NULL;
  }
  G.running.store(0);
  char buf[256];
  snprintf(buf, sizeof buf, "{\"do\":\"audio_status\",\"active\":false,\"backend\":\"%s\",\"error\":\"\"}",
           G.backend.c_str());
  mb_post("rc", buf, strlen(buf), NULL, 0);
}

int32_t rc_audio_start(int32_t mode) {
  rc_audio_stop();
  G.mode = mode;
  G.packets.store(0);
  G.rms.store(0.0f);
  G.peak.store(0.0f);
  AcquireSRWLockExclusive(&G.band_lock);
  memset(G.bands, 0, sizeof G.bands);
  ReleaseSRWLockExclusive(&G.band_lock);

  G.stop_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!G.stop_ev) return 0;
  G.running.store(1);
  G.thread = CreateThread(NULL, 0, capture_thread, NULL, 0, NULL);
  if (!G.thread) {
    CloseHandle(G.stop_ev);
    G.stop_ev = NULL;
    G.running.store(0);
    return 0;
  }
  return 1;
}

int32_t rc_audio_smoke(int32_t mode, int32_t ms) {
  int started = rc_audio_start(mode);
  if (ms > 0) Sleep((DWORD)ms);
  int pkts = G.packets.load();
  int rate = G.rate.load();
  float peak = G.peak.load();
  std::string backend = G.backend;
  if (G.stop_ev) SetEvent(G.stop_ev);
  if (G.thread) {
    WaitForSingleObject(G.thread, 2000);
    CloseHandle(G.thread);
    G.thread = NULL;
  }
  if (G.stop_ev) {
    CloseHandle(G.stop_ev);
    G.stop_ev = NULL;
  }
  G.running.store(0);
  printf("{\"ok\":%s,\"started\":%d,\"packets\":%d,\"rate\":%d,\"peak\":%.5f,\"backend\":\"%s\"}\n",
         (started && pkts > 0) ? "true" : "false", started, pkts, rate, (double)peak, backend.c_str());
  fflush(stdout);
  return pkts;
}

}  // extern "C"
