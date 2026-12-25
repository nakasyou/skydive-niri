#include "backends.hpp"
#include <libei.h>
#include <libportal/portal.h>
#include <math.h>

#define DESKTOP "org.freedesktop.portal.Desktop"
#define PATH "/org/freedesktop/portal/desktop"
#define RD "org.freedesktop.portal.RemoteDesktop"
#define SC "org.freedesktop.portal.ScreenCast"
#define EMPTY g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)

struct PortalImpl final : DisplayBackend {
  DesktopContext &owner;
  DesktopState &app;
  PipeWire &pipewire;
  const OutputMapper &mapOutput;
  PortalImpl(DesktopContext &ctx, PipeWire &stream, const OutputMapper &map)
      : owner(ctx), app(ctx.state), pipewire(stream), mapOutput(map) {}
  bool openInput() override { return session || sender; }
  struct Replies {
    unsigned outstanding{};
    bool failed{};
  };
  std::shared_ptr<Replies> replies = std::make_shared<Replies>();
  bool pending() const override { return replies->outstanding != 0; }
  XdpSession *xdp{};
  GDBusConnection *bus{};
  char *session{}, *mapping{};
  guint32 node{}, cursor_modes{};
  guint watch{}, owner_watch{};
  struct ei *sender{};
  struct ei_device *dev[4]{}, *text_device{};
  struct ei_region *region{};
  unsigned sequence{};

