// Thin wrapper around the Chiaki library. ALL Chiaki-specific code lives in bridge.cpp.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

struct BridgeCallbacks {
  std::function<void(const uint8_t*, size_t)> onVideo;              // H.264 Annex-B access unit
  std::function<void(int ch, int rate, int frameSize)> onAudioHeader;
  std::function<void(const uint8_t*, size_t)> onAudio;              // raw Opus frame
  std::function<void(const std::string& state, const std::string& msg)> onState;
};

class Bridge {
 public:
  Bridge();
  ~Bridge();
  void setCallbacks(BridgeCallbacks cb);
  bool start(const std::string& host, const uint8_t registKey[16], const uint8_t morning[16], std::string& err);
  void stop();
  bool running() const;
  // One-time pairing with the PS4 using the PIN from Settings > Remote Play > Add Device.
  static bool registerConsole(const std::string& host, uint32_t pin, const uint8_t accountId[8],
                              uint8_t outRegistKey[16], uint8_t outMorning[16], std::string& err);
 private:
  struct Impl;
  Impl* p;
};
