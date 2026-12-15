#ifndef KOMORI_SEARCH_MONITOR_SEARCH_MONITOR_HPP_
#define KOMORI_SEARCH_MONITOR_SEARCH_MONITOR_HPP_

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

#include "komori/search/monitor/hashfull_checker.hpp"
#include "komori/search/monitor/node_counter.hpp"
#include "komori/search/monitor/print_scheduler.hpp"
#include "komori/search/monitor/search_monitor_defs.hpp"
#include "komori/search/monitor/stop_controller.hpp"
#include "komori/search/pv/budget/work_budget.hpp"

namespace komori::search {
class SearchMonitor {
 public:
  struct Snapshot {
    NodeCounter::Snapshot counter;
    StopController::Snapshot stopper;
    HashfullChecker::Snapshot hashfull;
    PrintScheduler::Snapshot printer;
  };

  SearchMonitor(Span<std::atomic_uint64_t*> nodes,
                std::atomic_bool* stop,
                std::uint64_t tt_capacity,
                std::uint64_t pv_interval_ms,
                TimePoint time_limit_ms,
                std::uint64_t node_limit,
                std::uint32_t num_threads,
                PeriodicAlarm::Now now = {})
      : counter_{nodes, CounterNow(now)},
        stopper_{counter_, stop, time_limit_ms, node_limit, num_threads, now},
        hashfull_{counter_, tt_capacity},
        printer_{pv_interval_ms, std::move(now)} {
    counter_.Start();
    hashfull_.ResetNext();
    stopper_.Start();
  }

  Snapshot ToSnapshot() const {
    return {counter_.ToSnapshot(), stopper_.ToSnapshot(), hashfull_.ToSnapshot(), printer_.ToSnapshot()};
  }

  /// `ToSnapshot()` の状態へ戻す。時計は実時計へ切り替わる。値の範囲は呼び出し側が検査する。
  void Restore(const Snapshot& snapshot) {
    counter_.Restore(snapshot.counter);
    stopper_.Restore(snapshot.stopper);
    hashfull_.Restore(snapshot.hashfull);
    printer_.Restore(snapshot.printer);
  }

  /// 外部stopのflagを直接読む。停止理由や間引き状態は変更しない。
  bool IsStopFlagRaised() const { return stopper_.IsStopFlagRaised(); }

  TimePoint ElapsedMs() const { return counter_.ElapsedMs(); }

  /// 全体deadlineの残時間。ノードカウンターとは異なる時計の場合も停止判定に従う。
  TimePoint RemainingMs(std::uint32_t thread_id) const { return stopper_.RemainingMs(thread_id); }

  std::uint64_t NodeCount() const { return counter_.NodeCount(); }

  /// Positionの診断counter差替後に元のcounterへ戻す。
  std::atomic_uint64_t* ThreadCounter(std::uint32_t thread_id) const { return counter_.ThreadCounter(thread_id); }
  /// ThreadCounter から戻したノード数の累計。診断出力が読む。
  void AddRolledBack(std::uint64_t nodes) { rolled_back_.fetch_add(nodes, std::memory_order_relaxed); }
  std::uint64_t RolledBackCount() const { return rolled_back_.load(std::memory_order_relaxed); }
  std::size_t ThreadCount() const { return counter_.ThreadCount(); }
  bool HasNodeLimit() const { return stopper_.HasNodeLimit(); }

  std::uint64_t Nps() const { return counter_.Nps(); }

  void SignalSolutionFound() { stopper_.SignalSolutionFound(); }

  void ResetSolutionFound() { stopper_.ResetSolutionFound(); }

  void SignalPvIntegrityFailure() { stopper_.SignalPvIntegrityFailure(); }

  /// 並行区間（`DispatchAll` の enqueue から合流まで）を表すフェーズ状態。`ExtendTimeLimit` はこの区間外でだけ呼ぶ。
  ConcurrentPhase& GetConcurrentPhase() { return stopper_.GetConcurrentPhase(); }

  void ExtendTimeLimit(TimePoint grace_ms) { stopper_.ExtendTimeLimit(grace_ms); }

  /// 時計による停止だけを外す。外部stopとnode上限は有効で、node counterの集計は変えない。
  /// 手順構築中の通常goが使う。sub threadの実行中に切り替えても安全。
  bool SetClockIgnored(bool value) { return stopper_.SetReplayWorkOnly(value); }

  /// 時計を外している間も守る期限。`go mate` の期限を手順構築でも守るために使う。
  void SetPvDeadline(TimePoint deadline_ms) { stopper_.SetPvDeadline(deadline_ms); }

