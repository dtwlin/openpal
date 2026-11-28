#include "util/thread_pool.h"

#include <algorithm>
#include <iostream>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || \
    defined(_M_IX86)
#include <immintrin.h>
#endif

namespace pal {
namespace {

constexpr unsigned kMaxThreads = 64u;

#if defined(__SANITIZE_THREAD__)
constexpr int kWorkerSpinIters = 16;
constexpr int kCallerSpinIters = 16;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
constexpr int kWorkerSpinIters = 16;
constexpr int kCallerSpinIters = 16;
#else
constexpr int kWorkerSpinIters = 512;
constexpr int kCallerSpinIters = 128;
#endif
#else
constexpr int kWorkerSpinIters = 512;
constexpr int kCallerSpinIters = 128;
#endif

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || \
    defined(_M_IX86)
  _mm_pause();
#elif defined(__aarch64__)
  asm volatile("yield" ::: "memory");
#else
  std::this_thread::yield();
#endif
}

// Set while a thread executes pool work: always on workers, and on a
// `parallel_for` caller while it participates in its own batch.
thread_local bool tls_in_pool_work = false;

class ScopedPoolWork {
 public:
  ScopedPoolWork() : prev_(tls_in_pool_work) { tls_in_pool_work = true; }
  ~ScopedPoolWork() { tls_in_pool_work = prev_; }
  ScopedPoolWork(const ScopedPoolWork&) = delete;
  ScopedPoolWork& operator=(const ScopedPoolWork&) = delete;

 private:
  bool prev_;
};

}  // namespace

unsigned ThreadPool::default_thread_count() {
  return std::clamp(std::thread::hardware_concurrency(), 4u, 16u);
}

bool ThreadPool::in_pool_work() { return tls_in_pool_work; }

ThreadPool::ThreadPool(unsigned threads) {
  const unsigned n =
      std::min(threads == 0u ? default_thread_count() : threads, kMaxThreads);
  workers_.reserve(n);
  try {
    for (unsigned i = 0; i < n; ++i) {
      workers_.emplace_back([this]() { worker_loop(); });
    }
  } catch (...) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      stop_ = true;
      stop_flag_.store(true, std::memory_order_release);
    }
    cv_work_.notify_all();
    for (auto& th : workers_) {
      th.join();
    }
    throw;
  }
}

ThreadPool::~ThreadPool() {
  // Dropped jobs are destroyed outside mu_: a capture whose destructor calls
  // enqueue() must not self-deadlock (it sees stop_ and is ignored).
  std::deque<std::function<void()>> dropped;
  {
    std::lock_guard<std::mutex> lk(mu_);
    stop_ = true;
    stop_flag_.store(true, std::memory_order_release);
    dropped.swap(jobs_);
    has_jobs_.store(false, std::memory_order_release);
  }
  dropped.clear();
  cv_work_.notify_all();
  for (auto& th : workers_) {
    if (th.joinable()) {
      th.join();
    }
  }
}

void ThreadPool::run_chunks(const FunctionRef<void(int, int)>& fn, int end,
                            int grain) {
  while (true) {
    const int b = batch_next_.fetch_add(grain, std::memory_order_relaxed);
    if (b >= end) {
      return;
    }
    const int e = (end - b > grain) ? b + grain : end;
    try {
      fn(b, e);
    } catch (...) {
      std::lock_guard<std::mutex> lk(mu_);
      if (!batch_.error) {
        batch_.error = std::current_exception();
      }
    }
  }
}

