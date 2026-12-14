#ifndef KOMORI_SEARCH_MONITOR_CONCURRENT_PHASE_HPP_
#define KOMORI_SEARCH_MONITOR_CONCURRENT_PHASE_HPP_

#include <atomic>
#include <cassert>
#include <cstdint>

namespace komori::search {

/**
 * 「複数スレッドが探索中（`ShouldStop()` を呼びうる）」区間を表すフェーズ状態。
 *
 * `StopController` の `time_limit_ms` のように、静止中にだけ書き換えてよい非 atomic な状態の呼び出し規約を
 * debug assert で検査するために使う。`SearchCoordinator::DispatchAll` が worker の enqueue から合流（barrier）までを
 * `Scope` で囲み、`StopController::ExtendTimeLimit` は `AssertQuiescent()` で区間外であることを確認する。
 *
 * 設計上、検査対象の値は atomic にしない。`PvFixture` が `time_limit_ms` を直接読み書きし、`ShouldStop()` は
 * 全ノードで呼ばれるため、atomic 化は詰み探索の速度を落とす。代わりに「いつ書いてよいか」を区間で表す。
 *
 * NDEBUG ではカウンタを持たず、すべての操作が何もしない（`IsActive()` は常に false）。詰み探索の速度は変わらない。
 */
class ConcurrentPhase {
 public:
  /// 区間への入退場を RAII で行う。
  class Scope {
   public:
    explicit Scope(ConcurrentPhase* phase) : phase_{phase} {
      if (phase_ != nullptr) {
        phase_->Enter();
      }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
    Scope(Scope&&) = delete;
    Scope& operator=(Scope&&) = delete;
    ~Scope() {
      if (phase_ != nullptr) {
        phase_->Leave();
      }
    }

   private:
    ConcurrentPhase* phase_;
  };

  /// 並行区間の中か。NDEBUG では常に false。
  [[nodiscard]]
  bool IsActive() const {
#ifndef NDEBUG
    return depth_.load(std::memory_order_acquire) != 0;
#else
    return false;
#endif
  }

  void AssertQuiescent() const { assert(!IsActive() && "must not be called while sub threads may call ShouldStop()"); }

 private:
  void Enter() {
#ifndef NDEBUG
    depth_.fetch_add(1, std::memory_order_acq_rel);
#endif
  }

  void Leave() {
#ifndef NDEBUG
    [[maybe_unused]] const auto previous = depth_.fetch_sub(1, std::memory_order_acq_rel);
    assert(previous > 0);
#endif
  }

#ifndef NDEBUG
  std::atomic<std::uint32_t> depth_{0};
#endif
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_MONITOR_CONCURRENT_PHASE_HPP_
