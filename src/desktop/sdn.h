#pragma once
#include <gio/gio.h>
#include "common.hpp"
#include <variant>
#include <vector>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <optional>
#include <memory>
#include <cmath>
#include <atomic>
#include <csignal>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>

#include <time.h>
#include <libavutil/pixfmt.h>

using Capabilities = std::map<string, std::vector<string>>;
inline bool eq(const char *a, const char *b) {
  return !strcmp(a, b);
}
struct Frame {
  std::vector<std::byte> bytes;
  double at;
  int64_t ntp;
};
using CaptureTask = std::function<Frame()>;

struct Activity {
  string kind;
  double at;
  bool held;
  string reason;
  bool dragging{};
};
using Options = std::map<string, string>;
Options select_backends(const Capabilities &caps, const Options &forced);
extern std::atomic_bool interrupted;
enum { MOTION, KEYBOARD, CLICK };
enum class CaptureBackend { PipeWire, ExtImageCopy, WlrScreencopy, X11, Drm };
string_view backendName(CaptureBackend value);
enum class InputBackend { MultiSeat, LibEi, Notify, XTest, UInput };
string_view backendName(InputBackend value);
enum class ActivityBackend { Evdev, Cursor, Disabled };
string_view backendName(ActivityBackend value);
enum class OverlayBackend { Wayland, Gnome, X11 };
string_view backendName(OverlayBackend value);
struct DesktopState {
  int w, h, x, y, video_w, video_h;
  uint32_t output, seat;
  string name;
  CaptureBackend capture{};
  InputBackend input{};
  ActivityBackend activity{};
  OverlayBackend overlay{};

  bool auto_input, auto_activity;
  bool utf8, single, open, quit, monitor_lost, input_lost, paused;
  double after[3], last_activity[3], restored_at;
  bool held[3];
  std::map<int, string> held_keys;
};
struct Image {
  std::unique_ptr<uint8_t, decltype(&g_free)> pixels{nullptr, g_free};
  void copy(const void *data, size_t size) { pixels.reset(static_cast<uint8_t *>(g_memdup2(data, size))); }
  int w, h, stride;
  enum AVPixelFormat format;
  double at;
};
struct Position {
  int x, y;
};
enum class MouseButton { Left, Middle, Right };
struct PointerAction {
  struct Move {
    Position to;
  };
  struct Click {
    std::optional<Position> to;
    MouseButton button = MouseButton::Left;
    bool twice{};
  };
  struct Down {
    std::optional<Position> to;
    MouseButton button;
  };
  struct Drag {
    Position to;
    std::optional<Position> from;
    MouseButton button;
    bool twice{};
  };
  std::variant<Move, Click, Down, Drag> operation;
  std::optional<Position> destination() const {
    return std::visit([](const auto &op) -> std::optional<Position> { return op.to; }, operation);
  }
};
struct ScrollAction {
  int dx, dy;
};
struct KeyChord {
  std::vector<int> codes;
  string hold;
};
using InputAction = std::variant<PointerAction, ScrollAction, KeyChord, string>;
enum { MOVE, KEY, BUTTON, SCROLL };
extern const Capabilities choices;

struct BackendError : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct UnsupportedBackend : BackendError {
  string role;
  UnsupportedBackend(string role, string reason) : BackendError(reason), role(std::move(role)) {}
};
struct Desktop {
  explicit Desktop(bool probe = true);
  explicit Desktop(DesktopState state) : Desktop(false) { state_ = std::move(state); }
  friend struct DesktopTest;
  virtual ~Desktop();
  Desktop(const Desktop &) = delete;
  Capabilities caps;
  std::deque<Activity> events;
  const DesktopState &state() const { return state_; }
  void open(const Options &selected, const Options &forced);
  void tick();
  void activity(int kind, double at, bool held);
  bool permits(int kind, double acquired) const;
  virtual bool perform(const InputAction &action, double acquired);
  bool inputPending() const;
  bool advanceInput();
  bool releaseHeld();
  void release();
  bool buttonHeld() const;
  CaptureTask captureTask() const;
  void stopCapture();
  bool ready() const { return state_.open && !state_.quit; }

private:
  DesktopState state_{};
  struct Backends;
  std::unique_ptr<Backends> backends;
};
