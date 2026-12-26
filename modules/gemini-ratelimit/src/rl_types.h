#pragma once

#include "gemini_alloc.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace gemini_ratelimit {

using gemini::DefragAllocFn;
using gemini::DefragBTreeMap;
using gemini::DefragHashMap;
using gemini::RmAllocator;
using RmString = gemini::DefragString;
template <typename T>
using RmVector = gemini::DefragVector<T>;

// RMAlloc-backed defrag-native vector that starts at exact capacity (1, 2, 4, ...)
// instead of DefragVector's minimum of 4, minimizing per-tenant footprint for small
// rule and inline lease counts.
template <typename T>
class CompactVec {
 public:
  using value_type = T;
  using size_type = size_t;
  using iterator = T*;
  using const_iterator = const T*;

  CompactVec() noexcept = default;

  CompactVec(std::initializer_list<T> init) {
    if (init.size() > 0) {
      ReallocateExact(init.size());
      for (const T& v : init) {
        ::new (static_cast<void*>(data_ + size_)) T(v);
        ++size_;
      }
    }
  }

  template <typename InputIt, typename = std::enable_if_t<!std::is_integral_v<InputIt>>>
  CompactVec(InputIt first, InputIt last) {
    assign(first, last);
  }

  CompactVec(const CompactVec& o) {
    if (o.size_ > 0) {
      ReallocateExact(o.size_);
      for (size_t i = 0; i < o.size_; ++i) {
        ::new (static_cast<void*>(data_ + i)) T(o.data_[i]);
      }
      size_ = o.size_;
    }
  }

  CompactVec(CompactVec&& o) noexcept : data_(o.data_), size_(o.size_), cap_(o.cap_) {
    o.data_ = nullptr;
    o.size_ = 0;
    o.cap_ = 0;
  }

  ~CompactVec() noexcept {
    DestroyElements();
    if (data_) RMFree(data_);
  }

  CompactVec& operator=(const CompactVec& o) {
    if (this == &o) return *this;
    clear();
    if (o.size_ > cap_) ReallocateExact(o.size_);
    for (size_t i = 0; i < o.size_; ++i) {
      ::new (static_cast<void*>(data_ + i)) T(o.data_[i]);
    }
    size_ = o.size_;
    return *this;
  }

  CompactVec& operator=(CompactVec&& o) noexcept {
    if (this != &o) {
      DestroyElements();
      if (data_) RMFree(data_);
      data_ = o.data_;
      size_ = o.size_;
      cap_ = o.cap_;
      o.data_ = nullptr;
      o.size_ = 0;
      o.cap_ = 0;
    }
    return *this;
  }

  size_t size() const noexcept { return size_; }
  size_t capacity() const noexcept { return cap_; }
  bool empty() const noexcept { return size_ == 0; }
  size_t HeapBytes() const noexcept { return cap_ * sizeof(T); }

  T* data() noexcept { return data_; }
  const T* data() const noexcept { return data_; }
  iterator begin() noexcept { return data_; }
  iterator end() noexcept { return data_ + size_; }
  const_iterator begin() const noexcept { return data_; }
  const_iterator end() const noexcept { return data_ + size_; }
  const_iterator cbegin() const noexcept { return data_; }
  const_iterator cend() const noexcept { return data_ + size_; }

  T& operator[](size_t i) noexcept { return data_[i]; }
  const T& operator[](size_t i) const noexcept { return data_[i]; }
  T& front() noexcept { return data_[0]; }
  const T& front() const noexcept { return data_[0]; }
  T& back() noexcept { return data_[size_ - 1]; }
  const T& back() const noexcept { return data_[size_ - 1]; }

  void clear() noexcept {
    DestroyElements();
    size_ = 0;
  }

  void reserve(size_t n) {
    if (n <= cap_) return;
    ReallocateGrow(n);
  }

  void reserve_exact(size_t n) {
    if (n <= cap_) return;
    ReallocateExact(n);
  }

