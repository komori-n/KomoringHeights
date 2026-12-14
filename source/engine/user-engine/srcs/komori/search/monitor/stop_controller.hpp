#ifndef KOMORI_SEARCH_MONITOR_STOP_CONTROLLER_HPP_
#define KOMORI_SEARCH_MONITOR_STOP_CONTROLLER_HPP_

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include <search.h>

#include "komori/common/periodic_alarm.hpp"
#include "komori/search/monitor/concurrent_phase.hpp"
#include "komori/search/monitor/node_counter.hpp"
#include "komori/search/monitor/search_monitor_defs.hpp"
#include "komori/shogi/typedefs.hpp"

// 100 ms は停止監視タイマーの固定周期であり、使用箇所の近傍に保持する。
// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers)
namespace komori::search {
class StopController {
 public:
  struct ThreadSnapshot {
    TimePoint time_limit_ms{};
    PeriodicAlarm::Snapshot alarm{};  ///< 時計確認の間引きタイマー
  };

  struct Snapshot {
    TimePoint elapsed_ms{};  ///< 停止判定の時計で測った、探索開始からの経過時間
    std::uint32_t stop_reason{};
    std::uint64_t node_limit{};
    std::vector<ThreadSnapshot> threads{};
  };

  StopController(NodeCounter& counter,
                 std::atomic_bool* stop,
                 TimePoint time_limit_ms,
                 std::uint64_t node_limit,
                 std::uint32_t num_threads,
                 PeriodicAlarm::Now now = {})
      : counter_{counter},
        stop_{stop},
        node_limit_{node_limit},
        node_check_interval_{CalcNodeCheckInterval(node_limit, num_threads)},
        thread_states_(num_threads, ThreadState{time_limit_ms, now ? PeriodicAlarm{now} : PeriodicAlarm{}}),
        now_{std::move(now)},
        start_time_{now_ ? now_() : 0} {}

  Snapshot ToSnapshot() const {
    Snapshot snapshot;
    snapshot.elapsed_ms = ElapsedMs();
    snapshot.stop_reason = StopReason();
    snapshot.node_limit = node_limit_;
    snapshot.threads.reserve(thread_states_.size());
    for (const auto& state : thread_states_) {
      snapshot.threads.push_back({state.time_limit_ms, state.alarm.ToSnapshot()});
    }
    return snapshot;
  }

  /// 時計は実時計（`PeriodicAlarm::DefaultNowMs`）に切り替わる。
  /// スレッド数は構築時と同じであること。`node_check_interval_` は再計算せず、値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    assert(snapshot.threads.size() == thread_states_.size());
    now_ = PeriodicAlarm::DefaultNowMs;
    start_time_ = now_() - static_cast<std::uint64_t>(snapshot.elapsed_ms);
    node_limit_ = snapshot.node_limit;
    for (std::size_t i = 0; i < thread_states_.size() && i < snapshot.threads.size(); ++i) {
      thread_states_[i].time_limit_ms = snapshot.threads[i].time_limit_ms;
      thread_states_[i].alarm.Restore(snapshot.threads[i].alarm);
    }
    stop_reason_.store(snapshot.stop_reason);
  }

  void Start() {
    replay_work_only_.store(false, std::memory_order_relaxed);
    pv_deadline_ms_.store(kNoDeadline, std::memory_order_relaxed);
    for (auto& state : thread_states_) {
      state.alarm.Start(100);
      state.node_check_remain = 0;
      state.deadline_check_remain = 0;
    }
    stop_reason_.store(kNone, std::memory_order_release);
  }

  void SignalSolutionFound() { stop_reason_.fetch_or(kSolutionFound, std::memory_order_release); }

  void ResetSolutionFound() { stop_reason_.fetch_and(~kSolutionFound, std::memory_order_release); }

  /// 通常TTの隔離が必要な内部異常。外部stopとは別の停止理由として保持する。
  void SignalPvIntegrityFailure() { stop_reason_.fetch_or(kPvIntegrityFailure, std::memory_order_release); }

