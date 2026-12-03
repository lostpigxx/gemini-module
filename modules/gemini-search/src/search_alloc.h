#pragma once

#include <atomic>
#include <cstdlib>
#include <ctime>
#include <limits>
#include <map>
#include <new>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gemini_search {

using AllocFn = void* (*)(size_t);
using FreeFn = void (*)(void*);

inline std::atomic<AllocFn>& GlobalAllocFn() {
  static std::atomic<AllocFn> fn{std::malloc};
  return fn;
}

inline std::atomic<FreeFn>& GlobalFreeFn() {
  static std::atomic<FreeFn> fn{std::free};
  return fn;
}

inline void SetSearchAllocator(AllocFn alloc_fn, FreeFn free_fn) {
  GlobalAllocFn().store(alloc_fn ? alloc_fn : std::malloc, std::memory_order_release);
  GlobalFreeFn().store(free_fn ? free_fn : std::free, std::memory_order_release);
}

inline void* SearchAlloc(size_t bytes) {
  return GlobalAllocFn().load(std::memory_order_acquire)(bytes);
}

inline void SearchFree(void* ptr) {
  if (ptr) GlobalFreeFn().load(std::memory_order_acquire)(ptr);
}

template <typename T>
struct SearchAllocator {
  using value_type = T;

  SearchAllocator() noexcept = default;
  template <typename U>
  SearchAllocator(const SearchAllocator<U>&) noexcept {}

  T* allocate(size_t n) {
    if (n > std::numeric_limits<size_t>::max() / sizeof(T)) {
      std::abort();
    }
    void* p = SearchAlloc(n * sizeof(T));
    if (!p) std::abort();
    return static_cast<T*>(p);
  }

  void deallocate(T* p, size_t) noexcept {
    SearchFree(p);
  }

  template <typename U>
  bool operator==(const SearchAllocator<U>&) const noexcept {
    return true;
  }
  template <typename U>
  bool operator!=(const SearchAllocator<U>&) const noexcept {
    return false;
  }
};

template <typename T>
using RmVector = std::vector<T, SearchAllocator<T>>;

using RmString = std::basic_string<char, std::char_traits<char>, SearchAllocator<char>>;

struct RmStringHash {
  using is_transparent = void;
  size_t operator()(std::string_view sv) const noexcept {
    return std::hash<std::string_view>{}(sv);
  }
  size_t operator()(const RmString& s) const noexcept {
    return std::hash<std::string_view>{}(std::string_view(s.data(), s.size()));
  }
  size_t operator()(const std::string& s) const noexcept {
    return std::hash<std::string_view>{}(std::string_view(s.data(), s.size()));
  }
  size_t operator()(const char* s) const noexcept {
    return std::hash<std::string_view>{}(std::string_view(s));
  }
};

struct RmStringEqual {
  using is_transparent = void;
  static std::string_view View(const RmString& s) noexcept { return {s.data(), s.size()}; }
  static std::string_view View(const std::string& s) noexcept { return {s.data(), s.size()}; }
  static std::string_view View(std::string_view sv) noexcept { return sv; }
  static std::string_view View(const char* s) noexcept { return {s}; }

  template <typename A, typename B>
  bool operator()(const A& a, const B& b) const noexcept {
    return View(a) == View(b);
  }
};

inline RmString ToRmString(std::string_view sv) {
  return RmString(sv.data(), sv.size());
}

inline std::string ToStdString(const RmString& s) {
  return std::string(s.data(), s.size());
}

template <typename K, typename V, typename H = std::hash<K>, typename E = std::equal_to<K>>
using RmUnorderedMap = std::unordered_map<K, V, H, E, SearchAllocator<std::pair<const K, V>>>;

template <typename K, typename H = std::hash<K>, typename E = std::equal_to<K>>
using RmUnorderedSet = std::unordered_set<K, H, E, SearchAllocator<K>>;

template <typename V>
using RmStringMap = RmUnorderedMap<RmString, V, RmStringHash, RmStringEqual>;

using RmStringSet = RmUnorderedSet<RmString, RmStringHash, RmStringEqual>;

template <typename K, typename C = std::less<K>>
using RmSet = std::set<K, C, SearchAllocator<K>>;

template <typename K, typename V, typename C = std::less<K>>
using RmMap = std::map<K, V, C, SearchAllocator<std::pair<const K, V>>>;

// Thread-local monotonic query deadline (ms) for mid-loop timeout enforcement across
// TextIndex expansion, Flat/HNSW vector search, and SORTBY without threading extra args.
inline thread_local int64_t t_query_deadline_ms = 0;

inline int64_t CurrentQueryDeadlineMs() noexcept { return t_query_deadline_ms; }

inline bool IsQueryTimedOut() noexcept {
  int64_t d = t_query_deadline_ms;
  if (d <= 0) return false;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  int64_t now = static_cast<int64_t>(ts.tv_sec) * 1000LL +
                static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
  return now > d;
}

struct ScopedQueryDeadline {
  int64_t prev;
  explicit ScopedQueryDeadline(int64_t deadline_ms) noexcept : prev(t_query_deadline_ms) {
    if (deadline_ms > 0) t_query_deadline_ms = deadline_ms;
  }
  ~ScopedQueryDeadline() noexcept { t_query_deadline_ms = prev; }
};

}  // namespace gemini_search
