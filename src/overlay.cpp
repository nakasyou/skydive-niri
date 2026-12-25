#include "controls.hpp"
#include <format>
static string hex(string_view data) {
  string s;
  for (unsigned char c : data)
    s += std::format("{:02x}", c);
  return s;
}
static string unhex(string_view data) {
  check(data.size() % 2 == 0);
  string s;
  for (size_t i = 0; i + 1 < data.size(); i += 2) {
    int a = g_ascii_xdigit_value(data[i]), b = g_ascii_xdigit_value(data[i + 1]);
    check(a >= 0 && b >= 0);
    s += char(16 * a + b);
  }
  check(g_utf8_validate(s.c_str(), s.size(), nullptr));
  return s;
}
static constexpr auto service = "org.gnome.Shell.Extensions.SdnControls";
static constexpr auto path = "/org/gnome/Shell/Extensions/SdnControls";
Overlay::~Overlay() {
  if (bus) {
    if (sub)
      g_dbus_connection_signal_unsubscribe(bus, sub);
    if (watch)
      g_bus_unwatch_name(watch);
    g_dbus_connection_close_sync(bus, nullptr, nullptr);
    g_clear_object(&bus);
  }
}
template <class T> T Overlay::await(std::future<T> result, int timeout, const Pump &pump) {
  auto end = now_ms() + timeout;
  while (result.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
    poll();
    check(!lost, "Overlay closed");
    check(now_ms() < end, "Overlay timed out");
    pump();
  }
  return result.get();
}
void Overlay::start(const DesktopState &app, string backend, const Pump &pump) {
  if (backend != "gnome") {
    gtk = std::make_unique<ui::GtkControls>();
    check(await(gtk->open({app.w, app.h, app.x, app.y, app.seat, backend == "x11"}), 2000, pump),
          "Overlay unavailable");
    return;
  }
  g_autofree auto address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
  check(address, "No session bus");
  bus = g_dbus_connection_new_for_address_sync(
      address,
      GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                           G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
      nullptr, nullptr, nullptr);
  check(bus, "No GNOME connection");
  sub = g_dbus_connection_signal_subscribe(
      bus, service, service, "Event", path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
      [](auto *, auto, auto, auto, auto, GVariant *data, void *user) {
        const char *line;
        g_variant_get(data, "(&s)", &line);
        static_cast<Overlay *>(user)->inbox->lines.emplace_back(line);
      },
      this, nullptr);
  watch = g_bus_watch_name_on_connection(
      bus, service, G_BUS_NAME_WATCHER_FLAGS_NONE, nullptr,
      [](auto *, auto, void *p) { static_cast<Overlay *>(p)->lost = true; }, this, nullptr);
  gnomeCommand(std::format("open {} {} {} {}", app.w, app.h, app.x, app.y));
  check(gnomeReply("ui_ready", 2000, pump) == "ui_ready 1", "GNOME overlay unavailable");
}
void Overlay::gnomeCommand(string line, std::function<void(string)> done) {
  check(bus, "No overlay");
  struct Call {
    std::weak_ptr<Inbox> inbox;
    std::function<void(string)> done;
  };
  g_dbus_connection_call(
      bus, service, path, service, "Command", g_variant_new("(s)", line.c_str()), G_VARIANT_TYPE("(s)"),
      G_DBUS_CALL_FLAGS_NONE, 1500, nullptr,
      [](GObject *source, GAsyncResult *result, void *data) {
        std::unique_ptr<Call> call(static_cast<Call *>(data));
        g_autoptr(GVariant) reply =
            g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, nullptr);
        auto box = call->inbox.lock();
        if (!box)
          return;
        if (!reply) {
          box->failed = true;
          return;
        }
        const char *value;
        g_variant_get(reply, "(&s)", &value);
        if (call->done)
          call->done(value);
        else if (*value)
          box->lines.emplace_back(value);
      },
      new Call{inbox, std::move(done)});
}
void Overlay::poll() {
  if (gtk) {
    lost = !gtk->poll(events);
    return;
  }
  lost |= inbox->failed;
  std::erase_if(inbox->lines, [&](const auto &s) {
    if (s.starts_with("ui_confirm_")) {
      if (review && !inbox->pendingCancels) {
        if (s == "ui_confirm_ok")
          review->set_value(ui::ReviewOutcome::Continued);
        else if (s == "ui_confirm_elapsed")
          review->set_value(ui::ReviewOutcome::Elapsed);
        else
          review->set_value(ui::cancelledReview);
        review.reset();
      }
    } else if (s.starts_with("ui_text ")) {
      string value = unhex(s.substr(8));
      g_strstrip(value.data());
      events.emplace_back(string(value.c_str()));
    } else if (s.starts_with("ui_mic "))
      events.emplace_back(s == "ui_mic 1");
    else if (s == "ui_close")
      lost = true;
    else
      return false;
    return true;
  });
}
string Overlay::gnomeReply(string prefix, int timeout, const Pump &pump) {
  auto end = now_ms() + timeout;
  do {
    poll();
    check(!lost, "Overlay closed");
    auto &lines = inbox->lines;
    for (auto it = lines.begin(); it != lines.end(); ++it)
      if (it->starts_with(prefix)) {
        auto r = *it;
        lines.erase(it);
        return r;
      }
    pump();
  } while (now_ms() < end);
  return {};
}
void Overlay::task(string s) {
  if (g_utf8_strlen(s.c_str(), -1) > 250)
    s.resize(g_utf8_offset_to_pointer(s.c_str(), 250) - s.c_str());
  if (gtk)
    gtk->task(std::move(s));
  else
    gnomeCommand(s.empty() ? "task_clear" : "task_hex " + hex(s));
}
void Overlay::microphone(bool on) {
  if (gtk)
    gtk->microphone(on);
  else
    gnomeCommand(on ? "mic_state 1" : "mic_state 0");
}
void Overlay::pointer(int x, int y, bool click) {
  if (gtk)
    gtk->pointer(x, y, click);
  else
    gnomeCommand(std::format("{} {} {}", click ? "click" : "move", x, y));
}
void Overlay::angle(double degrees) {
  if (gtk)
    gtk->angle(degrees);
  else
    gnomeCommand(std::format("angle {}", degrees));
}
std::future<bool> Overlay::render(Object scene) {
  if (gtk)
    return gtk->render(std::move(scene));
  auto result = std::make_shared<std::promise<bool>>();
  auto key = std::format("scene {} ", ++serial);
  gnomeCommand(key + encode(scene, 1 << 20),
               [result, key](string reply) { result->set_value(reply == key + "ok"); });
  return result->get_future();
}
std::future<ui::ReviewResponse> Overlay::confirm(int x, int y, int ms, string text) {
  if (gtk)
    return gtk->confirm(x, y, ms, std::move(text));
  gnomeCommand(std::format("confirm_hex {} {} {} {}", x, y, ms, hex(text)));
  return review.emplace().get_future();
}
void Overlay::cancel() {
  if (gtk)
    gtk->cancel();
  else if (review) {
    review->set_value(ui::cancelledReview);
    review.reset();
    // Signals and method replies share this D-Bus connection. Ignore replies
    // to the previous review until Shell has processed its cancellation.
    ++inbox->pendingCancels;
    gnomeCommand("confirm_cancel", [weak = std::weak_ptr(inbox)](string) {
      if (auto box = weak.lock()) {
        std::erase_if(box->lines, [](const auto &s) { return s.starts_with("ui_confirm_"); });
        --box->pendingCancels;
      }
    });
  }
}
