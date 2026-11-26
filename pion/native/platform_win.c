#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <wincrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "moonbit.h"

extern void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);
extern void *mb_app_hwnd_of(int wid);
extern void mb_app_next_clear(void);
extern void mb_render_set_clear(int wid, int on);
extern void mb_app_window_keep_cloaked(int wid, int on);
extern int mb_render_snap_win(int wid, const wchar_t *path);
extern void rc_audio_stop(void);

#define WM_RC_TRAY (WM_APP + 61)
#define WM_RC_MOVE (WM_APP + 62)

static HWND tray_hwnd = NULL;
static HMENU tray_menu = NULL;
static int tray_on = 0;

typedef struct {
  char id[64];
} MenuItemEntry;
static MenuItemEntry menu_items[32];
static int menu_item_count = 0;

static moonbit_bytes_t rc_bytes(const void *p, size_t n) {
  moonbit_bytes_t b = moonbit_make_bytes((int32_t)n, 0);
  if (n > 0 && p) memcpy(b, p, n);
  return b;
}

static moonbit_bytes_t rc_text(const char *s) { return rc_bytes(s, strlen(s)); }

static wchar_t *rc_wide(const char *utf8) {
  int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
  wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)(n > 0 ? n : 1));
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, n);
  else w[0] = 0;
  return w;
}

static moonbit_bytes_t rc_utf8(const wchar_t *w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (n <= 1) return moonbit_make_bytes(0, 0);
  moonbit_bytes_t b = moonbit_make_bytes(n - 1, 0);
  WideCharToMultiByte(CP_UTF8, 0, w, -1, (char *)b, n - 1, NULL, NULL);
  return b;
}

static void rc_tell(const char *json) {
  mb_post("rc", json, strlen(json), NULL, 0);
}

static UINT monitor_dpi(HMONITOR mon) {
  UINT dx = 96, dy = 96;
  typedef HRESULT(WINAPI *GetDpiForMonitorFn)(HMONITOR, int, UINT *, UINT *);
  static GetDpiForMonitorFn fn = NULL;
  static int tried = 0;
  if (!tried) {
    tried = 1;
    HMODULE sh = LoadLibraryW(L"shcore.dll");
    if (sh) fn = (GetDpiForMonitorFn)GetProcAddress(sh, "GetDpiForMonitor");
  }
  if (fn) fn(mon, 0, &dx, &dy);
  return dx;
}

static int is_headless(void) {
  const char *e = getenv("RECAPPI_HEADLESS");
  return e && e[0] && e[0] != '0';
}

static int is_cloaked_test(void) {
  const char *e = getenv("RECAPPI_TEST_CLOAKED");
  return e && e[0] && e[0] != '0';
}

static void apply_test_cloak(HWND h, int wid) {
  if (!is_cloaked_test() || !h) return;
  BOOL b = TRUE;
  DwmSetWindowAttribute(h, DWMWA_CLOAK, &b, sizeof b);
  mb_app_window_keep_cloaked(wid, 1);
}

static LRESULT CALLBACK tray_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_RC_TRAY) {
    UINT ev = LOWORD(lp);
    if (ev == WM_LBUTTONUP) {
      rc_tell("{\"do\":\"menu\",\"item\":\"toggle-pill\"}");
      return 0;
    }
    if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
      if (tray_menu) {
        POINT p;
        GetCursorPos(&p);
        SetForegroundWindow(h);
        UINT cmd = (UINT)TrackPopupMenu(tray_menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, h, NULL);
        PostMessageW(h, WM_NULL, 0, 0);
        if (cmd >= 100 && (int)(cmd - 100) < menu_item_count) {
          char buf[128];
          snprintf(buf, sizeof buf, "{\"do\":\"menu\",\"item\":\"%s\"}", menu_items[cmd - 100].id);
          rc_tell(buf);
        }
      }
      return 0;
    }
  }
  return DefWindowProcW(h, msg, wp, lp);
}

