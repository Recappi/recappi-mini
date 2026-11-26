#include "moonbit.h"
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

extern void rc_set_menu(moonbit_bytes_t spec);
extern int32_t rc_snap_window(int32_t wid, moonbit_bytes_t path);
extern int32_t rc_write_file(moonbit_bytes_t path, moonbit_bytes_t data);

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