  void shrink_to_fit() {
    if (size_ == cap_) return;
    if (size_ == 0) {
      if (data_) {
        RMFree(data_);
        data_ = nullptr;
        cap_ = 0;
      }
      return;
    }
    ReallocateExact(size_);
  }

  void push_back(const T& v) {
    if (size_ == cap_) {
      T copy = v;
      ReallocateGrow(size_ + 1);
      ::new (static_cast<void*>(data_ + size_)) T(std::move(copy));
      ++size_;
      return;
    }
    ::new (static_cast<void*>(data_ + size_)) T(v);
    ++size_;
  }

  void push_back(T&& v) {
    if (size_ == cap_) {
      T copy = std::move(v);
      ReallocateGrow(size_ + 1);
      ::new (static_cast<void*>(data_ + size_)) T(std::move(copy));
      ++size_;
      return;
    }
    ::new (static_cast<void*>(data_ + size_)) T(std::move(v));
    ++size_;
  }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    if (size_ == cap_) {
      T val(std::forward<Args>(args)...);
      ReallocateGrow(size_ + 1);
      ::new (static_cast<void*>(data_ + size_)) T(std::move(val));
      return data_[size_++];
    }
    ::new (static_cast<void*>(data_ + size_)) T(std::forward<Args>(args)...);
    return data_[size_++];
  }

  void pop_back() noexcept {
    --size_;
    data_[size_].~T();
  }

  iterator erase(const_iterator pos) { return erase(pos, pos + 1); }

  iterator erase(const_iterator first, const_iterator last) {
    const size_t i0 = static_cast<size_t>(first - data_);
    const size_t i1 = static_cast<size_t>(last - data_);
    if (i1 > i0) {
      const size_t count = i1 - i0;
      for (size_t i = i0; i + count < size_; ++i) {
        data_[i] = std::move(data_[i + count]);
      }
      for (size_t i = size_ - count; i < size_; ++i) {
        data_[i].~T();
      }
      size_ -= count;
    }
    return data_ + i0;
  }

  template <typename InputIt, typename = std::enable_if_t<!std::is_integral_v<InputIt>>>
  void assign(InputIt first, InputIt last) {
    clear();
    if constexpr (std::is_base_of_v<std::random_access_iterator_tag,
                                    typename std::iterator_traits<InputIt>::iterator_category>) {
      const auto n = static_cast<size_t>(last - first);
      if (n > cap_) ReallocateExact(n);
    }
    for (; first != last; ++first) push_back(*first);
  }

  void swap(CompactVec& o) noexcept {
    std::swap(data_, o.data_);
    std::swap(size_, o.size_);
    std::swap(cap_, o.cap_);
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    static_assert(gemini::IsTriviallyRelocatable<T>::value, "CompactVec::Defrag requires trivially relocatable T");
    if (!fn) return;
    if constexpr (gemini::NeedsDefrag<T>::value) {
      for (size_t i = 0; i < size_; ++i) gemini::DefragIfSupported(data_[i], fn, ctx);
    }
    if (data_) {
      if (void* np = fn(ctx, data_)) {
        data_ = static_cast<T*>(np);
      }
    }
  }

  bool operator==(const CompactVec& o) const { return size_ == o.size_ && std::equal(begin(), end(), o.begin()); }
  bool operator!=(const CompactVec& o) const { return !(*this == o); }

 private:
  void DestroyElements() noexcept {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      for (size_t i = 0; i < size_; ++i) data_[i].~T();
    }
  }

  void ReallocateGrow(size_t min_cap) {
    constexpr size_t kMaxElems = std::numeric_limits<size_t>::max() / sizeof(T);
    if (min_cap > kMaxElems) std::abort();
    size_t new_cap = cap_;
    if (new_cap == 0) {
      new_cap = min_cap;
    } else {
      while (new_cap < min_cap) {
        new_cap = (new_cap > kMaxElems / 2) ? kMaxElems : new_cap * 2;
      }
    }
    ReallocateExact(new_cap);
  }

  void ReallocateExact(size_t new_cap) {
    constexpr size_t kMaxElems = std::numeric_limits<size_t>::max() / sizeof(T);
    if (new_cap > kMaxElems) std::abort();
    T* nb = static_cast<T*>(RMAlloc(new_cap * sizeof(T)));
    if (!nb) std::abort();
    if constexpr (std::is_trivially_copyable_v<T>) {
      if (size_ > 0) std::memcpy(nb, data_, size_ * sizeof(T));
    } else {
      for (size_t i = 0; i < size_; ++i) {
        ::new (static_cast<void*>(nb + i)) T(std::move(data_[i]));
        data_[i].~T();
      }
    }
    if (data_) RMFree(data_);
    data_ = nb;
    cap_ = new_cap;
  }

  T* data_ = nullptr;
  size_t size_ = 0;
  size_t cap_ = 0;
};

