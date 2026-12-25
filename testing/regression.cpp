#include "event_loop.hpp"
#include "media.hpp"
#include <gtest/gtest.h>
#include <fstream>
#include <sstream>
#include <zlib.h>
#include "desktop/backends.hpp"
struct DesktopTest {
  static std::stop_token capture(Desktop &d, Grab grab) {
    auto &ctx = d.backends->context;
    d.backends->capture = makeCapture(ctx, std::move(grab));
    return ctx.captureStop.get_token();
  }
  static void connect(Desktop &d, InputDevice &device) { d.backends->input.open(device); }
};
namespace {
using namespace std::chrono_literals;
Array load(string name) {
  std::ifstream file("testing/" + name + ".json");
  std::ostringstream s;
  s << file.rdbuf();
  return js::parse(s.str()).as_array();
}
Object edit(int revision = 0) {
  return {{"update_id", "update" + std::to_string(revision)},
          {"base_revision", revision},
          {"next_task_id", 100},
          {"upsert_files", Array{}},
          {"upsert_tasks", Array{}},
          {"delete_task_ids", Array{}},
          {"delete_file_ids", Array{}}};
}
Object item(string id = "session1/window0/item000001") {
  return {{"id", id},     {"kind", "command"},          {"revision", 1},         {"task_ids", Array{}},
          {"created", 1}, {"expires_at", 4000000000LL}, {"ciphertext", "opaque"}};
}
Object task() {
  return {{"id", 1},           {"title", "first"}, {"request", "One"}, {"source", "typed"},
          {"state", "active"}, {"hidden", false},  {"created", 1}};
}
Object fileRow() {
  return {{"id", "f"},
          {"revision", 1},
          {"ciphertext", "bytes"},
          {"referenced_task_ids", Array{}},
          {"referenced_item_ids", Array{"session1/window0/item000001"}}};
}
Object attachment() {
  auto i = item();
  i["kind"] = "observation";
  i["attachments"] = Array{Object{{"id", sha("abc")}, {"media_type", "image/jpeg"}, {"byte_count", 3}}};
  auto u = edit();
  u["upsert_items"] = Array{i};
  u["upsert_files"] = Array{fileRow()};
  return u;
}
Object requestBlob() {
  return {
      {"type", "memory.attachment.request"}, {"attachment_id", sha("abc")}, {"transfer_id", "transfer"}};
}
Object chunk(const Object &request, string bytes = "YWJj") {
  return {{"type", "memory.attachment.chunk"},
          {"attachment_id", sha("abc")},
          {"transfer_id", request.at("transfer_id")},
          {"index", 0},
          {"count", 1},
          {"data", bytes}};
}
Object handle(History &h, Object m) {
  Object response;
  for (auto &&packet : h.handle(m))
    response = js::parse(packet.data).as_object();
  return response;
}
Object apply(History &h, Object u) {
  return handle(h, {{"type", "memory.update"}, {"update", u}});
}
std::optional<CommandCompletion> stepForResult(Command &command, const DispatchContext &ctx) {
  auto event = command.step(ctx);
  if (!event)
    return {};
  return std::get<CommandCompletion>(std::move(*event));
}
struct Scenario : testing::TestWithParam<Json> {};
struct DrawingCase : Scenario {};
TEST_P(DrawingCase, Scene) {
  auto &example = GetParam();
  SCOPED_TRACE(field(example, "title"));
  Drawings d{int(integer(example.at("w"))), int(integer(example.at("h")))};
  for (auto &step : example.at("ops").as_array()) {
    SCOPED_TRACE(js::serialize(step));
    auto next = d;
    if (step.at(2) == "disconnected") {
      Desktop desktop(false);
      Overlay ui;
      CommandExecutor c(desktop, ui, d);
      c.frames.sent(0, ntp_ms(), now_ms());
      SafetyGate safety;
      Command action({"drawing"}, {}, c, safety);
      auto fields = step.at(1).as_object();
      fields["type"] = "computer." + str(step.at(0));
      action.ready(std::move(fields), 1, monotonicNow(), false);
      auto done = stepForResult(action, {false, {}, monotonicNow()});
      ASSERT_TRUE(done);
      EXPECT_TRUE(done->failedWith<Failed>());
      EXPECT_EQ(c.drawings().shapes, d.shapes);
      continue;
    }
    auto run = [&] {
      if (step.at(0) == "canvas.list") {
        Array entries;
        for (auto &item : next.canvases())
          entries.emplace_back(Object{{"canvas_id", item.id}, {"status", item.open ? "open" : "closed"}});
        return Json(Object{{"canvases", entries}});
      }
      next.edit(str(step.at(0)), step.at(1).as_object());
      next.scene();
      return Json();
    };
    if (step.at(2) == false) {
      EXPECT_ANY_THROW(run());
    } else {
      EXPECT_EQ(run(), step.at(2));
      d = std::move(next);
    }
  }
  EXPECT_EQ(canonical(d.shapes), canonical(example.at("shapes")));
}
INSTANTIATE_TEST_SUITE_P(Compatibility, DrawingCase, testing::ValuesIn(load("drawing")));

struct FakeDevice : InputDevice {
  bool openInput() override { return true; }
  Desktop *desktop{};
  bool interruptMove{};
  bool deferKeyUp{};
  bool pending() const override { return deferKeyUp && keys.size() == 1; }
  std::vector<int> xs;
  std::vector<std::pair<int, int>> keys;
  bool send(int type, int code, int a, int b) override {
    if (type == KEY)
      keys.emplace_back(code, a);
    if (type == MOVE) {
      xs.push_back(a);
      if (std::exchange(interruptMove, false))
        desktop->activity(MOTION, now_ms(), false);
    }
    return true;
  }
};
struct TestDesktop : Desktop {
  bool useDevice{};
  TestDesktop() : Desktop(DesktopState{.w = 800, .h = 600, .video_w = 800, .video_h = 600, .open = true}) {}
  int sent{};
  std::vector<Position> moves;
  bool perform(const InputAction &action, double time) override {
    if (useDevice)
      return Desktop::perform(action, time);
    if (auto pointer = std::get_if<PointerAction>(&action))
      if (auto to = pointer->destination())
        moves.push_back(*to);
    ++sent;
    return true;
  }
};
struct TestOverlay : Overlay {
  ui::ReviewResponse decision = ui::ReviewOutcome::Continued;
  bool deferReview{};
  unsigned cancellations{};
  void cancel() override {
    ++cancellations;
    if (review) {
      review->set_value(ui::cancelledReview);
      review.reset();
    }
  }
  std::future<ui::ReviewResponse> confirm(int, int, int, string) override {
    if (deferReview)
      return review.emplace().get_future();
    std::promise<ui::ReviewResponse> p;
    p.set_value(decision);
    return p.get_future();
  }
  void pointer(int, int, bool) override {}
  std::vector<Object> scenes;
  std::deque<std::promise<bool>> renders;
  std::future<bool> render(Object scene) override {
    scenes.push_back(std::move(scene));
    return renders.emplace_back().get_future();
  }
  void finish(bool accepted = true) {
    ASSERT_FALSE(renders.empty());
    renders.front().set_value(accepted);
    renders.pop_front();
  }
};
struct Session : testing::Test {
  Database db{":memory:"};
  History h{db, "local"};
  FakeDevice input;
  TestDesktop desktop;
  TestOverlay ui;
  CommandExecutor ctl{desktop, ui};
  std::vector<Object> responses;
  std::function<void(Packet)> send = [this](Packet p) {
    responses.push_back(js::parse(p.data).as_object());
  };
  Protocol p{db,
             h,
             ctl,
             send,
             [this](Replies replies) {
               for (auto &&p : replies)
                 send(std::move(p));
             },
             "local"};
  void SetUp() override {
    p.receive({{"type", "session.created"},
               {"session",
                Object{{"id", "local"}, {"history", h.restore.at("history")}, {"state_revision", 0}}}});
    p.started();
  }
  void useInputDevice() {
    input.desktop = &desktop;
    DesktopTest::connect(desktop, input);
    desktop.useDevice = true;
  }
  int seq{};
  void batch(Array updates) {
    p.receive({{"type", "computer.commands"}, {"batch_seq", seq + 1}, {"updates", updates}});
    ++seq;
  }
  Object ready(string id, string t, Object fields = {}) {
    fields["type"] = "computer." + t;
    return {{"op", "ready"}, {"command_id", id}, {"command", fields}};
  }
  void accept(string id, bool user = true) {
    Object m{{"type", "input.accepted"}, {"delivery", "inference_transport"}, {"client_event_id", id}};
    if (user)
      m["submission_id"] = id;
    p.receive(m);
  }
  void dispatch() { p.dispatch(); }
  void stamp() { ctl.frames.sent(ctl.frames.generation, ntp_ms(), now_ms()); }
  Json last() { return responses.back().at("results").at(0); }
};
struct Tasks : Session, testing::WithParamInterface<Json> {};
TEST_P(Tasks, Replay) {
  auto &example = GetParam();
  SCOPED_TRACE(field(example, "name"));
  std::map<string, string> submissions;
  auto title = [&]() -> Json { return p.taskTitle(); };
  for (auto &step : example.at("steps").as_array()) {
    SCOPED_TRACE(js::serialize(step));
    string op = str(step.at(0));
    if (op == "submit") {
      ASSERT_TRUE(p.submit(str(step.at(1))));
      submissions[str(step.at(1))] = field(responses.back(), "submission_id");
    } else if (op == "accept")
      accept(submissions.at(str(step.at(1))));
    else if (op == "edit") {
      auto u = edit(h.revision());
      auto tasks = step.at(1).as_array();
      for (auto &row : tasks) {
        auto &o = row.as_object();
        o["created"] = 1;
        o["hidden"] = false;
        if (submissions.contains(field(o, "submission_id")))
          o["submission_id"] = submissions.at(field(o, "submission_id"));
      }
      u["upsert_tasks"] = tasks;
      u["delete_task_ids"] = step.at(2);
      if (step.at(3) == true)
        u["upsert_items"] = Array{item()};
      p.receive({{"type", "memory.update"}, {"update", u}});
      ASSERT_EQ(get(responses.back(), "outcome"), "committed");
    } else if (op == "batch") {
      Array updates;
      for (size_t i = 1; i < step.as_array().size(); ++i) {
        auto &c = step.at(i);
        updates.emplace_back(ready(uuid(), str(c.at(0)), {{"task_id", c.at(1)}}));
      }
      batch(updates);
    } else if (op == "dispatch") {
      dispatch();
      EXPECT_EQ(last().at("status"), step.at(1));
    } else if (op == "title")
      EXPECT_EQ(title(), step.at(1));
    else
      FAIL() << "Unknown replay step";
  }
  EXPECT_EQ(title(), example.at("title"));
  auto rows = db.query("SELECT request,state FROM tasks ORDER BY id DESC");
  Array actual;
  for (auto &r : rows)
    actual.emplace_back(Array{r.at("request"), r.at("state")});
  EXPECT_EQ(actual, example.at("tasks"));
}
INSTANTIATE_TEST_SUITE_P(Compatibility, Tasks, testing::ValuesIn(load("tasks")));
} // namespace
namespace {
struct Memory : testing::Test {
  Database db{":memory:"};
  int64_t now = time(nullptr);
  History h{db, "account", false, 0, [&] { return now; }};
  void SetUp() override { h.confirm(); }
  void reject(Object u) {
    EXPECT_EQ(apply(h, u).at("outcome"), "rejected");
    auto buffer = js::serialize(u);
    for (int n = 0; n < 2; n++) {
      auto bytes = n ? buffer.substr(12) : buffer.substr(0, 12);
      g_autofree auto data = g_base64_encode((const guchar *)bytes.data(), bytes.size());
      auto reply = handle(
          h, {{"type", "memory.update"},
              {"chunk",
               Object{{"update_id", u.at("update_id")}, {"data", data}, {"index", n}, {"count", 2}}}});
      if (n == 0)
        EXPECT_TRUE(reply.empty());
      else
        EXPECT_EQ(get(reply, "outcome"), "rejected");
    }
    EXPECT_EQ(h.revision(), 0);
    EXPECT_FALSE(h.incomplete());
    EXPECT_EQ(db.first("SELECT revision FROM sync_state").at("revision"), 0);
  }
};
TEST_F(Memory, MutationShape) {
  for (auto k : {"upsert_tasks", "delete_task_ids", "upsert_files", "delete_file_ids", "next_task_id"}) {
    auto u = edit();
    u.erase(k);
    reject(u);
    u[k] = nullptr;
    reject(u);
  }
  for (auto k : {"upsert_items", "delete_item_ids", "origin_event_id"}) {
    auto u = edit();
    u[k] = false;
    reject(u);
  }
  auto u = edit();
  u["upsert_items"] = nullptr;
  u["delete_item_ids"] = nullptr;
  EXPECT_EQ(apply(h, u).at("revision"), 1);
}
TEST_F(Memory, Tasks) {
  auto invalid = [&](Object r) {
    auto u = edit();
    u["upsert_tasks"] = Array{r};
    reject(u);
  };
  auto valid = task();
  for (auto &entry : valid) {
    auto r = valid;
    r.erase(entry.key());
    invalid(r);
  }
  Object bad{{"id", 1.5},
             {"title", nullptr},
             {"source", "spoken"},
             {"state", "dismissed"},
             {"created", false},
             {"request", 2},
             {"hidden", 0},
             {"changed", "1"},
             {"activated", false},
             {"deactivated", false},
             {"last_accessed", false},
             {"reason", Object{}},
             {"submission_id", 0},
             {"origin_item_id", Array{}}};
  for (auto &entry : bad) {
    auto r = valid;
    r[entry.key()] = entry.value();
    invalid(r);
  }
  auto u = edit();
  u["next_task_id"] = 1;
  u["upsert_tasks"] = Array{valid};
  EXPECT_EQ(apply(h, u).at("reason"), "revision_conflict");
}
TEST_F(Memory, FilesAndCitations) {
  Object bad{{"id", ""},
             {"revision", 0},
             {"ciphertext", false},
             {"referenced_task_ids", nullptr},
             {"referenced_item_ids", "invalid"},
             {"owner_task_id", "1"}};
  for (auto &entry : bad) {
    auto u = attachment();
    u.at("upsert_files").at(0).as_object()[entry.key()] = entry.value();
    reject(u);
  }
  auto u = attachment();
  u["upsert_files"] = Array{};
  reject(u);
  u = edit();
  u["upsert_files"] = Array{fileRow()};
  reject(u);
  u["upsert_items"] = Array{item()};
  u.at("upsert_files").at(0).as_object()["owner_task_id"] = 1;
  reject(u);
  u["upsert_tasks"] = Array{task()};
  EXPECT_EQ(apply(h, u).at("outcome"), "committed");
  auto del = edit(1);
  del["delete_task_ids"] = Array{1};
  apply(h, del);
  EXPECT_TRUE(h.snapshot.at("files").as_array().empty());
}
TEST_F(Memory, Identities) {
  for (auto id :
       {"v", "session0/window0/item000001", "session1/window0/item000000", "session1/window01/item000123",
        "session9223372036854775808/window0/item000001", "session1/window9223372036854775808/item000001"}) {
    auto u = edit();
    u["upsert_items"] = Array{item(id)};
    reject(u);
  }
  for (auto ids : {Array{1, 1}, Array{0}, Array{1.5}, Array{"1"}}) {
    auto u = edit(), r = item();
    r["task_ids"] = ids;
    u["upsert_items"] = Array{r};
    reject(u);
  }
  auto u = edit();
  u["upsert_items"] = Array{item("session9223372036854775807/window9223372036854775807/item000001")};
  EXPECT_EQ(apply(h, u).at("outcome"), "committed");
}
TEST_F(Memory, RecordRevisions) {
  auto u = edit();
  u["upsert_items"] = Array{item()};
  apply(h, u);
  auto v = edit(1);
  auto r = item();
  v["upsert_items"] = Array{r};
  EXPECT_EQ(apply(h, v).at("reason"), "revision_conflict");
  r["revision"] = 2;
  r["created"] = 3;
  v["upsert_items"] = Array{r};
  EXPECT_EQ(apply(h, v).at("reason"), "revision_conflict");
  r["created"] = 1;
  v["upsert_items"] = Array{r};
  EXPECT_EQ(apply(h, v).at("outcome"), "committed");
}
TEST_F(Memory, ItemBodies) {
  for (auto kind : {"assistant_text", "reasoning", "command", "command_result", "image_header",
                    "system_prompt", "user_text", "observation", "unknown"}) {
    auto u = edit(), r = item();
    r["kind"] = kind;
    u["upsert_files"] = Array{fileRow()};
    r["text"] = "bad";
    u["upsert_items"] = Array{r};
    reject(u);
    if (!one(kind, {"user_text", "observation"})) {
      r.erase("text");
      r.erase("ciphertext");
      u["upsert_items"] = Array{r};
      reject(u);
    }
  }
  for (auto name : {"created", "expires_at", "task_ids"}) {
    auto u = edit(), r = item();
    r.erase(name);
    u["upsert_items"] = Array{r};
    reject(u);
  }
}
TEST_F(Memory, RetryAndStoredDigest) {
  auto u = edit();
  u["meta"] = js::parse(R"({"__proto__":"one","constructor":2,"inner":[{"a":1,"b":2},1.25]})");
  EXPECT_EQ(apply(h, u).at("revision"), 1);
  History r(db, "account");
  r.confirm();
  u["meta"] = js::parse(R"({"constructor":2,"inner":[{"b":2,"a":1},1.25],"__proto__":"one"})");
  EXPECT_EQ(apply(r, u).at("outcome"), "committed");
  u.at("meta").at("__proto__") = "two";
  EXPECT_EQ(apply(r, u).at("reason"), "revision_conflict");
  EXPECT_EQ(canonical(js::parse(R"({"zz":2,"2":1,"10":0,"a":1e-6})")),
            R"({"2":1,"10":0,"a":0.000001,"zz":2})");
}
TEST_F(Memory, ChunkSequence) {
  auto send = [&](int i, string d) {
    return handle(h, {{"type", "memory.update"},
                      {"chunk", Object{{"index", i}, {"count", 2}, {"update_id", "u"}, {"data", d}}}});
  };
  EXPECT_EQ(send(1, "YWJj").at("outcome"), "rejected");
  for (auto v : {"", "YWJj!", "YQ", "%2A"})
    EXPECT_EQ(send(0, v).at("outcome"), "rejected");
  EXPECT_TRUE(send(0, "YWJj").empty());
  EXPECT_TRUE(h.incomplete());
  EXPECT_EQ(send(0, "YWJj").at("outcome"), "rejected");
  EXPECT_TRUE(send(0, "YWJj").empty());
  EXPECT_ANY_THROW(apply(h, edit()));
  EXPECT_EQ(js::parse(h.expire().data).at("outcome"), "rejected");
  EXPECT_EQ(apply(h, edit()).at("revision"), 1);
}
TEST_F(Memory, IntegralPageAndChunkNumbers) {
  h.pages = {Array{"first"}};
  Object request{{"type", "memory.history.request"}, {"origin_revision", 0.0}, {"page_index", 0.0}};
  EXPECT_EQ(handle(h, request).at("type"), "memory.history.page");
  request["origin_revision"] = 0.5;
  EXPECT_ANY_THROW(handle(h, request));
  for (auto bad : {Json(0.5), Json("0"), Json(false)}) {
    auto transfer = chunk(apply(h, attachment()));
    transfer["index"] = bad;
    EXPECT_EQ(handle(h, transfer).at("outcome"), "rejected");
  }
  auto transfer = chunk(apply(h, attachment()));
  transfer["index"] = 0.0;
  EXPECT_EQ(handle(h, transfer).at("outcome"), "committed");
}
TEST_F(Memory, ReuseUnchangedTasksAcrossCommits) {
  TaskStore store(db);
  auto initial = edit();
  initial["upsert_tasks"] = Array{task()};
  ASSERT_EQ(apply(h, initial).at("revision"), 1);
  ASSERT_TRUE(store.refresh(h));
  auto first = store.snapshot();

  auto update = edit(1);
  update["upsert_items"] = Array{item("session1/window0/item000002")};
  ASSERT_EQ(apply(h, update).at("revision"), 2);
  EXPECT_FALSE(store.refresh(h));
  EXPECT_EQ(store.snapshot().tasks, first.tasks);

  auto withFile = attachment();
  withFile["update_id"] = "file";
  withFile["base_revision"] = 2;
  ASSERT_EQ(handle(h, chunk(apply(h, withFile))).at("revision"), 3);
  EXPECT_FALSE(store.refresh(h));
  EXPECT_EQ(store.snapshot().tasks, first.tasks);

  auto changed = edit(3);
  changed["delete_task_ids"] = Array{1};
  ASSERT_EQ(apply(h, changed).at("revision"), 4);
  EXPECT_TRUE(store.refresh(h));
  EXPECT_NE(store.snapshot().tasks, first.tasks);
  EXPECT_TRUE(store.snapshot().tasks->empty());
  EXPECT_EQ(first.tasks->size(), 1u);
}
TEST_F(Memory, PublishTaskChangesOnlyAfterAttachmentCommit) {
  TaskStore store(db);
  ASSERT_TRUE(store.refresh(h));
  auto update = attachment();
  update["upsert_tasks"] = Array{task()};
  auto transfer = apply(h, update);
  ASSERT_TRUE(h.incomplete());
  EXPECT_FALSE(store.refresh(h));
  EXPECT_TRUE(store.snapshot().tasks->empty());
  ASSERT_EQ(handle(h, chunk(transfer)).at("outcome"), "committed");
  EXPECT_TRUE(store.refresh(h));
  EXPECT_EQ(store.title(), "first");
}
TEST_F(Memory, StreamLosesOwnershipBetweenPages) {
  h.pages = {Array{"first"}, Array{"second"}};
  auto pages = h.handle({{"type", "memory.history.request"},
                         {"origin_revision", 0},
                         {"page_index", 0},
                         {"stream", "gzip-binary-v1"}});
  auto it = pages.begin();
  ASSERT_NE(it, pages.end());
  ASSERT_TRUE((*it).binary);
  History(db, "account").confirm();
  EXPECT_ANY_THROW(++it);
}
TEST_F(Memory, EditPrecedesDelivery) {
  auto replies = h.handle({{"type", "memory.update"}, {"update", edit()}});
  EXPECT_EQ(h.revision(), 1);
  EXPECT_EQ(db.first("SELECT revision FROM sync_state").at("revision"), 1);
  auto it = replies.begin();
  ASSERT_NE(it, replies.end());
  EXPECT_EQ(js::parse((*it).data).at("outcome"), "committed");
}
TEST_F(Memory, ConcurrentWriters) {
  History pending(db, "account", true), next(db, "account");
  next.confirm();
  EXPECT_ANY_THROW(pending.confirm());
  EXPECT_EQ(apply(h, edit()).at("reason"), "revision_conflict");
  auto req = apply(next, attachment());
  History replacement(db, "account");
  replacement.confirm();
  EXPECT_EQ(handle(next, chunk(req)).at("reason"), "revision_conflict");
  EXPECT_EQ(apply(replacement, edit()).at("revision"), 1);
  EXPECT_EQ(History(db, "different").revision(), 0);
}
TEST_F(Memory, IdleRotation) {
  auto open = [&] { return History(db, "account", false, 0, [&] { return now; }); };
  now += 28799;
  EXPECT_EQ(open().id, h.id);
  now++;
  auto rotated = open();
  EXPECT_NE(rotated.id, h.id);
  EXPECT_EQ(rotated.restore.at("history").at("number"), 2);
  db.query("UPDATE sync_state SET last_activity=NULL");
  EXPECT_EQ(open().id, h.id);
}
TEST_F(Memory, PruneAfterConfirmation) {
  auto u = edit();
  auto r = item();
  r["kind"] = "user_text";
  r["text"] = "old";
  r.erase("ciphertext");
  u["upsert_items"] = Array{r};
  apply(h, u);
  History other(db, "account");
  EXPECT_TRUE(other.snapshot.at("items").as_array().empty());
  EXPECT_TRUE(field(db.first("SELECT snapshot FROM sync_state"), "snapshot").contains("old"));
  other.confirm();
  EXPECT_FALSE(field(db.first("SELECT snapshot FROM sync_state"), "snapshot").contains("old"));
  EXPECT_EQ(apply(other, u).at("revision"), 1);
}
TEST_F(Memory, Manifest) {
  for (auto bad : {"", "not-a-digest", "ABC", "1234"}) {
    auto u = attachment();
    u.at("upsert_items").at(0).at("attachments").at(0).at("id") = bad;
    reject(u);
  }
  for (auto k : {"kind", "media_type", "byte_count", "duplicate"}) {
    auto u = attachment();
    auto &obs = u.at("upsert_items").at(0);
    auto &a = obs.at("attachments").as_array();
    if (string(k) == "kind")
      obs.at("kind") = "command";
    else if (string(k) == "duplicate") {
      auto copy = a.front();
      a.push_back(copy);
    } else
      a.front().at(k) = string(k) == "byte_count" ? Json(8388609) : Json("text/plain");
    reject(u);
  }
}
TEST_F(Memory, AttachmentRollback) {
  for (auto data : {"YWJk", "YQ==", "YWJjZA=="}) {
    auto req = apply(h, attachment());
    ASSERT_EQ(req.at("type"), "memory.attachment.request");
    EXPECT_EQ(handle(h, chunk(req, data)).at("outcome"), "rejected");
  }
  auto req = apply(h, attachment());
  auto m = chunk(req);
  m["transfer_id"] = "bad";
  EXPECT_EQ(handle(h, m).at("outcome"), "rejected");
  req = apply(h, attachment());
  m = chunk(req);
  m["type"] = "memory.attachment.unavailable";
  EXPECT_EQ(handle(h, m).at("outcome"), "rejected");
  db.query("CREATE TRIGGER full BEFORE INSERT ON sync_attachments BEGIN SELECT RAISE(ABORT,'full'); END");
  EXPECT_EQ(handle(h, chunk(apply(h, attachment()))).at("outcome"), "rejected");
  EXPECT_EQ(h.revision(), 0);
  EXPECT_EQ(db.first("SELECT revision FROM sync_state").at("revision"), 0);
}
TEST_F(Memory, FrozenArchive) {
  auto req = apply(h, attachment());
  EXPECT_TRUE(h.incomplete());
  EXPECT_EQ(handle(h, chunk(req)).at("revision"), 1);
  EXPECT_EQ(handle(h, requestBlob()).at("type"), "memory.attachment.unavailable");
  History reader(db, "account");
  reader.confirm();
  EXPECT_EQ(handle(reader, requestBlob()).at("data"), "YWJj");
  auto del = edit(1);
  del["delete_file_ids"] = Array{"f"};
  EXPECT_EQ(apply(reader, del).at("revision"), 2);
  EXPECT_TRUE(reader.snapshot.at("items").as_array().empty());
  EXPECT_TRUE(db.query("SELECT bytes FROM sync_attachments").empty());
  EXPECT_EQ(handle(reader, requestBlob()).at("data"), "YWJj");
  History(db, "account").confirm();
  EXPECT_EQ(handle(reader, requestBlob()).at("type"), "memory.attachment.unavailable");
}
TEST_F(Memory, CorruptAttachment) {
  handle(h, chunk(apply(h, attachment())));
  History r(db, "account");
  r.confirm();
  db.query("UPDATE sync_attachments SET bytes=x'616264'");
  EXPECT_EQ(handle(r, requestBlob()).at("type"), "memory.attachment.unavailable");
  db.query("DELETE FROM sync_attachments");
  auto u = attachment();
  u["update_id"] = "replacement";
  u["base_revision"] = 1;
  u["upsert_files"] = Array{};
  u.at("upsert_items").at(0).at("revision") = 2;
  auto req = apply(r, u);
  EXPECT_EQ(handle(r, chunk(req)).at("revision"), 2);
  EXPECT_EQ(handle(r, requestBlob()).at("type"), "memory.attachment.unavailable");
}
TEST_F(Memory, DeferredRestore) {
  auto snapshot = h.snapshot;
  snapshot["revision"] = 10;
  for (int i = 1; i <= 32; i++) {
    auto row = item("session1/window0/item0000" + string(i < 10 ? "0" : "") + std::to_string(i));
    row["created"] = i;
    row["text"] = string(256 * 1024, 'x');
    snapshot.at("items").as_array().emplace_back(row);
  }
  db.query("UPDATE sync_state SET revision=10,snapshot=?", {js::serialize(snapshot)});
  History r(db, "account");
  r.confirm();
  EXPECT_EQ(r.restore.at("history").at("remaining_items"), 5);
  EXPECT_EQ(r.restore.at("history").at("last_item_sequence"), 32);
  Object request{{"type", "memory.history.request"},
                 {"origin_revision", 10},
                 {"page_index", 1},
                 {"stream", "gzip-binary-v1"}};
  EXPECT_ANY_THROW(handle(r, request));
  request["page_index"] = 0;
  int n = 0;
  for (auto &&p : r.handle(request)) {
    EXPECT_TRUE(p.binary);
    ASSERT_GT(p.data.size(), 24u);
    EXPECT_EQ(p.data[7], 10);
    EXPECT_EQ(p.data[15], n++);
    EXPECT_EQ(p.data[23], 1);
    string out(300000, 0);
    z_stream z{};
    ASSERT_EQ(inflateInit2(&z, 31), Z_OK);
    z.next_in = (Bytef *)p.data.data() + 24;
    z.avail_in = p.data.size() - 24;
    z.next_out = (Bytef *)out.data();
    z.avail_out = out.size();
    ASSERT_EQ(inflate(&z, Z_FINISH), Z_STREAM_END);
    out.resize(z.total_out);
    inflateEnd(&z);
    EXPECT_EQ(js::parse(out).at(0).at("created"), 6 - n);
  }
  EXPECT_EQ(n, 5);
  History(db, "account").confirm();
  EXPECT_ANY_THROW(handle(r, request));
}
TEST_F(Memory, DeferredTaskAndFolderOrder) {
  Object snapshot = h.snapshot;
  snapshot["revision"] = 2;
  snapshot["next_task_id"] = 33;
  for (int i = 1; i <= 32; i++) {
    auto t = task();
    t["id"] = i;
    t["request"] = string(235 * 1024, 'x');
    if (i > 1)
      t["state"] = "done";
    snapshot.at("tasks").as_array().emplace_back(t);
  }
  for (auto name : {"x", "y"})
    snapshot.at("files").as_array().emplace_back(
        Object{{"id", name}, {"owner_task_id", 1}, {"ciphertext", string(160 * 1024, 'y')}});
  db.query("UPDATE sync_state SET revision=2,snapshot=?", {js::serialize(snapshot)});
  History r(db, "account");
  EXPECT_EQ(r.restore.at("state_snapshot").at("deferred_tasks").at("visible_count"), 31);
  EXPECT_EQ(r.pages.back().size(), 2u);
  Object error{{"code", "invalid_session"}, {"message", "Unsupported field in session.state_snapshot."}};
  EXPECT_THROW(retry(error, 0, r.restore), Retry);
  EXPECT_NO_THROW(retry(error, 1, r.restore));
  History reduced(db, "account", false, 1);
  EXPECT_EQ(reduced.restore.at("state_checkpoint").at("revision"), 2);
}
} // namespace
namespace {
TEST(Protocol, Handshake) {
  Object history{{"id", "h"},
                 {"resume", true},
                 {"number", 1},
                 {"retention_days", 30},
                 {"remaining_items", 0},
                 {"last_item_sequence", 42}};
  Object s{{"id", "s"}, {"history", history}, {"state_revision", 3}};
  EXPECT_NO_THROW(verify(s, "s", history, 3));
  auto decimal = s;
  decimal["state_revision"] = 3.0;
  EXPECT_NO_THROW(verify(decimal, "s", history, 3));
  for (auto k : {"number", "retention_days", "remaining_items", "last_item_sequence"})
    decimal.at("history").at(k) = number(history.at(k));
  EXPECT_NO_THROW(verify(decimal, "s", history, 3));
  for (auto bad : {Json(0.5), Json("0"), Json(false)}) {
    decimal.at("history").at("remaining_items") = bad;
    EXPECT_ANY_THROW(verify(decimal, "s", history, 3));
  }
  decimal = s;
  decimal.at("history").at("resume") = 1;
  EXPECT_ANY_THROW(verify(decimal, "s", history, 3));
  EXPECT_ANY_THROW(verify(s, "s", history, 4));
  EXPECT_ANY_THROW(verify(s, "t", history, 3));
  EXPECT_ANY_THROW(verify(s, "s", nullptr, 3));
  for (auto &e : history) {
    auto bad = s;
    bad.at("history").as_object().erase(e.key());
    EXPECT_ANY_THROW(verify(bad, "s", history, 3));
  }
  Object error{{"code", "invalid_session"}, {"message", "Unsupported field in session.history."}};
  EXPECT_THROW(retry(error, 1, s), Retry);
  EXPECT_NO_THROW(retry(error, 2, s));
  error["code"] = "other";
  EXPECT_NO_THROW(retry(error, 1, s));
  EXPECT_EQ(js::parse(offerBody({}, "sdp")).at("transport").at("dcid"), 0);
  EXPECT_ANY_THROW(offerBody({{"state_snapshot", Object{{"text", string(7 << 20, 'x')}}}}, "x"));
  EXPECT_ANY_THROW(offerBody({{"x", string(8 << 20, 'y')}}, "x"));
  EXPECT_ANY_THROW(offerBody({}, string(10 << 20, 'x')));
  EXPECT_ANY_THROW(encode(Json(string(65536, 'z'))));
}
TEST_F(Session, ConfirmedHistorySurvivesCloseBeforeVideoStarts) {
  bool fresh = true;
  History replacement(db, "local", fresh);
  Protocol next(db, replacement, ctl, send, [](Replies) {}, "next");
  next.onHistoryConfirmed = [&] { fresh = false; };
  Object session{{"id", "next"}, {"history", replacement.restore.at("history")}, {"state_revision", 1}};
  EXPECT_ANY_THROW(next.receive({{"type", "session.created"}, {"session", session}}));
  ASSERT_TRUE(fresh);
  session["state_revision"] = 0;
  next.receive({{"type", "session.created"}, {"session", session}});
  ASSERT_EQ(apply(replacement, edit()).at("outcome"), "committed");
  next.receive({{"type", "session.closed"}});
  History reconnect(db, "local", fresh);
  EXPECT_EQ(reconnect.id, replacement.id);
  EXPECT_EQ(reconnect.revision(), 1);
}
TEST(Desktop, Frames) {
  Frames f;
  EXPECT_FALSE(f.match(ImplicitFrame{}, 0));
  f.sent(0, 100, 9, 105, 10);
  EXPECT_EQ(f.match(ExplicitFrame{50}, 10), 9);
  EXPECT_EQ(f.match(ExplicitFrame{155}, 10), 9);
  EXPECT_FALSE(f.match(ExplicitFrame{49}, 10));
  EXPECT_FALSE(f.match(ExplicitFrame{156}, 10));
  EXPECT_FALSE(f.match(ExplicitFrame{100}, 5011));
  f.invalidate();
  f.sent(0, 120, 11, 125, 12);
  EXPECT_FALSE(f.match(ExplicitFrame{120}, 12));
  f.sent(1, 110, 10, 120, 11);
  EXPECT_FALSE(f.match(ImplicitFrame{}, 12));
  EXPECT_FALSE(f.match(ExplicitFrame{105}, 12));
  EXPECT_EQ(f.match(ExplicitFrame{110}, 12), 10);
  for (int i = 0; i < 65; i++)
    f.sent(1, 200 + i, 20, 200 + i, 30);
  EXPECT_EQ(f.recent.size(), 64u);
}
TEST(Desktop, UserActivity) {
  TestDesktop desktop;
  Overlay ui;
  CommandExecutor c(desktop, ui);
  c.frames.sent(0, 100, 99, 100, now_ms());
  desktop.activity(MOTION, 100, false);
  EXPECT_FALSE(c.allows(CommandKind::Click, ExplicitFrame{100}));
  EXPECT_TRUE(c.allows(CommandKind::Press, ExplicitFrame{100}));
  c.frames.sent(0, 200, 100, 200);
  EXPECT_FALSE(c.allows(CommandKind::Click, ExplicitFrame{200}));
  c.frames.sent(0, 300, 101, 300);
  EXPECT_TRUE(c.allows(CommandKind::Click, ExplicitFrame{300}));
  desktop.activity(KEYBOARD, 101, true);
  EXPECT_FALSE(c.allows(CommandKind::Click, ExplicitFrame{300}));
  EXPECT_TRUE(c.allows(CommandKind::Move, ExplicitFrame{300}));
  desktop.activity(CLICK, 102, true);
  EXPECT_FALSE(c.allows(CommandKind::Move, ExplicitFrame{300}));
}
TEST(Desktop, Selection) {
  auto all = choices;
  EXPECT_EQ(select_backends(all, {}).at("input"), "multi-seat");
  all["input"] = {"libei", "notify", "xtest", "uinput"};
  EXPECT_EQ(select_backends(all, {}).at("activity"), "evdev");
  EXPECT_EQ(select_backends(all, {}).at("input"), "libei");
  EXPECT_EQ(select_backends(all, {{"activity", "cursor"}}).at("capture"), "pipewire");
  EXPECT_ANY_THROW(select_backends(all, {{"input", "multi-seat"}}));
  EXPECT_ANY_THROW(select_backends(all, {{"input", "notify"}, {"capture", "x11"}}));
  EXPECT_ANY_THROW(select_backends(all, {{"input", "xtest"}, {"capture", "wlr-screencopy"}}));
  all["capture"] = {"drm", "wlr-screencopy"};
  EXPECT_EQ(select_backends(all, {}).at("capture"), "wlr-screencopy");
}
TEST(Desktop, ConfirmLabels) {
  EXPECT_EQ(confirmation("\t　実行　"), "実行");
  EXPECT_EQ(confirmation("Review ‘42’"), "continue");
  EXPECT_EQ(confirmation("​Confirm​"), "Confirm");
  EXPECT_ANY_THROW(confirmation("new\nline"));
  string label;
  for (int i = 0; i < 32; i++)
    label += "𐐀";
  EXPECT_EQ(confirmation(label), label);
  EXPECT_ANY_THROW(confirmation(label + "a"));
}
TEST_F(Session, Receipts) {
  ASSERT_TRUE(p.submit("one"));
  auto id = field(responses.back(), "event_id");
  stamp();
  EXPECT_TRUE(p.waiting());
  EXPECT_ANY_THROW(accept(id, false));
  EXPECT_TRUE(p.waiting());
  accept(id);
  EXPECT_FALSE(ctl.frames.match(ImplicitFrame{}));
  EXPECT_FALSE(p.waiting());
  stamp();
  accept(id);
  EXPECT_FALSE(ctl.frames.match(ImplicitFrame{}));
  EXPECT_EQ(ctl.frames.recent.size(), 1u);
  batch({ready("a", "canvas.list")});
  dispatch();
  auto reply = field(responses.back(), "event_id");
  EXPECT_FALSE(p.waiting());
  accept(reply, false);
  EXPECT_ANY_THROW(accept(reply, false));
  EXPECT_ANY_THROW(accept("other"));
  EXPECT_FALSE(p.submit(""));
  EXPECT_FALSE(p.submit(string(8193, 'a')));
}
TEST_F(Session, ErrorsAcrossTurns) {
  ASSERT_TRUE(p.submit("one"));
  auto first = field(responses.back(), "event_id");
  ASSERT_TRUE(p.submit("two"));
  auto second = field(responses.back(), "event_id");
  p.receive({{"type", "error"}, {"error", Object{{"client_event_id", first}}}});
  EXPECT_FALSE(p.finished());
  EXPECT_TRUE(p.waiting());
  EXPECT_EQ(db.first("SELECT state FROM tasks WHERE request='one'").at("state"), "dismissed");
  accept(second);
  EXPECT_FALSE(p.waiting());
  p.receive({{"type", "error"}, {"error", Object{{"message", "server error"}}}});
  EXPECT_TRUE(p.finished());
}
TEST_F(Session, OverlappingSafety) {
  auto start = [&](string id) { p.receive({{"type", "computer.safety.started"}, {"check_id", id}}); };
  auto finish = [&](string id, string result) {
    p.receive({{"type", "computer.safety.finished"}, {"check_id", id}, {"outcome", result}});
  };
  start("a");
  start("b");
  EXPECT_ANY_THROW(start("a"));
  EXPECT_ANY_THROW(finish("c", "allowed"));
  batch({ready("x", "confirm"), ready("y", "click")});
  dispatch();
  EXPECT_TRUE(responses.empty());
  finish("a", "blocked");
  dispatch();
  EXPECT_EQ(last().at("code"), "safety_blocked");
  dispatch();
  EXPECT_EQ(last().at("code"), "safety_blocked");
  batch({ready("list", "canvas.list")});
  auto n = responses.size();
  dispatch();
  EXPECT_EQ(responses.size(), n);
  finish("b", "allowed");
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, BatchValidation) {
  EXPECT_ANY_THROW(p.receive({{"type", "computer.commands"}, {"batch_seq", 2}, {"updates", Array{}}}));
  EXPECT_ANY_THROW(
      batch({Object{{"op", "ready"}, {"command_id", "a"}, {"command", Object{{"type", "click"}}}}}));
  batch({ready("a", "release"), ready("a", "release")});
  dispatch();
  dispatch();
  EXPECT_EQ(responses.size(), 1u);
  EXPECT_ANY_THROW(p.receive({{"type", "computer.commands"}, {"batch_seq", 1}, {"updates", Array{}}}));
  EXPECT_ANY_THROW(p.receive({{"type", "session.created"}}));
}
TEST_F(Session, IncompleteEdit) {
  p.receive({{"type", "memory.update"}, {"update", attachment()}});
  EXPECT_TRUE(h.incomplete());
  EXPECT_ANY_THROW(batch({ready("a", "release")}));
  auto r = js::parse(h.expire().data);
  EXPECT_EQ(r.at("reason"), "storage_failure");
  EXPECT_FALSE(h.incomplete());
}
TEST_F(Session, CancelledSleep) {
  batch({ready("a", "sleep", {{"ms", 60000}}), ready("b", "stop"), ready("c", "release")});
  dispatch();
  EXPECT_TRUE(responses.empty());
  batch({Object{{"op", "cancelled"}, {"command_id", "a"}}});
  dispatch();
  EXPECT_EQ(last().at("status"), "interrupted");
  dispatch();
  EXPECT_EQ(last().at("status"), "skipped");
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, ReviewOrder) {
  batch({Object{{"op", "begin"}, {"command_id", "review"}, {"command_type", "computer.confirm"}}});
  batch({ready("before", "stop"), ready("review", "confirm")});
  batch({ready("after", "click")});
  batch({ready("cancel", "confirm.cancel")});
  stamp();
  dispatch(); // begin
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
  dispatch();
  EXPECT_EQ(last().at("code"), "review_cancelled");
  dispatch();
  EXPECT_EQ(last().at("code"), "review_cancelled");
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, ReviewReceiptBlocksDependentWork) {
  batch({ready("r", "confirm"), ready("next", "click")});
  dispatch();
  EXPECT_TRUE(p.waiting());
  auto reply = field(responses.back(), "event_id");
  EXPECT_EQ(last().at("code"), "stale_context");
  accept(reply, false);
  EXPECT_FALSE(p.waiting());
  dispatch();
  EXPECT_EQ(last().at("status"), "skipped");
}
TEST_F(Session, SafetyDuringPreview) {
  for (string op : {"begin", "delta"}) {
    auto id = uuid();
    batch({Object{{"op", op},
                  {"command_id", id},
                  {"command_type", "computer.click"},
                  {"input_video_capture_ntp_ms", 42}}});
    dispatch();
    p.receive({{"type", "computer.safety.started"}, {"check_id", "one"}});
    p.receive({{"type", "computer.safety.finished"}, {"check_id", "one"}, {"outcome", "rejected"}});
    batch({ready(id, "click"), ready(uuid(), "canvas.list")});

    dispatch();
    EXPECT_EQ(last().at("code"), "safety_blocked");
    dispatch();
    EXPECT_EQ(last().at("code"), "safety_blocked");
  }
}
TEST_F(Session, PhysicalMovementDuringDrag) {
  stamp();
  batch({ready("motion", "move", {{"to", Array{10, 20}}})});
  p.activity({"pointer", now_ms(), false, {}, true});
  dispatch();
  EXPECT_EQ(last().at("code"), "stale_context");
}
TEST_F(Session, QueuedReceipt) {
  ASSERT_TRUE(p.submit("one"));
  auto id = field(responses.back(), "event_id");
  stamp();
  batch({ready("one", "stop")});
  accept(id);
  stamp();
  dispatch();
  EXPECT_EQ(last().at("code"), "stale_context");
}
TEST_F(Session, WaitAndSleep) {
  batch({ready("a", "wait", {{"timestamp", now_ms() / 1000}}), ready("b", "sleep", {{"ms", 1}}),
         ready("c", "wait", {{"timestamp", now_ms() / 1000 + 61}})});
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
  p.dispatch(monotonicNow() + 2ms);
  EXPECT_EQ(last().at("status"), "succeeded");
  dispatch();
  EXPECT_EQ(last().at("status"), "failed");
}
TEST_F(Session, Hangup) {
  stamp();
  batch({ready("a", "hangup"), ready("b", "stop")});
  dispatch();
  EXPECT_TRUE(p.closing());
  dispatch();
  EXPECT_FALSE(p.finished());
}
TEST(Desktop, ShapeAndGuideLimits) {
  Drawings d{800, 600};
  d.shapes.resize(1024);
  EXPECT_NO_THROW(d.scene());
  d.polygon.emplace_back(xy(0, 0));
  EXPECT_ANY_THROW(d.scene());
  d.shapes.clear();
  d.shapes.emplace_back(string(1 << 20, 'a'));
  EXPECT_ANY_THROW(d.scene());
}
} // namespace

