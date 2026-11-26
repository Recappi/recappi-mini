#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <string>
#include <vector>
#include "moonbit.h"

extern "C" void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);
extern "C" int32_t rc_ws_send_cstr(const char *utf8);

namespace {

static std::wstring utf8_to_wide(const std::string &s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

static void ensure_dirs_for_file(const std::wstring &wpath) {
  std::wstring tmp = wpath;
  for (size_t i = 0; i < tmp.size(); i++) {
    if (tmp[i] == L'/' || tmp[i] == L'\\') {
      if (i > 0 && tmp[i - 1] != L':') {
        wchar_t saved = tmp[i];
        tmp[i] = 0;
        CreateDirectoryW(tmp.c_str(), NULL);
        tmp[i] = saved;
      }
    }
  }
}

static std::string b64_encode(const uint8_t *data, size_t len) {
  static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    uint32_t v = ((uint32_t)data[i]) << 16;
    if (i + 1 < len) v |= ((uint32_t)data[i + 1]) << 8;
    if (i + 2 < len) v |= (uint32_t)data[i + 2];
    out.push_back(tbl[(v >> 18) & 63]);
    out.push_back(tbl[(v >> 12) & 63]);
    out.push_back(i + 1 < len ? tbl[(v >> 6) & 63] : '=');
    out.push_back(i + 2 < len ? tbl[v & 63] : '=');
  }
  return out;
}

static std::string json_esc(const std::string &in) {
  std::string out;
  out.reserve(in.size() + 8);
  for (unsigned char c : in) {
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else out.push_back((char)c);
  }
  return out;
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

static void write_wav_header(FILE *f, uint32_t data_bytes) {
  uint8_t hdr[44];
  memcpy(hdr + 0, "RIFF", 4);
  put_le32(hdr + 4, 36 + data_bytes);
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
  put_le32(hdr + 40, data_bytes);
  _fseeki64(f, 0, SEEK_SET);
  fwrite(hdr, 1, 44, f);
  _fseeki64(f, 0, SEEK_END);
}

#define MIC_RING_CAP 48000

struct WasapiCaptureState {
  HANDLE stop_ev = NULL;
  HANDLE thread = NULL;
  int mode = 0;
  std::string wav_path;
  int stream_ws = 0;
  int translate_mode = 0;
  int has_sys = 0;
  FILE *wav_file = NULL;
  uint64_t wav_data_bytes = 0;
  uint64_t wav_last_flush = 0;
  double phase_sys = 0.0;
  double phase_mic = 0.0;
  int ws_decim = 0;
  uint8_t ws_buf[4800] = {0};
  size_t ws_len = 0;
  uint64_t ws_since_commit = 0;
  int16_t mic_ring[MIC_RING_CAP] = {0};
  uint32_t mic_head = 0;
  uint32_t mic_tail = 0;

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

static void flush_ws_chunk(void) {
  if (G.ws_len == 0) return;
  std::string b64 = b64_encode(G.ws_buf, G.ws_len);
  size_t sent = G.ws_len;
  G.ws_len = 0;
  std::string msg = G.translate_mode
      ? ("{\"type\":\"session.input_audio_buffer.append\",\"audio\":\"" + b64 + "\"}")
      : ("{\"type\":\"input_audio_buffer.append\",\"audio\":\"" + b64 + "\"}");
  rc_ws_send_cstr(msg.c_str());
  if (!G.translate_mode) {
    G.ws_since_commit += sent;
    if (G.ws_since_commit >= 67200) {
      G.ws_since_commit = 0;
      rc_ws_send_cstr("{\"type\":\"input_audio_buffer.commit\"}");
    }
  }
}

static void emit_pcm48k(const int16_t *pcm, size_t count) {
  if (count == 0) return;
  if (G.wav_file) {
    fwrite(pcm, sizeof(int16_t), count, G.wav_file);
    G.wav_data_bytes += count * sizeof(int16_t);
    if (G.wav_data_bytes - G.wav_last_flush >= 192000) {
      G.wav_last_flush = G.wav_data_bytes;
      uint32_t clamped = G.wav_data_bytes > 0xFFFFFF00ULL ? 0xFFFFFF00U : (uint32_t)G.wav_data_bytes;
      write_wav_header(G.wav_file, clamped);
      fflush(G.wav_file);
    }
  }
  if (G.stream_ws) {
    for (size_t i = 0; i < count; i++) {
      G.ws_decim = !G.ws_decim;
      if (G.ws_decim) {
        int16_t s = pcm[i];
        G.ws_buf[G.ws_len++] = (uint8_t)(s & 0xFF);
        G.ws_buf[G.ws_len++] = (uint8_t)((s >> 8) & 0xFF);
        if (G.ws_len >= sizeof(G.ws_buf)) flush_ws_chunk();
      }
    }
  }
}

static void analyze_and_write(const BYTE *data, UINT32 frames, const WAVEFORMATEX *wf, bool silent, bool is_mic) {
  if (frames == 0) return;
  bool is_float = (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
  if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
    const WAVEFORMATEXTENSIBLE *ex = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wf);
    is_float = (ex->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
  }
  int ch = wf->nChannels > 0 ? (int)wf->nChannels : 1;
  int bits = wf->wBitsPerSample;

  auto sample_at = [&](UINT32 idx) -> float {
    if (silent || !data) return 0.0f;
    if (is_float && bits == 32) return reinterpret_cast<const float *>(data)[idx * (UINT32)ch];
    if (bits == 16) return reinterpret_cast<const int16_t *>(data)[idx * (UINT32)ch] / 32768.0f;
    return 0.0f;
  };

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
        float v = sample_at(i);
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

  if (!G.wav_file && !G.stream_ws) return;
  double ratio = (double)wf->nSamplesPerSec / 48000.0;
  double &phase = is_mic ? G.phase_mic : G.phase_sys;
  double pos = phase;
  int16_t tmp[1024];
  size_t out_n = 0;

  while (pos < (double)frames) {
    UINT32 idx = (UINT32)pos;
    float s0 = sample_at(idx);
    float s1 = (idx + 1 < frames) ? sample_at(idx + 1) : s0;
    float frac = (float)(pos - (double)idx);
    float v = s0 + (s1 - s0) * frac;
    int32_t q = (int32_t)(v * 32767.0f);
    if (q > 32767) q = 32767;
    if (q < -32768) q = -32768;

    if (is_mic && G.has_sys) {
      uint32_t next = (G.mic_head + 1) % MIC_RING_CAP;
      if (next != G.mic_tail) {
        G.mic_ring[G.mic_head] = (int16_t)q;
        G.mic_head = next;
      }
    } else {
      if (!is_mic && G.mic_tail != G.mic_head) {
        int32_t mixed = q + (int32_t)G.mic_ring[G.mic_tail];
        G.mic_tail = (G.mic_tail + 1) % MIC_RING_CAP;
        if (mixed > 32767) mixed = 32767;
        if (mixed < -32768) mixed = -32768;
        q = mixed;
      }
      tmp[out_n++] = (int16_t)q;
      if (out_n == 1024) {
        emit_pcm48k(tmp, out_n);
        out_n = 0;
      }
    }
    pos += ratio;
  }
  if (out_n > 0) emit_pcm48k(tmp, out_n);
  phase = pos - (double)frames;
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
    if (G.stream_ws) flush_ws_chunk();
    if (G.wav_file) {
      uint32_t clamped = G.wav_data_bytes > 0xFFFFFF00ULL ? 0xFFFFFF00U : (uint32_t)G.wav_data_bytes;
      write_wav_header(G.wav_file, clamped);
      fflush(G.wav_file);
      fclose(G.wav_file);
      G.wav_file = NULL;
    }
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

  if (!G.wav_path.empty()) {
    std::wstring wp = utf8_to_wide(G.wav_path);
    ensure_dirs_for_file(wp);
    G.wav_file = _wfopen(wp.c_str(), L"wb+");
    if (G.wav_file) write_wav_header(G.wav_file, 0);
  }

  bool want_sys = (G.mode == 0 || G.mode == 1);
  bool want_mic = (G.mode == 0 || G.mode == 2);
  bool sys_ok = false, mic_ok = false;

  if (want_sys && SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &sys_dev)) &&
      SUCCEEDED(sys_dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&sys_cli)) &&
      SUCCEEDED(sys_cli->GetMixFormat(&sys_wf)) && sys_wf) {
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
  G.has_sys = sys_ok ? 1 : 0;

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
        analyze_and_write(data, frames, sys_wf, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0, false);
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
        analyze_and_write(data, frames, mic_wf, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0, true);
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

static int32_t start_internal(int32_t mode, const std::string &wav_path, int32_t stream_ws, int32_t translate_mode) {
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

  G.mode = mode;
  G.wav_path = wav_path;
  G.stream_ws = stream_ws ? 1 : 0;
  G.translate_mode = translate_mode ? 1 : 0;
  G.wav_data_bytes = 0;
  G.wav_last_flush = 0;
  G.phase_sys = 0.0;
  G.phase_mic = 0.0;
  G.ws_decim = 0;
  G.ws_len = 0;
  G.ws_since_commit = 0;
  G.mic_head = 0;
  G.mic_tail = 0;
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

  if (!G.wav_path.empty()) {
    int64_t dur_ms = (int64_t)((G.wav_data_bytes / 2ULL) * 1000ULL / 48000ULL);
    int64_t total_bytes = (int64_t)(G.wav_data_bytes > 0 ? G.wav_data_bytes + 44 : 0);
    std::string msg = "{\"do\":\"audio_stopped\",\"wav_path\":\"" + json_esc(G.wav_path) +
                      "\",\"duration_ms\":" + std::to_string(dur_ms) +
                      ",\"bytes\":" + std::to_string(total_bytes) + "}";
    G.wav_path.clear();
    mb_post("rc", msg.data(), msg.size(), NULL, 0);
  }
}

int32_t rc_audio_start_wav(int32_t mode, moonbit_bytes_t wav_path, int32_t stream_ws, int32_t translate_mode) {
  int n = Moonbit_array_length(wav_path);
  std::string p = n > 0 ? std::string(reinterpret_cast<const char *>(wav_path), (size_t)n) : "";
  return start_internal(mode, p, stream_ws, translate_mode);
}

int32_t rc_audio_start(int32_t mode) {
  return start_internal(mode, "", 0, 0);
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
