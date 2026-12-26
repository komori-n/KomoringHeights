#include <atomic>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

struct CapturingOutput : EngineOutputInterface {
  std::vector<std::string> messages;

  void operator()(const SearchState&, const MultiPVInfo&) override {}
  void operator()(const SearchState&, std::string_view message) override { messages.emplace_back(message); }
  void OutputResult(const SearchState&, MovesFromRootView) override {}
  void SetMateSearch(bool) override {}

  /// 全工程の診断行にある `name` の値の合計。診断行が 1 つも無ければ nullopt。
  std::optional<std::uint64_t> SumCounter(std::string_view name) const {
    const std::string key = " " + std::string{name} + "=";
    std::optional<std::uint64_t> sum;
    for (const std::string& message : messages) {
      if (const std::size_t pos = message.find(key); pos != std::string::npos) {
        sum = sum.value_or(0) + std::stoull(message.substr(pos + key.size()));
      }
    }
    return sum;
  }
};

class CompleteChainReconstructTest : public testing::Test {
 protected:
  CompleteChainReconstructTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, 4, false} {
    tt_.Resize(16);
  }

  tt::ProvenData Solve(Node& n) {
    core_.PushExpansion(n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const tt::SearchResult result = core_.IterativeDeepeningSearch(n, {});
    core_.PopExpansion();
    EXPECT_EQ(result.Pn(), 0U);
    return result.GetProvenData();
  }

  std::optional<MovesFromRoot> Construct(Node& n, MateLen len, CapturingOutput& output) {
    LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, n, VisitState::kFirstVisit, MateLen::MaxLen()};
    EngineOption option{};
    option.diag.debug_output = true;
    SearchInfoReporter reporter{output,
                                monitor_,
                                tt_,
                                root_expansion,
                                option,
                                root_moves_,
                                ScoreMaker{option.score_calculation, n.GetNodeType()}};
    core_.SetReporter(&reporter);
    auto pv = core_.ConstructPv(n, {len, kAlwaysTrue});
    core_.SetReporter(nullptr);
    return pv;
  }

  static void ExpectAllReconstructsHit(const CapturingOutput& output) {
    const auto attempts = output.SumCounter("resolve_mate_complete_chain_reconstruct_attempts");
    const auto hits = output.SumCounter("resolve_mate_complete_chain_reconstruct_hits");
    ASSERT_TRUE(attempts.has_value());
    ASSERT_TRUE(hits.has_value());
    EXPECT_GT(*attempts, 0U);
    EXPECT_EQ(*hits, *attempts);
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

TEST_F(CompleteChainReconstructTest, ReconstructsParentFromReselectedChild) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const Move check = Solve(*n).pv_move;
  const auto check_scope = n->DoMoveScoped(check);
  const tt::SearchResult parent = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(parent.Pn(), 0U);
  const tt::ProvenData data = parent.GetProvenData();

  // 完成鎖の手だけを、より短く詰む別の受けに差し替える。監査は正しい受けを選び直して親を組み直す。
  Move stale_move = MOVE_NONE;
  for (const ExtMove response : MoveList<LEGAL_ALL>{n->Pos()}) {
    const tt::SearchResult child = tt_.RetrieveAfter<LookupMode::kExactLen>(*n, response.move).result;
    if (response.move != data.pv_move && child.Pn() == 0 && child.GetProvenData().len < data.len - 1) {
      stale_move = response.move;
    }
  }
  ASSERT_NE(stale_move, MOVE_NONE);
  ASSERT_TRUE(core_.ConstructPv(*n, {data.len}).has_value());
  tt_.StoreProtected(*n, tt::SearchResult::MakeProven(data.proof_hand, data.len, data.unused, stale_move),
                     /*pv_chain_complete=*/true);

  CapturingOutput output;
  const auto pv = Construct(*n, data.len, output);

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), static_cast<std::size_t>(data.len.Len()));
  EXPECT_EQ(pv->front(), data.pv_move);
  ExpectAllReconstructsHit(output);
}

TEST_F(CompleteChainReconstructTest, ReconstructsParentFromTerminalChild) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const Move check = Solve(*n).pv_move;
  const auto check_scope = n->DoMoveScoped(check);
  const MateLen len = tt_.Retrieve<LookupMode::kExactLen>(*n).result.GetProvenData().len;
  const auto baseline = core_.ConstructPv(*n, {len});
  ASSERT_TRUE(baseline.has_value());
  ASSERT_EQ(baseline->size(), static_cast<std::size_t>(len.Len()));

  // 詰み上がりの直前の OR 局面で、完成鎖の手を詰まない王手に差し替える。選び直した手の子は詰み上がりになる。
  const std::vector<Move> prefix(baseline->begin(), std::prev(baseline->end()));
  for (const Move move : prefix) {
    n->DoMove(move);
  }
  Move stale_move = MOVE_NONE;
  for (const ExtMove move : MovePicker{*n}) {
    const auto move_scope = n->DoMoveScoped(move.move);
    if (MoveList<LEGAL_ALL>{n->Pos()}.size() != 0) {
      stale_move = move.move;
      break;
    }
  }
  std::vector<tt::SearchResult> stale_chains;
  tt_.ForEachEntry(*n, [&](const tt::Context&, const tt::EntrySnapshot& entry, std::size_t) {
    if (entry.IsProven() && entry.IsPvChainComplete() && entry.ProvenLen() == MateLen{1}) {
      stale_chains.push_back(tt::SearchResult::MakeProven(entry.GetHand(), MateLen{1}, entry.Unused(), stale_move));
    }
  });
  for (const tt::SearchResult& stale : stale_chains) {
    tt_.StoreProtected(*n, stale, /*pv_chain_complete=*/true, /*replace_complete=*/true);
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    n->UndoMove();
  }
  ASSERT_NE(stale_move, MOVE_NONE);
  ASSERT_FALSE(stale_chains.empty());

  CapturingOutput output;
  const auto pv = Construct(*n, len, output);

  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(pv->size(), baseline->size());
  EXPECT_NE(pv->back(), stale_move);
  ExpectAllReconstructsHit(output);
}

TEST(HasCompleteWitnessTest, EmptyWitnessIsCompleteOnlyForTerminalMate) {
  NodeValue terminal;
  terminal.len = MateLen::Zero();
  EXPECT_TRUE(HasCompleteWitness(terminal, nullptr));

  NodeValue unfinished = terminal;
  unfinished.len = MateLen{1};
  EXPECT_FALSE(HasCompleteWitness(unfinished, nullptr));

  NodeValue unproven = terminal;
  unproven.pn = 1;
  EXPECT_FALSE(HasCompleteWitness(unproven, nullptr));
}
}  // namespace
}  // namespace komori::search
