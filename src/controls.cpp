#include "controls.hpp"
#include "command_kind.hpp"
#include <format>
#include <utility>
using namespace std::chrono_literals;
void Frames::invalidate() {
  if (!recent.empty())
    retired = recent.back().sent;
  recent.clear();
  ++generation;
}
void Frames::sent(int epoch, int64_t ntp, double acquired, int64_t end, double at) {
  if (epoch != generation || ntp > end || end - ntp > 5000)
    return;
  while (!recent.empty() && (recent.size() >= 64 || at - recent.front().at > 5000))
    recent.pop_front();
  recent.push_back({ntp, end, at, acquired});
}
std::optional<double> Frames::match(FrameRef stamp, double now) const {
  if (recent.empty() || now - recent.back().at > 5000)
    return {};
  if (std::holds_alternative<ImplicitFrame>(stamp))
    return retired ? std::nullopt : std::optional(recent.back().acquired);
  auto supplied = std::get_if<ExplicitFrame>(&stamp);
  double n = supplied ? supplied->stamp : std::get<InheritedFrame>(stamp).stamp;
  if (n <= retired || n > 9007199254740991.)
    return {};
  double distance = 51;
  std::optional<double> at;
  for (auto &s : recent) {
    double d = std::max({s.capture - n, n - s.sent, 0.});
    if (now - s.at <= 5000 && d < distance) {
      at = s.acquired;
      distance = d;
    }
  }
  return at;
}
int CommandExecutor::category(CommandKind t) const {
  using enum CommandKind;
  switch (t) {
  case Click:
  case RightClick:
  case DoubleClick:
  case Drag:
  case Down:
    return CLICK;
  case Move:
    return desktop.buttonHeld() ? CLICK : MOTION;
  case Scroll:
    return MOTION;
  case Type:
  case Press:
  case Hold:
  case Hotkey:
  case Spotlight:
    return KEYBOARD;
  default:
    return -1;
  }
}
bool CommandExecutor::allows(CommandKind type, FrameRef stamp) const {
  int k = category(type);
  if (k < 0)
    return true;
  auto ref = frames.match(stamp);
  return ref && desktop.permits(k, *ref);
}
bool CommandExecutor::needsFrame(CommandKind kind) const {
  return category(kind) >= 0 || kind == CommandKind::Confirm || kind == CommandKind::Hangup ||
         kind == CommandKind::Draw;
}
bool CommandExecutor::canStart(CommandKind kind, FrameRef reference) const {
  if (!needsFrame(kind))
    return true;
  auto ref = frames.match(reference);
  int categoryId = category(kind);
  return ref && (categoryId < 0 || desktop.permits(categoryId, *ref));
}
void CommandExecutor::preview(const string &id, const Object &fields, FrameRef reference, TimePoint now) {
  drawingState.updatePreview(id, frames.match(reference) ? &fields : nullptr, now);
}
string confirmation(string s) {
  check(g_utf8_validate(s.c_str(), s.size(), nullptr) && s.find_first_of("\r\n") == s.npos &&
        g_utf8_strlen(s.c_str(), -1) <= 32 && !s.empty());
  g_autoptr(GRegex) trim = g_regex_new("^[\\t\\p{Zs}\\x{200b}]+|[\\t\\p{Zs}\\x{200b}]+$",
                                       GRegexCompileFlags(0), GRegexMatchFlags(0), nullptr);
  g_autofree char *clean =
      g_regex_replace_literal(trim, s.c_str(), -1, 0, "", GRegexMatchFlags(0), nullptr);
  return g_regex_match_simple("^\\p{L}[\\p{L}\\p{M} '’-]*$", clean, GRegexCompileFlags(0),
                              GRegexMatchFlags(0))
             ? clean
             : "continue";
}
static PointerPlan::Destination destination(const DesktopState &app, const Json &value,
                                            bool relative = false) {
  bool pair = value.is_array();
  if (pair)
    check(value.as_array().size() == 2);
  auto axis = [&](const char *key, size_t i, int logical, int picture) -> PointerPlan::Axis {
    auto &v = pair ? value.at(i) : value.at(key);
    if (v.is_object()) {
      auto &r = get(v, "relative");
      auto &a = get(v, "absolute");
      check(r.is_null() != a.is_null());
      if (!r.is_null()) {
        check(relative);
        return PointerPlan::Relative{int(floor(number(r, -65536, 65536) * logical / picture + .5))};
      }
    }
    return std::min(logical - 1, int(round(number(v.is_object() ? v.at("absolute") : v, 0, picture) *
                                           logical / picture)));
  };
  return {axis("x", 0, app.w, app.video_w), axis("y", 1, app.h, app.video_h)};
}
static Position coords(const DesktopState &app, const Json &value) {
  auto p = destination(app, value);
  return {std::get<int>(p.x), std::get<int>(p.y)};
}
PointerAction PointerPlan::resolve(std::optional<Position> cursor, const DesktopState &app) const {
  auto axis = [&](const Axis &v, int Position::*field, int limit) {
    if (auto absolute = std::get_if<int>(&v))
      return *absolute;
    check(cursor.has_value());
    int p = (*cursor).*field + std::get<Relative>(v).offset;
    check(p >= 0 && p < limit);
    return p;
  };
  return std::visit(
      [&](auto op) -> PointerAction {
        using T = decltype(op);
        if constexpr (std::is_same_v<T, Destination>) {
          return {PointerAction::Move{{axis(op.x, &Position::x, app.w), axis(op.y, &Position::y, app.h)}}};
        } else {
          if constexpr (std::is_same_v<T, PointerAction::Drag>) {
            if (!op.from)
              op.from = cursor;
          } else if (!op.to)
            op.to = cursor;
          return {std::move(op)};
        }
      },
      operation);
}
static const std::map<string, int> keys = {
    {"escape", 1},  {"esc", 1},       {"1", 2},      {"2", 3},          {"3", 4},          {"4", 5},
    {"5", 6},       {"6", 7},         {"7", 8},      {"8", 9},          {"9", 10},         {"0", 11},
    {"minus", 12},  {"-", 12},        {"equal", 13}, {"=", 13},         {"backspace", 14}, {"tab", 15},
    {"q", 16},      {"w", 17},        {"e", 18},     {"r", 19},         {"t", 20},         {"y", 21},
    {"u", 22},      {"i", 23},        {"o", 24},     {"p", 25},         {"[", 26},         {"]", 27},
    {"enter", 28},  {"return", 28},   {"ctrl", 29},  {"control", 29},   {"a", 30},         {"s", 31},
    {"d", 32},      {"f", 33},        {"g", 34},     {"h", 35},         {"j", 36},         {"k", 37},
    {"l", 38},      {";", 39},        {"'", 40},     {"`", 41},         {"shift", 42},     {"\\", 43},
    {"z", 44},      {"x", 45},        {"c", 46},     {"v", 47},         {"b", 48},         {"n", 49},
    {"m", 50},      {",", 51},        {".", 52},     {"/", 53},         {"option", 56},    {"alt", 56},
    {"space", 57},  {"capslock", 58}, {"f1", 59},    {"f2", 60},        {"f3", 61},        {"f4", 62},
    {"f5", 63},     {"f6", 64},       {"f7", 65},    {"f8", 66},        {"f9", 67},        {"f10", 68},
    {"f11", 87},    {"f12", 88},      {"home", 102}, {"up", 103},       {"pageup", 104},   {"left", 105},
    {"right", 106}, {"end", 107},     {"down", 108}, {"pagedown", 109}, {"insert", 110},   {"delete", 111},
    {"cmd", 125},   {"command", 125}, {"meta", 125}, {"super", 125},
};
Array CommandExecutor::modifiers() const {
  Array result;
  for (auto &[k, name] : app.held_keys)
    if (k == 29 || k == 42 || k == 56 || k == 125)
      result.emplace_back(name);
  return result;
}
static std::vector<TextChunk> typing(const DesktopState &app, string text) {
  check(!text.empty() && text.find('\0') == text.npos &&
        g_utf8_validate(text.data(), text.size(), nullptr));
  std::vector<TextChunk> out;
  if (app.utf8) {
    for (const char *p = text.c_str(); *p;) {
      auto begin = p;
      for (int i = 0; i < 16 && *p; i++)
        p = g_utf8_next_char(p);
      out.emplace_back(string(begin, p));
    }
  } else {
    const string shifted = "~!@#$%^&*()_+{}:\"<>?|", plain = "`1234567890-=[];',./\\";
    for (unsigned char ch : text) {
      auto pos = shifted.find(ch);
      std::vector<int> codes;
      if (pos != shifted.npos || g_ascii_isupper(ch))
        codes.emplace_back(42);
      string k = ch == ' '    ? "space"
                 : ch == '\t' ? "tab"
                 : ch == '\n' || ch == '\r'
                     ? "enter"
                     : string(1, pos == shifted.npos ? g_ascii_tolower(ch) : plain[pos]);
      codes.emplace_back(keys.at(k));
      out.emplace_back(KeyChord{std::move(codes)});
    }
  }
  return out;
}
DrawingState::Render DrawingState::render(Object scene, TimePoint now) {
  return {ui.render(std::move(scene)), now + 2500ms};
}
void DrawingState::invalidate() {
  if (!draft)
    return;
  draft.reset();
  auto restore = std::get_if<Restoring>(&pending);
  if (auto detached = std::get_if<Detached>(&pending))
    restore = &detached->restore;
  if (restore) {
    if (restore->target == Restoring::Target::Draft)
      restore->target = Restoring::Target::InvalidatedDraft;
  } else if (std::holds_alternative<std::monostate>(pending))
    pending = ResetPreview{};
  // A pending preview checks draft ownership when its reply arrives.
  // An active edit will already replace the scene or roll back to the
  // committed one, so neither path needs a separate reset.
}
bool DrawingState::advancePreview(TimePoint now) {
  if (std::holds_alternative<Applying>(pending) || std::holds_alternative<Restoring>(pending))
    return true; // The command at the head of the queue owns this reply.
  if (std::holds_alternative<Abandoned>(pending)) {
    pending = Detached{restoreScene(now)};
    return false;
  }
  if (auto detached = std::get_if<Detached>(&pending))
    return restored(detached->restore, now);
  if (auto showing = std::get_if<Showing>(&pending)) {
    bool accepted = false;
    try {
      if (!showing->render.ready(now))
        return false;
      accepted = true;
    } catch (const std::exception &) {
      // A rejected preview must be removed before the next command.
    }
    if (!accepted || !draft || draft->id != showing->owner) {
      removePreview(now);
      return false;
    }
    draft->visible = std::move(showing->scene);
  } else if (auto removing = std::get_if<RemovingPreview>(&pending)) {
    if (!removing->render.ready(now))
      return false;
  } else if (std::holds_alternative<ResetPreview>(pending)) {
    removePreview(now);
    return false;
  }
  pending = std::monostate{};
  return true;
}
void DrawingState::updatePreview(const string &id, const Object *fields, TimePoint now) {
  check(std::holds_alternative<std::monostate>(pending));
  if (!fields)
    return dismiss(id, now);
  try {
    if (auto scene = preview(id, *fields)) {
      auto reply = render(*scene, now);
      pending = Showing{id, std::move(*scene), std::move(reply)};
    }
  } catch (const std::exception &) {
    dismiss(id, now);
  }
}
void DrawingState::removePreview(TimePoint now) {
  draft.reset();
  pending = RemovingPreview{render(drawings.scene(), now)};
}
void DrawingState::dismiss(string_view id, TimePoint now) {
  if (draft && draft->id == id)
    removePreview(now);
}
std::optional<Restoration> DrawingState::discardForCommand(string_view id, TimePoint now) {
  if (!draft || draft->id != id)
    return {};
  check(std::holds_alternative<std::monostate>(pending));
  draft.reset();
  pending = Restoring{render(drawings.scene(), now)};
  return Restoration{*this};
}
std::optional<Object> DrawingState::preview(string id, const Object &u) {
  if (get(u, "op") == "begin") {
    auto p = fallback(get(u, "preview"), Object{}).as_object();
    auto t = commandType(field(u, "command_type", field(p, "type", p.contains("at") ? "label" : "")));
    if (!one(t, {"label", "ink"}) || (draft && draft->id != id))
      return {};
    p["type"] = t;
    if (draft)
      draft->fields = std::move(p);
    else
      draft.emplace(id, std::move(p));
  }
  if (!draft || draft->id != id)
    return {};
  auto &fields = draft->fields;
  auto &a = get(u, "append");
  if (a.is_string())
    fields["text"] = field(fields, "text") + str(a);
  if (a.is_array()) {
    auto pts = list(get(fields, "points"));
    append(pts, a.as_array());
    check(pts.size() <= 8192);
    fields["points"] = pts;
  }
  auto type = field(fields, "type");
  if (field(fields, "text").empty() && (type != "ink" || list(get(fields, "points")).empty()))
    return {};
  auto next = drawings;
  next.edit(type, fields);
  return next.scene();
}

