#include "sdn.h"
#include <libei.h>
#include <gio/gunixfdlist.h>
#include <math.h>

#define DESKTOP "org.freedesktop.portal.Desktop"
#define PATH "/org/freedesktop/portal/desktop"
#define RD "org.freedesktop.portal.RemoteDesktop"
#define SC "org.freedesktop.portal.ScreenCast"
#define EMPTY g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)

static GDBusConnection *bus;
static char *session, *mapping;
static guint32 node, cursor_modes;
static guint watch, owner_watch;
static struct ei *sender;
static struct ei_device *dev[4], *text_device;
static struct ei_region *region;
static unsigned sequence;

static guint32 property(const char *iface, const char *key) {
  g_autoptr(GVariant) r = g_dbus_connection_call_sync(bus, DESKTOP, PATH, "org.freedesktop.DBus.Properties",
                                                      "Get", g_variant_new("(ss)", iface, key),
                                                      G_VARIANT_TYPE("(v)"), 0, 2000, NULL, NULL);
  if (!r)
    return 0;
  g_autoptr(GVariant) value = NULL;
  g_variant_get(r, "(v)", &value);
  return g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(value) : 0;
}
void probe_portal(Json *caps) {
  bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
  if (!bus)
    return;
  g_autoptr(GVariant) ext = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner",
      g_variant_new("(s)", "org.gnome.Shell.Extensions.SdnControls"), G_VARIANT_TYPE("(b)"), 0, 1000, NULL,
      NULL);
  gboolean enabled = false;
  if (ext)
    g_variant_get(ext, "(b)", &enabled);
  g_autofree char *gjs = g_find_program_in_path("gjs");
  if (enabled && gjs)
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
typedef struct {
  const char *path;
  GVariant *reply;
} Request;
static void response_received(GDBusConnection *b, const char *sender, const char *path, const char *iface,
                              const char *name, GVariant *reply, gpointer data) {
  Request *r = data;
  if (r->path && !r->reply && eq(path, r->path))
    r->reply = g_variant_ref(reply);
}
static void owner_lost(GDBusConnection *b, const char *name, gpointer data) {
  revoke_access("Portal service disconnected");
}
static void closed(GDBusConnection *b, const char *sender, const char *path, const char *iface,
                   const char *name, GVariant *reply, gpointer data) {
  revoke_access("Portal session closed");
}
static bool request(const char *iface, const char *method, GVariant *args, GVariant **results) {
  Request r = {0};
  guint sub = g_dbus_connection_signal_subscribe(bus, DESKTOP, "org.freedesktop.portal.Request", "Response",
                                                 NULL, NULL, 0, response_received, &r, NULL);
  g_autoptr(GError) err = NULL;
  g_autoptr(GVariant) handle = g_dbus_connection_call_sync(bus, DESKTOP, PATH, iface, method, args,
                                                           G_VARIANT_TYPE("(o)"), 0, 5000, NULL, &err);
  if (handle)
    g_variant_get(handle, "(&o)", &r.path);
  double deadline = now_ms() + 90000;
  while (handle && !r.reply && !app.quit && now_ms() < deadline) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    struct pollfd p = {.fd = 0, .events = POLLIN};
    if (poll(&p, 1, 5) > 0)
      break;
  }
  g_dbus_connection_signal_unsubscribe(bus, sub);
  if (!r.reply)
    FAIL("Portal %s: %s", method, err ? err->message : "request cancelled or timed out");
  guint32 code;
  g_variant_get(r.reply, "(u@a{sv})", &code, results);
  g_variant_unref(r.reply);
  if (code || app.quit)
    FAIL("Portal %s denied, cancelled or failed (%u)", method, code);
  return true;
}
static int remote_fd(const char *iface, const char *method, bool *unavailable) {
  g_autoptr(GUnixFDList) files = NULL;
  g_autoptr(GError) err = NULL;
  g_autoptr(GVariant) h = g_dbus_connection_call_with_unix_fd_list_sync(
      bus, DESKTOP, PATH, iface, method, g_variant_new("(o@a{sv})", session, EMPTY), G_VARIANT_TYPE("(h)"),
      0, 5000, NULL, &files, NULL, &err);
  if (!h || !files) {
    if (err && unavailable) {
      g_autofree char *remote = g_dbus_error_get_remote_error(err);
      *unavailable = g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
                     g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED) ||
                     g_strcmp0(remote, "org.freedesktop.portal.Error.NotSupported") == 0;
    }
    return -1;
  }
  gint32 index;
  g_variant_get(h, "(h)", &index);
  return g_unix_fd_list_get(files, index, NULL);
}
static bool complete(void) { return dev[MOVE] && dev[BUTTON] && dev[KEY] && dev[SCROLL] && region; }
static void forget(struct ei_device *d) {
  if (text_device && text_device == d)
    text_device = ei_device_unref(text_device);
  for (int i = 0; i < 4; i++)
    if (dev[i] == d && d) {
      if (i == MOVE)
        region = ei_region_unref(region);
      dev[i] = ei_device_unref(d);
    }
}
static void resume(struct ei_device *d) {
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
void portal_check(void) {
  if (session && g_dbus_connection_is_closed(bus))
    revoke_access("Portal disconnected");
  if (!sender)
    return;
  ei_dispatch(sender);
  struct ei_event *e;
  while ((e = ei_get_event(sender))) {
    switch (ei_event_get_type(e)) {
    case EI_EVENT_DISCONNECT:
      revoke_access("EIS disconnected");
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
      availability();
      break;
    default:
      break;
    }
    ei_event_unref(e);
  }
  app.input_lost = !complete() || (app.utf8 && !text_device);
}
static bool eis_open(void) {
  bool unavailable = false;
  int fd = !session ? 4 : remote_fd(RD, "ConnectToEIS", &unavailable);
  if (fd < 0) {
    if (unavailable && app.auto_input) {
      strcpy(app.input, "notify");
      return true;
    }
    FAIL("ConnectToEIS unavailable or permission denied");
  }
  sender = ei_new_sender(NULL);
  if (!sender) {
    close(fd);
    FAIL("Cannot create EIS sender");
  }
  // ei_setup_backend_fd takes ownership of fd. Release it through the context.
  if (ei_setup_backend_fd(sender, fd) < 0) {
    sender = ei_unref(sender);
    FAIL("Cannot connect to EIS");
  }
  double until = now_ms() + 3000;
  while (!complete() && now_ms() < until && !app.quit) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    portal_check();
    g_usleep(5000);
  }
  if (!complete() || app.quit)
    FAIL("EIS device mapping incomplete");
  app.utf8 = text_device != NULL;
  return true;
}
static bool request_streams(bool remote, GVariant **streams) {
  const char *iface = remote ? RD : SC;
  GVariantBuilder opts;
  g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
  g_autofree char *token = g_strdup_printf("sdn_%u_%u", getpid(), g_random_int());
  g_variant_builder_add(&opts, "{sv}", "session_handle_token", g_variant_new_string(token));
  g_autoptr(GVariant) create = NULL, devices = NULL, sources = NULL, start = NULL;
  if (!request(iface, "CreateSession", g_variant_new("(a{sv})", &opts), &create))
    return false;
  if (!g_variant_lookup(create, "session_handle", "s", &session) || !g_variant_is_object_path(session))
    FAIL("Invalid Portal session");
  owner_watch = g_bus_watch_name_on_connection(bus, DESKTOP, G_BUS_NAME_WATCHER_FLAGS_NONE, NULL,
                                               owner_lost, NULL, NULL);
  watch = g_dbus_connection_signal_subscribe(bus, DESKTOP, "org.freedesktop.portal.Session", "Closed",
                                             session, NULL, 0, closed, NULL, NULL);
  if (remote) {
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&opts, "{sv}", "types", g_variant_new_uint32(3));
    if (!request(RD, "SelectDevices", g_variant_new("(oa{sv})", session, &opts), &devices))
      return false;
  }
  g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&opts, "{sv}", "types", g_variant_new_uint32(1));
  if (cursor_modes)
    g_variant_builder_add(&opts, "{sv}", "cursor_mode",
                          g_variant_new_uint32(eq(app.activity, "cursor") ? 4
                                               : (cursor_modes & 1)       ? 1
                                                                          : 2));
  if (!request(SC, "SelectSources", g_variant_new("(oa{sv})", session, &opts), &sources))
    return false;
  if (!request(iface, "Start", g_variant_new("(os@a{sv})", session, "", EMPTY), &start))
    return false;
  guint32 mask = 0;
  if (remote && (!g_variant_lookup(start, "devices", "u", &mask) || (mask & 3) != 3))
    FAIL("Keyboard or pointer access not granted");
  *streams = g_variant_lookup_value(start, "streams", G_VARIANT_TYPE("a(ua{sv})"));
  return true;
}
bool portal_open(void) {
  if (!bus)
    FAIL("No portal connection");
  g_autoptr(GVariant) streams = NULL, info = NULL;
  const char *approved = getenv("SDN_TRAY_STREAMS");
  if (approved) {
    // The tray owns this session. Descriptors 4 and 5 carry EIS and PipeWire.
    if (!eq(app.input, "libei"))
      FAIL("Tray access requires libei");
    streams = g_variant_parse(G_VARIANT_TYPE("a(ua{sv})"), approved, NULL, NULL, NULL);
  } else if (!request_streams(eq(app.input, "libei") || eq(app.input, "notify"), &streams))
    return false;
  if (!streams || g_variant_n_children(streams) != 1)
    FAIL("Select exactly one monitor");
  g_variant_get_child(streams, 0, "(u@a{sv})", &node, &info);
  guint32 source = 0;
  if (g_variant_lookup(info, "source_type", "u", &source) && source != 1)
    FAIL("Monitor access required");
  g_variant_lookup(info, "mapping_id", "s", &mapping);
  bool size = g_variant_lookup(info, "size", "(ii)", &app.w, &app.h);
  bool pos = g_variant_lookup(info, "position", "(ii)", &app.x, &app.y);
  if (size && !pos)
    app.x = INT_MIN;
  const char *name = NULL;
  g_variant_lookup(info, "connector", "&s", &name);
  if (!size || !map_output(name)) {
    if (!size || !pos || eq(app.overlay, "wayland") || eq(app.input, "multi-seat"))
      FAIL("Cannot identify the selected Portal monitor");
    snprintf(app.name, sizeof app.name, "portal-%u", node);
  }
  if (getenv("SDN_OUTPUT") && !eq(getenv("SDN_OUTPUT"), app.name))
    FAIL("Shared monitor differs from SDN_OUTPUT");
  if (eq(app.input, "libei") && !eis_open())
    return false;
  int fd = !session ? 5 : remote_fd(SC, "OpenPipeWireRemote", NULL);
  if (fd < 0)
    FAIL("Cannot open approved PipeWire stream");
  return pw_open_capture(fd, node);
}
bool portal_text(const char *s) {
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
bool portal_input(int type, int code, int a, int b) {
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
  g_autoptr(GVariant) r =
      g_dbus_connection_call_sync(bus, DESKTOP, PATH, RD, methods[type], args, NULL, 0, 1000, NULL, NULL);
  if (!r)
    revoke_access("RemoteDesktop input failed");
  return r != NULL;
}
void portal_close(void) {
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
  if (session && g_variant_is_object_path(session)) {
    g_autoptr(GVariant) r = g_dbus_connection_call_sync(
        bus, DESKTOP, session, "org.freedesktop.portal.Session", "Close", NULL, NULL, 0, 1000, NULL, NULL);
  }
  g_free(mapping);
  g_free(session);
  g_clear_object(&bus);
}
