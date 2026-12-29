#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <search.h>

#include "komori/search/construct/port/retsq_oracle.hpp"
#include "komori/search/core/search_core.hpp"
#include "komori/search/engine/komoring_heights.hpp"
#include "komori/search/expansion/local_expansion.hpp"
#include "komori/search/params/engine_option.hpp"
#include "komori/search/pv/budget/proof_limits.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

TEST(PvProofLimitsTest, ConstructionReadsShrinkOnlyForLongAndLightProofs) {
  EXPECT_EQ(ConstructionReadDivisor({99, 0}), 1U);
  EXPECT_EQ(ConstructionReadDivisor({100, 0}), 8U);
  EXPECT_EQ(ConstructionReadDivisor({1185, 31'999'999}), 8U);
  EXPECT_EQ(ConstructionReadDivisor({1185, 32'000'000}), 1U);
  // dificulu-06 の大きさの証明では割らない。
  EXPECT_EQ(ConstructionReadDivisor({117, 120'000'000}), 1U);
  // 証明の大きさが分からない構築では割らない。
  EXPECT_EQ(ConstructionReadDivisor({}), 1U);
}

TEST(PvProofLimitsTest, HeavyProofGetsOneShortRootRead) {
  const auto light = RootDfpnReadLimits({43, 31'999'999});
  EXPECT_EQ(light.first, 3'000'000U);
  EXPECT_EQ(light.second, 5'000'000U);
  // dificulu-03 の証明は約 3.4 億 node で、800 万読みでも決まらない。
  const auto heavy = RootDfpnReadLimits({41, 32'000'000});
  EXPECT_EQ(heavy.first, 1'000'000U);
  EXPECT_EQ(heavy.second, 0U);
}

TEST(PvProofLimitsTest, RootReadGrowthSeparatesFastAndSlowProblems) {
  // やねうら王 mate11-03#69816 の、9手の問いと7手までの問い。
  EXPECT_TRUE(RootReadsGrowFast(309'806, 20'219));
  // 図巧1番の、47手の問いと45手までの問い。
  EXPECT_FALSE(RootReadsGrowFast(713'298, 905'579));
  // 答えの出た問いが無ければ、増え方は分からない。
  EXPECT_FALSE(RootReadsGrowFast(0, 0));
}

TEST(PvProofLimitsTest, LengthBoundsAreUsedOnlyForShortProofs) {
  EXPECT_TRUE(UsesLengthBounds(1));
  EXPECT_TRUE(UsesLengthBounds(99));
  EXPECT_FALSE(UsesLengthBounds(100));
  EXPECT_FALSE(UsesLengthBounds(1525));
}

