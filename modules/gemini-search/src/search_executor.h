#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

class SearchExecutor {
  std::mutex mu_;
  std::condition_variable cv_;
  std::queue<std::function<void()>> queue_;
  std::vector<std::thread> workers_;
  bool stopping_ = false;
  bool started_ = false;
  size_t num_threads_;
  std::atomic<uint64_t> submitted_{0};
  std::atomic<uint64_t> completed_{0};

  void EnsureStartedLocked();
  void WorkerLoop();

 public:
  explicit SearchExecutor(size_t num_threads = 2);
  ~SearchExecutor();

  SearchExecutor(const SearchExecutor&) = delete;
  SearchExecutor& operator=(const SearchExecutor&) = delete;

  void Submit(std::function<void()> task);
  void Shutdown();
  size_t NumThreads() const { return num_threads_; }
  uint64_t Submitted() const { return submitted_.load(std::memory_order_relaxed); }
  uint64_t Completed() const { return completed_.load(std::memory_order_relaxed); }
};
