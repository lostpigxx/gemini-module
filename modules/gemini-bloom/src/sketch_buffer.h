#pragma once

#include "gemini_alloc.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace gemini_bloom {

// One buffer per command argument list. Store borrowed pointers, spans and
// numbers inline for small requests. Failed allocations leave the buffer intact.
template <typename T, size_t InlineCap = 32>
class SmallBuf {
  static_assert(InlineCap > 0);
  static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>);

 public:
  SmallBuf() = default;
  ~SmallBuf() {
    if (allocation_) RMFree(allocation_);
  }
  SmallBuf(const SmallBuf&) = delete;
  SmallBuf& operator=(const SmallBuf&) = delete;

  bool Init(size_t n) {
    // T can itself be a borrowed pointer. Allocate slots, not the pointed-to objects.
    constexpr size_t slotBytes = sizeof(stack_) / InlineCap;
    if (n > SIZE_MAX / slotBytes) return false;
    void* storage = nullptr;
    if (n > InlineCap) {
      storage = RMAlloc(n * slotBytes);
      if (!storage) return false;
    }
    if (allocation_) RMFree(allocation_);
    allocation_ = storage;
    ptr_ = storage ? static_cast<T*>(storage) : stack_;
    size_ = n;
    return true;
  }

  T* data() { return ptr_; }
  size_t size() const { return size_; }
  T& operator[](size_t i) { return ptr_[i]; }
  std::span<T> Values() { return {ptr_, size_}; }

 private:
  T stack_[InlineCap]{};
  void* allocation_ = nullptr;
  T* ptr_ = stack_;
  size_t size_ = 0;
};

}  // namespace gemini_bloom
