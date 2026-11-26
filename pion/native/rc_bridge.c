#include "moonbit.h"
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

extern void rc_set_menu(moonbit_bytes_t spec);
extern int32_t rc_snap_window(int32_t wid, moonbit_bytes_t path);
extern int32_t rc_write_file(moonbit_bytes_t path, moonbit_bytes_t data);
extern moonbit_bytes_t rc_read_file(moonbit_bytes_t path);
extern int32_t rc_delete_file(moonbit_bytes_t path);
extern moonbit_bytes_t rc_list_dir(moonbit_bytes_t path);
extern int64_t rc_file_size(moonbit_bytes_t path);
extern void rc_open_url(moonbit_bytes_t url);
extern void rc_reveal_path(moonbit_bytes_t path);
extern void rc_copy_text(moonbit_bytes_t text);
extern moonbit_bytes_t rc_secret_get(moonbit_bytes_t key);
extern int32_t rc_secret_set(moonbit_bytes_t key, moonbit_bytes_t val);
extern void rc_secret_del(moonbit_bytes_t key);
extern int32_t rc_audio_start_wav(int32_t mode, moonbit_bytes_t wav_path, int32_t stream_ws, int32_t translate_mode);
extern void rc_http_req(int32_t req_id, moonbit_bytes_t method, moonbit_bytes_t url, moonbit_bytes_t token,
                        moonbit_bytes_t body, moonbit_bytes_t accept, moonbit_bytes_t save_path);
extern void rc_http_put_slice(int32_t req_id, moonbit_bytes_t url, moonbit_bytes_t token,
                              moonbit_bytes_t file_path, int64_t offset, int64_t length);
extern int32_t rc_ws_connect(moonbit_bytes_t url, moonbit_bytes_t auth_header, moonbit_bytes_t origin);
extern int32_t rc_ws_send(moonbit_bytes_t text);
extern void rc_ws_close(void);
extern moonbit_bytes_t rc_play_open(moonbit_bytes_t path);
extern void rc_play_toggle(void);
extern void rc_play_seek(int32_t ms);
extern void rc_play_set_rate(double rate);
extern void rc_play_stop(void);
extern moonbit_bytes_t rc_http_probe(moonbit_bytes_t url);

static inline moonbit_bytes_t mb_from(const uint8_t *p, int64_t n) {
  return pion_mb_bytes_from_raw(p, n);
}

void pion_rc_stdout(const uint8_t *s, int64_t sl) {
  if (s && sl > 0) fwrite(s, 1, (size_t)sl, stdout);
  fputc('\n', stdout);
  fflush(stdout);
}

void pion_rc_set_menu(const uint8_t *s, int64_t sl) {
  moonbit_bytes_t bs = mb_from(s, sl);
  rc_set_menu(bs);
  moonbit_decref(bs);
}

int32_t pion_rc_snap_window(int32_t wid, const uint8_t *p, int64_t pl) {
  moonbit_bytes_t bp = mb_from(p, pl);
  int32_t r = rc_snap_window(wid, bp);
  moonbit_decref(bp);
  return r;
}

int32_t pion_rc_write_file(const uint8_t *p, int64_t pl, const uint8_t *d, int64_t dl) {
  moonbit_bytes_t bp = mb_from(p, pl);
  moonbit_bytes_t bd = mb_from(d, dl);
  int32_t r = rc_write_file(bp, bd);
  moonbit_decref(bp);
  moonbit_decref(bd);
  return r;
}

void *pion_rc_read_file(const uint8_t *p, int64_t pl) {
  moonbit_bytes_t bp = mb_from(p, pl);
  moonbit_bytes_t out = rc_read_file(bp);
  moonbit_decref(bp);
  return out;
}

int32_t pion_rc_delete_file(const uint8_t *p, int64_t pl) {
  moonbit_bytes_t bp = mb_from(p, pl);
  int32_t r = rc_delete_file(bp);
  moonbit_decref(bp);
  return r;
}

void *pion_rc_list_dir(const uint8_t *p, int64_t pl) {
  moonbit_bytes_t bp = mb_from(p, pl);
  moonbit_bytes_t out = rc_list_dir(bp);
  moonbit_decref(bp);
  return out;
}

int64_t pion_rc_file_size(const uint8_t *p, int64_t pl) {
  moonbit_bytes_t bp = mb_from(p, pl);
  int64_t r = rc_file_size(bp);
  moonbit_decref(bp);
  return r;
}

void pion_rc_open_url(const uint8_t *u, int64_t ul) {
  moonbit_bytes_t bu = mb_from(u, ul);
  rc_open_url(bu);
  moonbit_decref(bu);
}

void pion_rc_reveal_path(const uint8_t *p, int64_t pl) {
  moonbit_bytes_t bp = mb_from(p, pl);
  rc_reveal_path(bp);
  moonbit_decref(bp);
}

void pion_rc_copy_text(const uint8_t *t, int64_t tl) {
  moonbit_bytes_t bt = mb_from(t, tl);
  rc_copy_text(bt);
  moonbit_decref(bt);
}

void *pion_rc_secret_get(const uint8_t *k, int64_t kl) {
  moonbit_bytes_t bk = mb_from(k, kl);
  moonbit_bytes_t out = rc_secret_get(bk);
  moonbit_decref(bk);
  return out;
}