bool DrawingState::Render::ready(TimePoint now) {
  if (response.wait_for(0s) != std::future_status::ready) {
    check(now < deadline, "Render timeout");
    return false;
  }
  check(response.get(), "Scene rejected");
  return true;
}

CommandKind describe(DrawingOperation operation) {
  return operation == DrawingOperation::Clear ? CommandKind::ClearAnnotations : CommandKind::Draw;
}
Rendering DrawingState::apply(const DrawingCommand &command, TimePoint now) {
  auto next = drawings;
  auto shape = command.shape();
  const auto &fields = command.fields();
  next.edit(shape, fields);
  double speed{};
  if (shape == "ink" && !get(fields, "speed").is_null() && get(fields, "tool") != "selection")
    speed = number(fields.at("speed"), 1, 10000);
  return begin(DrawingOperation::Draw, std::move(next), speed, now);
}
Rendering DrawingState::apply(const ClearAnnotations &command, TimePoint now) {
  auto next = drawings;
  next.edit("annotations.clear", command.fields);
  return begin(DrawingOperation::Clear, std::move(next), 0, now);
}
Rendering DrawingState::begin(DrawingOperation operation, Drawings next, double speed, TimePoint now) {
  check(std::holds_alternative<std::monostate>(pending));
  Applying edit{operation, std::move(next), speed, now, Applying::Due{now}};
  renderFrame(edit, now);
  pending = std::move(edit);
  return Rendering{*this};
}
void DrawingState::renderFrame(Applying &edit, TimePoint now) {
  auto partial = edit.speed ? edit.next.animationFrame(drawings, edit.speed, (now - edit.began).count())
                            : std::nullopt;
  if (partial)
    edit.frame = Applying::Partial{render(std::move(*partial), now), now + 33ms};
  else
    edit.frame = Applying::Final{render(edit.next.scene(), now)};
}
std::optional<DrawingOperation> DrawingState::advance(TimePoint now) {
  auto &edit = std::get<Applying>(pending);
  if (auto final = std::get_if<Applying::Final>(&edit.frame)) {
    if (!final->render.ready(now))
      return {};
    auto operation = edit.operation;
    drawings = std::move(edit.next);
    if (operation == DrawingOperation::Clear)
      draft.reset();
    else if (draft)
      draft->visible.reset();
    pending = std::monostate{};
    return operation;
  }
  if (auto partial = std::get_if<Applying::Partial>(&edit.frame)) {
    if (!partial->render.ready(now))
      return {};
    edit.frame = Applying::Due{partial->next};
  }
  if (now >= std::get<Applying::Due>(edit.frame).at)
    renderFrame(edit, now);
  return {};
}
DrawingState::Restoring DrawingState::restoreScene(TimePoint now) {
  if (draft && draft->visible)
    return Restoring{render(*draft->visible, now), Restoring::Target::Draft};
  return Restoring{render(drawings.scene(), now)};
}
bool DrawingState::restored(Restoring &restore, TimePoint now) {
  if (!restore.render.ready(now))
    return false;
  if (restore.target == Restoring::Target::InvalidatedDraft) {
    restore = Restoring{render(drawings.scene(), now)};
    return false;
  }
  pending = std::monostate{};
  return true;
}
void Rendering::Abandon::operator()(DrawingState *state) const noexcept {
  state->pending = DrawingState::Abandoned{};
}
DrawingOperation Rendering::operation() const {
  check(owner != nullptr, "Drawing transaction already settled");
  return std::get<DrawingState::Applying>(owner->pending).operation;
}
std::optional<DrawingOperation> Rendering::advance(TimePoint now) {
  check(owner != nullptr, "Drawing transaction already settled");
  auto done = owner->advance(now);
  if (done)
    owner.release();
  return done;
}
DrawingRollback Rendering::rollback(TimePoint now) && {
  auto original = operation();
  auto &state = *owner;
  state.pending = state.restoreScene(now);
  owner.release();
  return DrawingRollback{original, Restoration{state}};
}
void Restoration::Detach::operator()(DrawingState *state) const noexcept {
  auto restore = std::move(std::get<DrawingState::Restoring>(state->pending));
  state->pending = DrawingState::Detached{std::move(restore)};
}
bool Restoration::advance(TimePoint now) {
  check(owner != nullptr, "Restoration already settled");
  if (!owner->restored(std::get<DrawingState::Restoring>(owner->pending), now))
    return false;
  owner.release();
  return true;
}

