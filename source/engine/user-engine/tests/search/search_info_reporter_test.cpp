#include "komori/search/report/search_info_reporter.hpp"

#include <array>
#include <atomic>
#include <limits>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/pv/budget/work_budget.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
TEST(SearchInfoReporterTest, MultiPvKeepsFinalizedAndProvisionalMateScoresSeparate) {
  for (const auto root_type : {NodeType::kOrNode, NodeType::kAndNode}) {
    std::atomic_uint64_t nodes{0};
    NodeCounters counts{&nodes};
    std::atomic_bool stop{false};
    SearchMonitor monitor{Span<std::atomic_uint64_t*>{counts},       &stop, 1, 0, std::numeric_limits<TimePoint>::max(),
                          std::numeric_limits<std::uint64_t>::max(), 1};
    tt::TranspositionTable tt;
    tt.Resize(1);
    TestNode n{"4k4/9/3RPR3/9/9/9/9/9/4K4 b G 1", root_type};
    LocalExpansion expansion{ExactLenTag{}, {}, tt, *n, VisitState::kFirstVisit, MateLen{1}};
    const std::array<ExtMove, 2> candidates{{
        {make_move(SQ_43, SQ_42, B_ROOK), 0},
        {make_move(SQ_63, SQ_62, B_ROOK), 0},
    }};
    RootMoves moves;
    moves.NewSearch(Span<const ExtMove>{candidates.data(), candidates.size()});
    const auto first = tt::SearchResult::MakeProven(n->OrHand(), MateLen{2}, 0);
    const auto second = tt::SearchResult::MakeProven(n->OrHand(), MateLen{6}, 0);
    MovesFromRoot first_pv;
    first_pv.Push(candidates[0].move);
    MovesFromRoot second_pv;
    second_pv.Push(candidates[1].move);
    moves[0].Freeze(ToView(first_pv), first);
    moves[1].UpdateResult(second);
    EngineOption option{};
    option.multi_pv = 2;
    option.enable_final_pv_construction = true;
    std::unordered_set<Move> failed_pvs;
    struct Output : EngineOutputInterface {
      MultiPVInfo lines;
      SearchState state;
      void operator()(const SearchState&, const MultiPVInfo& pv) override { lines = pv; }
      void operator()(const SearchState& s, std::string_view) override { state = s; }
      void OutputResult(const SearchState&, MovesFromRootView) override {}
      void SetMateSearch(bool) override {}
    } output;
    SearchInfoReporter reporter{
        output, monitor, tt, expansion, option, moves, ScoreMaker{option.score_calculation, root_type}, &failed_pvs};
    reporter.SetBestResult(second, true);
    reporter.UserStream() << "progress";
    EXPECT_TRUE(output.state.score_is_bound);
    EXPECT_EQ(output.state.score.has_value(), root_type == NodeType::kOrNode);
    reporter.SetBestResult(first);
    reporter.UserStream() << "progress";
    EXPECT_FALSE(output.state.score_is_bound);
    reporter.SetBestResult(tt::SearchResult::MakeUnknown(33, 4), true);
    reporter.UserStream() << "progress";
    EXPECT_FALSE(output.state.score_is_bound);
    reporter.SetBestResult(tt::SearchResult::MakeDisproven(HAND_ZERO), true);
    reporter.UserStream() << "progress";
    EXPECT_FALSE(output.state.score_is_bound);
    ASSERT_TRUE(output.state.score);
    EXPECT_EQ(output.state.score->GetValue(), kMaxDepthFromRoot);
    reporter.SetBestResult(tt::SearchResult::MakeProven(HAND_ZERO, MateLen::MaxLen(), 0), true);
    reporter.UserStream() << "progress";
    EXPECT_FALSE(output.state.score);
    reporter.OutputNodeState(*n);
    ASSERT_EQ(output.lines.size(), 2U);
    const auto final_line = root_type == NodeType::kOrNode ? 0U : 1U;
    const auto pending_line = 1U - final_line;
    ASSERT_TRUE(output.lines[final_line].score);
    EXPECT_EQ(output.lines[final_line].score->GetValue(), 3);
    EXPECT_FALSE(output.lines[final_line].score_is_bound);
    ASSERT_TRUE(output.lines[pending_line].score);
    EXPECT_EQ(output.lines[pending_line].score->GetValue(), 7);
    EXPECT_TRUE(output.lines[pending_line].score_is_bound);
    moves[1].Freeze(ToView(second_pv), second);
    reporter.OutputNodeState(*n);
    EXPECT_FALSE(output.lines[pending_line].score_is_bound);
    moves[1].Freeze({}, second);
    reporter.OutputNodeState(*n);
    EXPECT_TRUE(output.lines[pending_line].score_is_bound);
    moves[1].Freeze(ToView(second_pv), second);
    failed_pvs.insert(candidates[1].move);
    reporter.OutputNodeState(*n);
    EXPECT_TRUE(output.lines[pending_line].score_is_bound);
    failed_pvs.clear();
    option.enable_final_pv_construction = false;
    reporter.OutputNodeState(*n);
    EXPECT_TRUE(output.lines[pending_line].score_is_bound);
    moves.NewSearch(Span<const ExtMove>{candidates.data(), candidates.size()});
    EXPECT_FALSE(moves[0].IsFrozen());
    EXPECT_FALSE(moves[1].IsFrozen());
    moves[1].UpdateResult(tt::SearchResult::MakeProven(HAND_ZERO, MateLen::MaxLen(), 0));
    reporter.OutputNodeState(*n);
    ASSERT_EQ(output.lines.size(), 1U);
    EXPECT_TRUE(output.lines.front().score_is_bound);
    EXPECT_TRUE(output.lines.front().suppress_score);
    if (root_type == NodeType::kAndNode) {
      moves[0].UpdateResult(tt::SearchResult::MakeUnknown(1, 1));
      reporter.OutputNodeState(*n);
      ASSERT_EQ(output.lines.size(), 2U);
      EXPECT_TRUE(output.lines[1].score_is_bound);
      EXPECT_TRUE(output.lines[1].suppress_score);
    }
    moves.NewSearch(Span<const ExtMove>{candidates.data(), candidates.size()});
    moves[0].UpdateResult(tt::SearchResult::MakeDisproven(HAND_ZERO));
    reporter.OutputNodeState(*n);
    ASSERT_EQ(output.lines.size(), 1U);
    EXPECT_FALSE(output.lines.front().score_is_bound);
    EXPECT_FALSE(output.lines.front().suppress_score);
  }
}

