#include "backends.hpp"
#include <libudev.h>
#include <systemd/sd-login.h>
#include <linux/input.h>
#include <errno.h>
#include <fcntl.h>

struct ActivityMonitor::Devices : NativeResource {
  DesktopContext &owner;
  DesktopState &app;
  explicit Devices(DesktopContext &ctx) : owner(ctx), app(ctx.state) {}
  char *seat{}, *session{};
  GDBusProxy *login{};
  struct udev *udev{};
  struct udev_monitor *watch{};
  bool direct{}, physical{};
  double retry{};
  struct Device {
    FileDescriptor fd;
    bool key, button;
  };
  Device devices[64]{};
  size_t count{};

  bool local_active(void) {
    if (!session) {
      const char *env = getenv("XDG_SESSION_ID");
      if (env)
        session = g_strdup(env);
      else if (sd_pid_get_session(0, &session) < 0)
        return false;
      uid_t owner;
      if (sd_session_get_uid(session, &owner) < 0 || owner != getuid() ||
          sd_session_get_seat(session, &seat) < 0)
        return false;
      g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
      if (!bus)
        return false;
      g_autoptr(GVariant) obj = g_dbus_connection_call_sync(
          bus, "org.freedesktop.login1", "/org/freedesktop/login1", "org.freedesktop.login1.Manager",
          "GetSession", g_variant_new("(s)", session), G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 1500,
          NULL, NULL);
      if (!obj)
        return false;
      const char *path;
      g_variant_get(obj, "(&o)", &path);
      login = g_dbus_proxy_new_sync(bus, G_DBUS_PROXY_FLAGS_NONE, NULL, "org.freedesktop.login1", path,
                                    "org.freedesktop.login1.Session", NULL, NULL);
    }
    if (!login || sd_session_is_active(session) <= 0)
      return false;
    g_autoptr(GVariant) locked = g_dbus_proxy_get_cached_property(login, "LockedHint");
    return locked && !g_variant_get_boolean(locked);
  }
  bool prop(struct udev_device *d, const char *key) {
    return g_strcmp0(udev_device_get_property_value(d, key), "1") == 0;
  }
  void drop(void) {
    while (count)
      devices[--count] = Device{};
  }
  bool scan(bool open_devices) {
    if (!udev)
      udev = udev_new();
    if (!udev)
      return false;
    struct udev_enumerate *e = udev_enumerate_new(udev);
    udev_enumerate_add_match_subsystem(e, "input");
    udev_enumerate_add_match_sysname(e, "event*");
    udev_enumerate_scan_devices(e);
    bool keyboard = false, pointer = false, ok = true;
    struct udev_list_entry *entry;
    udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(e)) {
      const char *path = udev_list_entry_get_name(entry);
      if (strstr(path, "/virtual/input/"))
        continue;
      struct udev_device *d = udev_device_new_from_syspath(udev, path);
      if (!d) {
        ok = false;
        break;
      }
      const char *which = udev_device_get_property_value(d, "ID_SEAT"), *node = udev_device_get_devnode(d);
      bool k = prop(d, "ID_INPUT_KEYBOARD"),
           p = prop(d, "ID_INPUT_MOUSE") || prop(d, "ID_INPUT_TOUCHPAD") ||
               prop(d, "ID_INPUT_TOUCHSCREEN") || prop(d, "ID_INPUT_TABLET");
      if ((k || p) && eq(which ? which : "seat0", seat)) {
        keyboard |= k;
        pointer |= p;
        if (!node || access(node, R_OK) || count >= G_N_ELEMENTS(devices))
          ok = false;
        else if (open_devices) {
          FileDescriptor fd(::open(node, O_RDONLY | O_CLOEXEC | O_NONBLOCK));
          int clock_id = CLOCK_MONOTONIC;
          if (fd.get() < 0 || ioctl(fd.get(), EVIOCSCLOCKID, &clock_id) < 0) {
            ok = false;
          } else
            devices[count++] = Device{.fd = std::move(fd)};
        }
      }
      udev_device_unref(d);
      if (!ok)
        break;
    }
    udev_enumerate_unref(e);
    return ok && keyboard && pointer;
  }
  void probe_devices(Capabilities *caps) {
    if (!local_active())
      return;
    if (eq(seat, "seat0") && !access("/dev/uinput", W_OK))
      offer(caps, "input", "uinput");
    if (scan(false))
      offer(caps, "activity", "evdev");
  }
  bool held(int kind) {
    for (size_t i = 0; i < count; i++)
      if (kind == CLICK ? devices[i].button : devices[i].key)
        return true;
    return false;
  }
  bool snapshot(Device *d) {
    uint8_t bits[KEY_CNT / 8] = {0};
    if (ioctl(d->fd.get(), EVIOCGKEY(sizeof bits), bits) < 0)
      return false;
    d->key = d->button = false;
    for (int i = 1; i < KEY_CNT; i++)
      if (bits[i / 8] & (1u << (i % 8))) {
        if (i >= BTN_MISC && i < KEY_OK)
          d->button = true;
        else
          d->key = true;
      }
    return true;
  }
  bool attach(void) {
    drop();
    if (!scan(true))
      return false;
    for (size_t i = 0; i < count; i++)
      if (!snapshot(&devices[i]))
        return false;
    return true;
  }
  bool monitor_open(void) {
    physical = app.activity == ActivityBackend::Evdev;
    direct = physical || app.input == InputBackend::UInput || app.capture == CaptureBackend::Drm;
    if (!direct)
      return true;
    if (!local_active())
      throw BackendError("Active unlocked local session required");
    if (!physical)
      return true;
    if (!udev)
      udev = udev_new();
    if (!udev || !(watch = udev_monitor_new_from_netlink(udev, "udev")) ||
        udev_monitor_filter_add_match_subsystem_devtype(watch, "input", NULL) < 0 ||
        udev_monitor_enable_receiving(watch) < 0 || !attach())
      throw UnsupportedBackend("activity", "Cannot monitor the physical keyboard and pointer on this seat");
    app.held[KEYBOARD] = held(KEYBOARD);
    app.held[CLICK] = held(CLICK);
    return true;
  }
  bool drain(void) {
    double at[3] = {0};
    for (size_t i = 0; i < count; i++) {
      Device *d = devices + i;
      struct input_event buf[32];
      ssize_t n;
      bool changed = false;
      while ((n = read(d->fd.get(), buf, sizeof buf)) > 0) {
        for (int j = 0; j < n / (int)sizeof *buf; j++) {
          struct input_event *e = buf + j;
          if (e->type == EV_SYN && e->code == SYN_DROPPED)
            return false;
          int kind;
          if (e->type == EV_KEY) {
            kind = e->code >= BTN_MISC && e->code < KEY_OK ? CLICK : KEYBOARD;
            changed = true;
          } else if (e->type == EV_REL)
            kind = e->code == REL_X || e->code == REL_Y ? MOTION : CLICK;
          else if (e->type == EV_ABS)
            kind = MOTION;
          else
            continue;
          double when = e->input_event_sec * 1000. + e->input_event_usec / 1000.;
          at[kind] = MAX(at[kind], when);
        }
      }
      if (!n || errno != EAGAIN || (changed && !snapshot(d)))
        return false;
    }
    if (held(CLICK) && at[MOTION])
      at[CLICK] = MAX(at[CLICK], at[MOTION]);
    for (int i = 0; i < 3; i++)
      if (at[i])
        owner.desktop.activity(i, at[i], i != MOTION && held(i));
    return true;
  }
  void monitor_check(void) {
    if (!direct)
      return;
    if (!local_active()) {
      owner.revoke_access("Local session inactive or locked");
      return;
    }
    if (!physical)
      return;
    struct udev_device *change;
    while ((change = udev_monitor_receive_device(watch))) {
      if (!strstr(udev_device_get_syspath(change), "/virtual/input/"))
        app.monitor_lost = true;
      udev_device_unref(change);
    }
    if (!app.monitor_lost && !drain())
      app.monitor_lost = true;
    if (app.paused && (held(KEYBOARD) || held(CLICK)))
      app.monitor_lost = true;
    if (app.monitor_lost) {
      owner.availability();
      if (now_ms() < retry)
        return;
      retry = now_ms() + 500;
      if (attach() && !held(KEYBOARD) && !held(CLICK))
        app.monitor_lost = false;
    }
  }
  ~Devices() {
    drop();
    if (watch)
      udev_monitor_unref(watch);
    if (udev)
      udev_unref(udev);
    g_clear_object(&login);
    g_free(seat);
    g_free(session);
  }
};
ActivityMonitor::ActivityMonitor(DesktopContext &ctx) : devices(std::make_unique<Devices>(ctx)) {
}
ActivityMonitor::~ActivityMonitor() = default;
void ActivityMonitor::probe(Capabilities *caps) {
  devices->probe_devices(caps);
}
bool ActivityMonitor::active() {
  return devices->local_active();
}
bool ActivityMonitor::open() {
  return devices->monitor_open();
}
void ActivityMonitor::poll() {
  devices->monitor_check();
}