TEST_F(Memory, NumericCreationTime) {
  auto row = item(), first = edit();
  row["created"] = 1765980000;
  first["upsert_items"] = Array{row};
  ASSERT_EQ(apply(h, first).at("outcome"), "committed");
  row["revision"] = 2;
  row["created"] = 1765980000.0;
  auto next = edit(1);
  next["upsert_items"] = Array{row};
  EXPECT_EQ(apply(h, next).at("outcome"), "committed");
}

TEST_F(Memory, PreciseRetryAcrossChunksAndRestore) {
  auto row = task(), u = edit();
  row["created"] = parseJson("1781937780.0000021");
  u["upsert_tasks"] = Array{row};
  ASSERT_EQ(apply(h, u).at("outcome"), "committed");
  History restored(db, "account");
  ASSERT_EQ(restored.snapshot.at("tasks").at(0).at("created"), row.at("created"));
  restored.confirm();
  auto changed = u;
  changed.at("upsert_tasks").at(0).at("created") = parseJson("1781937780.000002");
  ASSERT_EQ(apply(restored, changed).at("reason"), "revision_conflict");
  for (auto &value : {u, changed}) {
    auto bytes = js::serialize(value);
    Object result;
    for (int i = 0; i < 2; ++i) {
      auto part = i ? bytes.substr(15) : bytes.substr(0, 15);
      g_autofree auto data = g_base64_encode((const guchar *)part.data(), part.size());
      result =
          handle(restored,
                 {{"type", "memory.update"},
                  {"chunk",
                   Object{{"index", i}, {"count", 2}, {"update_id", u.at("update_id")}, {"data", data}}}});
    }
    if (value == u)
      EXPECT_EQ(result.at("outcome"), "committed");
    else
      EXPECT_EQ(result.at("reason"), "revision_conflict");
  }
}

