// SPDX-License-Identifier: AGPL-3.0-only
// If the compiler rejects a signature, fix it HERE (only this file touches Chiaki).
#include "bridge.h"
#include <condition_variable>
#include <cstring>
#include <mutex>

#ifdef PS4WEB_WITH_CHIAKI
extern "C" {
#include <chiaki/common.h>
#include <chiaki/log.h>
#include <chiaki/session.h>
#include <chiaki/regist.h>
#include <chiaki/controller.h>
}

struct State {  // file-level so the C callbacks can use it
  ChiakiLog log;
  ChiakiSession session;
  bool active = false;
  BridgeCallbacks cb;
  std::mutex m;
};
struct Bridge::Impl : State {};

static void eventCb(ChiakiEvent* ev, void* u) {
  auto* p = static_cast<State*>(u);
  if (!p->cb.onState) return;
  switch (ev->type) {
    case CHIAKI_EVENT_CONNECTED: p->cb.onState("connected", "Streaming"); break;
    case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
      p->cb.onState("error", "Console asks for a login PIN. Disable the PS4 login PIN for remote play."); break;
    case CHIAKI_EVENT_QUIT:
      p->cb.onState("disconnected", ev->quit.reason_str ? ev->quit.reason_str : chiaki_quit_reason_string(ev->quit.reason));
      break;
    default: break;
  }
}
// Chiaki v2.2.0 declares ChiakiVideoSampleCallback as:
// bool (*)(uint8_t *buf, size_t buf_size, void *user)
// Keep this exact signature: this project pins Chiaki v2.2.0 in build.yml.
static bool videoSampleCb(uint8_t* buf, size_t size, void* u) {
  auto* p = static_cast<State*>(u);
  if (!buf || size == 0) return false;
  if (p->cb.onVideo) p->cb.onVideo(buf, size);
  return true; // sample was copied to the WebSocket queue successfully
}
static void audioHeaderCb(ChiakiAudioHeader* h, void* u) {
  auto* p = static_cast<State*>(u);
  if (p->cb.onAudioHeader) p->cb.onAudioHeader(h->channels, h->rate, h->frame_size);
}
static void audioFrameCb(uint8_t* buf, size_t size, void* u) {
  auto* p = static_cast<State*>(u);
  if (p->cb.onAudio) p->cb.onAudio(buf, size);
}

Bridge::Bridge() : p(new Impl) {
  chiaki_lib_init();
  chiaki_log_init(&p->log, CHIAKI_LOG_ALL & ~CHIAKI_LOG_VERBOSE, chiaki_log_cb_print, nullptr);
}
Bridge::~Bridge() { stop(); delete p; }
void Bridge::setCallbacks(BridgeCallbacks cb) { p->cb = std::move(cb); }
bool Bridge::running() const { return p->active; }

bool Bridge::start(const std::string& host, const uint8_t registKey[16], const uint8_t morning[16], std::string& err) {
  std::lock_guard<std::mutex> l(p->m);
  if (p->active) { err = "already running"; return false; }
  ChiakiConnectInfo ci;
  memset(&ci, 0, sizeof ci);
  ci.ps5 = false;
  ci.host = host.c_str();
  memcpy(ci.regist_key, registKey, 16);
  memcpy(ci.morning, morning, 16);
  chiaki_connect_video_profile_preset(&ci.video_profile, CHIAKI_VIDEO_RESOLUTION_PRESET_360p, CHIAKI_VIDEO_FPS_PRESET_30);
  ci.video_profile_auto_downgrade = true;
  ChiakiErrorCode e = chiaki_session_init(&p->session, &ci, &p->log);
  if (e != CHIAKI_ERR_SUCCESS) { err = std::string("session_init: ") + chiaki_error_string(e); return false; }
  State* ud = static_cast<State*>(p);
  chiaki_session_set_event_cb(&p->session, eventCb, ud);
  chiaki_session_set_video_sample_cb(&p->session, videoSampleCb, ud);
  ChiakiAudioSink sink; memset(&sink, 0, sizeof sink);
  sink.user = ud; sink.header_cb = audioHeaderCb; sink.frame_cb = audioFrameCb;
  chiaki_session_set_audio_sink(&p->session, &sink);
  e = chiaki_session_start(&p->session);
  if (e != CHIAKI_ERR_SUCCESS) { chiaki_session_fini(&p->session); err = std::string("session_start: ") + chiaki_error_string(e); return false; }
  // Keep-alive only: a neutral controller state. No user input is ever forwarded.
  ChiakiControllerState st; chiaki_controller_state_set_idle(&st);
  chiaki_session_set_controller_state(&p->session, &st);
  p->active = true;
  if (p->cb.onState) p->cb.onState("connecting", "Connecting to PS4...");
  return true;
}
void Bridge::stop() {
  std::lock_guard<std::mutex> l(p->m);
  if (!p->active) return;
  chiaki_session_stop(&p->session);
  chiaki_session_join(&p->session);
  chiaki_session_fini(&p->session);
  p->active = false;
}

