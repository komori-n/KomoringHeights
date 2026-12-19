#ifndef KOMORI_SEARCH_ENGINE_SEARCH_COORDINATOR_HPP_
#define KOMORI_SEARCH_ENGINE_SEARCH_COORDINATOR_HPP_

#include <cstdint>

#include "komori/search/core/busy_table.hpp"
#include "komori/search/core/search_core.hpp"
#include "komori/search/engine/search_request.hpp"
#include "komori/search/engine/shared_task_queue.hpp"
#include "komori/search/monitor/concurrent_phase.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {

/**
 * ワーカースレッドの管理とジョブ配布を担う。
 *
 * SearchCoordinator は「ジョブ配布と同期」に専念する。
 * 戦略（どのジョブを選ぶか、どの制約で探索するか）は外側の責務とし、
 * Coordinator 自身は受け取ったジョブをサブスレッドへ配るだけにする。
 *
 * - やること:
 *   - ワーカースレッド数の管理
 *   - 受け取ったタスク/探索要求の配布
 *   - スレッド間の同期・停止
 * - やらないこと:
 *   - どのジョブを実行するかの選択（戦略）
 *   - 探索戦略や手順の決定
 *
 * 将来手順構築などのジョブを追加する場合も、入口は「配布API」に留め、
 * どのジョブを投げるかの判断は外側で行う。
 */
class SearchCoordinator {
 public:
  SearchCoordinator() = default;

  explicit SearchCoordinator(std::uint32_t num_threads) { Reset(num_threads); }

  void Reset(std::uint32_t num_threads) {
    num_threads_ = num_threads;
    busy_table_.Reset(num_threads);
    task_queue_.Reset();
  }

  /// 他スレッドが探索中の局面を共有するテーブル。Coordinator が所有し、各 SearchCore へ参照を渡す
  BusyTable& GetBusyTable() { return busy_table_; }

  /// `DispatchAll` の実行区間を記録するフェーズ状態を設定する（nullptr で無効）。所有者は `StopController`
  void SetConcurrentPhase(ConcurrentPhase* phase) { phase_ = phase; }

  void Stop() { task_queue_.Stop(); }

  void SearchSubThread(Node& n, SearchCore& search_core, std::uint32_t thread_id);

  /// Stop() 後は実行せず false を返す。
  bool DispatchSingle(const std::function<void(Node&, SearchCore&)>& task) { return task_queue_.AddTask(task); }

  /// request をサブスレッド 1 つで非同期に実行する。
  void DispatchSingle(const SearchRequest& request);

  /// 全スレッドで探索を実行し、合流後の結果を返す。
  tt::SearchResult DispatchAll(Node& n, SearchCore& main_core, const SearchRequest& request);

 private:
  BusyTable busy_table_;
  SharedTaskQueue task_queue_;
  std::uint32_t num_threads_{1};
  ConcurrentPhase* phase_{};
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_ENGINE_SEARCH_COORDINATOR_HPP_