TEST_F(Session, PromptByteLimit) {
  EXPECT_FALSE(p.submit(string(8191, 'a') + "あ"));
  EXPECT_FALSE(p.submit(string(8193, 'a')));
  EXPECT_FALSE(p.submit(string(1, '\xff')));
  EXPECT_TRUE(p.ready());
  EXPECT_TRUE(responses.empty());
  EXPECT_TRUE(p.submit(string(8189, 'a') + "あ"));
  EXPECT_EQ(responses.size(), 1u);
}
TEST_F(Session, NumericTaskId) {
  ASSERT_TRUE(p.submit("test"));
  auto sub = field(responses.back(), "submission_id");
  accept(sub);
  auto row = task(), u = edit();
  row["submission_id"] = sub;
  row["state"] = "queued";
  u["upsert_tasks"] = Array{row};
  p.receive({{"type", "memory.update"}, {"update", u}});
  batch({ready("a", "task.activate", {{"task_id", 1.0}}), ready("b", "task.finish", {{"task_id", 1.0}})});
  dispatch();
  EXPECT_EQ(p.taskTitle(), "first");
  dispatch();
  EXPECT_TRUE(p.taskTitle().is_null());
  EXPECT_TRUE(p.finished());
  EXPECT_EQ(db.first("SELECT state FROM tasks WHERE request='test'").at("state"), "done");
}

