#include "protocol.hpp"

void CommandScheduler::invalidate(bool acknowledged) {
  control.invalidate();
  for (auto &[_, command] : pending) {
    if (acknowledged)
      command->acknowledgeInput();
    else
      command->interrupt(Interruption::Stale);
  }
}

void CommandScheduler::skipDependents(TurnId turn, Reason reason, ReadyOrder from) {
  for (auto &[_, command] : pending)
    if (command->remote().turn == turn && (!command->order() || command->order() >= from))
      command->skip(reason);
}
void CommandScheduler::activity(const Activity &activity) {
  if (activity.dragging)
    control.pointerInterrupted();
  for (auto &[_, command] : pending) {
    auto kind = command->kind();
    int k = activity.dragging && kind == CommandKind::Move ? CLICK : control.category(kind);
    if (k < 0 || (!control.cursorMonitor() && k != CLICK && activity.kind != "click" &&
                  !(activity.kind == "keyboard" && k == KEYBOARD)))
      continue;
    command->interrupt(Interruption::Stale);
  }
}

void CommandScheduler::enqueue(const Object &m, TurnId turn, bool waiting, TaskStore::Snapshot snapshot,
                               TimePoint now) {
  check(integer(m.at("batch_seq"), 1) == batch + 1, "Batch sequence mismatch");
  auto &updates = m.at("updates").as_array();
  check(pending.size() + updates.size() <= 4096 && queue.size() + updates.size() <= 4096,
        "Desktop queue full");
  auto &stamp = get(m, "input_video_capture_ntp_ms");
  if (!stamp.is_null())
    integer(stamp);
  auto group = std::make_shared<Batch>(Batch{std::move(snapshot)});
  for (auto &v : updates) {
    auto &u = v.as_object();
    CommandId key{ident(u.at("command_id"))};
    auto op = field(u, "op");
    check(one(op, {"ready", "begin", "delta", "cancelled"}));
    bool final = op == "ready";
    auto &kind = final ? u.at("command").at("type") : get(u, "command_type");
    if (final || !kind.is_null())
      check(ident(kind).starts_with("computer."), "Invalid command prefix");
    auto capture = fallback(get(u, "input_video_capture_ntp_ms"), stamp);
    WireStamp ref;
    if (!capture.is_null())
      ref = integer(capture);
    if (terminal.contains(key))
      continue;
    if (op == "cancelled") {
      auto it = pending.find(key);
      if (it == pending.end()) {
        terminal.insert(key);
        continue;
      }
      auto &command = *it->second;
      bool preview = command.receiving();
      if (!command.withdraw())
        continue;
      if (preview) {
        terminal.insert(key);
        pending.erase(it);
      }
      continue;
    }
    auto &ptr = pending[key];
    if (!ptr)
      ptr = std::make_shared<Command>(key, turn, control, safety);
    if (!ptr->receiving())
      continue;
    if (!final) {
      queue.emplace_back(Work{ptr, group, ptr->update(u, ref, waiting)});
      continue;
    }
    ptr->ready(u.at("command").as_object(), ++serial, now, waiting, ref);
    if (ptr->kind() == CommandKind::CancelReview) {
      for (auto &[_, candidate] : pending)
        ptr->targetReview(candidate);
      cancellations.emplace_back(ptr);
    }
    queue.emplace_back(Work{ptr, group});
  }
  ++batch;
}
void CommandScheduler::dispatchCancellations() {
  if (safety.pending())
    return;
  for (auto &cancel : cancellations)
    if (auto request = cancel.lock())
      request->dispatchCancellation();
  cancellations.clear();
}
void CommandScheduler::clear() {
  check(queue.size() < 4096, "Desktop queue full");
  queue.emplace_back(LocalClear{});
}
bool CommandScheduler::LocalClear::step(CommandExecutor &control, TimePoint now) {
  if (auto restoration = std::get_if<DrawingRollback>(&state))
    return restoration->advance(now);
  if (auto rendering = std::get_if<Rendering>(&state)) {
    try {
      return rendering->advance(now).has_value();
    } catch (const std::exception &) {
      state = std::move(*rendering).rollback(now);
      return false;
    }
  }
  if (!control.inputPending())
    state = control.clearOverlay(now);
  return false;
}
bool CommandScheduler::canContinueTyping() const {
  auto work = queue.empty() ? nullptr : std::get_if<Work>(&queue.front());
  return work && work->command->canContinueTyping();
}
std::optional<CommandScheduler::Report> CommandScheduler::step(bool waiting, TimePoint now) {
  dispatchCancellations();
  if (!control.advanceOverlay(now))
    return {};
  if (queue.empty())
    return {};
  if (auto clear = std::get_if<LocalClear>(&queue.front())) {
    if (clear->step(control, now))
      queue.pop_front();
    return {};
  }
  auto &work = std::get<Work>(queue.front());
  DispatchContext ctx{waiting, {}, now};
  const auto &remote = work.command->remote();
  auto &failures = work.batch->failures;
  if (auto it = failures.find(remote.turn); it != failures.end())
    ctx.batchFailure = it->second;
  if (work.preview) {
    if (!work.command->processPreview(*work.preview, ctx))
      return {};
    queue.pop_front();
    return {};
  }
  auto &command = *work.command;
  auto event = command.step(ctx);
  if (!event)
    return {};
  auto done = std::move(work);
  queue.pop_front();
  pending.erase(remote.id);
  terminal.insert(remote.id);
  auto propagate = [&](Reason reason, ReadyOrder order, CommandKind kind) {
    done.batch->failures.try_emplace(remote.turn, reason);
    if (kind == CommandKind::Confirm)
      skipDependents(remote.turn, reason, order);
  };
  if (auto withdrawn = std::get_if<ReadyWithdrawn>(&*event)) {
    propagate(withdrawn->reason(), withdrawn->order, withdrawn->kind);
    return {};
  }
  auto &completion = std::get<CommandCompletion>(*event);
  if (auto failure = completion.failure())
    propagate(*failure, completion.order, kindOf(completion.info()));
  return Report{remote.id, remote.turn, done.batch->snapshot, std::move(completion), now};
}

void CommandScheduler::stop() {
  cancellations.clear();
  queue.clear();
  pending.clear();
  control.release();
}
