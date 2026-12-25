#pragma once
#include "desktop/sdn.h"
#include "drawing.hpp"
#include "command_kind.hpp"
#include "overlay/gtk-overlay.hpp"
using Pump = std::function<void()>;
struct Overlay {
  Overlay() = default;
  Overlay(const Overlay &) = delete;
  Overlay &operator=(const Overlay &) = delete;
  std::unique_ptr<ui::GtkControls> gtk;
  GDBusConnection *bus{};
  guint sub{}, watch{};
  struct Inbox {
    std::deque<string> lines;
    bool failed{};
    unsigned pendingCancels{};
  };
  std::shared_ptr<Inbox> inbox = std::make_shared<Inbox>();
  std::optional<std::promise<ui::ReviewResponse>> review;
  std::deque<ui::Event> events;
  int serial{};
  bool lost{};
  void start(const DesktopState &app, string backend, const Pump &pump);
  void microphone(bool on);
  virtual void pointer(int x, int y, bool click);
  void angle(double degrees);
  void poll();
  virtual std::future<bool> render(Object scene);
  void task(string text);
  virtual std::future<ui::ReviewResponse> confirm(int x, int y, int ms, string text);
  virtual void cancel();
  virtual ~Overlay();

private:
  void gnomeCommand(string line, std::function<void(string)> done = {});
  string gnomeReply(string prefix, int timeout, const Pump &);
  template <class T> T await(std::future<T> result, int timeout, const Pump &pump);
};
// A preview can be suppressed, but cannot supply an explicit ready stamp.
// Only a resolved reference can reach frame matching or input execution.
using WireStamp = std::optional<int64_t>;
struct ImplicitFrame {};
struct ExplicitFrame {
  int64_t stamp;
};
struct InheritedFrame {
  int64_t stamp;
};
using PreviewFrame = std::variant<ImplicitFrame, InheritedFrame>;
using FrameRef = std::variant<ImplicitFrame, ExplicitFrame, InheritedFrame>;
struct Frames {
  struct Stamp {
    int64_t capture, sent;
    double at, acquired;
  };
  std::deque<Stamp> recent;
  int64_t retired{};
  int generation{};
  void invalidate();
  void sent(int epoch, int64_t ntp, double acquired, int64_t end = ntp_ms(), double at = now_ms());
  std::optional<double> match(FrameRef stamp, double now = now_ms()) const;
};

string confirmation(string);
using Milliseconds = std::chrono::duration<double, std::milli>;
using TimePoint = std::chrono::time_point<std::chrono::steady_clock, Milliseconds>;
inline TimePoint monotonicNow() {
  return TimePoint{Milliseconds{now_ms()}};
}

struct Sleeping {
  TimePoint until;
};
using TextChunk = std::variant<string, KeyChord>;
class CommandExecutor;
// A lease owns the obligation to release the input of this turn. Success
// hands any intentionally held keys back to the turn.
class InputLease {
  friend class CommandExecutor;
  struct ReleaseTurn {
    TurnId turn;
    void operator()(CommandExecutor *) const noexcept;
  };
  std::unique_ptr<CommandExecutor, ReleaseTurn> owner;
  InputLease(CommandExecutor &, TurnId);
  void commit() { owner.release(); }
};
class PreparedTyping {
  friend class CommandExecutor;
  friend class Typing;
  std::vector<TextChunk> chunks;
  explicit PreparedTyping(std::vector<TextChunk> chunks) : chunks(std::move(chunks)) {}

public:
  PreparedTyping(PreparedTyping &&) = default;
  PreparedTyping &operator=(PreparedTyping &&) = default;
};
class Typing {
  friend class Command;
  friend class CommandExecutor;
  std::vector<TextChunk> chunks;
  size_t next{};
  InputLease input;
  Typing(PreparedTyping &&prepared, InputLease lease)
      : chunks(std::move(prepared.chunks)), input(std::move(lease)) {}
};
struct Confirm {
  Position point;
  int ms;
  string label;
};
enum class DrawingOperation { Draw, Clear };
CommandKind describe(DrawingOperation);
class DrawingState;
// Only the current owner may consume the reply. Dropping either handle
// transfers the outstanding restoration to the overlay event loop.
class Restoration {
  friend class Rendering;
  friend class DrawingState;
  struct Detach {
    void operator()(DrawingState *) const noexcept;
  };
  std::unique_ptr<DrawingState, Detach> owner;
  explicit Restoration(DrawingState &state) : owner(&state) {}

public:
  bool advance(TimePoint);
};
class DrawingRollback {
  friend class Rendering;
  DrawingOperation original;
  Restoration restoration;
  DrawingRollback(DrawingOperation original, Restoration restoration)
      : original(original), restoration(std::move(restoration)) {}

public:
  DrawingOperation operation() const { return original; }
  bool advance(TimePoint now) { return restoration.advance(now); }
};
class Rendering {
  friend class DrawingState;
  struct Abandon {
    void operator()(DrawingState *) const noexcept;
  };
  std::unique_ptr<DrawingState, Abandon> owner;
  explicit Rendering(DrawingState &state) : owner(&state) {}

public:
  DrawingOperation operation() const;
  std::optional<DrawingOperation> advance(TimePoint);
  DrawingRollback rollback(TimePoint) &&;
};