TEST(PvProofLimitsTest, ShorterProofRoundGrowsWithNodesOfFoundRounds) {
  constexpr std::uint64_t kLeft = 100'000'000;
  EXPECT_EQ(ShorterProofRoundLimit(kLeft, 0, true), 4'000'000U);
  EXPECT_EQ(ShorterProofRoundLimit(kLeft, 250'000, true), 4'000'000U);
  EXPECT_EQ(ShorterProofRoundLimit(5'000'000, 1'000'000, true), 5'000'000U);
  // やねうら王 mate11-03#28497 は、13手の証明までの合計が約180万 node のとき、11手の証明に約1800万 node かかる。
  EXPECT_GE(ShorterProofRoundLimit(kLeft, 1'800'000, true), 20'000'000U);
}

TEST(PvProofLimitsTest, ShorterProofRoundIsCheaperIfFloorCannotReach) {
  constexpr std::uint64_t kLeft = 100'000'000;
  EXPECT_EQ(ShorterProofRoundLimit(kLeft, 0, false), 1'000'000U);
  EXPECT_EQ(ShorterProofRoundLimit(kLeft, 1'800'000, false), ShorterProofRoundLimit(kLeft, 1'800'000, true));
  // dificulu-04 は、41手の証明までの合計が約25万 node のとき、39手の証明に約260万 node かかる。
  EXPECT_GE(ShorterProofRoundLimit(kLeft, 250'000, false), 4'000'000U);
}

TEST(PvProofLimitsTest, RootRereadShrinksOnlyAfterUndecidedFirstRead) {
  EXPECT_EQ(RootRereadLimit(false), 2'000'000U);
  EXPECT_EQ(RootRereadLimit(true), 250'000U);
}

class PvProofLimitsCoreTest : public testing::Test {
 protected:
  PvProofLimitsCoreTest() { tt_.Resize(16); }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                         &stop_,
                         /*pv_interval_ms=*/1000,
                         /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                         std::numeric_limits<std::uint64_t>::max(),
                         /*num_threads=*/1};
  SearchCore core_{monitor_, tt_, root_moves_, 0, false, 1, false};

  MateLen ProveAndStore(Node& n) {
    n.Pos().set_nodes(&nodes_);
    core_.PushExpansion(n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto proof = core_.IterativeDeepeningSearch(n, {});
    core_.PopExpansion();
    EXPECT_EQ(proof.Pn(), 0U);
    tt_.Store(n, proof);
    return proof.GetProvenData().len;
  }
};

// 無双75番(225手)。このファイルの読みの数では決まらない。
constexpr const char* kMusou75 = "1pg2p1l1/3gG1n2/6S2/1Sbp5/2p2s2L/1l2P1+p2/LR4+R2/k6P1/2+p+s1G1+p1 b B6P3n3p 1";

/// 読みの上限が尽きるまでに読む数。
std::uint64_t ReadsUntilExhausted(PvCorePort& core, std::uint64_t read_limit) {
  ::TestNode n{kMusou75, NodeType::kOrNode};
  auto solver = core.MakeMemoExactSolver(read_limit);
  EXPECT_EQ(solver.Shortest(*n, 99), -2);
  return solver.TotalReads() - 1;  // 上限を超えた1読みで止まる。
}

TEST_F(PvProofLimitsCoreTest, ReadDivisorAppliesToSolversOfDerivedCores) {
  EXPECT_EQ(ReadsUntilExhausted(core_, 8000), 8000U);
  core_.SetConstructionReadDivisor(8);
  EXPECT_EQ(ReadsUntilExhausted(core_, 8000), 1000U);
  PvCorePort& port = core_;
  const auto private_core = port.MakePrivateCore(tt_, root_moves_);
  EXPECT_EQ(ReadsUntilExhausted(*private_core, 8000), 1000U);
  const auto probe_core = port.MakeProbeCore(tt_, root_moves_, 0, false);
  EXPECT_EQ(ReadsUntilExhausted(*probe_core, 8000), 1000U);
}

// 途中の下界は外側の読みの手数で、返却局面の入れ子の読みの手数に変わらない。
TEST_F(PvProofLimitsCoreTest, GiveUpSeesRisingFloorAndLeavesNoStopCheck) {
  ::TestNode n{kMusou75, NodeType::kOrNode};
  RetSqOracle oracle{core_, 100'000};
  std::vector<int> floors;
  const auto answer = oracle.ShortestUnless(*n, 99, [&](std::uint64_t reads) {
    floors.push_back(oracle.Solver().ShortestFloor());
    return reads >= 40'000;
  });
  EXPECT_TRUE(answer.budget_out);
  EXPECT_EQ(oracle.TotalReads(), 40'960U);
  ASSERT_EQ(floors.size(), 10U);
  EXPECT_TRUE(std::is_sorted(floors.begin(), floors.end()));
  EXPECT_LT(floors.front(), floors.back());
  EXPECT_EQ(floors.back(), oracle.Solver().ShortestFloor());

  oracle.ResetBudget(50'000);
  EXPECT_TRUE(oracle.Shortest(*n, 99).budget_out);
  EXPECT_EQ(oracle.TotalReads(), 40'960U + 50'001U);
  EXPECT_EQ(floors.size(), 10U);
}

struct RootRereadOutput : EngineOutputInterface {
  std::atomic_bool* stop{nullptr};
  std::uint64_t reads{0};  ///< 構築の根の読み直しの読み数。調べるのはここまでなので、出たら探索を止める

  void operator()(const SearchState&, const MultiPVInfo&) override {}
  void operator()(const SearchState&, std::string_view message) override {
    constexpr std::string_view kReadsKey = " reads=";
    if (message.find("pv memo root retsq: ") != std::string_view::npos) {
      reads = std::stoull(std::string{message.substr(message.find(kReadsKey) + kReadsKey.size())});
      *stop = true;
    }
  }
  void OutputResult(const SearchState&, MovesFromRootView) override {}
  void SetMateSearch(bool) override {}
};

class RootRereadTest : public PvProofLimitsCoreTest, public testing::WithParamInterface<bool> {};

// v6 unsound の 17 手詰。構築の根の読み直しは約 31 万読みで決まるので、下げた上限を超える。
TEST_P(RootRereadTest, ContinuesUnlessFirstReadWasUndecided) {
  Position pos;
  StateInfo state_info;
  pos.set("9/9/9/5Rp2/5gk2/7gG/6N2/6G2/8L b r2b4s3n3l17p 1", &state_info, Threads[0]);
  Node n{pos, NodeType::kOrNode};  // 読み直すのは深さ 0 の構築だけ。
  const auto core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, 4, true);
  const PvConstructionRequest request{ProveAndStore(n),
                                      [&n](const MovesFromRoot& pv) { return ValidatePvSuffix(n, pv, nullptr); }};
  EngineOption option{};
  option.diag.debug_output = true;
  RootRereadOutput output;
  output.stop = &stop_;
  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, n, VisitState::kFirstVisit, MateLen::MaxLen()};
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n.GetNodeType()}};
  core->SetReporter(&reporter);
  const bool undecided = GetParam();
  core->SetFirstRootReadUndecided(undecided);
  EXPECT_TRUE(core->ConstructPv(n, request).has_value());
  EXPECT_GE(output.reads, RootRereadLimit(true));
  EXPECT_EQ(output.reads < RootRereadLimit(true) + 10'000, undecided) << output.reads;
}

INSTANTIATE_TEST_SUITE_P(Cases, RootRereadTest, testing::Bool(), [](const auto& info) {
  return info.param ? "Undecided" : "Decided";
});

TEST_F(PvProofLimitsCoreTest, PrivateCoreInheritsFirstRootReadResult) {
  EXPECT_FALSE(core_.FirstRootReadUndecided());
  core_.SetFirstRootReadUndecided(true);
  EXPECT_TRUE(core_.MakePrivateCore(tt_, root_moves_)->FirstRootReadUndecided());
}

struct RootProofOutput : EngineOutputInterface {
  std::uint64_t nodes{0};  ///< 診断行 `root proof:` の node 数

  void operator()(const SearchState&, const MultiPVInfo&) override {}
  void operator()(const SearchState&, std::string_view message) override {
    constexpr std::string_view kNodesKey = " nodes=";
    if (message.find("root proof: ") == 0) {
      nodes = std::stoull(std::string{message.substr(message.find(kNodesKey) + kNodesKey.size())});
    }
  }
  void OutputResult(const SearchState&, MovesFromRootView) override {}
  void SetMateSearch(bool) override {}
};

class PvProofLimitsEngineTest : public testing::Test {
 protected:
  PvProofLimitsEngineTest() {
    Search::Limits = Search::LimitsType{};
    Search::Limits.mate = 10000;
    option_.hash_mb = 4;
    option_.threads = 1;
    option_.multi_pv = 1;
    option_.node_limit = std::numeric_limits<std::uint64_t>::max();
    option_.pv_interval_ms = 0;
    option_.score_calculation = ScoreCalculationMethod::kPonanza;
    option_.root_is_and_node_if_checked = true;
    option_.diag.debug_output = true;
  }
  ~PvProofLimitsEngineTest() override { Search::Limits = old_limits_; }

  /// 同じ 9 手詰を証明し、engine が記録した証明の node 数を返す。
  std::uint64_t ProveAndGetNodes(KomoringHeights& engine) {
    Position pos;
    StateInfo state_info;
    pos.set("7k1/9/8R/9/9/9/9/9/K8 b B 1", &state_info, Threads[0]);
    RootProofOutput output;
    auto& nodes = ResetSearchNodes();
    std::atomic_bool stop{false};
    pos.set_nodes(&nodes);
    engine.NewSearch(pos, output, NodeCounters{&nodes}, stop);
    engine.Search(pos, 0);
    return output.nodes;
  }

  Search::LimitsType old_limits_{Search::Limits};
  EngineOption option_{};
};

// 残った TT の証明を読むだけの探索でも、重い証明を軽いとみなさない。
TEST_F(PvProofLimitsEngineTest, ProofNodesIncludeSearchesThatFilledTt) {
  KomoringHeights engine;
  engine.Init(option_);
  const auto first = ProveAndGetNodes(engine);
  EXPECT_GT(first, 0U);
  EXPECT_GT(ProveAndGetNodes(engine), first);
  engine.Clear();
  EXPECT_EQ(ProveAndGetNodes(engine), first);
}

}  // namespace
}  // namespace komori::search
