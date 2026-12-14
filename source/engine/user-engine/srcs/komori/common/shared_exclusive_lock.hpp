#ifndef KOMORI_COMMON_SHARED_EXCLUSIVE_LOCK_HPP_
#define KOMORI_COMMON_SHARED_EXCLUSIVE_LOCK_HPP_

#include <atomic>

namespace komori {
/// `std::atomic<T>` を用いたスピン型の共有・排他ロック。
template <typename T>
class SharedExclusiveLock {
  static_assert(std::is_integral_v<T> && std::is_signed_v<T>);

 public:
  void lock_shared() noexcept {
    T state = state_.load(std::memory_order_relaxed);
    for (;;) {
      if (state >= 0) {
        if (state_.compare_exchange_weak(state, state + 1, std::memory_order_acquire, std::memory_order_relaxed)) {
          break;
        }
      } else {
        state = state_.load(std::memory_order_relaxed);
      }
    }
  }

  void unlock_shared() noexcept { state_.fetch_sub(1, std::memory_order_release); }

  void lock() noexcept {
    for (;;) {
      T state = 0;
      if (state_.compare_exchange_weak(state, -1, std::memory_order_acquire, std::memory_order_relaxed)) {
        break;
      }
    }
  }

  void unlock() noexcept { state_.store(0, std::memory_order_release); }

 private:
  /// 正は共有ロック数、負(-1)は排他ロック中、0は未ロックを表す。
  std::atomic<T> state_{0};
};
}  // namespace komori

#endif  // KOMORI_COMMON_SHARED_EXCLUSIVE_LOCK_HPP_