CommandInfo describe(const Succeeded &success) {
  return std::visit(
      [](const auto &value) -> CommandInfo {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, TaskCommand>)
          return value;
        else if constexpr (std::is_same_v<T, ui::ReviewOutcome>)
          return CommandKind::Confirm;
        else if constexpr (std::is_same_v<T, CanvasList>)
          return CommandKind::ListCanvases;
        else if constexpr (std::is_same_v<T, DrawingOperation>)
          return describe(value);
        else
          return T::kind;
      },
      success);
}

namespace {
// The same mapping classifies queued and running actions and constructs
// their final result. Operations with output must provide it explicitly.
struct Complete {
  using K = CommandKind;
  Succeeded operator()(const Sleeping &) const { return Completed<K::Sleep>{}; }
  Succeeded operator()(const Angle &) const { return Completed<K::Angle>{}; }
  Succeeded operator()(const Release &) const { return Completed<K::Release>{}; }
  Succeeded operator()(const Up &) const { return Completed<K::Up>{}; }
  Succeeded operator()(const Finish &) const { return Completed<K::Finish>{}; }
  Succeeded operator()(const Hangup &) const { return Completed<K::Hangup>{}; }
  Succeeded operator()(const TaskCommand &task) const { return task; }
  Succeeded operator()(const ReleaseAction &item) const { return std::visit(*this, item); }
  Succeeded operator()(const PointerPlan &item) const { return std::visit(*this, item.operation); }
  Succeeded operator()(const PointerAction &item) const { return std::visit(*this, item.operation); }
  Succeeded operator()(const PointerPlan::Destination &) const { return Completed<K::Move>{}; }
  Succeeded operator()(const PointerAction::Move &) const { return Completed<K::Move>{}; }
  Succeeded operator()(const PointerAction::Drag &) const { return Completed<K::Drag>{}; }
  Succeeded operator()(const PointerAction::Down &) const { return Completed<K::Down>{}; }
  Succeeded operator()(const PointerAction::Click &) const { return Completed<K::Click>{}; }
  Succeeded operator()(const KeyChord &item) const {
    if (item.hold.empty())
      return Completed<K::Press>{};
    return Completed<K::Hold>{};
  }
  Succeeded operator()(const Shortcut &) const { return Completed<K::Hotkey>{}; }
  Succeeded operator()(const ScrollAction &) const { return Completed<K::Scroll>{}; }
  Succeeded operator()(const Sending &item) const { return std::visit(*this, item.action); }
};
struct Describe {
  using K = CommandKind;
  CommandInfo operator()(const ListCanvases &) const { return K::ListCanvases; }
  CommandInfo operator()(const TypeText &) const { return K::Type; }
  CommandInfo operator()(const Confirm &) const { return K::Confirm; }
  CommandInfo operator()(const Reviewing &) const { return K::Confirm; }
  CommandInfo operator()(const DrawingCommand &) const { return K::Draw; }
  CommandInfo operator()(const ClearAnnotations &) const { return K::ClearAnnotations; }
  CommandInfo operator()(const auto &item) const { return describe(Complete{}(item)); }
};
} // namespace
CommandInfo describe(const CommandPayload &payload) {
  return std::visit(Describe{}, payload);
}
CommandInfo describe(const Execution &execution) {
  if (std::holds_alternative<Typing>(execution))
    return CommandKind::Type;
  return std::visit(
      [&](const auto &item) -> CommandInfo {
        if constexpr (std::is_same_v<std::decay_t<decltype(item)>, Rendering>)
          return describe(item.operation());
        else
          return Describe{}(item);
      },
      std::get<Started>(execution));
}