  /// 終了時刻を現在から少なくとも `grace_ms` 先まで延ばす。
  /// 各スレッドの `time_limit_ms` は非 atomic のため、`ShouldStop()` が呼ばれない静止中にだけ呼ぶこと
  /// （区間内呼び出しは `AssertQuiescent()` が検出する。理由は `ConcurrentPhase` を参照）。
  void ExtendTimeLimit(TimePoint grace_ms) {
    phase_.AssertQuiescent();
    const auto elapsed = ElapsedMs();
    const auto extended_limit = elapsed + grace_ms;
    for (auto& state : thread_states_) {
      state.time_limit_ms = std::max(state.time_limit_ms, extended_limit);
    }
    stop_reason_.fetch_and(~kTimeLimit, std::memory_order_release);
  }

  /// 並行区間（`DispatchAll` の enqueue から合流まで）を表すフェーズ状態。`SearchCoordinator` が入退場する。
  ConcurrentPhase& GetConcurrentPhase() { return phase_; }

  /// 停止判定と同じ時計による残時間。停止理由やdeadlineは変更しない。
  TimePoint RemainingMs(std::uint32_t thread_id) const {
    return std::max<TimePoint>(0, thread_states_[thread_id].time_limit_ms - ElapsedMs());
  }

  // 時計による停止だけを外す。外部stopとnode上限は有効のまま。保存TT再生と手順構築中の通常goが使う。
  // フラグは atomic のため、sub thread の実行中に切り替えても data race にはならない。
  bool SetReplayWorkOnly(bool value) {
    const bool previous = replay_work_only_.exchange(value, std::memory_order_relaxed);
    if (value) {
      stop_reason_.fetch_and(~kTimeLimit, std::memory_order_release);
    }
    return previous;
  }

  /// 時計による停止を外している間も守る期限（探索開始からの経過ms）。超えると `kTimeLimit` で止まる。
  /// 時計を外している間だけ効く。`Start()` で解除される。
  void SetPvDeadline(TimePoint deadline_ms) { pv_deadline_ms_.store(deadline_ms, std::memory_order_relaxed); }

  /// 明示node上限が有効か。担当内counterを共有しない並列queryの選択に使う。
  bool HasNodeLimit() const { return node_limit_ != std::numeric_limits<std::uint64_t>::max(); }

  /// 時計の間引き周期を待たずに分かる停止要求（停止理由・外部stop・node上限）があるか。時計は読まない。
  bool IsStopRequestedCheap() const {
    return stop_reason_.load(std::memory_order_acquire) != kNone || (stop_ && stop_->load(std::memory_order_acquire)) ||
           (node_limit_ != std::numeric_limits<std::uint64_t>::max() && counter_.NodeCount() >= node_limit_);
  }

