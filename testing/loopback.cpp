#include "media.hpp"
#include "protocol.hpp"
#include <gtest/gtest.h>
#include <gst/base/gstbasesink.h>
#include <future>

static void waitUntil(std::function<bool()> done) {
  auto end = now_ms() + 5000;
  while (!done()) {
    check(now_ms() < end, "WebRTC loopback timed out");
    g_usleep(2000);
  }
}
struct Loopback {
  using Direction = rtc::Description::Direction;
  Peer client{true, "missing-skydive-test-sink"};
  rtc::PeerConnection server{rtc::Configuration{.disableAutoNegotiation = true}};
  std::shared_ptr<rtc::DataChannel> dc = server.createDataChannel("", {.negotiated = true, .id = 0});

  explicit Loopback(string inputFactory = "audiotestsrc") {
    gst_init(nullptr, nullptr);
    client.sound.inputFactory = std::move(inputFactory);
  }

  void connect(std::optional<Direction> audio = {}) {
    auto offer = client.offer([] { g_usleep(2000); });
    EXPECT_TRUE(offer.contains("profile-level-id=42e01f"));
    EXPECT_TRUE(offer.contains("a=sendonly"));
    server.setRemoteDescription(rtc::Description(offer, "offer"));
    server.setLocalDescription(rtc::Description::Type::Answer);
    waitUntil([&] { return server.gatheringState() == rtc::PeerConnection::GatheringState::Complete; });
    auto answer = server.localDescription().value();
    if (audio) {
      for (int i = 0; i < answer.mediaCount(); ++i) {
        auto media = answer.media(i);
        auto m = std::get_if<rtc::Description::Media *>(&media);
        if (m && (*m)->mid() == "audio")
          (*m)->setDirection(*audio);
      }
    }
    client.answer(string(answer));
    waitUntil([&] { return client.dc->isOpen() && dc->isOpen(); });
  }

  void expectOpus(std::optional<int> send, std::optional<int> receive) const {
    EXPECT_EQ(client.sendOpus, send);
    EXPECT_EQ(client.receiveOpus, receive);
  }

  void waitForSample() {
    waitUntil([&] {
      g_autoptr(GstStructure) stats = gst_base_sink_get_stats(GST_BASE_SINK(client.sound.sink));
      guint64 rendered{};
      return gst_structure_get_uint64(stats, "rendered", &rendered) && rendered > 0;
    });
  }