// Successful commands carry their own identity. Only review and canvas
// results have wire output. A completed task still owns its validated ID.
template <CommandKind K> struct Completed {
  static constexpr CommandKind kind = K;
};
using Succeeded =
    std::variant<TaskCommand, ui::ReviewOutcome, CanvasList, DrawingOperation,
                 Completed<CommandKind::CancelReview>, Completed<CommandKind::Release>,
                 Completed<CommandKind::Up>, Completed<CommandKind::Finish>, Completed<CommandKind::Hangup>,
                 Completed<CommandKind::Sleep>, Completed<CommandKind::Type>, Completed<CommandKind::Angle>,
                 Completed<CommandKind::Move>, Completed<CommandKind::Drag>, Completed<CommandKind::Down>,
                 Completed<CommandKind::Click>, Completed<CommandKind::Press>, Completed<CommandKind::Hold>,
                 Completed<CommandKind::Hotkey>, Completed<CommandKind::Scroll>>;
CommandInfo describe(const Succeeded &);
struct ExecutionFailed {};
struct CanvasLimitExceeded {
  static constexpr CommandKind info = CommandKind::ListCanvases;
};
struct InProgress {};
using ExecutionResult = std::variant<InProgress, Succeeded, ExecutionFailed, ui::ReviewCancelled>;
struct Reviewing {
  Position point;
  TimePoint deadline;
  std::future<ui::ReviewResponse> response;
  struct Cancel {
    void operator()(Overlay *) const noexcept;
  };
  std::unique_ptr<Overlay, Cancel> session;
  Reviewing(Overlay &ui, const Confirm &review, TimePoint deadline);
};

struct Angle {
  double degrees;
};
struct Release {};
struct Up {};
struct Finish {};
struct Hangup {};
using ReleaseAction = std::variant<Release, Up, Finish, Hangup, TaskCommand>;
struct ClearAnnotations {
  Object fields;
};
class DrawingCommand {
  Object data;

public:
  explicit DrawingCommand(const Object &fields) : data(fields) {
    check(commandKind(shape()) == CommandKind::Draw);
  }
  string shape() const { return commandType(field(data, "type")); }
  const Object &fields() const { return data; }
};
struct TypeText {
  string text;
};
struct PointerPlan {
  // Relative coordinates use the cursor at dispatch, after earlier commands.
  struct Relative {
    int offset;
  };
  using Axis = std::variant<int, Relative>;
  struct Destination {
    Axis x, y;
  };
  std::variant<Destination, PointerAction::Click, PointerAction::Down, PointerAction::Drag> operation;
  PointerAction resolve(std::optional<Position> cursor, const DesktopState &) const;
};
struct Shortcut {
  std::vector<int> codes;
};
struct ListCanvases {};
using CommandPayload =
    std::variant<ListCanvases, Sleeping, TypeText, Confirm, Angle, ReleaseAction, DrawingCommand,
                 ClearAnnotations, PointerPlan, KeyChord, Shortcut, ScrollAction>;
// Keep the actual operation until its last reply. In particular, the
// destination of a move and the target of a task belong to distinct alternatives.
struct Sending {
  InputLease input;
  std::variant<PointerAction, KeyChord, Shortcut, ScrollAction, ReleaseAction> action;
};
// start() cannot produce running text. Only a subsequent gate check can
// promote prepared chunks to Typing.
using Started = std::variant<Sleeping, Reviewing, Rendering, Sending>;
using Execution = std::variant<Started, Typing>;
CommandInfo describe(const CommandPayload &);
CommandInfo describe(const Execution &);
using Progress = std::variant<Succeeded, CanvasLimitExceeded, PreparedTyping, Started>;

