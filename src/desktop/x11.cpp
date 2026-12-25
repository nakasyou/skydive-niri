#include "backends.hpp"
#include "x11-errors.hpp"
#include <X11/Xutil.h>
#include <X11/Xlib-xcb.h>
#include <xcb/xtest.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/shape.h>
#include <sys/shm.h>

struct XVideo final : NativeResource {
  DesktopState app{};
  Display *video{};
  XImage *shared{};
  XShmSegmentInfo segment{};

  static bool geometry(Display *d, DesktopState &app, bool setup) {
    Window root = DefaultRootWindow(d);
    XWindowAttributes attrs;
    if (!XGetWindowAttributes(d, root, &attrs)) {
      fprintf(stderr, "Cannot get X11 root attributes\n");
      return false;
    }
    int x = 0, y = 0, w = attrs.width, h = attrs.height;
    const char *want = getenv("SDN_OUTPUT");
    char name[160] = "X11";
    int n = 0, major = 0, minor = 0;
    XRRMonitorInfo *m = NULL;
    if (XRRQueryVersion(d, &major, &minor) && (major > 1 || minor >= 5))
      m = XRRGetMonitors(d, root, True, &n);
    int chosen = -1;
    for (int i = 0; i < n; i++) {
      char *s = XGetAtomName(d, m[i].name);
      if (s && (want ? eq(want, s) : (chosen < 0 || m[i].primary))) {
        chosen = i;
        g_strlcpy(name, s, sizeof name);
        x = m[i].x;
        y = m[i].y;
        w = m[i].width;
        h = m[i].height;
      }
      XFree(s);
    }
    if (m)
      XRRFreeMonitors(m);
    // Xvfb may retain the default RandR size after setting a smaller root.
    if (n == 1 && x == 0 && y == 0) {
      w = MIN(w, attrs.width);
      h = MIN(h, attrs.height);
    }
    if ((want && chosen < 0) || x < 0 || y < 0 || w < 2 || h < 2 || x + w > attrs.width ||
        y + h > attrs.height)
      return false;
    bool single = n <= 1 && attrs.width == w && attrs.height == h;
    if (!setup)
      return name == app.name && app.w == w && app.h == h && app.x == x && app.y == y &&
             single == app.single;
    app.x = x;
    app.y = y;
    app.w = w;
    app.h = h;
    app.single = single;
    app.name = name;
    return true;
  }
  void drop_shm(void) {
    if (!shared)
      return;
    if (segment.shmaddr && segment.shmaddr != (char *)-1) {
      XShmDetach(video, &segment);
      shmdt(segment.shmaddr);
    }
    shared->data = NULL;
    XDestroyImage(shared);
    shared = NULL;
  }
  void open(DesktopState &state) {
    video = XOpenDisplay(nullptr);
    x11::ErrorTrap trap(video);
    if (!video)
      throw UnsupportedBackend("capture", "Cannot open X11 video connection");
    if (!geometry(video, state, true))
      throw UnsupportedBackend("capture", "Cannot map the requested X11 display");
    app = state;
    if (!XShmQueryExtension(video))
      return;
    int screen = DefaultScreen(video);
    shared = XShmCreateImage(video, DefaultVisual(video, screen), DefaultDepth(video, screen), ZPixmap,
                             NULL, &segment, app.w, app.h);
    if (!shared)
      return;
    segment.shmid = shmget(IPC_PRIVATE, (size_t)shared->bytes_per_line * app.h, IPC_CREAT | 0600);
    if (segment.shmid < 0) {
      drop_shm();
      return;
    }
    segment.shmaddr = shared->data = (char *)shmat(segment.shmid, NULL, 0);
    trap.failed = false;
    bool ok = segment.shmaddr != (char *)-1 && XShmAttach(video, &segment);
    XSync(video, False);
    shmctl(segment.shmid, IPC_RMID, NULL);
    if (!ok || trap.failed)
      drop_shm();
  }
  bool grab(Image *im) {
    x11::ErrorTrap trap(video);
    if (!geometry(video, app, false))
      return false;
    Window root = DefaultRootWindow(video);
    im->at = now_ms();
    trap.failed = false;
    if (shared && (!XShmGetImage(video, root, shared, app.x, app.y, AllPlanes) || trap.failed))
      drop_shm();
    XImage *x = shared ? shared : XGetImage(video, root, app.x, app.y, app.w, app.h, AllPlanes, ZPixmap);
    if (!x)
      return false;
    if (x->bits_per_pixel == 32 && x->red_mask == 0xff0000 && x->blue_mask == 255 &&
        x->byte_order == LSBFirst) {
      im->w = app.w;
      im->h = app.h;
      im->stride = x->bytes_per_line;
      im->format = AV_PIX_FMT_BGR0;
      im->copy(x->data, (size_t)im->stride * im->h);
    }
    if (x != shared)
      XDestroyImage(x);
    return im->pixels != NULL;
  }
  ~XVideo() {
    x11::ErrorTrap trap(video);
    drop_shm();
    if (video)
      XCloseDisplay(video);
  }
};

