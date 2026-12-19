#include "komori/search/engine/search_coordinator.hpp"

#include <chrono>
#include <mutex>

#include "komori/common/barrier.hpp"
#include "komori/search/core/search_core.hpp"
#include "komori/search/expansion/expansion_evaluator.hpp"
#include "komori/search/expansion/local_expansion.hpp"
#include "komori/shogi/node.hpp"

namespace komori::search {
namespace {
/// 合流待ちで表示の時刻を確認する間隔。
constexpr std::chrono::milliseconds kProgressPollInterval{50};
}  // namespace

void SearchCoordinator::SearchSubThread(Node& n, SearchCore& search_core, std::uint32_t /*thread_id*/) {
  task_queue_.Work(n, search_core);
}

void SearchCoordinator::DispatchSingle(const SearchRequest& request) {
  const auto task = [request](Node& n, SearchCore& core) {
    if (!core.ShouldStop()) {
      const EdgeCostScope edge_cost_scope;
      const ScopedExpansion expansion_scope{core, n, VisitState::kRevisited, MateLen::MaxLen(), RelaxedTag{}};
      core.IterativeDeepeningSearch(n, request.excluded_moves);
    }
  };
  // Stop() 後は enqueue されないが、停止中に探索を依頼する必要はないため戻り値は無視する。
  static_cast<void>(task_queue_.AddTask(task));
}

tt::SearchResult SearchCoordinator::DispatchAll(Node& n, SearchCore& main_core, const SearchRequest& request) {
  Barrier barrier{num_threads_};
  std::mutex merge_mutex{};
  auto& main_exp = main_core.GetTopExpansion();

  const auto worker_task = [&](Node& node, SearchCore& core) {
    if (!core.ShouldStop()) {
      const EdgeCostScope edge_cost_scope;
      core.PushExpansion(node, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
      core.IterativeDeepeningSearch(node, request.excluded_moves);
      core.SignalSolutionFound();

      {
        const std::lock_guard lock{merge_mutex};
        main_exp.MergeFinal(core.GetTopExpansion(), node);
      }
      core.PopExpansion();
    }
    barrier.Touch();
  };

  main_core.ResetSolutionFound();
  // enqueue から合流（barrier.Await）まで、sub thread が ShouldStop() を呼びうる。区間外でだけ ExtendTimeLimit できる。
  {
    const ConcurrentPhase::Scope phase_scope{phase_};
    {
      const std::lock_guard main_lock{merge_mutex};
      for (std::uint32_t i = 1; i < num_threads_; ++i) {
        // Stop() 後は worker が実行されないため、完了済みとして barrier に通知して Await() の永久待機を防ぐ。
        if (!task_queue_.AddTask(worker_task)) {
          barrier.Touch();
        }
      }
      const EdgeCostScope edge_cost_scope;
      main_core.IterativeDeepeningSearch(n, request.excluded_moves);
      main_core.SignalSolutionFound();
    }

    barrier.AwaitPolling(kProgressPollInterval, [&] {
      // 表示は `main_exp` を読むので、sub thread の `MergeFinal` と排他する。
      const std::lock_guard lock{merge_mutex};
      main_core.TickBlockingProgress();
    });
  }
  main_core.ResetSolutionFound();
  return Accumulate(main_exp.GetView(), n);
}

}  // namespace komori::search
