#include "history.hpp"
#include <zlib.h>
#include <regex>
#include <utility>
#include <double-conversion/double-conversion.h>
using namespace std::literals;
constexpr size_t chunk = 32768, limit = chunk * 256, budget = 7 << 20, pageLimit = 256 << 10;
struct Conflict {};
static void requireRevision(bool ok) {
  if (!ok)
    throw Conflict{};
}
Database::Database(string path) {
  sqlite3 *db = nullptr;
  int rc = sqlite3_open(path.c_str(), &db);
  handle.reset(db);
  check(rc == SQLITE_OK, "Cannot open database");
  sqlite3_busy_timeout(db, 2000);
  query("CREATE TABLE IF NOT EXISTS tasks(id INTEGER PRIMARY KEY AUTOINCREMENT,session_id TEXT NOT "
        "NULL,request TEXT NOT NULL,source TEXT NOT NULL,state TEXT NOT NULL,created REAL NOT "
        "NULL,activated REAL,deactivated REAL,submission_id TEXT)");
  query("CREATE TABLE IF NOT EXISTS history_items(id INTEGER PRIMARY KEY AUTOINCREMENT,session_id TEXT "
        "NOT NULL,task_id INTEGER,created_at INTEGER NOT NULL,kind TEXT NOT NULL,payload TEXT NOT NULL)");
  query("CREATE TABLE IF NOT EXISTS sync_state(scope TEXT PRIMARY KEY,id TEXT NOT NULL UNIQUE,number "
        "INTEGER NOT NULL,revision INTEGER NOT NULL,snapshot TEXT NOT NULL,last_update TEXT,last_digest "
        "TEXT,last_activity INTEGER,writer_epoch TEXT)");
  query("CREATE TABLE IF NOT EXISTS sync_attachments(history_id TEXT NOT NULL,id TEXT NOT NULL,media "
        "TEXT NOT NULL,bytes BLOB NOT NULL,PRIMARY KEY(history_id,id))");
  auto column = [&](string table, string name, string type) {
    if (first("SELECT 1 FROM pragma_table_info(?) WHERE name=?", {table, name}).empty())
      query("ALTER TABLE " + table + " ADD COLUMN " + name + " " + type);
  };
  column("tasks", "submission_id", "TEXT");
  column("sync_state", "last_activity", "INTEGER");
  column("sync_state", "last_digest", "TEXT");
  column("sync_state", "writer_epoch", "TEXT");
  query("CREATE UNIQUE INDEX IF NOT EXISTS local_submissions ON tasks(submission_id)");
}
Array Database::query(string sql, const Array &args, const string *blob) {
  auto db = handle.get();
  sqlite3_stmt *st = nullptr;
  auto ok = [&](int rc) {
    if (rc != SQLITE_OK)
      throw std::runtime_error(sqlite3_errmsg(db));
  };
  ok(sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr));
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(st, sqlite3_finalize);
  int i = 0;
  for (auto &a : args) {
    ++i;
    if (a.is_null())
      ok(sqlite3_bind_null(st, i));
    else if (a.is_double())
      ok(sqlite3_bind_double(st, i, a.as_double()));
    else if (a.is_number())
      ok(sqlite3_bind_int64(st, i, a.to_number<int64_t>()));
    else
      ok(sqlite3_bind_text(st, i, a.as_string().data(), a.as_string().size(), SQLITE_STATIC));
  }
  if (blob)
    ok(sqlite3_bind_blob(st, ++i, blob->data(), blob->size(), SQLITE_STATIC));
  Array rows;
  int rc;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    Object row;
    for (int c = 0; c < sqlite3_column_count(st); ++c) {
      auto &v = row[sqlite3_column_name(st, c)];
      switch (sqlite3_column_type(st, c)) {
      case SQLITE_NULL:
        break;
      case SQLITE_INTEGER:
        v = sqlite3_column_int64(st, c);
        break;
      case SQLITE_FLOAT:
        v = sqlite3_column_double(st, c);
        break;
      default: {
        auto data = (const char *)sqlite3_column_blob(st, c);
        v = string_view(data ? data : "", sqlite3_column_bytes(st, c));
      }
      }
    }
    rows.push_back(std::move(row));
  }
  if (rc != SQLITE_DONE)
    ok(rc);
  return rows;
}
Object Database::first(string sql, const Array &args) {
  auto r = query(sql, args);
  return r.empty() ? Object{} : r.front().as_object();
}
void Database::transaction(std::function<void()> body) {
  query("BEGIN IMMEDIATE");
  struct Rollback {
    sqlite3 *db;
    ~Rollback() {
      if (db)
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
  } rollback{handle.get()};
  body();
  query("COMMIT");
  rollback.db = nullptr;
}
void Database::log(string session, string kind, Json payload, Json task) {
  try {
    query("INSERT INTO history_items(session_id,task_id,created_at,kind,payload) VALUES(?,?,?,?,?)",
          {session, task, g_get_real_time() / 1000, kind,
           payload.is_string() ? str(payload) : js::serialize(payload)});
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
  }
}
Json Database::local(Json id) {
  return get(first("SELECT id FROM tasks WHERE submission_id=?", {id}), "id");
}
string sha(string_view s) {
  g_autofree auto p = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)s.data(), s.size());
  return p;
}
static string b64(string_view data) {
  g_autofree auto p = g_base64_encode((const guchar *)data.data(), data.size());
  return p;
}
// Match the previous writer's sorted JSON.stringify, including ECMAScript numeric keys.
static auto order(string_view k) {
  uint64_t n = UINT32_MAX;
  if (k.size() <= 10 && !k.empty() && (k.size() == 1 || k[0] != '0') &&
      k.find_first_not_of("0123456789") == k.npos)
    n = std::min<uint64_t>(n, std::stoull(string(k)));
  std::u16string units;
  // GLib's converter stops at NUL, which is legal inside a JSON object key.
  for (auto segment : k | std::views::split('\0')) {
    glong len = 0;
    auto part = string_view(segment);
    if (!part.empty()) {
      g_autofree auto utf = g_utf8_to_utf16(part.data(), part.size(), nullptr, &len, nullptr);
      check(utf != nullptr);
      units.append(utf, utf + len);
    }
    units.push_back(0);
  }
  return std::pair(n, std::move(units));
}
string canonical(const Json &value) {
  if (value.is_object()) {
    std::map<std::pair<uint64_t, std::u16string>, string> keys;
    for (auto &entry : value.as_object())
      keys[order(entry.key())] = entry.key();
    string s = "{";
    for (auto &[_, k] : keys) {
      if (s.size() > 1)
        s += ",";
      s += js::serialize(Json(k)) + ":" + canonical(value.at(k));
    }
    return s + "}";
  }
  if (value.is_array()) {
    string s = "[";
    for (auto &v : value.as_array()) {
      if (s.size() > 1)
        s += ",";
      s += canonical(v);
    }
    return s + "]";
  }
  if (value.is_number()) {
    char buf[64];
    double_conversion::StringBuilder builder(buf, sizeof buf);
    check(double_conversion::DoubleToStringConverter::EcmaScriptConverter().ToShortest(
        number(value, -DBL_MAX, DBL_MAX), &builder));
    return builder.Finalize();
  }
  return js::serialize(value);
}
static string itemId(const Json &j) {
  static const std::regex re(R"(^session([1-9][0-9]{0,18})/window(0|[1-9][0-9]{0,18})/item([0-9]{6})$)");
  string id = ident(j);
  std::smatch m;
  check(std::regex_match(id, m, re) && m[3] != "000000");
  std::stoll(m[1]);
  std::stoll(m[2]);
  return id;
}
static bool citedOnly(const Json &item) {
  return one(field(item, "kind"), {"observation", "image_header", "system_prompt"});
}
static std::set<string> citations(const Object &data) {
  std::set<string> result;
  for (auto &f : data.at("files").as_array())
    for (auto &x : list(get(f, "referenced_item_ids")))
      result.insert(ident(x));
  return result;
}
History::Manifest History::attachments(const Object &data) {
  Manifest refs;
  for (auto &row : data.at("items").as_array())
    for (auto &a : list(get(row, "attachments"))) {
      auto id = ident(a.at("id"));
      auto size = integer(a.at("byte_count"), 1);
      auto media = ident(a.at("media_type"));
      check(one(media, {"image/jpeg", "audio/wav"}) && size <= int64_t(limit) && !refs.contains(id));
      refs[id] = {id, ident(row.at("id")), media, size_t(size)};
    }
  return refs;
}
static void paginate(std::vector<Array> &pages, const Array &rows) {
  size_t size = 2;
  for (auto &r : rows) {
    auto n = wireBytes(r);
    if (size == 2 || size + 1 + n > pageLimit) {
      pages.emplace_back();
      size = 2;
    }
    size += n + (size > 2);
    pages.back().push_back(r);
  }
}
static Object plan(const Object &snapshot, Object hist, int mode, std::vector<Array> &pages) {
  auto rows = snapshot.at("items").as_array();
  std::ranges::sort(rows, [](auto &a, auto &b) {
    auto x = number(fallback(get(a, "created"), 0)), y = number(fallback(get(b, "created"), 0));
    return x == y ? key(a.at("id")) < key(b.at("id")) : x > y;
  });
  string prefix = "session" + key(hist.at("number")) + "/window0/item";
  int sequence = 0;
  for (auto &row : rows) {
    auto id = key(row.at("id"));
    if (id.starts_with(prefix) && id.size() == prefix.size() + 6 &&
        id.find_first_not_of("0123456789", prefix.size()) == string::npos)
      sequence = std::max(sequence, std::stoi(id.substr(prefix.size())));
  }
  if (sequence && mode < 2)
    hist["last_item_sequence"] = sequence;
  auto checkpoint = [&]() {
    pages.clear();
    paginate(pages, rows);
    hist["remaining_items"] = rows.size();
    Object cp{{"revision", snapshot.at("revision")}};
    if (snapshot.contains("last_update_id"))
      cp["last_update_id"] = snapshot.at("last_update_id");
    return Object{{"history", hist}, {"state_checkpoint", cp}};
  };
  Object base = snapshot;
  base["items"] = Array{};
  std::vector<Array> folders;
  if (wireBytes(base) > budget) {
    std::map<int64_t, Array, std::greater<>> groups;
    remove_if(base.at("files").as_array(), [&](auto &f) {
      if (get(f, "owner_task_id").is_null())
        return false;
      groups[integer(f.at("owner_task_id"), 1)].push_back(f);
      return true;
    });
    size_t used = 2;
    Array meta;
    for (auto &[id, files] : groups) {
      size_t n = wireBytes(files) - 2;
      if (n + 2 > limit)
        return checkpoint();
      meta.push_back(
          Object{{"task_id", id}, {"count", files.size()}, {"wire_bytes", n + 1 - files.size()}});
      if (folders.empty() || used + 1 + n > pageLimit) {
        folders.emplace_back();
        used = 2;
      }
      used += n + (used > 2);
      append(folders.back(), files);
    }
    if (!meta.empty())
      base["deferred_files"] = meta;
    if (mode == 0 && wireBytes(base) > budget) {
      Array deferred, ids, subs;
      size_t visible = 0, wire = 0;
      remove_if(base.at("tasks").as_array(), [&](auto &t) {
        if (get(t, "state") == "active")
          return false;
        deferred.push_back(t);
        return true;
      });
      std::ranges::sort(deferred,
                        [](auto &a, auto &b) { return integer(a.at("id")) > integer(b.at("id")); });
      for (auto &d : deferred) {
        ids.push_back(d.at("id"));
        if (!field(d, "submission_id").empty())
          subs.push_back(d.at("submission_id"));
        visible += get(d, "hidden") != true;
        wire += wireBytes(d);
      }
      if (!ids.empty())
        base["deferred_tasks"] = Object{
            {"ids", ids}, {"visible_count", visible}, {"submission_ids", subs}, {"wire_bytes", wire}};
      paginate(pages, deferred);
    }
  }
  size_t size = wireBytes(base);
  if (size > budget)
    return checkpoint();
  auto &inlineRows = base.at("items").as_array();
  for (auto &row : rows) {
    size += wireBytes(row) + !inlineRows.empty();
    if (size > budget)
      break;
    inlineRows.push_back(row);
  }
  rows.erase(rows.begin(), rows.begin() + inlineRows.size());
  hist["remaining_items"] = rows.size();
  pages.insert(pages.end(), folders.begin(), folders.end());
  paginate(pages, rows);
  return {{"history", hist}, {"state_snapshot", base}};
}
History::History(Database &db, string scope, bool fresh, int mode, std::function<int64_t()> clock)
    : db(db), scope(scope), now(clock) {
  previous = db.first("SELECT * FROM sync_state WHERE scope=?", {scope});
  preserve = !fresh && !previous.empty();
  bool resume = preserve && (get(previous, "last_activity").is_null() ||
                             now() - integer(previous.at("last_activity")) < 28800);
  id = resume ? field(previous, "id") : uuid();
  Object hist{{"id", id},
              {"number", integer(fallback(get(previous, "number"), 0)) + !resume},
              {"resume", resume},
              {"retention_days", 30}};
  snapshot = preserve ? parseJson(field(previous, "snapshot")).as_object()
                      : Object{{"version", 1},     {"revision", 0},    {"next_task_id", 1},
                               {"tasks", Array{}}, {"files", Array{}}, {"items", Array{}}};
  if (preserve) {
    check(integer(previous.at("revision")) == revision());
    digest = previous.at("last_digest");
    if (!previous.at("last_update").is_null())
      digest = sha(canonical(parseJson(field(previous, "last_update"))));
  }
  previous.erase("snapshot");
  previous.erase("last_update");
  auto refs = citations(snapshot);
  remove_if(snapshot.at("items").as_array(), [&](auto &r) {
    if (refs.contains(ident(r.at("id"))))
      return false;
    if (!citedOnly(r) && !(get(r, "expires_at").is_number() && number(r.at("expires_at")) <= now()) &&
        !(one(field(r, "kind"), {"user_text", "assistant_text"}) && get(r, "created").is_number() &&
          number(r.at("created")) <= now() - 2592000))
      return false;
    for (auto &a : list(get(r, "attachments")))
      expired.insert(ident(a.at("id")));
    return true;
  });
  origin = revision();
  taskRevision = origin;
  restore = plan(snapshot, hist, mode, pages);
  original = attachments(snapshot);
  std::erase_if(original, [&](auto &pair) { return !refs.contains(pair.second.item); });
}
bool History::current() {
  auto row = db.first("SELECT id,revision,writer_epoch FROM sync_state WHERE scope=?", {scope});
  return field(row, "id") == id && get(row, "revision") == revision() &&
         get(row, "writer_epoch") == (epoch.empty() ? get(previous, "writer_epoch") : Json(epoch));
}
void History::confirm() {
  string token = uuid();
  db.transaction([&] {
    auto row = db.first("SELECT id,revision,writer_epoch FROM sync_state WHERE scope=?", {scope});
    for (auto k : {"id", "revision", "writer_epoch"})
      check(get(row, k) == get(previous, k), "History changed during startup");
    auto old = get(previous, "id");
    if (preserve) {
      for (auto &a : expired)
        db.query("DELETE FROM sync_attachments WHERE history_id=? AND id=?", {old, a});
      if (str(old) != id)
        db.query("UPDATE sync_attachments SET history_id=? WHERE history_id=?", {id, old});
    } else if (!row.empty())
      db.query("DELETE FROM sync_attachments WHERE history_id=?", {old});
    db.query("INSERT OR REPLACE INTO "
             "sync_state(scope,id,number,revision,snapshot,last_digest,last_activity,writer_epoch) "
             "VALUES(?,?,?,?,?,?,?,?)",
             {scope, id, restore.at("history").at("number"), revision(), js::serialize(snapshot), digest,
              now(), token});
  });
  epoch = token;
}
void History::touch() {
  db.query("UPDATE sync_state SET last_activity=? WHERE scope=? AND id=? AND revision=? AND writer_epoch=? "
           "AND last_activity IS NOT ?",
           {now(), scope, id, revision(), epoch, now()});
}
static void validate(string_view collection, const Json &row) {
  if (collection == "tasks") {
    check(row.at("title").is_string() && row.at("request").is_string() &&
          one(field(row, "source"), {"typed", "spoken_summary"}) &&
          one(field(row, "state"), {"active", "queued", "done"}) && row.at("hidden").is_bool() &&
          row.at("created").is_number());
    for (auto k : {"changed", "activated", "deactivated", "last_accessed"})
      check(get(row, k).is_null() || get(row, k).is_number());
    for (auto k : {"reason", "submission_id", "origin_item_id"})
      check(get(row, k).is_null() || get(row, k).is_string());
    return;
  }
  integer(row.at("revision"), 1);
  bool sealed = !field(row, "ciphertext").empty();
  if (collection == "files") {
    check(sealed && row.at("referenced_task_ids").is_array());
    return;
  }
  auto kind = field(row, "kind");
  check(number(row.at("created")) <= number(row.at("expires_at")));
  std::set<int64_t> tasks;
  for (auto &t : row.at("task_ids").as_array())
    check(tasks.insert(integer(t, 1)).second);
  if (kind == "user_text")
    check(row.at("text").is_string() && get(row, "ciphertext").is_null());
  else {
    check(get(row, "text").is_null());
    if (kind == "observation")
      check(get(row, "ciphertext").is_null() || sealed);
    else
      check(sealed && one(kind, {"assistant_text", "reasoning", "command", "command_result", "image_header",
                                 "system_prompt"}));
  }
  auto &refs = list(get(row, "attachments"));
  check(refs.empty() || (refs.size() <= 2 && kind == "observation"));
  std::set<string> types;
  for (auto &a : refs) {
    auto d = ident(a.at("id"));
    check(d.size() == 64 && d.find_first_not_of("0123456789abcdef") == string::npos &&
          types.insert(ident(a.at("media_type"))).second);
  }
}
static void mergeRows(Array &rows, const Object &u, string collection, string singular) {
  string del = "delete_" + singular + "_ids", up = "upsert_" + collection;
  if (collection != "items")
    check(u.at(del).is_array() && u.at(up).is_array());
  std::set<string> changed;
  auto distinct = [&](const Json &value) {
    auto id = collection == "tasks"   ? std::to_string(integer(value, 1))
              : collection == "items" ? itemId(value)
                                      : ident(value);
    check(changed.insert(id).second);
    return id;
  };
  for (auto &v : list(get(u, del)))
    distinct(v);
  remove_if(rows, [&](auto &row) { return changed.contains(key(row.at("id"))); });
  std::map<string, size_t> positions;
  for (size_t i = 0; i < rows.size(); i++)
    positions[key(rows[i].at("id"))] = i;
  for (auto &r : list(get(u, up))) {
    auto id = distinct(r.at("id"));
    check(wireBytes(r) <= limit - 3);
    if (positions.contains(id) && collection != "tasks") {
      auto &old = rows[positions[id]];
      requireRevision(!get(r, "revision").is_null() &&
                      integer(r.at("revision")) > integer(fallback(get(old, "revision"), 0)));
      if (collection == "items")
        requireRevision(get(old, "kind") == get(r, "kind") &&
                        number(old.at("created")) == number(r.at("created")));
    }
    validate(collection, r);
    if (positions.contains(id))
      rows[positions[id]] = r;
    else
      rows.push_back(r);
  }
}
void History::reset() {
  active.clear();
  transfer.clear();
  buffer.clear();
  count = index = 0;
  update.clear();
  next.clear();
  received.clear();
  missing.clear();
  deadline = 0;
}
Packet History::reply(string reason) {
  Object fields{{"update_id", active},
                {"revision", revision()},
                {"outcome", reason.empty() ? "committed" : "rejected"}};
  if (!reason.empty())
    fields["reason"] = reason;
  reset();
  return {encode(message("memory.updated", fields))};
}
Packet History::expire() {
  return reply("storage_failure");
}
string History::read(string blob) {
  return field(db.first("SELECT bytes FROM sync_attachments WHERE history_id=? AND id=?", {id, blob}),
               "bytes");
}
Packet History::advance() {
  if (!missing.empty()) {
    transfer = uuid();
    index = count = 0;
    buffer.clear();
    return {encode(message(
        "memory.attachment.request",
        {{"attachment_id", missing.front().id}, {"transfer_id", transfer}, {"update_id", active}}))};
  }
  auto hash = sha(canonical(update));
  auto refs = attachments(next);
  bool tasksChanged =
      (!update.at("upsert_tasks").as_array().empty() || !update.at("delete_task_ids").as_array().empty()) &&
      next.at("tasks") != snapshot.at("tasks");
  std::map<string, string> saved;
  db.transaction([&] {
    db.query("UPDATE sync_state SET revision=?,snapshot=?,last_update=NULL,last_digest=?,last_activity=? "
             "WHERE scope=? AND id=? AND revision=? AND writer_epoch=?",
             {next.at("revision"), js::serialize(next), hash, now(), scope, id, revision(), epoch});
    requireRevision(db.changes() == 1);
    for (auto &[k, _] : attachments(snapshot)) {
      if (refs.contains(k) && !received.contains(k))
        continue;
      if (original.contains(k) && !retired.contains(k))
        saved[k] = read(k);
      db.query("DELETE FROM sync_attachments WHERE history_id=? AND id=?", {id, k});
    }
    for (auto &[k, b] : received)
      db.query("INSERT INTO sync_attachments(history_id,id,media,bytes) VALUES(?,?,?,?)",
               {id, k, refs.at(k).media}, &b);
  });
  retired.merge(saved);
  snapshot = std::move(next);
  // Only publish task changes once the entire edit, including attachments, commits.
  if (tasksChanged)
    taskRevision = revision();
  digest = hash;
  return reply();
}
Packet History::apply() {
  if (field(snapshot, "last_update_id") == active) {
    requireRevision(sha(canonical(update)) == str(digest));
    return reply();
  }
  requireRevision(integer(update.at("base_revision")) == revision());
  check(get(update, "origin_event_id").is_null() || update.at("origin_event_id").is_string());
  next = snapshot;
  next["revision"] = integer(revision() + 1);
  next["last_update_id"] = active;
  auto nextId = integer(update.at("next_task_id"), 1);
  requireRevision(nextId >= integer(snapshot.at("next_task_id")));
  next["next_task_id"] = nextId;
  auto &tasks = next.at("tasks").as_array();
  auto &files = next.at("files").as_array();
  auto &items = next.at("items").as_array();
  mergeRows(tasks, update, "tasks", "task");
  mergeRows(files, update, "files", "file");
  mergeRows(items, update, "items", "item");
  std::set<TaskId> deleted;
  for (auto &id : update.at("delete_task_ids").as_array())
    deleted.insert(TaskId::parse(id));
  std::set<string> changed, itemIds;
  std::set<int64_t> taskIds;
  for (auto &f : update.at("upsert_files").as_array())
    changed.insert(ident(f.at("id")));
  remove_if(files, [&](auto &f) {
    return !get(f, "owner_task_id").is_null() && deleted.contains(TaskId::parse(f.at("owner_task_id"))) &&
           !changed.contains(key(f.at("id")));
  });
  for (auto &t : tasks) {
    auto n = integer(t.at("id"), 1);
    requireRevision(n < nextId);
    taskIds.insert(n);
  }
  for (auto &i : items)
    itemIds.insert(ident(i.at("id")));
  for (auto &f : files) {
    if (!get(f, "owner_task_id").is_null())
      check(taskIds.contains(integer(f.at("owner_task_id"), 1)));
    std::set<int64_t> tr;
    std::set<string> ir;
    for (auto &t : list(get(f, "referenced_task_ids"))) {
      auto n = integer(t, 1);
      check(taskIds.contains(n) && tr.insert(n).second);
    }
    for (auto &i : list(get(f, "referenced_item_ids"))) {
      auto k = itemId(i);
      check(itemIds.contains(k) && ir.insert(k).second);
    }
  }
  check(wireBytes(next) - wireBytes(items) + 2 <= budget);
  auto cited = citations(next);
  std::map<string, int> position;
  int seq = 0;
  for (auto &i : list(get(update, "upsert_items"))) {
    auto k = ident(i.at("id"));
    check(!citedOnly(i) || cited.contains(k));
    position[k] = ++seq;
  }
  if (!changed.empty() || !deleted.empty() || !update.at("delete_file_ids").as_array().empty())
    remove_if(items, [&](auto &i) { return citedOnly(i) && !cited.contains(ident(i.at("id"))); });
  auto known = attachments(snapshot), refs = attachments(next);
  size_t total = 0;
  for (auto &i : items)
    for (auto &entry : list(get(i, "attachments"))) {
      auto &a = refs.at(ident(entry.at("id")));
      if (known.contains(a.id)) {
        auto &old = known.at(a.id);
        check(old.size == a.size && old.media == a.media);
        if (old.item == a.item) {
          if (!position.contains(a.item) || !db.first("SELECT 1 FROM sync_attachments WHERE history_id=? "
                                                      "AND id=? AND media=? AND length(bytes)=?",
                                                      {id, a.id, a.media, a.size})
                                                 .empty())
            continue;
        } else
          check(position.contains(old.item) && position.contains(a.item) &&
                position[old.item] < position[a.item]);
      }
      total += a.size;
      check(total <= 32 << 20);
      missing.push_back(a);
    }
  return advance();
}
static string compressPage(string s) {
  z_stream z{};
  check(deflateInit2(&z, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 31, 8, Z_DEFAULT_STRATEGY) == Z_OK);
  string out(deflateBound(&z, s.size()), 0);
  z.next_in = (Bytef *)s.data();
  z.avail_in = s.size();
  z.next_out = (Bytef *)out.data();
  z.avail_out = out.size();
  auto rc = deflate(&z, Z_FINISH);
  deflateEnd(&z);
  check(rc == Z_STREAM_END);
  out.resize(z.total_out);
  return out;
}
// Fetch each frozen page only when the DataChannel has room. The coroutine
// owns the request because dispatch can return before the first page is read.
Replies History::archive(Object m) {
  auto type = field(m, "type");
  if (type == "memory.history.request") {
    size_t page = integer(m.at("page_index"));
    check(integer(m.at("origin_revision")) == origin && page <= nextPage && page < pages.size(),
          "Unknown history page");
    check(get(m, "stream").is_null() || get(m, "stream") == "gzip-binary-v1");
    bool stream = !page && get(m, "stream") == "gzip-binary-v1";
    size_t end = stream ? pages.size() : page + 1;
    for (; page < end; page++) {
      check(current(), "Stale history reader");
      string data = js::serialize(pages[page]);
      if (stream)
        data = compressPage(std::move(data));
      size_t n = (data.size() + chunk - 1) / chunk;
      for (size_t i = 0; i < n; i++) {
        auto piece = data.substr(i * chunk, chunk);
        if (stream) {
          string frame;
          auto put = [&](auto v) { frame.append((char *)&v, sizeof v); };
          put(GUINT64_TO_BE(origin));
          put(GUINT64_TO_BE(page));
          put(GUINT32_TO_BE(i));
          put(GUINT32_TO_BE(n));
          co_yield Packet(frame + piece, true);
        } else
          co_yield Packet(encode(message("memory.history.page", {{"origin_revision", origin},
                                                                 {"page_index", page},
                                                                 {"chunk_index", i},
                                                                 {"chunk_count", n},
                                                                 {"data", b64(piece)}})));
      }
      nextPage = std::max(nextPage, page + 1);
    }
    co_return;
  }
  if (type == "memory.attachment.request") {
    auto k = ident(m.at("attachment_id"));
    Object r{{"transfer_id", ident(m.at("transfer_id"))}, {"attachment_id", k}};
    check(get(m, "update_id").is_null());
    string data;
    if (original.contains(k))
      db.transaction([&] {
        if (current())
          data = retired.contains(k) ? retired.at(k) : read(k);
      });
    if (data.empty() || data.size() != original.at(k).size || sha(data) != k) {
      co_yield Packet(encode(message("memory.attachment.unavailable", r)));
      co_return;
    }
    auto n = (data.size() + chunk - 1) / chunk;
    r["count"] = n;
    for (size_t i = 0; i < n; i++) {
      r["index"] = i;
      r["data"] = b64(data.substr(i * chunk, chunk));
      co_yield Packet(encode(message("memory.attachment.chunk", r)));
    }
    co_return;
  }
}
Replies History::handle(const Object &m) {
  auto type = field(m, "type");
  if (one(type, {"memory.history.request", "memory.attachment.request"}))
    return archive(m);
  // Apply edits synchronously so the very next command sees this revision.
  check(one(type, {"memory.update", "memory.attachment.chunk", "memory.attachment.unavailable"}));
  bool edit = type == "memory.update";
  if (edit) {
    auto incoming = ident((get(m, "update").is_null() ? m.at("chunk") : m.at("update")).at("update_id"));
    check(active.empty() || incoming == active, "Interleaved updates");
    active = incoming;
  }
  check(incomplete(), "Unexpected attachment");
  Packet response;
  try {
    requireRevision(!epoch.empty() && current());
    deadline = now_ms() + 30000;
    if (edit)
      check(transfer.empty() && (m.contains("update") != m.contains("chunk")));
    if (edit && m.contains("update")) {
      check(!count);
      update = m.at("update").as_object();
      response = apply();
    } else {
      if (!edit)
        check(!missing.empty() && type == "memory.attachment.chunk" &&
              field(m, "transfer_id") == transfer && field(m, "attachment_id") == missing.front().id);
      auto &c = edit ? m.at("chunk").as_object() : m;
      size_t n = integer(c.at("count"), 1);
      check(n <= 256 && (!count || count == n) && std::cmp_equal(integer(c.at("index")), index) &&
            index < n);
      count = n;
      string encoded = field(c, "data");
      check(!encoded.empty());
      gsize len;
      g_autofree auto raw = g_base64_decode(encoded.c_str(), &len);
      string_view bytes((const char *)raw, len);
      check(len <= chunk && b64(bytes) == encoded &&
            buffer.size() + len <= (edit ? limit : missing.front().size));
      buffer += bytes;
      if (++index < count)
        return noReplies();
      if (edit) {
        update = parseJson(buffer).as_object();
        check(field(update, "update_id") == active);
        response = apply();
      } else {
        auto a = missing.front();
        check(a.size == buffer.size() && sha(buffer) == a.id);
        received[a.id] = std::move(buffer);
        missing.pop_front();
        response = advance();
      }
    }
  } catch (const Conflict &) {
    response = reply("revision_conflict");
  } catch (const std::exception &) {
    response = reply("storage_failure");
  }
  return singleReply(std::move(response));
}