CommandPayload CommandExecutor::decode(const Object &c, const CommandInfo &info, TimePoint received) const {
  using K = CommandKind;
  if (auto task = std::get_if<TaskCommand>(&info))
    return ReleaseAction{*task};
  auto type = kindOf(info);
  if (type == K::Release)
    return ReleaseAction{Release{}};
  if (type == K::Up)
    return ReleaseAction{Up{}};
  if (type == K::Finish)
    return ReleaseAction{Finish{}};
  if (type == K::Hangup)
    return ReleaseAction{Hangup{}};
  if (type == K::Sleep || type == K::Wait) {
    auto target =
        type == K::Wait
            ? TimePoint{Milliseconds{number(c.at("timestamp"), 0, 9007199254740991.) * 1000}}
            : received + Milliseconds{number(fallback(get(c, "ms"), fallback(get(c, "duration_ms"), 500)),
                                             0, 60000)};
    return Sleeping{target};
  }
  if (type == K::Angle)
    return Angle{number(c.at("degrees"), -360, 360)};
  if (type == K::ListCanvases)
    return ListCanvases{};
  if (type == K::ClearAnnotations)
    return ClearAnnotations{c};
  if (type == K::Draw)
    return DrawingCommand{c};
  if (type == K::Confirm) {
    check(c.at("at").is_array());
    auto ms = number(c.at("ms"), 0, 10000);
    check(ms > 0);
    return Confirm{coords(app, c.at("at")), std::max(1, int(round(ms))),
                   confirmation(ident(c.at("action")))};
  }
  if (type == K::Type)
    return TypeText{str(fallback(get(c, "text"), get(c, "character")))};
  if (type == K::Scroll)
    return ScrollAction{
        int(round(number(fallback(get(c, "dx"), fallback(get(c, "delta_x"), 0)), -10000, 10000))),
        int(round(number(fallback(get(c, "dy"), fallback(get(c, "delta_y"), 0)), -10000, 10000)))};
  if (category(type) == KEYBOARD) {
    Array names;
    std::vector<int> codes;
    bool hot = type == K::Hotkey || type == K::Spotlight;
    if (type == K::Spotlight)
      names.emplace_back("super");
    else if (!hot)
      names.push_back(fallback(get(c, "key"), get(c, "character")));
    else if (get(c, "keys").is_array())
      names = c.at("keys").as_array();
    else {
      auto shortcut = ident(fallback(get(c, "hotkey"), get(c, "name")));
      for (auto key : shortcut | std::views::split('+'))
        names.emplace_back(string_view(key));
    }
    check(!names.empty() && names.size() <= 16);
    string name;
    for (auto &k : names) {
      name = ident(k);
      std::ranges::transform(name, name.begin(), g_ascii_tolower);
      if (name == "spotlight")
        name = "super";
      codes.emplace_back(keys.at(name));
    }
    if (hot)
      return Shortcut{std::move(codes)};
    return KeyChord{std::move(codes), type == K::Hold ? name : ""};
  }
  check(category(type) >= 0);
  auto dest = fallback(get(c, "to"), get(c, "at"));
  if (dest.is_null() && (c.contains("x") || c.contains("y")))
    dest = c;
  if (type == K::Drag && dest.is_null()) {
    check(get(c, "from").is_null());
    ident(c.at("button"));
    type = K::Down;
  }
  if (type == K::Move)
    return PointerPlan{destination(app, dest, true)};
  bool twice = type == K::DoubleClick || get(c, "button") == "double";
  auto &rawButton = get(c, "button");
  auto name = rawButton.is_null() ? "left" : ident(rawButton);
  check(one(name, {"left", "middle", "right", "double"}), "Unknown mouse button");
  auto button = type == K::RightClick || name == "right" ? MouseButton::Right
                : name == "middle"                       ? MouseButton::Middle
                                                         : MouseButton::Left;
  if (type == K::Drag) {
    std::optional<Position> from;
    if (!get(c, "from").is_null())
      from = coords(app, c.at("from"));
    return PointerPlan{PointerAction::Drag{coords(app, dest), from, button, twice}};
  }
  std::optional<Position> to;
  if (!dest.is_null())
    to = coords(app, dest);
  if (type == K::Down)
    return PointerPlan{PointerAction::Down{to, button}};
  return PointerPlan{PointerAction::Click{to, button, twice}};
}

