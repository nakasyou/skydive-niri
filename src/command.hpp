#pragma once
#include "controls.hpp"
#include "command_kind.hpp"
#include <expected>

struct CommandId {
  string value;
  auto operator<=>(const CommandId &) const = default;
};
class SafetyGate {
  std::set<string> checks;
  int64_t denials{};

public:
  void start(string id) { check(checks.insert(id).second, "Duplicate safety check"); }
  void finish(string id, bool allowed) {
    check(checks.erase(id) == 1, "Unknown safety check");
    if (!allowed)
      ++denials;
  }
  bool pending() const { return !checks.empty(); }
  int64_t generation() const { return denials; }
};

// A skipped command can inherit any reason from an earlier failure. An
// executing command can only be interrupted by stale input or cancellation.
enum class Reason { Stale, SafetyBlocked, ReviewCancelled, Cancelled, ExecutionFailed, TooManyCanvases };
enum class Interruption { Stale, Cancelled };
struct Failed {
  CommandInfo info;
};
struct Skipped {
  CommandInfo info;
  Reason reason;
};
// This identity can only be captured from an execution that actually started.
class ActiveOperation {
  CommandInfo identity;

public:
  explicit ActiveOperation(const Execution &execution) : identity(describe(execution)) {}
  explicit ActiveOperation(const DrawingRollback &drawing) : identity(describe(drawing.operation())) {}
  const CommandInfo &info() const { return identity; }
};
struct Interrupted {
  ActiveOperation operation;
  Interruption cause;
};
using Unsuccessful = std::variant<Failed, CanvasLimitExceeded, Skipped, Interrupted>;
using CommandResult = std::expected<Succeeded, Unsuccessful>;

struct DispatchContext {
  bool waiting;
  std::optional<Reason> batchFailure;
  TimePoint now;
};

class ReadyOrder {
  int64_t value;

public:
  explicit ReadyOrder(int64_t n) : value(n) { check(n > 0); }
  auto operator<=>(const ReadyOrder &) const = default;
};
struct CommandCompletion {
  ReadyOrder order;
  CommandResult result;
  Object original;
  CommandInfo info() const;
  std::optional<Reason> failure() const;
  template <class T> bool failedWith() const {
    return !result && std::holds_alternative<T>(result.error());
  }
  bool failed() const { return failedWith<Failed>() || failedWith<CanvasLimitExceeded>(); }
};

struct ReadyWithdrawn {
  ReadyOrder order;
  CommandKind kind;
  Reason reason() const;
};
using CommandEvent = std::variant<CommandCompletion, ReadyWithdrawn>;

// A transition is applied only after the visitor returns. No phase destroys
// itself. Leaving a phase releases any effects it has not handed off.
class Command {
public:
  struct Remote {
    CommandId id;
    TurnId turn;
  };

private:
  struct Ready;
  struct Discarding;
  struct WaitingForSafety;
  struct PreparedForTyping;
  struct Running;
  struct Stopping;
  struct RollingBack;
  struct Finished {
    CommandCompletion completion;
  };
  struct Stay {};
  struct Aborted {};
  struct PreviewWithdrawn {};
  // Only pure transitions may continue before the next event-loop iteration.
  template <class Phase> struct Resume {
    Phase phase;
  };