int32_t rc_start(void) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (is_headless()) return 0;

  WNDCLASSW wc;
  memset(&wc, 0, sizeof wc);
  wc.lpfnWndProc = tray_proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"RecappiPionTray";
  RegisterClassW(&wc);
  tray_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Recappi", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
  if (!tray_hwnd) return 0;

  NOTIFYICONDATAW nid;
  memset(&nid, 0, sizeof nid);
  nid.cbSize = sizeof nid;
  nid.hWnd = tray_hwnd;
  nid.uID = 1;
  nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
  nid.uCallbackMessage = WM_RC_TRAY;
  nid.hIcon = LoadIconW(NULL, MAKEINTRESOURCEW(32512));
  wcsncpy(nid.szTip, L"Recappi Mini (Pion/Invar POC)", 127);
  if (Shell_NotifyIconW(NIM_ADD, &nid)) {
    nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
    tray_on = 1;
  }
  return tray_on;
}

void rc_set_tray_recording(int32_t active) {
  if (!tray_hwnd || !tray_on) return;
  NOTIFYICONDATAW nid;
  memset(&nid, 0, sizeof nid);
  nid.cbSize = sizeof nid;
  nid.hWnd = tray_hwnd;
  nid.uID = 1;
  nid.uFlags = NIF_TIP;
  wcsncpy(nid.szTip, active ? L"Recappi Mini - Recording" : L"Recappi Mini (Pion/Invar POC)", 127);
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void rc_set_menu(moonbit_bytes_t spec) {
  if (tray_menu) {
    DestroyMenu(tray_menu);
    tray_menu = NULL;
  }
  menu_item_count = 0;
  tray_menu = CreatePopupMenu();
  int len = Moonbit_array_length(spec);
  if (len <= 0) return;
  char *copy = (char *)malloc((size_t)len + 1);
  if (!copy) return;
  memcpy(copy, spec, (size_t)len);
  copy[len] = 0;

  char *line = copy;
  while (line && *line) {
    char *nl = strchr(line, '\n');
    if (nl) *nl = 0;
    if (strcmp(line, "-") == 0) {
      AppendMenuW(tray_menu, MF_SEPARATOR, 0, NULL);
    } else {
      char *tab1 = strchr(line, '\t');
      if (tab1 && menu_item_count < 32) {
        *tab1 = 0;
        char *label = tab1 + 1;
        char *tab2 = strchr(label, '\t');
        UINT flags = MF_STRING;
        if (tab2) {
          *tab2 = 0;
          if (tab2[1] == 'c') flags |= MF_CHECKED;
          if (tab2[1] == 'g') flags |= MF_GRAYED;
        }
        strncpy(menu_items[menu_item_count].id, line, 63);
        menu_items[menu_item_count].id[63] = 0;
        wchar_t *wlabel = rc_wide(label);
        AppendMenuW(tray_menu, flags, (UINT_PTR)(100 + menu_item_count), wlabel);
        free(wlabel);
        menu_item_count++;
      }
    }
    line = nl ? (nl + 1) : NULL;
  }
  free(copy);
}

void rc_quit(void) {
  rc_audio_stop();
  if (tray_hwnd) {
    if (tray_on) {
      NOTIFYICONDATAW nid;
      memset(&nid, 0, sizeof nid);
      nid.cbSize = sizeof nid;
      nid.hWnd = tray_hwnd;
      nid.uID = 1;
      Shell_NotifyIconW(NIM_DELETE, &nid);
      tray_on = 0;
    }
    DestroyWindow(tray_hwnd);
    tray_hwnd = NULL;
  }
  PostQuitMessage(0);
  if (is_headless()) ExitProcess(0);
}

void rc_next_win_clear(void) {
  mb_app_next_clear();
}

static LRESULT CALLBACK floating_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR wid) {
  (void)id;
  switch (msg) {
    case WM_MOUSEACTIVATE:
      if (GetPropW(h, L"Recappi.NoActivate")) return MA_NOACTIVATE;
      break;
    case WM_CLOSE: {
      if (GetPropW(h, L"Recappi.Closing")) break;
      char json[64];
      snprintf(json, sizeof json, "{\"do\":\"close\",\"wid\":%d}", (int)wid);
      rc_tell(json);
      return 0;
    }
    case WM_RC_MOVE: {
      if (GetKeyState(VK_LBUTTON) >= 0) return 0;
      POINT p;
      GetCursorPos(&p);
      ReleaseCapture();
      SendMessageW(h, WM_NCLBUTTONDOWN, HTCAPTION, MAKELPARAM(p.x, p.y));
      GetCursorPos(&p);
      ScreenToClient(h, &p);
      PostMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(p.x, p.y));
      return 0;
    }
    case WM_NCDESTROY:
      RemovePropW(h, L"Recappi.NoActivate");
      RemovePropW(h, L"Recappi.Closing");
      RemoveWindowSubclass(h, floating_proc, 1);
      break;
  }
  return DefSubclassProc(h, msg, wp, lp);
}

