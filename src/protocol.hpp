#pragma once
#include "tasks.hpp"
#include "command.hpp"
struct Retry {
  int mode;
};
void retry(const Object &error, int mode, const Object &offer);
void verify(const Object &session, string id, const Json &history, int64_t revision);
string offerBody(Object session, string sdp);

class CommandScheduler {
  struct Batch {
    TaskStore::Snapshot snapshot;
    std::map<TurnId, Reason> failures;
  };
  struct Work {
    std::shared_ptr<Command> command;
    std::shared_ptr<Batch> batch;
    std::optional<Command::PreviewUpdate> preview;
  };
  CommandExecutor &control;
  SafetyGate safety;
  int64_t batch{}, serial{};
  std::map<CommandId, std::shared_ptr<Command>> pending;
  std::set<CommandId> terminal;
  struct LocalClear {
    std::variant<ClearAnnotations, Rendering, DrawingRollback> state;
    bool step(CommandExecutor &, TimePoint);
  };
  // A cancellation may preempt an open review. Keep its original targets
  // while the safety verdict is pending, without prolonging their lifetime.
  std::vector<std::weak_ptr<Command>> cancellations;
  void dispatchCancellations();
  std::deque<std::variant<Work, LocalClear>> queue;
  void skipDependents(TurnId turn, Reason reason, ReadyOrder from);

public:
  explicit CommandScheduler(CommandExecutor &control) : control(control) {}
  CommandScheduler(const CommandScheduler &) = delete;
  CommandScheduler &operator=(const CommandScheduler &) = delete;
  void enqueue(const Object &, TurnId, bool, TaskStore::Snapshot, TimePoint);
  bool canContinueTyping() const;
  void clear();
  void invalidate(bool acknowledged = false);
  void activity(const Activity &e);
  void safetyStarted(string id) { safety.start(id); }
  void safetyFinished(string id, bool allowed) { safety.finish(id, allowed); }
  struct Report {
    CommandId id;
    TurnId turn;
    TaskStore::Snapshot snapshot;
    CommandCompletion completion;
    TimePoint completed;
  };
  std::optional<Report> step(bool waiting, TimePoint now);
  void stop();
};

enum class SessionPhase { Opening, Negotiating, Starting, Active, Draining, Closing, Closed };
enum class TurnPhase { Idle, Submitted, Running, Completed };
class Protocol {
  Database &db;
  History &sync;
  CommandExecutor &control;
  TaskStore tasks;
  CommandScheduler scheduler;
  std::function<void(Packet)> send;
  std::function<void(Replies)> archive;
  string id;
  SessionPhase phase;
  TurnPhase turnPhase = TurnPhase::Idle;
  int mode;
  TurnId turn;
  double frameDue{};
  struct Input {
    string kind;
    TurnId turn;
  };
  std::map<string, Input> inputs;
  std::set<string> accepted;
  void title();
  void report(CommandScheduler::Report);
  void transmit(Object m) { send({encode(m)}); }

public:
  std::function<void()> onHistoryConfirmed;
  Protocol(Database &db, History &sync, CommandExecutor &control, std::function<void(Packet)> send,
           std::function<void(Replies)> archive, string id = {}, int mode = 0)
      : db(db), sync(sync), control(control), tasks(db), scheduler(control), send(std::move(send)),
        archive(std::move(archive)), id(std::move(id)),
        phase(this->id.empty() ? SessionPhase::Opening : SessionPhase::Negotiating), mode(mode) {}
  void answer(string sessionId) {
    check(phase == SessionPhase::Opening && !sessionId.empty());
    id = std::move(sessionId);
    phase = SessionPhase::Negotiating;
  }
  bool active() const { return phase == SessionPhase::Active; }
  bool draining() const { return phase == SessionPhase::Draining; }
  bool ready() const { return phase == SessionPhase::Starting || active() || draining(); }
  bool closing() const { return phase == SessionPhase::Closing || phase == SessionPhase::Closed; }
  bool remoteClosed() const { return phase == SessionPhase::Closed; }
  bool finished() const { return turnPhase == TurnPhase::Completed; }
  bool canContinueTyping() const { return scheduler.canContinueTyping(); }
  void started() {
    check(phase == SessionPhase::Starting);
    phase = SessionPhase::Active;
  }
  void requestFrame() { frameDue = 0; }
  bool needsFrame() const { return now_ms() >= frameDue; }
  void capturing() { frameDue = INFINITY; }
  Json taskTitle() const { return tasks.title(); }
  void receive(const Object &, TimePoint now = monotonicNow());
  std::expected<void, PromptError> submit(string text);
  void dispatch(TimePoint now = monotonicNow());
  void invalidate();
  void drain();
  void stop();
  bool waiting() const;
  void activity(const Activity &);
};