  struct Skip {
    Reason reason;
  };
  struct Withdrawn {};
  struct FreshFrameRequired {};
  // The owner is stable for the lifetime of every phase. Moving this
  // lease from Receiving to Ready preserves the acknowledged draft.
  struct Preview {
    struct Revoke {
      const CommandId *id;
      void operator()(CommandExecutor *executor) const noexcept { executor->invalidatePreview(id->value); }
    };
    std::unique_ptr<CommandExecutor, Revoke> lease;
    PreviewFrame frame;
    Preview(CommandExecutor &executor, const CommandId &id) : lease(&executor, Revoke{&id}) {}
  };
  struct Receiving {
    CommandKind kind = CommandKind::Unknown;
    std::variant<Preview, FreshFrameRequired, Skip> preview;
    PreviewFrame update(CommandKind, WireStamp, bool waiting);
    void interrupt(Reason);
    Ready ready(CommandExecutor &, Object, CommandInfo, ReadyOrder, TimePoint, bool, WireStamp);
  };
  using StopOutcome = std::variant<ExecutionFailed, Interruption>;
  // Metadata stays with the work until the completion is delivered. The
  // original object is for history only. No execution step decodes it again.
  struct Request {
    ReadyOrder order;
    Object original;
    Finished finish(Succeeded);
    Finished finish(Unsuccessful);
    Finished stop(ActiveOperation, StopOutcome);
  };
  struct CommittedCancellation {
    Request request;
    using Next = std::variant<Finished>;
    Next step(Command &, const DispatchContext &);
  };
  struct PendingCancellation {
    Request request;
    std::vector<std::weak_ptr<Command>> reviews;
    CommittedCancellation commit() &&;
    using Next = std::variant<Stay, Resume<CommittedCancellation>, Finished>;
    Next step(Command &, const DispatchContext &);
  };
  struct StaleFrame {};
  // A candidate still needs its frame checked, even if decoding failed.
  struct Malformed {
    CommandInfo info;
  };
  struct Candidate {
    FrameRef reference;
    std::variant<CommandPayload, Malformed> action;
    CommandInfo info() const;
  };
  struct Rejected {
    CommandInfo info;
    std::variant<StaleFrame, Skip, Withdrawn> outcome;
  };
  struct Queued {
    Request request;
    using Work = std::variant<Candidate, Rejected>;
    Work work;
    template <class T> const T *rejection() const {
      auto rejected = std::get_if<Rejected>(&work);
      return rejected ? std::get_if<T>(&rejected->outcome) : nullptr;
    }
    CommandInfo info() const;
    void revokeFrame(const CommandExecutor &);
    void interrupt(Reason);
    bool withdraw();
  };
  struct Ready : Queued {
    std::optional<Preview> preview;
    void interrupt(Reason);
    bool withdraw();
    using Next = std::variant<Discarding, Resume<WaitingForSafety>>;
    Next step(Command &, const DispatchContext &);
  };
  struct Discarding : Queued {
    Restoration restoration;
    using Next = std::variant<Stay, Resume<WaitingForSafety>>;
    Next step(Command &, const DispatchContext &);
  };
  struct WaitingForSafety : Queued {
    using Next = std::variant<Stay, Running, PreparedForTyping, Finished, ReadyWithdrawn>;
    Next step(Command &, const DispatchContext &);
  };
  struct PreparedForTyping {
    Request request;
    FrameRef frame;
    PreparedTyping text;
    using Next = std::variant<Stay, Resume<Running>, Finished>;
    Next step(Command &, const DispatchContext &);
  };
  struct Running {
    Request request;
    FrameRef frame;
    Execution execution;
    using Next = std::variant<Stay, Resume<Stopping>, Finished>;
    Next step(Command &, const DispatchContext &);
    Stopping stop(StopOutcome);
  };
  struct Stopping {
    Request request;
    std::variant<ActiveOperation, Rendering> remaining;
    StopOutcome outcome;
    CommandKind kind() const;
    using Next = std::variant<RollingBack, Finished>;
    Next step(Command &, const DispatchContext &);
  };
  struct RollingBack {
    Request request;
    DrawingRollback rollback;
    StopOutcome outcome;
    using Next = std::variant<Stay, Finished>;
    Next step(Command &, const DispatchContext &);
  };
  using State = std::variant<Receiving, Ready, Discarding, WaitingForSafety, PreparedForTyping, Running,
                             Stopping, RollingBack, PendingCancellation, CommittedCancellation, Finished,
                             PreviewWithdrawn, ReadyWithdrawn, Aborted>;
  const Remote source;
  CommandExecutor &executor;
  const SafetyGate &safety;
  const int64_t generation;
  State state;
  void abort();

public:
  Command(CommandId id, TurnId turn, CommandExecutor &executor, const SafetyGate &gate);
  Command(const Command &) = delete;
  Command &operator=(const Command &) = delete;
  const Remote &remote() const { return source; }
  CommandKind kind() const;
  std::optional<ReadyOrder> order() const;
  bool receiving() const { return std::holds_alternative<Receiving>(state); }
  bool finished() const {
    return std::holds_alternative<Finished>(state) || std::holds_alternative<ReadyWithdrawn>(state) ||
           std::holds_alternative<PreviewWithdrawn>(state) || std::holds_alternative<Aborted>(state);
  }
  void ready(Object original, int64_t order, TimePoint now, bool waiting, WireStamp frame = {});
  void interrupt(Interruption);
  void acknowledgeInput();
  bool withdraw();
  std::optional<CommandEvent> step(const DispatchContext &);

private:
  friend class CommandScheduler;
  bool canContinueTyping() const {
    auto running = std::get_if<Running>(&state);
    return running && std::holds_alternative<Typing>(running->execution) && !executor.inputPending();
  }
  struct PreviewUpdate {
    Object fields;
    PreviewFrame frame;
  };
  PreviewUpdate update(const Object &, WireStamp, bool waiting);
  void skip(Reason);
  void targetReview(const std::shared_ptr<Command> &);
  void dispatchCancellation();
  struct Wait {};
  using Gate = std::variant<Wait, Skip, std::monostate>;
  Gate gate(const DispatchContext &, CommandKind, FrameRef) const;
  void revokePreviewFrame();
  bool displayPreview(const Object &, FrameRef, TimePoint);
  bool processPreview(const PreviewUpdate &, const DispatchContext &);
};