int32_t rc_setup_floating(int32_t wid, int32_t non_activating, int32_t exclude_capture) {
  HWND h = (HWND)mb_app_hwnd_of(wid);
  if (!h) return 0;
  apply_test_cloak(h, wid);
  mb_render_set_clear(wid, 1);
  LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
  style &= ~(LONG_PTR)WS_OVERLAPPEDWINDOW;
  style |= WS_POPUP;
  SetWindowLongPtrW(h, GWL_STYLE, style);

  LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
  ex &= ~(LONG_PTR)WS_EX_APPWINDOW;
  ex |= WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
  if (non_activating) {
    ex |= WS_EX_NOACTIVATE;
    SetPropW(h, L"Recappi.NoActivate", (HANDLE)1);
  }
  SetWindowLongPtrW(h, GWL_EXSTYLE, ex);

  DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DONOTROUND;
  DwmSetWindowAttribute(h, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof corner);
  COLORREF no_border = 0xFFFFFFFEu;
  DwmSetWindowAttribute(h, 34, &no_border, sizeof no_border);
  BOOL no_anim = TRUE;
  DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &no_anim, sizeof no_anim);
  if (exclude_capture && !is_cloaked_test()) {
    SetWindowDisplayAffinity(h, WDA_EXCLUDEFROMCAPTURE);
  }
  SetWindowSubclass(h, floating_proc, 1, (DWORD_PTR)wid);
  SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  return 1;
}

void rc_place_window(int32_t wid, int32_t x, int32_t y, int32_t w, int32_t h, int32_t show, int32_t focus) {
  HWND hw = (HWND)mb_app_hwnd_of(wid);
  if (!hw) return;
  apply_test_cloak(hw, wid);
  POINT zero = {0, 0};
  HMONITOR mon = MonitorFromPoint(zero, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi = {sizeof mi};
  GetMonitorInfoW(mon, &mi);
  UINT dpi = monitor_dpi(mon);
  int px = mi.rcWork.left + MulDiv(x, (int)dpi, 96);
  int py = mi.rcWork.top + MulDiv(y, (int)dpi, 96);
  int pw = MulDiv(w, (int)dpi, 96);
  int ph = MulDiv(h, (int)dpi, 96);
  UINT flags = SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : SWP_NOZORDER);
  HWND after = show && (GetWindowLongPtrW(hw, GWL_EXSTYLE) & WS_EX_TOPMOST) ? HWND_TOPMOST : HWND_TOP;
  SetWindowPos(hw, after, px, py, pw, ph, flags);
  if (show && focus) {
    SetForegroundWindow(hw);
    SetFocus(hw);
  }
}

