#pragma once
#include "history.hpp"
#include "desktop/sdn.h"
#include <rtc/rtc.hpp>
#include <gst/gst.h>
#include <mutex>
#include <optional>
using Pump = std::function<void()>;
struct Auth {
  string token, account;
  Auth();
};
struct Response {
  unsigned status;
  Object body;
  bool ok() const { return status >= 200 && status < 300; }
};
Response request(const Auth &, string path, const Pump &, string data = {});
class AudioPlayer {
  GstElement *play{}, *source{};
  bool disabled{};
  string sink;
  void receive(const rtc::binary &data, int pt);

public:
  explicit AudioPlayer(string sink = "pipewiresink") : sink(std::move(sink)) {}
  AudioPlayer(const AudioPlayer &) = delete;
  AudioPlayer &operator=(const AudioPlayer &) = delete;
  ~AudioPlayer();
  void poll(const std::deque<rtc::binary> &packets, int pt);
  bool unavailable() const { return disabled; }
};
struct Microphone {
  Microphone() = default;
  Microphone(const Microphone &) = delete;
  Microphone &operator=(const Microphone &) = delete;
  GstElement *mic{}, *sink{};
  string inputFactory = "pipewiresrc", target;
  unsigned packets{}, peak{};
  double last{}, retry{};
  bool enabled = false;
  uint32_t ts = g_random_int();
  ~Microphone();
  static string listSources();
  void start(string name);
  void stop();
  void tick(rtc::Track &track);
  Object status();
};
struct Inbox {
  std::mutex lock;
  std::deque<string> messages;
  std::deque<rtc::binary> audio;
  bool failed{}, closed{};
};
struct Peer {
  std::shared_ptr<Inbox> inbox = std::make_shared<Inbox>();
  std::shared_ptr<rtc::PeerConnection> pc;
  std::shared_ptr<rtc::DataChannel> dc;
  std::shared_ptr<rtc::Track> video, audio;
  uint32_t vs = g_random_int(), as = g_random_int(), base = g_random_int();
  AudioPlayer player;
  explicit Peer(bool local = false, string playbackSink = "pipewiresink");
  ~Peer();
  string offer(const Pump &);
  void answer(string sdp);
  void send(const Packet &);
  void frame(Frame data);
  // Both operations report whether the effective microphone state changed.
  bool setMicrophone(bool enable, const string &target = {});
  bool tickMicrophone();
  bool micEnabled() const { return sound.enabled; }
  Object micStatus() { return sound.status(); }
  struct Status {
    bool closed;
    size_t pending;
  };
  Status status() const;
  std::deque<string> poll(bool play);
  void shutdown();

private:
  friend struct Loopback;
  std::optional<int> sendOpus, receiveOpus;
  Microphone sound;
};