struct XDisplayImpl final : DisplayBackend {
  DesktopState &app;
  explicit XDisplayImpl(DesktopState &state) : app(state) {}
  Display *display{};

  bool native(void) {
    int opcode, event, error;
    return !getenv("WAYLAND_DISPLAY") && g_strcmp0(getenv("XDG_SESSION_TYPE"), "wayland") != 0 &&
           !XQueryExtension(display, "XWAYLAND", &opcode, &event, &error);
  }
  void probe(Capabilities *caps) override {
    if (!getenv("DISPLAY"))
      return;
    display = XOpenDisplay(nullptr);
    x11::ErrorTrap trap(display);
    if (!display)
      return;
    int ev, err;
    XVisualInfo info;
    if (XMatchVisualInfo(display, DefaultScreen(display), 32, TrueColor, &info) &&
        XShapeQueryExtension(display, &ev, &err))
      offer(caps, "overlay", "x11");
    if (!native())
      return;
    offer(caps, "capture", "x11");
    auto test = xcb_get_extension_data(XGetXCBConnection(display), &xcb_test_id);
    if (test && test->present)
      offer(caps, "input", "xtest");
  }
  Grab openCapture() override {
    x11::ErrorTrap trap(display);
    if (!display || !native())
      throw UnsupportedBackend("capture", "Not a native X11 server");
    auto reader = std::make_unique<XVideo>();
    reader->open(app);
    return [reader = std::move(reader)](Image *im) { return reader->grab(im); };
  }
  bool openInput(void) override {
    x11::ErrorTrap trap(display);
    if (!display || !native() ||
        (app.capture != CaptureBackend::X11 &&
         (!app.single || DisplayWidth(display, 0) != app.w || DisplayHeight(display, 0) != app.h)))
      throw UnsupportedBackend("input", "XTEST cannot map the captured display");
    return true;
  }
  bool send(int type, int code, int a, int b) override {
    x11::ErrorTrap trap(display);
    if (app.capture == CaptureBackend::X11 && (type == MOVE || type == SCROLL || a) &&
        !XVideo::geometry(display, app, false))
      return false;
    if (trap.failed)
      return false;
    // Xlib's error handler is process-wide and may change as GTK opens a
    // display. Checked XCB requests associate errors with this input only.
    auto connection = XGetXCBConnection(display);
    std::vector<xcb_void_cookie_t> requests;
    auto emit = [&](uint8_t event, uint8_t detail, xcb_window_t root = XCB_NONE, int x = 0, int y = 0) {
      requests.push_back(
          xcb_test_fake_input_checked(connection, event, detail, XCB_CURRENT_TIME, root, x, y, 0));
    };
    switch (type) {
    case MOVE:
      emit(XCB_MOTION_NOTIFY, 0, DefaultRootWindow(display), app.x + a, app.y + b);
      break;
    case KEY:
      emit(a ? XCB_KEY_PRESS : XCB_KEY_RELEASE, code + 8);
      break;
    case BUTTON:
      emit(a ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE, code == 272 ? 1 : code == 273 ? 3 : 2);
      break;
    case SCROLL:
      if (abs(a) > 120 || abs(b) > 120)
        return false;
      for (int i = 0; i < abs(a) + abs(b); ++i) {
        int button = i < abs(a) ? (a > 0 ? 7 : 6) : (b > 0 ? 4 : 5);
        emit(XCB_BUTTON_PRESS, button);
        emit(XCB_BUTTON_RELEASE, button);
      }
      break;
    default:
      return false;
    }
    bool ok = true;
    for (auto request : requests) {
      g_autofree auto error = xcb_request_check(connection, request);
      if (error)
        ok = false;
    }
    return ok && !xcb_connection_has_error(connection);
  }
  ~XDisplayImpl() override {
    x11::ErrorTrap trap(display);
    if (display)
      XCloseDisplay(display);
  }
};
std::unique_ptr<DisplayBackend> makeX11(DesktopState &state) {
  return std::make_unique<XDisplayImpl>(state);
}