struct PreviewSession : Session {
  void SetUp() override {
    Session::SetUp();
    stamp();
    batch({Object{{"op", "begin"},
                  {"command_id", "preview"},
                  {"command_type", "computer.label"},
                  {"preview", Object{{"at", Array{5, 10}}, {"text", "draft"}}}}});
    dispatch();
    ASSERT_EQ(ui.scenes.size(), 1u);
    ui.finish();
  }
  void startDiscard() {
    batch({ready("preview", "label", {{"at", Array{5, 10}}, {"text", "final"}})});
    dispatch();
    ASSERT_EQ(ui.scenes.size(), 2u);
    p.receive({{"type", "computer.safety.started"}, {"check_id", "late"}});
    ui.finish();
    dispatch();
    EXPECT_TRUE(responses.empty());
    EXPECT_EQ(ui.scenes.size(), 2u);
  }
};
TEST_F(PreviewSession, SafetyDuringDiscardAllows) {
  startDiscard();
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "late"}, {"outcome", "allowed"}});
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 3u);
  ui.finish();
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
  dispatch();
  EXPECT_EQ(responses.size(), 1u);
}
TEST_F(PreviewSession, SafetyDuringDiscardDenies) {
  startDiscard();
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "late"}, {"outcome", "blocked"}});
  dispatch();
  EXPECT_EQ(last().at("code"), "safety_blocked");
  EXPECT_EQ(ui.scenes.size(), 2u);
}
TEST_F(PreviewSession, CloseDuringDiscard) {
  startDiscard();
  p.receive({{"type", "session.closed"}});
  dispatch();
  EXPECT_TRUE(responses.empty());
  EXPECT_EQ(ui.scenes.size(), 2u);
}
TEST_F(PreviewSession, FailedClearRestoresDraft) {
  batch({ready("other", "annotations.clear")});
  dispatch();
  ui.finish(false);
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 3u);
  EXPECT_EQ(ui.scenes.front(), ui.scenes.back());
  ui.finish();
  dispatch();
  EXPECT_EQ(last().at("status"), "failed");
}
TEST_F(PreviewSession, InterruptedClearRestoresDraft) {
  batch({ready("other", "annotations.clear")});
  dispatch();
  batch({Object{{"op", "cancelled"}, {"command_id", "other"}}});
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 3u);
  EXPECT_EQ(ui.scenes.front(), ui.scenes.back());
  ui.finish();
  ui.finish();
  dispatch();
  EXPECT_EQ(last().at("status"), "interrupted");
}