int32_t pion_rc_secret_set(const uint8_t *k, int64_t kl, const uint8_t *v, int64_t vl) {
  moonbit_bytes_t bk = mb_from(k, kl);
  moonbit_bytes_t bv = mb_from(v, vl);
  int32_t r = rc_secret_set(bk, bv);
  moonbit_decref(bk);
  moonbit_decref(bv);
  return r;
}

void pion_rc_secret_del(const uint8_t *k, int64_t kl) {
  moonbit_bytes_t bk = mb_from(k, kl);
  rc_secret_del(bk);
  moonbit_decref(bk);
}

int32_t pion_rc_audio_start_wav(int32_t mode, const uint8_t *p, int64_t pl, int32_t stream_ws, int32_t translate_mode) {
  moonbit_bytes_t bp = mb_from(p, pl);
  int32_t r = rc_audio_start_wav(mode, bp, stream_ws, translate_mode);
  moonbit_decref(bp);
  return r;
}

void pion_rc_http_req(
  int32_t req_id,
  const uint8_t *m, int64_t ml,
  const uint8_t *u, int64_t ul,
  const uint8_t *tk, int64_t tkl,
  const uint8_t *bd, int64_t bdl,
  const uint8_t *ac, int64_t acl,
  const uint8_t *sp, int64_t spl
) {
  moonbit_bytes_t bm = mb_from(m, ml), bu = mb_from(u, ul), btk = mb_from(tk, tkl);
  moonbit_bytes_t bbd = mb_from(bd, bdl), bac = mb_from(ac, acl), bsp = mb_from(sp, spl);
  rc_http_req(req_id, bm, bu, btk, bbd, bac, bsp);
  moonbit_decref(bm); moonbit_decref(bu); moonbit_decref(btk);
  moonbit_decref(bbd); moonbit_decref(bac); moonbit_decref(bsp);
}

void pion_rc_http_put_slice(
  int32_t req_id,
  const uint8_t *u, int64_t ul,
  const uint8_t *tk, int64_t tkl,
  const uint8_t *fp, int64_t fpl,
  int64_t offset, int64_t length
) {
  moonbit_bytes_t bu = mb_from(u, ul), btk = mb_from(tk, tkl), bfp = mb_from(fp, fpl);
  rc_http_put_slice(req_id, bu, btk, bfp, offset, length);
  moonbit_decref(bu); moonbit_decref(btk); moonbit_decref(bfp);
}

int32_t pion_rc_ws_connect(
  const uint8_t *u, int64_t ul,
  const uint8_t *a, int64_t al,
  const uint8_t *o, int64_t ol
) {
  moonbit_bytes_t bu = mb_from(u, ul), ba = mb_from(a, al), bo = mb_from(o, ol);
  int32_t r = rc_ws_connect(bu, ba, bo);
  moonbit_decref(bu); moonbit_decref(ba); moonbit_decref(bo);
  return r;
}

int32_t pion_rc_ws_send(const uint8_t *t, int64_t tl) {
  moonbit_bytes_t bt = mb_from(t, tl);
  int32_t r = rc_ws_send(bt);
  moonbit_decref(bt);
  return r;
}

void *pion_rc_play_open(const uint8_t *p, int64_t pl) {
  moonbit_bytes_t bp = mb_from(p, pl);
  moonbit_bytes_t out = rc_play_open(bp);
  moonbit_decref(bp);
  return out;
}

void *pion_rc_http_probe(const uint8_t *u, int64_t ul) {
  moonbit_bytes_t bu = mb_from(u, ul);
  moonbit_bytes_t out = rc_http_probe(bu);
  moonbit_decref(bu);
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

int32_t pion_rc_write_test_wav(const uint8_t *p, int64_t pl, int32_t dur_ms) {
  if (dur_ms <= 0) dur_ms = 600;
  if (dur_ms > 5000) dur_ms = 5000;
  uint32_t rate = 48000;
  uint32_t frames = (uint32_t)((uint64_t)rate * (uint64_t)dur_ms / 1000ULL);
  uint32_t data_bytes = frames * 2;
  uint32_t total = 44 + data_bytes;
  moonbit_bytes_t wav = moonbit_make_bytes((int32_t)total, 0);
  uint8_t *b = (uint8_t *)wav;
  memcpy(b + 0, "RIFF", 4);
  put_le32(b + 4, 36 + data_bytes);
  memcpy(b + 8, "WAVE", 4);
  memcpy(b + 12, "fmt ", 4);
  put_le32(b + 16, 16);
  put_le16(b + 20, 1);
  put_le16(b + 22, 1);
  put_le32(b + 24, rate);
  put_le32(b + 28, rate * 2);
  put_le16(b + 32, 2);
  put_le16(b + 34, 16);
  memcpy(b + 36, "data", 4);
  put_le32(b + 40, data_bytes);
  for (uint32_t i = 0; i < frames; i++) {
    double t = (double)i / (double)rate;
    double env = 0.25 + 0.75 * fabs(sin(3.141592653589793 * 4.0 * t));
    double s = env * 0.65 * sin(6.283185307179586 * 440.0 * t);
    int32_t q = (int32_t)(s * 32767.0);
    if (q > 32767) q = 32767;
    if (q < -32768) q = -32768;
    put_le16(b + 44 + i * 2, (uint16_t)(int16_t)q);
  }
  moonbit_bytes_t bp = mb_from(p, pl);
  int32_t ok = rc_write_file(bp, wav);
  moonbit_decref(bp);
  moonbit_decref(wav);
  return ok;
}