template <typename T, typename Pred>
inline size_t EraseIf(CompactVec<T>& vec, Pred pred) {
  auto it = std::remove_if(vec.begin(), vec.end(), pred);
  size_t removed = static_cast<size_t>(vec.end() - it);
  vec.erase(it, vec.end());
  return removed;
}

// Stack-buffered small vector for ephemeral hot-path structs (supports non-trivial T).
// Zero heap allocations while size <= N; spills to malloc/free if size > N.
template <typename T, size_t N>
class InlineVec {
 public:
  using value_type = T;
  using iterator = T*;
  using const_iterator = const T*;

  InlineVec() noexcept = default;

  InlineVec(const InlineVec& o) {
    reserve(o.size_);
    T* dst = data();
    const T* src = o.data();
    for (size_t i = 0; i < o.size_; ++i) ::new (RawVoid(dst + i)) T(src[i]);
    size_ = o.size_;
  }

  InlineVec(InlineVec&& o) noexcept {
    if (o.heap_) {
      heap_ = o.heap_;
      size_ = o.size_;
      cap_ = o.cap_;
      o.heap_ = nullptr;
      o.size_ = 0;
      o.cap_ = N;
    } else {
      T* dst = InlineData();
      T* src = o.InlineData();
      for (size_t i = 0; i < o.size_; ++i) {
        ::new (RawVoid(dst + i)) T(std::move(src[i]));
        src[i].~T();
      }
      size_ = o.size_;
      o.size_ = 0;
    }
  }

  ~InlineVec() noexcept {
    clear();
    if (heap_) std::free(RawVoid(heap_));
  }

  InlineVec& operator=(const InlineVec& o) {
    if (this == &o) return *this;
    clear();
    reserve(o.size_);
    T* dst = data();
    const T* src = o.data();
    for (size_t i = 0; i < o.size_; ++i) ::new (RawVoid(dst + i)) T(src[i]);
    size_ = o.size_;
    return *this;
  }

  InlineVec& operator=(InlineVec&& o) noexcept {
    if (this == &o) return *this;
    clear();
    if (heap_) {
      std::free(RawVoid(heap_));
      heap_ = nullptr;
      cap_ = N;
    }
    if (o.heap_) {
      heap_ = o.heap_;
      size_ = o.size_;
      cap_ = o.cap_;
      o.heap_ = nullptr;
      o.size_ = 0;
      o.cap_ = N;
    } else {
      T* dst = InlineData();
      T* src = o.InlineData();
      for (size_t i = 0; i < o.size_; ++i) {
        ::new (RawVoid(dst + i)) T(std::move(src[i]));
        src[i].~T();
      }
      size_ = o.size_;
      o.size_ = 0;
    }
    return *this;
  }

  size_t size() const noexcept { return size_; }
  size_t capacity() const noexcept { return cap_; }
  bool empty() const noexcept { return size_ == 0; }

  T* data() noexcept { return heap_ ? heap_ : InlineData(); }
  const T* data() const noexcept { return heap_ ? heap_ : InlineData(); }
  iterator begin() noexcept { return data(); }
  iterator end() noexcept { return data() + size_; }
  const_iterator begin() const noexcept { return data(); }
  const_iterator end() const noexcept { return data() + size_; }

