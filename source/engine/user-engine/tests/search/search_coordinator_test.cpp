#include "komori/search/engine/search_coordinator.hpp"

#include <atomic>
#include <chrono>
#include <limits>
#include <memory>
#include <thread>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
constexpr std::uint32_t kNumThreads = 2;

class SearchCoordinatorTest : public ::testing::Test {
 protected:
  SearchCoordinatorTest() {
    tt_.Resize(16);
    // DispatchAll は呼び出し側が main core に根の expansion を積んでいる前提で動く。
    core_.PushExpansion(*n_, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  }

  tt::SearchResult DispatchAllWithSubThread(SearchCoordinator& coordinator, const SearchRequest& request) {
    // SearchCore は大きいためスタックではなくヒープに置く。
    const auto sub_node =
        std::make_unique<::TestNode>("8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode);
    const auto sub_core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 1, false, false, 1, false);
    std::thread sub{[&] { coordinator.SearchSubThread(**sub_node, *sub_core, 1); }};
    tt::SearchResult result{};
    const bool finished =
        ParallelExecute(std::chrono::seconds{10}, [&] { result = coordinator.DispatchAll(*n_, core_, request); });
    coordinator.Stop();
    if (finished) {
      sub.join();
    } else {
      sub.detach();
    }
    EXPECT_TRUE(finished);
    return result;
  }

  std::atomic_uint64_t nodes_{0};
  std::atomic_uint64_t sub_nodes_{0};
  NodeCounters node_counters_{&nodes_, &sub_nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                         &stop_,
                         /*tt_capacity=*/1,
                         /*pv_interval_ms=*/1000,
                         /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                         std::numeric_limits<std::uint64_t>::max(),
                         kNumThreads};
  SearchCore core_{monitor_, tt_, root_moves_, 0, false, false, 1, false};
  ::TestNode n_{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
};
}  // namespace

// Stop() 後は worker が enqueue されないため、barrier が完了せず永久に待つ不具合の回帰テスト。
TEST_F(SearchCoordinatorTest, DispatchAllAfterStopDoesNotHang) {
  SearchCoordinator coordinator{kNumThreads};
  coordinator.Stop();
  const bool finished = ParallelExecute(std::chrono::seconds{10}, [&] { coordinator.DispatchAll(*n_, core_, {}); });
  EXPECT_TRUE(finished);
}

TEST_F(SearchCoordinatorTest, DispatchAllWithSubThreadsCompletes) {
  SearchCoordinator coordinator{kNumThreads};
  // SearchCore は大きいためスタックではなくヒープに置く。
  const auto sub_node = std::make_unique<::TestNode>("8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode);
  const auto sub_core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 1, false, false, 1, false);
  std::thread sub{[&] { coordinator.SearchSubThread(**sub_node, *sub_core, 1); }};
  const bool finished = ParallelExecute(std::chrono::seconds{10}, [&] { coordinator.DispatchAll(*n_, core_, {}); });
  coordinator.Stop();
  if (finished) {
    sub.join();
  } else {
    sub.detach();
  }
  EXPECT_TRUE(finished);
}

// sub thread が Work() の待機中に Stop() され、その後に DispatchAll を呼んでも待ち続けず、sub thread も合流できる。
TEST_F(SearchCoordinatorTest, StopWhileSubThreadIdleThenDispatchAllCompletes) {
  SearchCoordinator coordinator{kNumThreads};
  const auto sub_node = std::make_unique<::TestNode>("8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode);
  const auto sub_core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 1, false, false, 1, false);
  std::atomic_bool sub_returned{false};
  std::thread sub{[&] {
    coordinator.SearchSubThread(**sub_node, *sub_core, 1);
    sub_returned.store(true);
  }};
  coordinator.Stop();
  const bool finished = ParallelExecute(std::chrono::seconds{10}, [&] { coordinator.DispatchAll(*n_, core_, {}); });
  EXPECT_TRUE(finished);
  if (finished) {
    sub.join();
    EXPECT_TRUE(sub_returned.load());
  } else {
    sub.detach();
  }
}

// Stop() 後の DispatchAll は並行区間に入って即座に出る。その後は区間外なので ExtendTimeLimit を呼べる。
TEST_F(SearchCoordinatorTest, ExtendTimeLimitIsAllowedAfterDispatchAllAfterStop) {
  SearchCoordinator coordinator{kNumThreads};
  coordinator.SetConcurrentPhase(&monitor_.GetConcurrentPhase());
  coordinator.Stop();
  const bool finished = ParallelExecute(std::chrono::seconds{10}, [&] { coordinator.DispatchAll(*n_, core_, {}); });
  ASSERT_TRUE(finished);
  EXPECT_FALSE(monitor_.GetConcurrentPhase().IsActive());
  monitor_.ExtendTimeLimit(1000);
}

// DispatchAll の enqueue から合流までは並行区間であり、合流後は区間外へ戻る。
TEST_F(SearchCoordinatorTest, DispatchAllMarksConcurrentPhaseUntilJoin) {
  SearchCoordinator coordinator{kNumThreads};
  coordinator.SetConcurrentPhase(&monitor_.GetConcurrentPhase());
  const auto sub_node = std::make_unique<::TestNode>("8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode);
  const auto sub_core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 1, false, false, 1, false);

  // DispatchAll より先に enqueue した probe を sub thread が先に実行する。DispatchAll が区間へ入るまで待つので、
  // 区間内で実行されたことを確認できる。NDEBUG では IsActive() が常に false のため、観測は debug build だけで行う。
  std::atomic_bool probe_done{false};
  std::atomic_bool probe_saw_active{false};
  coordinator.DispatchSingle([&](Node&, SearchCore&) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (!monitor_.GetConcurrentPhase().IsActive() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    probe_saw_active.store(monitor_.GetConcurrentPhase().IsActive());
    probe_done.store(true);
  });
  std::thread sub{[&] { coordinator.SearchSubThread(**sub_node, *sub_core, 1); }};
  const bool finished = ParallelExecute(std::chrono::seconds{10}, [&] { coordinator.DispatchAll(*n_, core_, {}); });
  coordinator.Stop();
  if (finished) {
    sub.join();
  } else {
    sub.detach();
  }
  ASSERT_TRUE(finished);
  EXPECT_TRUE(probe_done.load());
#ifndef NDEBUG
  EXPECT_TRUE(probe_saw_active.load());
#endif
  EXPECT_FALSE(monitor_.GetConcurrentPhase().IsActive());
  monitor_.ExtendTimeLimit(1000);
}

// 合流後の根の結果が、1 手詰めの証明済みとして返る。
TEST_F(SearchCoordinatorTest, DispatchAllReturnsMergedProvenRootResult) {
  SearchCoordinator coordinator{kNumThreads};
  const auto result = DispatchAllWithSubThread(coordinator, {});
  ASSERT_TRUE(result.IsFinal());
  EXPECT_EQ(result.Pn(), 0U);
  EXPECT_EQ(result.GetProvenData().len, MateLen{1});
  EXPECT_EQ(result.GetProvenData().pv_move, USI::to_move(n_.Pos(), "2c1b"));
}

// 除外手は合流後の根の結果にも効く。除外した手が根の詰み手として返らない。
TEST_F(SearchCoordinatorTest, DispatchAllHonorsExcludedMovesInMergedRootResult) {
  SearchCoordinator coordinator{kNumThreads};
  const Move mate_move = USI::to_move(n_.Pos(), "2c1b");
  SearchRequest request{};
  request.excluded_moves.insert(mate_move);
  const auto result = DispatchAllWithSubThread(coordinator, request);
  ASSERT_TRUE(result.IsFinal());
  EXPECT_EQ(result.Pn(), 0U);
  EXPECT_EQ(result.GetProvenData().len, MateLen{1});
  EXPECT_NE(result.GetProvenData().pv_move, mate_move);
}
}  // namespace komori::search
