#pragma once
#include "history.hpp"

#include "controls.hpp"
class TaskStore {
  struct Remote {
    Json row;
    int64_t since;
  };
  using Tasks = std::map<TaskId, Remote>;
  struct Selection {
    Json local;
    std::optional<Remote> task;
  };
  Database &db;
  std::optional<int64_t> taskRevision;
  std::shared_ptr<const Tasks> tasks = std::make_shared<Tasks>();
  std::shared_ptr<Selection> selection = std::make_shared<Selection>();
  static Selection selected(const Selection &, const Tasks &);

public:
  struct Snapshot {
    std::shared_ptr<const Tasks> tasks;
    std::shared_ptr<Selection> selection;
  };
  explicit TaskStore(Database &db) : db(db) {}
  Snapshot snapshot() const { return {tasks, selection}; }
  Json title() const;
  bool refresh(const History &);
  void submit(string id, string text, string sub);
  bool reject(string sub);
  Json local(const Snapshot &, const CommandInfo &command) const;
  bool complete(const Snapshot &, const Succeeded &operation);
};