TEST(SearchInfoReporterTest, DefenseBoundRequiresProofForEveryRootMove) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counts{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counts},       &stop, 1, 0, std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(), 1};
  tt::TranspositionTable tt;
  tt.Resize(1);
  TestNode n{"4k4/9/9/9/9/9/9/9/4K4 w - 1", NodeType::kAndNode};
  std::array<ExtMove, 2> candidates{{
      {make_move(SQ_51, SQ_41, W_KING), 0},
      {make_move(SQ_51, SQ_61, W_KING), 0},
  }};
  LocalExpansion expansion{ExactLenTag{}, Span<ExtMove>{candidates}, tt, *n, VisitState::kRevisited, MateLen::MaxLen()};
  ASSERT_TRUE(expansion.RevealAll());
  RootMoves moves;
  moves.NewSearch(Span<const ExtMove>{candidates.data(), candidates.size()});
  const auto short_proof = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{2}, 0);
  const auto long_proof = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{6}, 0);
  const auto unknown = tt::SearchResult::MakeUnknown(1, 1);
  const auto update = [&](Move move, const tt::SearchResult& result) {
    const auto index = expansion.GetView().GetOrderIndex(move);
    ASSERT_TRUE(index);
    expansion.Update(nullptr, *n, *index, result);
  };
  update(candidates[0].move, short_proof);
  update(candidates[1].move, unknown);
  moves[0].UpdateResult(short_proof);
  EngineOption option{};
  option.multi_pv = 2;
  option.enable_final_pv_construction = true;
  std::unordered_set<Move> failed_pvs;
  struct Output : EngineOutputInterface {
    SearchState state;
    MultiPVInfo lines;
    void operator()(const SearchState& s, const MultiPVInfo& pv) override {
      state = s;
      lines = pv;
    }
    void operator()(const SearchState& s, std::string_view) override { state = s; }
    void OutputResult(const SearchState& s, MovesFromRootView) override { state = s; }
    void SetMateSearch(bool) override {}
  } output;
  SearchInfoReporter reporter{
      output,     monitor, tt, expansion, option, moves, ScoreMaker{option.score_calculation, NodeType::kAndNode},
      &failed_pvs};
  const auto line_for = [&](Move move) -> const PVInfo* {
    for (const auto& line : output.lines) {
      if (!line.pv.empty() && line.pv.front() == move) {
        return &line;
      }
    }
    return nullptr;
  };

  reporter.SetBestResult(short_proof, true);
  reporter.UserStream() << "progress";
  EXPECT_FALSE(output.state.score);
  reporter.OutputNodeState(*n);
  ASSERT_TRUE(line_for(candidates[0].move));
  EXPECT_TRUE(line_for(candidates[0].move)->suppress_score);

  update(candidates[1].move, tt::SearchResult::MakeDisproven(HAND_ZERO));
  reporter.UserStream() << "progress";
  EXPECT_FALSE(output.state.score);
  reporter.OutputNodeState(*n);
  ASSERT_TRUE(line_for(candidates[0].move));
  EXPECT_TRUE(line_for(candidates[0].move)->suppress_score);

  moves[1].UpdateResult(unknown);
  reporter.OutputNodeState(*n);
  EXPECT_FALSE(output.state.score);
  ASSERT_TRUE(line_for(candidates[0].move));
  EXPECT_FALSE(line_for(candidates[0].move)->suppress_score);

  update(candidates[1].move, long_proof);
  moves[1].UpdateResult(long_proof);
  MovesFromRoot failed_pv;
  failed_pv.Push(candidates[0].move);
  moves[0].Freeze(ToView(failed_pv), short_proof);
  failed_pvs.insert(candidates[0].move);
  reporter.OutputNodeState(*n);
  EXPECT_FALSE(output.state.score);
  ASSERT_TRUE(line_for(candidates[0].move));
  EXPECT_FALSE(line_for(candidates[0].move)->suppress_score);
  ASSERT_TRUE(line_for(candidates[1].move));
  EXPECT_FALSE(line_for(candidates[1].move)->suppress_score);
  moves[0].Freeze({}, short_proof);
  reporter.OutputNodeState(*n);
  ASSERT_EQ(output.lines.size(), 2U);
  EXPECT_TRUE(output.lines[1].pv.empty());
  EXPECT_TRUE(output.lines[1].suppress_score);

  // より長い別候補をまだ表示できない場合、短い候補が先頭ならroot上界を保証できない。
  moves.NewSearch(Span<const ExtMove>{candidates.data(), candidates.size()});
  moves[0].Freeze(ToView(failed_pv), short_proof);
  reporter.OutputNodeState(*n);
  ASSERT_EQ(output.lines.size(), 1U);
  EXPECT_TRUE(output.lines.front().suppress_score);
  moves.NewSearch(Span<const ExtMove>{candidates.data(), candidates.size()});
  moves[0].UpdateResult(short_proof);
  moves[1].UpdateResult(long_proof);

  reporter.SetBestResult(long_proof, true);
  reporter.UserStream() << "progress";
  ASSERT_TRUE(output.state.score);
  EXPECT_EQ(output.state.score->GetValue(), 7);
  reporter.OutputResult(NodeState::kProven, {});
  ASSERT_TRUE(output.state.score);
  EXPECT_TRUE(output.state.score_is_bound);
  failed_pvs.clear();

  auto different_moves = candidates;
  different_moves[1].move = make_move(SQ_51, SQ_52, W_KING);
  moves.NewSearch(Span<const ExtMove>{different_moves.data(), different_moves.size()});
  reporter.UserStream() << "progress";
  EXPECT_FALSE(output.state.score);
  moves.NewSearch(Span<const ExtMove>{candidates.data(), candidates.size()});
  moves[0].UpdateResult(short_proof);
  moves[1].UpdateResult(long_proof);
  reporter.UserStream() << "progress";
  ASSERT_TRUE(output.state.score);

  moves[0].Freeze({}, short_proof);
  reporter.UserStream() << "progress";
  EXPECT_FALSE(output.state.score);
  reporter.OutputNodeState(*n);
  ASSERT_TRUE(line_for(candidates[1].move));
  EXPECT_TRUE(line_for(candidates[1].move)->suppress_score);

  MovesFromRoot first_pv;
  first_pv.Push(candidates[0].move);
  moves[0].Freeze(ToView(first_pv), short_proof);
  const auto saturated = tt::SearchResult::MakeProven(HAND_ZERO, MateLen::MaxLen(), 0);
  update(candidates[1].move, saturated);
  moves[1].UpdateResult(saturated);
  reporter.SetBestResult(saturated, true);
  reporter.UserStream() << "progress";
  EXPECT_FALSE(output.state.score);

  update(candidates[1].move, long_proof);
  moves[1].UpdateResult(long_proof);
  reporter.SetBestResult(long_proof, true);
  expansion.Exclude(candidates[0].move);
  reporter.UserStream() << "progress";
  EXPECT_FALSE(output.state.score);
}