void rc_place_preset(int32_t wid, int32_t preset, int32_t w, int32_t h, int32_t show) {
  HWND hw = (HWND)mb_app_hwnd_of(wid);
  if (!hw) return;
  apply_test_cloak(hw, wid);
  POINT zero = {0, 0};
  HMONITOR mon = MonitorFromPoint(zero, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi = {sizeof mi};
  GetMonitorInfoW(mon, &mi);
  UINT dpi = monitor_dpi(mon);
  int pw = MulDiv(w, (int)dpi, 96);
  int ph = MulDiv(h, (int)dpi, 96);
  RECT wa = mi.rcWork;
  int x = wa.left + ((wa.right - wa.left) - pw) / 2;
  int y = wa.top + ((wa.bottom - wa.top) - ph) / 2;
  if (preset == 0) {
    y = wa.top + MulDiv(20, (int)dpi, 96);
  } else if (preset == 1) {
    y = wa.bottom - ph - MulDiv(32, (int)dpi, 96);
  }
  HWND after = (preset == 2) ? NULL : HWND_TOPMOST;
  UINT flags = (preset == 2 ? SWP_NOZORDER : 0) | SWP_NOACTIVATE | (show ? SWP_SHOWWINDOW : 0);
  SetWindowPos(hw, after, x, y, pw, ph, flags);
  if (show && preset == 2 && !is_cloaked_test()) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hw, 20, &dark, sizeof dark);
    SetForegroundWindow(hw);
  }
}

void rc_hide_window(int32_t wid) {
  HWND hw = (HWND)mb_app_hwnd_of(wid);
  if (hw) ShowWindow(hw, SW_HIDE);
}

void rc_move_window(int32_t wid) {
  HWND hw = (HWND)mb_app_hwnd_of(wid);
  if (hw) PostMessageW(hw, WM_RC_MOVE, 0, 0);
}

void rc_let_close(int32_t wid) {
  HWND hw = (HWND)mb_app_hwnd_of(wid);
  if (hw) SetPropW(hw, L"Recappi.Closing", (HANDLE)1);
}

void rc_invalidate(int32_t wid) {
  HWND hw = (HWND)mb_app_hwnd_of(wid);
  if (hw) InvalidateRect(hw, NULL, FALSE);
}

int32_t rc_snap_window(int32_t wid, moonbit_bytes_t path) {
  int len = Moonbit_array_length(path);
  if (len <= 0) return 0;
  char *utf8 = (char *)malloc((size_t)len + 1);
  if (!utf8) return 0;
  memcpy(utf8, path, (size_t)len);
  utf8[len] = 0;
  wchar_t *wpath = rc_wide(utf8);
  free(utf8);
  int ok = mb_render_snap_win(wid, wpath);
  free(wpath);
  return ok ? 1 : 0;
}

static void ensure_dirs_for_file(const wchar_t *wpath) {
  size_t len = wcslen(wpath);
  wchar_t *tmp = (wchar_t *)malloc(sizeof(wchar_t) * (len + 1));
  if (!tmp) return;
  wcscpy(tmp, wpath);
  for (size_t i = 0; i < len; i++) {
    if (tmp[i] == L'/' || tmp[i] == L'\\') {
      wchar_t saved = tmp[i];
      if (i > 0 && tmp[i - 1] != L':') {
        tmp[i] = 0;
        CreateDirectoryW(tmp, NULL);
        tmp[i] = saved;
      }
    }
  }
  free(tmp);
}

static wchar_t *mb_to_wide(moonbit_bytes_t b) {
  int n = Moonbit_array_length(b);
  if (n <= 0) {
    wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t));
    if (w) w[0] = 0;
    return w;
  }
  char *utf8 = (char *)malloc((size_t)n + 1);
  if (!utf8) return NULL;
  memcpy(utf8, b, (size_t)n);
  utf8[n] = 0;
  wchar_t *w = rc_wide(utf8);
  free(utf8);
  return w;
}

