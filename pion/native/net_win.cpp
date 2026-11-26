#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <string>
#include <vector>
#include "moonbit.h"

extern "C" void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

namespace {

static std::string mb_to_str(moonbit_bytes_t b) {
  int n = Moonbit_array_length(b);
  if (n <= 0) return "";
  return std::string(reinterpret_cast<const char *>(b), (size_t)n);
}

static std::wstring utf8_to_wide(const std::string &s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

static std::string wide_to_utf8(const wchar_t *w) {
  if (!w || !*w) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (n <= 1) return "";
  std::string s((size_t)(n - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n - 1, NULL, NULL);
  return s;
}

static std::string json_escape(const std::string &in) {
  std::string out;
  out.reserve(in.size() + 16);
  for (unsigned char c : in) {
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if (c < 0x20) {
      char buf[8];
      snprintf(buf, sizeof buf, "\\u%04x", (unsigned)c);
      out += buf;
    } else {
      out.push_back((char)c);
    }
  }
  return out;
}

static void post_http(int32_t id, int status, const std::string &body, const std::string &auth_token, const std::string &err) {
  std::string s = "{\"do\":\"http\",\"id\":" + std::to_string(id) +
                  ",\"status\":" + std::to_string(status) +
                  ",\"body\":\"" + json_escape(body) +
                  "\",\"auth_token\":\"" + json_escape(auth_token) +
                  "\",\"error\":\"" + json_escape(err) + "\"}";
  mb_post("rc", s.data(), s.size(), NULL, 0);
}

static void post_sse(int32_t id, const std::string &ev, const std::string &data) {
  std::string s = "{\"do\":\"sse\",\"id\":" + std::to_string(id) +
                  ",\"event\":\"" + json_escape(ev) +
                  "\",\"data\":\"" + json_escape(data) + "\"}";
  mb_post("rc", s.data(), s.size(), NULL, 0);
}

static void post_sse_end(int32_t id, int status, const std::string &err) {
  std::string s = "{\"do\":\"sse_end\",\"id\":" + std::to_string(id) +
                  ",\"status\":" + std::to_string(status) +
                  ",\"error\":\"" + json_escape(err) + "\"}";
  mb_post("rc", s.data(), s.size(), NULL, 0);
}

struct ParsedUrl {
  bool ok = false;
  bool secure = true;
  INTERNET_PORT port = 443;
  std::wstring host;
  std::wstring path;
};

static ParsedUrl crack_url(const std::string &url_utf8) {
  ParsedUrl r;
  std::wstring wu = utf8_to_wide(url_utf8);
  URL_COMPONENTS uc;
  memset(&uc, 0, sizeof uc);
  uc.dwStructSize = sizeof uc;
  wchar_t host[256] = {0};
  wchar_t path[2048] = {0};
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 2048;
  if (!WinHttpCrackUrl(wu.c_str(), (DWORD)wu.size(), 0, &uc)) return r;
  r.ok = true;
  r.secure = (uc.nScheme == INTERNET_SCHEME_HTTPS || url_utf8.rfind("wss://", 0) == 0);
  r.port = uc.nPort ? uc.nPort : (r.secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT);
  r.host = host;
  r.path = path[0] ? path : L"/";
  return r;
}

struct HttpJob {
  int32_t req_id = 0;
  std::string method;
  std::string url;
  std::string token;
  std::string body;
  std::string accept;
  std::string save_path;
  std::string slice_file;
  int64_t slice_offset = 0;
  int64_t slice_length = 0;
};

static DWORD WINAPI http_worker(LPVOID arg) {
  HttpJob *job = reinterpret_cast<HttpJob *>(arg);
  ParsedUrl u = crack_url(job->url);
  bool is_sse = (job->accept == "text/event-stream");
  if (!u.ok) {
    if (is_sse) post_sse_end(job->req_id, 0, "Invalid URL");
    else post_http(job->req_id, 0, "", "", "Invalid URL");
    delete job;
    return 0;
  }

  HINTERNET hSess = WinHttpOpen(L"RecappiMini-Pion/0.2", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  HINTERNET hConn = hSess ? WinHttpConnect(hSess, u.host.c_str(), u.port, 0) : NULL;
  std::wstring wmethod = utf8_to_wide(job->method.empty() ? "GET" : job->method);
  DWORD flags = u.secure ? WINHTTP_FLAG_SECURE : 0;
  HINTERNET hReq = hConn ? WinHttpOpenRequest(hConn, wmethod.c_str(), u.path.c_str(), NULL,
                                              WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags) : NULL;

  std::vector<uint8_t> payload;
  if (!job->slice_file.empty()) {
    std::wstring wfp = utf8_to_wide(job->slice_file);
    FILE *f = _wfopen(wfp.c_str(), L"rb");
    if (f) {
      _fseeki64(f, job->slice_offset, SEEK_SET);
      payload.resize((size_t)(job->slice_length > 0 ? job->slice_length : 0));
      if (!payload.empty()) {
        size_t got = fread(payload.data(), 1, payload.size(), f);
        payload.resize(got);
      }
      fclose(f);
    }
  } else if (!job->body.empty()) {
    payload.assign(job->body.begin(), job->body.end());
  }

  if (!hReq) {
    if (is_sse) post_sse_end(job->req_id, 0, "WinHttpOpenRequest failed");
    else post_http(job->req_id, 0, "", "", "WinHttpOpenRequest failed");
    if (hConn) WinHttpCloseHandle(hConn);
    if (hSess) WinHttpCloseHandle(hSess);
    delete job;
    return 0;
  }

  WinHttpSetTimeouts(hReq, 10000, 15000, 60000, 120000);
  std::wstring headers;
  headers += L"Accept: " + utf8_to_wide(job->accept.empty() ? "application/json" : job->accept) + L"\r\n";
  if (!job->token.empty()) headers += L"Authorization: Bearer " + utf8_to_wide(job->token) + L"\r\n";
  if (!job->slice_file.empty()) headers += L"Content-Type: application/octet-stream\r\n";
  else if (!job->body.empty()) headers += L"Content-Type: application/json\r\n";

  BOOL ok = WinHttpSendRequest(hReq, headers.c_str(), (DWORD)headers.size(),
                               payload.empty() ? WINHTTP_NO_REQUEST_DATA : payload.data(),
                               (DWORD)payload.size(), (DWORD)payload.size(), 0) &&
            WinHttpReceiveResponse(hReq, NULL);

  if (!ok) {
    char eb[64];
    snprintf(eb, sizeof eb, "WinHTTP error %lu", (unsigned long)GetLastError());
    if (is_sse) post_sse_end(job->req_id, 0, eb);
    else post_http(job->req_id, 0, "", "", eb);
    WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
    delete job;
    return 0;
  }

  DWORD status = 0, st_len = sizeof status;
  WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                      WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_len, WINHTTP_NO_HEADER_INDEX);

  wchar_t auth_hdr[512] = {0};
  DWORD ah_len = sizeof auth_hdr;
  std::string renewed;
  if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CUSTOM, L"set-auth-token", auth_hdr, &ah_len, WINHTTP_NO_HEADER_INDEX)) {
    renewed = wide_to_utf8(auth_hdr);
  }

  if (is_sse) {
    std::string line_buf;
    std::string ev_name = "message";
    std::string ev_data;
    auto flush_line = [&](const std::string &ln) {
      if (ln.empty()) {
        if (!ev_data.empty()) {
          if (!ev_data.empty() && ev_data.back() == '\n') ev_data.pop_back();
          post_sse(job->req_id, ev_name, ev_data);
          ev_data.clear();
          ev_name = "message";
        }
        return;
      }
      if (ln[0] == ':') return;
      size_t c = ln.find(':');
      std::string f = (c == std::string::npos) ? ln : ln.substr(0, c);
      std::string v = (c == std::string::npos) ? "" : ln.substr(c + 1);
      if (!v.empty() && v[0] == ' ') v.erase(0, 1);
      if (f == "event") ev_name = v;
      else if (f == "data") { ev_data += v; ev_data.push_back('\n'); }
    };
    char chunk[4096];
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
      DWORD to_read = avail < sizeof(chunk) ? avail : (DWORD)sizeof(chunk);
      DWORD got = 0;
      if (!WinHttpReadData(hReq, chunk, to_read, &got) || got == 0) break;
      for (DWORD i = 0; i < got; i++) {
        char ch = chunk[i];
        if (ch == '\r') continue;
        if (ch == '\n') { flush_line(line_buf); line_buf.clear(); }
        else line_buf.push_back(ch);
      }
    }
    if (!line_buf.empty()) flush_line(line_buf);
    flush_line("");
    post_sse_end(job->req_id, (int)status, "");
  } else if (!job->save_path.empty() && status >= 200 && status < 300) {
    std::wstring wsp = utf8_to_wide(job->save_path);
    FILE *out = _wfopen(wsp.c_str(), L"wb");
    char chunk[16384];
    DWORD avail = 0;
    while (out && WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
      DWORD to_read = avail < sizeof(chunk) ? avail : (DWORD)sizeof(chunk);
      DWORD got = 0;
      if (!WinHttpReadData(hReq, chunk, to_read, &got) || got == 0) break;
      fwrite(chunk, 1, got, out);
    }
    if (out) fclose(out);
    post_http(job->req_id, (int)status, out ? job->save_path : "", renewed, out ? "" : "Cannot save file");
  } else {
    std::string resp_body;
    char chunk[8192];
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
      DWORD to_read = avail < sizeof(chunk) ? avail : (DWORD)sizeof(chunk);
      DWORD got = 0;
      if (!WinHttpReadData(hReq, chunk, to_read, &got) || got == 0) break;
      resp_body.append(chunk, got);
    }
    post_http(job->req_id, (int)status, resp_body, renewed, "");
  }

  WinHttpCloseHandle(hReq);
  WinHttpCloseHandle(hConn);
  WinHttpCloseHandle(hSess);
  delete job;
  return 0;
}

