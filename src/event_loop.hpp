#pragma once
#include "protocol.hpp"
#include "media.hpp"
#include <thread>

enum class StopRequest { Disconnect, NewHistory, Exit };
inline std::optional<StopRequest> stopRequest(string_view line) {
  if (line == "/disconnect")
    return StopRequest::Disconnect;
  if (line == "/new")
    return StopRequest::NewHistory;
  if (line == "exit" || line == "quit")
    return StopRequest::Exit;
  return {};
}

inline std::optional<StopRequest> replTurn(auto &client, const std::optional<string> &line,
                                           auto &&command) {
  if (line && !line->empty()) {
    if (auto stop = stopRequest(*line)) {
      if (client)
        client->stop();
      client.reset();
      return stop;
    }
    command(*line);
  }
  if (client && !client->tick())
    client.reset();
  return {};
}

inline void pumpEvents(bool idle) {
  while (g_main_context_iteration(g_main_context_get_thread_default(), false)) {
  }
  check(!interrupted, "Interrupted");
  if (idle)
    g_usleep(2000);
}

// One owner dispatches all events. Command effects never call back into the loop.
class EventLoop {
  Protocol &protocol;
  std::optional<TimePoint> deadline;
  size_t finalMessages{};

public:
  explicit EventLoop(Protocol &protocol) : protocol(protocol) {}
  void poll() const { pumpEvents(!protocol.canContinueTyping()); }
  void singleTurn(TimePoint until) { deadline = until; }
  bool active(TimePoint now = monotonicNow()) {
    if (interrupted || (deadline && (now >= *deadline || (protocol.finished() && !finalMessages))))
      protocol.stop();
    return !protocol.closing();
  }
  bool pollOverlay(Overlay &ui) {
    // GTK has its own event queue. GNOME signals arrive on the worker context.
    pumpEvents(false);
    ui.poll();
    if (ui.lost)
      stop();
    return active();
  }
  bool receive(Peer &peer, Overlay &ui) {
    auto batch = peer.poll(protocol.ready() && !protocol.draining());
    while (!batch.empty()) {
      protocol.receive(parseJson(batch.front()).as_object());
      batch.pop_front();
      if (finalMessages)
        --finalMessages;
      else if (deadline && protocol.active() && protocol.finished()) {
        // Stop desktop work now. Only messages already delivered at completion
        // may extend a single turn, even if the server keeps sending.
        finalMessages = batch.size() + peer.status().pending;
        if (finalMessages) {
          protocol.drain();
          peer.setMicrophone(false);
        }
      }
      if (!pollOverlay(ui))
        return false;
    }
    return true;
  }
  bool beforeAction(Peer &peer, Overlay &ui, auto &&handle) {
    if (protocol.draining())
      return false;
    while (pollOverlay(ui)) {
      auto [closed, pending] = peer.status();
      if (closed) {
        // More batches may contain the final response and session.closed.
        peer.setMicrophone(false);
        if (!pending)
          stop();
        return false;
      }
      if (!protocol.active() || ui.events.empty())
        return true;
      auto event = std::move(ui.events.front());
      ui.events.pop_front();
      handle(event);
      // Processing text or changing the microphone may itself have blocked.
    }
    return false;
  }
  bool advance(TimePoint now = monotonicNow()) {
    if (!active(now))
      return false;
    protocol.dispatch(now);
    return active(now);
  }
  void stop() { protocol.stop(); }
};

class CaptureJob {
  std::future<Frame> video;
  TimePoint started;
  bool first = true;

public:
  bool pending() const { return video.valid(); }
  void launch(CaptureTask capture, TimePoint now = monotonicNow()) {
    check(!pending());
    started = now;
    // The task owns its capture resources. Abandoning the result must not
    // join a thread blocked inside a native screen read.
    std::packaged_task<Frame()> task(std::move(capture));
    video = task.get_future();
    std::thread(std::move(task)).detach();
  }
  std::optional<Frame> take(const DesktopState &app, TimePoint now = monotonicNow()) {
    if (!pending())
      return {};
    bool ready = video.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    // Device loss invalidates both pixels and errors from the old capture.
    // A worker that hasn't returned still has its original deadline.
    if (ready && (app.paused || app.restored_at > started.time_since_epoch().count())) {
      video = {};
      return {};
    }
    try {
      check(now - started < std::chrono::seconds(8), "Capture timeout");
      if (!ready)
        return {};
      Frame result = video.get();
      first = false;
      return result;
    } catch (const std::exception &e) {
      if (first)
        throw BackendError(e.what());
      throw std::runtime_error(e.what());
    }
  }
};
