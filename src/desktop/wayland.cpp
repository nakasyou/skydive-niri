#include "backends.hpp"
#include <errno.h>
#include <wayland-client.h>
#include <sys/mman.h>
#include <xkbcommon/xkbcommon.h>
#include "ext-image-capture-source-v1.h"
#include "ext-image-copy-capture-v1.h"
#include "wlr-screencopy-unstable-v1.h"
#include "virtual-keyboard-unstable-v1.h"
#include "wlr-virtual-pointer-unstable-v1.h"
#include "xdg-output-unstable-v1.h"

typedef struct {
  uint32_t id;
  struct wl_output *obj;
  char name[160];
  int x, y, w, h, pw, ph, scale, transform;
} Output;
typedef struct {
  uint32_t id, caps;
  struct wl_seat *obj;
  char name[100];
} Seat;
struct WaylandConnection : NativeResource {
  // Registry objects and long-lived proxies belong to this display connection.
  std::vector<wl_proxy *> proxies;
  template <class T> T *retain(T *object) {
    if (object)
      proxies.push_back(reinterpret_cast<wl_proxy *>(object));
    return object;
  }
  ~WaylandConnection() {
    for (auto proxy : proxies | std::views::reverse)
      wl_proxy_destroy(proxy);
    if (d)
      wl_display_disconnect(d);
  }
  struct wl_display *d;
  struct wl_shm *shm;
  struct zxdg_output_manager_v1 *logical;
  struct ext_image_copy_capture_manager_v1 *ext;
  struct ext_output_image_capture_source_manager_v1 *source;
  struct zwlr_screencopy_manager_v1 *wlr;
  struct zwp_virtual_keyboard_manager_v1 *keyboard;
  struct zwlr_virtual_pointer_manager_v1 *pointer;
  Output screen[32];
  Seat seats[16];
  int outputs, count;
  bool layer, compositor, invalid, ready;
};
struct WaylandImpl final : DisplayBackend {
  DesktopContext &owner;
  DesktopState &app;
  explicit WaylandImpl(DesktopContext &context) : owner(context), app(context.state) {}
  WaylandConnection control{};
  Output *target{};
  Seat *human{}, *agent{};
  struct zwlr_virtual_pointer_v1 *mouse{};
  struct zwp_virtual_keyboard_v1 *kbd{};
  struct xkb_state *state{};

#define DISPATCH(name)                                                                                     \
  static int name(const void *data, void *proxy, uint32_t opcode, const struct wl_message *msg,            \
                  union wl_argument *args)
#define listen(obj, cb, ptr) wl_proxy_add_dispatcher((struct wl_proxy *)(obj), cb, ptr, NULL)
  DISPATCH(ignore_event) { return 0; }
  DISPATCH(seat_event) {
    Seat *s = (Seat *)data;
    if (eq(msg->name, "name"))
      g_strlcpy(s->name, args[0].s, sizeof s->name);
    if (eq(msg->name, "capabilities"))
      s->caps = args[0].u;
    return 0;
  }
  DISPATCH(output_event) {
    Output *o = (Output *)data;
    if (eq(msg->name, "name"))
      g_strlcpy(o->name, args[0].s, sizeof o->name);
    if (eq(msg->name, "mode") && (args[0].u & WL_OUTPUT_MODE_CURRENT)) {
      o->pw = args[1].i;
      o->ph = args[2].i;
    }
    if (eq(msg->name, "geometry"))
      o->transform = args[7].i;
    if (eq(msg->name, "scale"))
      o->scale = MAX(1, args[0].i);
    if (eq(msg->name, "logical_size")) {
      o->w = args[0].i;
      o->h = args[1].i;
    }
    if (eq(msg->name, "logical_position")) {
      o->x = args[0].i;
      o->y = args[1].i;
    }
    return 0;
  }
  static void global(void *data, struct wl_registry *reg, uint32_t id, const char *name, uint32_t v) {
    WaylandConnection *c = (WaylandConnection *)data;
#define BIND(iface, version)                                                                               \
  c->retain((struct iface *)wl_registry_bind(reg, id, &iface##_interface, MIN(v, (uint32_t)(version))))
    if (eq(name, "wl_output")) {
      if (c->ready || c->outputs >= 32) {
        c->invalid = true;
        return;
      }
      Output *o = &c->screen[c->outputs++];
      o->id = id;
      o->scale = 1;
      o->obj = BIND(wl_output, 4);
      listen(o->obj, output_event, o);
    } else if (eq(name, "wl_seat") && v >= 2 && c->count < 16) {
      Seat *s = &c->seats[c->count++];
      s->id = id;
      s->obj = BIND(wl_seat, 2);
      listen(s->obj, seat_event, s);
    } else if (eq(name, "wl_compositor"))
      c->compositor = v >= 4;
    else if (eq(name, "zwlr_layer_shell_v1"))
      c->layer = v >= 4;
    else if (eq(name, "wl_shm")) {
      c->shm = BIND(wl_shm, 1);
      listen(c->shm, ignore_event, NULL);
    } else if (eq(name, "zxdg_output_manager_v1"))
      c->logical = BIND(zxdg_output_manager_v1, 3);
    else if (eq(name, "zwlr_screencopy_manager_v1"))
      c->wlr = BIND(zwlr_screencopy_manager_v1, 1);
    else if (eq(name, "ext_image_copy_capture_manager_v1"))
      c->ext = BIND(ext_image_copy_capture_manager_v1, 1);
    else if (eq(name, "ext_output_image_capture_source_manager_v1"))
      c->source = BIND(ext_output_image_capture_source_manager_v1, 1);
    else if (eq(name, "zwp_virtual_keyboard_manager_v1"))
      c->keyboard = BIND(zwp_virtual_keyboard_manager_v1, 1);
    else if (eq(name, "zwlr_virtual_pointer_manager_v1") && v >= 2)
      c->pointer = BIND(zwlr_virtual_pointer_manager_v1, 2);
#undef BIND
  }
  static void removed(void *data, struct wl_registry *registry, uint32_t id) {
    WaylandConnection *c = (WaylandConnection *)data;
    for (int i = 0; i < c->outputs; i++)
      if (c->screen[i].id == id)
        c->invalid = true;
    for (int i = 0; i < c->count; i++)
      if (c->seats[i].id == id)
        c->seats[i].caps = 0;
  }
  inline static const struct wl_registry_listener registry_events = {global, removed};
  bool connect_display(WaylandConnection *c) {
    c->d = wl_display_connect(NULL);
    if (!c->d)
      return false;
    struct wl_registry *r = c->retain(wl_display_get_registry(c->d));
    wl_registry_add_listener(r, &registry_events, c);
    if (wl_display_roundtrip(c->d) < 0)
      return false;
    if (c->logical)
      for (int i = 0; i < c->outputs; i++) {
        Output *o = &c->screen[i];
        struct zxdg_output_v1 *xdg = c->retain(zxdg_output_manager_v1_get_xdg_output(c->logical, o->obj));
        listen(xdg, output_event, o);
      }
    if (wl_display_roundtrip(c->d) < 0 || c->invalid)
      return false;
    for (int i = 0; i < c->outputs; i++) {
      Output *o = &c->screen[i];
      if (!o->w) {
        o->w = o->pw / o->scale;
        o->h = o->ph / o->scale;
      }
    }
    c->ready = true;
    return true;
  }
  void probe(Capabilities *caps) override {
    WaylandConnection *c = &control;
    if (!connect_display(c))
      return;
    const char *wanted = g_getenv("SDN_AI_SEAT");
    if (!wanted)
      wanted = "sdn-ai";
    for (int i = 0; i < c->count; i++) {
      Seat *s = &c->seats[i];
      if (eq(s->name, wanted)) {
        if (!s->caps)
          agent = s;
      } else if ((s->caps & 3) == 3 && !human)
        human = s;
    }
    if (human)
      app.seat = human->id;
    if (human && c->layer && c->compositor && c->shm)
      offer(caps, "overlay", "wayland");
    if (agent && human && c->pointer && c->keyboard)
      offer(caps, "input", "multi-seat");
    if (c->shm && c->ext && c->source)
      offer(caps, "capture", "ext-image-copy");
    if (c->shm && c->wlr)
      offer(caps, "capture", "wlr-screencopy");
  }
  Output original{};
  bool map_output(const char *name) {
    WaylandConnection *c = &control;
    if (!c->ready || c->invalid)
      return false;
    for (int i = 0; i < c->outputs; i++) {
      Output *o = &c->screen[i];
      if (name && *name && !eq(name, o->name))
        continue;
      if (app.w && (o->w != app.w || o->h != app.h))
        continue;
      if (app.w && c->outputs > 1 && !name && (app.x != o->x || app.y != o->y))
        continue;
      if (target) {
        target = NULL;
        return false;
      }
      target = o;
      if (!app.w && !name)
        break;
    }
    if (!target)
      return false;
    original = *target;
    app.output = target->id;
    app.single = c->outputs == 1;
    app.w = target->w;
    app.h = target->h;
    app.x = target->x;
    app.y = target->y;
    app.name = target->name;
    return true;
  }
  char *normal_map{};
  bool set_map(const char *map) {
    FileDescriptor keymap(memfd_create("sdn-keymap", MFD_CLOEXEC));
    int fd = keymap.get();
    if (fd < 0)
      return false;
    size_t len = strlen(map) + 1;
    bool ok = write(fd, map, len) == (ssize_t)len;
    if (ok)
      zwp_virtual_keyboard_v1_keymap(kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, len);

    return ok;
  }
  // Temporary keymap on the dedicated keyboard only. Restore the normal mapping
  // in the same Wayland batch so subsequent shortcuts use the original modifiers.
  bool text(const char *s) override {
    if (!g_utf8_validate(s, -1, NULL) || g_utf8_strlen(s, -1) > 16)
      return false;
    static const int codes[] = {16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 30, 31, 32, 33, 34, 35};
    g_autoptr(GString) km = g_string_new("xkb_keymap { xkb_keycodes \"sdn\" { minimum=8; maximum=255;");
    int n = g_utf8_strlen(s, -1);
    for (int i = 0; i < n; i++)
      g_string_append_printf(km, "<K%d> = %d;", i, codes[i] + 8);
    g_string_append(km,
                    "}; xkb_types \"sdn\" { include \"complete\" }; xkb_compatibility \"sdn\" { include "
                    "\"complete\" }; xkb_symbols \"sdn\" {");
    for (int i = 0; i < n; i++, s = g_utf8_next_char(s)) {
      gunichar cp = g_utf8_get_char(s);
      char sym[32];
      if (cp == '\n' || cp == '\r')
        strcpy(sym, "Return");
      else if (cp == '\t')
        strcpy(sym, "Tab");
      else if (cp == ' ')
        strcpy(sym, "space");
      else if (cp < 32)
        return false;
      else
        snprintf(sym, sizeof sym, "U%04X", cp);
      g_string_append_printf(km, "key <K%d> { [ %s ] };", i, sym);
    }
    g_string_append(km, "}; };");
    if (!set_map(km->str))
      return false;
    uint32_t time = g_get_monotonic_time() / 1000;
    for (int i = 0; i < n; i++) {
      zwp_virtual_keyboard_v1_key(kbd, time, codes[i], 1);
      zwp_virtual_keyboard_v1_key(kbd, time, codes[i], 0);
    }
    if (!set_map(normal_map)) {
      owner.revoke_access("Cannot restore virtual keymap");
      return false;
    }
    return wl_display_flush(control.d) >= 0;
  }
  bool openInput(void) override {
    if (!target || !agent || !human || agent->caps)
      throw UnsupportedBackend("input", "An empty independent Wayland seat is required");
    mouse = control.retain(zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(
        control.pointer, agent->obj, target->obj));
    kbd = control.retain(
        zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(control.keyboard, agent->obj));
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_rule_names names = {.layout = "us"};
    struct xkb_keymap *map =
        ctx ? xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    if (!map)
      throw BackendError("Cannot load virtual keymap");
    state = xkb_state_new(map);
    normal_map = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
    xkb_keymap_unref(map);
    xkb_context_unref(ctx);
    if (!normal_map || !state || !set_map(normal_map))
      throw BackendError("Cannot create virtual keymap");
    app.utf8 = true;
    // The virtual pointer protocol allows ignoring the seat suggestion. Only accept
    // a previously empty, distinct seat that actually gained both capabilities.
    for (int i = 0; i < 20; i++) {
      if (wl_display_roundtrip(control.d) < 0)
        break;
      if ((agent->caps & 3) == 3 && (human->caps & 3) == 3)
        return true;
      g_usleep(10000);
    }
    throw UnsupportedBackend("input",
                             "Compositor did not attach both virtual devices to the independent seat");
  }
  bool send(int type, int code, int a, int b) override {
    uint32_t t = (uint32_t)(g_get_monotonic_time() / 1000);
    if (type == KEY) {
      zwp_virtual_keyboard_v1_key(kbd, t, code, a);
      xkb_state_update_key(state, code + 8, a ? XKB_KEY_DOWN : XKB_KEY_UP);
      zwp_virtual_keyboard_v1_modifiers(kbd, xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
                                        xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED),
                                        xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED), 0);
    } else {
      if (type == MOVE)
        zwlr_virtual_pointer_v1_motion_absolute(mouse, t, a, b, app.w, app.h);
      if (type == BUTTON)
        zwlr_virtual_pointer_v1_button(mouse, t, code, a);
      if (type == SCROLL) {
        if (a)
          zwlr_virtual_pointer_v1_axis_discrete(mouse, t, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                                wl_fixed_from_int(a * 10), a);
        if (b)
          zwlr_virtual_pointer_v1_axis_discrete(mouse, t, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                                wl_fixed_from_int(-b * 10), -b);
      }
      zwlr_virtual_pointer_v1_frame(mouse);
    }
    return wl_display_flush(control.d) >= 0;
  }
  static bool dispatch_events(struct wl_display *display, int timeout) {
    while (wl_display_prepare_read(display) < 0) {
      if (errno != EAGAIN || wl_display_dispatch_pending(display) < 0)
        return false;
      // A queued event may already have completed the copy.
      timeout = 0;
    }
    struct pollfd p = {.fd = wl_display_get_fd(display), .events = POLLIN};
    if (wl_display_flush(display) < 0) {
      if (errno != EAGAIN) {
        wl_display_cancel_read(display);
        return false;
      }
      p.events |= POLLOUT;
    }
    int result = ::poll(&p, 1, timeout);
    bool failed = result < 0 ? errno != EINTR : (p.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
    if (failed || !(p.revents & POLLIN)) {
      wl_display_cancel_read(display);
      return !failed;
    }
    return wl_display_read_events(display) >= 0 && wl_display_dispatch_pending(display) >= 0;
  }
  void poll(void) override {
    if (!control.ready)
      return;
    if (!dispatch_events(control.d, 0)) {
      owner.revoke_access("Wayland disconnected");
      return;
    }
    if (control.invalid || (target && memcmp(&original, target, sizeof original)))
      owner.revoke_access("Wayland display layout changed");
    if (mouse)
      app.input_lost = (agent->caps & 3) != 3 || (human->caps & 3) != 3;
  }
  ~WaylandImpl() override {
    free(normal_map);
    if (state)
      xkb_state_unref(state);
  }
  Grab openCapture() override;
};

struct WaylandVideo final : NativeResource {
  WaylandConnection video{};
  std::stop_token stop;
  explicit WaylandVideo(std::stop_token stop) : stop(stop) {}
  struct Copy {
    explicit Copy(WaylandVideo &backend) : backend(backend) {}
    Copy(const Copy &) = delete;
    Copy &operator=(const Copy &) = delete;
    WaylandVideo &backend;
    struct wl_buffer *buffer{};
    uint32_t w{}, h{}, stride{}, format{};
    size_t size{};
    uint8_t *data{};
    bool done{}, ready{}, failed{}, invert{}, has_format{};
    ~Copy() {
      if (buffer)
        wl_buffer_destroy(buffer);
      if (data)
        munmap(data, size);
    }
  };
  bool allocate(Copy *c) {
    if (!c->w || !c->h || c->w > 16384 || c->h > 16384 || c->stride < c->w * 4 || c->stride > 65536 ||
        c->buffer)
      return false;
    c->size = (size_t)c->stride * c->h;
    FileDescriptor region(memfd_create("sdn-copy", MFD_CLOEXEC));
    int fd = region.get();
    if (fd < 0)
      return false;
    if (!ftruncate(fd, c->size)) {
      void *mem = mmap(NULL, c->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (mem != MAP_FAILED) {
        c->data = (uint8_t *)mem;
        struct wl_shm_pool *pool = wl_shm_create_pool(video.shm, fd, c->size);
        c->buffer = wl_shm_pool_create_buffer(pool, 0, c->w, c->h, c->stride, c->format);
        wl_shm_pool_destroy(pool);
      }
    }

    return c->buffer != NULL;
  }
  static bool supported(uint32_t f) {
    return f == WL_SHM_FORMAT_XRGB8888 || f == WL_SHM_FORMAT_ARGB8888 || f == WL_SHM_FORMAT_ABGR8888 ||
           f == WL_SHM_FORMAT_XBGR8888;
  }
  DISPATCH(copy_event) {
    Copy *c = (Copy *)data;
    if (eq(msg->name, "buffer_size")) {
      c->w = args[0].u;
      c->h = args[1].u;
      c->stride = c->w * 4;
    }
    if (eq(msg->name, "shm_format") && supported(args[0].u)) {
      c->format = args[0].u;
      c->has_format = true;
    }
    if (eq(msg->name, "done"))
      c->done = true;
    if (eq(msg->name, "stopped") || eq(msg->name, "failed"))
      c->failed = true;
    if (eq(msg->name, "transform") && args[0].u)
      c->failed = true;
    if (eq(msg->name, "flags"))
      c->invert = args[0].u & 1;
    if (eq(msg->name, "buffer")) {
      c->format = args[0].u;
      c->w = args[1].u;
      c->h = args[2].u;
      c->stride = args[3].u;
      if (!supported(c->format) || !c->backend.allocate(c))
        c->failed = true;
      else
        zwlr_screencopy_frame_v1_copy((zwlr_screencopy_frame_v1 *)proxy, c->buffer);
    }
    if (eq(msg->name, "ready"))
      c->ready = true;
    return 0;
  }
  bool wait_copy(Copy *c, bool *flag) {
    double limit = now_ms() + 1200;
    while (!*flag && !c->failed && !video.invalid && !stop.stop_requested() && now_ms() < limit) {
      if (!WaylandImpl::dispatch_events(video.d, 50))
        return false;
    }
    return *flag && !c->failed && !video.invalid;
  }
  struct wl_output *output{};
  struct ext_image_capture_source_v1 *source{};
  bool grab(Image *im) {
    Copy c{*this};
    im->at = now_ms();
    if (source) {
      struct ext_image_copy_capture_session_v1 *s =
          ext_image_copy_capture_manager_v1_create_session(video.ext, source, 0);
      listen(s, copy_event, &c);
      if (wait_copy(&c, &c.done) && c.has_format && allocate(&c)) {
        struct ext_image_copy_capture_frame_v1 *f = ext_image_copy_capture_session_v1_create_frame(s);
        listen(f, copy_event, &c);
        ext_image_copy_capture_frame_v1_attach_buffer(f, c.buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(f, 0, 0, c.w, c.h);
        ext_image_copy_capture_frame_v1_capture(f);
        wait_copy(&c, &c.ready);
        ext_image_copy_capture_frame_v1_destroy(f);
      }
      ext_image_copy_capture_session_v1_destroy(s);
    } else {
      struct zwlr_screencopy_frame_v1 *f = zwlr_screencopy_manager_v1_capture_output(video.wlr, 0, output);
      listen(f, copy_event, &c);
      wait_copy(&c, &c.ready);
      zwlr_screencopy_frame_v1_destroy(f);
    }
    if (c.ready && !c.failed && !video.invalid && c.data) {
      im->stride = c.stride;
      im->w = c.w;
      im->h = c.h;
      im->format = (c.format == WL_SHM_FORMAT_ARGB8888 || c.format == WL_SHM_FORMAT_XRGB8888)
                       ? AV_PIX_FMT_BGR0
                       : AV_PIX_FMT_RGB0;
      im->pixels.reset(static_cast<uint8_t *>(g_malloc(c.size)));
      for (unsigned y = 0; y < c.h; y++)
        memcpy(im->pixels.get() + y * c.stride, c.data + (c.invert ? c.h - y - 1 : y) * c.stride, c.stride);
    }
    return im->pixels != NULL;
  }
};

Grab WaylandImpl::openCapture() {
  auto reader = std::make_unique<WaylandVideo>(owner.captureStop.get_token());
  auto &video = reader->video;
  auto &output = reader->output;
  if (!map_output(getenv("SDN_OUTPUT")) || target->transform || !connect_display(&video) || !video.shm)
    throw UnsupportedBackend("capture", "Unsupported Wayland output or transform");
  for (int i = 0; i < video.outputs; i++)
    if (video.screen[i].id == target->id)
      output = video.screen[i].obj;
  if (!output)
    throw BackendError("Wayland output disappeared");
  if (app.capture == CaptureBackend::ExtImageCopy) {
    if (!video.ext || !video.source)
      throw UnsupportedBackend("capture", "No ext-image-copy source");
    reader->source =
        video.retain(ext_output_image_capture_source_manager_v1_create_source(video.source, output));
  } else if (!video.wlr)
    throw UnsupportedBackend("capture", "No wlr-screencopy");
  return [reader = std::move(reader)](Image *im) { return reader->grab(im); };
}
WaylandDisplay makeWayland(DesktopContext &context) {
  auto display = std::make_unique<WaylandImpl>(context);
  auto map = [ptr = display.get()](const char *name) { return ptr->map_output(name); };
  return {std::move(display), std::move(map)};
}