// One writer for the overlay. Command-owned transactions and preview
// maintenance share the same slot, so invalidation cannot overtake a commit.
class DrawingState {
  Overlay &ui;
  Drawings drawings;
  struct Draft {
    string id;
    Object fields;
    // A new begin can be incomplete while the last acknowledged scene
    // for the same owner is still visible.
    std::optional<Object> visible;
  };
  std::optional<Draft> draft;
  struct Render {
    std::future<bool> response;
    TimePoint deadline;
    bool ready(TimePoint now);
  };
  struct Showing {
    string owner;
    Object scene;
    Render render;
  };
  struct RemovingPreview {
    Render render;
  };
  struct ResetPreview {};
  struct Restoring {
    Render render;
    enum class Target { Committed, Draft, InvalidatedDraft };
    Target target = Target::Committed;
  };
  struct Applying {
    DrawingOperation operation;
    Drawings next;
    double speed;
    TimePoint began;
    struct Due {
      TimePoint at;
    };
    struct Partial {
      Render render;
      TimePoint next;
    };
    struct Final {
      Render render;
    };
    std::variant<Due, Partial, Final> frame;
  };
  struct Abandoned {};
  struct Detached {
    Restoring restore;
  };
  std::variant<std::monostate, Showing, ResetPreview, RemovingPreview, Applying, Restoring, Abandoned,
               Detached>
      pending;
  friend class Rendering;
  friend class Restoration;
  Restoring restoreScene(TimePoint);
  bool restored(Restoring &, TimePoint);
  std::optional<DrawingOperation> advance(TimePoint);
  Render render(Object scene, TimePoint);
  void renderFrame(Applying &, TimePoint);
  Rendering begin(DrawingOperation, Drawings next, double speed, TimePoint);
  std::optional<Object> preview(string id, const Object &);
  void dismiss(string_view id, TimePoint);
  void removePreview(TimePoint);

public:
  DrawingState(Overlay &ui, Drawings initial) : ui(ui), drawings(std::move(initial)) {}
  const Drawings &committed() const { return drawings; }
  void invalidate();
  void invalidate(string_view id) {
    if (draft && draft->id == id)
      invalidate();
  }
  bool advancePreview(TimePoint);
  void updatePreview(const string &id, const Object *fields, TimePoint);
  std::optional<Restoration> discardForCommand(string_view id, TimePoint);
  Rendering apply(const DrawingCommand &, TimePoint);
  Rendering apply(const ClearAnnotations &, TimePoint);
  DrawingState(const DrawingState &) = delete;
  DrawingState &operator=(const DrawingState &) = delete;
};

class CommandExecutor {
  Desktop &desktop;
  const DesktopState &app;
  std::optional<Position> cursor;
  std::optional<TurnId> inputOwner;
  void send(const InputAction &, FrameRef stamp);
  CommandPayload decode(const Object &, const CommandInfo &, TimePoint received) const;
  DrawingState drawingState;

public:
  explicit CommandExecutor(Desktop &desktop, Overlay &ui)
      : CommandExecutor(desktop, ui, Drawings{desktop.state().video_w, desktop.state().video_h}) {}
  CommandExecutor(Desktop &desktop, Overlay &ui, Drawings initial)
      : desktop(desktop), app(desktop.state()), cursor(Position{(app.w + 1) / 2, (app.h + 1) / 2}),
        drawingState(ui, std::move(initial)), ui(ui) {}
  Overlay &ui;
  Frames frames;
  const Drawings &drawings() const { return drawingState.committed(); }
  Array modifiers() const;
  bool allows(CommandKind type, FrameRef stamp) const;
  int category(CommandKind type) const;
  bool cursorMonitor() const { return app.activity == ActivityBackend::Cursor; }
  void invalidate() {
    release();
    drawingState.invalidate();
    frames.invalidate();
    cursor.reset();
  }
  bool inputPending() const { return desktop.inputPending(); }
  void release() {
    inputOwner.reset();
    desktop.release();
  }
  Rendering clearOverlay(TimePoint now) { return drawingState.apply(ClearAnnotations{}, now); }
  bool advanceOverlay(TimePoint now) { return drawingState.advancePreview(now); }
  void pointerInterrupted() { cursor.reset(); }

private:
  friend class Command;
  friend class InputLease;
  void settleInput(TurnId turn, bool succeeded) {
    if (inputOwner != turn)
      return;
    if (!succeeded)
      release();
    else if (!desktop.inputPending() && app.held_keys.empty() && !desktop.buttonHeld())
      inputOwner.reset();
  }
  InputLease claim(TurnId turn) { return InputLease(*this, turn); }
  Progress start(CommandPayload &, FrameRef stamp, TimePoint now, TurnId turn);
  ExecutionResult advance(Execution &, FrameRef stamp, TimePoint now);
  bool needsFrame(CommandKind kind) const;
  bool canStart(CommandKind kind, FrameRef reference) const;
  void preview(const string &id, const Object &fields, FrameRef reference, TimePoint now);
  void invalidatePreview(string_view id) { drawingState.invalidate(id); }
  std::optional<Restoration> discardPreview(string_view id, TimePoint now) {
    return drawingState.discardForCommand(id, now);
  }
};
