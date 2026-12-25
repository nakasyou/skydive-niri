#pragma once
#include <glib.h>
#include <expected>
#include <string>
#include <string_view>
#include <stdexcept>
#include <algorithm>
#include <ranges>
using std::string;
using std::string_view;
inline void check(bool ok, string why = "Invalid data") {
  if (!ok)
    throw std::runtime_error(why);
}
inline bool one(string_view key, std::initializer_list<string_view> keys) {
  return std::ranges::find(keys, key) != keys.end();
}
inline double now_ms() {
  return g_get_monotonic_time() / 1000.;
}
inline int64_t ntp_ms() {
  return g_get_real_time() / 1000 + 2208988800000LL;
}

enum class PromptError { InvalidUtf8, InvalidLength };
inline std::expected<void, PromptError> validatePrompt(string_view text) {
  if (text.empty() || text.size() > 8192)
    return std::unexpected(PromptError::InvalidLength);
  if (!g_utf8_validate(text.data(), text.size(), nullptr))
    return std::unexpected(PromptError::InvalidUtf8);
  return {};
}
