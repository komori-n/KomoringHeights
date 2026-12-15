// 通常の詰み探索で自身が TCA を起こした局面が、延長終了後に元のしきい値へ戻すことを固定する。
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>

#include <gtest/gtest.h>
#include <thread.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/params/engine_option.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

// short1000 #198(機械生成の詰将棋局面)。
// TCA 延長後のしきい値復元があると 2,239 ノードで詰みを証明できるが、復元を外すと 15,545 ノードまで増える。
constexpr char kShort1000Rank198Sfen[] = "9/9/9/1+R2+R4/9/8+B/9/9/6B1k b 4g4s4n4l18p 1";

tt::SearchResult RunNormalSearch(const char* sfen, std::uint64_t node_limit, std::uint32_t tca_reset_min_depth) {
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  std::atomic_bool stop{false};
  auto tt = std::make_unique<tt::TranspositionTable>();
  tt->Resize(16);
  RootMoves root_moves{};
  Position pos;
  StateInfo state;
  pos.set(sfen, &state, Threads[0]);
  pos.set_nodes(&nodes);
  Node n{pos, NodeType::kOrNode, 33, 0};

  MoveList<CHECKS_ALL> legal_moves{pos};
  root_moves.NewSearch(Span<const ExtMove>{legal_moves.begin(), legal_moves.size()});

  auto monitor = std::make_unique<SearchMonitor>(Span<std::atomic_uint64_t*>{node_counters}, &stop,
                                                 /*tt_capacity=*/1,
                                                 /*pv_interval_ms=*/1000,
                                                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(), node_limit,
                                                 /*num_threads=*/1);
  auto core = std::make_unique<SearchCore>(*monitor, *tt, root_moves, 0, /*is_main_thread=*/true, false, 1, false);
  EngineOption option{};
  option.tca_reset_min_depth = tca_reset_min_depth;
  core->SetPvOptions(option);

  core->PushExpansion(n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto result = core->IterativeDeepeningSearch(n, {});
  core->PopExpansion();
  return result;
}

TEST(TcaThresholdRestoreTest, NormalSearchRestoresThresholdsAfterOwnExtension) {
  constexpr std::uint64_t kNodeLimit = 6000;

  const auto restored = RunNormalSearch(kShort1000Rank198Sfen, kNodeLimit, kDefaultTcaResetMinDepth);
  EXPECT_EQ(restored.Pn(), 0U);

  const auto without_restore =
      RunNormalSearch(kShort1000Rank198Sfen, kNodeLimit, static_cast<std::uint32_t>(kMaxDepthFromRoot));
  EXPECT_GT(without_restore.Pn(), 0U);
}

}  // namespace
}  // namespace komori::search