void ThreadPool::worker_loop() {
  tls_in_pool_work = true;
  std::uint64_t seen_epoch = 0;

  auto try_join_batch = [&]() -> bool {
    std::uint64_t s = state_.load(std::memory_order_acquire);
    while ((s & kOpenBit) != 0u && (s >> kEpochShift) != seen_epoch &&
           ((s >> kSlotsShift) & kSlotsMask) > 0u) {
      const std::uint64_t next_s = (s - (1ull << kSlotsShift)) + 1ull;
      if (state_.compare_exchange_weak(s, next_s, std::memory_order_acq_rel,
                                       std::memory_order_acquire)) {
        seen_epoch = (s >> kEpochShift);
        const FunctionRef<void(int, int)>* fn = batch_.fn;
        const int end = batch_.end;
        const int grain = batch_.grain;
        run_chunks(*fn, end, grain);

        const std::uint64_t prev =
            state_.fetch_sub(1ull, std::memory_order_acq_rel);
        if ((prev & kOpenBit) == 0u && (prev & kActiveMask) == 1u) {
          {
            std::lock_guard<std::mutex> lk(mu_);
          }
          cv_done_.notify_one();
        }
        return true;
      }
    }
    return false;
  };

  auto try_run_async_job = [&]() -> bool {
    if (!has_jobs_.load(std::memory_order_acquire)) {
      return false;
    }
    if ((state_.load(std::memory_order_acquire) & kOpenBit) != 0u) {
      return false;
    }
    std::function<void()> job;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (stop_ ||
          (state_.load(std::memory_order_acquire) & kOpenBit) != 0u ||
          jobs_.empty()) {
        return false;
      }
      job = std::move(jobs_.front());
      jobs_.pop_front();
      has_jobs_.store(!jobs_.empty(), std::memory_order_release);
    }
    try {
      job();
    } catch (const std::exception& ex) {
      std::cerr << "[pal-pool] async job threw: " << ex.what() << "\n";
    } catch (...) {
      std::cerr << "[pal-pool] async job threw a non-standard exception\n";
    }
    return true;
  };

  while (!stop_flag_.load(std::memory_order_acquire)) {
    if (try_join_batch()) {
      continue;
    }
    if (try_run_async_job()) {
      continue;
    }

    // Short bounded spin catches back-to-back intra-frame parallel_for bursts
    // without kernel futex wake overhead or mutex contention.
    bool found_work = false;
    for (int spin = 0; spin < kWorkerSpinIters; ++spin) {
      if (stop_flag_.load(std::memory_order_acquire)) {
        return;
      }
      if (try_join_batch() || try_run_async_job()) {
        found_work = true;
        break;
      }
      cpu_relax();
    }
    if (found_work) {
      continue;
    }

    // Park cleanly with Dekker seq_cst ordering against parallel_for().
    std::unique_lock<std::mutex> lk(mu_);
    sleeping_workers_.fetch_add(1, std::memory_order_seq_cst);
    cv_work_.wait(lk, [&]() {
      if (stop_) {
        return true;
      }
      const std::uint64_t s = state_.load(std::memory_order_seq_cst);
      if ((s & kOpenBit) != 0u) {
        return (s >> kEpochShift) != seen_epoch &&
               ((s >> kSlotsShift) & kSlotsMask) > 0u;
      }
      return !jobs_.empty();
    });
    sleeping_workers_.fetch_sub(1, std::memory_order_relaxed);
    if (stop_) {
      return;
    }
  }
}

void ThreadPool::parallel_for(int begin, int end, int grain,
                              FunctionRef<void(int, int)> fn) {
  if (end <= begin) {
    return;
  }
  grain = std::max(grain, 1);
  const int span = end - begin;
  if (span <= grain || workers_.size() <= 1u || tls_in_pool_work) {
    fn(begin, end);
    return;
  }

  // Exact number of chunks; the calling thread always claims at least one.
  const int num_chunks = (span - 1) / grain + 1;
  const unsigned needed_workers = std::min<unsigned>(
      static_cast<unsigned>(workers_.size()),
      static_cast<unsigned>(num_chunks - 1));

  std::lock_guard<std::mutex> dispatch_lk(dispatch_mutex_);
  batch_.fn = &fn;
  batch_.end = end;
  batch_.grain = grain;
  batch_.error = nullptr;
  batch_next_.store(begin, std::memory_order_relaxed);

  const std::uint64_t next_epoch = ++batch_epoch_;
  const std::uint64_t open_state =
      (next_epoch << kEpochShift) | kOpenBit |
      (static_cast<std::uint64_t>(needed_workers) << kSlotsShift);
  state_.store(open_state, std::memory_order_seq_cst);

  // Wake only as many sleeping workers as needed (zero locks if spinning!).
  const int sleeping = sleeping_workers_.load(std::memory_order_seq_cst);
  if (sleeping > 0) {
    const unsigned wake =
        std::min<unsigned>(needed_workers, static_cast<unsigned>(sleeping));
    {
      std::lock_guard<std::mutex> lk(mu_);
    }
    if (wake >= workers_.size()) {
      cv_work_.notify_all();
    } else {
      for (unsigned i = 0; i < wake; ++i) {
        cv_work_.notify_one();
      }
    }
  }

  {
    ScopedPoolWork scope;
    run_chunks(fn, end, grain);
  }

  // Unpublish the batch so no additional worker can join; wait for any
  // workers currently running chunks to finish.
  const std::uint64_t prev =
      state_.fetch_and(~kOpenBit, std::memory_order_acq_rel);
  if ((prev & kActiveMask) != 0u) {
    for (int spin = 0; spin < kCallerSpinIters; ++spin) {
      if ((state_.load(std::memory_order_acquire) & kActiveMask) == 0u) {
        break;
      }
      cpu_relax();
    }
    if ((state_.load(std::memory_order_acquire) & kActiveMask) != 0u) {
      std::unique_lock<std::mutex> lk(mu_);
      cv_done_.wait(lk, [&]() {
        return (state_.load(std::memory_order_acquire) & kActiveMask) == 0u;
      });
    }
  }

  std::exception_ptr error = batch_.error;
  batch_.fn = nullptr;
  batch_.error = nullptr;

  if (has_jobs_.load(std::memory_order_acquire)) {
    {
      std::lock_guard<std::mutex> lk(mu_);
    }
    cv_work_.notify_all();
  }
  if (error) {
    std::rethrow_exception(error);
  }
}

void ThreadPool::enqueue(std::function<void()> job) {
  if (!job) {
    return;
  }
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (stop_) {
      return;
    }
    jobs_.push_back(std::move(job));
    has_jobs_.store(true, std::memory_order_release);
  }
  cv_work_.notify_one();
}

}  // namespace pal