  rtc::message_variant receive() {
    std::optional<rtc::message_variant> data;
    waitUntil([&] {
      data = dc->receive();
      return data.has_value();
    });
    return std::move(*data);
  }
};
TEST(Media, AudioDirections) {
  using Direction = rtc::Description::Direction;
  struct Case {
    Direction direction;
    std::optional<int> send, receive;
  };
  const Case cases[] = {
      {Direction::RecvOnly, 111, {}}, {Direction::SendOnly, {}, 111}, {Direction::Inactive, {}, {}}};
  for (auto [direction, send, receive] : cases) {
    SCOPED_TRACE(direction);
    Loopback pair;
    pair.connect(direction);
    pair.expectOpus(send, receive);
    EXPECT_EQ(pair.client.setMicrophone(true), send.has_value());
    EXPECT_EQ(pair.client.micEnabled(), send.has_value());
  }
}
TEST(Media, OrderlyCloseAfterLastMessage) {
  Loopback pair;
  auto &client = pair.client;
  pair.connect();

  auto response = encode(message("response.text", {{"text", "last"}}));
  auto closed = encode(message("session.closed"));
  pair.dc->send(response);
  pair.dc->send(closed);
  waitUntil([&] {
    std::lock_guard guard(client.inbox->lock);
    return client.inbox->messages.size() == 2;
  });
  pair.dc->close();
  waitUntil([&] { return client.status().closed; });
  EXPECT_TRUE(client.status().pending);
  EXPECT_EQ(client.poll(false), (std::deque<string>{response, closed}));
  EXPECT_FALSE(client.status().pending);
  EXPECT_FALSE(client.setMicrophone(true));
  EXPECT_FALSE(client.micEnabled());
}
TEST(Media, AsyncMicrophoneStartupFailureMutes) {
  Loopback pair("audiotestsrc is-live=true ! identity error-after=1");
  pair.connect();
  auto &client = pair.client;
  ASSERT_TRUE(client.setMicrophone(true));
  waitUntil([&] { return client.tickMicrophone(); });
  EXPECT_FALSE(client.micEnabled());
  EXPECT_EQ(client.micStatus().at("active"), false);
  EXPECT_FALSE(client.tickMicrophone());
  client.send({"still connected"});
  EXPECT_EQ(std::get<string>(pair.receive()), "still connected");
}
TEST(Media, LocalPeer) {
  std::promise<rtc::binary> frame;
  std::promise<int> audio;
  std::atomic<bool> gotAudio{};
  std::vector<std::shared_ptr<rtc::Track>> receivers;
  Loopback pair;
  auto &client = pair.client;
  pair.server.onTrack([&](std::shared_ptr<rtc::Track> track) {
    receivers.push_back(track);
    if (track->mid() == "video") {
      track->setMediaHandler(std::make_shared<rtc::H264RtpDepacketizer>());
      track->onFrame([&](rtc::binary data, rtc::FrameInfo) { frame.set_value(std::move(data)); });
    } else {
      track->setMediaHandler(std::make_shared<rtc::OpusRtpDepacketizer>());
      track->onFrame([&](rtc::binary data, rtc::FrameInfo) {
        if (!gotAudio.exchange(true))
          audio.set_value(data.size());
      });
    }
  });
  pair.connect();
  waitUntil([&] { return client.video->isOpen() && client.audio->isOpen(); });
  pair.expectOpus(111, 111);
  Frame video{};
  video.at = now_ms();
  video.bytes.resize(4096, std::byte{42});
  std::fill_n(video.bytes.begin(), 3, std::byte{});
  video.bytes[3] = std::byte{1};
  video.bytes[4] = std::byte{0x65};
  client.frame(video);
  auto future = frame.get_future();
  ASSERT_EQ(future.wait_for(std::chrono::seconds(3)), std::future_status::ready);
  auto result = future.get();
  ASSERT_GE(result.size(), 4095u);
  EXPECT_EQ(result.back(), std::byte{42});
  ASSERT_TRUE(client.setMicrophone(true));
  // Polling incoming events must leave samples queued until local mutes are applied.
  pair.waitForSample();
  client.poll(true);
  EXPECT_EQ(client.micStatus().at("packets"), 0);
  auto packet = audio.get_future();
  waitUntil([&] {
    EXPECT_FALSE(client.tickMicrophone());
    return packet.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
  });
  EXPECT_GT(packet.get(), 0);
  EXPECT_TRUE(client.setMicrophone(false));
  EXPECT_FALSE(client.micEnabled());
  EXPECT_EQ(parseJson(std::get<string>(pair.receive())).at("type"), "audio_clear");
  Database db(":memory:");
  History history(db, "test");
  Desktop desktop(false);
  Overlay ui;
  CommandExecutor control(desktop, ui);
  Protocol protocol{db,
                    history,
                    control,
                    [&](Packet p) { client.send(p); },
                    [&](Replies replies) {
                      for (auto &&p : replies)
                        client.send(p);
                    },
                    "local"};
  auto send = [&](Object m) {
    pair.dc->send(encode(m));
    waitUntil([&] {
      auto events = client.poll(false);
      for (auto &data : events)
        protocol.receive(parseJson(data).as_object());
      return !events.empty();
    });
  };
  send({{"type", "session.created"},
        {"session",
         Object{{"id", "local"}, {"state_revision", 0}, {"history", history.restore.at("history")}}}});
  protocol.started();
  // Deliver a packet on the callback queue with no playback sink installed.
  {
    std::lock_guard guard(client.inbox->lock);
    client.inbox->audio.emplace_back(12);
  }
  EXPECT_TRUE(client.poll(true).empty());
  ASSERT_TRUE(client.player.unavailable());
  // The same peer must still carry text, synchronized history and shutdown.
  ASSERT_TRUE(protocol.submit("hello"));
  auto m = parseJson(std::get<string>(pair.receive()));
  send({{"type", "input.accepted"},
        {"delivery", "inference_transport"},
        {"client_event_id", m.at("event_id")},
        {"submission_id", m.at("submission_id")}});
  EXPECT_FALSE(protocol.waiting());
  send({{"type", "memory.update"},
        {"update", Object{{"update_id", "u"},
                          {"base_revision", 0},
                          {"next_task_id", 1},
                          {"upsert_tasks", Array{}},
                          {"delete_task_ids", Array{}},
                          {"upsert_files", Array{}},
                          {"delete_file_ids", Array{}}}}});
  EXPECT_EQ(parseJson(std::get<string>(pair.receive())).at("outcome"), "committed");
  history.pages.push_back(Array{"history"});
  send({{"type", "memory.history.request"},
        {"page_index", 0},
        {"origin_revision", 0},
        {"stream", "gzip-binary-v1"}});
  auto data = std::get<rtc::binary>(pair.receive());
  ASSERT_GT(data.size(), 26u);
  EXPECT_EQ(data[24], std::byte{31});
  auto done = std::async(std::launch::async, [&] { client.shutdown(); });
  EXPECT_EQ(parseJson(std::get<string>(pair.receive())).at("type"), "session.close");
  pair.dc->send(encode(message("session.closed")));
  EXPECT_EQ(done.wait_for(std::chrono::milliseconds(750)), std::future_status::ready);
  done.get();
  pair.server.close();
}