TEST(SearchInfoReporterTest, EqualScoreProgressPvStartsWithBestMove) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counts{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counts},       &stop, 1, 0, std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(), 1};
  tt::TranspositionTable tt;
  tt.Resize(1);
  TestNode n{"4k4/9/9/9/9/9/9/9/4K4 w - 1", NodeType::kAndNode};
  std::array<ExtMove, 3> candidates{{
      {make_move(SQ_51, SQ_41, W_KING), 0},
      {make_move(SQ_51, SQ_61, W_KING), 0},
      {make_move(SQ_51, SQ_42, W_KING), 0},
  }};
  LocalExpansion expansion{ExactLenTag{}, Span<ExtMove>{candidates}, tt, *n, VisitState::kRevisited, MateLen::MaxLen()};
  RootMoves moves;
  moves.NewSearch(Span<const ExtMove>{candidates.data(), candidates.size()});
  const auto proof = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{3}, 0);
  for (RootMoveIndex i = 0; i < moves.Size(); ++i) {
    moves[i].UpdateResult(proof);
  }
  EngineOption option{};
  option.multi_pv = 1;
  struct Output : EngineOutputInterface {
    MultiPVInfo lines;
    void operator()(const SearchState&, const MultiPVInfo& pv) override { lines = pv; }
    void operator()(const SearchState&, std::string_view) override {}
    void OutputResult(const SearchState&, MovesFromRootView) override {}
    void SetMateSearch(bool) override {}
  } output;
  SearchInfoReporter reporter{
      output, monitor, tt, expansion, option, moves, ScoreMaker{option.score_calculation, NodeType::kAndNode}};

  // 同じ詰み手数の候補では、評価値の元になった最善手を先頭PVにする。
  for (const auto& best : {candidates[2], candidates[1]}) {
    reporter.SetBestResult(proof, true, best.move);
    reporter.OutputNodeState(*n);
    ASSERT_EQ(output.lines.size(), 1U);
    ASSERT_FALSE(output.lines.front().pv.empty());
    EXPECT_EQ(output.lines.front().pv.front(), best.move);
  }

  // 評価値が違えば、評価値の順を優先する。
  moves[0].UpdateResult(tt::SearchResult::MakeProven(HAND_ZERO, MateLen{5}, 0));
  reporter.SetBestResult(proof, true, candidates[2].move);
  reporter.OutputNodeState(*n);
  ASSERT_EQ(output.lines.size(), 1U);
  ASSERT_FALSE(output.lines.front().pv.empty());
  EXPECT_EQ(output.lines.front().pv.front(), candidates[0].move);
}

