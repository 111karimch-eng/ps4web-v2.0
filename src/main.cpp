// SPDX-License-Identifier: AGPL-3.0-only
// ps4web: local web viewer for PS4 Remote Play (view only, no input forwarded).
// Written, NOT yet compiled or tested on Windows.
#include <atomic>
#include <cstdarg>
#include <ctime>
#include <exception>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "bridge.h"
#include "civetweb.h"
#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#endif

static const int kPort = 8765;
static FILE* gLog = nullptr;
static std::string logPath();
static void logf(const char* fmt, ...) {
  char buf[1024]; va_list a; va_start(a, fmt); vsnprintf(buf, sizeof buf, fmt, a); va_end(a);
  time_t t = time(nullptr); char ts[32]; strftime(ts, sizeof ts, "%H:%M:%S", localtime(&t));
  printf("[%s] %s\n", ts, buf); fflush(stdout);
  if (gLog) { fprintf(gLog, "[%s] %s\n", ts, buf); fflush(gLog); }
}
static void pauseOnError() {
#ifdef _WIN32
  printf("\nPress Enter to close..."); fflush(stdout); getchar();
#endif
}
static const size_t kMaxQueue = 24;  // ~0.8 s of video at 30 fps; beyond that we drop to the next keyframe

// ---------------- config (registration keys), encrypted with Windows DPAPI ----------------
static std::string configPath() {
#ifdef _WIN32
  const char* a = getenv("APPDATA");
  std::string dir = std::string(a ? a : ".") + "\\ps4web";
  CreateDirectoryA(dir.c_str(), nullptr);
  return dir + "\\console.bin";
#else
  return "console.bin";
#endif
}
static std::string logPath() {
#ifdef _WIN32
  std::string c = configPath(); return c.substr(0, c.find_last_of("\\")) + "\\ps4web.log";
#else
  return "ps4web.log";
#endif
}
static std::string toHex(const uint8_t* d, size_t n) {
  static const char* h = "0123456789abcdef"; std::string s;
  for (size_t i = 0; i < n; i++) { s += h[d[i] >> 4]; s += h[d[i] & 15]; }
  return s;
}
static bool fromHex(const std::string& s, uint8_t* out, size_t n) {
  if (s.size() != n * 2) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned v; if (sscanf(s.c_str() + i * 2, "%2x", &v) != 1) return false; out[i] = (uint8_t)v;
  }
  return true;
}
struct Config { std::string host; uint8_t key[16]{}, morning[16]{}; bool valid = false; };

static bool saveConfig(const Config& c) {
  std::string plain = c.host + "\n" + toHex(c.key, 16) + "\n" + toHex(c.morning, 16) + "\n";
  std::vector<uint8_t> out;
#ifdef _WIN32
  DATA_BLOB in{(DWORD)plain.size(), (BYTE*)plain.data()}, enc{};
  if (!CryptProtectData(&in, L"ps4web", nullptr, nullptr, nullptr, 0, &enc)) return false;
  out.assign(enc.pbData, enc.pbData + enc.cbData); LocalFree(enc.pbData);
#else
  out.assign(plain.begin(), plain.end());  // dev builds only; Windows build is encrypted
#endif
  FILE* f = fopen(configPath().c_str(), "wb"); if (!f) return false;
  fwrite(out.data(), 1, out.size(), f); fclose(f); return true;
}
static Config loadConfig() {
  Config c; FILE* f = fopen(configPath().c_str(), "rb"); if (!f) return c;
  std::vector<uint8_t> raw; uint8_t b[4096]; size_t n;
  while ((n = fread(b, 1, sizeof b, f)) > 0) raw.insert(raw.end(), b, b + n);
  fclose(f);
  std::string plain;
#ifdef _WIN32
  DATA_BLOB in{(DWORD)raw.size(), raw.data()}, dec{};
  if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, 0, &dec)) return c;
  plain.assign((char*)dec.pbData, dec.cbData); LocalFree(dec.pbData);
#else
  plain.assign(raw.begin(), raw.end());
#endif
  size_t a = plain.find('\n'), bpos = plain.find('\n', a + 1), cpos = plain.find('\n', bpos + 1);
  if (a == std::string::npos || bpos == std::string::npos || cpos == std::string::npos) return c;
  c.host = plain.substr(0, a);
  c.valid = fromHex(plain.substr(a + 1, bpos - a - 1), c.key, 16) && fromHex(plain.substr(bpos + 1, cpos - bpos - 1), c.morning, 16);
  return c;
}
static bool b64decode8(const std::string& s, uint8_t out[8]) {
  static const std::string t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::vector<uint8_t> v; unsigned acc = 0; int bits = 0;
  for (char ch : s) {
    if (ch == '=') break; size_t i = t.find(ch); if (i == std::string::npos) return false;
    acc = (acc << 6) | (unsigned)i; bits += 6;
    if (bits >= 8) { bits -= 8; v.push_back((acc >> bits) & 0xff); }
  }
  if (v.size() < 8) return false; memcpy(out, v.data(), 8); return true;
}

