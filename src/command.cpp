#include "command.hpp"

static Reason cancellation(CommandKind kind) {
  return kind == CommandKind::Confirm ? Reason::ReviewCancelled : Reason::Cancelled;
}
Reason ReadyWithdrawn::reason() const {
  return cancellation(kind);
}
CommandInfo CommandCompletion::info() const {
  if (result)
    return describe(*result);
  return std::visit(
      [](const auto &error) -> CommandInfo {
        if constexpr (std::is_same_v<std::decay_t<decltype(error)>, Interrupted>)
          return error.operation.info();
        else
          return error.info;
      },
      result.error());
}
std::optional<Reason> CommandCompletion::failure() const {
  if (result)
    return {};
  return std::visit(
      [](const auto &error) {
        using T = std::decay_t<decltype(error)>;
        if constexpr (std::is_same_v<T, Failed>)
          return Reason::ExecutionFailed;
        else if constexpr (std::is_same_v<T, CanvasLimitExceeded>)
          return Reason::TooManyCanvases;
        else if constexpr (std::is_same_v<T, Skipped>)
          return error.reason;
        else if constexpr (std::is_same_v<T, Interrupted>)
          return error.cause == Interruption::Stale ? Reason::Stale
                                                    : cancellation(kindOf(error.operation.info()));
      },
      result.error());
}

Command::Command(CommandId id, TurnId turn, CommandExecutor &executor, const SafetyGate &gate)
    : source(Remote{std::move(id), turn}), executor(executor), safety(gate), generation(gate.generation()),
      state(Receiving{CommandKind::Unknown, Preview{executor, source.id}}) {
  check(!source.id.value.empty());
}
CommandInfo Command::Candidate::info() const {
  if (auto malformed = std::get_if<Malformed>(&action))
    return malformed->info;
  return describe(std::get<CommandPayload>(action));
}
CommandInfo Command::Queued::info() const {
  if (auto rejected = std::get_if<Rejected>(&work))
    return rejected->info;
  return std::get<Candidate>(work).info();
}
CommandKind Command::kind() const {
  return std::visit(
      [this](const auto &phase) -> CommandKind {
        using T = std::decay_t<decltype(phase)>;
        if constexpr (std::is_same_v<T, Receiving>)
          return phase.kind;
        else if constexpr (std::is_base_of_v<Queued, T>)
          return kindOf(phase.info());
        else if constexpr (std::is_same_v<T, PreparedForTyping>)
          return CommandKind::Type;
        else if constexpr (std::is_same_v<T, CommittedCancellation> ||
                           std::is_same_v<T, PendingCancellation>)
          return CommandKind::CancelReview;
        else if constexpr (std::is_same_v<T, Running>)
          return kindOf(describe(phase.execution));
        else if constexpr (std::is_same_v<T, Stopping>)
          return phase.kind();
        else if constexpr (std::is_same_v<T, RollingBack>)
          return describe(phase.rollback.operation());
        else if constexpr (std::is_same_v<T, ReadyWithdrawn>)
          return phase.kind;
        else if constexpr (std::is_same_v<T, Finished>)
          return kindOf(phase.completion.info());
        else
          return CommandKind::Unknown;
      },
      state);
}
std::optional<ReadyOrder> Command::order() const {
  return std::visit(
      [](const auto &phase) -> std::optional<ReadyOrder> {
        if constexpr (requires { phase.request; })
          return phase.request.order;
        else
          return {};
      },
      state);
}
Command::Finished Command::Request::finish(Succeeded success) {
  return Finished{CommandCompletion{order, std::move(success), std::move(original)}};
}
Command::Finished Command::Request::finish(Unsuccessful error) {
  return Finished{CommandCompletion{order, std::unexpected(std::move(error)), std::move(original)}};
}
Command::Finished Command::Request::stop(ActiveOperation operation, StopOutcome outcome) {
  if (auto cause = std::get_if<Interruption>(&outcome))
    return finish(Interrupted{std::move(operation), *cause});
  return finish(Failed{operation.info()});
}

