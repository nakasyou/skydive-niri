#pragma once
#include <atomic>
#include <utility>
#include <X11/Xlib.h>

// Xlib has a process-wide handler. Only intercept errors for the desktop
// connection in use on this thread. GDK handles errors on its own display.
namespace x11 {
class ErrorTrap {
  inline static thread_local ErrorTrap *current{};
  Display *display;
  ErrorTrap *outer;

public:
  bool failed{};
  explicit ErrorTrap(Display *d) : display(d), outer(std::exchange(current, this)) {}
  ~ErrorTrap() { current = outer; }
  ErrorTrap(const ErrorTrap &) = delete;
  ErrorTrap &operator=(const ErrorTrap &) = delete;
  static bool record(Display *d) {
    for (auto trap = current; trap; trap = trap->outer)
      if (trap->display == d) {
        trap->failed = true;
        return true;
      }
    return false;
  }
};
inline std::atomic<XErrorHandler> previous;

inline int handle_error(Display *display, XErrorEvent *event) {
  if (ErrorTrap::record(display))
    return 0;
  auto handler = previous.load();
  return handler ? handler(display, event) : 0;
}

// Opening a GDK X11 display replaces the handler installed at startup.
inline void install_error_handler() {
  auto handler = XSetErrorHandler(handle_error);
  if (handler != handle_error)
    previous = handler;
}
} // namespace x11