TEST_F(Session, StartsAndReportsOnlyOnce) {
  SafetyGate gate;
  Command command({"one"}, {1}, ctl, gate);
  auto now = monotonicNow();
  DispatchContext context{false, {}, now};
  EXPECT_FALSE(command.step(context));
  Object fields{{"type", "computer.sleep"}, {"ms", 10}};
  command.ready(fields, 1, now, false);
  EXPECT_ANY_THROW(command.ready(fields, 2, now, false));
  EXPECT_FALSE(command.step(context));
  context.now += 10ms;
  auto complete = stepForResult(command, context);
  ASSERT_TRUE(complete);
  EXPECT_TRUE(complete->result.has_value());
  EXPECT_TRUE(command.finished());
  EXPECT_FALSE(command.withdraw());
  EXPECT_FALSE(command.step(context));
}
TEST_F(Session, CancellationWhilePreparingPreventsStart) {
  SafetyGate gate;
  Command command({"one"}, {2}, ctl, gate);
  auto now = monotonicNow();
  stamp();
  command.ready({{"type", "computer.type"}, {"text", "abc"}}, 1, now, false);
  DispatchContext ctx{false, {}, now};
  EXPECT_FALSE(command.step(ctx));
  command.interrupt(Interruption::Stale);
  auto result = stepForResult(command, ctx);
  ASSERT_TRUE(result);
  EXPECT_TRUE(result->failedWith<Skipped>());
  EXPECT_EQ(desktop.sent, 0);
}
TEST(Desktop, ActivityAndInputStateArePerSession) {
  Desktop first(DesktopState{.open = true}), second(DesktopState{.open = true});
  first.activity(CLICK, now_ms(), true);
  EXPECT_FALSE(first.permits(KEYBOARD, now_ms() + 1));
  EXPECT_TRUE(second.permits(KEYBOARD, now_ms() + 1));
  EXPECT_FALSE(first.events.empty());
  EXPECT_TRUE(second.events.empty());
}
TEST_F(Session, MalformedTaskTargetFailsOnlyThatCommand) {
  batch({ready("a", "task.finish", {{"task_id", 1.5}})});
  dispatch();
  EXPECT_EQ(last().at("status"), "failed");
  EXPECT_TRUE(p.active());
}
TEST_F(Session, SingleTurnDeadline) {
  EventLoop loop(p);
  batch({ready("a", "sleep", {{"ms", 60000}})});
  auto start = monotonicNow();
  loop.singleTurn(start + 1s);
  EXPECT_TRUE(loop.advance(start));
  EXPECT_TRUE(loop.advance(start + 999ms));
  EXPECT_FALSE(loop.advance(start + 1s));
  EXPECT_TRUE(p.closing());
  EXPECT_TRUE(responses.empty());
}
TEST_F(Session, SingleTurnCompletedDuringSleep) {
  EventLoop loop(p);
  loop.singleTurn(monotonicNow() + 60s);
  batch({ready("a", "sleep", {{"ms", 60000}})});
  EXPECT_TRUE(loop.advance());
  p.receive({{"type", "turn.completed"}});
  EXPECT_FALSE(loop.advance());
  EXPECT_TRUE(responses.empty());
}
TEST_F(Session, SingleTurnSavesHistoryAfterResponseDone) {
  EventLoop loop(p);
  Peer peer(true);
  loop.singleTurn(monotonicNow() + 30s);
  peer.inbox->messages = {encode(message("response.done")),
                          encode(message("memory.update", {{"update", edit()}})),
                          encode(message("session.closed"))};
  peer.inbox->closed = true;
  loop.receive(peer, ui);
  EXPECT_TRUE(p.remoteClosed());
  EXPECT_EQ(History(db, "local").revision(), 1);
}
TEST_F(Session, SingleTurnDrainsAcrossBatchesWithoutDesktopWork) {
  EventLoop loop(p);
  Peer peer(true);
  loop.singleTurn(monotonicNow() + 30s);
  useInputDevice();
  stamp();
  batch({ready("a", "hold", {{"key", "ctrl"}}), ready("b", "type", {{"text", "abc"}})});
  ASSERT_TRUE(loop.advance());
  ASSERT_EQ(ctl.modifiers(), Array{"ctrl"});
  peer.inbox->messages.push_back(encode(message("turn.completed")));
  for (int i = 0; i < 10; ++i)
    peer.inbox->messages.push_back(encode(message("memory.update", {{"update", edit(i)}})));
  loop.receive(peer, ui);
  EXPECT_EQ(ctl.modifiers(), Array{});
  ASSERT_TRUE(loop.active());
  ASSERT_TRUE(p.draining());
  EXPECT_EQ(peer.status().pending, 3u);
  EXPECT_FALSE(loop.beforeAction(peer, ui, [](auto &) { FAIL(); }));
  // Later traffic cannot keep the completed turn alive.
  peer.inbox->messages.push_back(encode(message("memory.update", {{"update", edit(10)}})));
  loop.receive(peer, ui);
  EXPECT_FALSE(loop.active());
  EXPECT_EQ(History(db, "local").revision(), 10);
  EXPECT_EQ(input.keys, (std::vector<std::pair<int, int>>{{29, 1}, {29, 0}}));
}
TEST_F(Session, SingleTurnDeadlineStillAppliesWhileDraining) {
  EventLoop loop(p);
  Peer peer(true);
  auto deadline = monotonicNow() + 30s;
  loop.singleTurn(deadline);
  peer.inbox->messages.push_back(encode(message("session.completed")));
  for (int i = 0; i < 8; ++i)
    peer.inbox->messages.push_back(encode(message("annotations.clear")));
  peer.inbox->messages.push_back(encode(message("memory.update", {{"update", edit()}})));
  ASSERT_TRUE(loop.receive(peer, ui));
  ASSERT_TRUE(p.draining());
  EXPECT_FALSE(loop.active(deadline));
  EXPECT_TRUE(p.closing());
  EXPECT_EQ(History(db, "local").revision(), 0);
}
TEST_F(Session, OverlayEventsArrivingDuringHistoryAndLocalWork) {
  EventLoop loop(p);
  Peer peer(true);
  bool muted = false;
  send = [&](Packet) { ui.inbox->lines.emplace_back("ui_mic 0"); };
  peer.inbox->messages.push_back(encode(Object{{"type", "memory.update"}, {"update", edit()}}));
  ASSERT_TRUE(loop.receive(peer, ui));
  ASSERT_TRUE(loop.beforeAction(peer, ui, [&](const ui::Event &e) { muted = !std::get<bool>(e); }));
  EXPECT_TRUE(muted);

  stamp();
  batch({ready("a", "type", {{"text", "abc"}})});
  ASSERT_TRUE(loop.advance());
  ui.inbox->lines.emplace_back("ui_mic 1");
  EXPECT_FALSE(
      loop.beforeAction(peer, ui, [&](const ui::Event &) { ui.inbox->lines.emplace_back("ui_close"); }));
  EXPECT_FALSE(loop.advance());
  EXPECT_EQ(desktop.sent, 0);
}
TEST_F(Session, DrainClosedChannelWithoutDispatch) {
  EventLoop loop(p);
  Peer peer(true);
  stamp();
  batch({ready("a", "type", {{"text", "abc"}})});
  ASSERT_TRUE(loop.advance());
  for (int i = 0; i < 20; ++i)
    peer.inbox->messages.push_back(encode(message("response.done")));
  peer.inbox->messages.push_back(encode(message("session.closed")));
  peer.inbox->closed = true;
  ASSERT_TRUE(loop.receive(peer, ui));
  ASSERT_TRUE(peer.status().pending);
  while (loop.active()) {
    ASSERT_FALSE(loop.beforeAction(peer, ui, [](auto &) {}));
    ASSERT_TRUE(peer.status().pending);
    loop.receive(peer, ui);
  }
  EXPECT_TRUE(p.finished());
  EXPECT_TRUE(p.remoteClosed());
  EXPECT_EQ(desktop.sent, 0);
}
TEST_F(Session, ReplAdvancesBetweenCommandsButStopsBeforeNextStep) {
  struct Client {
    EventLoop loop;
    bool tick() { return loop.advance(); }
    void stop() { loop.stop(); }
  };
  auto client = std::make_unique<Client>(EventLoop(p));
  stamp();
  batch({ready("a", "type", {{"text", string(64, 'a')}})});
  int commands = 0;
  auto command = [&](const string &) { ++commands; };
  EXPECT_FALSE(replTurn(client, "/frame", command));
  EXPECT_FALSE(replTurn(client, "/sync", command));
  ASSERT_EQ(desktop.sent, 1);
  EXPECT_EQ(replTurn(client, "/disconnect", command), StopRequest::Disconnect);
  EXPECT_EQ(desktop.sent, 1);
  EXPECT_EQ(commands, 2);
  EXPECT_FALSE(client);
  EXPECT_TRUE(p.closing());
}
struct StopSession : Session, testing::WithParamInterface<std::tuple<string, bool>> {};
TEST_P(StopSession, ReplStopsActiveWork) {
  EventLoop loop(p);
  auto [line, typing] = GetParam();
  stamp();
  batch({typing ? ready("a", "type", {{"text", "abc"}}) : ready("a", "sleep", {{"ms", 60000}})});
  EXPECT_TRUE(loop.advance());
  EXPECT_TRUE(loop.advance());
  ASSERT_EQ(desktop.sent, typing ? 1 : 0);
  ASSERT_TRUE(stopRequest(line));
  loop.stop();
  EXPECT_FALSE(loop.advance(monotonicNow() + 61s));
  EXPECT_EQ(desktop.sent, typing ? 1 : 0);
  EXPECT_TRUE(responses.empty());
}
INSTANTIATE_TEST_SUITE_P(Commands, StopSession,
                         testing::Combine(testing::Values("/disconnect", "/new", "exit"), testing::Bool()));

std::optional<Frame> finishCapture(CaptureJob &job, const DesktopState &app) {
  auto end = monotonicNow() + 2s;
  while (job.pending()) {
    if (auto frame = job.take(app))
      return frame;
    check(monotonicNow() < end, "Capture did not settle");
    std::this_thread::yield();
  }
  return {};
}
TEST(Desktop, FirstCaptureError) {
  CaptureJob job;
  job.launch([]() -> Frame { throw std::runtime_error("Unsupported format"); });
  EXPECT_THROW(finishCapture(job, {}), BackendError);
}
TEST(Desktop, PausedCaptureFailureDoesNotEndSession) {
  DesktopState app{};
  CaptureJob job;
  job.launch([]() -> Frame { throw BackendError("No valid frame from selected output"); });
  app.paused = true;
  EXPECT_FALSE(finishCapture(job, app));
  app.paused = false;
  app.restored_at = now_ms();
  job.launch([] { return Frame{.at = now_ms()}; });
  EXPECT_TRUE(finishCapture(job, app));
}
TEST(Desktop, CaptureFailureDeliveredAfterResumeIsDiscarded) {
  CaptureJob job;
  auto started = monotonicNow() - 1s;
  job.launch([]() -> Frame { throw BackendError("Interrupted capture"); }, started);
  DesktopState app{.restored_at = now_ms()};
  EXPECT_FALSE(finishCapture(job, app));
  // The first capture started after recovery still reports a real backend error.
  job.launch([]() -> Frame { throw BackendError("Unsupported format"); });
  EXPECT_THROW(finishCapture(job, app), BackendError);
}
TEST(Desktop, CaptureTimeoutDoesNotWaitForBlockedWorker) {
  std::promise<void> entered, unblock, finished;
  auto running = entered.get_future();
  auto done = finished.get_future();
  std::stop_token stop;
  TimePoint shutdown;
  {
    Desktop desktop(DesktopState{.w = 1280, .h = 720});
    stop = DesktopTest::capture(desktop, [started = std::move(entered), gate = unblock.get_future(),
                                          complete = std::move(finished)](Image *) mutable {
      started.set_value();
      gate.wait_for(2s);
      complete.set_value_at_thread_exit();
      return false;
    });
    CaptureJob job;
    auto now = monotonicNow();
    job.launch(desktop.captureTask(), now);
    ASSERT_EQ(running.wait_for(1s), std::future_status::ready);
    EXPECT_FALSE(job.take(desktop.state(), now + 7999ms));
    shutdown = monotonicNow();
    EXPECT_THROW(job.take(desktop.state(), now + 8s), BackendError);
  }
  EXPECT_LT(monotonicNow() - shutdown, 500ms);
  EXPECT_TRUE(stop.stop_requested());
  EXPECT_EQ(done.wait_for(0s), std::future_status::timeout);
  unblock.set_value();
  EXPECT_EQ(done.wait_for(1s), std::future_status::ready);
}
TEST(Media, PlaybackFailureIsLocal) {
  gst_init(nullptr, nullptr);
  AudioPlayer player("missing-skydive-test-sink");
  player.poll({rtc::binary(8)}, 111);
  EXPECT_TRUE(player.unavailable());
  EXPECT_NO_THROW(player.poll({rtc::binary(8)}, 111));
}
TEST(Media, MicrophoneFailureIsLocal) {
  gst_init(nullptr, nullptr);
  Peer peer(true);
  for (auto source : {"missing-skydive-test-source", "filesrc location=/dev/null/skydive-test-missing"}) {
    SCOPED_TRACE(source);
    Microphone mic;
    mic.inputFactory = source;
    auto expectStopped = [&] {
      EXPECT_FALSE(mic.enabled);
      EXPECT_FALSE(mic.mic);
      EXPECT_FALSE(mic.sink);
      EXPECT_EQ(mic.retry, 0);
    };
    EXPECT_NO_THROW(mic.start(""));
    expectStopped();
    mic.enabled = true;
    mic.retry = now_ms() - 1;
    EXPECT_NO_THROW(mic.tick(*peer.audio));
    expectStopped();
  }
}
TEST(Media, MicrophoneRetriesOnlyAfterSendingAudio) {
  gst_init(nullptr, nullptr);
  Peer peer(true);
  Microphone mic;
  auto stall = [&](unsigned packets) {
    mic.enabled = true;
    mic.mic = gst_pipeline_new(nullptr);
    mic.packets = packets;
    mic.last = now_ms() - 5000;
    mic.tick(*peer.audio);
    EXPECT_FALSE(mic.mic);
  };
  stall(1);
  EXPECT_TRUE(mic.enabled);
  EXPECT_GT(mic.retry, 0);
  mic.stop();
  stall(0);
  EXPECT_FALSE(mic.enabled);
  EXPECT_EQ(mic.retry, 0);
}
TEST(Media, BoundedPollPreservesOrder) {
  Peer peer(true);
  for (int n = 0; n < 100; ++n)
    peer.inbox->messages.push_back(std::to_string(n));
  int next = 0;
  while (next < 100) {
    auto batch = peer.poll(false);
    ASSERT_FALSE(batch.empty());
    EXPECT_LT(batch.size(), 100u);
    for (auto &m : batch)
      EXPECT_EQ(m, std::to_string(next++));
  }
  peer.inbox->failed = true;
  EXPECT_ANY_THROW(peer.poll(false));
}

