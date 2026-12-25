#include "application.hpp"
#include "media.hpp"
#include "event_loop.hpp"
#include <future>
#include <readline/readline.h>
#include <readline/history.h>
#include <gst/gst.h>
#include <utility>

static constexpr string_view effortLevels[] = {"xlow", "low", "medium", "high", "xhigh", "default"};
static const string effortOptions = std::ranges::to<string>(effortLevels | std::views::join_with('|'));
static const string effortError = "Invalid effort level. Expected " + effortOptions;

struct Settings {
  Options options;
  string effort = "xlow", target;
  std::optional<string> prompt;
  bool mic{}, fresh{}, diagnostic{}, repl{}, demo{};
  double timeout = 25;

  bool setEffort(string_view level) {
    if (!std::ranges::contains(effortLevels, level))
      return false;
    effort = level;
    return true;
  }
};
static Settings parse(int argc, char **argv) {
  Settings s;
  bool literal = false;
  for (int i = 1; i < argc; i++) {
    string arg = argv[i];
    auto value = [&] {
      check(++i < argc, "Missing value for " + arg);
      return string(argv[i]);
    };
    if (!literal && arg.starts_with("--")) {
      if (arg == "--")
        literal = true;
      else if (arg == "--overlay-demo")
        s.demo = true;
      else if (arg == "--mic")
        s.mic = true;
      else if (arg == "--repl")
        s.repl = true;
      else if (arg == "--new")
        s.fresh = true;
      else if (arg == "--check-session")
        s.diagnostic = true;
      else if (arg == "--mic-target") {
        s.target = value();
        s.mic = true;
      } else if (arg == "--timeout") {
        s.timeout = std::stod(value());
        check(std::isfinite(s.timeout) && s.timeout > 0);
      } else if (arg == "--effort")
        check(s.setEffort(value()), effortError);
      else if (arg == "--help") {
        std::cout << "skydive-linux [--mic] [--mic-target NAME] [--repl] [--new] [--effort LEVEL]\n"
                     "             [--timeout SECONDS] [--check-session] [--overlay-demo] [--] [PROMPT]\n"
                     "  By default, open the overlay and connect immediately with the microphone off.\n"
                     "  Screen sharing starts once connected.\n"
                     "  PROMPT             Send one prompt and exit after the reply or timeout.\n"
                     "  --repl             Start the terminal REPL. Mic flags connect immediately.\n"
                     "  --mic              Connect with the microphone on.\n"
                     "  --mic-target NAME  Enable the microphone using the specified source.\n";
        std::cout << "  --effort LEVEL     " << effortOptions << '\n';
        for (auto &[role, names] : choices) {
          std::cout << "  --" << role;
          for (auto &n : names)
            std::cout << " " << n;
          std::cout << '\n';
        }
        std::exit(0);
      } else {
        auto pos = arg.find('=');
        auto role = arg.substr(2, pos - 2);
        check(choices.contains(role) && !s.options.contains(role), "Unknown or duplicate option " + arg);
        auto v = pos == string::npos ? value() : arg.substr(pos + 1);
        check(std::ranges::contains(choices.at(role), v), "Invalid " + role + " " + v);
        s.options[role] = v;
      }
    } else {
      if (s.prompt)
        *s.prompt += " ";
      else
        s.prompt.emplace();
      *s.prompt += arg;
    }
  }
  return s;
}
static void step() {
  pumpEvents(true);
}
static string connectRtc(const Auth &auth, Peer &peer, Object session, const Pump &pump, int mode) {
  for (string name : {"wham/usage", "tbo/primary"}) {
    try {
      auto r = request(auth, "/backend-api/" + name, pump);
      std::cerr << "[preflight] " << name << " " << r.status << '\n';
      auto &sel = get(r.body, "selection");
      if (name == "tbo/primary" && r.ok() && get(sel, "available") == true)
        session["dot_id"] = ident(fallback(get(sel, "aeon_id"), get(sel, "aeonId")));
    } catch (const std::exception &e) {
      std::cerr << e.what() << '\n';
      pump();
    }
  }
  auto res = request(auth, "/realtime/sd", pump, offerBody(session, peer.offer(pump)));
  if (!res.ok()) {
    retry(get(res.body, "error").is_object() ? res.body.at("error").as_object() : res.body, mode, session);
    throw std::runtime_error("Session request failed HTTP " + std::to_string(res.status));
  }
  auto &tr = res.body.at("transport");
  check(get(tr, "type") == "webrtc" && !field(tr, "sdp").empty(), "Invalid WebRTC answer");
  string id = ident(res.body.at("session").at("id"));
  peer.answer(field(tr, "sdp"));
  return id;
}
static void diagnose() {
  Auth auth;
  Peer peer;
  auto id =
      connectRtc(auth, peer, {{"type", "skydive"}, {"computer", Object{{"platform", "macos"}}}}, step, 2);
  auto end = now_ms() + 15000;
  while (now_ms() < end) {
    step();
    for (auto &bytes : peer.poll(false)) {
      auto m = parseJson(bytes);
      check(get(m, "type") == "session.created", "Expected session.created");
      verify(m.at("session").as_object(), id, nil, 0);
      std::cout << "Session ID verified\n";
      peer.shutdown();
      return;
    }
    check(!peer.status().closed, "Connection closed before session.created");
  }
  throw std::runtime_error("Session timeout");
}
class Session {
  Settings &settings;
  Database &db;
  Auth auth;
  History history;
  std::unique_ptr<Desktop> desktop;
  std::unique_ptr<Overlay> overlay;
  std::unique_ptr<CommandExecutor> controls;
  std::optional<EventLoop> loop;
  std::unique_ptr<Protocol> protocol;
  Peer peer;
  std::deque<Replies> archive;
  std::optional<std::ranges::iterator_t<Replies>> chunk;
  double blocked{}, periodic{};
  int epoch{};
  CaptureJob video;

public:
  Session(Settings &s, Database &d, int mode)
      : settings(s), db(d), history(db, auth.account.empty() ? uuid() : auth.account, s.fresh, mode) {}
  ~Session() {
    if (desktop)
      desktop->stopCapture();
    if (!protocol)
      return;
    try {
      loop->stop();
      if (!protocol->remoteClosed() && peer.dc->isOpen())
        peer.shutdown();
    } catch (const std::exception &e) {
      std::cerr << e.what() << '\n';
    }
  }

private:
  void choose() {
    std::map<string, std::set<string>> skip;
    for (;;) {
      desktop = std::make_unique<Desktop>();
      auto &app = desktop->state();
      for (auto &[k, v] : skip)
        std::erase_if(desktop->caps[k], [&](auto &n) { return v.contains(n); });
      auto selected = select_backends(desktop->caps, settings.options);
      try {
        desktop->open(selected, settings.options);
      } catch (const UnsupportedBackend &e) {
        if (settings.options.contains(e.role) || interrupted || app.quit)
          throw;
        skip[e.role].insert(selected.at(e.role));
        desktop.reset();
        continue;
      }
      auto &list = desktop->caps["overlay"];
      for (auto &name : choices.at("overlay")) {
        if (!std::ranges::contains(list, name) ||
            (settings.options.contains("overlay") && name != selected["overlay"]))
          continue;
        overlay = std::make_unique<Overlay>();
        try {
          overlay->start(app, name, step);
          controls = std::make_unique<CommandExecutor>(*desktop, *overlay);
        } catch (const std::exception &e) {
          std::cerr << "[overlay] " << name << " " << e.what() << '\n';
          overlay.reset();
          continue;
        }
        std::cerr << "[desktop] " << app.name << " " << app.w << "x" << app.h << " "
                  << backendName(app.capture) << " " << backendName(app.input) << " "
                  << backendName(app.activity) << " " << name << " Level "
                  << (app.input == InputBackend::MultiSeat      ? 3
                      : app.activity == ActivityBackend::Evdev  ? 2
                      : app.activity == ActivityBackend::Cursor ? 1
                                                                : 0)
                  << '\n';
        return;
      }
      throw std::runtime_error("No usable overlay");
    }
  }
  void local() {
    loop->poll();
    desktop->tick();
    if (!loop->pollOverlay(*overlay))
      return;
    while (!desktop->events.empty()) {
      if (!desktop->events.front().reason.empty())
        std::cerr << "[desktop] " << desktop->events.front().reason << "\n";
      protocol->activity(desktop->events.front());
      desktop->events.pop_front();
    }
    check(!interrupted && !desktop->state().quit, "Desktop disconnected");
  }

public:
  void start(int mode, bool mic) {
    try {
      choose();
    } catch (const std::exception &e) {
      throw BackendError(e.what());
    }
    protocol = std::make_unique<Protocol>(
        db, history, *controls, [this](Packet p) { peer.send(p); },
        [this](Replies replies) {
          check(archive.size() < 4096, "History queue full");
          archive.push_back(std::move(replies));
        },
        string{}, mode);
    protocol->onHistoryConfirmed = [this] { settings.fresh = false; };
    loop.emplace(*protocol);
    controls->ui.microphone(mic);
    Object session = history.restore;
    Object computer{
        {"platform", "macos"},
        {"command_extensions", Array{"confirm", "hangup"}},
        {"drawing", Object{{"supported", Array{"canvas", "canvas.list", "ink", "annotations.clear"}}}},
        {"previews", Array{"label_text"}},
        {"timing", Object{{"sleep_mode", "elapsed_credit"},
                          {"client_monotonic", true},
                          {"client_action_freshness", true}}}};
    if (settings.effort != "default")
      computer["reasoning_effort"] = settings.effort;
    session["type"] = "skydive";
    session["model"] = "sd-fast";
    session["computer"] = computer;
    protocol->answer(connectRtc(
        auth, peer, session,
        [this] {
          local();
          check(loop->active(), "Session stopped");
        },
        mode));
    auto end = now_ms() + 15000;
    while (!protocol->ready() || !peer.video->isOpen()) {
      check(!protocol->closing() && now_ms() < end, "Timed out waiting for session.created or video");
      pollEvents();
    }
    while (controls->frames.recent.empty() && !desktop->state().paused) {
      check(!protocol->closing(), "Session closed");
      if (now_ms() >= end)
        throw BackendError("First frame unavailable");
      pollEvents();
    }
    check(!peer.status().closed, "Session closed");
    protocol->started();
    for (auto &event : controls->ui.events)
      if (auto on = std::get_if<bool>(&event))
        mic = *on;
    std::erase_if(controls->ui.events, [](auto &event) { return std::holds_alternative<bool>(event); });
    microphone(mic);
  }
  void microphone(bool enable) {
    if (peer.setMicrophone(enable, settings.target))
      protocol->invalidate();
    controls->ui.microphone(peer.micEnabled());
  }
  bool micEnabled() const { return peer.micEnabled(); }
  Object micStatus() { return peer.micStatus(); }
  void requestFrame() { protocol->requestFrame(); }
  Object syncStatus() const {
    return {{"revision", history.revision()},
            {"incomplete", history.incomplete()},
            {"tasks", history.snapshot.at("tasks")}};
  }
  void submit(const string &text) {
    if (peer.status().closed) {
      std::cerr << "Session closed\n";
      return;
    }
    if (!protocol->submit(text))
      std::cerr << "Input must be 1–8192 UTF-8 bytes\n";
  }
  void singleTurn(const string &prompt) {
    submit(prompt);
    loop->singleTurn(monotonicNow() + Milliseconds{settings.timeout * 1000});
  }
  void stop() { loop->stop(); }
  bool tick() {
    pollEvents();
    if (!loop->active())
      return false;
    // A queued cancellation or safety event must precede command dispatch.
    if (peer.status().pending || !beforeAction())
      return loop->active();
    return loop->advance();
  }

private:
  bool beforeAction() {
    return loop->beforeAction(peer, *overlay, [this](const ui::Event &event) {
      if (auto on = std::get_if<bool>(&event))
        microphone(*on);
      else if (auto &text = std::get<string>(event); !text.empty())
        submit(text);
    });
  }
  void pollEvents() {
    local();
    auto &app = desktop->state();
    auto &p = *protocol;
    if (!loop->active() || !loop->receive(peer, *overlay) || !beforeAction() || !p.ready())
      return;
    if (p.active() && peer.tickMicrophone()) {
      p.invalidate();
      controls->ui.microphone(peer.micEnabled());
    }
    if (history.incomplete() && now_ms() >= history.deadline)
      archive.push_back(singleReply(history.expire()));
    // Limit work per iteration so large restores cannot starve local activity.
    for (int sent = 0; !archive.empty() && sent < 8; ++sent) {
      if (peer.dc->bufferedAmount() > 524288) {
        if (!blocked)
          blocked = now_ms();
        check(now_ms() - blocked < 15000, "History send timed out");
        break;
      }
      if (chunk)
        ++*chunk;
      else
        chunk.emplace(archive.front().begin());
      if (*chunk == archive.front().end()) {
        chunk.reset();
        archive.pop_front();
      } else {
        if (!beforeAction())
          return;
        peer.send(**chunk);
      }
      blocked = 0;
    }
    if (auto f = video.take(app)) {
      if (!beforeAction())
        return;
      if (!app.paused && f->at > app.restored_at && epoch == controls->frames.generation) {
        auto at = f->at;
        auto ntp = f->ntp;
        peer.frame(std::move(*f));
        controls->frames.sent(epoch, ntp, at);
      }
    }
    if (!video.pending() && peer.video->isOpen() && !app.paused &&
        (p.needsFrame() || now_ms() >= periodic) && beforeAction()) {
      epoch = controls->frames.generation;
      periodic = now_ms() + 1000;
      p.capturing();
      video.launch(desktop->captureTask());
    }
  }
};
// Readline exposes a process-wide callback with no user data. Scope its
// registration and callback target to the lifetime of the REPL.
class Terminal {
  inline static thread_local Terminal *current{};
  std::deque<string> lines;
  bool eof{};
  int signals = rl_catch_signals;
  static void lineReady(char *line) {
    if (!line) {
      current->eof = true;
      return;
    }
    current->lines.emplace_back(g_strstrip(line));
    g_free(line);
  }

public:
  Terminal() {
    check(!current);
    current = this;
    rl_catch_signals = 0;
    rl_callback_handler_install(isatty(STDIN_FILENO) ? "skydive> " : "", lineReady);
  }
  Terminal(const Terminal &) = delete;
  Terminal &operator=(const Terminal &) = delete;
  ~Terminal() {
    rl_callback_handler_remove();
    rl_catch_signals = signals;
    current = nullptr;
  }
  std::optional<string> read(bool connected) {
    // Bound the work for pasted input so desktop events still get a turn.
    pollfd fd{STDIN_FILENO, POLLIN, 0};
    for (int i = 0; i < 512 && lines.empty() && !eof; ++i) {
      if (poll(&fd, 1, !connected && i == 0 ? 50 : 0) <= 0)
        break;
      rl_callback_read_char();
    }
    if (lines.empty())
      return eof ? std::optional<string>("exit") : std::nullopt;
    auto line = std::move(lines.front());
    lines.pop_front();
    return line;
  }
};
static int run(Settings s) {
  if (s.demo) {
    check(!s.options.contains("overlay") || s.options.at("overlay") != "gnome",
          "The GTK preview supports --overlay wayland or x11");
    ui::GtkControls demo;
    bool x11 =
        s.options.contains("overlay") ? s.options.at("overlay") == "x11" : !getenv("WAYLAND_DISPLAY");
    auto ready = demo.open({x11 ? 800 : 1920, x11 ? 600 : 1080, 0, 0, 0, x11, true});
    check(ready.wait_for(std::chrono::seconds(3)) == std::future_status::ready && ready.get(),
          "Overlay unavailable");
    std::deque<ui::Event> events;
    while (!interrupted && demo.poll(events))
      g_usleep(30000);
    return 0;
  }
  if (s.diagnostic) {
    diagnose();
    return 0;
  }
  if (!s.options.empty()) {
    Desktop probe;
    select_backends(probe.caps, s.options);
  }
  Database db(string(g_get_home_dir()) + "/.skydive-niri.sqlite3");
  std::unique_ptr<Session> client;
  auto connect = [&](bool mic) {
    if (client)
      return;
    int mode = 0;
    while (true) {
      auto attempt = std::make_unique<Session>(s, db, mode);
      try {
        attempt->start(mode, mic);
        client = std::move(attempt);
        return;
      } catch (Retry retry) {
        mode = retry.mode;
        std::cerr << "[history] Retrying reduced offer\n";
      }
    }
  };
  if (!s.repl) {
    if (s.prompt)
      check(validatePrompt(*s.prompt).has_value(), "Input must be 1–8192 UTF-8 bytes");
    connect(s.mic);
    if (s.prompt)
      client->singleTurn(*s.prompt);
    while (client->tick()) {
    }
    return 0;
  }
  Terminal terminal;
  auto command = [&](const string &line) {
    if (line == "/mic-list") {
      std::cout << Microphone::listSources();
      return;
    }
    if (line == "/mic-status") {
      std::cout << (client ? js::serialize(client->micStatus()) : "Microphone inactive") << '\n';
      return;
    }
    if (line == "/mic" || line.starts_with("/mic ")) {
      if (line.size() > 5)
        s.target = line.substr(5);
      if (client)
        client->microphone(line.size() > 5 || !client->micEnabled());
      else
        connect(true);
      return;
    }
    if (line == "/frame") {
      if (client)
        client->requestFrame();
      return;
    }
    if (line == "/sync") {
      if (client)
        std::cout << js::serialize(client->syncStatus()) << '\n';
      else
        std::cout << "No active history\n";
      return;
    }
    if (line == "/tasks" || line == "/history") {
      auto rows =
          db.query(line == "/tasks" ? "SELECT id,request,state,source FROM tasks ORDER BY id DESC LIMIT 10"
                                    : "SELECT created_at,kind,substr(payload,1,120) AS payload FROM "
                                      "history_items ORDER BY id DESC LIMIT 10");
      for (auto &row : rows | std::views::reverse)
        std::cout << js::serialize(row) << '\n';
      return;
    }
    auto separator = line.find_first_of(" \t");
    if (string_view(line).substr(0, separator) == "/effort") {
      auto first = line.find_first_not_of(" \t", separator);
      if (first == string::npos || !s.setEffort(string_view(line).substr(first)))
        std::cerr << effortError << '\n';
      else
        std::cout << "[effort] " << s.effort << " on next connection\n";
      return;
    }
    if (!validatePrompt(line)) {
      std::cerr << "Input must be 1–8192 UTF-8 bytes\n";
      return;
    }
    connect(s.mic);
    client->submit(line);
  };
  bool startMic = s.mic;
  while (!interrupted) {
    try {
      if (std::exchange(startMic, false))
        connect(true);
      auto stop = replTurn(client, terminal.read(bool(client)), command);
      if (stop == StopRequest::Exit)
        break;
      if (stop == StopRequest::NewHistory) {
        s.fresh = true;
        std::cout << "[history] Next connection will start a new history.\n";
      }
    } catch (const BackendError &) {
      throw;
    } catch (const std::exception &e) {
      client.reset();
      if (!interrupted)
        std::cerr << e.what() << '\n';
    }
  }
  return 0;
}

int application(int argc, char **argv) {
  auto settings = parse(argc, argv);
  return ui::run([&] {
    gst_init(nullptr, nullptr);
    return run(std::move(settings));
  });
}
