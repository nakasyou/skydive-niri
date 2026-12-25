#include "json.hpp"
#include <format>
#include <utility>

namespace {
// Debit the budget while traversing. Large strings and containers can be
// rejected before scanning their contents, without overflowing an accumulator.
class WireBudget {
  size_t remaining;
  void take(size_t n) {
    if (n > remaining)
      throw std::runtime_error("Message exceeds byte limit");
    remaining -= n;
  }
  void quoted(string_view text) {
    take(2);
    take(text.size());
    for (unsigned char c : text) {
      switch (c) {
      case '"':
      case '\\':
      case '\b':
      case '\f':
      case '\n':
      case '\r':
      case '\t':
        take(1);
        break;
      default:
        if (c < 0x20)
          take(5);
      }
    }
  }
  void delimiters(size_t count) {
    take(2);
    if (count)
      take(count - 1);
  }
  void count(const Object &object) {
    delimiters(object.size());
    for (auto &field : object) {
      quoted(field.key());
      take(1);
      count(field.value());
    }
  }
  void count(const Array &array) {
    delimiters(array.size());
    for (auto &element : array)
      count(element);
  }
  void count(const Json &v) {
    switch (v.kind()) {
    case js::kind::object:
      return count(v.as_object());
    case js::kind::array:
      return count(v.as_array());
    case js::kind::string:
      return quoted(v.as_string());
    case js::kind::bool_:
      return take(v.as_bool() ? 4 : 5);
    case js::kind::null:
      return take(4);
    case js::kind::double_:
      // Exponent formatting varies across Boost.JSON versions.
      return take(js::serialize(v).size());
    case js::kind::int64:
      return take(std::formatted_size("{}", v.as_int64()));
    case js::kind::uint64:
      return take(std::formatted_size("{}", v.as_uint64()));
    }
    std::unreachable();
  }

public:
  explicit WireBudget(size_t limit) : remaining(limit) {}
  size_t measure(const auto &value) {
    auto before = remaining;
    count(value);
    return before - remaining;
  }
};
} // namespace
size_t wireBytes(const Json &v, size_t limit) {
  return WireBudget(limit).measure(v);
}
size_t wireBytes(const Object &v, size_t limit) {
  return WireBudget(limit).measure(v);
}
size_t wireBytes(const Array &v, size_t limit) {
  return WireBudget(limit).measure(v);
}