PreviewFrame Command::Receiving::update(CommandKind type, WireStamp stamp, bool waiting) {
  if (type != CommandKind::Unknown)
    kind = type;
  auto reference = std::get_if<Preview>(&preview);
  if (!reference)
    return {};
  if (waiting) {
    preview = FreshFrameRequired{};
    return {};
  }
  if (stamp && std::holds_alternative<ImplicitFrame>(reference->frame))
    reference->frame = InheritedFrame{*stamp};
  return reference->frame;
}
void Command::Receiving::interrupt(Reason reason) {
  // Only the safety denial can be ignored by a later canvas list or clear.
  auto skip = std::get_if<Skip>(&preview);
  if (!skip || (skip->reason == Reason::SafetyBlocked && reason == Reason::Stale))
    preview = Skip{reason};
}
static bool ignores(CommandKind kind, Reason reason) {
  return cleanup(kind) || (reason == Reason::SafetyBlocked && independent(kind));
}
Command::Ready Command::Receiving::ready(CommandExecutor &executor, Object fields, CommandInfo info,
                                         ReadyOrder order, TimePoint now, bool waiting, WireStamp frame) {
  auto prepare = [&]() -> Queued::Work {
    auto previous = std::get_if<Preview>(&preview);
    FrameRef reference = ImplicitFrame{};
    if (frame)
      reference = ExplicitFrame{*frame};
    else if (previous && std::holds_alternative<InheritedFrame>(previous->frame))
      reference = std::get<InheritedFrame>(previous->frame);

    auto type = kindOf(info);
    if (auto skip = std::get_if<Skip>(&preview); skip && !ignores(type, skip->reason))
      return Rejected{info, *skip};
    if (waiting && !independent(type))
      return Rejected{info, StaleFrame{}};
    if (!frame && std::holds_alternative<FreshFrameRequired>(preview) && executor.needsFrame(type))
      return Rejected{info, StaleFrame{}};
    if (!executor.allows(type, reference))
      return Rejected{info, StaleFrame{}};
    try {
      return Candidate{reference, executor.decode(fields, info, now)};
    } catch (const std::exception &) {
      return Candidate{reference, Malformed{info}};
    }
  };
  auto work = prepare();
  std::optional<Preview> lease;
  if (auto active = std::get_if<Preview>(&preview))
    lease.emplace(std::move(*active));
  return Ready{Queued{Request{order, std::move(fields)}, std::move(work)}, std::move(lease)};
}
void Command::Queued::revokeFrame(const CommandExecutor &executor) {
  auto candidate = std::get_if<Candidate>(&work);
  if (!candidate || std::holds_alternative<ExplicitFrame>(candidate->reference))
    return;
  auto identity = candidate->info();
  if (executor.needsFrame(kindOf(identity)))
    work = Rejected{identity, StaleFrame{}};
}
void Command::revokePreviewFrame() {
  // This transition is independent of whether a preview can be displayed.
  if (auto receiving = std::get_if<Receiving>(&state)) {
    if (std::holds_alternative<Preview>(receiving->preview))
      receiving->preview = FreshFrameRequired{};
  } else if (auto ready = std::get_if<Ready>(&state)) {
    ready->preview.reset();
    ready->revokeFrame(executor);
  }
}
Command::PreviewUpdate Command::update(const Object &fields, WireStamp frame, bool waiting) {
  check(receiving());
  auto type = commandKind(commandType(str(get(fields, "command_type"))));
  return {fields, std::get<Receiving>(state).update(type, frame, waiting)};
}
void Command::ready(Object original, int64_t order, TimePoint now, bool waiting, WireStamp frame) {
  check(receiving());
  auto info = identify(original);
  if (kindOf(info) == CommandKind::CancelReview) {
    state = PendingCancellation{Request{ReadyOrder{order}, std::move(original)}};
    return;
  }
  state = std::get<Receiving>(state).ready(executor, std::move(original), info, ReadyOrder{order}, now,
                                           waiting, frame);
}
void Command::Queued::interrupt(Reason reason) {
  if (rejection<Skip>() || rejection<Withdrawn>())
    return;
  auto identity = info();
  if (!ignores(kindOf(identity), reason))
    work = Rejected{identity, Skip{reason}};
}
bool Command::Queued::withdraw() {
  if (rejection<Withdrawn>())
    return false;
  auto identity = info();
  work = Rejected{identity, Withdrawn{}};
  return true;
}
void Command::Ready::interrupt(Reason reason) {
  Queued::interrupt(reason);
  if (rejection<Skip>())
    preview.reset();
}
bool Command::Ready::withdraw() {
  preview.reset();
  return Queued::withdraw();
}
Command::Stopping Command::Running::stop(StopOutcome outcome) {
  // Only drawing needs an asynchronous rollback. All other leases are
  // released immediately when Running leaves the state variant.
  if (auto started = std::get_if<Started>(&execution))
    if (auto drawing = std::get_if<Rendering>(started))
      return Stopping{std::move(request), std::move(*drawing), outcome};
  return Stopping{std::move(request), ActiveOperation{execution}, outcome};
}
CommandKind Command::Stopping::kind() const {
  if (auto drawing = std::get_if<Rendering>(&remaining))
    return describe(drawing->operation());
  return kindOf(std::get<ActiveOperation>(remaining).info());
}
void Command::interrupt(Interruption cause) {
  if (auto running = std::get_if<Running>(&state)) {
    if (cause == Interruption::Stale && cleanup(kind()))
      return;
    state = running->stop(cause);
    return;
  }
  skip(cause == Interruption::Stale ? Reason::Stale : cancellation(kind()));
}
void Command::skip(Reason reason) {
  if (auto prepared = std::get_if<PreparedForTyping>(&state)) {
    state =
        WaitingForSafety{Queued{std::move(prepared->request), Rejected{CommandKind::Type, Skip{reason}}}};
    return;
  }
  std::visit(
      [&](auto &phase) {
        using T = std::decay_t<decltype(phase)>;
        if constexpr (std::is_same_v<T, Receiving> || std::is_base_of_v<Queued, T>)
          phase.interrupt(reason);
      },
      state);
}
void Command::acknowledgeInput() {
  // ACK invalidates the old frame, not independent work or a suppressed draft.
  if (auto p = std::get_if<Receiving>(&state)) {
    if (std::holds_alternative<FreshFrameRequired>(p->preview))
      return;
  } else if (independent(kind()))
    return;
  interrupt(Interruption::Stale);
}
bool Command::withdraw() {
  if (receiving()) {
    state = PreviewWithdrawn{};
  } else if (auto cancel = std::get_if<PendingCancellation>(&state)) {
    state = WaitingForSafety{
        Queued{std::move(cancel->request), Rejected{CommandKind::CancelReview, Withdrawn{}}}};
  } else if (auto prepared = std::get_if<PreparedForTyping>(&state)) {
    state =
        WaitingForSafety{Queued{std::move(prepared->request), Rejected{CommandKind::Type, Withdrawn{}}}};
  } else if (std::holds_alternative<Running>(state)) {
    interrupt(Interruption::Cancelled);
  } else {
    bool accepted = std::visit(
        [](auto &phase) {
          if constexpr (std::is_base_of_v<Queued, std::decay_t<decltype(phase)>>)
            return phase.withdraw();
          else
            return false;
        },
        state);
    if (!accepted)
      return false;
  }
  return true;
}
bool Command::processPreview(const PreviewUpdate &update, const DispatchContext &ctx) {
  if (finished())
    return true;
  if (ctx.waiting || ctx.batchFailure || generation != safety.generation()) {
    revokePreviewFrame();
    return true;
  }
  // Revocation applies to all queued patches, but a stamp only applies
  // from the patch that supplied it onwards.
  if (auto receiving = std::get_if<Receiving>(&state)) {
    if (!std::holds_alternative<Preview>(receiving->preview))
      return true;
  } else if (auto ready = std::get_if<Ready>(&state); ready && ready->preview) {
    auto candidate = std::get_if<Candidate>(&ready->work);
    if (!candidate || std::holds_alternative<Malformed>(candidate->action))
      return true;
  } else
    return true;
  if (auto inherited = std::get_if<InheritedFrame>(&update.frame))
    return displayPreview(update.fields, *inherited, ctx.now);
  return displayPreview(update.fields, ImplicitFrame{}, ctx.now);
}
bool Command::displayPreview(const Object &fields, FrameRef reference, TimePoint now) {
  if (safety.pending())
    return false;
  executor.preview(source.id.value, fields, reference, now);
  return true;
}