  guint32 property(const char *iface, const char *key) {
    g_autoptr(GVariant) r = g_dbus_connection_call_sync(
        bus, DESKTOP, PATH, "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", iface, key),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (!r)
      return 0;
    g_autoptr(GVariant) value = NULL;
    g_variant_get(r, "(v)", &value);
    return g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(value) : 0;
  }
  void probe(Capabilities *caps) override {
    bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus)
      return;
    g_autoptr(GVariant) ext = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
        g_variant_new("(s)", "org.gnome.Shell.Extensions.SdnControls"), G_VARIANT_TYPE("(b)"),
        G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
    gboolean enabled = false;
    if (ext)
      g_variant_get(ext, "(b)", &enabled);
    if (enabled)
      offer(caps, "overlay", "gnome");
    if (!(property(SC, "AvailableSourceTypes") & 1))
      return;
    offer(caps, "capture", "pipewire");
    cursor_modes = property(SC, "AvailableCursorModes");
    if (cursor_modes & 4)
      offer(caps, "activity", "cursor");
    if ((property(RD, "AvailableDeviceTypes") & 3) != 3)
      return;
    if (property(RD, "version") >= 2)
      offer(caps, "input", "libei");
    offer(caps, "input", "notify");
  }

  // libportal sends Notify* without a reply. Retain the handle from this
  // process's one CreateSession so input errors can still revoke control.
  static void remember_session(GDBusConnection *, const char *, const char *, const char *, const char *,
                               GVariant *response, void *data) {
    auto &session = static_cast<PortalImpl *>(data)->session;
    g_autoptr(GVariant) fields = g_variant_get_child_value(response, 1);
    if (!session)
      g_variant_lookup(fields, "session_handle", "s", &session);
  }
  static void owner_lost(GDBusConnection *, const char *, void *data) {
    static_cast<PortalImpl *>(data)->owner.revoke_access("Portal service disconnected");
  }
  static void closed(XdpSession *, void *data) {
    static_cast<PortalImpl *>(data)->owner.revoke_access("Portal session closed");
  }
  struct PortalCall {
    GAsyncResult *result{};
    ~PortalCall() { g_clear_object(&result); }
    static void done(GObject *, GAsyncResult *r, void *data) {
      auto p = static_cast<std::shared_ptr<PortalCall> *>(data);
      (*p)->result = G_ASYNC_RESULT(g_object_ref(r));
      delete p;
    }
    bool wait(GCancellable *cancel, const DesktopState &app) {
      auto end = now_ms() + 90000;
      while (!result && !app.quit && !interrupted && now_ms() < end) {
        while (g_main_context_iteration(g_main_context_get_thread_default(), false)) {
        }
        g_usleep(5000);
      }
      if (result && !app.quit && !interrupted)
        return true;
      g_cancellable_cancel(cancel);
      return false;
    }
  };
  bool complete(void) { return dev[MOVE] && dev[BUTTON] && dev[KEY] && dev[SCROLL] && region; }
  void forget(struct ei_device *d) {
    if (text_device && text_device == d)
      text_device = ei_device_unref(text_device);
    for (int i = 0; i < 4; i++)
      if (dev[i] == d && d) {
        if (i == MOVE)
          region = ei_region_unref(region);
        dev[i] = ei_device_unref(d);
      }
  }
  void resume(struct ei_device *d) {
    static const enum ei_device_capability cap[] = {EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_KEYBOARD,
                                                    EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL};
    for (int i = 0; i < 4; i++) {
      if (dev[i] || !ei_device_has_capability(d, cap[i]))
        continue;
      if (i == MOVE) {
        struct ei_region *r;
        for (int j = 0; (r = ei_device_get_region(d, j)); j++) {
          const char *id = ei_region_get_mapping_id(r);
          if ((mapping && id) ? eq(mapping, id) : (!ei_device_get_region(d, 1) && app.single)) {
            region = ei_region_ref(r);
            break;
          }
        }
        if (!region)
          continue;
      }
      dev[i] = ei_device_ref(d);
    }
#ifdef HAVE_EI_TEXT
    if (!text_device && ei_device_has_capability(d, EI_DEVICE_CAP_TEXT))
      text_device = ei_device_ref(d);
#endif
    ei_device_start_emulating(d, ++sequence);
  }
  void poll(void) override {
    if (replies->failed)
      owner.revoke_access("RemoteDesktop input failed");
    if (session && g_dbus_connection_is_closed(bus))
      owner.revoke_access("Portal disconnected");
    if (!sender)
      return;
    ei_dispatch(sender);
    struct ei_event *e;
    while ((e = ei_get_event(sender))) {
      switch (ei_event_get_type(e)) {
      case EI_EVENT_DISCONNECT:
        owner.revoke_access("EIS disconnected");
        break;
      case EI_EVENT_SEAT_ADDED:
        ei_seat_bind_capabilities(ei_event_get_seat(e), EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                  EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL,
#ifdef HAVE_EI_TEXT
                                  EI_DEVICE_CAP_TEXT,
#endif
                                  NULL);
        break;
      case EI_EVENT_DEVICE_RESUMED:
        resume(ei_event_get_device(e));
        break;
      case EI_EVENT_DEVICE_PAUSED:
      case EI_EVENT_DEVICE_REMOVED:
        // Unrelated devices do not change the selected control level.
        forget(ei_event_get_device(e));
        app.input_lost = !complete() || (app.utf8 && !text_device);
        owner.availability();
        break;
      default:
        break;
      }
      ei_event_unref(e);
    }
    app.input_lost = !complete() || (app.utf8 && !text_device);
  }
  bool eis_open(void) {
    g_autoptr(GError) err = nullptr;
    int fd = xdp_session_connect_to_eis(xdp, &err);
    g_autofree char *remote = err ? g_dbus_error_get_remote_error(err) : nullptr;
    bool unavailable = g_error_matches(err, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED) ||
                       g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
                       g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED) ||
                       g_strcmp0(remote, "org.freedesktop.portal.Error.NotSupported") == 0;
    if (fd < 0) {
      if (unavailable && app.auto_input) {
        app.input = InputBackend::Notify;
        return true;
      }
      throw BackendError("ConnectToEIS unavailable or permission denied");
    }
    sender = ei_new_sender(NULL);
    if (!sender) {
      close(fd);
      throw BackendError("Cannot create EIS sender");
    }
    // ei_setup_backend_fd takes ownership of fd. Release it through the context.
    if (ei_setup_backend_fd(sender, fd) < 0) {
      sender = ei_unref(sender);
      throw BackendError("Cannot connect to EIS");
    }
    double until = now_ms() + 3000;
    while (!complete() && now_ms() < until && !app.quit) {
      while (g_main_context_iteration(g_main_context_get_thread_default(), FALSE)) {
      }
      poll();
      g_usleep(5000);
    }
    if (!complete() || app.quit)
      throw BackendError("EIS device mapping incomplete");
    app.utf8 = text_device != NULL;
    return true;
  }
  Grab openCapture() override {
    bool remote = app.input == InputBackend::LibEi || app.input == InputBackend::Notify;

    if (!bus)
      throw BackendError("No portal connection");
    g_autoptr(XdpPortal) portal = xdp_portal_new();
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    g_autoptr(GError) err = nullptr;
    const auto cursor = app.activity == ActivityBackend::Cursor ? XDP_CURSOR_MODE_METADATA
                        : (!cursor_modes || (cursor_modes & 1)) ? XDP_CURSOR_MODE_HIDDEN
                                                                : XDP_CURSOR_MODE_EMBEDDED;
    owner_watch = g_bus_watch_name_on_connection(bus, DESKTOP, G_BUS_NAME_WATCHER_FLAGS_NONE, nullptr,
                                                 owner_lost, this, nullptr);
    auto create = std::make_shared<PortalCall>();
    auto user = new std::shared_ptr(create);
    if (remote) {
      watch = g_dbus_connection_signal_subscribe(bus, DESKTOP, "org.freedesktop.portal.Request", "Response",
                                                 nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE,
                                                 remember_session, this, nullptr);
      xdp_portal_create_remote_desktop_session_full(
          portal, XdpDeviceType(XDP_DEVICE_KEYBOARD | XDP_DEVICE_POINTER), XDP_OUTPUT_MONITOR,
          XDP_REMOTE_DESKTOP_FLAG_NONE, cursor, XDP_PERSIST_MODE_NONE, nullptr, cancel, PortalCall::done,
          user);
    } else
      xdp_portal_create_screencast_session(portal, XDP_OUTPUT_MONITOR, XDP_SCREENCAST_FLAG_NONE, cursor,
                                           XDP_PERSIST_MODE_NONE, nullptr, cancel, PortalCall::done, user);
    if (!create->wait(cancel, app))
      throw BackendError("Portal request cancelled");
    if (watch) {
      g_dbus_connection_signal_unsubscribe(bus, watch);
      watch = 0;
    }
    xdp = remote ? xdp_portal_create_remote_desktop_session_finish(portal, create->result, &err)
                 : xdp_portal_create_screencast_session_finish(portal, create->result, &err);
    if (!xdp)
      throw BackendError(string("Portal denied: ") + err->message);
    g_signal_connect(xdp, "closed", G_CALLBACK(closed), this);
    auto start = std::make_shared<PortalCall>();
    xdp_session_start(xdp, nullptr, cancel, PortalCall::done, new std::shared_ptr(start));
    if (!start->wait(cancel, app) || !xdp_session_start_finish(xdp, start->result, &err))
      throw BackendError("Portal Start denied or cancelled");
    if (remote && (xdp_session_get_devices(xdp) & 3) != 3)
      throw BackendError("Keyboard or pointer access not granted");
    auto streams = xdp_session_get_streams(xdp);
    g_autoptr(GVariant) info = nullptr;
    if (!streams || g_variant_n_children(streams) != 1)
      throw BackendError("Select exactly one monitor");
    g_variant_get_child(streams, 0, "(u@a{sv})", &node, &info);
    guint32 source = 0;
    if (g_variant_lookup(info, "source_type", "u", &source) && source != 1)
      throw BackendError("Monitor access required");
    g_variant_lookup(info, "mapping_id", "s", &mapping);
    bool size = g_variant_lookup(info, "size", "(ii)", &app.w, &app.h);
    bool pos = g_variant_lookup(info, "position", "(ii)", &app.x, &app.y);
    if (size && !pos)
      app.x = INT_MIN;
    const char *name = NULL;
    g_variant_lookup(info, "connector", "&s", &name);
    if (!size || !mapOutput(name)) {
      if (!size || !pos || app.overlay == OverlayBackend::Wayland || app.input == InputBackend::MultiSeat)
        throw BackendError("Cannot identify the selected Portal monitor");
      app.name = "portal-" + std::to_string(node);
    }
    if (getenv("SDN_OUTPUT") && app.name != getenv("SDN_OUTPUT"))
      throw BackendError("Shared monitor differs from SDN_OUTPUT");
    if (app.input == InputBackend::LibEi && !eis_open())
      return {};
    if (app.input == InputBackend::Notify && (!session || !g_variant_is_object_path(session)))
      throw BackendError("Missing Portal session handle");
    int fd = xdp_session_open_pipewire_remote(xdp);
    if (fd < 0)
      throw BackendError("Cannot open approved PipeWire stream");
    return pipewire.open(fd, node);
  }
  bool text(const char *s) override {
#ifdef HAVE_EI_TEXT
    if (text_device && g_utf8_validate(s, -1, NULL) && g_utf8_strlen(s, -1) <= 16) {
      ei_device_text_utf8(text_device, s);
      ei_device_frame(text_device, ei_now(sender));
      ei_dispatch(sender);
      return true;
    }
#endif
    return false;
  }
  bool send(int type, int code, int a, int b) override {
    if (sender) {
      struct ei_device *d = dev[type];
      if (!d)
        return false;
      if (type == MOVE)
        ei_device_pointer_motion_absolute(
            d, ei_region_get_x(region) + a * (double)ei_region_get_width(region) / app.w,
            ei_region_get_y(region) + b * (double)ei_region_get_height(region) / app.h);
      if (type == KEY)
        ei_device_keyboard_key(d, code, a);
      if (type == BUTTON)
        ei_device_button_button(d, code, a);
      if (type == SCROLL)
        ei_device_scroll_discrete(d, a * 120, -b * 120);
      ei_device_frame(d, ei_now(sender));
      ei_dispatch(sender);
      return true;
    }
    const char *methods[] = {"NotifyPointerMotionAbsolute", "NotifyKeyboardKeycode", "NotifyPointerButton",
                             "NotifyPointerAxis"};
    GVariant *args;
    if (type == MOVE)
      args = g_variant_new("(o@a{sv}udd)", session, EMPTY, node, (double)a, (double)b);
    else if (type == SCROLL)
      args = g_variant_new("(o@a{sv}dd)", session, EMPTY, a * 10., b * -10.);
    else
      args = g_variant_new("(o@a{sv}iu)", session, EMPTY, code, (guint32)a);
    // Completion owns only the reply counter, never the session. Key-up
    // cleanup is sent in order on this same connection, even during shutdown.
    struct NotifyCall {
      std::shared_ptr<Replies> replies;
    };
    ++replies->outstanding;
    g_dbus_connection_call(
        bus, DESKTOP, PATH, RD, methods[type], args, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 1000,
        nullptr,
        [](GObject *source, GAsyncResult *result, void *data) {
          std::unique_ptr<NotifyCall> call(static_cast<NotifyCall *>(data));
          g_autoptr(GVariant) reply =
              g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, nullptr);
          call->replies->failed |= !reply;
          --call->replies->outstanding;
        },
        new NotifyCall{replies});
    return true;
  }
  ~PortalImpl() override {
    if (sender) {
      for (int i = 0; i < 4; i++)
        forget(dev[i]);
      forget(text_device);
      ei_unref(sender);
    }
    if (owner_watch)
      g_bus_unwatch_name(owner_watch);
    if (watch)
      g_dbus_connection_signal_unsubscribe(bus, watch);
    if (xdp) {
      g_signal_handlers_disconnect_by_func(xdp, (gpointer)closed, this);
      xdp_session_close(xdp);
      g_clear_object(&xdp);
    }
    g_clear_pointer(&mapping, g_free);
    g_clear_pointer(&session, g_free);
    g_clear_object(&bus);
  }
};
std::unique_ptr<DisplayBackend> makePortal(DesktopContext &ctx, PipeWire &pw, const OutputMapper &map) {
  return std::make_unique<PortalImpl>(ctx, pw, map);
}