int32_t rc_write_file(moonbit_bytes_t path, moonbit_bytes_t data) {
  int plen = Moonbit_array_length(path);
  int dlen = Moonbit_array_length(data);
  if (plen <= 0) return 0;
  wchar_t *wpath = mb_to_wide(path);
  if (!wpath) return 0;
  ensure_dirs_for_file(wpath);
  FILE *f = _wfopen(wpath, L"wb");
  free(wpath);
  if (!f) return 0;
  size_t written = dlen > 0 ? fwrite(data, 1, (size_t)dlen, f) : 0;
  fclose(f);
  return (written == (size_t)dlen) ? 1 : 0;
}

moonbit_bytes_t rc_args(void) {
  int argc = 0;
  LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (!argv || argc <= 1) {
    if (argv) LocalFree(argv);
    return moonbit_make_bytes(0, 0);
  }
  size_t cap = 256, len = 0;
  char *buf = (char *)malloc(cap);
  buf[0] = 0;
  for (int i = 1; i < argc; i++) {
    int n = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, NULL, 0, NULL, NULL);
    if (n <= 0) continue;
    while (len + (size_t)n + 2 > cap) {
      cap *= 2;
      buf = (char *)realloc(buf, cap);
    }
    if (i > 1) buf[len++] = '\n';
    WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, buf + len, n, NULL, NULL);
    len += (size_t)(n - 1);
  }
  LocalFree(argv);
  moonbit_bytes_t out = rc_bytes(buf, len);
  free(buf);
  return out;
}

moonbit_bytes_t rc_platform_info(void) {
  return rc_text("{\"os\":\"Windows 11\",\"arch\":\"x64\",\"audioBackend\":\"WASAPI Loopback + Capture\"}");
}

double rc_now_ms(void) {
  static LARGE_INTEGER freq;
  LARGE_INTEGER now;
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&now);
  return (double)now.QuadPart * 1000.0 / (double)freq.QuadPart;
}

int64_t rc_epoch_ms(void) {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return (int64_t)((u.QuadPart - 116444736000000000ULL) / 10000ULL);
}

moonbit_bytes_t rc_uuid(void) {
  GUID g;
  if (CoCreateGuid(&g) != S_OK) {
    memset(&g, 0, sizeof g);
  }
  char buf[40];
  snprintf(buf, sizeof buf, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           (unsigned long)g.Data1, (unsigned)g.Data2, (unsigned)g.Data3,
           g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
           g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
  return rc_text(buf);
}

static void get_data_dir_wide(wchar_t *out, size_t cap) {
  wchar_t base[MAX_PATH] = {0};
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) {
    GetTempPathW(MAX_PATH, base);
  }
  _snwprintf(out, cap - 1, L"%ls\\Recappi Mini", base);
  out[cap - 1] = 0;
  CreateDirectoryW(out, NULL);
}

moonbit_bytes_t rc_data_dir(void) {
  wchar_t dir[MAX_PATH * 2];
  get_data_dir_wide(dir, MAX_PATH * 2);
  return rc_utf8(dir);
}

moonbit_bytes_t rc_read_file(moonbit_bytes_t path) {
  wchar_t *wpath = mb_to_wide(path);
  if (!wpath || !wpath[0]) { free(wpath); return moonbit_make_bytes(0, 0); }
  FILE *f = _wfopen(wpath, L"rb");
  free(wpath);
  if (!f) return moonbit_make_bytes(0, 0);
  _fseeki64(f, 0, SEEK_END);
  int64_t sz = _ftelli64(f);
  _fseeki64(f, 0, SEEK_SET);
  if (sz <= 0 || sz > 64LL * 1024 * 1024) {
    fclose(f);
    return moonbit_make_bytes(0, 0);
  }
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)sz, 0);
  size_t got = fread(out, 1, (size_t)sz, f);
  fclose(f);
  if ((int64_t)got != sz) {
    moonbit_decref(out);
    return moonbit_make_bytes(0, 0);
  }
  return out;
}

