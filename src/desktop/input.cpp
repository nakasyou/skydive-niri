#include "backends.hpp"
#include <linux/uinput.h>
#include <fcntl.h>
#include <math.h>

namespace {
struct UInput final : InputDevice {
  const DesktopState &app;
  explicit UInput(const DesktopState &state) : app(state) {}
  FileDescriptor keyboard, pointer;
  bool emit(int fd, uint16_t type, uint16_t code, int value) {
    struct input_event e = {.type = type, .code = code, .value = value};
    return write(fd, &e, sizeof e) == sizeof e;
  }
  bool send(int type, int code, int a, int b) override {
    int fd = type == KEY ? keyboard.get() : pointer.get();
    bool ok = false;
    switch (type) {
    case MOVE:
      ok = emit(fd, EV_ABS, ABS_X, a) && emit(fd, EV_ABS, ABS_Y, b);
      break;
    case KEY:
    case BUTTON:
      ok = emit(fd, EV_KEY, code, a);
      break;
    case SCROLL:
      ok = emit(fd, EV_REL, REL_HWHEEL, a) && emit(fd, EV_REL, REL_WHEEL, b);
      break;
    }
    return ok && emit(fd, EV_SYN, SYN_REPORT, 0);
  }
  bool create_device(FileDescriptor &slot, bool keys) {
    slot = FileDescriptor(::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC));
    int fd = slot.get();
    if (fd < 0 || ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0)
      return false;
    if (keys) {
      for (int i = 1; i <= KEY_LEFTMETA; i++)
        if (ioctl(fd, UI_SET_KEYBIT, i) < 0)
          return false;
    } else {
      for (int i = BTN_LEFT; i <= BTN_MIDDLE; i++)
        if (ioctl(fd, UI_SET_KEYBIT, i) < 0)
          return false;
      if (ioctl(fd, UI_SET_EVBIT, EV_REL) || ioctl(fd, UI_SET_RELBIT, REL_WHEEL) ||
          ioctl(fd, UI_SET_RELBIT, REL_HWHEEL) || ioctl(fd, UI_SET_EVBIT, EV_ABS))
        return false;
      for (int i = 0; i < 2; i++) {
        struct uinput_abs_setup s{};
        s.code = i;
        s.absinfo.maximum = (i ? app.h : app.w) - 1;
        if (ioctl(fd, UI_SET_ABSBIT, i) || ioctl(fd, UI_ABS_SETUP, &s))
          return false;
      }
    }
    struct uinput_setup s{};
    s.id.bustype = BUS_VIRTUAL;
    snprintf(s.name, sizeof s.name, "sdn-controls %s", keys ? "keyboard" : "pointer");
    return !ioctl(fd, UI_DEV_SETUP, &s) && !ioctl(fd, UI_DEV_CREATE);
  }
  bool openInput() override {
    if (app.x || app.y || !app.single || !create_device(keyboard, true) || !create_device(pointer, false))
      throw UnsupportedBackend("input",
                               "uinput requires a single mapped display and writable virtual devices");
    g_usleep(250000);
    return true;
  }
};
} // namespace
std::unique_ptr<InputDevice> makeUInput(const DesktopState &app) {
  return std::make_unique<UInput>(app);
}

struct InputController::State {
  DesktopContext &owner;
  DesktopState &app;
  PipeWire &cursor;
  InputDevice *device{};
  bool down[KEY_CNT]{};
  State(DesktopContext &ctx, PipeWire &cursor) : owner(ctx), app(ctx.state), cursor(cursor) {}
  struct Step {
    int kind, type, code, a, b;
  };
  std::deque<Step> steps;
  double acquired{};
  unsigned generation{};
  bool button_held(void) { return down[BTN_LEFT] || down[BTN_MIDDLE] || down[BTN_RIGHT]; }
  bool set_key(int code, bool press) {
    if (down[code] == press)
      return true;
    if (press)
      down[code] = true;
    if (!device->send(code >= BTN_MISC ? BUTTON : KEY, code, press, 0)) {
      // EIS releases its state on device removal. Do not send a key-up to a
      // replacement device after resume.
      if (!press && app.input_lost && app.input == InputBackend::LibEi) {
        down[code] = false;
        return true;
      }
      return false;
    }
    down[code] = press;
    return true;
  }
  void release_all(void) {
    ++generation;
    steps.clear();
    app.held_keys.clear();
    for (int i = KEY_CNT - 1; i > 0; i--)
      if (down[i] && !set_key(i, false))
        owner.revoke_access("Input disconnected during release");
  }