  T& operator[](size_t i) noexcept { return data()[i]; }
  const T& operator[](size_t i) const noexcept { return data()[i]; }
  T& back() noexcept { return data()[size_ - 1]; }
  const T& back() const noexcept { return data()[size_ - 1]; }

  void clear() noexcept {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      T* p = data();
      for (size_t i = 0; i < size_; ++i) p[i].~T();
    }
    size_ = 0;
  }

  void reserve(size_t n) {
    if (n <= cap_) return;
    Grow(n);
  }

  void resize(size_t n) {
    if (n < size_) {
      if constexpr (!std::is_trivially_destructible_v<T>) {
        T* p = data();
        for (size_t i = n; i < size_; ++i) p[i].~T();
      }
      size_ = n;
    } else if (n > size_) {
      if (n > cap_) Grow(n);
      T* p = data();
      for (size_t i = size_; i < n; ++i) ::new (RawVoid(p + i)) T();
      size_ = n;
    }
  }

  void push_back(const T& v) {
    if (size_ == cap_) {
      T copy = v;
      Grow(size_ + 1);
      ::new (RawVoid(data() + size_)) T(std::move(copy));
      ++size_;
      return;
    }
    ::new (RawVoid(data() + size_)) T(v);
    ++size_;
  }

  void push_back(T&& v) {
    if (size_ == cap_) {
      T copy = std::move(v);
      Grow(size_ + 1);
      ::new (RawVoid(data() + size_)) T(std::move(copy));
      ++size_;
      return;
    }
    ::new (RawVoid(data() + size_)) T(std::move(v));
    ++size_;
  }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    if (size_ == cap_) {
      T val(std::forward<Args>(args)...);
      Grow(size_ + 1);
      ::new (RawVoid(data() + size_)) T(std::move(val));
      return data()[size_++];
    }
    ::new (RawVoid(data() + size_)) T(std::forward<Args>(args)...);
    return data()[size_++];
  }

 private:
  static void* RawVoid(T* p) noexcept { return reinterpret_cast<void*>(p); }
  T* InlineData() noexcept { return std::launder(reinterpret_cast<T*>(inline_buf_)); }
  const T* InlineData() const noexcept { return std::launder(reinterpret_cast<const T*>(inline_buf_)); }

  void Grow(size_t min_cap) {
    constexpr size_t kMaxElems = std::numeric_limits<size_t>::max() / sizeof(T);  // NOLINT(bugprone-sizeof-expression)
    if (min_cap > kMaxElems) std::abort();
    size_t new_cap = cap_;
    while (new_cap < min_cap) {
      new_cap = (new_cap > kMaxElems / 2) ? kMaxElems : new_cap * 2;
    }
    T* nb = static_cast<T*>(std::malloc(new_cap * sizeof(T)));  // NOLINT(bugprone-sizeof-expression)
    if (!nb) std::abort();
    T* old = data();
    for (size_t i = 0; i < size_; ++i) {
      ::new (RawVoid(nb + i)) T(std::move(old[i]));
      old[i].~T();
    }
    if (heap_) std::free(RawVoid(heap_));
    heap_ = nb;
    cap_ = new_cap;
  }

  alignas(T) std::byte inline_buf_[N * sizeof(T)];  // NOLINT(bugprone-sizeof-expression)
  T* heap_ = nullptr;
  size_t size_ = 0;
  size_t cap_ = N;
};

inline constexpr int64_t kTokenScale = 1000000LL;
inline constexpr int64_t kMaxTokenBucketValue = 9000000000000LL;  // <= INT64_MAX / kTokenScale
inline constexpr int64_t kMaxGcraPeriodMs = 9000000000000000LL;   // <= INT64_MAX / 1000
inline constexpr size_t kMaxRuleNameLen = 128;
inline constexpr size_t kMaxLeaseIdLen = 512;
inline constexpr uint32_t kMaxRulesPerKey = 256;
inline constexpr uint32_t kMaxLeasesPerKey = 1000000;
inline constexpr uint32_t kDefaultMaxRulesPerKey = 16;
inline constexpr uint32_t kDefaultMaxLeasesPerKey = 4096;
inline constexpr int64_t kDefaultLeaseTtlMs = 60000;
inline constexpr size_t kDefaultAofChunkSize = 64 * 1024;
inline constexpr size_t kSmallLeaseCap = 12;