  bool ShouldStop(std::uint32_t thread_id, bool force_check = false) {
    const bool replay_work_only = replay_work_only_.load(std::memory_order_relaxed);
    if (replay_work_only && stop_ && stop_->load(std::memory_order_acquire)) {
      stop_reason_.fetch_or(kThreadsStop, std::memory_order_release);
    }
    const auto stop = stop_reason_.load(std::memory_order_acquire);
    if (stop != kNone) {
      return true;
    }
    // ノード制限の集計(全スレッドのatomic counterのload)は、各スレッドで node_check_interval_ 回に1回だけ行う。
    // 初回呼び出し・force_check では必ず確認する。ShouldStop は概ね1ノードにつき1回呼ばれるので、
    // 最大超過量は概ね「スレッド数 x (node_check_interval_ - 1)」ノード。
    // 周期は min(4096, 上限 / (8 x スレッド数)) で、小さい上限でも超過は上限の1/8程度に収まる。
    auto& state = thread_states_[thread_id];
    if (node_limit_ != std::numeric_limits<std::uint64_t>::max()) {
      if (state.node_check_remain == 0 || force_check) {
        state.node_check_remain = node_check_interval_;
        if (counter_.NodeCount() >= node_limit_) {
          stop_reason_.fetch_or(kNodeLimit, std::memory_order_release);
          return true;
        }
      }
      --state.node_check_remain;
    }
    if (replay_work_only) {
      // 手順構築の期限だけは、間引き周期(100 ms x 2048 回)を待たず少ない呼出しごとに時計を読む。
      // 1回の呼出しが重い区間（修復の検証など）でも、期限の検知が遅れすぎないようにするため。
      const auto deadline = pv_deadline_ms_.load(std::memory_order_relaxed);
      if (deadline == kNoDeadline) {
        return false;
      }
      if (state.deadline_check_remain > 0 && !force_check) {
        --state.deadline_check_remain;
        return false;
      }
      state.deadline_check_remain = kDeadlineCheckInterval - 1;
      if (ElapsedMs() < deadline) {
        return false;
      }
      stop_reason_.fetch_or(kTimeLimit, std::memory_order_release);
      return true;
    }
    if (!state.alarm.Tick() && !force_check) {
      return false;
    }

    const auto elapsed = ElapsedMs();
    std::uint32_t reason = 0;
    if (elapsed >= state.time_limit_ms) {
      reason |= kTimeLimit;
    }
    if (stop_ && stop_->load(std::memory_order_acquire)) {
      reason |= kThreadsStop;
    }
    if (reason != 0) {
      stop_reason_.fetch_or(reason, std::memory_order_release);
    }
    return reason != 0;
  }

  /// `ShouldStop()` の間引きを待たず、外部 stop（`Threads.stop`）を直接読んで `kThreadsStop` に反映する。
  /// 探索終了後の最終応答など、最新の停止要求を知りたい場面で使う。
  bool IsExternalStopRequested() {
    if (stop_ && stop_->load(std::memory_order_acquire)) {
      stop_reason_.fetch_or(kThreadsStop, std::memory_order_release);
    }
    return (stop_reason_.load(std::memory_order_acquire) & kThreadsStop) != 0;
  }

  /// 外部stopのflagを直接読む。停止理由や間引き状態は変更しない。
  bool IsStopFlagRaised() const { return stop_ && stop_->load(std::memory_order_acquire); }

  std::uint32_t StopReason() const { return stop_reason_.load(std::memory_order_acquire); }

 private:
  TimePoint ElapsedMs() const {
    return now_ ? static_cast<TimePoint>(now_() - start_time_) : Time.elapsed_from_ponderhit();
  }

  struct alignas(64) ThreadState {
    TimePoint time_limit_ms{};
    PeriodicAlarm alarm{};
    std::uint32_t node_check_remain{};
    std::uint32_t deadline_check_remain{};
  };
  static_assert(alignof(ThreadState) >= 64);
  static_assert(sizeof(ThreadState) % 64 == 0);

  static constexpr std::uint32_t kMaxNodeCheckInterval = 4096;
  static constexpr std::uint32_t kDeadlineCheckInterval = 64;
  static constexpr TimePoint kNoDeadline = std::numeric_limits<TimePoint>::max();

  static std::uint32_t CalcNodeCheckInterval(std::uint64_t node_limit, std::uint32_t num_threads) {
    const std::uint64_t threads = std::max<std::uint32_t>(num_threads, 1);
    return static_cast<std::uint32_t>(std::clamp<std::uint64_t>(node_limit / (8 * threads), 1, kMaxNodeCheckInterval));
  }

  std::atomic_bool replay_work_only_{false};
  std::atomic<TimePoint> pv_deadline_ms_{kNoDeadline};
  [[no_unique_address]] ConcurrentPhase phase_{};
  NodeCounter& counter_;
  std::atomic_bool* stop_{};
  std::uint64_t node_limit_{};
  std::uint32_t node_check_interval_{};
  std::vector<ThreadState> thread_states_{};
  PeriodicAlarm::Now now_;
  std::uint64_t start_time_{};
  alignas(64) std::atomic<std::uint32_t> stop_reason_{};
};

}  // namespace komori::search
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers)

#endif  // KOMORI_SEARCH_MONITOR_STOP_CONTROLLER_HPP_