void CommandExecutor::send(const InputAction &action, FrameRef stamp) {
  auto ref = frames.match(stamp);
  check(ref && desktop.perform(action, *ref), "Input interrupted or unsupported");
}

InputLease::InputLease(CommandExecutor &executor, TurnId turn) : owner(nullptr, ReleaseTurn{turn}) {
  check(!executor.inputOwner || executor.inputOwner == turn, "Input belongs to another turn");
  executor.inputOwner = turn;
  owner.reset(&executor);
}
void InputLease::ReleaseTurn::operator()(CommandExecutor *executor) const noexcept {
  executor->settleInput(turn, false);
}
Reviewing::Reviewing(Overlay &ui, const Confirm &review, TimePoint deadline)
    : point(review.point), deadline(deadline),
      response(ui.confirm(point.x, point.y, review.ms, review.label)), session(&ui) {
}
void Reviewing::Cancel::operator()(Overlay *ui) const noexcept {
  try {
    ui->cancel();
  } catch (...) {
    ui->lost = true;
  }
}

Progress CommandExecutor::start(CommandPayload &payload, FrameRef stamp, TimePoint now, TurnId turn) {
  return std::visit(
      [&](auto &item) -> Progress {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, ListCanvases>) {
          try {
            return Succeeded{drawingState.committed().canvases()};
          } catch (const TooManyCanvases &) {
            return CanvasLimitExceeded{};
          }
        } else if constexpr (std::is_same_v<T, ReleaseAction>) {
          if (inputOwner && inputOwner != turn)
            return Complete{}(item);
          auto input = claim(turn);
          check(desktop.releaseHeld());
          if (desktop.inputPending())
            return Started{Sending{std::move(input), std::move(item)}};
          input.commit();
          return Complete{}(item);
        } else if constexpr (std::is_same_v<T, Angle>) {
          ui.angle(item.degrees);
          return Complete{}(item);
        } else if constexpr (std::is_same_v<T, Sleeping>) {
          check(item.until <= now + 60s);
          if (now < item.until)
            return Started{item};
          return Complete{}(item);
        } else if constexpr (std::is_same_v<T, TypeText>) {
          check(app.held_keys.empty());
          return PreparedTyping{typing(app, std::move(item.text))};
        } else if constexpr (std::is_same_v<T, Confirm>) {
          check(app.held_keys.empty() && !desktop.buttonHeld());
          return Started{Reviewing{ui, item, now + Milliseconds{item.ms + 1000}}};
        } else if constexpr (std::is_same_v<T, DrawingCommand> || std::is_same_v<T, ClearAnnotations>) {
          return Started{drawingState.apply(item, now)};
        } else if constexpr (std::is_same_v<T, PointerPlan>) {
          auto pointer = item.resolve(cursor, app);
          auto input = claim(turn);
          auto to = pointer.destination();
          if (to)
            ui.pointer(to->x, to->y, !std::holds_alternative<PointerAction::Move>(pointer.operation));
          // A synchronous backend can move to the start of a drag and then
          // fail. Invalidate before the first side effect, commit only on success.
          cursor.reset();
          send(pointer, stamp);
          if (desktop.inputPending())
            return Started{Sending{std::move(input), std::move(pointer)}};
          input.commit();
          cursor = to;
          return Complete{}(item);
        } else {
          auto input = claim(turn);
          if constexpr (std::is_same_v<T, Shortcut>) {
            if (item.codes.size() == 1)
              check(app.held_keys.empty() && !desktop.buttonHeld());
            send(KeyChord{item.codes}, stamp);
          } else {
            if constexpr (std::is_same_v<T, KeyChord>)
              if (item.hold.empty())
                check(!app.held_keys.contains(item.codes.front()));
            send(item, stamp);
          }
          if (desktop.inputPending())
            return Started{Sending{std::move(input), std::move(item)}};
          input.commit();
          return Complete{}(item);
        }
      },
      payload);
}