enum class RuleType : uint8_t {
  kGcra = 0,
  kTokenBucket = 1,
  kSlidingWindow = 2,
  kConcurrency = 3,
};

inline const char* RuleTypeToString(RuleType t) {
  switch (t) {
    case RuleType::kGcra:
      return "GCRA";
    case RuleType::kTokenBucket:
      return "TOKEN_BUCKET";
    case RuleType::kSlidingWindow:
      return "SLIDING_WINDOW";
    case RuleType::kConcurrency:
      return "CONCURRENCY";
  }
  return "UNKNOWN";
}

enum class RlErr : uint8_t {
  kOk = 0,
  kInvalidArg,
  kRuleNotFound,
  kDuplicateRule,
  kTooManyRules,
  kTooManyLeases,
  kActiveReservation,
  kUnreservedRule,
  kLeaseRequired,
  kDuplicateLease,
  kLeaseNotFound,
  kLeaseExpired,
  kOverflow,
  kCorruptData,
  kUnsupportedVersion,
};

inline const char* RlErrToMessage(RlErr err) {
  switch (err) {
    case RlErr::kOk:
      return "OK";
    case RlErr::kInvalidArg:
      return "ERR invalid ratelimit argument";
    case RlErr::kRuleNotFound:
      return "RLRULENOTFOUND rule not found";
    case RlErr::kDuplicateRule:
      return "ERR duplicate ratelimit rule name";
    case RlErr::kTooManyRules:
      return "RLMAXRULES max rules per key reached";
    case RlErr::kTooManyLeases:
      return "RLMAXLEASES max active leases per key reached";
    case RlErr::kActiveReservation:
      return "RLCONFLICT rule has outstanding reservations or window counts";
    case RlErr::kUnreservedRule:
      return "ERR rule is not reserved by this lease";
    case RlErr::kLeaseRequired:
      return "ERR LEASE <id> is required when acquiring a CONCURRENCY rule";
    case RlErr::kDuplicateLease:
      return "RLDUPLEASE lease id already active";
    case RlErr::kLeaseNotFound:
      return "ERR lease id not found";
    case RlErr::kLeaseExpired:
      return "ERR lease already expired";
    case RlErr::kOverflow:
      return "RLOVERFLOW timestamp or quota arithmetic overflow";
    case RlErr::kCorruptData:
      return "ERR corrupt ratelimit data";
    case RlErr::kUnsupportedVersion:
      return "ERR unsupported ratelimit encoding version";
  }
  return "ERR ratelimit error";
}

struct RuleConfig {
  bool operator==(const RuleConfig&) const = default;
  RmString name;
  RuleType type = RuleType::kGcra;
  // GCRA: limit = count per period, period_ms = period, burst = max burst capacity (>= 1)
  // TOKEN_BUCKET: limit = capacity, refill_rate = refill per period, period_ms = period, max_debt = max negative tokens
  // SLIDING_WINDOW: limit = max count per period, period_ms = window size
  // CONCURRENCY: limit = max concurrent slots, default_ttl_ms = default lease ttl
  int64_t limit = 0;
  int64_t period_ms = 0;
  int64_t burst = 0;
  int64_t refill_rate = 0;
  int64_t max_debt = 0;
  int64_t default_ttl_ms = kDefaultLeaseTtlMs;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { name.Defrag(fn, ctx); }
};

// A period change can create a credit smaller than one native integer
// tick. Store that fraction in lowest terms, with 0/0 denoting zero.
struct FractionalCredit {
  int64_t numerator = 0;
  int64_t denominator = 0;
  bool operator==(const FractionalCredit&) const = default;
};