struct WsState {
  HINTERNET sess = NULL;
  HINTERNET conn = NULL;
  HINTERNET ws = NULL;
  HANDLE thread = NULL;
  SRWLOCK send_lock = SRWLOCK_INIT;
  std::atomic<int> open{0};
};
static WsState W;

static DWORD WINAPI ws_recv_thread(LPVOID) {
  std::string msg;
  char buf[8192];
  while (W.open.load() && W.ws) {
    DWORD got = 0;
    WINHTTP_WEB_SOCKET_BUFFER_TYPE btype = WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE;
    DWORD err = WinHttpWebSocketReceive(W.ws, buf, sizeof buf, &got, &btype);
    if (err != NO_ERROR || btype == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) break;
    if (btype == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE || btype == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
      msg.append(buf, got);
      if (btype == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) {
        std::string ev = "{\"do\":\"ws_msg\",\"text\":\"" + json_escape(msg) + "\"}";
        mb_post("rc", ev.data(), ev.size(), NULL, 0);
        msg.clear();
      }
    }
  }
  W.open.store(0);
  const char *cl = "{\"do\":\"ws_status\",\"state\":\"closed\",\"error\":\"\"}";
  mb_post("rc", cl, strlen(cl), NULL, 0);
  return 0;
}

}  // namespace

