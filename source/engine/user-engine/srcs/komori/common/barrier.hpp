#ifndef KOMORI_COMMON_BARRIER_HPP_
#define KOMORI_COMMON_BARRIER_HPP_

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace komori {
class Barrier {
 public:
  Barrier() = default;
  explicit Barrier(std::size_t num_threads) { Initialize(num_threads); }

  void Initialize(std::size_t num_threads) {
    num_threads_ = num_threads;
    waiting_ = 0;
    generation_ = 0;
  }

  void Await() {
    std::unique_lock<std::mutex> lock{mutex_};
    waiting_++;
    if (waiting_ == num_threads_) {
      waiting_ = 0;
      generation_++;
      cv_.notify_all();
    } else {
      const auto gen = generation_;
      cv_.wait(lock, [this, gen] { return gen != generation_; });
    }
  }

  /// `Await()` と同じだが、待つ間は `interval` ごとに `poll` を呼ぶ。`poll` は内部の lock の外で呼ぶ。
  template <typename Poll>
  void AwaitPolling(std::chrono::milliseconds interval, Poll&& poll) {
    std::unique_lock<std::mutex> lock{mutex_};
    waiting_++;
    if (waiting_ == num_threads_) {
      waiting_ = 0;
      generation_++;
      cv_.notify_all();
      return;
    }
    const auto gen = generation_;
    while (!cv_.wait_for(lock, interval, [this, gen] { return gen != generation_; })) {
      lock.unlock();
      poll();
      lock.lock();
    }
  }

  /// `Await()` と同様に到達を記録して必要なら起床させるが、自身は他スレッドを待たない。
  void Touch() {
    const std::unique_lock<std::mutex> lock{mutex_};
    waiting_++;
    if (waiting_ == num_threads_) {
      waiting_ = 0;
      generation_++;
      cv_.notify_all();
    }
  }

 private:
  std::size_t num_threads_{};
  std::size_t waiting_{};
  std::uint64_t generation_{};
  std::condition_variable cv_;
  std::mutex mutex_;
};
}  // namespace komori

#endif  // KOMORI_COMMON_BARRIER_HPP_
