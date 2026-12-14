#ifndef KOMORI_COMMON_BARRIER_HPP_
#define KOMORI_COMMON_BARRIER_HPP_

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