// ---------------- outgoing message queue (decouples Chiaki threads from slow browsers) ----------------
struct Msg { std::vector<uint8_t> data; bool text = false, video = false, key = false; };
static std::deque<Msg> gQ; static std::mutex gQm; static std::condition_variable gQcv;
static bool gWaitKey = false; static std::atomic<bool> gQuit{false};
static std::set<mg_connection*> gClients; static std::mutex gCm;

static bool hasKeyframe(const uint8_t* d, size_t n) {
  for (size_t i = 0; i + 4 < n; i++)
    if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 && (d[i + 3] & 0x1f) == 5) return true;
  return false;
}
static void enqueue(Msg&& m) {
  std::lock_guard<std::mutex> l(gQm);
  if (m.video) {
    if (gWaitKey && !m.key) return;
    if (m.key) gWaitKey = false;
    if (gQ.size() >= kMaxQueue) {  // browser can't keep up: drop queued video, resume at next keyframe
      std::deque<Msg> keep; for (auto& x : gQ) if (!x.video) keep.push_back(std::move(x));
      gQ.swap(keep);
      if (!m.key) { gWaitKey = true; return; }
    }
  } else if (!m.text && gQ.size() > kMaxQueue * 4) return;
  gQ.push_back(std::move(m)); gQcv.notify_one();
}
static void sendText(const std::string& s) { Msg m; m.text = true; m.data.assign(s.begin(), s.end()); enqueue(std::move(m)); }
static void sendState(const std::string& st, std::string msg) {
  for (auto& ch : msg) if (ch == '"' || ch == '\\' || ch == '\n') ch = '\'';
  sendText("{\"t\":\"state\",\"state\":\"" + st + "\",\"msg\":\"" + msg + "\"}");
}
static void senderThread() {
  while (!gQuit) {
    Msg m;
    { std::unique_lock<std::mutex> l(gQm); gQcv.wait_for(l, std::chrono::milliseconds(200), [] { return !gQ.empty() || gQuit; });
      if (gQ.empty()) continue; m = std::move(gQ.front()); gQ.pop_front(); }
    std::lock_guard<std::mutex> l(gCm);
    for (auto* c : gClients)
      mg_websocket_write(c, m.text ? MG_WEBSOCKET_OPCODE_TEXT : MG_WEBSOCKET_OPCODE_BINARY, (const char*)m.data.data(), m.data.size());
  }
}

// ---------------- websocket handlers ----------------
static Bridge* gBridge; static Config gCfg;
static std::string jsonStr(const std::string& s, const std::string& key) {  // minimal {"key":"value"} reader
  size_t k = s.find("\"" + key + "\":\""); if (k == std::string::npos) return "";
  k += key.size() + 4; size_t e = s.find('"', k); return e == std::string::npos ? "" : s.substr(k, e - k);
}
static void handleCommand(const std::string& cmd) {
  std::thread([cmd] { try {
    if (cmd.find("\"register\"") != std::string::npos) {
      std::string host = jsonStr(cmd, "host"), pin = jsonStr(cmd, "pin"), acct = jsonStr(cmd, "account");
      uint8_t id[8];
      if (host.empty() || pin.size() != 8 || !b64decode8(acct, id)) { sendState("error", "Check the IP, the 8-digit code and the AccountID."); return; }
      logf("Registering with %s ...", host.c_str());
      sendState("registering", "Registering with PS4...");
      Config c; c.host = host; std::string err;
      if (!Bridge::registerConsole(host, (uint32_t)strtoul(pin.c_str(), nullptr, 10), id, c.key, c.morning, err)) { logf("Registration failed: %s", err.c_str()); sendState("error", err); return; }
      logf("Registration OK, saving keys");
      c.valid = true; if (!saveConfig(c)) { logf("Saving keys FAILED"); sendState("error", "Could not save keys"); return; }
      gCfg = c; logf("Keys saved to %s", configPath().c_str()); sendState("idle", "Registered. Press Connect.");
    } else if (cmd.find("\"connect\"") != std::string::npos) {
      if (!gCfg.valid) { sendState("error", "No PS4 registered yet. Run: ps4web register <ip> <pin> <accountId>"); return; }
      if (gBridge->running()) gBridge->stop();
      { std::lock_guard<std::mutex> l(gQm); gWaitKey = false; }
      std::string err; logf("Starting stream from %s", gCfg.host.c_str());
      if (!gBridge->start(gCfg.host, gCfg.key, gCfg.morning, err)) { logf("Start failed: %s", err.c_str()); sendState("error", err); }
    } else if (cmd.find("\"disconnect\"") != std::string::npos) {
      gBridge->stop(); sendState("disconnected", "Disconnected");
    }
  } catch (const std::exception& e) { logf("ERROR in command: %s", e.what()); sendState("error", std::string("Internal error: ") + e.what()); }
    catch (...) { logf("ERROR in command (unknown)"); sendState("error", "Internal error"); } }).detach();
}
static int wsConnect(const mg_connection* c, void*) {  // reject cross-site pages talking to localhost
  const char* o = mg_get_header(c, "Origin");
  if (!o) return 0;
  std::string s(o), a = "http://127.0.0.1:" + std::to_string(kPort), b = "http://localhost:" + std::to_string(kPort);
  return (s == a || s == b) ? 0 : 1;
}
static void wsReady(mg_connection* c, void*) {
  { std::lock_guard<std::mutex> l(gCm); gClients.insert(c); }
  std::string s = gCfg.valid ? "{\"t\":\"state\",\"state\":\"idle\",\"msg\":\"Ready\"}"
                             : "{\"t\":\"state\",\"state\":\"error\",\"msg\":\"No PS4 registered yet\"}";
  std::lock_guard<std::mutex> l(gCm); mg_websocket_write(c, MG_WEBSOCKET_OPCODE_TEXT, s.data(), s.size());
}
static int wsData(mg_connection*, int flags, char* data, size_t len, void*) {
  if ((flags & 0xf) == MG_WEBSOCKET_OPCODE_TEXT && std::string(data, len).find("\"ping\"") == std::string::npos) handleCommand(std::string(data, len));
  return 1;
}
static void wsClose(const mg_connection* c, void*) { std::lock_guard<std::mutex> l(gCm); gClients.erase(const_cast<mg_connection*>(c)); }