static int delete_recursive_wide(const wchar_t *wpath) {
  DWORD attr = GetFileAttributesW(wpath);
  if (attr == INVALID_FILE_ATTRIBUTES) return 0;
  if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
    return DeleteFileW(wpath) ? 1 : 0;
  }
  size_t len = wcslen(wpath);
  wchar_t *pat = (wchar_t *)malloc(sizeof(wchar_t) * (len + 4));
  if (!pat) return 0;
  _snwprintf(pat, len + 3, L"%ls\\*", wpath);
  pat[len + 2] = 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  free(pat);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
      size_t clen = len + wcslen(fd.cFileName) + 2;
      wchar_t *child = (wchar_t *)malloc(sizeof(wchar_t) * clen);
      if (child) {
        _snwprintf(child, clen, L"%ls\\%ls", wpath, fd.cFileName);
        delete_recursive_wide(child);
        free(child);
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  return RemoveDirectoryW(wpath) ? 1 : 0;
}

int32_t rc_delete_file(moonbit_bytes_t path) {
  wchar_t *wpath = mb_to_wide(path);
  if (!wpath || !wpath[0]) { free(wpath); return 0; }
  int ok = delete_recursive_wide(wpath);
  free(wpath);
  return ok;
}

moonbit_bytes_t rc_list_dir(moonbit_bytes_t path) {
  wchar_t *wpath = mb_to_wide(path);
  if (!wpath || !wpath[0]) { free(wpath); return moonbit_make_bytes(0, 0); }
  size_t len = wcslen(wpath);
  wchar_t *pat = (wchar_t *)malloc(sizeof(wchar_t) * (len + 4));
  if (!pat) { free(wpath); return moonbit_make_bytes(0, 0); }
  _snwprintf(pat, len + 3, L"%ls\\*", wpath);
  pat[len + 2] = 0;
  free(wpath);

  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  free(pat);
  if (h == INVALID_HANDLE_VALUE) return moonbit_make_bytes(0, 0);

  size_t cap = 256, out_len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) { FindClose(h); return moonbit_make_bytes(0, 0); }
  int count = 0;
  do {
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
    int n = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, NULL, 0, NULL, NULL);
    if (n <= 1) continue;
    while (out_len + (size_t)n + 2 > cap) {
      cap *= 2;
      buf = (char *)realloc(buf, cap);
    }
    if (count > 0) buf[out_len++] = '\n';
    WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, buf + out_len, n, NULL, NULL);
    out_len += (size_t)(n - 1);
    count++;
  } while (FindNextFileW(h, &fd));
  FindClose(h);

  moonbit_bytes_t res = rc_bytes(buf, out_len);
  free(buf);
  return res;
}

int64_t rc_file_size(moonbit_bytes_t path) {
  wchar_t *wpath = mb_to_wide(path);
  if (!wpath || !wpath[0]) { free(wpath); return -1; }
  WIN32_FILE_ATTRIBUTE_DATA fad;
  int ok = GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad);
  free(wpath);
  if (!ok) return -1;
  ULARGE_INTEGER u;
  u.LowPart = fad.nFileSizeLow;
  u.HighPart = fad.nFileSizeHigh;
  return (int64_t)u.QuadPart;
}

void rc_open_url(moonbit_bytes_t url) {
  if (is_headless()) return;
  wchar_t *wu = mb_to_wide(url);
  if (wu && wu[0]) ShellExecuteW(NULL, L"open", wu, NULL, NULL, SW_SHOWNORMAL);
  free(wu);
}

void rc_reveal_path(moonbit_bytes_t path) {
  if (is_headless()) return;
  wchar_t *wp = mb_to_wide(path);
  if (wp && wp[0]) {
    size_t len = wcslen(wp) + 16;
    wchar_t *arg = (wchar_t *)malloc(sizeof(wchar_t) * len);
    if (arg) {
      _snwprintf(arg, len, L"/select,\"%ls\"", wp);
      ShellExecuteW(NULL, L"open", L"explorer.exe", arg, NULL, SW_SHOWNORMAL);
      free(arg);
    }
  }
  free(wp);
}