ExecutionResult CommandExecutor::advance(Execution &execution, FrameRef stamp, TimePoint now) try {
  auto step = [&](auto &item) -> ExecutionResult {
    using T = std::decay_t<decltype(item)>;
    if constexpr (std::is_same_v<T, Sending> || std::is_same_v<T, Typing>) {
      if (!desktop.advanceInput())
        return ExecutionFailed{};
      if (desktop.inputPending())
        return InProgress{};
      if constexpr (std::is_same_v<T, Sending>) {
        if (auto pointer = std::get_if<PointerAction>(&item.action))
          cursor = pointer->destination();
        item.input.commit();
        return Complete{}(item);
      } else {
        if (item.next < item.chunks.size())
          std::visit([&](auto &chunk) { send(std::move(chunk), stamp); }, item.chunks.at(item.next++));
        if (item.next < item.chunks.size() || desktop.inputPending())
          return InProgress{};
        item.input.commit();
        return Succeeded{Completed<CommandKind::Type>{}};
      }
    } else if constexpr (std::is_same_v<T, Sleeping>) {
      check(item.until <= now + 60s);
      if (now < item.until)
        return InProgress{};
      return Complete{}(item);
    } else if constexpr (std::is_same_v<T, Reviewing>) {
      if (item.response.wait_for(0s) != std::future_status::ready) {
        check(now < item.deadline, "Review timeout");
        return InProgress{};
      }
      auto outcome = item.response.get();
      item.session.release();
      if (!outcome)
        return outcome.error();
      cursor = item.point;
      return Succeeded{*outcome};
    } else if constexpr (std::is_same_v<T, Rendering>) {
      if (auto completed = item.advance(now))
        return Succeeded{*completed};
      return InProgress{};
    }
  };
  if (auto typing = std::get_if<Typing>(&execution))
    return step(*typing);
  return std::visit(step, std::get<Started>(execution));
} catch (const std::exception &) {
  return ExecutionFailed{};
}