struct RuleState {
  bool operator==(const RuleState&) const = default;
  // GCRA
  // TAT = tat_us - (tat_credit + fractional_credit) / config.limit.
  int64_t tat_us = 0;
  int64_t tat_credit = 0;
  // TOKEN_BUCKET
  int64_t tokens_scaled = 0;
  int64_t last_refill_ms = 0;
  // Scaled balance = tokens_scaled + (refill_remainder + fractional_credit) / period_ms.
  int64_t refill_remainder = 0;
  FractionalCredit fractional_credit;  // Shared by GCRA and TOKEN_BUCKET.
  // SLIDING_WINDOW
  int64_t window_start_ms = 0;
  int64_t prev_count = 0;
  int64_t curr_count = 0;
  // CONCURRENCY
  int64_t active_slots = 0;
  // Common
  bool initialized = false;
};

struct Rule {
  RuleConfig config;
  RuleState state;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { config.Defrag(fn, ctx); }
};

struct RuleCost {
  std::string rule_name;
  int64_t cost = 0;
};

struct RuleCostView {
  std::string_view rule_name;
  int64_t cost = 0;
};

struct LeaseRuleEntry {
  RmString rule_name;
  int64_t reserved_cost = 0;
  bool is_concurrency = false;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { rule_name.Defrag(fn, ctx); }
};

struct LeaseRecord {
  RmString lease_id;
  int64_t acquired_ms = 0;
  int64_t expire_ms = 0;
  uint64_t seq = 0;
  CompactVec<LeaseRuleEntry> entries;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    lease_id.Defrag(fn, ctx);
    entries.Defrag(fn, ctx);
  }
};

struct RuleEvalResult {
  std::string rule_name;
  bool allowed = true;
  int64_t limit = 0;
  int64_t remaining = 0;
  int64_t retry_after_ms = 0;
  int64_t reset_after_ms = 0;
};

struct AcquireResult {
  bool changed = false;
  bool allowed = true;
  std::string blocking_rule;
  int64_t retry_after_ms = 0;
  int64_t reset_after_ms = 0;
  std::string lease_id;
  int64_t lease_ttl_ms = 0;
  uint64_t expired_leases_evicted = 0;
  InlineVec<RuleEvalResult, 8> rules;

  void Reset() {
    changed = false;
    allowed = true;
    blocking_rule.clear();
    retry_after_ms = 0;
    reset_after_ms = 0;
    lease_id.clear();
    lease_ttl_ms = 0;
    expired_leases_evicted = 0;
    rules.clear();
  }
};

enum class SettleMode : uint8_t {
  kActual = 0,
  kAdjust = 1,
};

struct SettleItem {
  std::string rule_name;
  int64_t value = 0;  // actual cost (kActual) or signed delta (kAdjust)
};

struct SettleItemView {
  std::string_view rule_name;
  int64_t value = 0;  // actual cost (kActual) or signed delta (kAdjust)
};

struct SettleRuleDelta {
  RmString rule_name;
  int64_t delta = 0;  // negative = refunded, positive = extra debited
  int64_t remaining = 0;
  int64_t debt = 0;
};

struct SettleResult {
  bool settled = false;
  std::string_view status;  // "settled", "not_found", "expired"
  uint64_t expired_leases_evicted = 0;
  InlineVec<SettleRuleDelta, 8> adjustments;

  void Reset() {
    settled = false;
    status = {};
    expired_leases_evicted = 0;
    adjustments.clear();
  }
};

struct RuleInfo {
  RuleConfig config;
  int64_t remaining = 0;
  int64_t reset_after_ms = 0;
  int64_t active_slots = 0;
  int64_t debt = 0;
};

struct LimiterLimits {
  uint32_t max_rules = kDefaultMaxRulesPerKey;
  uint32_t max_leases = kDefaultMaxLeasesPerKey;
  int64_t default_lease_ttl_ms = kDefaultLeaseTtlMs;
};

}  // namespace gemini_ratelimit

namespace gemini {
template <typename T>
struct IsTriviallyRelocatable<::gemini_ratelimit::CompactVec<T>> : std::true_type {};
}  // namespace gemini

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::RuleConfig);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::Rule);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::LeaseRuleEntry);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_ratelimit::LeaseRecord);