TEST(SearchInfoReporterTest, InfoPvDoesNotContainNone) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counts{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counts},       &stop, 1, 0, std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(), 1};
  tt::TranspositionTable tt;
  tt.Resize(1);
  TestNode n{"4k4/9/9/9/9/9/9/9/4K4 w - 1", NodeType::kAndNode};
  std::array<ExtMove, 1> candidates{{{make_move(SQ_51, SQ_41, W_KING), 0}}};
  LocalExpansion expansion{ExactLenTag{}, Span<ExtMove>{candidates}, tt, *n, VisitState::kRevisited, MateLen::MaxLen()};
  RootMoves moves;
  moves.NewSearch(Span<const ExtMove>{candidates.data(), candidates.size()});
  const auto proof = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{3}, 0);
  moves[0].UpdateResult(proof);
  // 探索中の経路は、先の手が未設定(none)のまま残ることがある。
  const std::array<Move, 4> path{candidates[0].move, make_move(SQ_41, SQ_51, W_KING), MOVE_NONE, MOVE_NONE};
  MovesFromRoot sequence;
  for (const auto move : path) {
    sequence.Push(move);
  }
  moves[0].SyncPv(ToView(sequence));
  EngineOption option{};
  option.multi_pv = 1;
  struct Output : EngineOutputInterface {
    MultiPVInfo lines;
    void operator()(const SearchState&, const MultiPVInfo& pv) override { lines = pv; }
    void operator()(const SearchState&, std::string_view) override {}
    void OutputResult(const SearchState&, MovesFromRootView) override {}
    void SetMateSearch(bool) override {}
  } output;
  SearchInfoReporter reporter{
      output, monitor, tt, expansion, option, moves, ScoreMaker{option.score_calculation, NodeType::kAndNode}};
  reporter.SetBestResult(proof, true, candidates[0].move);
  reporter.OutputNodeState(*n);
  ASSERT_EQ(output.lines.size(), 1U);
  const auto& pv = output.lines.front().pv;
  EXPECT_EQ(pv.size(), 2U);
  EXPECT_TRUE(std::none_of(pv.begin(), pv.end(), [](Move m) { return m == MOVE_NONE; }));
}