void rc_copy_text(moonbit_bytes_t text) {
  if (is_headless()) return;
  wchar_t *wt = mb_to_wide(text);
  if (!wt) return;
  size_t bytes = (wcslen(wt) + 1) * sizeof(wchar_t);
  if (OpenClipboard(NULL)) {
    EmptyClipboard();
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
      void *dst = GlobalLock(hg);
      if (dst) {
        memcpy(dst, wt, bytes);
        GlobalUnlock(hg);
        SetClipboardData(CF_UNICODETEXT, hg);
      } else {
        GlobalFree(hg);
      }
    }
    CloseClipboard();
  }
  free(wt);
}

static void secret_path_wide(moonbit_bytes_t key, wchar_t *out, size_t cap) {
  wchar_t dir[MAX_PATH * 2];
  get_data_dir_wide(dir, MAX_PATH * 2);
  wchar_t sdir[MAX_PATH * 2];
  _snwprintf(sdir, MAX_PATH * 2 - 1, L"%ls\\pion-secrets", dir);
  sdir[MAX_PATH * 2 - 1] = 0;
  CreateDirectoryW(sdir, NULL);
  wchar_t *wk = mb_to_wide(key);
  if (wk) {
    for (wchar_t *p = wk; *p; p++) {
      if (*p == L'\\' || *p == L'/' || *p == L':' || *p == L'*' || *p == L'?' || *p == L'"') *p = L'_';
    }
  }
  _snwprintf(out, cap - 1, L"%ls\\%ls.dpapi", sdir, (wk && wk[0]) ? wk : L"default");
  out[cap - 1] = 0;
  free(wk);
}

moonbit_bytes_t rc_secret_get(moonbit_bytes_t key) {
  if (is_headless()) return moonbit_make_bytes(0, 0);
  wchar_t sp[MAX_PATH * 2];
  secret_path_wide(key, sp, MAX_PATH * 2);
  FILE *f = _wfopen(sp, L"rb");
  if (!f) return moonbit_make_bytes(0, 0);
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0 || sz > 1024 * 1024) { fclose(f); return moonbit_make_bytes(0, 0); }
  BYTE *raw = (BYTE *)malloc((size_t)sz);
  if (!raw) { fclose(f); return moonbit_make_bytes(0, 0); }
  fread(raw, 1, (size_t)sz, f);
  fclose(f);

  DATA_BLOB in_b = {(DWORD)sz, raw};
  DATA_BLOB out_b = {0, NULL};
  moonbit_bytes_t res = moonbit_make_bytes(0, 0);
  if (CryptUnprotectData(&in_b, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out_b)) {
    res = rc_bytes(out_b.pbData, out_b.cbData);
    LocalFree(out_b.pbData);
  }
  free(raw);
  return res;
}

int32_t rc_secret_set(moonbit_bytes_t key, moonbit_bytes_t val) {
  if (is_headless()) return 1;
  wchar_t sp[MAX_PATH * 2];
  secret_path_wide(key, sp, MAX_PATH * 2);
  DATA_BLOB in_b = {(DWORD)Moonbit_array_length(val), (BYTE *)val};
  DATA_BLOB out_b = {0, NULL};
  if (!CryptProtectData(&in_b, L"Recappi", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &out_b)) {
    return 0;
  }
  FILE *f = _wfopen(sp, L"wb");
  int ok = 0;
  if (f) {
    ok = (fwrite(out_b.pbData, 1, out_b.cbData, f) == out_b.cbData) ? 1 : 0;
    fclose(f);
  }
  LocalFree(out_b.pbData);
  return ok;
}

void rc_secret_del(moonbit_bytes_t key) {
  if (is_headless()) return;
  wchar_t sp[MAX_PATH * 2];
  secret_path_wide(key, sp, MAX_PATH * 2);
  DeleteFileW(sp);
}
