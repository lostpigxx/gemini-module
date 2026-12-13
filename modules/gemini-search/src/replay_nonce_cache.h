#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace gemini_search {

// Group by signed frame time, not arrival order. Peers may have clock skew
// and a newly received frame can expire before an older one.
class ReplayNonceCache {
 public:
  bool Check(int64_t now_ms, int64_t ts_ms, uint64_t nonce, bool dedup) {
    const auto age = static_cast<__int128>(now_ms) - ts_ms;
    if (age < -kWindowMs || age > kWindowMs) return false;
    if (!dedup) return true;

    std::lock_guard<std::mutex> lock(mu_);
    const auto cutoff = static_cast<__int128>(now_ms) - kWindowMs;
    // Expire only complete seconds. A reused nonce can belong to a newer
    // bucket while its previous bucket is still awaiting collection.
    while (!seconds_.empty() && (static_cast<__int128>(seconds_.begin()->first) + 1) * 1000 <= cutoff) {
      for (auto id : seconds_.begin()->second) {
        auto it = seen_.find(id);
        if (it != seen_.end() && it->second < cutoff) seen_.erase(it);
      }
      seconds_.erase(seconds_.begin());
    }
    auto [it, inserted] = seen_.try_emplace(nonce, ts_ms);
    if (!inserted && it->second >= cutoff) return false;
    it->second = ts_ms;
    const auto second = ts_ms / 1000 - (ts_ms % 1000 < 0);
    seconds_[second].push_back(nonce);
    return true;
  }

  size_t Size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return seen_.size();
  }

 private:
  static constexpr int64_t kWindowMs = 30000;
  mutable std::mutex mu_;
  std::unordered_map<uint64_t, int64_t> seen_;
  std::map<int64_t, std::vector<uint64_t>> seconds_;
};

}  // namespace gemini_search
