#include "media.hpp"
#include <libsoup/soup.h>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <fstream>
#include <sstream>

Auth::Auth() {
  const char *home = g_getenv("CODEX_HOME");
  const bool custom = home && *home;
  const string path = (custom ? string(home) : string(g_get_home_dir()) + "/.codex") + "/auth.json";
  std::ifstream in(path);
  check(in.good(), "Cannot open " + (custom ? path : "~/.codex/auth.json"));
  std::ostringstream data;
  data << in.rdbuf();
  auto auth = parseJson(data.str());
  auto &tokens = auth.at("tokens");
  token = field(tokens, "access_token");
  account = field(tokens, "account_id");
  check(!token.empty(), "Missing Codex access token");
}
Response request(const Auth &auth, string path, const Pump &pump, string data) {
  g_autoptr(SoupSession) session = soup_session_new();
  g_autoptr(SoupMessage) m =
      soup_message_new(data.empty() ? "GET" : "POST", ("https://chatgpt.com" + path).c_str());
  soup_message_set_flags(m, SOUP_MESSAGE_NO_REDIRECT);
  auto h = soup_message_get_request_headers(m);
  soup_message_headers_replace(h, "Authorization", ("Bearer " + auth.token).c_str());
  if (!auth.account.empty())
    soup_message_headers_replace(h, "ChatGPT-Account-ID", auth.account.c_str());
  soup_message_headers_replace(h, "User-Agent", "Skydive/1.0 (macOS) SkydiveEvents/1");
  soup_message_headers_replace(h, "OAI-Client-Version", "26.1217.1002610");
  soup_message_headers_replace(h, "X-Skydive-Preview", "1");
  if (!data.empty()) {
    g_autoptr(GBytes) b = g_bytes_new(data.data(), data.size());
    soup_message_set_request_body_from_bytes(m, "application/json", b);
  }
  g_autoptr(GCancellable) cancel = g_cancellable_new();
  GAsyncResult *result = nullptr;
  soup_session_send_and_read_async(
      session, m, 0, cancel,
      [](GObject *, GAsyncResult *r, void *user) {
        *static_cast<GAsyncResult **>(user) = G_ASYNC_RESULT(g_object_ref(r));
      },
      &result);
  auto end = now_ms() + (data.empty() ? 10000 : 20000);
  try {
    while (!result) {
      pump();
      check(now_ms() < end, "HTTP timeout");
    }
  } catch (...) {
    g_cancellable_cancel(cancel);
    while (!result)
      g_main_context_iteration(g_main_context_get_thread_default(), true);
    g_object_unref(result);
    throw;
  }
  g_autoptr(GError) err = nullptr;
  g_autoptr(GBytes) b = soup_session_send_and_read_finish(session, result, &err);
  g_object_unref(result);
  if (!b)
    throw std::runtime_error(err->message);
  gsize len;
  auto p = (const char *)g_bytes_get_data(b, &len);
  boost::system::error_code ec;
  auto body = js::parse(string_view(p ? p : "", len), ec, {}, {.numbers = js::number_precision::precise});
  return {soup_message_get_status(m), body.is_object() ? body.as_object() : Object{}};
}
static GstElement *pipeline(string spec) {
  g_autoptr(GError) err = nullptr;
  auto p = gst_parse_launch(spec.c_str(), &err);
  if (err || !p) {
    if (p)
      gst_object_unref(p);
    throw std::runtime_error(err ? err->message : "GStreamer unavailable");
  }
  return p;
}
static void halt(GstElement *&p, GstElement *&child) {
  if (p)
    gst_element_set_state(p, GST_STATE_NULL);
  gst_clear_object(&child);
  gst_clear_object(&p);
}
string Microphone::listSources() {
  g_autoptr(GstDeviceProvider) provider = gst_device_provider_factory_get_by_name("pipewiredeviceprovider");
  if (!provider || !gst_device_provider_start(provider))
    return "Cannot query PipeWire audio sources\n";

  g_autolist(GstDevice) devices = gst_device_provider_get_devices(provider);
  gst_device_provider_stop(provider);
  string result;
  for (auto it = devices; it; it = it->next) {
    auto device = GST_DEVICE(it->data);
    if (!gst_device_has_classes(device, "Audio/Source"))
      continue;
    g_autoptr(GstStructure) props = gst_device_get_properties(device);
    auto name = props ? gst_structure_get_string(props, "node.name") : nullptr;
    if (!name || !*name)
      continue;
    g_autofree char *label = gst_device_get_display_name(device);
    gboolean isDefault = false;
    gst_structure_get_boolean(props, "is-default", &isDefault);
    result += label && *label ? label : name;
    if (isDefault)
      result += " (default)";
    result += "\n  /mic ";
    result += name;
    result += '\n';
  }
  return result.empty() ? "No audio inputs found\n" : result;
}
Microphone::~Microphone() {
  stop();
}
AudioPlayer::~AudioPlayer() {
  halt(play, source);
}
void Microphone::stop() {
  enabled = false;
  retry = 0;
  halt(mic, sink);
}
void Microphone::start(string name) try {
  stop();
  target = std::move(name);
  mic =
      pipeline(inputFactory + " name=input ! audioconvert ! audioresample ! "
                              "audio/x-raw,format=S16LE,rate=48000,channels=2 ! level interval=100000000 ! "
                              "opusenc bitrate=32000 audio-type=voice frame-size=20 ! "
                              "appsink name=out sync=true max-buffers=10");
  if (!target.empty()) {
    auto src = gst_bin_get_by_name(GST_BIN(mic), "input");
    g_object_set(src, "target-object", target.c_str(), nullptr);
    gst_object_unref(src);
  }
  sink = gst_bin_get_by_name(GST_BIN(mic), "out");
  check(gst_element_set_state(mic, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE,
        "Microphone unavailable");
  enabled = true;
  last = now_ms();
  packets = peak = 0;
} catch (const std::exception &e) {
  stop();
  std::cerr << "[mic] " << e.what() << '\n';
}
Object Microphone::status() {
  auto level = std::exchange(peak, 0u);
  return {{"active", enabled},
          {"packets", packets},
          {"peakPct", level},
          {"lastPacketAgoMs", last ? now_ms() - last : -1}};
}
void AudioPlayer::poll(const std::deque<rtc::binary> &packets, int pt) {
  if (disabled)
    return;
  try {
    for (const auto &packet : packets)
      receive(packet, pt);
    if (!play)
      return;
    g_autoptr(GstBus) bus = gst_element_get_bus(play);
    if (auto message = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR)) {
      g_autoptr(GError) error = nullptr;
      gst_message_parse_error(message, &error, nullptr);
      gst_message_unref(message);
      throw std::runtime_error(error ? error->message : "GStreamer playback failed");
    }
  } catch (const std::exception &e) {
    disabled = true;
    halt(play, source);
    std::cerr << "[playback] " << e.what() << '\n';
  }
}
void AudioPlayer::receive(const rtc::binary &data, int pt) {
  if (!play) {
    play = pipeline(
        "appsrc name=input is-live=true do-timestamp=true format=time max-buffers=50 leaky-type=downstream "
        "! application/x-rtp,media=audio,clock-rate=48000,encoding-name=OPUS,payload=" +
        std::to_string(pt) +
        " ! rtpjitterbuffer latency=100 drop-on-latency=true ! rtpopusdepay ! opusdec ! audioconvert ! "
        "audioresample ! " +
        sink);
    source = gst_bin_get_by_name(GST_BIN(play), "input");
    check(source && gst_element_set_state(play, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE,
          "Cannot start playback");
  }
  auto b = gst_buffer_new_allocate(nullptr, data.size(), nullptr);
  gst_buffer_fill(b, 0, data.data(), data.size());
  check(gst_app_src_push_buffer(GST_APP_SRC(source), b) == GST_FLOW_OK, "Playback stopped");
}
void Microphone::tick(rtc::Track &track) {
  if (!enabled)
    return;
  if (retry) {
    if (now_ms() >= retry)
      start(target);
    return;
  }
  g_autoptr(GstBus) bus = gst_element_get_bus(mic);
  bool error = false;
  while (auto m = gst_bus_pop(bus)) {
    if (GST_MESSAGE_TYPE(m) == GST_MESSAGE_ERROR)
      error = true;
    if (GST_MESSAGE_TYPE(m) == GST_MESSAGE_ELEMENT) {
      auto s = gst_message_get_structure(m);
      if (gst_structure_has_name(s, "level")) {
        auto levels = gst_structure_get_value(s, "peak");
        if (levels && G_VALUE_HOLDS(levels, g_type_from_name("GValueArray"))) {
          auto arr = (GValueArray *)g_value_get_boxed(levels);
          for (unsigned j = 0; j < arr->n_values; j++)
            peak = std::max(peak, unsigned(round(100 * pow(10, g_value_get_double(&arr->values[j]) / 20))));
        }
      }
    }
    gst_message_unref(m);
  }
  if (error || now_ms() - last > 4000) {
    // PLAYING can complete asynchronously. A source that never delivered a
    // packet failed to start, including on an automatic restart.
    if (!packets) {
      stop();
      std::cerr << "[mic] Microphone unavailable\n";
      return;
    }
    halt(mic, sink);
    retry = now_ms() + 500;
    return;
  }
  if (!track.isOpen())
    return;
  // Return to the control queue between buffered audio frames.
  if (auto sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 0)) {
    auto b = gst_sample_get_buffer(sample);
    rtc::binary data(gst_buffer_get_size(b));
    gst_buffer_extract(b, 0, data.data(), data.size());
    gst_sample_unref(sample);
    track.sendFrame(std::move(data), rtc::FrameInfo(ts));
    ts += 960;
    last = now_ms();
    ++packets;
  }
}
Peer::Peer(bool local, string playbackSink) : player(std::move(playbackSink)) {
  rtc::Configuration cfg;
  cfg.disableAutoNegotiation = true;
  if (!local)
    cfg.iceServers.emplace_back("stun:stun.l.google.com:19302");
  pc = std::make_shared<rtc::PeerConnection>(cfg);
  rtc::Description::Audio a("audio", rtc::Description::Direction::SendRecv);
  a.addOpusCodec(111);
  a.addSSRC(as, "audio", "skydive", "microphone");
  audio = pc->addTrack(a);
  rtc::Description::Video v("video", rtc::Description::Direction::SendOnly);
  v.addH264Codec(120, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f");
  v.addSSRC(vs, "video", "skydive", "screen");
  video = pc->addTrack(v);
  rtc::DataChannelInit init;
  init.negotiated = true;
  init.id = 0;
  dc = pc->createDataChannel("", init);
  auto box = inbox;
  auto fail = [box] {
    std::lock_guard l(box->lock);
    box->failed = true;
  };
  auto close = [box] {
    std::lock_guard l(box->lock);
    box->closed = true;
  };
  pc->onStateChange([fail, close](auto state) {
    if (state == rtc::PeerConnection::State::Failed)
      fail();
    else if (state == rtc::PeerConnection::State::Closed)
      close();
  });
  dc->onError([fail](const string &) { fail(); });
  dc->onClosed(close);
  dc->onMessage([box](rtc::message_variant v) {
    std::lock_guard l(box->lock);
    std::visit(
        [&](auto &data) {
          if (data.size() > 65536 || box->messages.size() >= 4096)
            box->failed = true;
          else
            box->messages.emplace_back((const char *)data.data(), data.size());
        },
        v);
  });
  audio->onMessage(
      [box](rtc::binary b) {
        std::lock_guard l(box->lock);
        if (box->audio.size() >= 50)
          box->audio.pop_front();
        box->audio.push_back(std::move(b));
      },
      nullptr);
}
Peer::~Peer() {
  pc->close();
}
string Peer::offer(const Pump &pump) {
  pc->setLocalDescription(rtc::Description::Type::Offer);
  auto end = now_ms() + 2000;
  while (pc->gatheringState() != rtc::PeerConnection::GatheringState::Complete && now_ms() < end)
    pump();
  return string(pc->localDescription().value());
}
void Peer::answer(string sdp) {
  rtc::Description description(sdp, "answer");
  using Direction = rtc::Description::Direction;
  sendOpus.reset();
  receiveOpus.reset();
  int h264 = -1;
  for (int i = 0; i < description.mediaCount(); ++i) {
    auto media = description.media(i);
    auto ptr = std::get_if<rtc::Description::Media *>(&media);
    if (!ptr || (*ptr)->isRemoved())
      continue;
    auto m = *ptr;
    for (int pt : m->payloadTypes()) {
      auto map = m->rtpMap(pt);
      if (!map)
        continue;
      if (m->mid() == "video" && m->direction() == Direction::RecvOnly &&
          !g_ascii_strcasecmp(map->format.c_str(), "H264") && map->clockRate == 90000)
        h264 = pt;
      if (m->mid() == "audio" && !g_ascii_strcasecmp(map->format.c_str(), "opus") &&
          map->clockRate == 48000) {
        // Directions in the answer are relative to the remote peer.
        if (m->direction() == Direction::RecvOnly || m->direction() == Direction::SendRecv)
          sendOpus = pt;
        if (m->direction() == Direction::SendOnly || m->direction() == Direction::SendRecv)
          receiveOpus = pt;
      }
    }
  }
  check(h264 >= 0, "H264 not negotiated");
  auto cfg = std::make_shared<rtc::RtpPacketizationConfig>(vs, "video", h264, 90000);
  auto h = std::make_shared<rtc::H264RtpPacketizer>(rtc::NalUnit::Separator::StartSequence, cfg, 1150);
  h->addToChain(std::make_shared<rtc::RtcpSrReporter>(cfg));
  h->addToChain(std::make_shared<rtc::RtcpNackResponder>());
  video->setMediaHandler(h);
  if (sendOpus) {
    auto acfg = std::make_shared<rtc::RtpPacketizationConfig>(as, "audio", *sendOpus, 48000);
    auto handler = std::make_shared<rtc::OpusRtpPacketizer>(acfg);
    handler->addToChain(std::make_shared<rtc::RtcpSrReporter>(acfg));
    if (receiveOpus)
      handler->addToChain(std::make_shared<rtc::RtcpReceivingSession>());
    audio->setMediaHandler(handler);
  } else if (receiveOpus)
    audio->setMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
  pc->setRemoteDescription(std::move(description));
}
void Peer::send(const Packet &p) {
  // A previously delivered event may produce a reply while we drain a closed channel.
  if (status().closed)
    return;
  check(dc->isOpen() && p.data.size() <= dc->maxMessageSize(), "DataChannel unavailable");
  if (p.binary)
    dc->send((const std::byte *)p.data.data(), p.data.size());
  else
    dc->send(p.data);
}
void Peer::frame(Frame f) {
  check(video->isOpen(), "Video unavailable");
  video->sendFrame(std::move(f.bytes), rtc::FrameInfo(base + uint32_t(llround(f.at * 90))));
}
bool Peer::setMicrophone(bool enable, const string &target) {
  bool wasEnabled = sound.enabled;
  if (status().closed) {
    sound.stop();
    return wasEnabled;
  }
  if (enable && !sendOpus) {
    std::cerr << "[mic] Outgoing Opus audio unavailable\n";
    enable = false;
  }
  if (wasEnabled)
    send({encode(Object{{"type", "audio_clear"}})});
  if (enable)
    sound.start(target);
  else
    sound.stop();
  return wasEnabled != sound.enabled;
}
bool Peer::tickMicrophone() {
  if (!sound.enabled)
    return false;
  sound.tick(*audio);
  return !sound.enabled;
}
Peer::Status Peer::status() const {
  bool closed = dc->isClosed();
  std::lock_guard l(inbox->lock);
  check(!inbox->failed, "WebRTC disconnected");
  return {closed || inbox->closed, inbox->messages.size()};
}
std::deque<string> Peer::poll(bool play) {
  std::deque<string> events;
  std::deque<rtc::binary> packets;
  {
    std::lock_guard l(inbox->lock);
    check(!inbox->failed, "WebRTC disconnected");
    // Leave the rest in the bounded callback queue until the next local turn.
    while (!inbox->messages.empty() && events.size() < 8) {
      events.push_back(std::move(inbox->messages.front()));
      inbox->messages.pop_front();
    }
    packets.swap(inbox->audio);
    play = play && !inbox->closed;
  }
  if (play && receiveOpus)
    player.poll(packets, *receiveOpus);
  return events;
}
void Peer::shutdown() {
  sound.stop();
  if (!dc->isOpen())
    return;
  send({encode(message("session.close"))});
  auto end = now_ms() + 1000;
  while (dc->isOpen() && now_ms() < end) {
    for (auto &s : poll(false))
      if (field(parseJson(s), "type") == "session.closed")
        return;
    g_usleep(3000);
  }
}
