#pragma once
#include "sdn.h"
#include <functional>
#include <utility>
#include <stop_token>

class FileDescriptor {
  int fd{-1};

public:
  FileDescriptor() = default;
  explicit FileDescriptor(int fd) : fd(fd) {}
  FileDescriptor(const FileDescriptor &) = delete;
  FileDescriptor(FileDescriptor &&other) noexcept : fd(other.release()) {}
  FileDescriptor &operator=(FileDescriptor other) noexcept {
    std::swap(fd, other.fd);
    return *this;
  }
  ~FileDescriptor() {
    if (fd >= 0)
      ::close(fd);
  }
  int get() const { return fd; }
  int release() { return std::exchange(fd, -1); }
};

inline void offer(Capabilities *caps, const char *role, const char *name) {
  (*caps)[role].emplace_back(name);
}
// Session state and notifications only. Native adapters cannot look up peers.
struct DesktopContext {
  Desktop &desktop;
  DesktopState &state;
  std::stop_source captureStop;
  void availability();
  void revoke_access(const char *reason);
};

struct NativeResource {
  NativeResource() = default;
  NativeResource(const NativeResource &) = delete;
  NativeResource &operator=(const NativeResource &) = delete;
};
// The reader can outlive the desktop on a blocked native call. It owns the
// video connection or frame buffer and never borrows session or input state.
using Grab = std::move_only_function<bool(Image *)>;
struct CaptureSource : NativeResource {
  virtual ~CaptureSource() = default;
  virtual void probe(Capabilities *) = 0;
  virtual Grab openCapture() = 0;
};
struct InputDevice : NativeResource {
  virtual ~InputDevice() = default;
  virtual bool openInput() = 0;
  virtual bool send(int type, int code, int a, int b) = 0;
  virtual bool text(const char *) { return false; }
  virtual bool pending() const { return false; }
};
// X11, Wayland and Portal can share one native connection between both roles.
struct DisplayBackend : CaptureSource, InputDevice {
  virtual void poll() {}
};

using OutputMapper = std::function<bool(const char *)>;
struct WaylandDisplay {
  std::unique_ptr<DisplayBackend> display;
  OutputMapper map;
};

class PipeWire {
  struct Stream;
  std::unique_ptr<Stream> stream;

public:
  explicit PipeWire(DesktopContext &);
  ~PipeWire();
  Grab open(int fd, uint32_t node);
  void poll();
  void expect(int x, int y);
  void cancelExpectation();
};

class ActivityMonitor {
  struct Devices;
  std::unique_ptr<Devices> devices;

public:
  explicit ActivityMonitor(DesktopContext &);
  ~ActivityMonitor();
  void probe(Capabilities *);
  bool active();
  bool open();
  void poll();
};

CaptureTask makeCapture(DesktopContext &, Grab);

class InputController {
  struct State;
  std::unique_ptr<State> state;

public:
  InputController(DesktopContext &, PipeWire &);
  ~InputController();
  void open(InputDevice &);
  bool perform(const InputAction &, double);
  bool advance();
  bool releaseHeld();
  bool pending() const;
  void release();
  bool buttonHeld() const;
};

WaylandDisplay makeWayland(DesktopContext &);
std::unique_ptr<DisplayBackend> makeX11(DesktopState &);
std::unique_ptr<DisplayBackend> makePortal(DesktopContext &, PipeWire &, const OutputMapper &);
std::unique_ptr<CaptureSource> makeDrm(DesktopState &, const OutputMapper &);
std::unique_ptr<InputDevice> makeUInput(const DesktopState &);

struct Desktop::Backends {
  DesktopContext context;
  WaylandDisplay wayland;
  std::unique_ptr<DisplayBackend> x11;
  PipeWire pipewire;
  std::unique_ptr<DisplayBackend> portal;
  std::unique_ptr<CaptureSource> kms;
  std::unique_ptr<InputDevice> uinput;
  ActivityMonitor monitor;
  InputController input;
  CaptureTask capture;
  explicit Backends(Desktop &desktop);
  CaptureSource &source();
  InputDevice &device();
};