TEST_F(Session, IndependentListWaitsAfterReviewDenial) {
  p.receive({{"type", "computer.safety.started"}, {"check_id", "a"}});
  p.receive({{"type", "computer.safety.started"}, {"check_id", "b"}});
  batch({ready("c", "confirm")});
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "a"}, {"outcome", "blocked"}});
  batch({ready("l", "canvas.list")});
  dispatch();
  dispatch();
  EXPECT_EQ(responses.size(), 1u) << js::serialize(last());
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "b"}, {"outcome", "allowed"}});
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, SubmissionInvalidatesSplitCanvasAfterReviewDenial) {
  p.receive({{"type", "computer.safety.started"}, {"check_id", "check"}});
  batch({ready("review", "confirm")});
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "check"}, {"outcome", "blocked"}});
  batch(
      {Object{{"op", "begin"}, {"command_id", "list"}}, Object{{"op", "begin"}, {"command_id", "clear"}}});
  dispatch();
  ASSERT_EQ(last().at("code"), "safety_blocked");
  ASSERT_TRUE(p.submit("next turn"));
  batch({ready("list", "canvas.list")});
  batch({ready("clear", "annotations.clear")});
  dispatch();
  dispatch();
  dispatch();
  ASSERT_EQ(last().at("command_id"), "list");
  ASSERT_EQ(last().at("status"), "skipped");
  EXPECT_EQ(last().at("code"), "stale_context");
  dispatch();
  ASSERT_TRUE(ui.scenes.empty());
  ASSERT_EQ(last().at("command_id"), "clear");
  EXPECT_EQ(last().at("code"), "stale_context");
}
TEST_F(Session, LongSynchronousTypingKeepsExplicitFrame) {
  EventLoop loop(p);
  ctl.frames.sent(0, 9000, now_ms(), 9000);
  auto type = ready("type", "type", {{"text", string(3000, 'a')}});
  type["input_video_capture_ntp_ms"] = 9000;
  batch({type});
  for (int i = 0; i < 3002 && responses.empty(); ++i) {
    loop.poll();
    ASSERT_TRUE(loop.advance());
  }
  ASSERT_FALSE(responses.empty());
  EXPECT_EQ(desktop.sent, 3000);
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, CheckBeforeFirstKey) {
  stamp();
  batch({ready("a", "type", {{"text", "abc"}})});
  dispatch();
  ASSERT_EQ(desktop.sent, 0);
  p.receive({{"type", "computer.safety.started"}, {"check_id", "a"}});
  dispatch();
  EXPECT_EQ(desktop.sent, 0);
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "a"}, {"outcome", "allowed"}});
  dispatch();
  EXPECT_EQ(desktop.sent, 1);
  dispatch();
  dispatch();
  EXPECT_EQ(desktop.sent, 3);
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, QueuedCancelStopsSameBatch) {
  stamp();
  batch({ready("a", "sleep", {{"ms", 60000}}), ready("b", "type", {{"text", "a"}})});
  batch({Object{{"op", "cancelled"}, {"command_id", "a"}}});
  dispatch();
  dispatch();
  dispatch();
  EXPECT_EQ(desktop.sent, 0);
  EXPECT_EQ(last().at("status"), "skipped");
}
TEST_F(PreviewSession, FailedClearRestoresLastCommittedScene) {
  batch({ready("other", "label", {{"at", Array{20, 30}}, {"text", "committed"}})});
  dispatch();
  ui.finish();
  dispatch();
  ASSERT_EQ(last().at("status"), "succeeded");
  auto before = ui.scenes.back();
  batch({ready("clear", "annotations.clear")});
  dispatch();
  ui.finish(false);
  dispatch();
  EXPECT_EQ(before, ui.scenes.back());
}
TEST(CommandState, LateCancelDoesNotReleaseAnotherCommand) {
  Desktop d(DesktopState{.open = true, .held_keys = {{42, "shift"}}});
  TestOverlay ui;
  CommandExecutor executor(d, ui);
  CommandScheduler scheduler(executor);
  auto now = monotonicNow();
  Object first{
      {"op", "ready"}, {"command_id", "a"}, {"command", Object{{"type", "computer.sleep"}, {"ms", 0}}}};
  scheduler.enqueue({{"batch_seq", 1}, {"updates", Array{first}}}, {1}, false, {}, now);
  ASSERT_TRUE(scheduler.step(false, now));
  Object cancel{{"op", "cancelled"}, {"command_id", "a"}};
  scheduler.enqueue({{"batch_seq", 2}, {"updates", Array{cancel}}}, {1}, false, {}, now);
  EXPECT_FALSE(scheduler.step(false, now));
  EXPECT_EQ(executor.modifiers(), Array{"shift"});
}
TEST_F(Session, SuppressedPreviewDoesNotCancelFreshReady) {
  ASSERT_TRUE(p.submit("test"));
  auto sub = field(responses.back(), "event_id");
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.label"},
                {"input_video_capture_ntp_ms", 42},
                {"preview", Object{{"text", "draft"}, {"at", Array{20, 10}}}}}});
  dispatch();
  accept(sub);
  auto t = ntp_ms();
  ctl.frames.sent(ctl.frames.generation, t, now_ms());
  auto r = ready("x", "label", {{"text", "final"}, {"at", Array{20, 10}}});
  r["input_video_capture_ntp_ms"] = t;
  batch({r});
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 1u);
  ui.finish();
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, DenialBeforeFirstKey) {
  stamp();
  batch({ready("a", "type", {{"text", "a"}})});
  dispatch();
  ASSERT_EQ(desktop.sent, 0);
  p.receive({{"type", "computer.safety.started"}, {"check_id", "a"}});
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "a"}, {"outcome", "blocked"}});
  dispatch();
  EXPECT_EQ(desktop.sent, 0);
  EXPECT_EQ(last().at("status"), "skipped");
}

TEST_F(Session, ReviewAckAllowsFreshReadyAfterStalePreview) {
  batch({ready("review", "confirm", {{"at", Array{10, 20}}, {"ms", 1000}, {"action", "Continue"}})});
  dispatch();
  ASSERT_TRUE(p.waiting());
  auto id = field(responses.back(), "event_id");
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.label"},
                {"input_video_capture_ntp_ms", 100}}});
  dispatch();
  accept(id, false);
  ctl.frames.sent(ctl.frames.generation, 9000, now_ms(), 9000);
  auto r = ready("x", "label", {{"text", "final"}, {"at", Array{20, 10}}});
  r["input_video_capture_ntp_ms"] = 9000;
  batch({r});
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 1u);
  ui.finish();
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, InputAckKeepsQueuedList) {
  ASSERT_TRUE(p.submit("one"));
  auto id = field(responses.back(), "event_id");
  batch({ready("x", "canvas.list")});
  accept(id);
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded") << js::serialize(last());
}
TEST_F(Session, InputAckKeepsRunningClear) {
  ASSERT_TRUE(p.submit("one"));
  auto id = field(responses.back(), "event_id");
  batch({ready("x", "annotations.clear")});
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 1u);
  accept(id);
  ui.finish();
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 1u);
  EXPECT_EQ(last().at("status"), "succeeded") << js::serialize(last());
}
TEST_F(Session, OldReviewFailureDoesNotInterruptNextTurn) {
  ASSERT_TRUE(p.submit("one"));
  accept(field(responses.back(), "event_id"));
  ctl.frames.sent(ctl.frames.generation, 1000, now_ms(), 1000);
  auto confirm = ready("a", "confirm", {{"at", Array{10, 20}}, {"ms", 1000}, {"action", "Continue"}});
  confirm["input_video_capture_ntp_ms"] = 1000;
  batch({confirm});
  ASSERT_TRUE(p.submit("two"));
  auto id = field(responses.back(), "event_id");
  accept(id);
  ctl.frames.sent(ctl.frames.generation, 9000, now_ms(), 9000);
  auto r = ready("b", "type", {{"text", "hi"}});
  r["input_video_capture_ntp_ms"] = 9000;
  batch({r});
  dispatch();
  ASSERT_EQ(last().at("command_id"), "a");
  EXPECT_FALSE(p.waiting());
  accept(field(responses.back(), "event_id"), false);
  dispatch();
  dispatch();
  dispatch();
  EXPECT_EQ(desktop.sent, 2) << js::serialize(last());
}
TEST_F(Session, ReviewAckRejectsStaleReadyDespiteFreshPreview) {
  batch({ready("review", "confirm", {{"at", Array{10, 20}}, {"ms", 1000}, {"action", "Continue"}})});
  dispatch();
  ASSERT_TRUE(p.waiting());
  auto id = field(responses.back(), "event_id");
  ctl.frames.sent(ctl.frames.generation, 9000, now_ms(), 9000);
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.type"},
                {"input_video_capture_ntp_ms", 9000}}});
  dispatch();
  accept(id, false);
  auto r = ready("x", "type", {{"text", "a"}});
  r["input_video_capture_ntp_ms"] = 42;
  batch({r});
  dispatch();
  dispatch();
  EXPECT_EQ(desktop.sent, 0);
  ASSERT_EQ(last().at("status"), "skipped");
  EXPECT_EQ(last().at("code"), "stale_context");
}
TEST(Protocol, WireBudgetMatchesEscapingAndNumericTokens) {
  string escaped = "日本語\\\"/";
  for (char c = 0; c < 32; ++c)
    escaped += c;
  Array values{nil,
               true,
               false,
               escaped,
               INT64_MIN,
               UINT64_MAX,
               0.,
               -0.,
               1.,
               1e-10,
               1e-9,
               1e10,
               1e100,
               1.2345678901234567,
               std::numeric_limits<double>::denorm_min(),
               std::numeric_limits<double>::max(),
               Array{},
               Object{},
               Object{{escaped, escaped}}};
  for (auto &value : values)
    EXPECT_EQ(wireBytes(value), js::serialize(value).size()) << js::serialize(value);
  EXPECT_EQ(wireBytes(values), js::serialize(values).size());
  Object envelope{{"values", values}};
  size_t limit = js::serialize(envelope).size();
  EXPECT_EQ(wireBytes(envelope, limit), limit);
  EXPECT_ANY_THROW(wireBytes(envelope, limit - 1));
}

TEST(Protocol, DrawingByteBudgetIncludesEscapedText) {
  Drawings drawings{800, 600};
  drawings.shapes.emplace_back(Object{{"text", ""}});
  auto available = (1u << 20) - wireBytes(drawings.scene());
  auto &text = drawings.shapes.front().at("text");
  text = string(available / 2, '\n') + string(available % 2, 'a');
  EXPECT_EQ(js::serialize(drawings.scene()).size(), 1u << 20);
  text.as_string().push_back('a');
  EXPECT_ANY_THROW(drawings.scene());
}

TEST_F(Session, RelativeMovementResolvesAfterEarlierQueuedMove) {
  stamp();
  batch({ready("first", "move", {{"to", Array{30, 40}}}),
         ready("second", "move", {{"to", Array{Object{{"relative", 2}}, Object{{"relative", -4}}}}})});
  dispatch();
  dispatch();
  ASSERT_EQ(desktop.moves.size(), 2u);
  EXPECT_EQ(desktop.moves.back().x, 32);
  EXPECT_EQ(desktop.moves.back().y, 36);
}
TEST_F(Session, RollbackKeepsItsOriginalOutcomeUntilRestored) {
  SafetyGate safety;
  Command command({"drawing"}, {1}, ctl, safety);
  auto now = monotonicNow();
  DispatchContext ctx{false, {}, now};
  command.ready({{"type", "computer.annotations.clear"}}, 1, now, false);
  ASSERT_FALSE(command.step(ctx));
  ui.finish(false);
  ASSERT_FALSE(command.step(ctx));
  ASSERT_EQ(ui.scenes.size(), 2u);
  command.interrupt(Interruption::Stale);
  EXPECT_FALSE(command.withdraw());
  EXPECT_FALSE(command.step(ctx));
  ui.finish();
  auto done = stepForResult(command, ctx);
  ASSERT_TRUE(done);
  EXPECT_TRUE(done->failedWith<Failed>());
  EXPECT_EQ(done->failure(), Reason::ExecutionFailed);
  EXPECT_TRUE(command.finished());
  EXPECT_FALSE(command.step(ctx));
}
TEST_F(PreviewSession, LocalClearCommitsWhileSafetyCheckPending) {
  p.receive({{"type", "computer.safety.started"}, {"check_id", "pending"}});
  p.receive({{"type", "annotations.clear"}});
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 2u);
  ui.finish();
  dispatch();
  EXPECT_TRUE(ui.scenes.back().at("shapes").as_array().empty());
  EXPECT_TRUE(responses.empty());
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "pending"}, {"outcome", "allowed"}});
  batch({ready("list", "canvas.list")});
  dispatch();
  EXPECT_EQ(last().at("command_id"), "list");
}

TEST_F(Session, ReviewStartsWaitingBeforePreviewDispatch) {
  ctl.frames.sent(0, 9000, now_ms(), 9000);
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  ASSERT_FALSE(p.waiting());
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.type"},
                {"input_video_capture_ntp_ms", 9000}}});
  dispatch();
  ASSERT_TRUE(p.waiting());
  ASSERT_EQ(last().at("status"), "succeeded");
  dispatch();
  accept(field(responses.back(), "event_id"), false);
  auto t = ready("x", "type", {{"text", "a"}});
  t["input_video_capture_ntp_ms"] = 42;
  batch({t});
  dispatch();
  dispatch();
  EXPECT_EQ(desktop.sent, 0) << js::serialize(last());
}
TEST_F(Session, SuppressionAtDispatchAllowsFreshDrawing) {
  ctl.frames.sent(0, 9000, now_ms(), 9000);
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.label"},
                {"preview", Object{{"text", "draft"}, {"at", Array{20, 10}}}},
                {"input_video_capture_ntp_ms", 42}}});
  dispatch();
  ASSERT_TRUE(p.waiting());
  dispatch();
  accept(field(responses.back(), "event_id"), false);
  auto t = ready("x", "label", {{"text", "final"}, {"at", Array{20, 10}}});
  t["input_video_capture_ntp_ms"] = 9000;
  batch({t});
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 1u);
  ui.finish();
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, MixedBatchSeparatesTurnFailures) {
  ASSERT_TRUE(p.submit("one"));
  accept(field(responses.back(), "event_id"));
  batch({Object{{"op", "begin"}, {"command_id", "r"}, {"command_type", "computer.confirm"}}});
  dispatch();
  ASSERT_TRUE(p.submit("two"));
  accept(field(responses.back(), "event_id"));
  ctl.frames.sent(ctl.frames.generation, 9000, now_ms(), 9000);
  auto t = ready("x", "type", {{"text", "a"}});
  t["input_video_capture_ntp_ms"] = 9000;
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}}), t});
  dispatch();
  ASSERT_FALSE(p.waiting());
  dispatch();
  dispatch();
  EXPECT_EQ(desktop.sent, 1) << js::serialize(last());
}