extern "C" {

void rc_http_req(int32_t req_id, moonbit_bytes_t method, moonbit_bytes_t url, moonbit_bytes_t token,
                 moonbit_bytes_t body, moonbit_bytes_t accept, moonbit_bytes_t save_path) {
  HttpJob *j = new HttpJob();
  j->req_id = req_id;
  j->method = mb_to_str(method);
  j->url = mb_to_str(url);
  j->token = mb_to_str(token);
  j->body = mb_to_str(body);
  j->accept = mb_to_str(accept);
  j->save_path = mb_to_str(save_path);
  HANDLE t = CreateThread(NULL, 0, http_worker, j, 0, NULL);
  if (t) CloseHandle(t);
  else { post_http(req_id, 0, "", "", "CreateThread failed"); delete j; }
}

void rc_http_put_slice(int32_t req_id, moonbit_bytes_t url, moonbit_bytes_t token,
                       moonbit_bytes_t file_path, int64_t offset, int64_t length) {
  HttpJob *j = new HttpJob();
  j->req_id = req_id;
  j->method = "PUT";
  j->url = mb_to_str(url);
  j->token = mb_to_str(token);
  j->slice_file = mb_to_str(file_path);
  j->slice_offset = offset;
  j->slice_length = length;
  HANDLE t = CreateThread(NULL, 0, http_worker, j, 0, NULL);
  if (t) CloseHandle(t);
  else { post_http(req_id, 0, "", "", "CreateThread failed"); delete j; }
}

void rc_ws_close(void) {
  W.open.store(0);
  if (W.ws) {
    WinHttpWebSocketClose(W.ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
    WinHttpCloseHandle(W.ws);
    W.ws = NULL;
  }
  if (W.thread) {
    WaitForSingleObject(W.thread, 1500);
    CloseHandle(W.thread);
    W.thread = NULL;
  }
  if (W.conn) { WinHttpCloseHandle(W.conn); W.conn = NULL; }
  if (W.sess) { WinHttpCloseHandle(W.sess); W.sess = NULL; }
}

int32_t rc_ws_connect(moonbit_bytes_t url, moonbit_bytes_t auth_header, moonbit_bytes_t origin) {
  rc_ws_close();
  std::string raw = mb_to_str(url);
  std::string http_url = raw;
  if (http_url.rfind("wss://", 0) == 0) http_url.replace(0, 6, "https://");
  else if (http_url.rfind("ws://", 0) == 0) http_url.replace(0, 5, "http://");
  ParsedUrl u = crack_url(http_url);
  if (!u.ok) return 0;

  W.sess = WinHttpOpen(L"RecappiMini-Pion/0.2", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
  W.conn = W.sess ? WinHttpConnect(W.sess, u.host.c_str(), u.port, 0) : NULL;
  HINTERNET req = W.conn ? WinHttpOpenRequest(W.conn, L"GET", u.path.c_str(), NULL, WINHTTP_NO_REFERER,
                                              WINHTTP_DEFAULT_ACCEPT_TYPES, u.secure ? WINHTTP_FLAG_SECURE : 0) : NULL;
  if (!req) { rc_ws_close(); return 0; }
  WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0);
  std::wstring hdrs;
  std::string auth = mb_to_str(auth_header);
  std::string orig = mb_to_str(origin);
  if (!auth.empty()) hdrs += L"Authorization: " + utf8_to_wide(auth) + L"\r\n";
  if (!orig.empty()) hdrs += L"Origin: " + utf8_to_wide(orig) + L"\r\n";
  BOOL ok = WinHttpSendRequest(req, hdrs.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdrs.c_str(),
                               (DWORD)hdrs.size(), NULL, 0, 0, 0) &&
            WinHttpReceiveResponse(req, NULL);
  if (!ok) { WinHttpCloseHandle(req); rc_ws_close(); return 0; }
  W.ws = WinHttpWebSocketCompleteUpgrade(req, 0);
  WinHttpCloseHandle(req);
  if (!W.ws) { rc_ws_close(); return 0; }

  W.open.store(1);
  const char *live = "{\"do\":\"ws_status\",\"state\":\"live\",\"error\":\"\"}";
  mb_post("rc", live, strlen(live), NULL, 0);
  W.thread = CreateThread(NULL, 0, ws_recv_thread, NULL, 0, NULL);
  return 1;
}

int32_t rc_ws_send_cstr(const char *utf8) {
  if (!utf8 || !W.open.load() || !W.ws) return 0;
  AcquireSRWLockExclusive(&W.send_lock);
  DWORD r = WinHttpWebSocketSend(W.ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                 (PVOID)utf8, (DWORD)strlen(utf8));
  ReleaseSRWLockExclusive(&W.send_lock);
  return r == NO_ERROR ? 1 : 0;
}

int32_t rc_ws_send(moonbit_bytes_t text) {
  std::string s = mb_to_str(text);
  return rc_ws_send_cstr(s.c_str());
}

moonbit_bytes_t rc_http_probe(moonbit_bytes_t url) {
  ParsedUrl u = crack_url(mb_to_str(url));
  if (!u.ok) {
    const char *e = "{\"ok\":false,\"status\":0,\"error\":\"invalid url\"}";
    moonbit_bytes_t b = moonbit_make_bytes((int)strlen(e), 0);
    memcpy(b, e, strlen(e));
    return b;
  }
  HINTERNET hSess = WinHttpOpen(L"RecappiMini-Pion/0.2", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
  HINTERNET hConn = hSess ? WinHttpConnect(hSess, u.host.c_str(), u.port, 0) : NULL;
  HINTERNET hReq = hConn ? WinHttpOpenRequest(hConn, L"GET", u.path.c_str(), NULL, WINHTTP_NO_REFERER,
                                              WINHTTP_DEFAULT_ACCEPT_TYPES, u.secure ? WINHTTP_FLAG_SECURE : 0) : NULL;
  DWORD status = 0, st_len = sizeof status;
  size_t total = 0;
  std::string err;
  if (hReq && WinHttpSetTimeouts(hReq, 8000, 10000, 10000, 12000) &&
      WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0) &&
      WinHttpReceiveResponse(hReq, NULL)) {
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_len, WINHTTP_NO_HEADER_INDEX);
    char buf[4096];
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
      DWORD got = 0;
      DWORD to_read = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
      if (!WinHttpReadData(hReq, buf, to_read, &got) || got == 0) break;
      total += got;
    }
  } else {
    char eb[64];
    snprintf(eb, sizeof eb, "WinHTTP error %lu", (unsigned long)GetLastError());
    err = eb;
  }
  if (hReq) WinHttpCloseHandle(hReq);
  if (hConn) WinHttpCloseHandle(hConn);
  if (hSess) WinHttpCloseHandle(hSess);

  char out[256];
  snprintf(out, sizeof out, "{\"ok\":%s,\"status\":%lu,\"bytes\":%llu,\"error\":\"%s\"}",
           status > 0 ? "true" : "false", (unsigned long)status, (unsigned long long)total, err.c_str());
  moonbit_bytes_t b = moonbit_make_bytes((int)strlen(out), 0);
  memcpy(b, out, strlen(out));
  return b;
}

}  // extern "C"