TEST(SearchInfoReporterTest, ManyDefenseCandidatesRespectProofAndDepthLimits) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counts{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counts},       &stop, 1, 0, std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(), 1};
  tt::TranspositionTable tt;
  tt.Resize(1);
  TestNode n{"4k4/9/9/9/9/9/9/9/4R3K w r2b4g4s4n4l18p 1", NodeType::kAndNode};
  auto& candidates = n.MovePicker();
  ASSERT_GE(candidates.size(), 50U);
  ASSERT_LE(candidates.size(), kMaxMovesPerNode);
  LocalExpansion expansion{ExactLenTag{}, ToSpan(candidates), tt, *n, VisitState::kRevisited, MateLen::MaxLen()};
  ASSERT_TRUE(expansion.RevealAll());
  RootMoves moves;
  moves.NewSearch(ToSpan(static_cast<const MovePicker&>(candidates)));
  const auto finite = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{kMaxDepthFromRoot - 2}, 0);
  for (std::uint32_t i = 0; i < candidates.size(); ++i) {
    const auto index = expansion.GetView().GetOrderIndex(candidates[i].move);
    ASSERT_TRUE(index);
    expansion.Update(nullptr, *n, *index, finite);
    moves[i].UpdateResult(finite);
  }
  EngineOption option{};
  option.multi_pv = 1;
  option.enable_final_pv_construction = true;
  struct Output : EngineOutputInterface {
    SearchState state;
    MultiPVInfo lines;
    void operator()(const SearchState& s, const MultiPVInfo& pv) override {
      state = s;
      lines = pv;
    }
    void operator()(const SearchState& s, std::string_view) override { state = s; }
    void OutputResult(const SearchState&, MovesFromRootView) override {}
    void SetMateSearch(bool) override {}
  } output;
  SearchInfoReporter reporter{
      output, monitor, tt, expansion, option, moves, ScoreMaker{option.score_calculation, NodeType::kAndNode}};
  reporter.SetBestResult(finite, true);
  reporter.OutputNodeState(*n);
  ASSERT_TRUE(output.state.score);
  ASSERT_EQ(output.lines.size(), 1U);
  EXPECT_FALSE(output.lines.front().suppress_score);

  const auto index = expansion.GetView().GetOrderIndex(candidates[candidates.size() - 1].move);
  ASSERT_TRUE(index);
  expansion.Update(nullptr, *n, *index, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{kMaxDepthFromRoot - 1}, 0));
  reporter.OutputNodeState(*n);
  EXPECT_FALSE(output.state.score);
  ASSERT_EQ(output.lines.size(), 1U);
  EXPECT_TRUE(output.lines.front().suppress_score);
}