static std::string exeDir() {
#ifdef _WIN32
  char p[MAX_PATH]; GetModuleFileNameA(nullptr, p, MAX_PATH); std::string s(p); return s.substr(0, s.find_last_of("\\/"));
#else
  return ".";
#endif
}

int main(int argc, char** argv) {
  gLog = fopen(logPath().c_str(), "a");
  logf("ps4web starting (log: %s)", logPath().c_str());
  std::set_terminate([] { logf("FATAL: unhandled C++ exception"); pauseOnError(); abort(); });
#ifdef _WIN32
  SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* e) -> LONG {
    logf("FATAL: crash, code 0x%08lx at %p", e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    return EXCEPTION_EXECUTE_HANDLER; });
#endif
  Bridge bridge; gBridge = &bridge;
  if (argc >= 5 && std::string(argv[1]) == "register") {
    uint8_t id[8]; if (!b64decode8(argv[4], id)) { fprintf(stderr, "AccountID must be base64 (8 bytes)\n"); return 2; }
    Config c; c.host = argv[2]; std::string err;
    if (!Bridge::registerConsole(c.host, (uint32_t)strtoul(argv[3], nullptr, 10), id, c.key, c.morning, err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
    c.valid = true; if (!saveConfig(c)) { fprintf(stderr, "Could not save keys\n"); return 1; }
    printf("Registered. Keys saved (encrypted) to %s\n", configPath().c_str()); return 0;
  }
  gCfg = loadConfig();
  BridgeCallbacks cb;
  cb.onVideo = [](const uint8_t* d, size_t n) { Msg m; m.video = true; m.key = hasKeyframe(d, n); m.data.reserve(n + 1); m.data.push_back(1); m.data.insert(m.data.end(), d, d + n); enqueue(std::move(m)); };
  cb.onAudioHeader = [](int ch, int rate, int fs) { Msg m; m.data = {2, (uint8_t)ch, (uint8_t)(rate >> 16), (uint8_t)(rate >> 8), (uint8_t)rate, (uint8_t)(fs >> 8), (uint8_t)fs}; enqueue(std::move(m)); };
  cb.onAudio = [](const uint8_t* d, size_t n) { Msg m; m.data.reserve(n + 1); m.data.push_back(3); m.data.insert(m.data.end(), d, d + n); enqueue(std::move(m)); };
  cb.onState = [](const std::string& s, const std::string& m) { sendState(s, m); };
  bridge.setCallbacks(cb);

  mg_init_library(0);
  std::string root = exeDir() + "/web", port = "127.0.0.1:" + std::to_string(kPort);  // localhost only
  const char* opts[] = {"document_root", root.c_str(), "listening_ports", port.c_str(), "num_threads", "4", "websocket_timeout_ms", "3600000", "enable_directory_listing", "no", nullptr};
  mg_context* ctx = mg_start(nullptr, nullptr, opts);
  if (!ctx) { logf("Cannot start web server on %s (port in use? is another ps4web running?)", port.c_str()); pauseOnError(); return 1; }
  mg_set_websocket_handler(ctx, "/ws", wsConnect, wsReady, wsData, wsClose, nullptr);
  std::thread sender(senderThread);
  logf("ps4web running. Open http://127.0.0.1:%d in Chrome or Edge. Press Ctrl+C to quit.", kPort);
  logf("Registered console: %s", gCfg.valid ? gCfg.host.c_str() : "none yet");
  signal(SIGINT, [](int) { gQuit = true; });
  while (!gQuit) std::this_thread::sleep_for(std::chrono::milliseconds(200));
  bridge.stop(); gQcv.notify_all(); sender.join(); mg_stop(ctx); mg_exit_library();
  return 0;
}
