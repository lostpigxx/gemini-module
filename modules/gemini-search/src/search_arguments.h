#pragma once

#include "search_internal.h"

#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace gemini_search {

// Command-thread reader shared by SEARCH, HYBRID and AGGREGATE. Views borrow
// argv. Check Has() before Next() and discard the request on the first error.
class CommandArguments {
 public:
  CommandArguments(ValkeyModuleString** argv, int argc, int start) : argv_(argv), end_(argc), pos_(start) {}

  int Remaining() const { return end_ - pos_; }
  bool Has(long long count = 1) const { return count >= 0 && count <= Remaining(); }
  std::string_view Next() { return ArgView(argv_[pos_++]); }

  bool Take(const char* keyword) {
    if (!Has() || !MatchArg(ArgView(argv_[pos_]), keyword)) return false;
    ++pos_;
    return true;
  }

  // Advance by the full declared length, even if a reducer ignores some
  // arguments. An invalid count leaves this reader in place.
  std::optional<CommandArguments> TakeBlock(long long count) {
    if (!Has(count)) return std::nullopt;
    const int start = pos_;
    pos_ += static_cast<int>(count);
    return CommandArguments(argv_, pos_, start);
  }

  bool Integer(long long& value) {
    return Has() && ValkeyModule_StringToLongLong(argv_[pos_++], &value) == VALKEYMODULE_OK;
  }

  bool Number(double& value) {
    return Has() && ValkeyModule_StringToDouble(argv_[pos_++], &value) == VALKEYMODULE_OK && std::isfinite(value);
  }

  const char* BoundedInteger(int& out, int min, int max, const char* missing, const char* invalid) {
    if (!Has()) return missing;
    long long value = 0;
    if (!Integer(value) || value < min || value > max) return invalid;
    out = static_cast<int>(value);
    return nullptr;
  }

  const char* Params(std::unordered_map<std::string, std::string>& params,
                     const char* invalid = "ERR PARAMS count must be a non-negative even integer",
                     const char* truncated = "ERR not enough PARAMS values") {
    if (!Has()) return "ERR PARAMS requires count";
    long long count = 0;
    if (!Integer(count) || count < 0 || count % 2) return invalid;
    if (!Has(count)) return truncated;
    for (; count > 0; count -= 2) {
      std::string name(Next());
      params[std::move(name)] = Next();
    }
    return nullptr;
  }

  const char* ReadLimit(long long& offset, long long& count, const char* invalid) {
    if (!Has(2)) return "ERR LIMIT requires offset and count";
    if (!Integer(offset) || !Integer(count) || offset < 0 || count < 0) return invalid;
    return nullptr;
  }

  const char* ReadTimeout(long long& timeout_ms, const char* missing) {
    if (!Has()) return missing;
    if (!Integer(timeout_ms) || timeout_ms < 0) return "ERR TIMEOUT must be a non-negative integer";
    return nullptr;
  }

 private:
  ValkeyModuleString** argv_;
  int end_;
  int pos_;
};

}  // namespace gemini_search
