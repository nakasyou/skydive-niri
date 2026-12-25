#include "event_loop.hpp"
#include "desktop/backends.hpp"
struct DesktopTest {
  static bool badKey(Desktop &d) { return d.backends->device().send(KEY, -8, 1, 0); }
};
#include <fstream>
#include <future>
#include <format>
#include <sstream>
#include <cassert>
using namespace std::chrono_literals;
static void pump() {
  while (g_main_context_iteration(g_main_context_get_thread_default(), false)) {
  }
  g_usleep(2500);
}
static void waitFor(std::function<bool()> fn, int ms = 1800) {
  auto end = now_ms() + ms;
  while (!fn()) {
    check(now_ms() < end, "Test timed out");
    pump();
  }
}
static string command(string cmd) {
  g_autofree char *out = nullptr;
  int status;
  check(g_spawn_command_line_sync(cmd.c_str(), &out, nullptr, &status, nullptr) && !status, cmd);
  return out ? out : "";
}
template <class T> static T await(std::future<T> response) {
  waitFor([&] { return response.wait_for(0s) == std::future_status::ready; }, 3500);
  return response.get();
}
static void actOn(CommandExecutor &controls, string type, Object fields) {
  SafetyGate safety;
  Command action({"integration"}, {}, controls, safety);
  fields["type"] = "computer." + type;
  action.ready(std::move(fields), 1, monotonicNow(), false);
  waitFor([&] {
    auto done = action.step({false, {}, monotonicNow()});
    if (!done)
      return false;
    check(std::get<CommandCompletion>(*done).result.has_value(), "Command failed: " + type);
    return true;
  });
}
static Frame frame(Desktop &d) {
  CaptureJob job;
  job.launch(d.captureTask());
  std::optional<Frame> result;
  waitFor([&] { return (result = job.take(d.state())).has_value(); }, 8500);
  auto &f = *result;
  check(f.bytes.size() > 4);
  auto data = (unsigned char *)f.bytes.data();
  for (size_t i = 3; i < f.bytes.size(); i++)
    if (data[i - 3] == 0 && data[i - 2] == 0 && data[i - 1] == 1 && (data[i] & 31) == 5)
      return std::move(f);
  throw std::runtime_error("Missing IDR");
}
// Use the real Notify queue with the mock portal delaying replies.
static void notifyCommands(Desktop &desktop, double acquired) {
  struct PointerOverlay : Overlay {
    std::vector<Position> positions;
    void pointer(int x, int y, bool) override { positions.push_back({x, y}); }
  } overlay;
  CommandExecutor executor(desktop, overlay);
  executor.frames.sent(0, ntp_ms(), acquired);
  actOn(executor, "hold", {{"key", "shift"}});
  actOn(executor, "hold", {{"key", "ctrl"}});
  check(executor.modifiers().size() == 2);
  actOn(executor, "release", {});
  desktop.tick();
  check(!desktop.state().quit && executor.modifiers().empty(), "Notify release failed");

  CommandScheduler scheduler(executor);
  auto enqueue = [&](int sequence, Object update) {
    scheduler.enqueue({{"batch_seq", sequence}, {"updates", Array{update}}}, {1}, false, {},
                      monotonicNow());
  };
  enqueue(1, {{"op", "ready"},
              {"command_id", "drag"},
              {"command",
               Object{{"type", "computer.drag"}, {"from", Array{400, 300}}, {"to", Array{600, 300}}}}});
  check(!scheduler.step(false, monotonicNow()) && desktop.inputPending());
  enqueue(2, {{"op", "cancelled"}, {"command_id", "drag"}});
  auto cancelled = scheduler.step(false, monotonicNow());
  check(cancelled && cancelled->completion.failedWith<Interrupted>());
  // A click without coordinates must use the physical cursor, never the
  // unexecuted endpoint of the drag.
  enqueue(3, {{"op", "ready"}, {"command_id", "click"}, {"command", Object{{"type", "computer.click"}}}});
  waitFor([&] {
    desktop.tick();
    check(!desktop.state().quit);
    auto result = scheduler.step(false, monotonicNow());
    if (!result)
      return false;
    check(result->completion.result.has_value());
    return true;
  });
  check(overlay.positions.size() == 1 && overlay.positions.front().x == 300,
        "Cancelled drag committed its destination");
}
static void portal() {
  check(g_getenv("SDN_TEST_DIR") && string(g_getenv("SDN_TEST_DIR")) == g_get_home_dir());
  for (int n = 0; n < 4; n++) {
    Desktop d;
    const auto &app = d.state();
    check(std::ranges::contains(d.caps["input"], "libei"));
    Options options{
        {"capture", "pipewire"}, {"input", "libei"}, {"activity", "cursor"}, {"overlay", "gnome"}};
    try {
      d.open(options, n == 1 ? options : Options{});
    } catch (const std::exception &e) {
      if (n > 1)
        throw;
      check(string(e.what()).contains(n ? "ConnectToEIS" : "denied"), e.what());
      continue;
    }
    check(n >= 2 && app.input == (n == 3 ? InputBackend::LibEi : InputBackend::Notify) &&
          app.activity == ActivityBackend::Cursor);
    auto at = frame(d).at;
    auto move = PointerAction{PointerAction::Move{Position{123, 234}}};
    auto click = PointerAction{PointerAction::Click{Position{200, 150}}};
    check(!d.perform(click, 0));
    if (n == 2) {
      // The mock defers the first key acknowledgment. Stopping while it is
      // outstanding must release it and suppress the rest of the chord.
      check(d.perform(KeyChord{{30, 31}}, at));
      check(d.inputPending());
      d.release();
      waitFor([&] {
        d.tick();
        return !d.inputPending();
      });
      check(!app.quit);
      notifyCommands(d, at);
      check(d.perform(click, at));
      check(d.inputPending());
      waitFor([&] {
        d.tick();
        check(d.advanceInput());
        return !d.inputPending();
      });
    }
    check(d.perform(move, at));
    if (n == 3)
      check(d.perform(KeyChord{{30}}, at));
    auto expect = [&](string k) {
      waitFor([&] {
        d.tick();
        return std::ranges::any_of(d.events, [&](auto &e) { return e.kind == k; });
      });
    };
    expect(n == 3 ? "lost" : "pointer");
    check(!d.perform(click, at));
    if (n == 3) {
      expect("restored");
      check(!d.perform(click, at));
      check(d.perform(PointerAction{PointerAction::Move{Position{400, 100}}}, frame(d).at));
    } else {
      expect("revoked");
      check(app.quit);
    }
  }
}
static void x11() {
  check(!getenv("WAYLAND_DISPLAY") && getenv("SDN_TEST_DIR") && getenv("DISPLAY") &&
        string(getenv("DISPLAY")) == ":" + string(getenv("SDN_TEST_DIR")));
  Options opts{{"capture", "x11"}, {"input", "xtest"}, {"activity", "none"}, {"overlay", "x11"}};
  for (int round = 0; round < 2; round++) {
    Desktop d;
    const auto &app = d.state();
    d.open(select_backends(d.caps, opts), opts);
    check(app.w == 800 && app.h == 600);
    auto move = PointerAction{PointerAction::Move{Position{123, 234}}};
    check(!d.perform(move, 0));
    check(d.perform(move, frame(d).at));
    check(command("xdotool getmouselocation").contains("x:123 y:234"));
    if (!round) {
      check(!DesktopTest::badKey(d), "No XTEST error before GTK");
      // Do not iterate the worker context. The UI must continue painting and
      // counting down on its own, and disconnect must resolve a pending review.
      std::future<ui::ReviewResponse> pending;
      {
        ui::GtkControls overlay;
        auto ready = overlay.open({800, 600, 0, 0, 0, true});
        check(ready.wait_for(std::chrono::seconds(2)) == std::future_status::ready && ready.get(),
              "First draw stalled");
        // Keycode 0 is invalid in XTEST. A desktop error must not reach GTK.
        check(!DesktopTest::badKey(d), "XTEST error was ignored");
        auto countdown = overlay.confirm(300, 300, 150, "実行");
        check(countdown.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
                  countdown.get() == ui::ReviewOutcome::Elapsed,
              "Review stalled while the worker was blocked");
        pending = overlay.confirm(300, 300, 5000, "Continue");
        command("xdotool search --onlyvisible --name ^sdn-controls$ windowunmap");
        std::deque<ui::Event> events;
        waitFor([&] { return !overlay.poll(events); });
      }
      check(pending.wait_for(std::chrono::seconds(1)) == std::future_status::ready && !pending.get(),
            "Review survived disconnect");
      continue;
    }
    Overlay display;
    CommandExecutor c(d, display);
    auto &ui = c.ui;
    ui.start(app, "x11", pump);
    const int scale = getenv("GDK_SCALE") ? std::stoi(getenv("GDK_SCALE")) : 1;
    command(std::format("xdotool mousemove 400 {} click 1", 44 * scale));
    command("xdotool key shift+a ctrl+shift+u 3 0 4 2 Return");
    g_usleep(80000);
    ui.poll();
    check(ui.events.empty(), "IME submitted");
    command("xdotool key ctrl+a ctrl+c End ctrl+v");
    g_usleep(80000);
    command("xdotool key BackSpace Return");
    waitFor([&] {
      ui.poll();
      return !ui.events.empty();
    });
    check(std::get<string>(ui.events.front()) == "AあA", "Unexpected entry text");
    command("xdotool key ctrl+shift+u 3 0 Escape");
    g_usleep(80000);
    ui.poll();
    check(!ui.lost);
    for (int step = 0; step < 3; step++) {
      auto f = std::async(std::launch::async, [step, scale] {
        g_usleep(200000);
        if (!step) {
          command("xdotool key ctrl+shift+u 3 0 Tab Escape");
          g_usleep(80000);
          command("xdotool key Escape");
        } else
          command(step == 1 ? "xdotool key Tab"
                            : std::format("xdotool mousemove 420 {} click 1", 420 - 55 * scale));
      });
      auto r = await(ui.confirm(step == 2 ? 420 : 300, step == 2 ? 420 : 300, 2000, "continue"));
      f.get();
      check(step ? r == ui::ReviewOutcome::Continued : !r, "Unexpected confirmation response");
    }
    auto f = frame(d);
    c.frames.sent(0, f.ntp, f.at);
    actOn(c, "down", {{"x", 320}, {"y", 500}});
    check(d.buttonHeld());
    d.activity(MOTION, now_ms(), false);
    check(!d.buttonHeld() && d.events.back().dragging, "Release drag on takeover");
    auto fresh = frame(d);
    c.frames.sent(0, fresh.ntp, fresh.at);
    actOn(c, "hold", {{"key", "ctrl"}});
    check(c.modifiers() == Array{"ctrl"});
    d.activity(KEYBOARD, now_ms(), true);
    check(c.modifiers().empty() && !c.allows(CommandKind::Press, {}));
    d.activity(KEYBOARD, now_ms() - 100, false);
    check(app.held[KEYBOARD], "Ignore out-of-order release");
    d.activity(KEYBOARD, now_ms(), false);
    c.release();
    check(await(ui.render(c.drawings().scene())));
    auto cancelled = ui.confirm(300, 300, 5000, "cancel");
    ui.cancel();
    check(!await(std::move(cancelled)));
    check(await(ui.confirm(300, 300, 200, "continue")) == ui::ReviewOutcome::Elapsed);
    frame(d);
    command("xdotool search --onlyvisible --name ^sdn-controls$ windowunmap");
    waitFor([&] {
      ui.poll();
      return ui.lost;
    });
  }
}
static Json ipc(string type) {
  return js::parse(command("swaymsg -rt get_" + type));
}
static Object seat(string name) {
  auto data = ipc("seats");
  for (auto &s : data.as_array())
    if (field(s, "name") == name)
      return s.as_object();
  return {};
}
static void wayland() {
  check(g_getenv("SDN_TEST_DIR") && g_strcmp0(g_getenv("SDN_TEST_DIR"), g_getenv("XDG_RUNTIME_DIR")) == 0 &&
        g_strcmp0(getenv("WLR_BACKENDS"), "headless") == 0);
  string output = getenv("SDN_OUTPUT") ? getenv("SDN_OUTPUT") : "HEADLESS-1";
  auto target = [&]() -> Json {
    auto tree = ipc("tree");
    auto focus = get(seat("seat0"), "focus");
    for (auto &n : tree.at("nodes").as_array())
      if (field(n, "name") == output && !n.at("nodes").as_array().empty()) {
        auto &nodes = n.at("nodes").at(0).at("nodes").as_array();
        if (nodes.size() == 2) {
          for (size_t j = 0; j < 2; j++)
            if (nodes[j].at("id") == focus)
              return nodes[1 - j];
        }
      }
    return nullptr;
  };
  waitFor([&] { return !target().is_null(); }, 3500);
  g_usleep(250000);
  string ui = getenv("SDN_TEST_XWAYLAND") ? "x11" : "wayland";
  auto initial = integer(seat("seat0").at("capabilities"));
  check((initial & 3) == 3);
  for (auto capture : {"ext-image-copy", "wlr-screencopy"}) {
    check(seat("sdn-ai").at("capabilities") == 0);
    {
      Desktop d;
      const auto &app = d.state();
      check(!std::ranges::contains(d.caps["input"], "xtest") &&
            !std::ranges::contains(d.caps["capture"], "x11"));
      Options opt{{"capture", capture}, {"input", "multi-seat"}, {"overlay", ui}};
      d.open(select_backends(d.caps, opt), opt);
      if (ui == "x11" && eq(capture, "ext-image-copy")) {
        // Simulate Layer Shell rejecting the requested geometry before XWayland fallback.
        ui::GtkControls rejected;
        auto ready = rejected.open({app.w - 1, app.h, app.x, app.y, app.seat, false});
        check(ready.wait_for(std::chrono::seconds(2)) == std::future_status::ready && !ready.get(),
              "Unexpected monitor match");
      }
      Overlay display;
      CommandExecutor c(d, display);
      c.ui.start(app, ui, pump);
      check(app.name == output && app.w == 1280 && app.h == 720 &&
            app.x == (output == "HEADLESS-2" ? 1280 : 0) && app.output && app.seat);
      check((integer(seat("sdn-ai").at("capabilities")) & 3) == 3 &&
            seat("seat0").at("capabilities") == initial);
      auto f = frame(d);
      c.frames.sent(0, f.ntp, f.at);
      auto other = target();
      auto r = other.at("rect");
      auto read = [&]() {
        std::ifstream in(string(getenv("SDN_TEST_DIR")) + "/" + field(other, "name"));
        std::ostringstream o;
        o << in.rdbuf();
        return o.str();
      };
      auto before = read();
      auto act = [&](string t, Object cmd) { actOn(c, t, cmd); };
      act("click", {{"at", Array{number(r.at("x")) - app.x + number(r.at("width")) / 2,
                                 number(r.at("y")) + number(r.at("height")) / 2}}});
      waitFor([&] { return seat("sdn-ai").at("focus") == other.at("id"); });
      check(target().at("id") == other.at("id"));
      act("press", {{"key", "a"}});
      act("text", {{"text", "あ"}});
      g_usleep(100000);
      check(read() == before + "click\nkey\nunicode\n", "Unexpected target events");
      if (ui == "wayland") {
        act("click", {{"at", Array{406, 44}}});
        act("click", {{"at", Array{640, 44}}});
        act("press", {{"key", "a"}});
        act("press", {{"key", "enter"}});
        g_usleep(80000);
        c.ui.poll();
        check(c.ui.events.empty(), "Agent interacted with overlay");
        command(std::format("swaymsg -q 'seat seat0 cursor set {} 44; seat seat0 cursor press button1; "
                            "seat seat0 cursor release button1'",
                            app.x + 406));
        waitFor([&] {
          c.ui.poll();
          return !c.ui.events.empty();
        });
        check(std::get<bool>(c.ui.events.front()), "The first mic click should enable the microphone");
      }
      check(await(c.ui.render(c.drawings().scene())));
      check(await(c.ui.confirm(200, 200, 300, "Continue")) == ui::ReviewOutcome::Elapsed);
      frame(d);
    }
    waitFor([] { return seat("sdn-ai").at("capabilities") == 0; });
  }
}
static void scenes() {
  Drawings drawing{640, 360};
  auto show = [&](string name, Object fields) {
    drawing.edit(name, fields);
    std::cout << js::serialize(drawing.scene()) << '\n';
  };
  show("canvas", {{"canvas_id", "a"}, {"origin", Array{5, 5}}, {"size", Array{100, 100}}});
  show("rect", {{"canvas_id", "a"}, {"at", Array{1, 2}}, {"size", Array{8, 9}}});
  show("platter", {{"at", Array{5, 6}}, {"text", "続ける"}});
  show("circle", {{"center", Array{70, 80}}, {"radius", 10}});
  show("ink", {{"tool", "selection"}, {"gesture", "hold"}, {"points", Array{"1,2"}}});
  show("annotations.clear", {});
}
int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);
  try {
    check(argc == 2);
    return ui::run([&] {
      check(getpid() != gettid() && g_main_context_get_thread_default() != nullptr,
            "Session must use its own thread and GLib context");
      string name = argv[1];
      if (name == "scenes")
        scenes();
      else if (name == "portal")
        portal();
      else if (name == "x11")
        x11();
      else if (name == "wayland")
        wayland();
      else
        return 2;
      return 0;
    });
  } catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}
