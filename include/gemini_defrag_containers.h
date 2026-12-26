#pragma once

// Defrag-native, RMAlloc-backed containers with zero internal self-pointers.
// Every heap allocation owned by these containers can be relocated in-place via
// ValkeyModule_DefragAlloc (through DefragAllocFn) without dangling pointers.
//
// Intended to be included via "gemini_alloc.h" (which provides RMAlloc/RMFree
// and kRmMaxAlign).

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace gemini {

using DefragAllocFn = void* (*)(void* ctx, void* ptr);
using DefragShouldStopFn = bool (*)(void* ctx);

// Trait marking types whose live representation has no internal self-pointers
// and can therefore be bitwise-relocated by ValkeyModule_DefragAlloc.
template <typename T>
struct IsTriviallyRelocatable : std::bool_constant<std::is_trivially_copyable_v<T>> {};

template <typename A, typename B>
struct IsTriviallyRelocatable<std::pair<A, B>>
    : std::bool_constant<IsTriviallyRelocatable<std::remove_cv_t<A>>::value &&
                         IsTriviallyRelocatable<std::remove_cv_t<B>>::value> {};

#define GEMINI_TRIVIALLY_RELOCATABLE(Type)                 \
  namespace gemini {                                       \
  template <>                                              \
  struct IsTriviallyRelocatable<Type> : std::true_type {}; \
  }                                                        \
  static_assert(true)

template <typename T>
concept HasDefragMethod = requires(T& obj, DefragAllocFn fn, void* ctx) {
  { obj.Defrag(fn, ctx) };
};

template <typename T>
struct NeedsDefrag : std::bool_constant<HasDefragMethod<T>> {};

template <typename A, typename B>
struct NeedsDefrag<std::pair<A, B>>
    : std::bool_constant<NeedsDefrag<std::remove_cv_t<A>>::value || NeedsDefrag<std::remove_cv_t<B>>::value> {};

template <typename T>
inline void DefragIfSupported(T& value, DefragAllocFn fn, void* ctx) noexcept {
  if constexpr (HasDefragMethod<T>) {
    value.Defrag(fn, ctx);
  }
}

template <typename A, typename B>
inline void DefragIfSupported(std::pair<A, B>& p, DefragAllocFn fn, void* ctx) noexcept {
  DefragIfSupported(p.first, fn, ctx);
  DefragIfSupported(p.second, fn, ctx);
}

constexpr size_t MaxPowerOfTwoAtMost(size_t limit) noexcept {
  size_t p = 1;
  while (p <= limit / 2) p <<= 1;
  return p;
}

// ---------------------------------------------------------------------------
// DefragString — 24-byte SSO string with zero self-pointers, RMAlloc-backed.
// ---------------------------------------------------------------------------

class DefragString {
 public:
  static constexpr uint32_t kSsoCap = 15;  // 15 chars + NUL = 16 bytes inline
  static constexpr uint32_t kMaxLen = std::numeric_limits<uint32_t>::max() - 1;
  static constexpr size_t npos = std::string_view::npos;

  using value_type = char;
  using size_type = size_t;
  using iterator = char*;
  using const_iterator = const char*;

  DefragString() noexcept : len_(0), cap_(kSsoCap) { inline_buf_[0] = '\0'; }

  DefragString(const char* s) : DefragString() {
    if (s) assign(s, std::strlen(s));
  }

  DefragString(const char* s, size_t n) : DefragString() { assign(s, n); }

  DefragString(std::string_view sv) : DefragString() { assign(sv.data(), sv.size()); }

  explicit DefragString(const std::string& s) : DefragString() { assign(s.data(), s.size()); }

  DefragString(size_t n, char ch) : DefragString() { resize(n, ch); }

  DefragString(const DefragString& o) : DefragString() { assign(o.data(), o.size()); }

  DefragString(DefragString&& o) noexcept : len_(o.len_), cap_(o.cap_) {
    if (o.IsHeap()) {
      heap_ptr_ = o.heap_ptr_;
    } else {
      std::memcpy(inline_buf_, o.inline_buf_, static_cast<size_t>(o.len_) + 1);
    }
    o.len_ = 0;
    o.cap_ = kSsoCap;
    std::memset(o.inline_buf_, 0, 1);
  }

  ~DefragString() noexcept {
    if (IsHeap()) RMFree(heap_ptr_);
  }

  DefragString& operator=(const DefragString& o) {
    if (this != &o) assign(o.data(), o.size());
    return *this;
  }

  DefragString& operator=(DefragString&& o) noexcept {
    if (this != &o) {
      if (IsHeap()) RMFree(heap_ptr_);
      len_ = o.len_;
      cap_ = o.cap_;
      if (o.IsHeap()) {
        heap_ptr_ = o.heap_ptr_;
      } else {
        std::memcpy(inline_buf_, o.inline_buf_, static_cast<size_t>(o.len_) + 1);
      }
      o.len_ = 0;
      o.cap_ = kSsoCap;
      std::memset(o.inline_buf_, 0, 1);
    }
    return *this;
  }

  DefragString& operator=(std::string_view sv) {
    assign(sv.data(), sv.size());
    return *this;
  }

  DefragString& operator=(const char* s) {
    assign(s ? s : "", s ? std::strlen(s) : 0);
    return *this;
  }

  bool IsHeap() const noexcept { return cap_ > kSsoCap; }
  size_t size() const noexcept { return len_; }
  size_t length() const noexcept { return len_; }
  size_t capacity() const noexcept { return cap_; }
  bool empty() const noexcept { return len_ == 0; }
  size_t HeapBytes() const noexcept { return IsHeap() ? static_cast<size_t>(cap_) + 1 : 0; }

  char* data() noexcept { return IsHeap() ? heap_ptr_ : inline_buf_; }
  const char* data() const noexcept { return IsHeap() ? heap_ptr_ : inline_buf_; }
  const char* c_str() const noexcept { return data(); }

  iterator begin() noexcept { return data(); }
  iterator end() noexcept { return data() + len_; }
  const_iterator begin() const noexcept { return data(); }
  const_iterator end() const noexcept { return data() + len_; }
  const_iterator cbegin() const noexcept { return data(); }
  const_iterator cend() const noexcept { return data() + len_; }

  char& operator[](size_t i) noexcept { return data()[i]; }
  const char& operator[](size_t i) const noexcept { return data()[i]; }
  char& front() noexcept { return data()[0]; }
  const char& front() const noexcept { return data()[0]; }
  char& back() noexcept { return data()[len_ - 1]; }
  const char& back() const noexcept { return data()[len_ - 1]; }

  operator std::string_view() const noexcept { return std::string_view(data(), len_); }
  std::string_view View() const noexcept { return std::string_view(data(), len_); }

  void clear() noexcept {
    len_ = 0;
    data()[0] = '\0';
  }

  void reserve(size_t needed) {
    if (needed <= cap_) return;
    if (needed > kMaxLen) std::abort();
    size_t new_cap = cap_;
    while (new_cap < needed) {
      new_cap = (new_cap > kMaxLen / 2) ? kMaxLen : new_cap * 2;
    }
    char* nb = static_cast<char*>(RMAlloc(new_cap + 1));
    if (!nb) std::abort();
    std::memcpy(nb, data(), static_cast<size_t>(len_) + 1);
    if (IsHeap()) RMFree(heap_ptr_);
    heap_ptr_ = nb;
    cap_ = static_cast<uint32_t>(new_cap);
  }

  void shrink_to_fit() {
    if (!IsHeap()) return;
    if (len_ <= kSsoCap) {
      char* old = heap_ptr_;
      std::memcpy(inline_buf_, old, static_cast<size_t>(len_) + 1);
      cap_ = kSsoCap;
      RMFree(old);
    } else if (cap_ > len_) {
      char* nb = static_cast<char*>(RMAlloc(static_cast<size_t>(len_) + 1));
      if (!nb) return;
      std::memcpy(nb, heap_ptr_, static_cast<size_t>(len_) + 1);
      RMFree(heap_ptr_);
      heap_ptr_ = nb;
      cap_ = len_;
    }
  }

  void resize(size_t n, char ch = '\0') {
    if (n > cap_) reserve(n);
    if (n > len_) {
      std::memset(data() + len_, static_cast<unsigned char>(ch), n - len_);
    }
    len_ = static_cast<uint32_t>(n);
    data()[len_] = '\0';
  }

  void assign(const char* s, size_t n) {
    if (n > kMaxLen) std::abort();
    if (n == 0) {
      clear();
      return;
    }
    char* cur = data();
    if (n <= cap_) {
      if (s != cur) std::memmove(cur, s, n);
      len_ = static_cast<uint32_t>(n);
      cur[len_] = '\0';
      return;
    }
    size_t new_cap = cap_;
    while (new_cap < n) {
      new_cap = (new_cap > kMaxLen / 2) ? kMaxLen : new_cap * 2;
    }
    char* nb = static_cast<char*>(RMAlloc(new_cap + 1));
    if (!nb) std::abort();
    std::memcpy(nb, s, n);
    nb[n] = '\0';
    if (IsHeap()) RMFree(heap_ptr_);
    heap_ptr_ = nb;
    len_ = static_cast<uint32_t>(n);
    cap_ = static_cast<uint32_t>(new_cap);
  }

  void assign(std::string_view sv) { assign(sv.data(), sv.size()); }

  void append(const char* s, size_t n) {
    if (n == 0) return;
    if (n > kMaxLen - len_) std::abort();
    const size_t new_len = static_cast<size_t>(len_) + n;
    if (new_len <= cap_) {
      char* cur = data();
      std::memmove(cur + len_, s, n);
      len_ = static_cast<uint32_t>(new_len);
      cur[len_] = '\0';
      return;
    }
    size_t new_cap = cap_;
    while (new_cap < new_len) {
      new_cap = (new_cap > kMaxLen / 2) ? kMaxLen : new_cap * 2;
    }
    char* nb = static_cast<char*>(RMAlloc(new_cap + 1));
    if (!nb) std::abort();
    std::memcpy(nb, data(), len_);
    std::memcpy(nb + len_, s, n);
    nb[new_len] = '\0';
    if (IsHeap()) RMFree(heap_ptr_);
    heap_ptr_ = nb;
    len_ = static_cast<uint32_t>(new_len);
    cap_ = static_cast<uint32_t>(new_cap);
  }

  void append(std::string_view sv) { append(sv.data(), sv.size()); }

  void push_back(char ch) {
    if (len_ == cap_) reserve(static_cast<size_t>(len_) + 1);
    char* cur = data();
    cur[len_++] = ch;
    cur[len_] = '\0';
  }

  DefragString& erase(size_t pos = 0, size_t count = npos) noexcept {
    if (pos >= len_) return *this;
    const size_t n = std::min(count, static_cast<size_t>(len_) - pos);
    if (n > 0) {
      char* cur = data();
      const size_t tail = static_cast<size_t>(len_) - pos - n;
      if (tail > 0) std::memmove(cur + pos, cur + pos + n, tail);
      len_ -= static_cast<uint32_t>(n);
      cur[len_] = '\0';
    }
    return *this;
  }

  void swap(DefragString& o) noexcept {
    DefragString tmp(std::move(o));
    o = std::move(*this);
    *this = std::move(tmp);
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    if (IsHeap() && heap_ptr_ && fn) {
      if (void* np = fn(ctx, heap_ptr_)) {
        heap_ptr_ = static_cast<char*>(np);
      }
    }
  }

  friend bool operator==(const DefragString& a, const DefragString& b) noexcept { return a.View() == b.View(); }
  friend bool operator==(const DefragString& a, std::string_view b) noexcept { return a.View() == b; }
  friend bool operator==(std::string_view a, const DefragString& b) noexcept { return a == b.View(); }
  friend bool operator==(const DefragString& a, const char* b) noexcept { return b && a.View() == b; }
  friend bool operator==(const char* a, const DefragString& b) noexcept { return a && a == b.View(); }
  friend bool operator==(const DefragString& a, const std::string& b) noexcept { return a.View() == b; }
  friend bool operator==(const std::string& a, const DefragString& b) noexcept { return a == b.View(); }

  friend std::strong_ordering operator<=>(const DefragString& a, const DefragString& b) noexcept {
    return a.View() <=> b.View();
  }
  friend std::strong_ordering operator<=>(const DefragString& a, std::string_view b) noexcept { return a.View() <=> b; }
  friend std::strong_ordering operator<=>(std::string_view a, const DefragString& b) noexcept { return a <=> b.View(); }
  friend std::strong_ordering operator<=>(const DefragString& a, const std::string& b) noexcept {
    return a.View() <=> std::string_view(b);
  }
  friend std::strong_ordering operator<=>(const std::string& a, const DefragString& b) noexcept {
    return std::string_view(a) <=> b.View();
  }
  friend std::strong_ordering operator<=>(const DefragString& a, const char* b) noexcept {
    return b ? (a.View() <=> std::string_view(b)) : std::strong_ordering::greater;
  }
  friend std::strong_ordering operator<=>(const char* a, const DefragString& b) noexcept {
    return a ? (std::string_view(a) <=> b.View()) : std::strong_ordering::less;
  }

 private:
  uint32_t len_;
  uint32_t cap_;
  union {
    char inline_buf_[kSsoCap + 1];
    char* heap_ptr_;
  };
};

static_assert(sizeof(DefragString) == 24, "DefragString must stay 24 bytes");
template <>
struct IsTriviallyRelocatable<DefragString> : std::true_type {};

// ---------------------------------------------------------------------------
// DefragVector<T> — Contiguous RMAlloc-backed vector with zero self-pointers.
// ---------------------------------------------------------------------------

template <typename T, size_t InitialCapacity = 4>
class DefragVector {
  static_assert(InitialCapacity > 0 && InitialCapacity <= std::numeric_limits<size_t>::max() / sizeof(T));
  static_assert(alignof(T) <= kRmMaxAlign, "DefragVector does not support over-aligned types");

 public:
  using value_type = T;
  using size_type = size_t;
  using difference_type = ptrdiff_t;
  using reference = T&;
  using const_reference = const T&;
  using iterator = T*;
  using const_iterator = const T*;
  using reverse_iterator = std::reverse_iterator<iterator>;
  using const_reverse_iterator = std::reverse_iterator<const_iterator>;

  DefragVector() noexcept = default;

  explicit DefragVector(size_t count) { resize(count); }

  DefragVector(size_t count, const T& val) {
    reserve(count);
    for (size_t i = 0; i < count; ++i) {
      ::new (static_cast<void*>(data_ + i)) T(val);
    }
    size_ = count;
  }

  DefragVector(std::initializer_list<T> init) {
    reserve(init.size());
    for (const T& v : init) {
      ::new (static_cast<void*>(data_ + size_)) T(v);
      ++size_;
    }
  }

  template <typename InputIt, typename = std::enable_if_t<!std::is_integral_v<InputIt>>>
  DefragVector(InputIt first, InputIt last) {
    assign(first, last);
  }

  DefragVector(const DefragVector& o) {
    if (o.size_ > 0) {
      reserve(o.size_);
      for (size_t i = 0; i < o.size_; ++i) {
        ::new (static_cast<void*>(data_ + i)) T(o.data_[i]);
      }
      size_ = o.size_;
    }
  }

  DefragVector(DefragVector&& o) noexcept : data_(o.data_), size_(o.size_), cap_(o.cap_) {
    o.data_ = nullptr;
    o.size_ = 0;
    o.cap_ = 0;
  }

  ~DefragVector() noexcept {
    DestroyElements();
    if (data_) RMFree(data_);
  }

  DefragVector& operator=(const DefragVector& o) {
    if (this == &o) return *this;
    clear();
    if (o.size_ > cap_) reserve(o.size_);
    for (size_t i = 0; i < o.size_; ++i) {
      ::new (static_cast<void*>(data_ + i)) T(o.data_[i]);
    }
    size_ = o.size_;
    return *this;
  }

  DefragVector& operator=(DefragVector&& o) noexcept {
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
  reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
  reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
  const_reverse_iterator rbegin() const noexcept { return const_reverse_iterator(end()); }
  const_reverse_iterator rend() const noexcept { return const_reverse_iterator(begin()); }

  T& operator[](size_t i) noexcept { return data_[i]; }
  const T& operator[](size_t i) const noexcept { return data_[i]; }
  T& at(size_t i) noexcept {
    if (i >= size_) std::abort();
    return data_[i];
  }
  const T& at(size_t i) const noexcept {
    if (i >= size_) std::abort();
    return data_[i];
  }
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
    Reallocate(GrowCap(n));
  }

  // A caller with a known final length can avoid geometric over-allocation.
  void reserve_exact(size_t n) {
    if (n > cap_) ReallocateExact(GrowCap(n));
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
    Reallocate(size_);
  }

  void resize(size_t n) {
    if (n < size_) {
      for (size_t i = n; i < size_; ++i) data_[i].~T();
      size_ = n;
    } else if (n > size_) {
      if (n > cap_) reserve(n);
      for (size_t i = size_; i < n; ++i) {
        ::new (static_cast<void*>(data_ + i)) T();
      }
      size_ = n;
    }
  }

  void resize(size_t n, const T& val) {
    if (n < size_) {
      for (size_t i = n; i < size_; ++i) data_[i].~T();
      size_ = n;
    } else if (n > size_) {
      T copy = val;
      if (n > cap_) reserve(n);
      for (size_t i = size_; i < n; ++i) {
        ::new (static_cast<void*>(data_ + i)) T(copy);
      }
      size_ = n;
    }
  }

  template <typename InputIt, typename = std::enable_if_t<!std::is_integral_v<InputIt>>>
  void assign(InputIt first, InputIt last) {
    clear();
    if constexpr (std::is_base_of_v<std::random_access_iterator_tag,
                                    typename std::iterator_traits<InputIt>::iterator_category>) {
      reserve(static_cast<size_t>(last - first));
    }
    for (; first != last; ++first) {
      emplace_back(*first);
    }
  }

  void push_back(const T& v) {
    if (size_ == cap_) {
      T copy = v;
      Reallocate(GrowCap(size_ + 1));
      ::new (static_cast<void*>(data_ + size_)) T(std::move(copy));
    } else {
      ::new (static_cast<void*>(data_ + size_)) T(v);
    }
    ++size_;
  }

  void push_back(T&& v) {
    if (size_ == cap_) {
      T moved = std::move(v);
      Reallocate(GrowCap(size_ + 1));
      ::new (static_cast<void*>(data_ + size_)) T(std::move(moved));
    } else {
      ::new (static_cast<void*>(data_ + size_)) T(std::move(v));
    }
    ++size_;
  }

  template <typename... Args>
  T& emplace_back(Args&&... args) {
    if (size_ == cap_) {
      T elem(std::forward<Args>(args)...);
      Reallocate(GrowCap(size_ + 1));
      ::new (static_cast<void*>(data_ + size_)) T(std::move(elem));
    } else {
      ::new (static_cast<void*>(data_ + size_)) T(std::forward<Args>(args)...);
    }
    return data_[size_++];
  }

  void pop_back() noexcept {
    --size_;
    data_[size_].~T();
  }

  iterator insert(const_iterator pos, const T& v) { return insert(pos, T(v)); }

  iterator insert(const_iterator pos, T&& v) {
    const size_t idx = static_cast<size_t>(pos - data_);
    T val = std::move(v);
    if (size_ == cap_) Reallocate(GrowCap(size_ + 1));
    if (idx == size_) {
      ::new (static_cast<void*>(data_ + size_)) T(std::move(val));
    } else {
      ::new (static_cast<void*>(data_ + size_)) T(std::move(data_[size_ - 1]));
      for (size_t i = size_ - 1; i > idx; --i) {
        data_[i] = std::move(data_[i - 1]);
      }
      data_[idx] = std::move(val);
    }
    ++size_;
    return data_ + idx;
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

  void swap(DefragVector& o) noexcept {
    std::swap(data_, o.data_);
    std::swap(size_, o.size_);
    std::swap(cap_, o.cap_);
  }

  void DefragBuffer(DefragAllocFn fn, void* ctx) noexcept {
    static_assert(IsTriviallyRelocatable<T>::value, "DefragVector::Defrag requires trivially relocatable element type");
    if (data_ && fn) {
      if (void* np = fn(ctx, data_)) {
        data_ = static_cast<T*>(np);
      }
    }
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    static_assert(IsTriviallyRelocatable<T>::value, "DefragVector::Defrag requires trivially relocatable element type");
    if (!fn) return;
    if constexpr (NeedsDefrag<T>::value) {
      for (size_t i = 0; i < size_; ++i) DefragIfSupported(data_[i], fn, ctx);
    }
    DefragBuffer(fn, ctx);
  }

  bool operator==(const DefragVector& o) const { return size_ == o.size_ && std::equal(begin(), end(), o.begin()); }
  bool operator!=(const DefragVector& o) const { return !(*this == o); }

 private:
  static size_t GrowCap(size_t needed) {
    constexpr size_t kMaxElems = std::numeric_limits<size_t>::max() / sizeof(T);
    if (needed > kMaxElems) std::abort();
    return needed;
  }

  void DestroyElements() noexcept {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      for (size_t i = 0; i < size_; ++i) data_[i].~T();
    }
  }

  void Reallocate(size_t min_cap) {
    constexpr size_t kMaxElems = std::numeric_limits<size_t>::max() / sizeof(T);
    size_t new_cap = cap_;
    if (new_cap == 0) {
      new_cap = std::max(min_cap, InitialCapacity);
    } else if (min_cap < cap_) {
      new_cap = min_cap;
    } else {
      while (new_cap < min_cap) {
        new_cap = (new_cap > kMaxElems / 2) ? kMaxElems : new_cap * 2;
      }
    }
    ReallocateExact(new_cap);
  }

  void ReallocateExact(size_t new_cap) {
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

template <typename T, size_t N>
struct IsTriviallyRelocatable<DefragVector<T, N>> : std::true_type {};

template <typename T, size_t N, typename Pred>
inline size_t EraseIf(DefragVector<T, N>& vec, Pred pred) {
  auto it = std::remove_if(vec.begin(), vec.end(), pred);
  size_t removed = static_cast<size_t>(vec.end() - it);
  vec.erase(it, vec.end());
  return removed;
}

// ---------------------------------------------------------------------------
// DefragHashMap<K, V, Hash, Eq> — Flat open-addressing hash map with H2 tags
// and iterator-safe tombstone deletion. Zero self-pointers, RMAlloc-backed.
// ---------------------------------------------------------------------------

template <typename K, typename V, typename Hash = std::hash<K>, typename Eq = std::equal_to<K>>
class DefragHashMap {
  // Stored as pair<K, V> (rather than pair<const K, V>) so internal rehash moves
  // and key-buffer defrag stay UB-free without const_cast; callers must not mutate it->first.
  using Entry = std::pair<K, V>;
  static_assert(alignof(Entry) <= kRmMaxAlign, "DefragHashMap does not support over-aligned entries");

  static constexpr uint8_t kEmpty = 0x00;
  static constexpr uint8_t kTombstone = 0x01;
  static constexpr uint8_t kOccupiedBit = 0x80;
  static constexpr size_t kMaxCap = MaxPowerOfTwoAtMost(std::numeric_limits<size_t>::max() / sizeof(Entry));

  static bool IsOccupied(uint8_t c) noexcept { return (c & kOccupiedBit) != 0; }
  static uint8_t MakeTag(size_t h) noexcept { return static_cast<uint8_t>(kOccupiedBit | ((h >> 57) & 0x7FU)); }
  template <typename KeyLike>
  static size_t HashKey(const KeyLike& key) noexcept {
    size_t h = Hash{}(key);
    if constexpr (std::is_same_v<Hash, std::hash<K>> && std::is_integral_v<K>) {
      h *= 11400714819323198485ULL;
    }
    return h;
  }
  static constexpr size_t MaxLoadForCap(size_t cap) noexcept { return (cap / 4) * 3; }

 public:
  using key_type = K;
  using mapped_type = V;
  using value_type = Entry;

  template <bool IsConst>
  class Iter {
    friend class DefragHashMap;
    using MapPtr = std::conditional_t<IsConst, const DefragHashMap*, DefragHashMap*>;

   public:
    using iterator_category = std::forward_iterator_tag;
    using difference_type = ptrdiff_t;
    using value_type = std::conditional_t<IsConst, const Entry, Entry>;
    using pointer = value_type*;
    using reference = value_type&;

    Iter() noexcept = default;
    Iter(MapPtr m, size_t idx) noexcept : map_(m), idx_(idx) { SkipEmpty(); }

    template <bool OtherConst, typename = std::enable_if_t<IsConst && !OtherConst>>
    Iter(const Iter<OtherConst>& o) noexcept : map_(o.map_), idx_(o.idx_) {}

    reference operator*() const noexcept { return map_->entries_[idx_]; }
    pointer operator->() const noexcept { return &map_->entries_[idx_]; }

    Iter& operator++() noexcept {
      ++idx_;
      SkipEmpty();
      return *this;
    }
    Iter operator++(int) noexcept {
      Iter tmp = *this;
      ++(*this);
      return tmp;
    }

    friend bool operator==(const Iter& a, const Iter& b) noexcept { return a.map_ == b.map_ && a.idx_ == b.idx_; }
    friend bool operator!=(const Iter& a, const Iter& b) noexcept { return !(a == b); }

   private:
    void SkipEmpty() noexcept {
      if (!map_) return;
      while (idx_ < map_->cap_ && !IsOccupied(map_->ctrl_[idx_])) ++idx_;
    }

    MapPtr map_ = nullptr;
    size_t idx_ = 0;
  };

  using iterator = Iter<false>;
  using const_iterator = Iter<true>;

  DefragHashMap() noexcept = default;

  DefragHashMap(const DefragHashMap& o) {
    if (o.size_ > 0) {
      reserve(o.size_);
      for (size_t i = 0; i < o.cap_; ++i) {
        if (IsOccupied(o.ctrl_[i])) emplace(o.entries_[i].first, o.entries_[i].second);
      }
    }
  }

  DefragHashMap(DefragHashMap&& o) noexcept
      : ctrl_(o.ctrl_), entries_(o.entries_), cap_(o.cap_), size_(o.size_), tombstones_(o.tombstones_) {
    o.ctrl_ = nullptr;
    o.entries_ = nullptr;
    o.cap_ = 0;
    o.size_ = 0;
    o.tombstones_ = 0;
  }

  ~DefragHashMap() noexcept { FreeAll(); }

  DefragHashMap& operator=(const DefragHashMap& o) {
    if (this == &o) return *this;
    clear();
    if (o.size_ > 0) {
      reserve(o.size_);
      for (size_t i = 0; i < o.cap_; ++i) {
        if (IsOccupied(o.ctrl_[i])) emplace(o.entries_[i].first, o.entries_[i].second);
      }
    }
    return *this;
  }

  DefragHashMap& operator=(DefragHashMap&& o) noexcept {
    if (this != &o) {
      FreeAll();
      ctrl_ = o.ctrl_;
      entries_ = o.entries_;
      cap_ = o.cap_;
      size_ = o.size_;
      tombstones_ = o.tombstones_;
      o.ctrl_ = nullptr;
      o.entries_ = nullptr;
      o.cap_ = 0;
      o.size_ = 0;
      o.tombstones_ = 0;
    }
    return *this;
  }

  size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }
  size_t bucket_count() const noexcept { return cap_; }
  size_t HeapBytes() const noexcept { return cap_ == 0 ? 0 : cap_ * (sizeof(uint8_t) + sizeof(Entry)); }

  iterator begin() noexcept { return iterator(this, 0); }
  iterator end() noexcept { return iterator(this, cap_); }
  const_iterator begin() const noexcept { return const_iterator(this, 0); }
  const_iterator end() const noexcept { return const_iterator(this, cap_); }
  const_iterator cbegin() const noexcept { return const_iterator(this, 0); }
  const_iterator cend() const noexcept { return const_iterator(this, cap_); }

  void clear() noexcept {
    if (cap_ == 0) return;
    for (size_t i = 0; i < cap_; ++i) {
      if (IsOccupied(ctrl_[i])) entries_[i].~Entry();
    }
    std::memset(ctrl_, kEmpty, cap_);
    size_ = 0;
    tombstones_ = 0;
  }

  void reserve(size_t count) {
    if (count == 0) return;
    if (count >= MaxLoadForCap(kMaxCap)) std::abort();
    size_t needed = 8;
    while (count >= MaxLoadForCap(needed)) {
      needed <<= 1;
    }
    if (needed > cap_) Rehash(needed);
  }

  template <typename KeyLike>
  iterator find(const KeyLike& key) noexcept {
    if (size_ == 0) return end();
    size_t idx = FindSlot(key);
    return idx == cap_ ? end() : iterator(this, idx);
  }

  template <typename KeyLike>
  const_iterator find(const KeyLike& key) const noexcept {
    if (size_ == 0) return end();
    size_t idx = FindSlot(key);
    return idx == cap_ ? end() : const_iterator(this, idx);
  }

  template <typename KeyLike>
  size_t count(const KeyLike& key) const noexcept {
    return find(key) != end() ? 1 : 0;
  }

  template <typename KeyLike>
  bool contains(const KeyLike& key) const noexcept {
    return find(key) != end();
  }

  template <typename KeyLike>
  V& at(const KeyLike& key) noexcept {
    auto it = find(key);
    if (it == end()) std::abort();
    return it->second;
  }

  template <typename KeyLike>
  const V& at(const KeyLike& key) const noexcept {
    auto it = find(key);
    if (it == end()) std::abort();
    return it->second;
  }

  template <typename KeyArg, typename... VArgs>
  std::pair<iterator, bool> try_emplace(KeyArg&& key, VArgs&&... vargs) {
    if (cap_ > 0) {
      size_t existing = FindSlot(key);
      if (existing != cap_) return {iterator(this, existing), false};
    }
    if (NeedsGrow()) {
      Entry staged(std::piecewise_construct, std::forward_as_tuple(std::forward<KeyArg>(key)),
                   std::forward_as_tuple(std::forward<VArgs>(vargs)...));
      MaybeGrow();
      return InsertUniqueEntry(std::move(staged));
    }
    const size_t h = HashKey(key);
    const uint8_t tag = MakeTag(h);
    const size_t mask = cap_ - 1;
    size_t idx = h & mask;
    size_t first_tomb = cap_;
    while (true) {
      uint8_t c = ctrl_[idx];
      if (c == kEmpty) {
        size_t dst = (first_tomb != cap_) ? first_tomb : idx;
        if (first_tomb != cap_) --tombstones_;
        ::new (static_cast<void*>(&entries_[dst]))
            Entry(std::piecewise_construct, std::forward_as_tuple(std::forward<KeyArg>(key)),
                  std::forward_as_tuple(std::forward<VArgs>(vargs)...));
        ctrl_[dst] = tag;
        ++size_;
        return {iterator(this, dst), true};
      }
      if (c == kTombstone && first_tomb == cap_) first_tomb = idx;
      idx = (idx + 1) & mask;
    }
  }

  template <typename KeyArg, typename ValArg>
  std::pair<iterator, bool> emplace(KeyArg&& key, ValArg&& val) {
    return try_emplace(std::forward<KeyArg>(key), std::forward<ValArg>(val));
  }

  template <typename KeyArg, typename ValArg>
  std::pair<iterator, bool> insert_or_assign(KeyArg&& key, ValArg&& val) {
    auto [it, inserted] = try_emplace(std::forward<KeyArg>(key), std::forward<ValArg>(val));
    if (!inserted) it->second = std::forward<ValArg>(val);
    return {it, inserted};
  }

  std::pair<iterator, bool> insert(const Entry& e) { return try_emplace(e.first, e.second); }
  std::pair<iterator, bool> insert(Entry&& e) { return try_emplace(std::move(e.first), std::move(e.second)); }

  V& operator[](const K& key) { return try_emplace(key).first->second; }
  V& operator[](K&& key) { return try_emplace(std::move(key)).first->second; }

  iterator erase(iterator pos) noexcept { return erase(const_iterator(pos)); }

  iterator erase(const_iterator pos) noexcept {
    size_t idx = pos.idx_;
    if (idx >= cap_ || !IsOccupied(ctrl_[idx])) return end();
    entries_[idx].~Entry();
    ctrl_[idx] = kTombstone;
    --size_;
    ++tombstones_;
    return iterator(this, idx + 1);
  }

  template <typename KeyLike, typename = std::enable_if_t<!std::is_same_v<std::decay_t<KeyLike>, iterator> &&
                                                          !std::is_same_v<std::decay_t<KeyLike>, const_iterator>>>
  size_t erase(const KeyLike& key) noexcept {
    auto it = find(key);
    if (it == end()) return 0;
    erase(it);
    return 1;
  }

  void swap(DefragHashMap& o) noexcept {
    std::swap(ctrl_, o.ctrl_);
    std::swap(entries_, o.entries_);
    std::swap(cap_, o.cap_);
    std::swap(size_, o.size_);
    std::swap(tombstones_, o.tombstones_);
  }

  void DefragBuffers(DefragAllocFn fn, void* ctx) noexcept {
    static_assert(IsTriviallyRelocatable<Entry>::value,
                  "DefragHashMap::Defrag requires trivially relocatable key/value types");
    if (!fn || cap_ == 0) return;
    if (void* np = fn(ctx, ctrl_)) ctrl_ = static_cast<uint8_t*>(np);
    if (void* np = fn(ctx, entries_)) entries_ = static_cast<Entry*>(np);
  }

  bool DefragStep(DefragAllocFn fn, DefragShouldStopFn should_stop, void* ctx, size_t* idx_inout,
                  size_t check_interval = 256) noexcept {
    static_assert(IsTriviallyRelocatable<Entry>::value,
                  "DefragHashMap::Defrag requires trivially relocatable key/value types");
    if (!fn || cap_ == 0) {
      if (idx_inout) *idx_inout = 0;
      return true;
    }
    size_t i = idx_inout ? *idx_inout : 0;
    if constexpr (NeedsDefrag<Entry>::value) {
      size_t work = 0;
      for (; i < cap_; ++i) {
        if (IsOccupied(ctrl_[i])) DefragIfSupported(entries_[i], fn, ctx);
        if (++work >= check_interval) {
          work = 0;
          if (should_stop && should_stop(ctx)) {
            if (idx_inout) *idx_inout = i + 1;
            return false;
          }
        }
      }
    }
    DefragBuffers(fn, ctx);
    if (idx_inout) *idx_inout = 0;
    return true;
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    size_t idx = 0;
    DefragStep(fn, nullptr, ctx, &idx);
  }

 private:
  bool NeedsGrow() const noexcept { return cap_ == 0 || size_ + tombstones_ + 1 >= MaxLoadForCap(cap_); }

  std::pair<iterator, bool> InsertUniqueEntry(Entry&& entry) {
    const size_t h = HashKey(entry.first);
    const uint8_t tag = MakeTag(h);
    const size_t mask = cap_ - 1;
    size_t idx = h & mask;
    size_t first_tomb = cap_;
    while (true) {
      uint8_t c = ctrl_[idx];
      if (c == kEmpty) {
        size_t dst = (first_tomb != cap_) ? first_tomb : idx;
        if (first_tomb != cap_) --tombstones_;
        ::new (static_cast<void*>(&entries_[dst])) Entry(std::move(entry));
        ctrl_[dst] = tag;
        ++size_;
        return {iterator(this, dst), true};
      }
      if (c == kTombstone && first_tomb == cap_) first_tomb = idx;
      idx = (idx + 1) & mask;
    }
  }

  template <typename KeyLike>
  size_t FindSlot(const KeyLike& key) const noexcept {
    const size_t h = HashKey(key);
    const uint8_t tag = MakeTag(h);
    const size_t mask = cap_ - 1;
    size_t idx = h & mask;
    while (true) {
      uint8_t c = ctrl_[idx];
      if (c == kEmpty) return cap_;
      if (c == tag && Eq{}(entries_[idx].first, key)) return idx;
      idx = (idx + 1) & mask;
    }
  }

  void MaybeGrow() {
    if (cap_ == 0) {
      Rehash(8);
      return;
    }
    if (size_ + tombstones_ + 1 >= MaxLoadForCap(cap_)) {
      if (size_ * 2 < cap_) {
        Rehash(cap_);  // Clear tombstones without growing
      } else {
        if (cap_ > kMaxCap / 2) std::abort();
        Rehash(cap_ * 2);
      }
    }
  }

  void Rehash(size_t new_cap) {
    if (new_cap == 0 || new_cap > kMaxCap) std::abort();
    uint8_t* new_ctrl = static_cast<uint8_t*>(RMAlloc(new_cap));
    if (!new_ctrl) std::abort();
    std::memset(new_ctrl, kEmpty, new_cap);
    Entry* new_entries = static_cast<Entry*>(RMAlloc(new_cap * sizeof(Entry)));
    if (!new_entries) {
      RMFree(new_ctrl);
      std::abort();
    }
    const size_t mask = new_cap - 1;
    for (size_t i = 0; i < cap_; ++i) {
      if (!IsOccupied(ctrl_[i])) continue;
      const size_t h = HashKey(entries_[i].first);
      const uint8_t tag = MakeTag(h);
      size_t idx = h & mask;
      while (new_ctrl[idx] != kEmpty) idx = (idx + 1) & mask;
      ::new (static_cast<void*>(&new_entries[idx])) Entry(std::move(entries_[i]));
      entries_[i].~Entry();
      new_ctrl[idx] = tag;
    }
    if (ctrl_) RMFree(ctrl_);
    if (entries_) RMFree(entries_);
    ctrl_ = new_ctrl;
    entries_ = new_entries;
    cap_ = new_cap;
    tombstones_ = 0;
  }

  void FreeAll() noexcept {
    if (cap_ == 0) return;
    for (size_t i = 0; i < cap_; ++i) {
      if (IsOccupied(ctrl_[i])) entries_[i].~Entry();
    }
    RMFree(ctrl_);
    RMFree(entries_);
    ctrl_ = nullptr;
    entries_ = nullptr;
    cap_ = 0;
    size_ = 0;
    tombstones_ = 0;
  }

  uint8_t* ctrl_ = nullptr;
  Entry* entries_ = nullptr;
  size_t cap_ = 0;
  size_t size_ = 0;
  size_t tombstones_ = 0;
};

template <typename K, typename V, typename H, typename E>
struct IsTriviallyRelocatable<DefragHashMap<K, V, H, E>> : std::true_type {};

// ---------------------------------------------------------------------------
// DefragHashSet<K, Hash, Eq> — Flat open-addressing hash set.
// ---------------------------------------------------------------------------

template <typename K, typename Hash = std::hash<K>, typename Eq = std::equal_to<K>>
class DefragHashSet {
  static_assert(alignof(K) <= kRmMaxAlign, "DefragHashSet does not support over-aligned keys");

  static constexpr uint8_t kEmpty = 0x00;
  static constexpr uint8_t kTombstone = 0x01;
  static constexpr uint8_t kOccupiedBit = 0x80;
  static constexpr size_t kMaxCap = MaxPowerOfTwoAtMost(std::numeric_limits<size_t>::max() / sizeof(K));

  static bool IsOccupied(uint8_t c) noexcept { return (c & kOccupiedBit) != 0; }
  static uint8_t MakeTag(size_t h) noexcept { return static_cast<uint8_t>(kOccupiedBit | ((h >> 57) & 0x7FU)); }
  template <typename KeyLike>
  static size_t HashKey(const KeyLike& key) noexcept {
    size_t h = Hash{}(key);
    if constexpr (std::is_same_v<Hash, std::hash<K>> && std::is_integral_v<K>) {
      h *= 11400714819323198485ULL;
    }
    return h;
  }
  static constexpr size_t MaxLoadForCap(size_t cap) noexcept { return (cap / 4) * 3; }

 public:
  using key_type = K;
  using value_type = K;

  class ConstIter {
    friend class DefragHashSet;

   public:
    using iterator_category = std::forward_iterator_tag;
    using difference_type = ptrdiff_t;
    using value_type = const K;
    using pointer = const K*;
    using reference = const K&;

    ConstIter() noexcept = default;
    ConstIter(const DefragHashSet* s, size_t idx) noexcept : set_(s), idx_(idx) { SkipEmpty(); }

    reference operator*() const noexcept { return set_->keys_[idx_]; }
    pointer operator->() const noexcept { return &set_->keys_[idx_]; }
    ConstIter& operator++() noexcept {
      ++idx_;
      SkipEmpty();
      return *this;
    }
    ConstIter operator++(int) noexcept {
      ConstIter tmp = *this;
      ++(*this);
      return tmp;
    }
    friend bool operator==(const ConstIter& a, const ConstIter& b) noexcept {
      return a.set_ == b.set_ && a.idx_ == b.idx_;
    }
    friend bool operator!=(const ConstIter& a, const ConstIter& b) noexcept { return !(a == b); }

   private:
    void SkipEmpty() noexcept {
      if (!set_) return;
      while (idx_ < set_->cap_ && !IsOccupied(set_->ctrl_[idx_])) ++idx_;
    }

    const DefragHashSet* set_ = nullptr;
    size_t idx_ = 0;
  };

  using iterator = ConstIter;
  using const_iterator = ConstIter;

  DefragHashSet() noexcept = default;

  DefragHashSet(const DefragHashSet& o) {
    if (o.size_ > 0) {
      reserve(o.size_);
      for (size_t i = 0; i < o.cap_; ++i) {
        if (IsOccupied(o.ctrl_[i])) insert(o.keys_[i]);
      }
    }
  }

  DefragHashSet(DefragHashSet&& o) noexcept
      : ctrl_(o.ctrl_), keys_(o.keys_), cap_(o.cap_), size_(o.size_), tombstones_(o.tombstones_) {
    o.ctrl_ = nullptr;
    o.keys_ = nullptr;
    o.cap_ = 0;
    o.size_ = 0;
    o.tombstones_ = 0;
  }

  ~DefragHashSet() noexcept { FreeAll(); }

  DefragHashSet& operator=(const DefragHashSet& o) {
    if (this == &o) return *this;
    clear();
    if (o.size_ > 0) {
      reserve(o.size_);
      for (size_t i = 0; i < o.cap_; ++i) {
        if (IsOccupied(o.ctrl_[i])) insert(o.keys_[i]);
      }
    }
    return *this;
  }

  DefragHashSet& operator=(DefragHashSet&& o) noexcept {
    if (this != &o) {
      FreeAll();
      ctrl_ = o.ctrl_;
      keys_ = o.keys_;
      cap_ = o.cap_;
      size_ = o.size_;
      tombstones_ = o.tombstones_;
      o.ctrl_ = nullptr;
      o.keys_ = nullptr;
      o.cap_ = 0;
      o.size_ = 0;
      o.tombstones_ = 0;
    }
    return *this;
  }

  size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }
  size_t bucket_count() const noexcept { return cap_; }
  size_t HeapBytes() const noexcept { return cap_ == 0 ? 0 : cap_ * (sizeof(uint8_t) + sizeof(K)); }

  const_iterator begin() const noexcept { return const_iterator(this, 0); }
  const_iterator end() const noexcept { return const_iterator(this, cap_); }
  const_iterator cbegin() const noexcept { return const_iterator(this, 0); }
  const_iterator cend() const noexcept { return const_iterator(this, cap_); }

  void clear() noexcept {
    if (cap_ == 0) return;
    for (size_t i = 0; i < cap_; ++i) {
      if (IsOccupied(ctrl_[i])) keys_[i].~K();
    }
    std::memset(ctrl_, kEmpty, cap_);
    size_ = 0;
    tombstones_ = 0;
  }

  void reserve(size_t count) {
    if (count == 0) return;
    if (count >= MaxLoadForCap(kMaxCap)) std::abort();
    size_t needed = 8;
    while (count >= MaxLoadForCap(needed)) {
      needed <<= 1;
    }
    if (needed > cap_) Rehash(needed);
  }

  template <typename KeyLike>
  const_iterator find(const KeyLike& key) const noexcept {
    if (size_ == 0) return end();
    size_t idx = FindSlot(key);
    return idx == cap_ ? end() : const_iterator(this, idx);
  }

  template <typename KeyLike>
  size_t count(const KeyLike& key) const noexcept {
    return find(key) != end() ? 1 : 0;
  }

  template <typename KeyLike>
  bool contains(const KeyLike& key) const noexcept {
    return find(key) != end();
  }

  template <typename KeyArg>
  std::pair<const_iterator, bool> insert(KeyArg&& key) {
    if (cap_ > 0) {
      size_t existing = FindSlot(key);
      if (existing != cap_) return {const_iterator(this, existing), false};
    }
    if (NeedsGrow()) {
      K staged(std::forward<KeyArg>(key));
      MaybeGrow();
      return InsertUniqueKey(std::move(staged));
    }
    const size_t h = HashKey(key);
    const uint8_t tag = MakeTag(h);
    const size_t mask = cap_ - 1;
    size_t idx = h & mask;
    size_t first_tomb = cap_;
    while (true) {
      uint8_t c = ctrl_[idx];
      if (c == kEmpty) {
        size_t dst = (first_tomb != cap_) ? first_tomb : idx;
        if (first_tomb != cap_) --tombstones_;
        ::new (static_cast<void*>(&keys_[dst])) K(std::forward<KeyArg>(key));
        ctrl_[dst] = tag;
        ++size_;
        return {const_iterator(this, dst), true};
      }
      if (c == kTombstone && first_tomb == cap_) first_tomb = idx;
      idx = (idx + 1) & mask;
    }
  }

  template <typename KeyLike>
  size_t erase(const KeyLike& key) noexcept {
    if (size_ == 0) return 0;
    size_t idx = FindSlot(key);
    if (idx == cap_) return 0;
    keys_[idx].~K();
    ctrl_[idx] = kTombstone;
    --size_;
    ++tombstones_;
    return 1;
  }

  void swap(DefragHashSet& o) noexcept {
    std::swap(ctrl_, o.ctrl_);
    std::swap(keys_, o.keys_);
    std::swap(cap_, o.cap_);
    std::swap(size_, o.size_);
    std::swap(tombstones_, o.tombstones_);
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    static_assert(IsTriviallyRelocatable<K>::value, "DefragHashSet::Defrag requires trivially relocatable key type");
    if (!fn || cap_ == 0) return;
    for (size_t i = 0; i < cap_; ++i) {
      if (IsOccupied(ctrl_[i])) DefragIfSupported(keys_[i], fn, ctx);
    }
    if (void* np = fn(ctx, ctrl_)) ctrl_ = static_cast<uint8_t*>(np);
    if (void* np = fn(ctx, keys_)) keys_ = static_cast<K*>(np);
  }

 private:
  bool NeedsGrow() const noexcept { return cap_ == 0 || size_ + tombstones_ + 1 >= MaxLoadForCap(cap_); }

  std::pair<const_iterator, bool> InsertUniqueKey(K&& key) {
    const size_t h = HashKey(key);
    const uint8_t tag = MakeTag(h);
    const size_t mask = cap_ - 1;
    size_t idx = h & mask;
    size_t first_tomb = cap_;
    while (true) {
      uint8_t c = ctrl_[idx];
      if (c == kEmpty) {
        size_t dst = (first_tomb != cap_) ? first_tomb : idx;
        if (first_tomb != cap_) --tombstones_;
        ::new (static_cast<void*>(&keys_[dst])) K(std::move(key));
        ctrl_[dst] = tag;
        ++size_;
        return {const_iterator(this, dst), true};
      }
      if (c == kTombstone && first_tomb == cap_) first_tomb = idx;
      idx = (idx + 1) & mask;
    }
  }

  template <typename KeyLike>
  size_t FindSlot(const KeyLike& key) const noexcept {
    const size_t h = HashKey(key);
    const uint8_t tag = MakeTag(h);
    const size_t mask = cap_ - 1;
    size_t idx = h & mask;
    while (true) {
      uint8_t c = ctrl_[idx];
      if (c == kEmpty) return cap_;
      if (c == tag && Eq{}(keys_[idx], key)) return idx;
      idx = (idx + 1) & mask;
    }
  }

  void MaybeGrow() {
    if (cap_ == 0) {
      Rehash(8);
      return;
    }
    if (size_ + tombstones_ + 1 >= MaxLoadForCap(cap_)) {
      if (size_ * 2 < cap_) {
        Rehash(cap_);
      } else {
        if (cap_ > kMaxCap / 2) std::abort();
        Rehash(cap_ * 2);
      }
    }
  }

  void Rehash(size_t new_cap) {
    if (new_cap == 0 || new_cap > kMaxCap) std::abort();
    uint8_t* new_ctrl = static_cast<uint8_t*>(RMAlloc(new_cap));
    if (!new_ctrl) std::abort();
    std::memset(new_ctrl, kEmpty, new_cap);
    K* new_keys = static_cast<K*>(RMAlloc(new_cap * sizeof(K)));
    if (!new_keys) {
      RMFree(new_ctrl);
      std::abort();
    }
    const size_t mask = new_cap - 1;
    for (size_t i = 0; i < cap_; ++i) {
      if (!IsOccupied(ctrl_[i])) continue;
      const size_t h = HashKey(keys_[i]);
      const uint8_t tag = MakeTag(h);
      size_t idx = h & mask;
      while (new_ctrl[idx] != kEmpty) idx = (idx + 1) & mask;
      ::new (static_cast<void*>(&new_keys[idx])) K(std::move(keys_[i]));
      keys_[i].~K();
      new_ctrl[idx] = tag;
    }
    if (ctrl_) RMFree(ctrl_);
    if (keys_) RMFree(keys_);
    ctrl_ = new_ctrl;
    keys_ = new_keys;
    cap_ = new_cap;
    tombstones_ = 0;
  }

  void FreeAll() noexcept {
    if (cap_ == 0) return;
    for (size_t i = 0; i < cap_; ++i) {
      if (IsOccupied(ctrl_[i])) keys_[i].~K();
    }
    RMFree(ctrl_);
    RMFree(keys_);
    ctrl_ = nullptr;
    keys_ = nullptr;
    cap_ = 0;
    size_ = 0;
    tombstones_ = 0;
  }

  uint8_t* ctrl_ = nullptr;
  K* keys_ = nullptr;
  size_t cap_ = 0;
  size_t size_ = 0;
  size_t tombstones_ = 0;
};

template <typename K, typename H, typename E>
struct IsTriviallyRelocatable<DefragHashSet<K, H, E>> : std::true_type {};

// ---------------------------------------------------------------------------
// DefragBTreeMap<K, V, Cmp> — Parent-pointer-free ordered B-Tree map.
// Every node has a single owner pointer (root_ or parent->children[i]), so
// Defrag(fn, ctx) relocates every node and value buffer with zero fixups.
// ---------------------------------------------------------------------------

template <typename K, typename V, typename Cmp = std::less<>>
class DefragBTreeMap {
  // Stored as pair<K, V> (rather than pair<const K, V>) so internal B-Tree shifts,
  // splits, merges, and key-buffer defrag stay UB-free without const_cast; callers must not mutate it->first.
  using Entry = std::pair<K, V>;
  static_assert(alignof(Entry) <= kRmMaxAlign, "DefragBTreeMap does not support over-aligned entries");

  static constexpr uint16_t kMinKeys = 7;
  static constexpr uint16_t kMaxKeys = 2 * kMinKeys + 1;  // 15
  static constexpr uint16_t kMaxChildren = kMaxKeys + 1;  // 16
  static constexpr uint8_t kMaxDepth = 16;                // 8^16 >> 2^48 entries

  struct LeafNode {
    uint16_t count = 0;
    bool leaf = true;
    alignas(Entry) unsigned char slots[kMaxKeys][sizeof(Entry)];

    Entry& At(uint16_t i) noexcept { return *std::launder(reinterpret_cast<Entry*>(slots[i])); }
    const Entry& At(uint16_t i) const noexcept { return *std::launder(reinterpret_cast<const Entry*>(slots[i])); }
  };

  struct InternalNode : LeafNode {
    LeafNode* children[kMaxChildren]{};
  };

  static_assert(alignof(LeafNode) <= kRmMaxAlign, "LeafNode alignment exceeds kRmMaxAlign");
  static_assert(alignof(InternalNode) <= kRmMaxAlign, "InternalNode alignment exceeds kRmMaxAlign");

  static LeafNode* AllocLeaf() {
    void* p = RMAlloc(sizeof(LeafNode));
    if (!p) std::abort();
    return ::new (p) LeafNode();
  }

  static InternalNode* AllocInternal() {
    void* p = RMAlloc(sizeof(InternalNode));
    if (!p) std::abort();
    auto* n = ::new (p) InternalNode();
    n->leaf = false;
    return n;
  }

  static InternalNode* AsInternal(LeafNode* n) noexcept { return static_cast<InternalNode*>(n); }
  static const InternalNode* AsInternal(const LeafNode* n) noexcept { return static_cast<const InternalNode*>(n); }

  template <typename KeyLike>
  static uint16_t LowerBoundInNode(const LeafNode* n, const KeyLike& key) {
    uint16_t lo = 0;
    uint16_t hi = n->count;
    Cmp cmp;
    while (lo < hi) {
      uint16_t mid = static_cast<uint16_t>(lo + (hi - lo) / 2);
      if (cmp(n->At(mid).first, key)) {
        lo = static_cast<uint16_t>(mid + 1);
      } else {
        hi = mid;
      }
    }
    return lo;
  }

  template <typename KeyLike>
  static uint16_t UpperBoundInNode(const LeafNode* n, const KeyLike& key) {
    uint16_t lo = 0;
    uint16_t hi = n->count;
    Cmp cmp;
    while (lo < hi) {
      uint16_t mid = static_cast<uint16_t>(lo + (hi - lo) / 2);
      if (!cmp(key, n->At(mid).first)) {
        lo = static_cast<uint16_t>(mid + 1);
      } else {
        hi = mid;
      }
    }
    return lo;
  }

  template <typename KeyLike>
  static bool KeysEqual(const K& a, const KeyLike& b) {
    Cmp cmp;
    return !cmp(a, b) && !cmp(b, a);
  }

  static void InsertEntryAt(LeafNode* n, uint16_t idx, Entry&& entry) {
    if (idx < n->count) {
      ::new (static_cast<void*>(n->slots[n->count])) Entry(std::move(n->At(n->count - 1)));
      for (uint16_t i = n->count - 1; i > idx; --i) {
        n->At(i) = std::move(n->At(i - 1));
      }
      n->At(idx) = std::move(entry);
    } else {
      ::new (static_cast<void*>(n->slots[idx])) Entry(std::move(entry));
    }
    ++n->count;
  }

  static void RemoveEntryAt(LeafNode* n, uint16_t idx) noexcept {
    for (uint16_t i = idx; i + 1 < n->count; ++i) {
      n->At(i) = std::move(n->At(i + 1));
    }
    --n->count;
    n->At(n->count).~Entry();
  }

  static void DestroySubtree(LeafNode* n) noexcept {
    if (!n) return;
    if (!n->leaf) {
      auto* in = AsInternal(n);
      for (uint16_t i = 0; i <= n->count; ++i) DestroySubtree(in->children[i]);
    }
    for (uint16_t i = 0; i < n->count; ++i) n->At(i).~Entry();
    RMFree(n);
  }

  static LeafNode* CloneSubtree(const LeafNode* src) {
    if (!src) return nullptr;
    if (src->leaf) {
      LeafNode* dst = AllocLeaf();
      dst->count = src->count;
      for (uint16_t i = 0; i < src->count; ++i) {
        ::new (static_cast<void*>(dst->slots[i])) Entry(src->At(i));
      }
      return dst;
    }
    const auto* sin = AsInternal(src);
    InternalNode* dst = AllocInternal();
    dst->count = src->count;
    for (uint16_t i = 0; i < src->count; ++i) {
      ::new (static_cast<void*>(dst->slots[i])) Entry(src->At(i));
    }
    for (uint16_t i = 0; i <= src->count; ++i) {
      dst->children[i] = CloneSubtree(sin->children[i]);
    }
    return dst;
  }

  static size_t SubtreeHeapBytes(const LeafNode* n) noexcept {
    if (!n) return 0;
    if (n->leaf) return sizeof(LeafNode);
    size_t total = sizeof(InternalNode);
    const auto* in = AsInternal(n);
    for (uint16_t i = 0; i <= n->count; ++i) total += SubtreeHeapBytes(in->children[i]);
    return total;
  }

  static void DefragSubtree(LeafNode*& n, DefragAllocFn fn, void* ctx) noexcept {
    if (!n) return;
    for (uint16_t i = 0; i < n->count; ++i) {
      DefragIfSupported(n->At(i), fn, ctx);
    }
    if (!n->leaf) {
      auto* in = AsInternal(n);
      for (uint16_t i = 0; i <= n->count; ++i) {
        DefragSubtree(in->children[i], fn, ctx);
      }
    }
    if (void* np = fn(ctx, n)) {
      n = static_cast<LeafNode*>(np);
    }
  }

 public:
  using key_type = K;
  using mapped_type = V;
  using value_type = Entry;

  template <bool IsConst>
  class Iter {
    friend class DefragBTreeMap;
    using NodePtr = std::conditional_t<IsConst, const LeafNode*, LeafNode*>;
    using MapPtr = std::conditional_t<IsConst, const DefragBTreeMap*, DefragBTreeMap*>;

    struct Frame {
      NodePtr node = nullptr;
      uint16_t idx = 0;
    };

   public:
    using iterator_category = std::bidirectional_iterator_tag;
    using difference_type = ptrdiff_t;
    using value_type = std::conditional_t<IsConst, const Entry, Entry>;
    using pointer = value_type*;
    using reference = value_type&;

    Iter() noexcept = default;
    explicit Iter(MapPtr m) noexcept : map_(m), depth_(0) {}

    template <bool OtherConst, typename = std::enable_if_t<IsConst && !OtherConst>>
    Iter(const Iter<OtherConst>& o) noexcept : map_(o.map_), depth_(o.depth_) {
      for (uint8_t i = 0; i < depth_; ++i) {
        stack_[i] = Frame{o.stack_[i].node, o.stack_[i].idx};
      }
    }

    reference operator*() const noexcept {
      const Frame& f = stack_[depth_ - 1];
      return f.node->At(f.idx);
    }

    pointer operator->() const noexcept { return &(**this); }

    Iter& operator++() noexcept {
      Frame& top = stack_[depth_ - 1];
      if (!top.node->leaf) {
        // Descend to leftmost entry of right child (idx + 1).
        ++top.idx;
        NodePtr cur = AsInternal(top.node)->children[top.idx];
        while (cur) {
          stack_[depth_++] = Frame{cur, 0};
          if (cur->leaf) break;
          cur = AsInternal(cur)->children[0];
        }
        return *this;
      }
      ++top.idx;
      if (top.idx < top.node->count) return *this;
      // Pop exhausted frames until an ancestor frame has a valid key at idx < count.
      while (depth_ > 0) {
        --depth_;
        if (depth_ > 0 && stack_[depth_ - 1].idx < stack_[depth_ - 1].node->count) {
          return *this;
        }
      }
      return *this;
    }

    Iter operator++(int) noexcept {
      Iter tmp = *this;
      ++(*this);
      return tmp;
    }

    Iter& operator--() noexcept {
      if (depth_ == 0) {
        // --end(): descend to rightmost entry of tree.
        NodePtr cur = map_->root_;
        while (cur) {
          if (cur->leaf) {
            stack_[depth_++] = Frame{cur, static_cast<uint16_t>(cur->count - 1)};
            break;
          }
          stack_[depth_++] = Frame{cur, cur->count};
          cur = AsInternal(cur)->children[cur->count];
        }
        return *this;
      }
      Frame& top = stack_[depth_ - 1];
      if (!top.node->leaf) {
        // Descend to rightmost entry of left child (idx).
        NodePtr cur = AsInternal(top.node)->children[top.idx];
        while (cur) {
          if (cur->leaf) {
            stack_[depth_++] = Frame{cur, static_cast<uint16_t>(cur->count - 1)};
            break;
          }
          stack_[depth_++] = Frame{cur, cur->count};
          cur = AsInternal(cur)->children[cur->count];
        }
        return *this;
      }
      if (top.idx > 0) {
        --top.idx;
        return *this;
      }
      while (depth_ > 0) {
        --depth_;
        if (depth_ > 0 && stack_[depth_ - 1].idx > 0) {
          --stack_[depth_ - 1].idx;
          return *this;
        }
      }
      return *this;
    }

    Iter operator--(int) noexcept {
      Iter tmp = *this;
      --(*this);
      return tmp;
    }

    friend bool operator==(const Iter& a, const Iter& b) noexcept {
      if (a.depth_ != b.depth_) return false;
      if (a.depth_ == 0) return a.map_ == b.map_;
      return a.stack_[a.depth_ - 1].node == b.stack_[b.depth_ - 1].node &&
             a.stack_[a.depth_ - 1].idx == b.stack_[b.depth_ - 1].idx;
    }
    friend bool operator!=(const Iter& a, const Iter& b) noexcept { return !(a == b); }

   private:
    MapPtr map_ = nullptr;
    uint8_t depth_ = 0;
    Frame stack_[kMaxDepth]{};
  };

  using iterator = Iter<false>;
  using const_iterator = Iter<true>;
  using reverse_iterator = std::reverse_iterator<iterator>;
  using const_reverse_iterator = std::reverse_iterator<const_iterator>;

  DefragBTreeMap() noexcept = default;

  DefragBTreeMap(const DefragBTreeMap& o) : root_(CloneSubtree(o.root_)), size_(o.size_) {}

  DefragBTreeMap(DefragBTreeMap&& o) noexcept : root_(o.root_), size_(o.size_) {
    o.root_ = nullptr;
    o.size_ = 0;
  }

  ~DefragBTreeMap() noexcept { clear(); }

  DefragBTreeMap& operator=(const DefragBTreeMap& o) {
    if (this != &o) {
      clear();
      root_ = CloneSubtree(o.root_);
      size_ = o.size_;
    }
    return *this;
  }

  DefragBTreeMap& operator=(DefragBTreeMap&& o) noexcept {
    if (this != &o) {
      clear();
      root_ = o.root_;
      size_ = o.size_;
      o.root_ = nullptr;
      o.size_ = 0;
    }
    return *this;
  }

  bool empty() const noexcept { return size_ == 0; }
  size_t size() const noexcept { return size_; }
  size_t HeapBytes() const noexcept { return SubtreeHeapBytes(root_); }

  void clear() noexcept {
    DestroySubtree(root_);
    root_ = nullptr;
    size_ = 0;
  }

  iterator begin() noexcept { return MakeBegin<false>(this); }
  iterator end() noexcept { return iterator(this); }
  const_iterator begin() const noexcept { return MakeBegin<true>(this); }
  const_iterator end() const noexcept { return const_iterator(this); }
  const_iterator cbegin() const noexcept { return begin(); }
  const_iterator cend() const noexcept { return end(); }
  reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
  reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
  const_reverse_iterator rbegin() const noexcept { return const_reverse_iterator(end()); }
  const_reverse_iterator rend() const noexcept { return const_reverse_iterator(begin()); }

  template <typename KeyLike>
  iterator find(const KeyLike& key) noexcept {
    return FindImpl<false>(this, key);
  }

  template <typename KeyLike>
  const_iterator find(const KeyLike& key) const noexcept {
    return FindImpl<true>(this, key);
  }

  template <typename KeyLike>
  size_t count(const KeyLike& key) const noexcept {
    return find(key) != end() ? 1 : 0;
  }

  template <typename KeyLike>
  bool contains(const KeyLike& key) const noexcept {
    return find(key) != end();
  }

  template <typename KeyLike>
  V& at(const KeyLike& key) noexcept {
    auto it = find(key);
    if (it == end()) std::abort();
    return it->second;
  }

  template <typename KeyLike>
  const V& at(const KeyLike& key) const noexcept {
    auto it = find(key);
    if (it == end()) std::abort();
    return it->second;
  }

  template <typename KeyLike>
  iterator lower_bound(const KeyLike& key) noexcept {
    return LowerBoundImpl<false>(this, key);
  }

  template <typename KeyLike>
  const_iterator lower_bound(const KeyLike& key) const noexcept {
    return LowerBoundImpl<true>(this, key);
  }

  template <typename KeyLike>
  iterator upper_bound(const KeyLike& key) noexcept {
    return UpperBoundImpl<false>(this, key);
  }

  template <typename KeyLike>
  const_iterator upper_bound(const KeyLike& key) const noexcept {
    return UpperBoundImpl<true>(this, key);
  }

  template <typename KeyArg, typename... VArgs>
  std::pair<iterator, bool> try_emplace(KeyArg&& key, VArgs&&... vargs) {
    if (!root_) {
      root_ = AllocLeaf();
      ::new (static_cast<void*>(root_->slots[0]))
          Entry(std::piecewise_construct, std::forward_as_tuple(std::forward<KeyArg>(key)),
                std::forward_as_tuple(std::forward<VArgs>(vargs)...));
      root_->count = 1;
      size_ = 1;
      iterator it(this);
      it.stack_[0] = {root_, 0};
      it.depth_ = 1;
      return {it, true};
    }

    // Check existence before splitting so duplicate inserts do not split needlessly.
    auto existing = find(key);
    if (existing != end()) return {existing, false};

    if (root_->count == kMaxKeys) {
      InternalNode* new_root = AllocInternal();
      new_root->children[0] = root_;
      SplitChild(new_root, 0);
      root_ = new_root;
    }

    Entry entry(std::piecewise_construct, std::forward_as_tuple(std::forward<KeyArg>(key)),
                std::forward_as_tuple(std::forward<VArgs>(vargs)...));
    LeafNode* cur = root_;
    iterator it(this);
    while (true) {
      uint16_t idx = LowerBoundInNode(cur, entry.first);
      if (cur->leaf) {
        InsertEntryAt(cur, idx, std::move(entry));
        ++size_;
        it.stack_[it.depth_++] = {cur, idx};
        return {it, true};
      }
      auto* in = AsInternal(cur);
      if (in->children[idx]->count == kMaxKeys) {
        SplitChild(in, idx);
        Cmp cmp;
        if (cmp(in->At(idx).first, entry.first)) {
          ++idx;
        }
      }
      it.stack_[it.depth_++] = {cur, idx};
      cur = in->children[idx];
    }
  }

  template <typename KeyArg, typename ValArg>
  std::pair<iterator, bool> emplace(KeyArg&& key, ValArg&& val) {
    return try_emplace(std::forward<KeyArg>(key), std::forward<ValArg>(val));
  }

  template <typename KeyArg, typename ValArg>
  std::pair<iterator, bool> insert_or_assign(KeyArg&& key, ValArg&& val) {
    auto [it, inserted] = try_emplace(std::forward<KeyArg>(key), std::forward<ValArg>(val));
    if (!inserted) it->second = std::forward<ValArg>(val);
    return {it, inserted};
  }

  std::pair<iterator, bool> insert(const Entry& e) { return try_emplace(e.first, e.second); }
  std::pair<iterator, bool> insert(Entry&& e) { return try_emplace(std::move(e.first), std::move(e.second)); }

  V& operator[](const K& key) { return try_emplace(key).first->second; }
  V& operator[](K&& key) { return try_emplace(std::move(key)).first->second; }

  template <typename KeyLike, typename = std::enable_if_t<!std::is_same_v<std::decay_t<KeyLike>, iterator> &&
                                                          !std::is_same_v<std::decay_t<KeyLike>, const_iterator>>>
  size_t erase(const KeyLike& key) {
    if (!root_) return 0;
    // Materialize a local key copy if `key` might alias an entry stored inside a B-Tree node
    // that MergeChildren() can shift or free during top-down descent.
    bool erased = false;
    if constexpr (std::is_same_v<std::decay_t<KeyLike>, K>) {
      K owned_key(key);  // NOLINT(performance-unnecessary-copy-initialization)
      erased = EraseFromNode(root_, owned_key);
    } else if constexpr (std::is_same_v<K, DefragString> && std::is_convertible_v<const KeyLike&, std::string_view>) {
      DefragString owned_key{std::string_view(key)};
      erased = EraseFromNode(root_, owned_key);
    } else {
      erased = EraseFromNode(root_, key);
    }
    if (!erased) return 0;
    --size_;
    if (root_->count == 0) {
      LeafNode* old_root = root_;
      root_ = old_root->leaf ? nullptr : AsInternal(old_root)->children[0];
      RMFree(old_root);
    }
    return 1;
  }

  iterator erase(iterator pos) { return erase(const_iterator(pos)); }

  iterator erase(const_iterator pos) {
    if (pos == end()) return end();
    K key_copy = pos->first;
    erase(key_copy);
    return lower_bound(key_copy);
  }

  void swap(DefragBTreeMap& o) noexcept {
    std::swap(root_, o.root_);
    std::swap(size_, o.size_);
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    static_assert(IsTriviallyRelocatable<Entry>::value,
                  "DefragBTreeMap::Defrag requires trivially relocatable key/value types");
    if (!fn || !root_) return;
    DefragSubtree(root_, fn, ctx);
  }

  bool operator==(const DefragBTreeMap& o) const {
    if (size_ != o.size_) return false;
    auto a = begin();
    auto b = o.begin();
    for (; a != end(); ++a, ++b) {
      if (!(a->first == b->first) || !(a->second == b->second)) return false;
    }
    return true;
  }
  bool operator!=(const DefragBTreeMap& o) const { return !(*this == o); }

 private:
  template <bool IsConst, typename Self>
  static Iter<IsConst> MakeBegin(Self* self) noexcept {
    Iter<IsConst> it(self);
    auto* cur = self->root_;
    while (cur) {
      it.stack_[it.depth_++] = {cur, 0};
      if (cur->leaf) break;
      cur = AsInternal(cur)->children[0];
    }
    return it;
  }

  template <bool IsConst, typename Self, typename KeyLike>
  static Iter<IsConst> FindImpl(Self* self, const KeyLike& key) noexcept {
    Iter<IsConst> it(self);
    auto* cur = self->root_;
    while (cur) {
      uint16_t idx = LowerBoundInNode(cur, key);
      if (idx < cur->count && KeysEqual(cur->At(idx).first, key)) {
        it.stack_[it.depth_++] = {cur, idx};
        return it;
      }
      if (cur->leaf) return Iter<IsConst>(self);
      it.stack_[it.depth_++] = {cur, idx};
      cur = AsInternal(cur)->children[idx];
    }
    return Iter<IsConst>(self);
  }

  template <bool IsConst, typename Self, typename KeyLike>
  static Iter<IsConst> LowerBoundImpl(Self* self, const KeyLike& key) noexcept {
    Iter<IsConst> it(self);
    Iter<IsConst> best(self);
    auto* cur = self->root_;
    while (cur) {
      uint16_t idx = LowerBoundInNode(cur, key);
      if (idx < cur->count) {
        it.stack_[it.depth_++] = {cur, idx};
        if (KeysEqual(cur->At(idx).first, key)) return it;
        best = it;
        if (cur->leaf) return best;
        cur = AsInternal(cur)->children[idx];
      } else {
        if (cur->leaf) return best;
        it.stack_[it.depth_++] = {cur, idx};
        cur = AsInternal(cur)->children[idx];
      }
    }
    return best;
  }

  template <bool IsConst, typename Self, typename KeyLike>
  static Iter<IsConst> UpperBoundImpl(Self* self, const KeyLike& key) noexcept {
    Iter<IsConst> it(self);
    Iter<IsConst> best(self);
    auto* cur = self->root_;
    while (cur) {
      uint16_t idx = UpperBoundInNode(cur, key);
      if (idx < cur->count) {
        it.stack_[it.depth_++] = {cur, idx};
        best = it;
        if (cur->leaf) return best;
        cur = AsInternal(cur)->children[idx];
      } else {
        if (cur->leaf) return best;
        it.stack_[it.depth_++] = {cur, idx};
        cur = AsInternal(cur)->children[idx];
      }
    }
    return best;
  }

  // Splits full child `parent->children[child_idx]` (count == kMaxKeys = 2*kMinKeys + 1)
  // into left (kMinKeys) + median promoted into parent + right (kMinKeys).
  static void SplitChild(InternalNode* parent, uint16_t child_idx) {
    LeafNode* full = parent->children[child_idx];
    LeafNode* right = full->leaf ? AllocLeaf() : static_cast<LeafNode*>(AllocInternal());
    right->count = kMinKeys;

    for (uint16_t i = 0; i < kMinKeys; ++i) {
      uint16_t src = static_cast<uint16_t>(kMinKeys + 1 + i);
      ::new (static_cast<void*>(right->slots[i])) Entry(std::move(full->At(src)));
      full->At(src).~Entry();
    }
    if (!full->leaf) {
      auto* full_in = AsInternal(full);
      auto* right_in = AsInternal(right);
      for (uint16_t i = 0; i <= kMinKeys; ++i) {
        right_in->children[i] = full_in->children[kMinKeys + 1 + i];
      }
    }

    Entry median(std::move(full->At(kMinKeys)));
    full->At(kMinKeys).~Entry();
    full->count = kMinKeys;

    for (uint16_t i = parent->count + 1; i > child_idx + 1; --i) {
      parent->children[i] = parent->children[i - 1];
    }
    parent->children[child_idx + 1] = right;
    InsertEntryAt(parent, child_idx, std::move(median));
  }

  static Entry PopMax(LeafNode* n) {
    while (!n->leaf) {
      auto* in = AsInternal(n);
      uint16_t cidx = n->count;
      if (in->children[cidx]->count == kMinKeys) {
        cidx = EnsureChildCanLoseKey(in, cidx);
      }
      n = in->children[cidx];
    }
    uint16_t last = static_cast<uint16_t>(n->count - 1);
    Entry e(std::move(n->At(last)));
    n->At(last).~Entry();
    --n->count;
    return e;
  }

  static Entry PopMin(LeafNode* n) {
    while (!n->leaf) {
      auto* in = AsInternal(n);
      if (in->children[0]->count == kMinKeys) {
        EnsureChildCanLoseKey(in, 0);
      }
      n = in->children[0];
    }
    Entry e(std::move(n->At(0)));
    RemoveEntryAt(n, 0);
    return e;
  }

  static void MergeChildren(InternalNode* parent, uint16_t idx) {
    LeafNode* left = parent->children[idx];
    LeafNode* right = parent->children[idx + 1];

    // Pull separator parent->At(idx) down into left.
    ::new (static_cast<void*>(left->slots[left->count])) Entry(std::move(parent->At(idx)));
    uint16_t dst = static_cast<uint16_t>(left->count + 1);
    for (uint16_t i = 0; i < right->count; ++i) {
      ::new (static_cast<void*>(left->slots[dst + i])) Entry(std::move(right->At(i)));
      right->At(i).~Entry();
    }
    if (!left->leaf) {
      auto* lin = AsInternal(left);
      auto* rin = AsInternal(right);
      for (uint16_t i = 0; i <= right->count; ++i) {
        lin->children[dst + i] = rin->children[i];
      }
    }
    left->count = static_cast<uint16_t>(dst + right->count);
    RMFree(right);

    RemoveEntryAt(parent, idx);
    for (uint16_t i = idx + 1; i <= parent->count; ++i) {
      parent->children[i] = parent->children[i + 1];
    }
  }

  // Ensures parent->children[idx] has >= kMinKeys + 1 keys. Returns the (possibly adjusted) child index.
  static uint16_t EnsureChildCanLoseKey(InternalNode* parent, uint16_t idx) {
    if (idx > 0 && parent->children[idx - 1]->count > kMinKeys) {
      // Borrow from left sibling.
      LeafNode* left = parent->children[idx - 1];
      LeafNode* child = parent->children[idx];
      InsertEntryAt(child, 0, std::move(parent->At(idx - 1)));
      if (!child->leaf) {
        auto* cin = AsInternal(child);
        auto* lin = AsInternal(left);
        for (uint16_t i = child->count; i > 0; --i) cin->children[i] = cin->children[i - 1];
        cin->children[0] = lin->children[left->count];
      }
      parent->At(idx - 1) = std::move(left->At(left->count - 1));
      left->At(left->count - 1).~Entry();
      --left->count;
      return idx;
    }
    if (idx < parent->count && parent->children[idx + 1]->count > kMinKeys) {
      // Borrow from right sibling.
      LeafNode* child = parent->children[idx];
      LeafNode* right = parent->children[idx + 1];
      ::new (static_cast<void*>(child->slots[child->count])) Entry(std::move(parent->At(idx)));
      ++child->count;
      if (!child->leaf) {
        auto* cin = AsInternal(child);
        auto* rin = AsInternal(right);
        cin->children[child->count] = rin->children[0];
        for (uint16_t i = 0; i < right->count; ++i) rin->children[i] = rin->children[i + 1];
      }
      parent->At(idx) = std::move(right->At(0));
      RemoveEntryAt(right, 0);
      return idx;
    }
    // Merge with a sibling.
    if (idx < parent->count) {
      MergeChildren(parent, idx);
      return idx;
    }
    MergeChildren(parent, static_cast<uint16_t>(idx - 1));
    return static_cast<uint16_t>(idx - 1);
  }

  template <typename KeyLike>
  static bool EraseFromNode(LeafNode* n, const KeyLike& key) {
    uint16_t idx = LowerBoundInNode(n, key);
    if (idx < n->count && KeysEqual(n->At(idx).first, key)) {
      if (n->leaf) {
        RemoveEntryAt(n, idx);
        return true;
      }
      auto* in = AsInternal(n);
      if (in->children[idx]->count > kMinKeys) {
        in->At(idx) = PopMax(in->children[idx]);
        return true;
      }
      if (in->children[idx + 1]->count > kMinKeys) {
        in->At(idx) = PopMin(in->children[idx + 1]);
        return true;
      }
      MergeChildren(in, idx);
      return EraseFromNode(in->children[idx], key);
    }
    if (n->leaf) return false;
    auto* in = AsInternal(n);
    if (in->children[idx]->count == kMinKeys) {
      idx = EnsureChildCanLoseKey(in, idx);
    }
    return EraseFromNode(in->children[idx], key);
  }

  LeafNode* root_ = nullptr;
  size_t size_ = 0;
};

template <typename K, typename V, typename C>
struct IsTriviallyRelocatable<DefragBTreeMap<K, V, C>> : std::true_type {};

}  // namespace gemini

namespace std {

template <>
struct hash<gemini::DefragString> {
  size_t operator()(const gemini::DefragString& s) const noexcept { return std::hash<std::string_view>{}(s.View()); }
};

}  // namespace std
