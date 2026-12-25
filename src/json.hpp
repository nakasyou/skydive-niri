#pragma once
#include <boost/json.hpp>
#include "common.hpp"
#include <cmath>
#include <vector>
#include <optional>
#include <functional>
#include <memory>
#include <map>
#include <set>
#include <deque>
#include <iostream>
namespace js = boost::json;
using Json = js::value;
using Object = js::object;
using Array = js::array;
inline const Json nil;
inline const Json &get(const Object &o, string_view key) {
  auto p = o.if_contains(key);
  return p ? *p : nil;
}
inline const Json &get(const Json &o, string_view key) {
  return o.is_object() ? get(o.as_object(), key) : nil;
}
inline string str(const Json &v, string fallback = {}) {
  return v.is_string() ? string(v.as_string()) : fallback;
}
template <class T> string field(const T &v, string_view k, string fallback = {}) {
  return str(get(v, k), fallback);
}
inline double number(const Json &v, double min = -1e100, double max = 1e100) {
  double n = v.to_number<double>();
  check(n >= min && n <= max);
  return n;
}
inline int64_t integer(const Json &v, int64_t min = 0) {
  double n = number(v, min, 9007199254740991.);
  check(n == trunc(n));
  return n;
}
inline string ident(const Json &v) {
  auto s = str(v);
  check(!s.empty() && s.size() <= 2048 && s.find('\0') == string::npos);
  size_t units = 0;
  for (auto p = s.data(); *p; p = g_utf8_next_char(p))
    units += g_utf8_get_char(p) > 65535 ? 2 : 1;
  check(units <= 512);
  return s;
}
inline string uuid() {
  g_autofree auto p = g_uuid_string_random();
  return p;
}
// Exact UTF-8 size for protocol budgets. No serialized scene or snapshot is produced.
size_t wireBytes(const Json &, size_t limit = SIZE_MAX);
size_t wireBytes(const Object &, size_t limit = SIZE_MAX);
size_t wireBytes(const Array &, size_t limit = SIZE_MAX);
inline string encode(const Json &j, size_t limit = 65536) {
  auto s = js::serialize(j);
  check(s.size() <= limit, "Message exceeds byte limit");
  return s;
}
inline const Array &list(const Json &v) {
  static const Array empty;
  return v.is_null() ? empty : v.as_array();
}
inline Json fallback(const Json &v, Json value) {
  return v.is_null() ? value : v;
}
inline Object message(string_view type, Object fields = {}) {
  fields["type"] = type;
  fields["event_id"] = uuid();
  return fields;
}
inline string key(const Json &v) {
  return v.is_number() ? std::to_string(integer(v)) : ident(v);
}
inline void append(Array &a, const Array &b) {
  a.insert(a.end(), b.begin(), b.end());
}
template <class P> void remove_if(Array &a, P pred) {
  a.erase(std::remove_if(a.begin(), a.end(), pred), a.end());
}

// Retry digests must see the same IEEE-754 value on the wire and after a restore.
inline Json parseJson(string_view input) {
  return js::parse(input, {}, {.numbers = js::number_precision::precise});
}
class TaskId {
  int64_t value;
  explicit TaskId(int64_t id) : value(id) {}

public:
  static std::optional<TaskId> tryParse(const Json &v) {
    if (!v.is_number())
      return {};
    double n = v.to_number<double>();
    if (!(n >= 1 && n <= 9007199254740991. && n == std::trunc(n)))
      return {};
    return TaskId{static_cast<int64_t>(n)};
  }
  static TaskId parse(const Json &v) {
    auto id = tryParse(v);
    check(id.has_value(), "Invalid task ID");
    return *id;
  }
  auto operator<=>(const TaskId &) const = default;
};