TEST_F(Session, OldReviewPreservesNewTurnModifiers) {
  useInputDevice();
  ASSERT_TRUE(p.submit("one"));
  accept(field(responses.back(), "event_id"));
  batch({Object{{"op", "begin"}, {"command_id", "r"}, {"command_type", "computer.confirm"}}});
  dispatch();
  ASSERT_TRUE(p.submit("two"));
  accept(field(responses.back(), "event_id"));
  ctl.frames.sent(ctl.frames.generation, 9000, now_ms(), 9000);
  auto t = ready("x", "hold", {{"key", "ctrl"}});
  t["input_video_capture_ntp_ms"] = 9000;
  batch({t});
  dispatch();
  ASSERT_EQ(ctl.modifiers(), Array{"ctrl"});
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  ASSERT_EQ(last().at("status"), "skipped");
  EXPECT_EQ(ctl.modifiers(), Array{"ctrl"}) << js::serialize(responses.back());
  EXPECT_EQ(input.keys.size(), 1u) << testing::PrintToString(input.keys);
}
TEST_F(Session, InterruptedSynchronousDragForgetsCursor) {
  useInputDevice();
  ctl.frames.sent(0, 1000, now_ms(), 1000);
  auto s = ready("s", "move", {{"to", Array{10, 20}}});
  s["input_video_capture_ntp_ms"] = 1000;
  batch({s});
  dispatch();
  ASSERT_EQ(last().at("status"), "succeeded");
  input.interruptMove = true;
  auto drag = ready("d", "drag", {{"from", Array{200, 100}}, {"to", Array{300, 300}}});
  drag["input_video_capture_ntp_ms"] = 1000;
  batch({drag});
  dispatch();
  ASSERT_EQ(last().at("status"), "failed");
  while (!desktop.events.empty()) {
    p.activity(desktop.events.front());
    desktop.events.pop_front();
  }
  ctl.frames.sent(0, 9000, now_ms(), 9000);
  auto t = ready("x", "click");
  t["input_video_capture_ntp_ms"] = 9000;
  batch({t});
  dispatch();
  ASSERT_EQ(last().at("status"), "succeeded");
  EXPECT_EQ(input.xs, (std::vector<int>{10, 200}));
}
TEST_F(Session, RejectedRollbackIsTerminal) {
  SafetyGate gate;
  Command command({"clear"}, {1}, ctl, gate);
  DispatchContext ctx{false, {}, monotonicNow()};
  command.ready({{"type", "computer.annotations.clear"}}, 1, ctx.now, false);
  ASSERT_FALSE(command.step(ctx));
  ui.finish(false);
  ASSERT_FALSE(command.step(ctx));
  ui.finish(false);
  EXPECT_THROW(command.step(ctx), std::runtime_error);
  EXPECT_TRUE(command.finished());
  EXPECT_FALSE(command.step(ctx));
}

TEST_F(PreviewSession, RejectedDiscardClosesSession) {
  batch({ready("preview", "label", {{"at", Array{5, 10}}, {"text", "final"}})});
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 2u);
  ui.finish(false);
  EXPECT_THROW(dispatch(), std::runtime_error);
  EXPECT_TRUE(p.closing());
  EXPECT_NO_THROW(dispatch());
}
TEST_F(Session, TimedOutRollbackIsTerminal) {
  SafetyGate gate;
  Command command({"clear"}, {1}, ctl, gate);
  DispatchContext ctx{false, {}, monotonicNow()};
  command.ready({{"type", "computer.annotations.clear"}}, 1, ctx.now, false);
  ASSERT_FALSE(command.step(ctx));
  ui.finish(false);
  ASSERT_FALSE(command.step(ctx));
  ctx.now += std::chrono::seconds(3);
  EXPECT_THROW(command.step(ctx), std::runtime_error);
  ASSERT_TRUE(command.finished());
  ui.finish();
  EXPECT_FALSE(command.step(ctx));
}
TEST_F(Session, FailureReleasesHeldKeysInOwningTurn) {
  useInputDevice();
  stamp();
  batch({ready("held", "hold", {{"key", "ctrl"}}), ready("invalid", "press", {{"key", "unknown"}})});
  dispatch();
  ASSERT_EQ(ctl.modifiers(), Array{"ctrl"});
  dispatch();
  EXPECT_EQ(last().at("status"), "failed");
  EXPECT_EQ(input.keys, (std::vector<std::pair<int, int>>{{29, 1}, {29, 0}}));
  EXPECT_EQ(ctl.modifiers(), Array{});
}
TEST(Protocol, WireBudgetAtDecimalExponentBoundaries) {
  auto checkSize = [](double n) {
    Json token(n);
    auto expected = js::serialize(token);
    EXPECT_EQ(wireBytes(token), expected.size()) << expected;
  };
  for (int i = -323; i <= 308; ++i) {
    double n = std::pow(10., i);
    for (double v : {std::nextafter(n, 0.), n, std::nextafter(n, INFINITY)}) {
      checkSize(v);
      checkSize(-v);
    }
  }
  checkSize(INFINITY);
  checkSize(-INFINITY);
  checkSize(NAN);
}
TEST_F(Session, DiscardRevokesQueuedInheritedFrame) {
  ctl.frames.sent(0, 1000, now_ms(), 1000);
  ASSERT_TRUE(p.submit("test"));
  accept(field(responses.back(), "event_id"));
  ctl.frames.sent(ctl.frames.generation, 9000, now_ms(), 9000);
  auto review = ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}});
  review["input_video_capture_ntp_ms"] = 9000;
  batch({review});
  dispatch();
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.type"},
                {"input_video_capture_ntp_ms", 9000}},
         ready("x", "type", {{"text", "a"}})});
  dispatch();
  ASSERT_TRUE(p.waiting());
  ASSERT_EQ(last().at("status"), "succeeded");
  dispatch();
  accept(field(responses.back(), "event_id"), false);
  dispatch();
  ASSERT_EQ(last().at("command_id"), "x");
  EXPECT_EQ(last().at("code"), "stale_context");
  EXPECT_EQ(desktop.sent, 0);
}

TEST_F(Session, LocalClearCommitsBeforeInvalidatedPreviewResets) {
  stamp();
  batch({ready("old", "label", {{"at", Array{5, 10}}, {"text", "old"}})});
  dispatch();
  ui.finish();
  dispatch();
  ASSERT_EQ(ui.scenes.back().at("shapes").as_array().size(), 1u);
  batch({Object{{"op", "begin"},
                {"command_id", "preview"},
                {"command_type", "computer.label"},
                {"preview", Object{{"at", Array{5, 10}}, {"text", "draft"}}}}});
  dispatch();
  ui.finish();
  ASSERT_EQ(ui.scenes.back().at("shapes").as_array().size(), 2u);
  p.receive({{"type", "annotations.clear"}});
  dispatch();
  ui.finish();
  EXPECT_EQ(ui.scenes.back().at("shapes").as_array().size(), 0u);
  ASSERT_TRUE(p.submit("one"));
  dispatch();
  if (!ui.renders.empty())
    ui.finish();
  dispatch();
  EXPECT_EQ(ctl.drawings().shapes.size(), 0u);
  EXPECT_EQ(ui.scenes.back().at("shapes").as_array().size(), 0u);
}
TEST_F(Session, SuppressedWithoutReadyTimestamp) {
  stamp();
  batch({ready("review", "confirm", {{"at", Array{10, 20}}, {"ms", 1000}, {"action", "Continue"}})});
  dispatch();
  dispatch();
  ASSERT_TRUE(p.waiting());
  auto id = field(responses.back(), "event_id");
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.click"},
                {"input_video_capture_ntp_ms", 100}}});
  dispatch();
  accept(id, false);
  batch({ready("x", "click")});
  dispatch();
  EXPECT_EQ(desktop.sent, 0);
  ASSERT_EQ(last().at("command_id"), "x");
  EXPECT_EQ(last().at("status"), "skipped");
}
TEST_F(Session, SuppressionRevokesInheritedStampBeforeFirstInvalidation) {
  ctl.frames.sent(0, 9000, now_ms(), 9000);
  auto review = ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}});
  review["input_video_capture_ntp_ms"] = 9000;
  batch({review});
  dispatch();
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.type"},
                {"input_video_capture_ntp_ms", 9000}},
         ready("x", "type", {{"text", "a"}})});
  dispatch();
  ASSERT_TRUE(p.waiting());
  ASSERT_EQ(last().at("status"), "succeeded");
  dispatch();
  accept(field(responses.back(), "event_id"), false);
  dispatch();
  dispatch();
  ASSERT_EQ(last().at("command_id"), "x");
  EXPECT_EQ(last().at("status"), "skipped");
  EXPECT_EQ(desktop.sent, 0);
}

TEST_F(Session, HotkeyRejectsEmptyComponentsBeforeInput) {
  stamp();
  for (auto keys : {"ctrl+a+", "+ctrl+a", "ctrl++a"}) {
    SCOPED_TRACE(keys);
    batch({ready(keys, "hotkey", {{"hotkey", keys}})});
    dispatch();
    EXPECT_EQ(last().at("status"), "failed");
    EXPECT_EQ(desktop.sent, 0);
  }
  batch({ready("valid", "hotkey", {{"hotkey", "ctrl+a"}})});
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
  EXPECT_EQ(desktop.sent, 1);
}

TEST(Drawing, CanvasIdRejectsUnicodeWhitespace) {
  Drawings drawings{800, 600};
  for (auto id : {"a\vb", "a\u0085b", "a\u3000b"}) {
    SCOPED_TRACE(id);
    EXPECT_ANY_THROW(
        drawings.edit("canvas", {{"canvas_id", id}, {"origin", Array{0, 0}}, {"size", Array{10, 10}}}));
  }
}

TEST_F(Session, InvalidMouseButtonFailsBeforeClick) {
  stamp();
  batch({ready("bad", "click", {{"button", "lef"}})});
  dispatch();
  EXPECT_EQ(desktop.sent, 0);
  EXPECT_EQ(last().at("status"), "failed");
}

TEST_F(PreviewSession, InvalidatedRollbackWaitsForCommittedScene) {
  batch({ready("clear", "annotations.clear")});
  dispatch();
  ui.finish(false);
  dispatch();
  ASSERT_EQ(ui.scenes.back(), ui.scenes.front());
  ASSERT_TRUE(p.submit("next"));
  auto n = responses.size();
  ui.finish();
  dispatch();
  ASSERT_EQ(ui.scenes.back(), ctl.drawings().scene());
  EXPECT_EQ(responses.size(), n);
  ui.finish();
  dispatch();
  EXPECT_EQ(last().at("command_id"), "clear");
  EXPECT_EQ(last().at("status"), "failed");
}

TEST_F(Session, CompletedOperationDeterminesOutput) {
  stamp();
  SafetyGate gate;
  DispatchContext ctx{false, {}, monotonicNow()};
  Command list({"list"}, {1}, ctl, gate);
  list.ready({{"type", "computer.canvas.list"}}, 1, ctx.now, false);
  auto canvases = stepForResult(list, ctx);
  ASSERT_TRUE(canvases && canvases->result);
  EXPECT_TRUE(std::holds_alternative<CanvasList>(*canvases->result));
  EXPECT_EQ(kindOf(canvases->info()), CommandKind::ListCanvases);

  Command hangup({"end"}, {1}, ctl, gate);
  hangup.ready({{"type", "computer.hangup"}}, 2, ctx.now, false);
  auto end = stepForResult(hangup, ctx);
  ASSERT_TRUE(end && end->result);
  EXPECT_TRUE(std::holds_alternative<Completed<CommandKind::Hangup>>(*end->result));
  EXPECT_EQ(kindOf(end->info()), CommandKind::Hangup);

  Command task({"task"}, {1}, ctl, gate);
  task.ready({{"type", "computer.task.finish"}, {"task_id", 12.0}}, 3, ctx.now, false);
  auto finished = stepForResult(task, ctx);
  ASSERT_TRUE(finished && finished->result);
  auto target = std::get_if<TaskCommand>(&*finished->result);
  ASSERT_TRUE(target);
  EXPECT_EQ(target->action, TaskCommand::Action::Finish);
  EXPECT_EQ(target->target, TaskId::parse(12));
}
TEST_F(Session, FailedBatchStillRevokesPreviewFrame) {
  ctl.frames.sent(0, 9000, now_ms(), 9000);
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  ASSERT_FALSE(p.waiting());
  batch({ready("skip", "sleep", {{"ms", 0}}), Object{{"op", "begin"},
                                                     {"command_id", "x"},
                                                     {"command_type", "computer.click"},
                                                     {"input_video_capture_ntp_ms", 9000}}});
  dispatch();
  ASSERT_TRUE(p.waiting());
  const auto id = field(responses.back(), "event_id");
  ASSERT_EQ(last().at("status"), "succeeded");
  dispatch();
  ASSERT_EQ(last().at("code"), "stale_context");
  dispatch();
  accept(id, false);
  ASSERT_FALSE(p.waiting());
  batch({ready("x", "click")});
  dispatch();
  ASSERT_EQ(last().at("command_id"), "x");
  EXPECT_EQ(last().at("status"), "skipped") << js::serialize(last());
  EXPECT_EQ(desktop.sent, 0);
}
TEST_F(Session, MalformedReadyLosesInheritedFrame) {
  ctl.frames.sent(0, 9000, now_ms(), 9000);
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.click"},
                {"input_video_capture_ntp_ms", 9000}},
         ready("x", "click", {{"button", "wrong"}})});
  dispatch();
  ASSERT_TRUE(p.waiting());
  dispatch();
  accept(field(responses.back(), "event_id"), false);
  dispatch();
  ASSERT_EQ(last().at("command_id"), "x");
  EXPECT_EQ(last().at("code"), "stale_context") << js::serialize(last());
}
TEST_F(Session, EmptyBeginKeepsVisiblePreviewForRollback) {
  stamp();
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.label"},
                {"preview", Object{{"at", Array{10, 20}}, {"text", "old"}}}}});
  dispatch();
  ui.finish();
  auto visible = ui.scenes.back();
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.label"},
                {"preview", Object{{"at", Array{30, 40}}}}}});
  dispatch();
  ASSERT_EQ(ui.scenes.back(), visible);
  batch({ready("clear", "annotations.clear")});
  dispatch();
  ui.finish(false);
  dispatch();
  EXPECT_EQ(ui.scenes.back(), visible);
}
TEST_F(Session, CancelledPreviewCannotReturnDuringRollback) {
  stamp();
  batch({Object{{"op", "begin"},
                {"command_id", "a"},
                {"command_type", "computer.label"},
                {"preview", Object{{"at", Array{5, 10}}, {"text", "draft"}}}}});
  dispatch();
  ui.finish();
  batch({ready("c", "annotations.clear")});
  dispatch();
  batch({ready("other", "sleep", {{"ms", 60000}})});
  batch({Object{{"op", "cancelled"}, {"command_id", "a"}}});
  ui.finish(false);
  dispatch();
  ui.finish();
  dispatch();
  ASSERT_EQ(last().at("status"), "failed");
  dispatch();
  p.dispatch(monotonicNow() + std::chrono::seconds(30));
  EXPECT_EQ(ui.scenes.back().at("shapes").as_array().size(), 0u);
}

