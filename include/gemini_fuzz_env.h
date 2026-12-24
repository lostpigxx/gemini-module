#pragma once

// Checked environment variable parser for fuzz tests.
// Keeps default values when the variable is unset; rejects empty, negative,
// non-numeric, partially parsed, out-of-range, or below-minimum values with an
// error message naming the offending variable.

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace gemini {

inline bool ParseStrictU64(std::string_view text, uint64_t& out) {
  if (text.empty()) return false;
  if (text.front() < '0' || text.front() > '9') return false;
  uint64_t value = 0;
  const char* begin = text.data();
  const char* end = text.data() + text.size();
  auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) return false;
  out = value;
  return true;
}

inline bool ReadEnvU64(const char* name, uint64_t def, uint64_t& out, std::string& err, uint64_t min_value = 0) {
  const char* raw = std::getenv(name);
  if (raw == nullptr) {
    out = def;
    return true;
  }
  uint64_t parsed = 0;
  if (!ParseStrictU64(raw, parsed) || parsed < min_value) {
    err = std::string("Invalid ") + name + "='" + raw + "': expected unsigned 64-bit integer >= " +
          std::to_string(min_value);
    return false;
  }
  out = parsed;
  return true;
}

}  // namespace gemini
