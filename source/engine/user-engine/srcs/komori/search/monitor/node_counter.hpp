#ifndef KOMORI_SEARCH_MONITOR_NODE_COUNTER_HPP_
#define KOMORI_SEARCH_MONITOR_NODE_COUNTER_HPP_

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#include "komori/common/circular_array.hpp"
#include "komori/common/span.hpp"
#include "komori/shogi/typedefs.hpp"

// NPS 式の 1000 はミリ秒から秒への単位変換係数として式中に保持する。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers)
namespace komori::search {
using NodeCounters = std::vector<std::atomic_uint64_t*>;

class NodeCounter {
 public:
  using Clock = std::chrono::steady_clock;
  using Now = std::function<Clock::time_point()>;

  static constexpr std::uint32_t kHistLen = 16;

  /// 時刻は現在時刻からの相対値で持ち、復元時に実時計へ付け直す。
  struct Snapshot {
    TimePoint elapsed_ms{};
    std::uint32_t hist_idx{};
    std::array<std::int64_t, kHistLen> hist_relative{};  ///< 現在時刻からの相対 [ms]（0 以下）
    std::array<std::uint64_t, kHistLen> hist_count{};
  };

  // 履歴は Start() で使用前に初期化し、構築時の全要素初期化を避ける。
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
  explicit NodeCounter(Span<std::atomic_uint64_t*> nodes, Now now = Clock::now) : nodes_{nodes}, now_{std::move(now)} {}

  void Start() {
    replay_front_ = nullptr;
    replay_inactive_moves_ = 0;
    start_time_ = now_();
    tp_hist_.Clear();
    mc_hist_.Clear();
    hist_idx_ = 0;
  }

  Clock::time_point CurrentTime() const { return now_(); }

  /// ミリ秒単位の経過時間。
  TimePoint ElapsedMs() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(now_() - start_time_).count();
  }

  /// 履歴は使用済みの先頭 `min(hist_idx, kHistLen)` 個だけを埋める。
  Snapshot ToSnapshot() const {
    Snapshot snapshot;
    snapshot.elapsed_ms = ElapsedMs();
    snapshot.hist_idx = hist_idx_;
    const auto now = now_();
    for (std::uint32_t i = 0; i < std::min(hist_idx_, kHistLen); ++i) {
      snapshot.hist_relative[i] = std::chrono::duration_cast<std::chrono::milliseconds>(tp_hist_[i] - now).count();
      snapshot.hist_count[i] = mc_hist_[i];
    }
    return snapshot;
  }

  /// `ToSnapshot()` の状態へ戻す。時計は実時計（`Clock::now`）に切り替える。値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    now_ = Clock::now;
    const auto restored_now = now_();
    start_time_ = restored_now - std::chrono::milliseconds{snapshot.elapsed_ms};
    hist_idx_ = snapshot.hist_idx;
    for (std::uint32_t i = 0; i < std::min(hist_idx_, kHistLen); ++i) {
      tp_hist_[i] = restored_now + std::chrono::milliseconds{snapshot.hist_relative[i]};
      mc_hist_[i] = snapshot.hist_count[i];
    }
  }

  /// 保存TT再生はfrontだけを実行する。他threadの保存値は固定合計として保持する。
  /// 全threadが停止しているdigest検証後にだけ切り替える。
  void SetReplayFrontOnly(bool value) {
    replay_front_ = nullptr;
    replay_inactive_moves_ = 0;
    if (value && nodes_.size() > 0) {
      for (std::size_t i = 1; i < nodes_.size(); ++i) {
        replay_inactive_moves_ += nodes_[i]->load(std::memory_order_relaxed);
      }
      replay_front_ = nodes_[0];
    }
  }

  std::uint64_t NodeCount() const {
    if (replay_front_) {
      return replay_inactive_moves_ + replay_front_->load(std::memory_order_relaxed);
    }
    if (nodes_.size() == 1) {
      return nodes_[0]->load(std::memory_order_relaxed);
    }
    std::uint64_t count = 0;
    for (const auto* nodes : nodes_) {
      count += nodes->load(std::memory_order_relaxed);
    }
    return count;
  }

  /// Positionの一時診断counterを戻すためのthread別counter。値は変更しない。
  std::atomic_uint64_t* ThreadCounter(std::size_t thread_id) const { return nodes_[thread_id]; }
  std::size_t ThreadCount() const { return nodes_.size(); }

  void RecordSnapshot() {
    tp_hist_[hist_idx_] = now_();
    mc_hist_[hist_idx_] = NodeCount();
    ++hist_idx_;
  }

  /// thread 別 counter の node 数を戻した後に、戻す前の履歴を今の数までに抑える。今の数を超える履歴が残ると、`Nps()` の
  /// 差が桁あふれし、`PvFixture` も保存を拒む。
  void CapHistory() {
    const auto count = NodeCount();
    for (std::uint32_t i = 0; i < std::min(hist_idx_, kHistLen); ++i) {
      mc_hist_[i] = std::min(mc_hist_[i], count);
    }
  }

  std::uint64_t Nps() const {
    const auto curr = now_();
    const auto time_ms = std::chrono::duration_cast<std::chrono::milliseconds>(curr - start_time_).count();
    const auto mc = NodeCount();
    std::uint64_t nps = 0;
    if (hist_idx_ >= kHistLen) {
      const auto tp = tp_hist_[hist_idx_];
      const auto prev = mc_hist_[hist_idx_];
      const auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(curr - tp).count();
      if (diff > 0) {
        nps = (mc - prev) * 1000ULL / diff;
      }
    } else if (time_ms > 0) {
      nps = mc * 1000ULL / time_ms;
    }
    return nps;
  }

 private:
  Span<std::atomic_uint64_t*> nodes_{};
  std::atomic_uint64_t* replay_front_{};
  std::uint64_t replay_inactive_moves_{};
  Now now_;
  Clock::time_point start_time_{};
  CircularArray<Clock::time_point, kHistLen> tp_hist_;
  CircularArray<std::uint64_t, kHistLen> mc_hist_;
  std::uint32_t hist_idx_{};
};

}  // namespace komori::search
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers)

#endif  // KOMORI_SEARCH_MONITOR_NODE_COUNTER_HPP_