  bool SetReplayWorkOnly(bool value) {
    counter_.SetReplayFrontOnly(value);
    return stopper_.SetReplayWorkOnly(value);
  }

  // 再使用する局所monitorだけを再開する。共有monitorには使わない。
  void RestartCooperativeLocalQuery() {
    counter_.Start();
    stopper_.Start();
    SetReplayWorkOnly(true);
  }

  /// 証明の修復や根の手の比較は `ConstructPv` の予算 scope の外で長く読むので、表示する区間を scope とは別に持つ。
  /// 主スレッドだけが作る。
  class PvPhaseScope {
   public:
    explicit PvPhaseScope(SearchMonitor& monitor) : monitor_{monitor}, previous_{monitor.pv_phase_} {
      monitor_.pv_phase_ = true;
    }
    PvPhaseScope(const PvPhaseScope&) = delete;
    PvPhaseScope& operator=(const PvPhaseScope&) = delete;
    ~PvPhaseScope() { monitor_.pv_phase_ = previous_; }

   private:
    SearchMonitor& monitor_;
    const bool previous_;
  };

  bool InPvPhase() const { return pv_phase_ || PvWorkBudget::Active(); }

  /// PV 中の主スレッドだけが、`PvInterval` ごとに通常の探索情報を表示する。
  void TickPvProgress(std::uint32_t thread_id) {
    if (thread_id == 0 && InPvPhase() && pv_progress_ && ShouldPrint()) {
      pv_progress_();
    }
  }

  /// GC 中と sub thread の合流待ちの表示。GC は entry を lock して詰め直すので、表示側は TT を辿ってはならない
  /// （`CanWalkTt()`）。呼び出しがまばらでも遅れないように、毎回時計を確認する。
  void TickBlockingProgress(std::uint32_t thread_id) {
    if (thread_id == 0 && pv_progress_ && printer_.ShouldPrintNow()) {
      counter_.RecordSnapshot();
      in_blocking_section_ = true;
      pv_progress_();
      in_blocking_section_ = false;
    }
  }

  /// 表示用の手順を TT から辿ってよいか。
  bool CanWalkTt() const { return !in_blocking_section_ && !InPvPhase(); }

  /// `force_check` は PV 候補の確定境界で使い、外部 stop と時計の間引きを待たない。
  bool ShouldStop(std::uint32_t thread_id, bool force_check = false) {
    // private探索も同じmonitorを使う。PV中の主スレッドだけが共有の表示周期を進める。
    TickPvProgress(thread_id);
    return stopper_.ShouldStop(thread_id, force_check);
  }

  /// 時計を読まずに分かる停止要求があるか。間引き中の停止判定が停止要求を見逃さないために使う。
  bool IsStopRequestedCheap() const { return stopper_.IsStopRequestedCheap(); }

  /// PV scope外の詰み探索用。PV専用の表示周期とthread_localを読まず、停止判定だけを行う。
  bool ShouldStopOrdinary(std::uint32_t thread_id) { return stopper_.ShouldStop(thread_id, false); }

  /// PV中の停止確認から通常の探索情報を表示する。
  void SetPvProgress(std::function<void()> progress) { pv_progress_ = std::move(progress); }

  std::uint32_t StopReason() const { return stopper_.StopReason(); }

  /// 外部stop（`Threads.stop`）が要求されたか。`ShouldStop()` の間引きを待たずに最新の値を返す。
  bool IsExternalStopRequested() { return stopper_.IsExternalStopRequested(); }

  bool ShouldPrint() {
    if (!printer_.ShouldPrint()) {
      return false;
    }
    counter_.RecordSnapshot();
    return true;
  }

  bool ShouldCheckHashfull() { return hashfull_.ShouldCheck(); }

  void ResetNextHashfullCheck() { hashfull_.ResetNext(); }
  /// node 数を `nodes` だけ戻した後、hashfull の次の確認も同じだけ戻す。
  void RewindNextHashfullCheck(std::uint64_t nodes) { hashfull_.RewindNext(nodes); }

 private:
  static NodeCounter::Now CounterNow(const PeriodicAlarm::Now& now) {
    if (!now) {
      return NodeCounter::Clock::now;
    }
    return [now] { return NodeCounter::Clock::time_point{std::chrono::milliseconds{now()}}; };
  }

  NodeCounter counter_;
  StopController stopper_;
  HashfullChecker hashfull_;
  PrintScheduler printer_;
  std::function<void()> pv_progress_;
  bool pv_phase_{false};
  bool in_blocking_section_{false};
  std::atomic_uint64_t rolled_back_{0};
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_MONITOR_SEARCH_MONITOR_HPP_
