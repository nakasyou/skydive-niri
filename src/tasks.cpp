#include "tasks.hpp"
TaskStore::Selection TaskStore::selected(const Selection &s, const Tasks &table) {
  if (!s.task)
    return s;
  auto it = table.find(TaskId::parse(s.task->row.at("id")));
  if (it != table.end() && it->second.since == s.task->since)
    return {s.local, it->second};
  return {};
}

Json TaskStore::title() const {
  auto s = selected(*selection, *tasks);
  return s.task ? Json(field(s.task->row, "title", field(s.task->row, "request"))) : nil;
}
bool TaskStore::refresh(const History &sync) {
  if (taskRevision == sync.taskRevision)
    return false;
  bool initial = !taskRevision;
  auto table = std::make_shared<Tasks>();
  std::optional<Remote> activated;
  for (auto &row : sync.snapshot.at("tasks").as_array()) {
    auto k = TaskId::parse(row.at("id"));
    auto it = tasks->find(k);
    bool same = it != tasks->end() && get(row, "state") == get(it->second.row, "state") &&
                get(row, "submission_id") == get(it->second.row, "submission_id");
    Remote r{row, same ? it->second.since : sync.revision()};
    (*table)[k] = r;
    if (!activated && get(row, "state") == "active" && (initial || !same))
      activated = r;
  }
  tasks = table;
  taskRevision = sync.taskRevision;
  if (initial || activated)
    selection = std::make_shared<Selection>(
        Selection{activated ? db.local(get(activated->row, "submission_id")) : nil, activated});
  return true;
}

void TaskStore::submit(string id, string text, string sub) {
  double now = g_get_real_time() / 1e6;
  db.query("INSERT INTO tasks(session_id,request,submission_id,source,state,created,activated) "
           "VALUES(?,?,?,'text','active',?,?)",
           {id, text, sub, now, now});
  selection = std::make_shared<Selection>(Selection{db.local(Json(sub)), {}});

  db.log(id, "input.text.append", Object{{"submission_id", sub}}, selection->local);
}
bool TaskStore::reject(string sub) {
  auto local = db.local(Json(sub));
  if (local.is_null())
    return false;
  db.query("UPDATE tasks SET state='dismissed',deactivated=? WHERE id=?", {g_get_real_time() / 1e6, local});
  if (local != selected(*selection, *tasks).local)
    return false;
  selection = std::make_shared<Selection>();
  return true;
}
Json TaskStore::local(const Snapshot &b, const CommandInfo &command) const {
  if (std::holds_alternative<InvalidTask>(command))
    return nil;
  auto task = std::get_if<TaskCommand>(&command);
  if (!task)
    return selected(*b.selection, *b.tasks).local;
  auto it = b.tasks->find(task->target);
  return it == b.tasks->end() ? nil : db.local(get(it->second.row, "submission_id"));
}
bool TaskStore::complete(const Snapshot &b, const Succeeded &operation) {
  const auto command = describe(operation);
  if (!std::holds_alternative<TaskCommand>(command) && kindOf(command) != CommandKind::Finish)
    return false;
  const auto local = this->local(b, command);
  auto sel = selected(*b.selection, *b.tasks);
  auto task = std::get_if<TaskCommand>(&command);
  if (task && task->action == TaskCommand::Action::Activate) {
    auto it = b.tasks->find(task->target);
    if (it == b.tasks->end())
      return false;
    db.query("UPDATE tasks SET state='active',activated=?,deactivated=NULL WHERE id=?",
             {g_get_real_time() / 1e6, local});
    *b.selection = {local, it->second};
  } else if (task || kindOf(command) == CommandKind::Finish) {
    db.query("UPDATE tasks SET state=?,deactivated=? WHERE id=?",
             {task && task->action == TaskCommand::Action::Dismiss ? "dismissed" : "done",
              g_get_real_time() / 1e6, local});
    if (task && (!sel.task || task->target != TaskId::parse(sel.task->row.at("id"))) &&
        (local.is_null() || sel.local != local))
      return false;
    *b.selection = {};

    return b.selection == selection;
  }
  return false;
}