TEST_F(Session, ReviewDeadlineProducesElapsedOutput) {
  stamp();
  ui.decision = ui::ReviewOutcome::Elapsed;
  batch({ready("review", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  dispatch();
  ASSERT_EQ(last().at("status"), "succeeded");
  EXPECT_EQ(last().at("output").at("review"), "elapsed");
}

TEST_F(Session, OverlayCancellationInterruptsReviewAndSkipsDependentInput) {
  stamp();
  ui.decision = ui::cancelledReview;
  batch({ready("review", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  batch({ready("dependent", "click")});
  dispatch();
  dispatch();
  ASSERT_EQ(last().at("status"), "interrupted");
  EXPECT_EQ(last().at("code"), "review_cancelled");
  accept(field(responses.back(), "event_id"), false);
  dispatch();
  ASSERT_EQ(last().at("status"), "skipped");
  EXPECT_EQ(last().at("code"), "review_cancelled");
  EXPECT_EQ(desktop.sent, 0);
}

TEST_F(Session, CanvasLimitFailureIdentifiesTheListCommand) {
  Drawings initial{800, 600};
  for (int id = 0; id < 32; ++id)
    initial.closed.push_back(std::to_string(id));
  initial.panels.emplace_back(Object{{"id", "open"}});
  CommandExecutor executor(desktop, ui, std::move(initial));
  SafetyGate gate;
  Command list({"list"}, {1}, executor, gate);
  auto now = monotonicNow();
  list.ready({{"type", "computer.canvas.list"}}, 1, now, false);
  auto done = stepForResult(list, {false, {}, now});
  ASSERT_TRUE(done);
  EXPECT_TRUE(done->failedWith<CanvasLimitExceeded>());
  EXPECT_TRUE(done->failed());
  EXPECT_EQ(done->failure(), Reason::TooManyCanvases);
  EXPECT_EQ(kindOf(done->info()), CommandKind::ListCanvases);
}

TEST_F(Session, DrawingTransactionDeterminesCommitAndRollbackOperation) {
  DrawingState drawing(ui, Drawings{800, 600});
  auto now = monotonicNow();
  auto draw = drawing.apply(
      DrawingCommand{Object{{"type", "computer.label"}, {"at", Array{10, 20}}, {"text", "keep"}}}, now);
  ui.finish();
  ASSERT_EQ(draw.advance(now), DrawingOperation::Draw);
  auto visible = drawing.committed().scene();
  auto interrupted = drawing.apply(ClearAnnotations{}, now);
  ASSERT_EQ(interrupted.operation(), DrawingOperation::Clear);
  auto rollback = std::move(interrupted).rollback(now);
  EXPECT_EQ(ui.scenes.back(), visible);
  ui.finish(); // The interrupted clear no longer owns the reply.
  ui.finish();
  ASSERT_TRUE(rollback.advance(now));
  EXPECT_EQ(drawing.committed().scene(), visible);
  auto clear = drawing.apply(ClearAnnotations{}, now);
  ui.finish();
  EXPECT_EQ(clear.advance(now), DrawingOperation::Clear);
  EXPECT_TRUE(drawing.committed().shapes.empty());
}

TEST_F(Session, DeniedCancellationLeavesReviewIntact) {
  stamp();
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  p.receive({{"type", "computer.safety.started"}, {"check_id", "check"}});
  batch({ready("c", "confirm.cancel")});
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "check"}, {"outcome", "blocked"}});
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded") << js::serialize(last());
  dispatch();
  EXPECT_EQ(last().at("code"), "safety_blocked") << js::serialize(last());
}
TEST_F(Session, StampedDeltaCannotAuthorizeEarlierBegin) {
  ctl.frames.sent(0, 1000, now_ms(), 1000);
  p.invalidate();
  ctl.frames.sent(ctl.frames.generation, 9000, now_ms(), 9000);
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.label"},
                {"preview", Object{{"at", Array{10, 20}}, {"text", "draft"}}}},
         Object{
             {"op", "delta"}, {"command_id", "x"}, {"input_video_capture_ntp_ms", 9000}, {"append", "!"}}});
  dispatch();
  ASSERT_TRUE(ui.scenes.empty());
  dispatch();
  EXPECT_TRUE(ui.scenes.empty());
  batch({ready("x", "label", {{"at", Array{10, 20}}, {"text", "final"}})});
  dispatch();
  ASSERT_EQ(ui.scenes.size(), 1u);
  ui.finish();
  dispatch();
  EXPECT_EQ(last().at("status"), "succeeded");
}
TEST_F(Session, QueuedUpdatesShareRevocation) {
  ctl.frames.sent(0, 9000, now_ms(), 9000);
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  auto begin = [](string text) {
    return Object{{"op", "begin"},
                  {"command_id", "x"},
                  {"command_type", "computer.label"},
                  {"input_video_capture_ntp_ms", 9000},
                  {"preview", Object{{"at", Array{10, 20}}, {"text", text}}}};
  };
  batch({begin("first"), begin("second")});
  dispatch();
  ASSERT_TRUE(p.waiting());
  auto ack = field(responses.back(), "event_id");
  dispatch();
  ASSERT_TRUE(ui.scenes.empty());
  accept(ack, false);
  dispatch();
  EXPECT_TRUE(ui.scenes.empty());
}
TEST_F(Session, SkippedPreviewCannotBeRestored) {
  stamp();
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.label"},
                {"preview", Object{{"at", Array{10, 20}}, {"text", "draft"}}}}});
  dispatch();
  ui.finish();
  ui.decision = ui::cancelledReview;
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  dispatch();
  ASSERT_EQ(last().at("code"), "review_cancelled");
  accept(field(responses.back(), "event_id"), false);
  dispatch();
  if (!ui.renders.empty())
    ui.finish();
  dispatch();
  EXPECT_EQ(ui.scenes.back(), ctl.drawings().scene()) << js::serialize(ui.scenes.back());
  batch({ready("clear", "annotations.clear")});
  dispatch();
  ui.finish(false);
  dispatch();
  EXPECT_EQ(ui.scenes.back(), ctl.drawings().scene()) << js::serialize(ui.scenes.back());
}
TEST_F(Session, KeyReleaseDoesNotWaitForPreviewRemoval) {
  useInputDevice();
  input.deferKeyUp = true;
  stamp();
  batch({Object{{"op", "begin"},
                {"command_id", "x"},
                {"command_type", "computer.label"},
                {"preview", Object{{"at", Array{10, 20}}, {"text", "draft"}}}}});
  dispatch();
  ui.finish();
  batch({ready("tap", "press", {{"key", "a"}})});
  dispatch();
  ASSERT_EQ(input.keys, (std::vector<std::pair<int, int>>{{30, 1}}));
  batch({Object{{"op", "cancelled"}, {"command_id", "x"}},
         Object{{"op", "cancelled"}, {"command_id", "tap"}}});
  EXPECT_EQ(input.keys, (std::vector<std::pair<int, int>>{{30, 1}, {30, 0}}));
  input.deferKeyUp = false;
  dispatch();
  p.dispatch(monotonicNow() + std::chrono::seconds(2));
  EXPECT_EQ(input.keys, (std::vector<std::pair<int, int>>{{30, 1}, {30, 0}}));
  ui.finish();
  dispatch();
  EXPECT_EQ(input.keys, (std::vector<std::pair<int, int>>{{30, 1}, {30, 0}}));
  EXPECT_EQ(last().at("status"), "interrupted");
}
TEST_F(Session, DroppedRenderingRestoresBeforeNextCommand) {
  stamp();
  SafetyGate gate;
  DispatchContext ctx{false, {}, monotonicNow()};
  {
    Command clear({"early"}, {1}, ctl, gate);
    clear.ready({{"type", "computer.annotations.clear"}}, 1, ctx.now, false);
    ASSERT_FALSE(clear.step(ctx));
  }
  ui.finish();
  EXPECT_FALSE(ctl.advanceOverlay(ctx.now));
  ASSERT_EQ(ui.scenes.size(), 2u);
  EXPECT_EQ(ui.scenes.back(), ctl.drawings().scene());
  ui.finish();
  ASSERT_TRUE(ctl.advanceOverlay(ctx.now));
  Command next({"later"}, {1}, ctl, gate);
  next.ready({{"type", "computer.annotations.clear"}}, 2, ctx.now, false);
  auto completion = next.step(ctx);
  EXPECT_FALSE(completion);
  ASSERT_EQ(ui.scenes.size(), 3u);
  ui.finish();
  auto done = stepForResult(next, ctx);
  ASSERT_TRUE(done && done->result);
}

TEST_F(Session, AllowedCancellationPreemptsOnceAndKeepsItsResult) {
  stamp();
  ui.deferReview = true;
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  ASSERT_TRUE(ui.review);
  p.receive({{"type", "computer.safety.started"}, {"check_id", "check"}});
  batch({ready("cancel", "confirm.cancel")});
  dispatch();
  ASSERT_TRUE(ui.review);
  p.receive({{"type", "computer.safety.finished"}, {"check_id", "check"}, {"outcome", "allowed"}});
  dispatch();
  ASSERT_EQ(ui.cancellations, 1u);
  ASSERT_EQ(last().at("code"), "review_cancelled");
  batch({Object{{"op", "cancelled"}, {"command_id", "cancel"}}});
  dispatch();
  EXPECT_EQ(last().at("command_id"), "cancel");
  EXPECT_EQ(last().at("status"), "succeeded");
  p.stop();
  EXPECT_EQ(ui.cancellations, 1u);
}
TEST_F(Session, WithdrawnCancellationPreservesReview) {
  stamp();
  batch({ready("r", "confirm", {{"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}})});
  dispatch();
  batch({ready("cancel", "confirm.cancel"), Object{{"op", "cancelled"}, {"command_id", "cancel"}}});
  dispatch();
  ASSERT_EQ(last().at("status"), "succeeded");
  EXPECT_EQ(last().at("output").at("review"), "continued");
  dispatch();
  EXPECT_EQ(last().at("command_id"), "r");
}
TEST_F(Session, DroppingOpenReviewCancelsExactlyOnce) {
  stamp();
  ui.deferReview = true;
  SafetyGate gate;
  auto now = monotonicNow();
  {
    Command prompt({"prompt"}, {1}, ctl, gate);
    prompt.ready({{"type", "computer.confirm"}, {"at", Array{10, 20}}, {"action", "Continue"}, {"ms", 500}},
                 1, now, false);
    ASSERT_FALSE(prompt.step({false, {}, now}));
    ASSERT_TRUE(ui.review);
  }
  EXPECT_EQ(ui.cancellations, 1u);
}
TEST_F(Session, DroppingTypingReleasesPartialChord) {
  useInputDevice();
  stamp();
  input.deferKeyUp = true;
  SafetyGate gate;
  auto now = monotonicNow();
  {
    Command type({"type"}, {1}, ctl, gate);
    type.ready({{"type", "computer.type"}, {"text", "a"}}, 1, now, false);
    ASSERT_FALSE(type.step({false, {}, now}));
    ASSERT_FALSE(type.step({false, {}, now}));
    ASSERT_EQ(input.keys, (std::vector<std::pair<int, int>>{{30, 1}}));
  }
  EXPECT_EQ(input.keys, (std::vector<std::pair<int, int>>{{30, 1}, {30, 0}}));
}
TEST_F(Session, DroppingRollbackTransfersItsPendingReply) {
  SafetyGate gate;
  DispatchContext ctx{false, {}, monotonicNow()};
  {
    Command clear({"clear"}, {1}, ctl, gate);
    clear.ready({{"type", "computer.annotations.clear"}}, 1, ctx.now, false);
    ASSERT_FALSE(clear.step(ctx));
    ui.finish(false);
    ASSERT_FALSE(clear.step(ctx));
    ASSERT_EQ(ui.scenes.size(), 2u);
  }
  ASSERT_FALSE(ctl.advanceOverlay(ctx.now));
  ui.finish();
  EXPECT_TRUE(ctl.advanceOverlay(ctx.now));
  EXPECT_EQ(ui.scenes.size(), 2u);
}
TEST_F(Session, WithdrawalAfterTypingPreparationProducesLocalEvent) {
  stamp();
  SafetyGate gate;
  DispatchContext ctx{false, {}, monotonicNow()};
  Command type({"type"}, {1}, ctl, gate);
  type.ready({{"type", "computer.type"}, {"text", "a"}}, 1, ctx.now, false);
  ASSERT_FALSE(type.step(ctx));
  ASSERT_TRUE(type.withdraw());
  auto event = type.step(ctx);
  ASSERT_TRUE(event);
  auto withdrawal = std::get_if<ReadyWithdrawn>(&*event);
  ASSERT_TRUE(withdrawal);
  EXPECT_EQ(withdrawal->order, ReadyOrder{1});
  EXPECT_EQ(withdrawal->kind, CommandKind::Type);
  EXPECT_EQ(withdrawal->reason(), Reason::Cancelled);
  EXPECT_EQ(desktop.sent, 0);
}