namespace {
struct RegistCtx { std::mutex m; std::condition_variable cv; bool done = false, ok = false; uint8_t key[16], morning[16]; };
void registCb(ChiakiRegistEvent* ev, void* u) {
  auto* c = static_cast<RegistCtx*>(u);
  if (ev->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS) {
    memcpy(c->key, ev->registered_host->rp_regist_key, 16);
    memcpy(c->morning, ev->registered_host->rp_key, 16);
    c->ok = true;
  }
  if (ev->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS || ev->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_FAILED ||
      ev->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_CANCELED) {
    std::lock_guard<std::mutex> l(c->m); c->done = true; c->cv.notify_all();
  }
}
}  // namespace

bool Bridge::registerConsole(const std::string& host, uint32_t pin, const uint8_t accountId[8],
                             uint8_t outKey[16], uint8_t outMorning[16], std::string& err) {
  chiaki_lib_init();
  ChiakiLog log; chiaki_log_init(&log, CHIAKI_LOG_ALL & ~CHIAKI_LOG_VERBOSE, chiaki_log_cb_print, nullptr);
  ChiakiRegistInfo ri; memset(&ri, 0, sizeof ri);
  ri.target = CHIAKI_TARGET_PS4_10;  // covers firmware >= 9; 11.02 is untested
  ri.host = host.c_str();
  ri.broadcast = false;
  ri.pin = pin;
  memcpy(ri.psn_account_id, accountId, 8);
  RegistCtx ctx;
  ChiakiRegist regist;
  ChiakiErrorCode e = chiaki_regist_start(&regist, &log, &ri, registCb, &ctx);
  if (e != CHIAKI_ERR_SUCCESS) { err = std::string("regist_start: ") + chiaki_error_string(e); return false; }
  { std::unique_lock<std::mutex> l(ctx.m); ctx.cv.wait(l, [&] { return ctx.done; }); }
  chiaki_regist_fini(&regist);
  if (!ctx.ok) { err = "Registration failed (check PIN, console in 'Add Device' mode, AccountID)."; return false; }
  memcpy(outKey, ctx.key, 16); memcpy(outMorning, ctx.morning, 16);
  return true;
}

#else  // ---------- build without Chiaki: lets the web UI be tested on its own ----------
struct Bridge::Impl { BridgeCallbacks cb; bool active = false; };
Bridge::Bridge() : p(new Impl) {}
Bridge::~Bridge() { delete p; }
void Bridge::setCallbacks(BridgeCallbacks cb) { p->cb = std::move(cb); }
bool Bridge::running() const { return false; }
bool Bridge::start(const std::string&, const uint8_t*, const uint8_t*, std::string& err) { err = "built without Chiaki"; return false; }
void Bridge::stop() {}
bool Bridge::registerConsole(const std::string&, uint32_t, const uint8_t*, uint8_t*, uint8_t*, std::string& err) { err = "built without Chiaki"; return false; }
#endif