TEST(SearchInfoReporterTest, PvOutputKeepsHashSnapshot) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counts{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counts},       &stop, 1, 0, std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(), 1};
  tt::TranspositionTable tt;
  tt.Resize(1);
  TestNode n{"4k4/9/3RPR3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
  LocalExpansion expansion{ExactLenTag{}, {}, tt, *n, VisitState::kFirstVisit, MateLen{1}};
  RootMoves moves;
  EngineOption option{};
  struct Output : EngineOutputInterface {
    double hashfull{};
    unsigned writes{};
    void operator()(const SearchState& state, const MultiPVInfo&) override {
      hashfull = state.hashfull.value_or(-1.0);
      ++writes;
    }
    void operator()(const SearchState& state, std::string_view) override { hashfull = state.hashfull.value_or(-1.0); }
    void OutputResult(const SearchState& state, MovesFromRootView) override {
      hashfull = state.hashfull.value_or(-1.0);
      ++writes;
    }
    void SetMateSearch(bool) override {}
  } output;
  SearchInfoReporter reporter{
      output, monitor, tt, expansion, option, moves, ScoreMaker{option.score_calculation, n->GetNodeType()}};
  reporter.UpdateHashRate(0.375);
  {
    PvWorkBudget::Scope work{0};
    reporter.OutputNodeState(*n);
    reporter.OutputNodeState(*n);
    reporter.OutputResult(NodeState{}, {});
    EXPECT_EQ(output.writes, 3U);
    EXPECT_DOUBLE_EQ(output.hashfull, 0.375);
    // GC等で既に計算したsnapshotはPV中でも表示へ反映できる。
    reporter.UpdateHashRate(0.625);
    {
      PvWorkBudget::Scope nested{0};
      reporter.OutputNodeState(*n);
      EXPECT_DOUBLE_EQ(output.hashfull, 0.625);
    }
  }
  reporter.OutputNodeState(*n);
  EXPECT_DOUBLE_EQ(output.hashfull, 0.0);
  EXPECT_FALSE(stop.load());
}
// 診断出力の既定では内部診断を出さず、利用者向け通知と明示要求の出力だけを残す。
TEST(SearchInfoReporterTest, StreamVisibilityFollowsDiagnosticOutput) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counts{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counts},       &stop, 1, 0, std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(), 1};
  tt::TranspositionTable tt;
  tt.Resize(1);
  TestNode n{"4k4/9/3RPR3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
  LocalExpansion expansion{ExactLenTag{}, {}, tt, *n, VisitState::kFirstVisit, MateLen{1}};
  RootMoves moves;
  moves.NewSearch({});
  struct Output : EngineOutputInterface {
    std::vector<std::string> messages;
    void operator()(const SearchState&, const MultiPVInfo&) override {}
    void operator()(const SearchState&, std::string_view message) override { messages.emplace_back(message); }
    void OutputResult(const SearchState&, MovesFromRootView) override {}
    void SetMateSearch(bool) override {}
  };
  const auto emit_all = [&](const EngineOption& option) {
    Output output;
    SearchInfoReporter reporter{
        output, monitor, tt, expansion, option, moves, ScoreMaker{option.score_calculation, NodeType::kOrNode}};
    reporter.UserStream() << "user";
    reporter.RequestedStream() << "requested";
    reporter.DiagStream() << "diag";
    reporter.StructuredStream() << "structured";
    return output.messages;
  };

  EngineOption option{};
  EXPECT_EQ(emit_all(option), (std::vector<std::string>{"user", "requested"}));
  option.diag.debug_output = true;
  EXPECT_EQ(emit_all(option), (std::vector<std::string>{"user", "requested", "diag", "structured"}));
  option.diag.debug_output = false;
  option.diag.pv_trace = true;
  EXPECT_EQ(emit_all(option), (std::vector<std::string>{"user", "requested", "diag", "structured"}));
}
}  // namespace
}  // namespace komori::search
