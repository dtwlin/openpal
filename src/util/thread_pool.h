#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "util/function_ref.h"

namespace pal {

// Shared worker pool for data-parallel frame work (`parallel_for`) and
// fire-and-forget background jobs (`enqueue`).
//
// `parallel_for` is synchronous: the calling thread claims chunks alongside
// the workers and returns once every chunk has run. It never heap-allocates.
// Calls made from inside pool work (a worker thread, an async job, or a
// `parallel_for` body running on the caller) execute inline, so nested or
// re-entrant use cannot deadlock. Concurrent callers from different threads
// are serialized.
class ThreadPool {
 public:
  // `threads == 0` selects clamp(std::thread::hardware_concurrency(), 4, 16).
  explicit ThreadPool(unsigned threads);
  ~ThreadPool();

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  // Number of worker threads.
  unsigned size() const { return static_cast<unsigned>(workers_.size()); }

  static unsigned default_thread_count();

  // True while the current thread is executing pool work.
  static bool in_pool_work();

  // Invokes `fn(chunk_begin, chunk_end)` over [begin, end) split into chunks
  // of at most `grain` items. Runs inline when the range fits in one chunk,
  // the pool has at most one worker, or the caller is already inside pool
  // work. Rethrows the first exception thrown by any chunk after all chunks
  // have finished.
  void parallel_for(int begin, int end, int grain,
                    FunctionRef<void(int, int)> fn);

  // Queues a background job. Workers drain the FIFO only while no
  // `parallel_for` batch is active. Jobs still queued at destruction are
  // dropped (destroyed without running, outside the pool lock), and jobs
  // enqueued once destruction has begun are ignored. A job that throws is
  // reported on stderr and discarded.
  void enqueue(std::function<void()> job);

 private:
  // Packed 64-bit atomic batch state:
  //   bits  0..7 : active worker count currently running chunks (<= 64)
  //   bits  8..15: remaining join slots for this batch (bounded by chunk count)
  //   bit  16    : kOpenBit (1 while caller accepts new worker joins)
  //   bits 17..63: monotonic 47-bit batch epoch
  static constexpr std::uint64_t kActiveMask = 0xFFull;
  static constexpr unsigned kSlotsShift = 8u;
  static constexpr std::uint64_t kSlotsMask = 0xFFull;
  static constexpr std::uint64_t kOpenBit = 1ull << 16;
  static constexpr unsigned kEpochShift = 17u;

  struct BatchData {
    const FunctionRef<void(int, int)>* fn = nullptr;
    int end = 0;
    int grain = 1;
    std::exception_ptr error;  // guarded by mu_
  };

  void worker_loop();
  void run_chunks(const FunctionRef<void(int, int)>& fn, int end, int grain);

  std::mutex dispatch_mutex_;  // serializes concurrent parallel_for callers
  std::uint64_t batch_epoch_ = 0;

  alignas(64) std::atomic<std::uint64_t> state_{0};
  alignas(64) std::atomic<int> batch_next_{0};
  alignas(64) BatchData batch_{};

  alignas(64) std::atomic<int> sleeping_workers_{0};
  std::atomic<bool> stop_flag_{false};
  std::atomic<bool> has_jobs_{false};

  std::mutex mu_;
  std::condition_variable cv_work_;
  std::condition_variable cv_done_;
  bool stop_ = false;
  std::deque<std::function<void()>> jobs_;
  std::vector<std::thread> workers_;
};

}  // namespace pal