  bool valid(int kind) {
    auto current = generation;
    while (g_main_context_iteration(g_main_context_get_thread_default(), false)) {
    }
    owner.desktop.tick();
    return current == generation && owner.desktop.permits(kind, acquired) && now_ms() - acquired <= 5000;
  }
  bool pending() const { return !steps.empty() || (device && device->pending()); }
  bool advance() {
    // Native input completes synchronously. Notify yields after each event
    // and only the executing command can resume the sequence after its reply.
    while (!steps.empty() && !device->pending()) {
      auto [kind, type, code, a, b] = steps.front();
      steps.pop_front();
      if (kind >= 0 && !valid(kind))
        return false;
      if (type == KEY || type == BUTTON) {
        if (!set_key(code, a))
          return false;
      } else {
        if (type == MOVE)
          cursor.expect(a, b);
        if (!device->send(type, code, a, b)) {
          if (type == MOVE)
            cursor.cancelExpectation();
          return false;
        }
      }
    }
    return !app.quit;
  }
  bool plan(const KeyChord &chord) {
    if (chord.codes.empty() || chord.codes.size() > 16 || (!chord.hold.empty() && chord.codes.size() != 1))
      return false;
    std::vector<int> added;
    for (int key : chord.codes) {
      if (key < 1 || key > KEY_LEFTMETA)
        return false;
      if (down[key] || std::ranges::contains(added, key))
        continue;
      steps.push_back({KEYBOARD, KEY, key, 1, 0});
      added.push_back(key);
    }
    if (chord.hold.empty())
      for (int key : added | std::views::reverse)
        steps.push_back({-1, KEY, key, 0, 0});
    else
      app.held_keys[chord.codes.front()] = chord.hold;
    return true;
  }
  bool plan(const string &text) { return valid(KEYBOARD) && app.utf8 && device->text(text.c_str()); }
  bool plan(const ScrollAction &scroll) {
    steps.push_back({MOTION, SCROLL, 0, scroll.dx, scroll.dy});
    return true;
  }
  bool move(int kind, const std::optional<Position> &position) {
    if (!position)
      return true;
    auto [x, y] = *position;
    if (x < 0 || y < 0 || x >= app.w || y >= app.h)
      return false;
    steps.push_back({kind, MOVE, 0, x, y});
    return true;
  }
  bool plan(const PointerAction &pointer) {
    return std::visit([&](const auto &op) { return planPointer(op); }, pointer.operation);
  }
  bool planPointer(const PointerAction::Move &op) { return move(button_held() ? CLICK : MOTION, op.to); }
  template <class T> bool planPointer(const T &op) {
    if (button_held())
      return false;
    if constexpr (std::is_same_v<T, PointerAction::Drag>) {
      if (!move(CLICK, op.from))
        return false;
    } else if (!move(CLICK, op.to))
      return false;
    int code = op.button == MouseButton::Right    ? BTN_RIGHT
               : op.button == MouseButton::Middle ? BTN_MIDDLE
                                                  : BTN_LEFT;
    int count = 1;
    if constexpr (!std::is_same_v<T, PointerAction::Down>)
      count += op.twice;
    for (int i = 0; i < count; ++i) {
      steps.push_back({CLICK, BUTTON, code, 1, 0});
      if constexpr (std::is_same_v<T, PointerAction::Down>)
        return true;
      if constexpr (std::is_same_v<T, PointerAction::Drag>) {
        if (!move(CLICK, op.to))
          return false;
      }
      steps.push_back({-1, BUTTON, code, 0, 0});
    }
    return true;
  }
};
InputController::InputController(DesktopContext &ctx, PipeWire &cursor)
    : state(std::make_unique<State>(ctx, cursor)) {
}
InputController::~InputController() = default;
void InputController::open(InputDevice &device) {
  check(device.openInput(), "Input unavailable");
  state->device = &device;
}
bool InputController::perform(const InputAction &action, double at) {
  if (!state->device || pending())
    return false;
  state->acquired = at;
  if (!std::visit([&](const auto &value) { return state->plan(value); }, action) || !state->advance()) {
    state->steps.clear();
    return false;
  }
  return true;
}
bool InputController::pending() const {
  return state->pending();
}
bool InputController::advance() {
  return state->advance();
}
// A normal release is a command. Only cancellation and teardown may bypass
// the reply queue to release everything before the connection disappears.
bool InputController::releaseHeld() {
  if (pending())
    return false;
  state->app.held_keys.clear();
  for (int i = KEY_CNT - 1; i > 0; --i)
    if (state->down[i])
      state->steps.push_back({-1, i >= BTN_MISC ? BUTTON : KEY, i, 0, 0});
  return state->advance();
}
void InputController::release() {
  state->release_all();
}
bool InputController::buttonHeld() const {
  return state->button_held();
}