void Command::targetReview(const std::shared_ptr<Command> &target) {
  if (source.turn == target->source.turn && target->kind() == CommandKind::Confirm)
    std::get<PendingCancellation>(state).reviews.emplace_back(target);
}
Command::CommittedCancellation Command::PendingCancellation::commit() && {
  for (auto &target : reviews) {
    if (auto review = target.lock();
        review && review->kind() == CommandKind::Confirm && !review->finished())
      review->interrupt(Interruption::Cancelled);
  }
  return {std::move(request)};
}
// A review can be at the head of the queue. Interrupt it as soon as
// authorized, retaining its cancellation result in the original FIFO slot.
void Command::dispatchCancellation() {
  auto cancel = std::get_if<PendingCancellation>(&state);
  if (cancel && !cancel->reviews.empty() && generation == safety.generation() && !safety.pending())
    state = std::move(*cancel).commit();
}
Command::PendingCancellation::Next Command::PendingCancellation::step(Command &c, const DispatchContext &) {
  if (c.generation != c.safety.generation())
    return request.finish(Skipped{CommandKind::CancelReview, Reason::SafetyBlocked});
  if (c.safety.pending())
    return {};
  return Resume{std::move(*this).commit()};
}
Command::CommittedCancellation::Next Command::CommittedCancellation::step(Command &,
                                                                          const DispatchContext &) {
  return request.finish(Succeeded{Completed<CommandKind::CancelReview>{}});
}
Command::Ready::Next Command::Ready::step(Command &c, const DispatchContext &ctx) {
  if (auto restore = c.executor.discardPreview(c.source.id.value, ctx.now))
    return Discarding{std::move(*this), std::move(*restore)};
  return Resume{WaitingForSafety{std::move(*this)}};
}
Command::Discarding::Next Command::Discarding::step(Command &, const DispatchContext &ctx) {
  if (!restoration.advance(ctx.now))
    return {};
  return Resume{WaitingForSafety{std::move(*this)}};
}
Command::Gate Command::gate(const DispatchContext &ctx, CommandKind kind, FrameRef frame) const {
  if (generation != safety.generation())
    return Skip{Reason::SafetyBlocked};
  if (safety.pending())
    return Wait{};
  if ((ctx.waiting && !independent(kind)) || !executor.canStart(kind, frame))
    return Skip{Reason::Stale};
  return std::monostate{};
}
Command::WaitingForSafety::Next Command::WaitingForSafety::step(Command &c, const DispatchContext &ctx) {
  auto identity = info();
  auto kind = kindOf(identity);
  if (rejection<Withdrawn>())
    return ReadyWithdrawn{request.order, kind};
  if (ctx.batchFailure && !cleanup(kind))
    return request.finish(Skipped{identity, *ctx.batchFailure});
  if (auto skip = rejection<Skip>())
    return request.finish(Skipped{identity, skip->reason});
  auto candidate = std::get_if<Candidate>(&work);
  auto decision = c.gate(ctx, kind, candidate ? candidate->reference : FrameRef{ImplicitFrame{}});
  if (std::holds_alternative<Wait>(decision))
    return {};
  if (auto skip = std::get_if<Skip>(&decision))
    return request.finish(Skipped{identity, skip->reason});
  if (!candidate)
    return request.finish(Skipped{identity, Reason::Stale});
  auto &[stamp, action] = *candidate;
  if (std::holds_alternative<Malformed>(action))
    return request.finish(Failed{identity});
  if (c.executor.inputPending())
    return {};
  try {
    auto progress = c.executor.start(std::get<CommandPayload>(action), stamp, ctx.now, c.source.turn);
    if (auto success = std::get_if<Succeeded>(&progress))
      return request.finish(std::move(*success));
    if (auto limit = std::get_if<CanvasLimitExceeded>(&progress))
      return request.finish(*limit);
    if (auto typing = std::get_if<PreparedTyping>(&progress))
      return PreparedForTyping{std::move(request), stamp, std::move(*typing)};
    return Running{std::move(request), stamp, std::get<Started>(std::move(progress))};
  } catch (const std::exception &) {
    return request.finish(Failed{identity});
  }
}
Command::PreparedForTyping::Next Command::PreparedForTyping::step(Command &c, const DispatchContext &ctx) {
  constexpr auto kind = CommandKind::Type;
  if (ctx.batchFailure)
    return request.finish(Skipped{kind, *ctx.batchFailure});
  auto decision = c.gate(ctx, kind, frame);
  if (auto skip = std::get_if<Skip>(&decision))
    return request.finish(Skipped{kind, skip->reason});
  if (std::holds_alternative<Wait>(decision) || c.executor.inputPending())
    return {};
  try {
    auto lease = c.executor.claim(c.source.turn);
    return Resume{Running{std::move(request), frame, Typing{std::move(text), std::move(lease)}}};
  } catch (const std::exception &) {
    return request.finish(Failed{kind});
  }
}
Command::Running::Next Command::Running::step(Command &c, const DispatchContext &ctx) {
  auto progress = c.executor.advance(execution, frame, ctx.now);
  if (std::holds_alternative<InProgress>(progress))
    return {};
  if (auto success = std::get_if<Succeeded>(&progress))
    return request.finish(std::move(*success));
  if (std::holds_alternative<ui::ReviewCancelled>(progress))
    return request.finish(Interrupted{ActiveOperation{execution}, Interruption::Cancelled});
  return Resume{stop(std::get<ExecutionFailed>(progress))};
}
Command::Stopping::Next Command::Stopping::step(Command &, const DispatchContext &ctx) {
  if (auto drawing = std::get_if<Rendering>(&remaining)) {
    auto restore = std::move(*drawing).rollback(ctx.now);
    return RollingBack{std::move(request), std::move(restore), outcome};
  }
  return request.stop(std::get<ActiveOperation>(remaining), outcome);
}
Command::RollingBack::Next Command::RollingBack::step(Command &, const DispatchContext &ctx) {
  if (!rollback.advance(ctx.now))
    return {};
  return request.stop(ActiveOperation{rollback}, outcome);
}
void Command::abort() {
  state = Aborted{};
  executor.settleInput(source.turn, false);
}
std::optional<CommandEvent> Command::step(const DispatchContext &ctx) try {
  for (;;) {
    bool resume = false;
    auto transition = [&](auto &&next) -> std::optional<State> {
      using T = std::decay_t<decltype(next)>;
      if constexpr (std::is_same_v<T, Stay>)
        return {};
      else if constexpr (requires { next.phase; }) {
        resume = true;
        return std::move(next.phase);
      } else
        return std::move(next);
    };
    auto next = std::visit(
        [&](auto &phase) -> std::optional<State> {
          using T = std::decay_t<decltype(phase)>;
          if constexpr (std::is_same_v<T, Receiving> || std::is_same_v<T, Finished> ||
                        std::is_same_v<T, Aborted> || std::is_same_v<T, ReadyWithdrawn> ||
                        std::is_same_v<T, PreviewWithdrawn>)
            return {};
          else
            return std::visit(transition, phase.step(*this, ctx));
        },
        state);
    if (!next)
      return {};
    state = std::move(*next);
    if (auto done = std::get_if<Finished>(&state)) {
      executor.settleInput(source.turn, done->completion.result.has_value());
      return std::move(done->completion);
    }
    if (auto withdrawn = std::get_if<ReadyWithdrawn>(&state)) {
      executor.settleInput(source.turn, false);
      return *withdrawn;
    }
    if (!resume)
      return {};
  }
} catch (...) {
  // A failed restoration/destruction cannot be retried with a consumed future.
  abort();
  throw;
}
