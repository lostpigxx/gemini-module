#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace gemini_queue {

struct TrackedQueueId {
  int db = 0;
  std::string key;
  bool operator==(const TrackedQueueId& o) const { return db == o.db && key == o.key; }
  bool operator<(const TrackedQueueId& o) const { return db != o.db ? db < o.db : key < o.key; }
};

struct TrackedQueueKeyView {
  int db = 0;
  std::string_view key;
};

struct TrackedQueueIdLess {
  using is_transparent = void;
  bool operator()(const TrackedQueueId& a, const TrackedQueueId& b) const noexcept {
    return a.db != b.db ? a.db < b.db : std::string_view(a.key) < std::string_view(b.key);
  }
  bool operator()(const TrackedQueueId& a, const TrackedQueueKeyView& b) const noexcept {
    return a.db != b.db ? a.db < b.db : std::string_view(a.key) < b.key;
  }
  bool operator()(const TrackedQueueKeyView& a, const TrackedQueueId& b) const noexcept {
    return a.db != b.db ? a.db < b.db : a.key < std::string_view(b.key);
  }
};

// Keep a single owned copy of each key. Multimaps retain FIFO order among equal deadlines.
// The second index lets a lower retention cap wake otherwise idle queues without scanning all keys.
class QueueSchedule {
  using Deadlines = std::multimap<int64_t, const TrackedQueueId*>;
  using Terminals = std::multimap<uint32_t, const TrackedQueueId*, std::greater<>>;
  struct Entry {
    Deadlines::iterator deadline;
    Terminals::iterator terminals;
  };
  using Registry = std::map<TrackedQueueId, Entry, TrackedQueueIdLess>;

 public:
  QueueSchedule() = default;
  QueueSchedule(const QueueSchedule&) = delete;
  QueueSchedule& operator=(const QueueSchedule&) = delete;

  void Track(int db, std::string_view key, int64_t wake_ms, uint32_t count, int64_t now_ms, uint32_t cap) {
    const bool timed = wake_ms != std::numeric_limits<int64_t>::max();
    if (!timed && count == 0) {
      if (!registry_.empty()) Erase(db, key);
      return;
    }
    auto it = registry_.find(TrackedQueueKeyView{db, key});
    if (it == registry_.end()) {
      it = registry_.emplace(TrackedQueueId{db, std::string(key)}, Entry{deadlines_.end(), terminals_.end()}).first;
    }
    auto& entry = it->second;
    const bool over_cap = count > cap;
    int64_t due = over_cap ? now_ms : std::max(wake_ms, now_ms);
    if (entry.deadline != deadlines_.end() && entry.deadline->first <= now_ms && due == now_ms) {
      // Repeated foreground writes must not move an already due key behind newer arrivals.
      due = entry.deadline->first;
    }
    if (entry.deadline != deadlines_.end() && entry.deadline->first != due) {
      deadlines_.erase(entry.deadline);
      entry.deadline = deadlines_.end();
    }
    if ((timed || over_cap) && entry.deadline == deadlines_.end()) {
      entry.deadline = deadlines_.emplace(due, &it->first);
    }
    if (entry.terminals != terminals_.end() && (entry.terminals->first != count || over_cap)) {
      terminals_.erase(entry.terminals);
      entry.terminals = terminals_.end();
    }
    if (count && !over_cap && entry.terminals == terminals_.end()) {
      entry.terminals = terminals_.emplace(count, &it->first);
    }
  }

  void Track(TrackedQueueId key, int64_t wake_ms, uint32_t count, int64_t now_ms, uint32_t cap) {
    Track(key.db, key.key, wake_ms, count, now_ms, cap);
  }

  std::vector<TrackedQueueId> Due(int64_t now_ms, uint32_t budget, uint32_t cap) {
    for (uint32_t i = 0; i < budget && !terminals_.empty() && terminals_.begin()->first > cap; ++i) {
      const auto* key = terminals_.begin()->second;
      Entry& entry = registry_.find(*key)->second;
      terminals_.erase(entry.terminals);
      entry.terminals = terminals_.end();
      if (entry.deadline != deadlines_.end() && entry.deadline->first <= now_ms) continue;
      if (entry.deadline != deadlines_.end()) deadlines_.erase(entry.deadline);
      entry.deadline = deadlines_.emplace(now_ms, key);
    }
    // Copy only this round's candidates. Redis callbacks may invalidate registry entries.
    std::vector<TrackedQueueId> out;
    for (const auto& [when, key] : deadlines_) {
      if (when > now_ms || out.size() == budget) break;
      out.push_back(*key);
    }
    return out;
  }

  void FinishRound(const std::vector<TrackedQueueId>& due, size_t visited, int64_t now_ms, uint32_t budget) {
    for (size_t i = 0; i < visited; ++i) Rotate(due[i], now_ms);
    // Rotate which key gets the extra work when the budget does not divide an entire due set.
    if (visited == due.size() && visited > 1 && visited < budget) Rotate(due.front(), now_ms);
  }

  void Erase(int db, std::string_view key) {
    auto it = registry_.find(TrackedQueueKeyView{db, key});
    if (it == registry_.end()) return;
    if (it->second.deadline != deadlines_.end()) deadlines_.erase(it->second.deadline);
    if (it->second.terminals != terminals_.end()) terminals_.erase(it->second.terminals);
    registry_.erase(it);
  }

  void Erase(const TrackedQueueId& key) { Erase(key.db, key.key); }

  void Clear(int db) {
    if (db < 0) {
      deadlines_.clear();
      terminals_.clear();
      registry_.clear();
      return;
    }
    auto it = registry_.lower_bound(TrackedQueueKeyView{db, {}});
    while (it != registry_.end() && it->first.db == db) {
      auto next = std::next(it);
      if (it->second.deadline != deadlines_.end()) deadlines_.erase(it->second.deadline);
      if (it->second.terminals != terminals_.end()) terminals_.erase(it->second.terminals);
      registry_.erase(it);
      it = next;
    }
  }

  void Swap(int db1, int db2) {
    if (db1 == db2) return;
    // Node handles preserve addresses used by both indexes once inserted again.
    std::vector<Registry::node_type> moved;
    for (int db : {db1, db2}) {
      auto it = registry_.lower_bound(TrackedQueueKeyView{db, {}});
      while (it != registry_.end() && it->first.db == db) moved.push_back(registry_.extract(it++));
    }
    for (auto& node : moved) {
      node.key().db = node.key().db == db1 ? db2 : db1;
      registry_.insert(std::move(node));
    }
  }

 private:
  void Rotate(const TrackedQueueId& key, int64_t now_ms) {
    auto it = registry_.find(key);
    if (it == registry_.end()) return;
    auto& pos = it->second.deadline;
    if (pos == deadlines_.end() || pos->first > now_ms) return;
    deadlines_.erase(pos);
    pos = deadlines_.emplace(now_ms, &it->first);
  }

  Registry registry_;
  Deadlines deadlines_;
  Terminals terminals_;
};

}  // namespace gemini_queue
