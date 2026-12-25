#pragma once
#include "json.hpp"
#include <variant>

struct TurnId {
  int64_t value{};
  auto operator<=>(const TurnId &) const = default;
};

enum class CommandKind {
  Unknown,
  Confirm,
  CancelReview,
  Release,
  Up,
  ListCanvases,
  ClearAnnotations,
  Draw,
  Hangup,
  Finish,
  Sleep,
  Wait,
  Angle,
  Type,
  Scroll,
  Press,
  Hold,
  Hotkey,
  Spotlight,
  Click,
  RightClick,
  DoubleClick,
  Drag,
  Down,
  Move
};

inline string commandType(string name) {
  constexpr string_view prefix = "computer.";
  if (name.starts_with(prefix))
    name.erase(0, prefix.size());
  return name;
}
constexpr CommandKind commandKind(std::string_view name) {
  using enum CommandKind;
  if (name == "confirm")
    return Confirm;
  if (name == "confirm.cancel")
    return CancelReview;
  if (name == "release")
    return Release;
  if (name == "up" || name == "mouse_up")
    return Up;
  if (name == "canvas.list")
    return ListCanvases;
  if (name == "annotations.clear")
    return ClearAnnotations;
  if (name == "hangup")
    return Hangup;
  if (name == "stop" || name == "finish")
    return Finish;
  if (name == "sleep")
    return Sleep;
  if (name == "wait")
    return Wait;
  if (name == "angle")
    return Angle;
  if (name == "type" || name == "text")
    return Type;
  if (name == "scroll")
    return Scroll;
  if (name == "press" || name == "key")
    return Press;
  if (name == "hold")
    return Hold;
  if (name == "hotkey")
    return Hotkey;
  if (name == "spotlight")
    return Spotlight;
  if (name == "click" || name == "left_click")
    return Click;
  if (name == "right_click")
    return RightClick;
  if (name == "double_click")
    return DoubleClick;
  if (name == "drag")
    return Drag;
  if (name == "down" || name == "mouse_down")
    return Down;
  if (name == "move")
    return Move;
  for (auto shape :
       {"box", "fill", "rect", "line", "circle", "arc", "polyline", "platter", "label", "canvas", "ink"})
    if (name == shape)
      return Draw;
  return Unknown;
}
// A task operation always contains a validated target. Invalid wire input is
// only reportable, never an executable task.
struct TaskCommand {
  enum class Action { Activate, Finish, Dismiss };
  Action action;
  TaskId target;
  TaskCommand(Action action, TaskId target) : action(action), target(target) {}
};
struct InvalidTask {};
using CommandInfo = std::variant<CommandKind, TaskCommand, InvalidTask>;

inline CommandKind kindOf(const CommandInfo &info) {
  if (auto kind = std::get_if<CommandKind>(&info))
    return *kind;
  return CommandKind::Unknown; // Task operations have no input or overlay category.
}
inline CommandInfo identify(const Object &fields) {
  auto type = commandType(ident(fields.at("type")));
  if (type == "task.activate" || type == "task.finish" || type == "task.dismiss") {
    auto id = TaskId::tryParse(get(fields, "task_id"));
    if (!id)
      return InvalidTask{};
    using enum TaskCommand::Action;
    return TaskCommand{type == "task.activate" ? Activate : type == "task.finish" ? Finish : Dismiss, *id};
  }
  return commandKind(type);
}
constexpr bool cleanup(CommandKind kind) {
  return kind == CommandKind::Release || kind == CommandKind::CancelReview;
}
constexpr bool independent(CommandKind kind) {
  return cleanup(kind) || kind == CommandKind::ListCanvases || kind == CommandKind::ClearAnnotations;
}
