#pragma once
#include "json.hpp"
#include <sqlite3.h>
#include <generator>
struct Database {
private:
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> handle{nullptr, sqlite3_close};

public:
  explicit Database(string path);
  int changes() const { return sqlite3_changes(handle.get()); }
  Database(const Database &) = delete;
  Array query(string sql, const Array &args = {}, const string *blob = nullptr);
  Object first(string sql, const Array &args = {});
  void transaction(std::function<void()> body);
  void log(string session, string kind, Json payload, Json task = nullptr);
  Json local(Json id);
};
struct Packet {
  string data;
  bool binary = false;
};
using Replies = std::generator<Packet>;
inline Replies noReplies() {
  co_return;
}
inline Replies singleReply(Packet packet) {
  co_yield std::move(packet);
}

struct History {
  Database &db;
  string scope, id, epoch;
  Object snapshot, restore;
  std::vector<Array> pages;
  size_t nextPage{};
  int64_t origin;
  int64_t taskRevision{};
  double deadline{};
  std::function<int64_t()> now;
  History(
      Database &, string scope, bool fresh = false, int mode = 0,
      std::function<int64_t()> clock = []() { return time(nullptr); });
  int64_t revision() const { return integer(snapshot.at("revision")); }
  bool incomplete() const { return !active.empty(); }
  void confirm();
  void touch();
  Replies handle(const Object &m);
  Packet expire();

private:
  Replies archive(Object request);
  Object previous, next, update;
  Json digest;
  bool preserve{};
  std::set<string> expired;
  struct Attachment {
    string id, item, media;
    size_t size;
  };
  using Manifest = std::map<string, Attachment>;
  Manifest original;
  std::map<string, string> retired, received;
  std::deque<Attachment> missing;
  string active, transfer, buffer;
  size_t count{}, index{};
  static Manifest attachments(const Object &);
  bool current();
  string read(string);
  Packet reply(string reason = {});
  Packet advance();
  Packet apply();
  void reset();
};
string sha(string_view);
string canonical(const Json &);
