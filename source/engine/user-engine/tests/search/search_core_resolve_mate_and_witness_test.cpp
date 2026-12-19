#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/engine/pv_fixture.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/resolve/resolve_mate_lookup.hpp"
#include "komori/search/pv/rule/redundant_interposition.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/search/pv/types/witness_helpers.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "search/pv_completed_state_test_helper.hpp"
#include "search/pv_witness_context_test_helper.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

struct CapturingOutput : EngineOutputInterface {
  std::vector<std::string> messages;
  std::function<void()> on_progress;
  std::function<void(std::string_view)> on_message;

  void operator()(const SearchState&, const MultiPVInfo&) override {
    if (on_progress) {
      on_progress();
    }
  }
  void operator()(const SearchState&, std::string_view message) override {
    messages.emplace_back(message);
    if (on_message) {
      on_message(message);
    }
  }
  void OutputResult(const SearchState&, MovesFromRootView) override {}
  void SetMateSearch(bool) override {}
};

std::optional<std::uint64_t> ResolveMateStageCounter(const CapturingOutput& output, std::string_view name) {
  constexpr std::string_view kStagePrefix = "pv construction stage: name=resolve_mate iteration=0 ";
  const auto message = std::find_if(
      output.messages.begin(), output.messages.end(),
      [kStagePrefix](const std::string& candidate) { return candidate.find(kStagePrefix) != std::string::npos; });
  if (message == output.messages.end()) {
    return std::nullopt;
  }

  const std::string key = std::string{name} + '=';
  const std::size_t value_begin = message->find(key);
  if (value_begin == std::string::npos) {
    return std::nullopt;
  }
  std::uint64_t value = 0;
  const char* first = message->data() + value_begin + key.size();
  const char* last = message->data() + message->size();
  const auto [end, error] = std::from_chars(first, last, value);
  if (error != std::errc{} || end == first) {
    return std::nullopt;
  }
  return value;
}

PieceCount EffectiveUnused(const Node& n, const tt::SearchResult& result) {
  const tt::ProvenData& data = result.GetProvenData();
  PieceCount count = data.unused;
  for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
    count += std::max(0, hand_count(n.OrHand(), pr) - hand_count(data.proof_hand, pr));
  }
  return count;
}

class SearchCoreResolveMateAndWitnessTest : public testing::Test {
 protected:
  SearchCoreResolveMateAndWitnessTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*tt_capacity=*/1,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, false, 4, false} {
    tt_.Resize(16);
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

TEST(PvRepairOrdering, DefenseDropChildIsPrioritizedWithoutTreatingAttackerDropAsDefense) {
  const Move defender_drop = make_move_drop(LANCE, SQ_55, WHITE);
  const Move attacker_drop = make_move_drop(PAWN, SQ_56, BLACK);
  const Move ordinary = static_cast<Move>(1);
  MovesFromRoot history;
  EXPECT_FALSE(IsPvInterpositionChildDependency(NodeType::kAndNode, history, 0));
  history.Push(defender_drop);
  EXPECT_FALSE(IsPvInterpositionChildDependency(NodeType::kAndNode, history, 0));
  history.Push(ordinary);
  EXPECT_TRUE(IsPvInterpositionChildDependency(NodeType::kAndNode, history, 0));
  EXPECT_TRUE(IsPvInterpositionChildDependency(NodeType::kAndNode, history, 3));
  EXPECT_FALSE(IsPvInterpositionChildDependency(NodeType::kOrNode, history, 0));
  MovesFromRoot immediate_capture;
  immediate_capture.Push(defender_drop);
  immediate_capture.Push(static_cast<Move>(SQ_55));  // to_sqが合駒位置と同じ攻め着手。
  EXPECT_FALSE(IsPvInterpositionChildDependency(NodeType::kAndNode, immediate_capture, 0));
  EXPECT_TRUE(IsPvInterpositionChildDependency(NodeType::kAndNode, immediate_capture, 1));
  EXPECT_FALSE(IsPvInterpositionChildDependency(NodeType::kOrNode, immediate_capture, 1));
  history = MovesFromRoot{};
  history.Push(ordinary);
  history.Push(attacker_drop);
  EXPECT_FALSE(IsPvInterpositionChildDependency(NodeType::kAndNode, history, 0));
}

TEST(PvSelectedRepairFrontier, UnusedInitialHistoryCannotRepeatedlySpendRepairBudget) {
  const auto old_leaf = std::make_shared<PvWitnessNode>();
  MutatePvCompletedContextForTest(*old_leaf, [&](auto& value) { value.board_key = 7; });
  MutatePvCompletedContextForTest(*old_leaf, [&](auto& value) { value.path_key = 11; });
  const auto old_root = std::make_shared<PvWitnessNode>();
  old_root->SetNext(old_leaf);
  const auto selected_leaf = std::make_shared<PvWitnessNode>(*old_leaf);
  MutatePvCompletedContextForTest(*selected_leaf,
                                  [&](auto& value) { value.path_key = 12; });  // 同盤面で別履歴の依存候補。
  const auto selected_root = std::make_shared<PvWitnessNode>(*old_root);
  selected_root->SetNext(selected_leaf);
  PvSelectedRepairFrontier frontier;
  EXPECT_FALSE(frontier.Allows(nullptr));
  EXPECT_FALSE(frontier.deferred);
  unsigned unused_proofs = 0;
  for (unsigned attempt = 0; attempt < 8; ++attempt) {
    if (frontier.Allows(old_leaf.get())) {
      ++unused_proofs;
    }
  }
  EXPECT_EQ(unused_proofs, 0U);
  EXPECT_TRUE(frontier.deferred);
  frontier.Begin(selected_root);
  EXPECT_FALSE(frontier.deferred);
  EXPECT_FALSE(frontier.Allows(old_leaf.get()));
  EXPECT_FALSE(frontier.Allows(old_root.get()));
  EXPECT_FALSE(frontier.deferred);  // 不採用の履歴だけで次passを延々要求しない。
  EXPECT_TRUE(frontier.Allows(selected_leaf.get()));
  EXPECT_TRUE(frontier.Allows(selected_root.get()));
}

TEST(PvSelectedRepairFrontier, SharedSelectedDependencyIsAllowedButDetachedCopyIsNot) {
  const auto dependency = std::make_shared<PvWitnessNode>();
  const auto first = std::make_shared<PvWitnessNode>();
  first->SetNext(dependency);
  const auto selected = std::make_shared<PvWitnessNode>();
  selected->SetNext(dependency);
  PvSelectedRepairFrontier frontier;
  frontier.Begin(selected);
  EXPECT_TRUE(frontier.Allows(dependency.get()));
  EXPECT_FALSE(frontier.Allows(first.get()));
  const auto detached = std::make_shared<PvWitnessNode>(*dependency);
  EXPECT_FALSE(frontier.Allows(detached.get()));
  frontier.Begin(nullptr);
  EXPECT_FALSE(frontier.Allows(dependency.get()));
  EXPECT_TRUE(frontier.deferred);
}

TEST(PvSelectedRepairFrontier, ContextLookupReturnsSelectedOwnerAndRejectsDifferentHistory) {
  const auto dependency = std::make_shared<PvWitnessNode>();
  EXPECT_TRUE(TrySetPvContextForTest(*dependency, {1, 2, Hand{3}, Hand{4}, 5, NodeType::kAndNode}));
  const auto selected = std::make_shared<PvWitnessNode>();
  EXPECT_TRUE(TrySetPvContextForTest(*selected, {7, 8, Hand{9}, Hand{10}, 11, NodeType::kOrNode}));
  selected->SetNext(dependency);
  PvSelectedRepairFrontier frontier;
  frontier.Begin(selected);
  const auto detached = std::make_shared<PvWitnessNode>(*dependency);
  EXPECT_FALSE(frontier.Allows(detached.get()));
  EXPECT_EQ(frontier.Find(detached->Context()), dependency.get());
  EXPECT_TRUE(frontier.Allows(frontier.Find(detached->Context())));
  auto other = dependency->Context();
  other.path_key ^= 1;
  EXPECT_EQ(frontier.Find(other), nullptr);
  frontier.Begin(nullptr);
  EXPECT_EQ(frontier.Find(dependency->Context()), nullptr);
}

TEST(PvSelectedRepairFrontier, UnadoptedReconstructionDoesNotReplaceDisplayRepairOrigin) {
  const auto display_dependency = std::make_shared<PvWitnessNode>();
  MutatePvCompletedContextForTest(*display_dependency, [&](auto& value) { value.path_key = 7; });
  const auto display = std::make_shared<PvWitnessNode>();
  display->SetNext(display_dependency);
  const auto candidate_dependency = std::make_shared<PvWitnessNode>(*display_dependency);
  const auto candidate = std::make_shared<PvWitnessNode>(*display);
  candidate->SetNext(candidate_dependency);
  PvSelectedRepairFrontier frontier;
  EXPECT_EQ(frontier.Expected(candidate), candidate.get());  // 通常比較には従来frontierを使う。
  frontier.Begin(display);
  EXPECT_EQ(frontier.Expected(candidate), display.get());  // 未採用の再構築copyを起点にしない。
  EXPECT_TRUE(frontier.Allows(display_dependency.get()));
  EXPECT_FALSE(frontier.Allows(candidate_dependency.get()));
}

TEST(PvSelectedRepairFrontier, PrivateUnknownOnlyDefersProperAncestorsUntilNextFrontier) {
  const auto owner = std::make_shared<PvWitnessNode>();
  const auto detached = std::make_shared<PvWitnessNode>();
  PvSelectedRepairFrontier frontier;
  frontier.Begin(owner);
  const Move a = static_cast<Move>(1);
  const Move b = static_cast<Move>(2);
  const Move c = static_cast<Move>(3);
  MovesFromRoot ancestor, unknown, descendant, alternate;
  ancestor.Push(a);
  unknown = ancestor;
  unknown.Push(b);
  descendant = unknown;
  descendant.Push(c);
  alternate.Push(c);
  frontier.RecordUnknownPrivate(detached.get(), unknown);
  EXPECT_FALSE(frontier.DeferPrivateAncestor(ancestor));
  frontier.RecordUnknownPrivate(owner.get(), unknown);
  EXPECT_TRUE(frontier.DeferPrivateAncestor(ancestor));
  EXPECT_TRUE(frontier.DeferForcedAncestor(ancestor, b));
  EXPECT_FALSE(frontier.DeferForcedAncestor(ancestor, c));
  EXPECT_FALSE(frontier.DeferForcedAncestor(unknown, c));
  EXPECT_FALSE(frontier.DeferPrivateAncestor(unknown));
  EXPECT_FALSE(frontier.DeferPrivateAncestor(descendant));
  EXPECT_FALSE(frontier.DeferPrivateAncestor(alternate));
  EXPECT_TRUE(frontier.Allows(owner.get()));  // 所有証明・通常比較の許可は変えない。
  frontier.Begin(owner);                      // 同じownerでも次の有限frontierでは再試行可能。
  EXPECT_FALSE(frontier.DeferPrivateAncestor(ancestor));
  frontier.RecordUnknownPrivate(owner.get(), unknown);
  frontier.Begin(nullptr);
  EXPECT_FALSE(frontier.DeferPrivateAncestor(ancestor));
}

TEST_F(SearchCoreResolveMateAndWitnessTest, FixedCapturePolicyUsesValidatedFallbackAndOwner) {
  Position position;
  StateInfo state;
  position.set("8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", &state, Threads[0]);
  position.set_nodes(&nodes_);
  auto n = std::make_unique<Node>(position, NodeType::kOrNode);
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto proof = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(proof.Pn(), 0U);
  const auto child = n->DoMoveScoped(proof.GetProvenData().pv_move);
  const auto child_proof = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(child_proof.Pn(), 0U);
  const auto limit = child_proof.GetProvenData().len + 2;
  DiagnosticSettings trace_settings;
  trace_settings.pv_trace = true;
  core_.SetPvDiagnostics(trace_settings);
  LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  option.diag = trace_settings;
  CapturingOutput output;
  SearchInfoReporter reporter{
      output, monitor_, tt_, expansion, option, root_moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&reporter);
  const auto expect_refine = [&](const std::string& expected) {
    EXPECT_TRUE(std::any_of(output.messages.begin(), output.messages.end(),
                            [&](const auto& text) { return text.find(expected) != std::string::npos; }));
    output.messages.clear();
  };
  const auto validator = [&](const MovesFromRoot& pv) { return ValidatePvSuffix(*n, pv, nullptr); };
  ASSERT_TRUE(core_.ConstructPv(*n, {limit, validator}));
  expect_refine("has_pv=1 validated=1 limited=0");
  ASSERT_TRUE(core_.ConstructPv(*n, {limit}));
  expect_refine("has_pv=1 validated=0 limited=1");
  ASSERT_TRUE(core_.ConstructPv(*n, {limit, validator}));
  expect_refine("has_pv=1 validated=1 limited=0");
  (void)core_.ConstructPv(*n, {limit, kAlwaysFalse});
  expect_refine("has_pv=1 validated=0 limited=1");
  {
    PvWorkBudget::Scope parent{monitor_.NodeCount()};
    ASSERT_TRUE(parent.Owner());
    ASSERT_TRUE(core_.ConstructPv(*n, {limit}));
    expect_refine("owner=0 has_pv=1 validated=0 limited=0");
  }
}

TEST_F(SearchCoreResolveMateAndWitnessTest, UsesLongestResponseWitnessFromRealSearch) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const tt::SearchResult search_result = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(search_result.Pn(), 0U);

  const Move root_move = search_result.GetProvenData().pv_move;
  const auto root_scope = n->DoMoveScoped(root_move);
  const tt::SearchResult and_result = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(and_result.Pn(), 0U);
  const MateLen expected_len = and_result.GetProvenData().len;
  const PieceCount expected_unused = EffectiveUnused(*n, and_result);
  std::size_t longest_response_count = 0;
  for (const ExtMove response : MoveList<LEGAL_ALL>{n->Pos()}) {
    const tt::SearchResult child = tt_.RetrieveAfter<LookupMode::kExactLen>(*n, response.move).result;
    if (child.Pn() == 0 && child.GetProvenData().len == expected_len - 1) {
      ++longest_response_count;
    }
  }
  ASSERT_GE(longest_response_count, 2U);
  const Move expected_first = and_result.GetProvenData().pv_move;
  PieceCount selected_unused = kMaxHandCount + 1;

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&reporter);

  const auto pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue}, {&selected_unused});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(pv->front(), expected_first);
  EXPECT_EQ(selected_unused, expected_unused);
  EXPECT_GT(ResolveMateStageCounter(output, "resolve_mate_and_witness_hits").value_or(0), 0U);
  EXPECT_GT(ResolveMateStageCounter(output, "resolve_mate_and_witness_skipped_descents").value_or(0), 0U);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, UniqueDefensePrefixReachesFinalDisplayWithActualUnused) {
  ::TestNode n{"6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pp 1", NodeType::kOrNode};
  const Move first = USI::to_move(n->Pos(), "P*1b");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.contains(first));
  n->DoMove(first);
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  auto redundant_core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 4, true);
  redundant_core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto result = redundant_core->IterativeDeepeningSearch(*n, {});
  redundant_core->PopExpansion();
  ASSERT_EQ(result.Pn(), 0U);
  PieceCount unused = 255;
  const auto validator = [&](const MovesFromRoot& moves) { return ValidatePvSuffix(*n, moves, nullptr); };
  const auto pv = redundant_core->ConstructPv(*n, {result.GetProvenData().len, validator}, {&unused});
  ASSERT_TRUE(pv);
  ASSERT_EQ(pv->size(), 2U);
  EXPECT_EQ(USI::move((*pv)[0]), "1a2a");
  EXPECT_EQ(USI::move((*pv)[1]), "7i2i");
  EXPECT_EQ(unused, 0);
  EXPECT_TRUE(HasCertifiedCaptureMateTerminal(*n, *pv, kAlwaysTrue));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, RecomputesParentWhenProofDataDoesNotMatchChildren) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const tt::SearchResult search_result = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(search_result.Pn(), 0U);

  const auto root_scope = n->DoMoveScoped(search_result.GetProvenData().pv_move);
  const tt::SearchResult and_result = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(and_result.Pn(), 0U);
  const tt::ProvenData& data = and_result.GetProvenData();
  ASSERT_NE(data.proof_hand, HAND_ZERO);
  const MateLen expected_len = data.len;
  const Move expected_first = data.pv_move;
  const PieceCount expected_unused = EffectiveUnused(*n, and_result);
  tt_.Store(*n, tt::SearchResult::MakeProven(HAND_ZERO, data.len, data.unused, data.pv_move));
  PieceCount selected_unused = kMaxHandCount + 1;

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&reporter);

  const auto pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue}, {&selected_unused});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(pv->front(), expected_first);
  EXPECT_EQ(selected_unused, expected_unused);
  const std::uint64_t attempts = ResolveMateStageCounter(output, "resolve_mate_and_witness_attempts").value_or(0);
  const std::uint64_t hits = ResolveMateStageCounter(output, "resolve_mate_and_witness_hits").value_or(0);
  EXPECT_EQ(attempts, hits);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, ReselectsWhenParentMoveIsStale) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const tt::SearchResult search_result = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(search_result.Pn(), 0U);

  const auto root_scope = n->DoMoveScoped(search_result.GetProvenData().pv_move);
  const tt::SearchResult and_result = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(and_result.Pn(), 0U);
  const tt::ProvenData& data = and_result.GetProvenData();
  const MateLen expected_len = data.len;
  const Move expected_first = data.pv_move;
  const PieceCount expected_unused = EffectiveUnused(*n, and_result);

  Move stale_move = MOVE_NONE;
  for (const ExtMove response : MoveList<LEGAL_ALL>{n->Pos()}) {
    const tt::SearchResult child = tt_.RetrieveAfter<LookupMode::kExactLen>(*n, response.move).result;
    if (response.move != expected_first && child.Pn() == 0 && child.GetProvenData().len < expected_len - 1) {
      stale_move = response.move;
      break;
    }
  }
  ASSERT_NE(stale_move, MOVE_NONE);

  const auto baseline_pv = core_.ConstructPv(*n, {expected_len});
  ASSERT_TRUE(baseline_pv.has_value());
  ASSERT_EQ(baseline_pv->front(), expected_first);
  tt_.StoreProtected(*n, tt::SearchResult::MakeProven(data.proof_hand, data.len, data.unused, stale_move),
                     /*pv_chain_complete=*/true);
  PieceCount selected_unused = kMaxHandCount + 1;

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&reporter);

  const auto pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue}, {&selected_unused});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(pv->front(), expected_first);
  EXPECT_EQ(selected_unused, expected_unused);
  const auto attempts = ResolveMateStageCounter(output, "resolve_mate_and_witness_attempts");
  const auto hits = ResolveMateStageCounter(output, "resolve_mate_and_witness_hits");
  ASSERT_TRUE(attempts.has_value());
  ASSERT_TRUE(hits.has_value());
  EXPECT_EQ(*attempts, *hits);
  EXPECT_GT(ResolveMateStageCounter(output, "resolve_mate_complete_chain_selection_rejections").value_or(0), 0U);
  const tt::SearchResult repaired_parent = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(repaired_parent.Pn(), 0U);
  EXPECT_EQ(repaired_parent.GetProvenData().len, expected_len);
  EXPECT_EQ(repaired_parent.GetProvenData().pv_move, expected_first);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, InvalidatesStaleSuperiorCompleteChainWhenRepairedWithDifferentHand) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const tt::SearchResult search_result = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(search_result.Pn(), 0U);

  const auto root_scope = n->DoMoveScoped(search_result.GetProvenData().pv_move);
  const tt::SearchResult and_result = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(and_result.Pn(), 0U);
  const tt::ProvenData& data = and_result.GetProvenData();
  const MateLen expected_len = data.len;
  const Move expected_first = data.pv_move;
  ASSERT_NE(data.proof_hand, HAND_ZERO);

  Move stale_move = MOVE_NONE;
  for (const ExtMove response : MoveList<LEGAL_ALL>{n->Pos()}) {
    const tt::SearchResult child = tt_.RetrieveAfter<LookupMode::kExactLen>(*n, response.move).result;
    if (response.move != expected_first && child.Pn() == 0 && child.GetProvenData().len < expected_len - 1) {
      stale_move = response.move;
      break;
    }
  }
  ASSERT_NE(stale_move, MOVE_NONE);

  const auto baseline_pv = core_.ConstructPv(*n, {expected_len});
  ASSERT_TRUE(baseline_pv.has_value());
  ASSERT_EQ(baseline_pv->front(), expected_first);

  // 優等持駒スロットに古い短い完成鎖を残す。置換されないと次回構築でも同じ監査拒否を繰り返す。
  const MateLen stale_len = expected_len > MateLen{2} ? expected_len - 2 : expected_len;
  tt_.StoreProtected(*n, tt::SearchResult::MakeProven(HAND_ZERO, stale_len, 0, stale_move),
                     /*pv_chain_complete=*/true);

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;
  CapturingOutput first_output;
  SearchInfoReporter first_reporter{first_output,
                                    monitor_,
                                    tt_,
                                    root_expansion,
                                    option,
                                    root_moves_,
                                    ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&first_reporter);

  const auto first_pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue});
  ASSERT_TRUE(first_pv.has_value());
  ASSERT_EQ(first_pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(first_pv->front(), expected_first);
  EXPECT_GT(ResolveMateStageCounter(first_output, "resolve_mate_complete_chain_selection_rejections").value_or(0), 0U);

  // 古い優等スロットの完成印が無効化されていれば、再構築では監査拒否が再発しない。
  CapturingOutput second_output;
  SearchInfoReporter second_reporter{second_output,
                                     monitor_,
                                     tt_,
                                     root_expansion,
                                     option,
                                     root_moves_,
                                     ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&second_reporter);

  const auto second_pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue});
  ASSERT_TRUE(second_pv.has_value());
  ASSERT_EQ(second_pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(second_pv->front(), expected_first);
  EXPECT_EQ(ResolveMateStageCounter(second_output, "resolve_mate_complete_chain_selection_rejections").value_or(0), 0U);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, InvalidatesStaleShortCompleteChainWhenLocalRepairReconstructsLongerProof) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const tt::SearchResult search_result = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(search_result.Pn(), 0U);

  const tt::ProvenData root_data = search_result.GetProvenData();
  const MateLen expected_len = root_data.len;
  const Move expected_first = root_data.pv_move;
  ASSERT_GT(expected_len, MateLen{1});

  const auto baseline_pv = core_.ConstructPv(*n, {expected_len});
  ASSERT_TRUE(baseline_pv.has_value());
  ASSERT_EQ(baseline_pv->front(), expected_first);

  // 1手では詰まない OR 局面に古い len=1 の完成鎖を仕込むと、監査で no_proven_selection になり
  // local repair が真の長い証明を返す。古い完成印が落ちないと次回の再構築でも監査拒否が再発する。
  tt_.StoreProtected(*n, tt::SearchResult::MakeProven(root_data.proof_hand, MateLen{1}, 0, expected_first),
                     /*pv_chain_complete=*/true, /*replace_complete=*/true);

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;
  CapturingOutput first_output;
  SearchInfoReporter first_reporter{first_output,
                                    monitor_,
                                    tt_,
                                    root_expansion,
                                    option,
                                    root_moves_,
                                    ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&first_reporter);

  const auto first_pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue});
  ASSERT_TRUE(first_pv.has_value());
  ASSERT_EQ(first_pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(first_pv->front(), expected_first);
  EXPECT_GT(ResolveMateStageCounter(first_output, "resolve_mate_complete_chain_selection_rejections").value_or(0), 0U);

  CapturingOutput second_output;
  SearchInfoReporter second_reporter{second_output,
                                     monitor_,
                                     tt_,
                                     root_expansion,
                                     option,
                                     root_moves_,
                                     ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&second_reporter);

  const auto second_pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue});
  ASSERT_TRUE(second_pv.has_value());
  ASSERT_EQ(second_pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(second_pv->front(), expected_first);
  EXPECT_EQ(ResolveMateStageCounter(second_output, "resolve_mate_complete_chain_selection_rejections").value_or(0), 0U);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, InvalidatesUnrepairableChildCompleteChainAndReconstructsOnRetry) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const tt::SearchResult search_result = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(search_result.Pn(), 0U);

  const tt::ProvenData root_data = search_result.GetProvenData();
  const MateLen expected_len = root_data.len;
  const Move expected_first = root_data.pv_move;
  ASSERT_GT(expected_len, MateLen{3});

  const auto baseline_pv = core_.ConstructPv(*n, {expected_len});
  ASSERT_TRUE(baseline_pv.has_value());
  ASSERT_EQ(baseline_pv->front(), expected_first);

  // 別の合法王手の子 AND に、実際には 1 手で詰まない壊れた len=1 の完成鎖を仕込む。
  // 監査修復でその子へ潜ると子修復が失敗して complete_chain_rejected が立つが、
  // 古い完成印を無効化しないと 16 回の repeat すべてで同じ失敗を繰り返して ConstructPv が失敗する。
  Move alt_check = MOVE_NONE;
  Move alt_response = MOVE_NONE;
  for (const ExtMove check : MovePicker{*n}) {
    if (check.move == expected_first) {
      continue;
    }
    const auto check_scope = n->DoMoveScoped(check.move);
    const MoveList<LEGAL_ALL> responses{n->Pos()};
    if (responses.size() == 0) {
      continue;
    }
    for (const ExtMove response : responses) {
      const auto response_scope = n->DoMoveScoped(response.move);
      if (MovePicker{*n}.size() > 0) {
        alt_check = check.move;
        alt_response = response.move;
        break;
      }
    }
    if (alt_check != MOVE_NONE) {
      break;
    }
  }
  ASSERT_NE(alt_check, MOVE_NONE);
  ASSERT_NE(alt_response, MOVE_NONE);

  {
    const auto check_scope = n->DoMoveScoped(alt_check);
    tt_.StoreProtected(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{1}, 0, alt_response),
                       /*pv_chain_complete=*/true, /*replace_complete=*/true);
    // alt_response が監査で選ばれるよう、子 OR に未完成の詰み記録を置き、394行の子修復経路へ進ませる。
    // 子 OR は詰み上がりではないため len=0 の ResolveMateOr が失敗し、complete_chain_rejected が立つ。
    const auto response_scope = n->DoMoveScoped(alt_response);
    tt_.StoreProtected(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{1}, 0),
                       /*pv_chain_complete=*/false);
  }

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;
  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&reporter);

  const auto pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue});
  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(pv->front(), expected_first);
  EXPECT_GT(ResolveMateStageCounter(output, "resolve_mate_complete_chain_local_repair_failures").value_or(0), 0U);

  // 壊れた子 AND の len=1 完成印が無効化されていれば、TT に古い完成印が残らず再構築でも失敗しない。
  {
    const auto check_scope = n->DoMoveScoped(alt_check);
    bool stale_complete_remaining = false;
    tt_.ForEachEntry(*n, [&](const tt::Context&, const tt::EntrySnapshot& entry, std::size_t) {
      if (entry.IsProven() && entry.ProvenLen() == MateLen{1} && entry.IsPvChainComplete()) {
        stale_complete_remaining = true;
      }
    });
    EXPECT_FALSE(stale_complete_remaining);
  }

  CapturingOutput second_output;
  SearchInfoReporter second_reporter{second_output,
                                     monitor_,
                                     tt_,
                                     root_expansion,
                                     option,
                                     root_moves_,
                                     ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&second_reporter);
  const auto second_pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue});
  ASSERT_TRUE(second_pv.has_value());
  ASSERT_EQ(second_pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(second_pv->front(), expected_first);
  EXPECT_EQ(ResolveMateStageCounter(second_output, "resolve_mate_complete_chain_local_repair_failures").value_or(0),
            0U);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, FallsBackWhenSiblingIsUnknown) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const tt::SearchResult search_result = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(search_result.Pn(), 0U);

  const auto root_scope = n->DoMoveScoped(search_result.GetProvenData().pv_move);
  const tt::SearchResult and_result = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(and_result.Pn(), 0U);
  const tt::ProvenData& data = and_result.GetProvenData();
  const MateLen expected_len = data.len;
  const Move expected_first = data.pv_move;
  const PieceCount expected_unused = EffectiveUnused(*n, and_result);

  std::vector<std::pair<Move, tt::SearchResult>> responses;
  Move unknown_move = MOVE_NONE;
  for (const ExtMove response : MoveList<LEGAL_ALL>{n->Pos()}) {
    tt::SearchResult child = tt_.RetrieveAfter<LookupMode::kExactLen>(*n, response.move).result;
    ASSERT_EQ(child.Pn(), 0U);
    responses.emplace_back(response.move, child);
    if (unknown_move == MOVE_NONE && response.move != expected_first) {
      unknown_move = response.move;
    }
  }
  ASSERT_NE(unknown_move, MOVE_NONE);

  tt_.Clear();
  tt_.Store(*n, and_result);
  for (const auto& [move, child] : responses) {
    if (move == unknown_move) {
      tt_.StoreAfter(*n, move, tt::SearchResult::MakeUnknown(1, kInfinitePnDn - 1, child.GetProvenData().len));
    } else {
      tt_.StoreAfter(*n, move, child);
    }
  }
  PieceCount selected_unused = kMaxHandCount + 1;

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&reporter);

  const auto pv = core_.ConstructPv(*n, {expected_len, kAlwaysTrue}, {&selected_unused});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), static_cast<std::size_t>(expected_len.Len()));
  EXPECT_EQ(pv->front(), expected_first);
  EXPECT_EQ(selected_unused, expected_unused);
  const auto attempts = ResolveMateStageCounter(output, "resolve_mate_and_witness_attempts");
  const auto hits = ResolveMateStageCounter(output, "resolve_mate_and_witness_hits");
  ASSERT_TRUE(attempts.has_value());
  ASSERT_TRUE(hits.has_value());
  EXPECT_EQ(*attempts, *hits);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, KeepsPvWhenSiblingTupleChangesDuringConstruction) {
  std::atomic_uint64_t& hook_nodes = ResetSearchNodes();
  NodeCounters hook_node_counters{&hook_nodes};
  std::atomic_bool hook_stop{false};
  std::uint64_t clock = 0;
  SearchMonitor hook_monitor{Span<std::atomic_uint64_t*>{hook_node_counters},
                             &hook_stop,
                             /*tt_capacity=*/1,
                             /*pv_interval_ms=*/1,
                             /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                             std::numeric_limits<std::uint64_t>::max(),
                             /*num_threads=*/1,
                             [&clock]() { return ++clock; }};
  tt::TranspositionTable hook_tt;
  hook_tt.Resize(16);
  RootMoves hook_root_moves;
  auto seed_core = std::make_unique<SearchCore>(hook_monitor, hook_tt, hook_root_moves, 0, false, false, 4, false);
  constexpr char kSfen[] = "3l5/9/2+bl2S2/1+R3+R3/+p8/1+p1kl1g2/1NN6/2G1pL3/3+p5 b BS2g2s2n14p 1";
  ::TestNode n{kSfen, NodeType::kOrNode};
  seed_core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const tt::SearchResult search_result = seed_core->IterativeDeepeningSearch(*n, {});
  seed_core->PopExpansion();
  ASSERT_EQ(search_result.Pn(), 0U);
  auto hook_core = std::make_unique<SearchCore>(hook_monitor, hook_tt, hook_root_moves, 0, true, false, 4, false);

  const Move root_move = search_result.GetProvenData().pv_move;
  const auto root_scope = n->DoMoveScoped(root_move);
  const tt::SearchResult and_result = hook_tt.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(and_result.Pn(), 0U);
  const tt::ProvenData& data = and_result.GetProvenData();
  const MateLen expected_len = data.len;
  const Move expected_first = data.pv_move;

  std::vector<std::pair<Move, tt::SearchResult>> responses;
  Move stale_sibling = MOVE_NONE;
  tt::SearchResult stale_result;
  for (const ExtMove response : MoveList<LEGAL_ALL>{n->Pos()}) {
    const tt::SearchResult child = hook_tt.RetrieveAfter<LookupMode::kExactLen>(*n, response.move).result;
    ASSERT_EQ(child.Pn(), 0U);
    responses.emplace_back(response.move, child);
    const tt::ProvenData& child_data = child.GetProvenData();
    if (stale_sibling == MOVE_NONE && response.move != expected_first && child_data.len > MateLen::Zero() &&
        child_data.unused < kMaxHandCount) {
      stale_sibling = response.move;
      stale_result = tt::SearchResult::MakeProven(child_data.proof_hand, child_data.len,
                                                  static_cast<PieceCount>(child_data.unused + 1), child_data.pv_move);
    }
  }
  ASSERT_NE(stale_sibling, MOVE_NONE);

  const auto seed_direct_entries = [&]() {
    hook_tt.Clear();
    hook_tt.Store(*n, and_result);
    for (const auto& [move, child] : responses) {
      hook_tt.StoreAfter(*n, move, child);
    }
  };
  seed_direct_entries();
  PieceCount expected_unused = kMaxHandCount + 1;
  const auto baseline_pv = seed_core->ConstructPv(*n, {expected_len, kAlwaysTrue}, {&expected_unused});
  ASSERT_TRUE(baseline_pv.has_value());
  const std::size_t expected_pv_size = baseline_pv->size();
  ASSERT_EQ(baseline_pv->front(), expected_first);
  seed_direct_entries();

  ::TestNode writer_n{kSfen, NodeType::kOrNode};
  writer_n->DoMove<kSkipRepetitionJudge>(root_move);
  bool tuple_changed = false;
  PieceCount selected_unused = kMaxHandCount + 1;
  LocalExpansion root_expansion{ExactLenTag{}, {}, hook_tt, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  output.on_progress = [&]() {
    if (!tuple_changed) {
      hook_tt.StoreAfter(*writer_n, stale_sibling, stale_result);
      tuple_changed = true;
    }
  };
  SearchInfoReporter reporter{output,
                              hook_monitor,
                              hook_tt,
                              root_expansion,
                              option,
                              hook_root_moves,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  hook_core->SetReporter(&reporter);

  const auto pv = hook_core->ConstructPv(*n, {expected_len, kAlwaysTrue}, {&selected_unused});

  ASSERT_TRUE(tuple_changed);
  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), expected_pv_size);
  EXPECT_EQ(pv->front(), expected_first);
  // 基準より駒余りが少ない同手順の証明へ改善してよい。多い方へ落ちてはならない。
  EXPECT_LE(selected_unused, expected_unused);
  EXPECT_LT(ResolveMateStageCounter(output, "resolve_mate_tt_witness_read_calls").value_or(100000), 100000U);
  EXPECT_EQ(ResolveMateStageCounter(output, "resolve_mate_tt_witness_budget_exhausted").value_or(1), 0U);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, FallsBackForRedundantInterposition) {
  auto redundant_core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 4, true);
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b r 1", NodeType::kOrNode};
  redundant_core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const tt::SearchResult search_result = redundant_core->IterativeDeepeningSearch(*n, {});
  redundant_core->PopExpansion();
  ASSERT_EQ(search_result.Pn(), 0U);

  const auto root_scope = n->DoMoveScoped(search_result.GetProvenData().pv_move);
  const tt::SearchResult and_result = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(and_result.Pn(), 0U);
  const MateLen expected_len = and_result.GetProvenData().len;
  const PieceCount expected_unused = EffectiveUnused(*n, and_result);
  const Move expected_first = USI::to_move(n->Pos(), "1a1b");
  ASSERT_NE(expected_first, MOVE_NONE);
  PieceCount selected_unused = kMaxHandCount + 1;

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  redundant_core->SetReporter(&reporter);

  const auto pv = redundant_core->ConstructPv(*n, {expected_len, kAlwaysTrue}, {&selected_unused});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), 2U);
  EXPECT_EQ(pv->front(), expected_first);
  EXPECT_EQ(selected_unused, expected_unused);
  const auto attempts = ResolveMateStageCounter(output, "resolve_mate_and_witness_attempts");
  const auto hits = ResolveMateStageCounter(output, "resolve_mate_and_witness_hits");
  ASSERT_TRUE(attempts.has_value());
  ASSERT_TRUE(hits.has_value());
  EXPECT_EQ(*attempts, *hits);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, StopsAfterKnownDisproofBeforeConstructingOtherCandidates) {
  ::TestNode n{"4k4/9/9/9/9/9/9/4R4/4K4 w pgs 1", NodeType::kAndNode};
  std::vector<Move> moves;
  for (const ExtMove move : MoveList<LEGAL_ALL>{n->Pos()}) {
    moves.push_back(move.move);
  }
  ASSERT_GE(moves.size(), 3U);

  tt_.StoreAfter(*n, moves[0], tt::SearchResult::MakeDisproven(HAND_ZERO));
  tt_.StoreAfter(*n, moves[1], tt::SearchResult::MakeProven(HAND_ZERO, MateLen{3}, 0));
  tt_.StoreAfter(*n, moves[2], tt::SearchResult::MakeUnknown(2, 3, MateLen{2}));

  LocalExpansion root_expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{output,
                              monitor_,
                              tt_,
                              root_expansion,
                              option,
                              root_moves_,
                              ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core_.SetReporter(&reporter);

  const auto pv = core_.ConstructPv(*n, {MateLen{4}});

  EXPECT_FALSE(pv.has_value());
  EXPECT_EQ(ResolveMateStageCounter(output, "resolve_mate_or_calls").value_or(0), 0U);
  EXPECT_EQ(ResolveMateStageCounter(output, "resolve_mate_and_descents").value_or(0), 0U);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, SameSquareUnknownDropUsesFixedCaptureWithoutIndividualProof) {
  ::TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b gs 1", NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  const auto attack = USI::to_move(n.Pos(), "1e5e");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(attack));
  n->DoMove(attack);
  const auto seed = USI::to_move(n.Pos(), "S*5b");
  const auto unknown = USI::to_move(n.Pos(), "G*5b");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(seed));
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(unknown));
  auto core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 1, true);
  {
    const auto scope = n->DoMoveScoped(seed);
    core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto proof = core->IterativeDeepeningSearch(*n, {});
    core->PopExpansion();
    ASSERT_EQ(proof.Pn(), 0U);
    tt_.Store(*n, proof);
  }
  ASSERT_EQ(tt_.RetrieveAfter<LookupMode::kExactLen>(*n, seed).result.Pn(), 0U);
  ASSERT_NE(tt_.RetrieveAfter<LookupMode::kExactLen>(*n, unknown).result.Pn(), 0U);
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  DiagnosticSettings trace_settings;
  trace_settings.pv_trace = true;
  core->SetPvDiagnostics(trace_settings);
  LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  option.diag = trace_settings;
  CapturingOutput output;
  SearchInfoReporter reporter{
      output, monitor_, tt_, expansion, option, root_moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core->SetReporter(&reporter);
  const auto pv = core->ConstructPv(
      *n, {MateLen{15}, [&](const MovesFromRoot& line) { return ValidatePvSuffix(*n, line, nullptr); }});
  ASSERT_TRUE(pv);
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_GT(ResolveMateStageCounter(output, "inferred_drop_hits").value_or(0), 0U);
  EXPECT_GT(ResolveMateStageCounter(output, "inferred_drop_removed").value_or(0), 0U);
  const auto target_trace = std::string{"pv inferred drop move=G*5b pn=1 dn=1 path="} + std::to_string(path);
  EXPECT_TRUE(std::any_of(output.messages.begin(), output.messages.end(),
                          [&](const auto& message) { return message.find(target_trace) != std::string::npos; }));
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, SameSquareProvenDropsReachFixedCaptureAndRemainWhenThresholdFails) {
  ::TestNode n{"2k2+R3/4pS3/p2P1r3/nPBs5/6l2/2lN2p2/1N1p5/1S7/9 w SPb4gn2l11p 56", NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  auto core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 1, true);
  unsigned proven_drops = 0;
  for (const auto item : MoveList<LEGAL_ALL>{n.Pos()}) {
    const Move move = item.move;
    if (!is_drop(move) || USI::move(move).substr(2) != "6a") {
      continue;
    }
    const auto scope = n->DoMoveScoped(move);
    core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto proof = core->IterativeDeepeningSearch(*n, {});
    core->PopExpansion();
    if (proof.Pn() == 0) {
      tt_.Store(*n, proof);
      ++proven_drops;
    }
    const auto capture = USI::to_move(n.Pos(), "4a6a");
    if (capture != MOVE_NONE && MoveList<LEGAL_ALL>{n.Pos()}.contains(capture) && n.Pos().gives_check(capture)) {
      const auto capture_scope = n->DoMoveScoped(capture);
      const auto piece = move_dropped_piece(move);
      // 既存の無効合判定用の仮想局面を探索する。固定捕獲後の手数比較には使わない。
      n.Pos().steal_hand(piece);
      const auto restore_hand = Defer([&] { n.Pos().give_hand(piece); });
      core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
      const auto adjusted = core->IterativeDeepeningSearch(*n, {});
      core->PopExpansion();
      if (adjusted.Pn() == 0) {
        tt_.Store(*n, adjusted);
      }
    }
  }
  ASSERT_GE(proven_drops, 2U);
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{
      output, monitor_, tt_, expansion, option, root_moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core->SetReporter(&reporter);
  const auto pv = core->ConstructPv(
      *n, {MateLen{15}, [&](const MovesFromRoot& line) { return ValidatePvSuffix(*n, line, nullptr); }});
  ASSERT_TRUE(pv);
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, SameSquareKnownDisproofIsNotInferredAway) {
  ::TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b gs 1", NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  const auto attack = USI::to_move(n.Pos(), "1e5e");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(attack));
  n->DoMove(attack);
  const auto seed = USI::to_move(n.Pos(), "S*5b");
  const auto conflicting = USI::to_move(n.Pos(), "G*5b");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(seed));
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(conflicting));
  auto core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 1, true);
  {
    const auto scope = n->DoMoveScoped(seed);
    core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto proof = core->IterativeDeepeningSearch(*n, {});
    core->PopExpansion();
    ASSERT_EQ(proof.Pn(), 0U);
    tt_.Store(*n, proof);
  }
  // 同升の結果が矛盾している場合の防御であり、この局面の不詰証明ではない。
  tt_.StoreAfter(*n, conflicting, tt::SearchResult::MakeDisproven(n->OrHandAfter(conflicting)));
  ASSERT_EQ(tt_.RetrieveAfter<LookupMode::kExactLen>(*n, conflicting).result.Dn(), 0U);
  EXPECT_TRUE(detail::IsGroupedInvalidDrop(*n, seed, to_sq(seed)));
  EXPECT_TRUE(detail::IsGroupedInvalidDrop(*n, conflicting, to_sq(seed)));
  EXPECT_FALSE(detail::IsGroupedInvalidDrop(*n, conflicting, to_sq(attack)));
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  EXPECT_FALSE(core->ConstructPv(*n, {MateLen{15}}));
  EXPECT_EQ(tt_.RetrieveAfter<LookupMode::kExactLen>(*n, conflicting).result.Dn(), 0U);
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

}  // namespace

TEST_F(SearchCoreResolveMateAndWitnessTest, OptionalDuplicateCounterPreservesProofCallbacksConsumptionAndStop) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  const auto root_scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
  const auto sfen = n.Pos().sfen();
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  struct Observation {
    std::optional<PvProofCertificate> proof;
    PvProofCertificateReadStatus status;
    std::vector<PvWitnessContext> completed_contexts;
    std::vector<std::array<std::uint64_t, 4>> completed_updates;
    std::uint64_t consumed{};
    std::uint64_t fresh{};
  };
  const auto observe = [&](bool collect, std::uint64_t consume_limit) {
    Observation observation;
    PvProofCertificateReadDiagnostics diagnostics;
    EXPECT_TRUE(diagnostics.collect_duplicate_context_reads);
    diagnostics.collect_duplicate_context_reads = collect;
    diagnostics.on_completed = [&](Node&, const auto& completed) {
      observation.completed_contexts.push_back(completed->Context());
      observation.completed_updates.push_back({completed->Update().hand, completed->Update().len.Len(),
                                               completed->Update().effective_unused, completed->Children().size()});
      return true;
    };
    observation.proof = ReadBoundedPvProofCertificate(
        *n, MateLen{32}, guide, [&] { return ++observation.consumed <= consume_limit; }, std::nullopt,
        &observation.status, &diagnostics);
    observation.fresh = diagnostics.fresh_certificate_nodes;
    if (!collect) {
      EXPECT_EQ(diagnostics.duplicate_context_reads, 0U);
    }
    EXPECT_EQ(n.Pos().sfen(), sfen);
    return observation;
  };
  for (const auto limit : {std::numeric_limits<std::uint64_t>::max(), std::uint64_t{3}}) {
    const auto counted = observe(true, limit);
    const auto skipped = observe(false, limit);
    ASSERT_EQ(counted.proof.has_value(), skipped.proof.has_value());
    if (counted.proof) {
      EXPECT_EQ(counted.proof->root->NodeCount(), skipped.proof->root->NodeCount());
      EXPECT_EQ(counted.proof->resolution.update.len, skipped.proof->resolution.update.len);
      ASSERT_GE(counted.proof->root->Children().size(), 2U);
    }
    EXPECT_EQ(counted.completed_contexts, skipped.completed_contexts);
    EXPECT_EQ(counted.completed_updates, skipped.completed_updates);
    EXPECT_EQ(counted.consumed, skipped.consumed);
    EXPECT_EQ(counted.fresh, skipped.fresh);
    EXPECT_EQ(counted.status.reads, skipped.status.reads);
    EXPECT_EQ(counted.status.context, skipped.status.context);
    EXPECT_EQ(counted.status.stops.Has(PvStopReason::kCertificateReads),
              skipped.status.stops.Has(PvStopReason::kCertificateReads));
    EXPECT_EQ(counted.status.stops.Has(PvStopReason::kCertificateLogical),
              skipped.status.stops.Has(PvStopReason::kCertificateLogical));
    EXPECT_EQ(counted.status.stop_hit, skipped.status.stop_hit);
    EXPECT_STREQ(counted.status.reason, skipped.status.reason);
    EXPECT_STREQ(counted.status.capacity_reason, skipped.status.capacity_reason);
    EXPECT_EQ(counted.status.stop_hit, limit == 3);
  }
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CertificateChildAuditRecordsCompletedAndUnvisitedResponses) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  const auto scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto certificate = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue);
  ASSERT_TRUE(certificate);
  ASSERT_GE(certificate->root->Children().size(), 2U);
  std::map<PvWitnessContext, MateLen> prior;
  const auto index = [&](auto&& self, const auto& proof) -> void {
    prior.emplace(proof->Context(), proof->Update().len);
    for (const auto& child : proof->Children()) {
      self(self, child.second);
    }
  };
  index(index, certificate->root);
  const auto make_diagnostics = [&] {
    PvProofCertificateReadDiagnostics diagnostics;
    for (const auto& [move, child] : certificate->root->Children()) {
      diagnostics.children.push_back({move, child->Context(), std::nullopt});
    }
    return diagnostics;
  };
  auto diagnostics = make_diagnostics();
  PvProofCertificateReadStatus status;
  ASSERT_TRUE(ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, &status, &diagnostics));
  EXPECT_STREQ(status.reason, "certified");
  std::uint64_t children_reads = 0;
  for (const auto& child : diagnostics.children) {
    EXPECT_STREQ(child.reason, "certified");
    const auto found = prior.find(child.context);
    ASSERT_NE(found, prior.end());
    EXPECT_EQ(found->second, child.certified_upper);
    children_reads += child.reads;
  }
  EXPECT_EQ(children_reads + 1, status.reads);
  diagnostics = make_diagnostics();
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{32}, [](const Node&) -> std::optional<Move> { return std::nullopt; }, kAlwaysTrue, std::nullopt,
      &status, &diagnostics));
  EXPECT_STREQ(status.reason, "unknown_guide");
  EXPECT_STREQ(diagnostics.children.front().reason, "unknown_guide");
  EXPECT_STREQ(diagnostics.children.back().reason, "not_visited");
  EXPECT_FALSE(diagnostics.children.front().certified_upper);
  EXPECT_EQ(status.reads, 2U);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CompletedZeroUnusedGoalReuseAvoidsFreshGraphAndChargesAllNodes) {
  ::TestNode n{"8k/6G2/7R1/9/9/9/9/9/9 b - 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  tt_.Store(*n, searched);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto completed = ReadBoundedPvProofCertificate(*n, MateLen{8}, guide, kAlwaysTrue);
  ASSERT_TRUE(completed);
  ASSERT_EQ(completed->resolution.update.effective_unused, 0U);
  ASSERT_GT(completed->root->NodeCount(), 1U);
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto sfen = n->Pos().sfen();
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.compare_reuse_after_guide = true;
  diagnostics.reuse_max_len = [&](const Node&) { return std::optional{completed->resolution.update.len}; };
  const auto root_depth = n->GetDepth();
  diagnostics.certified_reuse = [&](const Node& node, MateLen) {
    return node.GetDepth() == root_depth ? completed->root : nullptr;
  };
  unsigned guide_reads = 0;
  const auto observed_guide = [&](const Node& node) {
    ++guide_reads;
    return guide(node);
  };
  std::uint64_t calls = 0;
  const auto reused = ReadBoundedPvProofCertificate(
      *n, MateLen{8}, observed_guide,
      [&] {
        ++calls;
        return true;
      },
      std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(reused);
  EXPECT_EQ(reused->root, completed->root);
  EXPECT_EQ(guide_reads, 0U);
  EXPECT_EQ(diagnostics.fresh_certificate_nodes, 0U);
  EXPECT_EQ(diagnostics.reuse_scan_nodes, completed->root->NodeCount());
  EXPECT_GT(calls, completed->root->NodeCount());
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(n->Pos().sfen(), sfen);

  // fresh枠0でも、既所有graph全体の論理容量とscanは従来上限のまま共有できる。
  diagnostics.fresh_node_limit = 0;
  const auto no_fresh =
      ReadBoundedPvProofCertificate(*n, MateLen{8}, observed_guide, kAlwaysTrue, std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(no_fresh);
  EXPECT_EQ(no_fresh->root, completed->root);
  diagnostics.fresh_node_limit = std::numeric_limits<std::uint64_t>::max();

  // 同じ実証明をcoldで作ると、fresh枠1ではrootまで完成できずpartialを採用しない。
  PvProofCertificateReadDiagnostics bounded_fresh;
  bounded_fresh.fresh_node_limit = 1;
  PvProofCertificateReadStatus fresh_status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{8}, observed_guide, kAlwaysTrue, std::nullopt, &fresh_status,
                                             &bounded_fresh));
  EXPECT_EQ(bounded_fresh.fresh_certificate_nodes, 1U);
  EXPECT_STREQ(fresh_status.capacity_reason, "fresh_nodes");
  EXPECT_FALSE(fresh_status.stops.Has(PvStopReason::kCertificateLogical));
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);

  // 未達の有限目標は通常guideを隠さない。
  diagnostics.reuse_max_len = [](const Node&) { return std::optional{MateLen::Zero()}; };
  guide_reads = 0;
  const auto fresh =
      ReadBoundedPvProofCertificate(*n, MateLen{8}, observed_guide, kAlwaysTrue, std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(fresh);
  EXPECT_NE(fresh->root, completed->root);
  EXPECT_GT(guide_reads, 0U);

  // 先行scan中のstop、forced不一致、論理/深さ上限でも成功へ復帰しない。
  diagnostics.reuse_max_len = [&](const Node&) { return std::optional{completed->resolution.update.len}; };
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  calls = 0;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{8}, unknown, [&] { return ++calls < 3; }, std::nullopt, nullptr, &diagnostics));
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{8}, unknown, kAlwaysTrue, MOVE_NULL, nullptr, &diagnostics));
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{8}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics, 1));
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{8}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics, 100, 1));
  // 完成済みgraphでも新しいactive祖先とのcycle検査を省略しない。
  auto cyclic = std::make_shared<PvProofCertificateNode>(*completed->root);
  auto cyclic_child = std::make_shared<PvProofCertificateNode>(*cyclic->Children().front().second);
  MutatePvCompletedContextForTest(*cyclic_child, [&](auto& value) { value.board_key = cyclic->Context().board_key; });
  MutatePvCompletedContextForTest(*cyclic_child, [&](auto& value) { value.or_hand = cyclic->Context().or_hand; });
  MutatePvProofChildrenForTest(*cyclic, [&](auto& children) { children.front().second = cyclic_child; });
  diagnostics.certified_reuse = [cyclic](const Node&, MateLen) { return cyclic; };
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{8}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics));
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(n->Pos().sfen(), sfen);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, RuleStrategyPreferenceDoesNotLowerActualHOrBypassReuseContracts) {
  ::TestNode n{"8k/6G2/7R1/9/9/9/9/9/9 b - 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  tt_.Store(*n, searched);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto completed = ReadBoundedPvProofCertificate(*n, MateLen{8}, guide, kAlwaysTrue);
  ASSERT_TRUE(completed);
  ASSERT_GT(completed->resolution.update.len, MateLen::Zero());
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto sfen = n->Pos().sfen();
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.compare_reuse_after_guide = true;
  diagnostics.reuse_max_len = [](const Node&) { return std::optional{MateLen::Zero()}; };
  diagnostics.certified_reuse = [&](const Node& node, MateLen) {
    return node.GetDepth() == n->GetDepth() ? completed->root : nullptr;
  };
  // このcallbackは選好のみを模擬する。実証明の値を目標0へ上書きする権限はない。
  diagnostics.prefer_certified_rule = [&](const Node&, const auto& root) { return root == completed->root; };
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  const auto reused =
      ReadBoundedPvProofCertificate(*n, MateLen{8}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(reused);
  EXPECT_EQ(reused->root, completed->root);
  EXPECT_EQ(reused->resolution.update.len, completed->resolution.update.len);
  EXPECT_NE(reused->resolution.update.len, MateLen::Zero());
  EXPECT_EQ(diagnostics.fresh_certificate_nodes, 0U);
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen::Zero(), unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics));
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{8}, unknown, kAlwaysTrue, MOVE_NULL, nullptr, &diagnostics));
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{8}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics, 1));
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{8}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics, 100, 1));
  unsigned calls = 0;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{8}, unknown, [&] { return ++calls < 3; }, std::nullopt, nullptr, &diagnostics));
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(n->Pos().sfen(), sfen);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CompletedGoalReuseDoesNotHideGuideWhenPawnRemainsUnused) {
  ::TestNode n{"8k/6G2/7R1/9/9/9/9/9/9 b P 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  tt_.Store(*n, searched);
  unsigned guide_reads = 0;
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    ++guide_reads;
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto completed = ReadBoundedPvProofCertificate(*n, MateLen{8}, guide, kAlwaysTrue);
  ASSERT_TRUE(completed);
  ASSERT_GT(completed->resolution.update.effective_unused, 0U);
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.compare_reuse_after_guide = true;
  diagnostics.reuse_max_len = [&](const Node&) { return std::optional{completed->resolution.update.len}; };
  const auto root_depth = n->GetDepth();
  diagnostics.certified_reuse = [&](const Node& node, MateLen) {
    return node.GetDepth() == root_depth ? completed->root : nullptr;
  };
  guide_reads = 0;
  const auto fresh =
      ReadBoundedPvProofCertificate(*n, MateLen{8}, guide, kAlwaysTrue, std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(fresh);
  EXPECT_NE(fresh->root, completed->root);
  EXPECT_GT(guide_reads, 0U);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, ImmutableCertificateReuseChecksContextQueryCycleAndStop) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  const auto root_scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto certificate = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue);
  ASSERT_TRUE(certificate);
  ASSERT_GT(certificate->root->NodeCount(), 1U);
  ASSERT_TRUE(certificate->root->Witness());
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  const auto original_sfen = n->Pos().sfen();
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.certified_reuse = [&](const Node&, MateLen) { return certificate->root; };
  const auto reused =
      ReadBoundedPvProofCertificate(*n, MateLen{32}, unknown, kAlwaysTrue, std::nullopt, &status, &diagnostics);
  ASSERT_TRUE(reused);
  EXPECT_EQ(reused->root, certificate->root);
  EXPECT_EQ(reused->resolution.witness, certificate->resolution.witness);
  EXPECT_EQ(diagnostics.reused_logical_nodes, certificate->root->NodeCount());
  EXPECT_EQ(diagnostics.reuse_scan_nodes, certificate->root->NodeCount());
  EXPECT_EQ(diagnostics.fresh_certificate_nodes, 0U);
  EXPECT_EQ(status.reads, 1U);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(n->Pos().sfen(), original_sfen);

  for (const auto field : {1U, 2U, 3U}) {
    auto wrong = std::make_shared<PvProofCertificateNode>(*certificate->root);
    MutatePvCompletedContextForTest(*wrong, [&](auto& value) { FlipPvWitnessContextFieldForTest(value, field); });
    diagnostics = PvProofCertificateReadDiagnostics{};
    diagnostics.certified_reuse = [wrong](const Node&, MateLen) { return wrong; };
    EXPECT_FALSE(
        ReadBoundedPvProofCertificate(*n, MateLen{32}, unknown, kAlwaysTrue, std::nullopt, &status, &diagnostics));
    EXPECT_EQ(diagnostics.reused_logical_nodes, 0U);
  }
  diagnostics = PvProofCertificateReadDiagnostics{};
  diagnostics.certified_reuse = [&](const Node&, MateLen) { return certificate->root; };
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, certificate->resolution.update.len - 1, unknown, kAlwaysTrue,
                                             std::nullopt, &status, &diagnostics));
  diagnostics = PvProofCertificateReadDiagnostics{};
  diagnostics.certified_reuse = [&](const Node&, MateLen) { return certificate->root; };
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, unknown, kAlwaysTrue, MOVE_NULL, &status, &diagnostics));

  for (const bool cycle : {true, false}) {
    auto wrong = std::make_shared<PvProofCertificateNode>(*certificate->root);
    auto child = std::make_shared<PvProofCertificateNode>(*wrong->Children().front().second);
    if (cycle) {
      MutatePvCompletedContextForTest(*child, [&](auto& value) { value.board_key = wrong->Context().board_key; });
      MutatePvCompletedContextForTest(*child, [&](auto& value) { value.or_hand = wrong->Context().or_hand; });
    } else {
      MutatePvCompletedContextForTest(*child, [&](auto& value) { value.depth = wrong->Context().depth + 64; });
    }
    MutatePvProofChildrenForTest(*wrong, [&](auto& children) { children.front().second = child; });
    diagnostics = PvProofCertificateReadDiagnostics{};
    diagnostics.certified_reuse = [wrong](const Node&, MateLen) { return wrong; };
    EXPECT_FALSE(
        ReadBoundedPvProofCertificate(*n, MateLen{32}, unknown, kAlwaysTrue, std::nullopt, &status, &diagnostics));
    EXPECT_EQ(diagnostics.reused_logical_nodes, 0U);
  }
  diagnostics = PvProofCertificateReadDiagnostics{};
  diagnostics.certified_reuse = [&](const Node&, MateLen) { return certificate->root; };
  std::uint64_t calls = 0;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{32}, unknown, [&] { return ++calls <= 2; }, std::nullopt, &status, &diagnostics));
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_EQ(diagnostics.reused_logical_nodes, 0U);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(n->Pos().sfen(), original_sfen);
  diagnostics = PvProofCertificateReadDiagnostics{};
  diagnostics.certified_reuse = [&](const Node&, MateLen) { return certificate->root; };
  calls = 0;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{32}, unknown, [&] { return ++calls <= certificate->root->NodeCount() + 2; }, std::nullopt, &status,
      &diagnostics));
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_EQ(diagnostics.reused_logical_nodes, certificate->root->NodeCount());
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CertificateReadStatusSeparatesStopAndUnknownFromDisproof) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto before = n->GetPathKey();
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  PvProofCertificateReadStatus status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, unknown, kAlwaysFalse, std::nullopt, &status));
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_EQ(status.reads, 0U);
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, unknown, kAlwaysTrue, std::nullopt, &status));
  EXPECT_STREQ(status.reason, "unknown_guide");
  EXPECT_EQ(status.reads, 1U);
  EXPECT_EQ(status.context[1], before);
  EXPECT_EQ(n->GetPathKey(), before);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, AlternativeCertificateRecoversUnknownGuideWithConcreteProof) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  Move mate = MOVE_NONE;
  for (const auto item : MoveList<LEGAL_ALL>{n->Pos()}) {
    if (!n->Pos().gives_check(item.move)) {
      continue;
    }
    const auto scope = n->DoMoveScoped(item.move);
    if (MoveList<LEGAL_ALL>{n->Pos()}.size() == 0) {
      mate = item.move;
      break;
    }
  }
  ASSERT_NE(mate, MOVE_NONE);
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.alternative_guides = [mate](Node&, MateLen) { return std::vector<Move>{mate}; };
  diagnostics.request_max_len = [](const Node&) { return std::optional{MateLen{1}}; };
  PvProofCertificateReadStatus status;
  unsigned consumed = 0;
  const auto proof = ReadBoundedPvProofCertificate(
      *n, MateLen{9}, [](const Node&) -> std::optional<Move> { return std::nullopt; },
      [&] {
        ++consumed;
        return true;
      },
      std::nullopt, &status, &diagnostics);
  ASSERT_TRUE(proof);
  EXPECT_EQ(proof->resolution.update.len, MateLen{1});
  ASSERT_TRUE(proof->resolution.witness);
  EXPECT_EQ(proof->resolution.witness->GetMove(), mate);
  EXPECT_FALSE(proof->resolution.witness->Next());
  EXPECT_EQ(diagnostics.alternative_attempts, 1U);
  EXPECT_EQ(diagnostics.alternative_successes, 1U);
  EXPECT_GT(consumed, proof->reads);
  EXPECT_EQ(std::string_view{status.reason}, "certified");
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_FALSE(tt_.Retrieve<LookupMode::kExactLen>(*n).result.IsFinal());
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CurrentTtCertificateKeepsPartialSnapshotStopped) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  // 有効なroot entryの次のnull slotを読む前だけ止め、部分selectionを採らせない。
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{1}, 0, USI::to_move(n->Pos(), "G*2b")));
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.alternative_attempts = 3;
  diagnostics.request_max_len = [](const Node&) { return std::optional{MateLen{7}}; };
  unsigned calls = 0;
  const auto proof =
      ReadCurrentTtPvProofCertificate(*n, tt_, MateLen{3}, [&] { return ++calls <= 2; }, status, diagnostics, 1024);
  EXPECT_FALSE(proof);
  EXPECT_TRUE(status.stop_hit);
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_EQ(calls, 3U);
  EXPECT_EQ(diagnostics.tt_slot_reads, 1U);
  EXPECT_EQ(diagnostics.alternative_attempts, 3U);
  ASSERT_TRUE(diagnostics.request_max_len);
  EXPECT_EQ(diagnostics.request_max_len(*n), MateLen{7});
  EXPECT_FALSE(diagnostics.alternative_guides);
  EXPECT_FALSE(diagnostics.short_alternative_guides);
  EXPECT_FALSE(diagnostics.guided_upper);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CurrentTtCertificateRejectsShortNumericHintWithoutAllAndProof) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto longer = USI::to_move(n->Pos(), "G*2a");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.contains(longer));
  ASSERT_TRUE(n->Pos().gives_check(longer));
  {
    const auto scope = n->DoMoveScoped(longer);
    ASSERT_GT(MoveList<LEGAL_ALL>{n->Pos()}.size(), 0U);
  }
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{1}, 0, longer));
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  const auto proof = ReadCurrentTtPvProofCertificate(*n, tt_, MateLen{1}, kAlwaysTrue, status, diagnostics, 1024);
  EXPECT_FALSE(proof);
  EXPECT_FALSE(status.stop_hit);
  EXPECT_GT(diagnostics.tt_slot_reads, 0U);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CurrentTtCertificateRecoversBoundFailureWithoutRefillingAlternatives) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto longer = USI::to_move(n->Pos(), "G*2a");
  const auto shorter = USI::to_move(n->Pos(), "G*2b");
  {
    const auto scope = n->DoMoveScoped(shorter);
    ASSERT_TRUE(n->Pos().in_check());
    ASSERT_EQ(MoveList<LEGAL_ALL>{n->Pos()}.size(), 0U);
    // 0手終端は通常TTに保存しない。1手上界hintを候補にし、実終端0をreaderで再検証する。
    tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{1}, 0));
    ASSERT_EQ(tt_.Retrieve<LookupMode::kExactLen>(*n).result.Pn(), 0U);
  }
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{3}, 0, longer));
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.alternative_attempts = diagnostics.alternative_limit - 1;
  const auto proof = ReadCurrentTtPvProofCertificate(*n, tt_, MateLen{3}, kAlwaysTrue, status, diagnostics, 1024);
  ASSERT_TRUE(proof) << status.reason << " alternatives=" << diagnostics.alternative_attempts
                     << " probes=" << diagnostics.alternative_child_probes << " slots=" << diagnostics.tt_slot_reads;
  EXPECT_EQ(proof->resolution.update.len, MateLen{1});
  ASSERT_TRUE(proof->resolution.witness);
  EXPECT_EQ(proof->resolution.witness->GetMove(), shorter);
  EXPECT_TRUE(HasCompletedPvProofRootContract(*n, *proof, MateLen{1}, std::nullopt, 1024));
  EXPECT_EQ(diagnostics.alternative_attempts, diagnostics.alternative_limit);
  EXPECT_EQ(diagnostics.alternative_successes, 1U);
  // 別reader呼出しにも消費済み8回を引き継ぐ。TT hintだけで成功へ戻さない。
  EXPECT_FALSE(ReadCurrentTtPvProofCertificate(*n, tt_, MateLen{3}, kAlwaysTrue, status, diagnostics, 1024));
  EXPECT_EQ(diagnostics.alternative_attempts, diagnostics.alternative_limit);
  EXPECT_EQ(diagnostics.alternative_successes, 1U);
  EXPECT_FALSE(status.stop_hit);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, RuleHintTriggersAlternativeWithoutCappingActualProof) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto root_depth = n->GetDepth();
  const Move longer = USI::to_move(n->Pos(), "G*2a");
  const Move shorter = USI::to_move(n->Pos(), "G*2b");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.contains(longer));
  ASSERT_TRUE(n->Pos().gives_check(longer));
  {
    const auto scope = n->DoMoveScoped(longer);
    core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto searched = core_.IterativeDeepeningSearch(*n, {});
    core_.PopExpansion();
    ASSERT_EQ(searched.Pn(), 0U);
    tt_.Store(*n, searched);
  }
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    if (node.GetDepth() == root_depth) {
      return longer;
    }
    const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return result.Pn() == 0 ? std::optional<Move>{result.GetProvenData().pv_move} : std::nullopt;
  };
  const auto original = ReadBoundedPvProofCertificate(*n, MateLen{9}, guide, kAlwaysTrue);
  ASSERT_TRUE(original);
  ASSERT_GT(original->resolution.update.len, MateLen{1});
  // 数値hintより長くても現在目標内の完成枝には、共通候補枠を使わない。
  // より厳しい現在目標では同じ全AND readerが代替の具体的な詰みを認証する。
  PvProofCertificateReadDiagnostics met_goal;
  met_goal.guided_upper = [root_depth](const Node& node) -> std::optional<MateLen> {
    return node.GetDepth() == root_depth ? std::optional{MateLen::Zero()} : std::nullopt;
  };
  met_goal.request_max_len = [root_depth, &original](const Node& node) -> std::optional<MateLen> {
    return node.GetDepth() == root_depth ? std::optional{original->resolution.update.len} : std::nullopt;
  };
  unsigned providers = 0;
  met_goal.alternative_guides = [&](Node&, MateLen) {
    ++providers;
    return std::vector<Move>{shorter};
  };
  const auto kept = ReadBoundedPvProofCertificate(*n, MateLen{9}, guide, kAlwaysTrue, std::nullopt, nullptr, &met_goal);
  ASSERT_TRUE(kept);
  EXPECT_EQ(kept->resolution.update.len, original->resolution.update.len);
  EXPECT_EQ(kept->resolution.witness->GetMove(), longer);
  EXPECT_EQ(kept->root->NodeCount(), original->root->NodeCount());
  EXPECT_EQ(providers, 0U);
  EXPECT_EQ(met_goal.alternative_attempts, 0U);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  met_goal.request_max_len = [root_depth, &original](const Node& node) -> std::optional<MateLen> {
    return node.GetDepth() == root_depth ? std::optional{original->resolution.update.len - 2} : std::nullopt;
  };
  const auto tightened =
      ReadBoundedPvProofCertificate(*n, MateLen{9}, guide, kAlwaysTrue, std::nullopt, nullptr, &met_goal);
  ASSERT_TRUE(tightened);
  EXPECT_EQ(tightened->resolution.update.len, MateLen{1});
  EXPECT_EQ(tightened->resolution.witness->GetMove(), shorter);
  EXPECT_EQ(providers, 1U);
  EXPECT_EQ(met_goal.alternative_attempts, 1U);
  EXPECT_EQ(met_goal.alternative_successes, 1U);
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.guided_upper = [root_depth](const Node& node) -> std::optional<MateLen> {
    return node.GetDepth() == root_depth ? std::optional{MateLen::Zero()} : std::nullopt;
  };
  diagnostics.alternative_guides = [&](Node& node, MateLen max_len) {
    EXPECT_EQ(node.GetDepth(), root_depth);
    EXPECT_EQ(max_len, original->resolution.update.len - 2);
    return std::vector<Move>{shorter};
  };
  const auto completed =
      ReadBoundedPvProofCertificate(*n, MateLen{9}, guide, kAlwaysTrue, std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(completed);
  EXPECT_EQ(completed->resolution.update.len, MateLen{1});  // 規則hint0を超える全H1を認証する。
  EXPECT_EQ(completed->resolution.witness->GetMove(), shorter);
  ASSERT_EQ(completed->root->Children().size(), 1U);
  EXPECT_TRUE(completed->root->Children().front().second->Children().empty());
  EXPECT_EQ(diagnostics.alternative_attempts, 1U);
  EXPECT_EQ(diagnostics.alternative_successes, 1U);
  MovesFromRoot pv;
  pv.Push(shorter);
  EXPECT_TRUE(ValidatePvSuffix(*n, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, pv));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  // 現在queryを超えるguideでは、浅いORの代替を先に全認証する。旧長経路を先に読まない。
  PvProofCertificateReadDiagnostics priority;
  priority.guided_upper = [root_depth, &original](const Node& node) -> std::optional<MateLen> {
    return node.GetDepth() == root_depth ? std::optional{original->resolution.update.len} : std::nullopt;
  };
  priority.request_max_len = [](const Node&) { return std::optional{MateLen{1}}; };
  priority.alternative_guides = [&](Node&, MateLen max_len) {
    EXPECT_EQ(max_len, original->resolution.update.len - 2);
    return std::vector<Move>{shorter};
  };
  std::uint64_t old_descendants = 0;
  const auto counted_guide = [&](const Node& node) -> std::optional<Move> {
    old_descendants += node.GetDepth() != root_depth;
    return guide(node);
  };
  std::uint64_t priority_checks = 0;
  const auto prioritized = ReadBoundedPvProofCertificate(
      *n, MateLen{9}, counted_guide, [&] { return ++priority_checks != 0; }, std::nullopt, nullptr, &priority);
  ASSERT_TRUE(prioritized);
  EXPECT_EQ(prioritized->resolution.update.len, MateLen{1});
  EXPECT_EQ(prioritized->resolution.witness->GetMove(), shorter);
  EXPECT_EQ(old_descendants, 0U);
  EXPECT_EQ(priority.alternative_attempts, 1U);
  EXPECT_EQ(priority.alternative_successes, 1U);
  // query内の既知上界でも、providerが短い候補を返せば同じ全認証を先に行う。
  priority.request_max_len = [root_depth, &original](const Node& node) -> std::optional<MateLen> {
    return node.GetDepth() == root_depth ? std::optional{original->resolution.update.len + 2} : std::nullopt;
  };
  priority.short_alternative_guides = priority.alternative_guides;
  priority.alternative_attempts = 0;
  priority.alternative_successes = 0;
  old_descendants = 0;
  const auto within_query =
      ReadBoundedPvProofCertificate(*n, MateLen{9}, counted_guide, kAlwaysTrue, std::nullopt, nullptr, &priority);
  ASSERT_TRUE(within_query);
  EXPECT_EQ(within_query->resolution.update.len, MateLen{1});
  EXPECT_EQ(within_query->resolution.witness->GetMove(), shorter);
  EXPECT_EQ(old_descendants, 0U);
  EXPECT_EQ(priority.alternative_attempts, 1U);
  priority.alternative_attempts = 0;
  priority.alternative_successes = 0;
  priority.short_alternative_guides = [](Node&, MateLen) { return std::vector<Move>{}; };
  const auto no_short_hint =
      ReadBoundedPvProofCertificate(*n, MateLen{9}, guide, kAlwaysTrue, std::nullopt, nullptr, &priority);
  ASSERT_TRUE(no_short_hint);
  EXPECT_EQ(no_short_hint->resolution.update.len, original->resolution.update.len);
  EXPECT_EQ(no_short_hint->resolution.witness->GetMove(), longer);
  EXPECT_EQ(priority.alternative_attempts, 0U);
  priority.short_alternative_guides = [&](Node&, MateLen) { return std::vector<Move>{shorter}; };
  auto missing_selection = priority;
  missing_selection.alternative_attempts = 0;
  missing_selection.alternative_successes = 0;
  unsigned missing_short_calls = 0;
  missing_selection.short_alternative_guides = [&](Node&, MateLen) {
    ++missing_short_calls;
    return std::vector<Move>{shorter};
  };
  const auto absent_selection = ReadBoundedPvProofCertificate(
      *n, MateLen{9},
      [&](const Node& node) -> std::optional<Move> {
        return node.GetDepth() == root_depth ? std::optional<Move>{MOVE_NONE} : guide(node);
      },
      kAlwaysTrue, std::nullopt, nullptr, &missing_selection);
  ASSERT_TRUE(absent_selection);
  EXPECT_EQ(absent_selection->resolution.update.len, MateLen{1});
  EXPECT_EQ(missing_short_calls, 0U);
  EXPECT_EQ(missing_selection.alternative_attempts, 0U);  // 実際の1手詰は既知guideの終端確認で取得。
  for (std::uint64_t stop_at = 1; stop_at <= priority_checks; ++stop_at) {
    auto stopped_priority = priority;
    stopped_priority.alternative_attempts = 0;
    stopped_priority.alternative_successes = 0;
    PvProofCertificateReadStatus stopped_status;
    std::uint64_t calls = 0;
    EXPECT_FALSE(ReadBoundedPvProofCertificate(
        *n, MateLen{9}, guide, [&] { return ++calls != stop_at; }, std::nullopt, &stopped_status, &stopped_priority))
        << "stop_at=" << stop_at;
    EXPECT_TRUE(stopped_status.stop_hit) << "stop_at=" << stop_at;
    EXPECT_STREQ(stopped_status.reason, "stop");
    stopped_priority.alternative_attempts = 0;
    stopped_priority.alternative_successes = 0;
    calls = 0;
    EXPECT_FALSE(ReadBoundedPvProofCertificate(
        *n, MateLen{9}, guide, [&] { return ++calls != stop_at; }, std::nullopt, nullptr, &stopped_priority))
        << "no_status stop_at=" << stop_at;
    EXPECT_EQ(n->Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  }
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, MissingGuideRecoversPhysicalMateInOneOnlyWhenEnabled) {
  ::TestNode n{"8k/9/8P/8p/9/9/9/9/9 b G 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  PvProofCertificateReadDiagnostics diagnostics;
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{1}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics));
  diagnostics.recover_missing_short_mate = true;
  std::uint64_t checks = 0;
  const auto result = ReadBoundedPvProofCertificate(
      *n, MateLen{1}, unknown,
      [&] {
        ++checks;
        return true;
      },
      std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->resolution.update.len, MateLen{1});
  EXPECT_EQ(USI::move(result->root->Selected()), "G*1b");
  ASSERT_EQ(result->root->Children().size(), 1U);
  EXPECT_TRUE(result->root->Children().front().second->Children().empty());
  EXPECT_EQ(diagnostics.alternative_attempts, 0U);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  for (std::uint64_t stop_at = 1; stop_at <= checks; ++stop_at) {
    PvProofCertificateReadStatus status;
    std::uint64_t calls = 0;
    EXPECT_FALSE(ReadBoundedPvProofCertificate(
        *n, MateLen{1}, unknown, [&] { return ++calls != stop_at; }, std::nullopt, &status, &diagnostics));
    EXPECT_TRUE(status.stop_hit);
    EXPECT_STREQ(status.reason, "stop");
    EXPECT_EQ(n->Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  }
}

TEST_F(SearchCoreResolveMateAndWitnessTest, MissingGuideRecoversThreePlyAllAndCertificateUnderOriginalBudget) {
  ::TestNode n{"8k/8B/8p/9/9/9/9/9/9 b 2G 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.recover_missing_short_mate = true;
  std::uint64_t checks = 0;
  const auto result = ReadBoundedPvProofCertificate(
      *n, MateLen{3}, unknown,
      [&] {
        ++checks;
        return true;
      },
      std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->resolution.update.len, MateLen{3});
  EXPECT_EQ(USI::move(result->root->Selected()), "G*2a");
  ASSERT_EQ(result->root->Children().size(), 1U);
  ASSERT_EQ(result->root->Children().front().second->Children().size(), 1U);
  EXPECT_EQ(diagnostics.alternative_attempts, 0U);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  for (const auto stop_at : {std::uint64_t{1}, std::max(std::uint64_t{1}, checks / 2), checks}) {
    for (const bool supply_status : {false, true}) {
      PvProofCertificateReadStatus status;
      std::uint64_t calls = 0;
      EXPECT_FALSE(ReadBoundedPvProofCertificate(
          *n, MateLen{3}, unknown, [&] { return ++calls != stop_at; }, std::nullopt, supply_status ? &status : nullptr,
          &diagnostics));
      if (supply_status) {
        EXPECT_TRUE(status.stop_hit);
        EXPECT_STREQ(status.reason, "stop");
      }
      EXPECT_EQ(n->Pos().sfen(), before);
      EXPECT_EQ(n->GetPathKey(), path);
      EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
    }
  }
}

TEST_F(SearchCoreResolveMateAndWitnessTest, AlternativeCertificatePreservesForcedMoveLimitAndStop) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  Move nonmate = MOVE_NONE;
  Move mate = MOVE_NONE;
  for (const auto item : MoveList<LEGAL_ALL>{n->Pos()}) {
    if (!n->Pos().gives_check(item.move)) {
      continue;
    }
    const auto scope = n->DoMoveScoped(item.move);
    if (MoveList<LEGAL_ALL>{n->Pos()}.size() == 0) {
      mate = item.move;
    } else {
      nonmate = item.move;
    }
  }
  ASSERT_NE(mate, MOVE_NONE);
  ASSERT_NE(nonmate, MOVE_NONE);
  PvProofCertificateReadDiagnostics diagnostics;
  unsigned generated = 0;
  diagnostics.alternative_guides = [&](Node&, MateLen) {
    ++generated;
    return std::vector<Move>{mate};
  };
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{1}, unknown, kAlwaysTrue, nonmate, nullptr, &diagnostics));
  EXPECT_EQ(generated, 0U);
  diagnostics.alternative_limit = 0;
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{9}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics));
  EXPECT_EQ(generated, 0U);
  diagnostics.alternative_limit = 8;
  unsigned consumed = 0;
  PvProofCertificateReadStatus status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{9}, unknown, [&] { return ++consumed <= 2; }, std::nullopt, &status, &diagnostics));
  EXPECT_EQ(std::string_view{status.reason}, "stop");
  EXPECT_EQ(diagnostics.alternative_attempts, 0U);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, UnknownAlternativeDoesNotInvalidateCompletedAllAndProof) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  ASSERT_EQ(searched.Pn(), 0U);
  core_.PopExpansion();
  tt_.Store(*n, searched);
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto original = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue);
  ASSERT_TRUE(original);
  ASSERT_GT(original->resolution.update.len, MateLen{1});
  const auto root_depth = n->GetDepth();
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.guided_upper = [root_depth](const Node& node) -> std::optional<MateLen> {
    return node.GetDepth() == root_depth ? std::optional{MateLen{1}} : std::nullopt;
  };
  diagnostics.alternative_guides = [](Node&, MateLen) { return std::vector<Move>{MOVE_NONE}; };
  PvProofCertificateReadStatus status;
  const auto result =
      ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, &status, &diagnostics);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->resolution.update.len, original->resolution.update.len);
  EXPECT_EQ(result->resolution.update.hand, original->resolution.update.hand);
  EXPECT_EQ(result->resolution.update.effective_unused, original->resolution.update.effective_unused);
  EXPECT_EQ(result->root->NodeCount(), original->root->NodeCount());
  EXPECT_EQ(diagnostics.alternative_attempts, 1U);
  EXPECT_EQ(diagnostics.alternative_successes, 0U);
  EXPECT_EQ(std::string_view{status.reason}, "certified");
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, FullProofCertificateReconstructsAllResponsesAndMetadata) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  const auto scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
  const auto previous = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(previous.Pn(), 0U);
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  ASSERT_GT(previous.GetProvenData().len, MateLen{1});
  const auto& data = previous.GetProvenData();
  tt_.StoreProtected(*n, tt::SearchResult::MakeProven(data.proof_hand, MateLen{1}, data.unused, data.pv_move));
  ASSERT_EQ(tt_.Retrieve<LookupMode::kExactLen>(*n).result.GetProvenData().len, MateLen{1});
  std::uint64_t consumed = 0;
  const auto certificate = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, [&] {
    ++consumed;
    return true;
  });
  ASSERT_TRUE(certificate);
  EXPECT_GT(certificate->resolution.update.len, MateLen{1});
  MovesFromRoot pv;
  for (auto witness = certificate->resolution.witness; witness; witness = witness->Next()) {
    pv.Push(witness->GetMove());
  }
  EXPECT_EQ(certificate->resolution.update.len.Len(), pv.size());
  EXPECT_GE(certificate->reads, pv.size());
  EXPECT_EQ(consumed, certificate->reads + 1);
  PvProofCertificateReadStatus capacity_status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, &capacity_status,
                                             nullptr, certificate->reads - 1));
  EXPECT_EQ(std::string_view{capacity_status.reason}, "node_cap");
  EXPECT_EQ(std::string_view{capacity_status.capacity_reason}, "read_limit");
  EXPECT_EQ(capacity_status.failed_logical_nodes, 0U);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  const auto exact_capacity = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt,
                                                            &capacity_status, nullptr, certificate->reads);
  ASSERT_TRUE(exact_capacity);
  EXPECT_EQ(exact_capacity->resolution.update.len, certificate->resolution.update.len);
  EXPECT_EQ(exact_capacity->root->NodeCount(), certificate->root->NodeCount());
  ASSERT_GE(certificate->root->Children().size(), 2U);
  const auto first_response = certificate->root->Children().front().first;
  const auto root_depth = n->GetDepth();
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  PvProofCertificateReadDiagnostics ordered_diagnostics;
  unsigned hint_reads = 0;
  ordered_diagnostics.and_response_hint = [&](const Node& child) -> std::optional<MateLen> {
    ++hint_reads;
    EXPECT_EQ(child.GetNodeType(), NodeType::kOrNode);
    EXPECT_GT(child.GetDepth(), root_depth);
    return child.MovesFromStart().back() == first_response ? MateLen::Zero() : MateLen{64};
  };
  std::vector<Move> read_responses;
  const auto ordered = ReadBoundedPvProofCertificate(
      *n, MateLen{32},
      [&](const Node& child) {
        if (child.GetDepth() == root_depth + 1) {
          read_responses.push_back(child.MovesFromStart().back());
        }
        return guide(child);
      },
      kAlwaysTrue, std::nullopt, nullptr, &ordered_diagnostics);
  ASSERT_TRUE(ordered);
  EXPECT_GE(hint_reads, certificate->root->Children().size());
  ASSERT_EQ(read_responses.size(), certificate->root->Children().size());
  EXPECT_NE(read_responses.front(), first_response);
  EXPECT_EQ(read_responses.back(), first_response);
  EXPECT_EQ(ordered->root->Children().size(), certificate->root->Children().size());
  EXPECT_EQ(ordered->root->NodeCount(), certificate->root->NodeCount());
  EXPECT_EQ(ordered->resolution.update.len, certificate->resolution.update.len);
  EXPECT_EQ(ordered->resolution.update.hand, certificate->resolution.update.hand);
  EXPECT_EQ(ordered->resolution.update.effective_unused, certificate->resolution.update.effective_unused);
  EXPECT_EQ(ordered->resolution.witness->GetMove(), certificate->resolution.witness->GetMove());
  for (const auto& [move, child] : certificate->root->Children()) {
    const auto found = std::find_if(ordered->root->Children().begin(), ordered->root->Children().end(),
                                    [m = move](const auto& edge) { return edge.first == m; });
    ASSERT_NE(found, ordered->root->Children().end());
    EXPECT_EQ(found->second->Context(), child->Context());
    EXPECT_EQ(found->second->NodeCount(), child->NodeCount());
    EXPECT_EQ(found->second->Update().len, child->Update().len);
  }
  // hint不明は全応手を元順で認証し、未知応手を除外しない。
  ordered_diagnostics.and_response_hint = [](const Node&) -> std::optional<MateLen> { return std::nullopt; };
  const auto unknown_hints =
      ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, nullptr, &ordered_diagnostics);
  ASSERT_TRUE(unknown_hints);
  EXPECT_EQ(unknown_hints->root->Children().front().first, first_response);
  EXPECT_EQ(unknown_hints->root->Children().size(), certificate->root->Children().size());
  EXPECT_EQ(unknown_hints->root->NodeCount(), certificate->root->NodeCount());
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{32},
      [&](const Node& child) -> std::optional<Move> {
        return child.GetDepth() == root_depth + 1 && child.MovesFromStart().back() == first_response ? std::nullopt
                                                                                                     : guide(child);
      },
      kAlwaysTrue, std::nullopt, nullptr, &ordered_diagnostics));
  // metadata読取後の一度だけfalseも停止。部分順序や既完成子を成功へ戻さない。
  bool stop_once = false;
  ordered_diagnostics.and_response_hint = [&](const Node&) -> std::optional<MateLen> {
    stop_once = true;
    return MateLen{64};
  };
  PvProofCertificateReadStatus ordering_stop;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{32}, guide, [&] { return !std::exchange(stop_once, false); }, std::nullopt, &ordering_stop,
      &ordered_diagnostics));
  EXPECT_TRUE(ordering_stop.stop_hit);
  EXPECT_STREQ(ordering_stop.reason, "stop");
  // budgeted snapshot中断は空hintと区別する。外側consumeがtrueでも部分順序から継続しない。
  ordered_diagnostics.and_response_hint = [&](const Node&) -> std::optional<MateLen> {
    ordered_diagnostics.and_response_hint_stopped = true;
    return std::nullopt;
  };
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, &ordering_stop,
                                             &ordered_diagnostics));
  EXPECT_TRUE(ordering_stop.stop_hit);
  EXPECT_STREQ(ordering_stop.reason, "stop");
  // 完成H所有は保全するが、今回のsnapshot停止を遅延再利用で成功へ戻さない。
  auto stopped_reuse = ordered_diagnostics;
  stopped_reuse.and_response_hint_stopped = false;
  stopped_reuse.compare_reuse_after_guide = true;
  stopped_reuse.certified_reuse = [&](const Node& node, MateLen) {
    return node.GetDepth() == root_depth ? certificate->root : nullptr;
  };
  stopped_reuse.and_response_hint = [&](const Node&) -> std::optional<MateLen> {
    stopped_reuse.and_response_hint_stopped = true;
    return std::nullopt;
  };
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, &ordering_stop, &stopped_reuse));
  EXPECT_TRUE(ordering_stop.stop_hit);
  EXPECT_EQ(stopped_reuse.reused_logical_nodes, 0U);
  EXPECT_STREQ(ordering_stop.reason, "stop");
  stopped_reuse.and_response_hint_stopped = false;
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, nullptr, &stopped_reuse));
  EXPECT_EQ(stopped_reuse.reused_logical_nodes, 0U);
  EXPECT_TRUE(HasCompletedPvProofRootContract(*n, *certificate, MateLen{32}, std::nullopt, certificate->reads));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_TRUE(ValidatePvSuffix(*n, pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, pv));
  EXPECT_NE(certificate->resolution.update.effective_unused, EffectiveUnused(*n, previous));
  for (const auto move : pv) {
    n->DoMove(move);
  }
  EXPECT_EQ(certificate->resolution.update.effective_unused, Count(n->OrHand()));
  // raw TTの駒余りはコピーせず、実witnessの終端から再構築する。
  for (std::size_t i = 0; i < pv.size(); ++i) {
    n->UndoMove();
  }
  EXPECT_TRUE(hand_is_equal_or_superior(n->OrHand(), certificate->resolution.update.hand));
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, certificate->resolution.update.len - 1, guide, kAlwaysTrue));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  consumed = 0;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, [&] { return ++consumed <= certificate->reads; }));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, ProofFirstReusePreservesEqualCompleteGuideAndChecksFallbackBudget) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  tt_.Store(*n, searched);
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  unsigned guide_reads = 0;
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    ++guide_reads;
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto original = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue);
  ASSERT_TRUE(original);
  const auto root_depth = n->GetDepth();
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.compare_reuse_after_guide = true;
  diagnostics.certified_reuse = [&](const Node& node, MateLen) {
    return node.GetDepth() == root_depth ? original->root : nullptr;
  };
  guide_reads = 0;
  const auto equal =
      ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(equal);
  EXPECT_GT(guide_reads, 0U);
  EXPECT_NE(equal->root, original->root);
  EXPECT_EQ(equal->resolution.update.len, original->resolution.update.len);
  auto next = equal->resolution.witness;
  auto previous = original->resolution.witness;
  while (next && previous) {
    EXPECT_EQ(next->Context(), previous->Context());
    EXPECT_EQ(next->GetMove(), previous->GetMove());
    next = next->Next();
    previous = previous->Next();
  }
  EXPECT_EQ(static_cast<bool>(next), static_cast<bool>(previous));
  EXPECT_EQ(diagnostics.reused_logical_nodes, 0U);
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  const auto fallback =
      ReadBoundedPvProofCertificate(*n, MateLen{32}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(fallback);
  EXPECT_EQ(fallback->root, original->root);
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{32}, unknown, kAlwaysFalse, std::nullopt, nullptr, &diagnostics));
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{32}, unknown, kAlwaysTrue, std::nullopt, nullptr, &diagnostics, 1));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
}

TEST(ProofHistoryFootprintTest, RealVisitHistoryRejectsEqualAndSuperiorComponentwiseHands) {
  VisitHistory history;
  Hand pawn = HAND_ZERO;
  add_hand(pawn, PAWN);
  Hand silver = HAND_ZERO;
  add_hand(silver, SILVER);
  history.Visit(123, pawn, 4);
  EXPECT_TRUE(history.IsInferior(123, pawn));
  EXPECT_TRUE(history.IsInferior(123, HAND_ZERO));
  EXPECT_FALSE(history.IsInferior(123, silver));
  EXPECT_FALSE(history.IsInferior(456, pawn));
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CompletedRootContractSeparatesAdmissionRetentionAndPreference) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  tt_.Store(*n, searched);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return result.Pn() == 0 ? std::optional<Move>{result.GetProvenData().pv_move} : std::nullopt;
  };
  const auto completed = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue);
  ASSERT_TRUE(completed);
  ASSERT_TRUE(completed->root->Witness());
  const auto count = completed->root->NodeCount();
  EXPECT_TRUE(HasCompletedPvProofRootContract(*n, *completed, MateLen{32}, std::nullopt, count));
  EXPECT_FALSE(
      HasCompletedPvProofRootContract(*n, *completed, completed->resolution.update.len - 1, std::nullopt, count));
  EXPECT_FALSE(HasCompletedPvProofRootContract(*n, *completed, MateLen{32}, MOVE_NONE, count));
  EXPECT_FALSE(HasCompletedPvProofRootContract(*n, *completed, MateLen{32}, std::nullopt, count - 1));
  // 実readerの結果を破損させる。合成metadataを完成証明と認定するテストではない。
  auto corrupt = *completed;
  corrupt.resolution.update.len = corrupt.resolution.update.len + 1;
  EXPECT_FALSE(HasCompletedPvProofRootContract(*n, corrupt, MateLen{32}, std::nullopt, count));
  for (std::size_t field = 0; field < completed->root->Context().ToArray().size(); ++field) {
    auto changed = std::make_shared<PvProofCertificateNode>(*completed->root);
    MutatePvCompletedContextForTest(*changed, [&](auto& value) { FlipPvWitnessContextFieldForTest(value, field); });
    corrupt = *completed;
    corrupt.root = changed;
    EXPECT_FALSE(HasCompletedPvProofRootContract(*n, corrupt, MateLen{32}, std::nullopt, count));
  }
  CertifiedRepairState retained;
  ASSERT_TRUE(retained.Retain(*completed));
  EXPECT_FALSE(PreferRetainedPvProofByActualLength(completed->root.get(), completed->root.get()));
  EXPECT_EQ(retained.FindActualRoot(completed->root->Context(), MateLen{32}), completed->root);
  // 拒否した入口で親昇格・保持を行わないことと、元proof非失効を別確認する。
  EXPECT_FALSE(HasCompletedPvProofRootContract(*n, corrupt, MateLen{32}, std::nullopt, count));
  EXPECT_EQ(retained.proofs.size(), 1U);
  EXPECT_EQ(retained.FindActualRoot(completed->root->Context(), MateLen{32}), completed->root);
  tt_.Clear();
  EXPECT_TRUE(HasCompletedPvProofRootContract(*n, *completed, MateLen{32}, std::nullopt, count));
  EXPECT_EQ(retained.FindActualRoot(completed->root->Context(), MateLen{32}), completed->root);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CompletedHOwnershipSurvivesNextBudgetStopWithoutRevalidation) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  tt_.Store(*n, searched);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return result.Pn() == 0 ? std::optional<Move>{result.GetProvenData().pv_move} : std::nullopt;
  };
  std::uint64_t calls = 0;
  bool stopped = false;
  const auto consume = [&] {
    ++calls;
    return !stopped;
  };
  PvProofCertificateReadStatus status;
  auto proof = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, consume, std::nullopt, &status);
  ASSERT_TRUE(proof);
  ASSERT_EQ(std::string_view{status.reason}, "certified");
  ASSERT_FALSE(status.stop_hit);
  const auto completed_calls = calls;
  const auto root = proof->root;
  const auto before = n->Pos().sfen();
  stopped = true;  // 完成後のR/探索枠は尽きたが、既済Hを未完成には戻さない。
  tt_.Clear();
  CertifiedRepairState retained;
  EXPECT_TRUE(retained.CommitCompletedH(*n, proof, status, MateLen{32}, root->NodeCount()));
  EXPECT_EQ(calls, completed_calls);  // 保持のためのgraph再読や追加consumeはない。
  EXPECT_EQ(retained.FindActualRoot(root->Context(), MateLen{32}), root);
  EXPECT_EQ(retained.proofs.size(), 1U);
  proof.reset();
  EXPECT_EQ(retained.FindActualRoot(root->Context(), MateLen{32}), root);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_FALSE(consume());  // 後続の未検証仕事は予算切れのままである。
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CompletedHCommitRejectsUnknownStopCapacityAndChangedContext) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  tt_.Store(*n, searched);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return result.Pn() == 0 ? std::optional<Move>{result.GetProvenData().pv_move} : std::nullopt;
  };
  PvProofCertificateReadStatus status;
  const auto proof = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, &status);
  ASSERT_TRUE(proof);
  const auto count = proof->root->NodeCount();
  CertifiedRepairState retained;
  ASSERT_TRUE(retained.CommitCompletedH(*n, proof, status, MateLen{32}, count));
  auto unknown = status;
  unknown.reason = "unknown";
  EXPECT_FALSE(retained.CommitCompletedH(*n, proof, unknown, MateLen{32}, count));
  auto stopped = status;
  stopped.stop_hit = true;
  EXPECT_FALSE(retained.CommitCompletedH(*n, proof, stopped, MateLen{32}, count));
  EXPECT_FALSE(retained.CommitCompletedH(*n, proof, status, MateLen{32}, count - 1));
  EXPECT_FALSE(retained.CommitCompletedH(*n, proof, status, proof->resolution.update.len - 1, count));
  auto corrupted = proof;
  ++corrupted->resolution.update.effective_unused;
  EXPECT_FALSE(retained.CommitCompletedH(*n, corrupted, status, MateLen{32}, count));
  PvProofCertificateReadStatus stopped_read;
  const auto unfinished =
      ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysFalse, std::nullopt, &stopped_read);
  ASSERT_FALSE(unfinished);
  EXPECT_FALSE(retained.CommitCompletedH(*n, unfinished, stopped_read, MateLen{32}, count));
  const auto saved_root = retained.proofs.front().root;
  EXPECT_EQ(saved_root, proof->root);
  EXPECT_EQ(retained.proofs.size(), 1U);
  auto changed = std::make_shared<PvProofCertificateNode>(*proof->root);
  MutatePvCompletedContextForTest(*changed,
                                  [&](auto& value) { ++value.path_key; });  // 同盤面でも別履歴のgraphを採用しない。
  corrupted = proof;
  corrupted->root = changed;
  EXPECT_FALSE(retained.CommitCompletedH(*n, corrupted, status, MateLen{32}, count));
  EXPECT_EQ(retained.proofs.front().root, saved_root);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, GuideUpperFailureKeepsLaterReadCapAndStopAcrossAlternativeRestore) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  Move nonmate = MOVE_NONE, mate = MOVE_NONE;
  for (const auto item : MoveList<LEGAL_ALL>{n->Pos()}) {
    if (!n->Pos().gives_check(item.move)) {
      continue;
    }
    const auto scope = n->DoMoveScoped(item.move);
    if (MoveList<LEGAL_ALL>{n->Pos()}.size() == 0) {
      mate = item.move;
    } else {
      nonmate = item.move;
    }
  }
  ASSERT_NE(mate, MOVE_NONE);
  ASSERT_NE(nonmate, MOVE_NONE);
  const auto guide = [nonmate](const Node&) -> std::optional<Move> { return nonmate; };
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.alternative_guides = [mate](Node&, MateLen) { return std::vector<Move>{mate}; };
  PvProofCertificateReadStatus status;
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{1}, guide, kAlwaysTrue, std::nullopt, &status, &diagnostics, 2));
  EXPECT_STREQ(status.reason, "upper_cap");
  EXPECT_TRUE(status.stops.Has(PvStopReason::kCertificateReads));
  EXPECT_FALSE(status.stops.Has(PvStopReason::kCertificateLogical));
  EXPECT_FALSE(status.stop_hit);
  std::uint64_t calls = 0;
  diagnostics.alternative_attempts = 0;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{1}, guide, [&] { return ++calls < 3; }, std::nullopt, &status, &diagnostics));
  EXPECT_STREQ(status.reason, "upper_cap");
  EXPECT_TRUE(status.stop_hit);
  EXPECT_FALSE(status.stops.Has(PvStopReason::kCertificateReads));
}

TEST_F(SearchCoreResolveMateAndWitnessTest, PrivateSearchSeedRequiresCompletedRootHistoryAndStrictBoundary) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  tt_.Store(*n, searched);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto result = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return result.Pn() == 0 ? std::optional<Move>{result.GetProvenData().pv_move} : std::nullopt;
  };
  const auto completed = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue);
  ASSERT_TRUE(completed);
  CertifiedRepairState state;
  // TTのproven値と線形witnessだけでは再利用できない。
  PvProofCertificate linear_only;
  linear_only.resolution = completed->resolution;
  state.proofs.push_back(linear_only);
  EXPECT_EQ(state.FindSearchSeed(*n, MateLen{32}), nullptr);
  state.proofs.clear();
  ASSERT_TRUE(state.Retain(*completed));
  tt_.Clear();
  const auto boundary = completed->resolution.update.len + 1;
  ASSERT_NE(state.FindSearchSeed(*n, boundary), nullptr);
  EXPECT_EQ(state.FindSearchSeed(*n, boundary)->resolution.update.len, completed->resolution.update.len);
  EXPECT_EQ(state.FindSearchSeed(*n, completed->resolution.update.len), nullptr);
  EXPECT_EQ(state.FindSearchSeed(*n, MateLen::Zero()), nullptr);
  // board/双方hand/path/depth/typeの各相違で、同盤面の別履歴を使わない。
  for (std::size_t field = 0; field < completed->root->Context().ToArray().size(); ++field) {
    auto changed = std::make_shared<PvProofCertificateNode>(*completed->root);
    MutatePvCompletedContextForTest(*changed, [&](auto& value) { FlipPvWitnessContextFieldForTest(value, field); });
    state.proofs.front().root = changed;
    EXPECT_EQ(state.FindSearchSeed(*n, boundary), nullptr);
  }
  state.proofs.front() = *completed;
  ++state.proofs.front().resolution.update.len;
  EXPECT_EQ(state.FindSearchSeed(*n, boundary + 1), nullptr);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, FullProofCertificateReusesExactAndChildForOrParentWithoutStore) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  const auto selected = searched.GetProvenData().pv_move;
  std::optional<PvProofCertificate> child;
  {
    const auto scope = n->DoMoveScoped(selected);
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
    };
    child = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue);
    ASSERT_TRUE(child);
  }
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.certified_reuse = [&](const Node&, MateLen) { return child->root; };
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  const auto parent = ReadBoundedPvProofCertificate(*n, child->resolution.update.len + 1, unknown, kAlwaysTrue,
                                                    selected, nullptr, &diagnostics, 2 * kPvProofCertificateNodeLimit);
  ASSERT_TRUE(parent);
  EXPECT_EQ(parent->resolution.update.len, child->resolution.update.len + 1);
  ASSERT_EQ(parent->root->Children().size(), 1U);
  EXPECT_EQ(parent->root->Children().front().second, child->root);
  EXPECT_EQ(parent->root->NodeCount(), child->root->NodeCount() + 1);
  EXPECT_EQ(diagnostics.fresh_certificate_nodes, 1U);
  EXPECT_EQ(diagnostics.reused_logical_nodes, child->root->NodeCount());
  EXPECT_EQ(diagnostics.reuse_scan_nodes, child->root->NodeCount());
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  // fresh read数だけでなく、共有した子を含む親全体の論理容量を検証する。
  PvProofCertificateReadStatus capacity_status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, child->resolution.update.len + 1, unknown, kAlwaysTrue, selected,
                                             &capacity_status, &diagnostics, child->root->NodeCount()));
  EXPECT_EQ(std::string_view{capacity_status.reason}, "node_cap");
  EXPECT_EQ(std::string_view{capacity_status.capacity_reason}, "logical_nodes");
  EXPECT_EQ(capacity_status.failed_logical_nodes, child->root->NodeCount() + 1);
  const auto exact = ReadBoundedPvProofCertificate(*n, child->resolution.update.len + 1, unknown, kAlwaysTrue, selected,
                                                   &capacity_status, &diagnostics, child->root->NodeCount() + 1);
  ASSERT_TRUE(exact);
  EXPECT_EQ(std::string_view{capacity_status.capacity_reason}, "none");
  EXPECT_EQ(capacity_status.failed_logical_nodes, 0U);
  EXPECT_EQ(exact->root->NodeCount(), child->root->NodeCount() + 1);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, FullProofCertificateRejectsUnknownOffLineAndStopsWithoutStore) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  const auto scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
  const auto previous = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  const auto before = n->Pos().sfen();
  std::uint64_t calls = 0;
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    ++calls;
    if (calls == 2) {
      return std::nullopt;
    }
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue));
  EXPECT_GE(calls, 2U);
  calls = 0;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, [&] { return ++calls < 4; }));
  EXPECT_EQ(n->Pos().sfen(), before);
  const auto after = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  EXPECT_EQ(after.GetProvenData().len, previous.GetProvenData().len);
  EXPECT_EQ(after.GetProvenData().proof_hand, previous.GetProvenData().proof_hand);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CertificateRejectsNoncheckingGuideAndUncheckedAndContext) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto noncheck = USI::to_move(n->Pos(), "9i9h");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.contains(noncheck));
  ASSERT_FALSE(n->Pos().gives_check(noncheck));
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, [&](const Node&) { return noncheck; }, kAlwaysTrue));
  ::TestNode and_node{before, NodeType::kAndNode};
  ASSERT_FALSE(and_node->Pos().in_check());
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*and_node, MateLen{32}, [](const Node&) { return MOVE_NONE; }, kAlwaysTrue));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST(CertifiedRepairStateTest, RetainedProofDoesNotSuppressAnotherContextAfterUnknownParent) {
  CertifiedRepairState state;
  const PvWitnessContext first{1, 2, Hand{3}, Hand{4}, 5, NodeType::kAndNode};
  const PvWitnessContext next{7, 2, Hand{3}, Hand{4}, 5, NodeType::kAndNode};
  ASSERT_TRUE(state.RegisterAttempt(first, MateLen{11}));
  PvProofCertificate proof;
  auto root = std::make_shared<PvProofCertificateNode>();
  EXPECT_TRUE(TrySetPvContextForTest(*root, first));
  proof.root = root;
  proof.resolution.update.len = MateLen{10};
  ASSERT_TRUE(state.Retain(proof));
  EXPECT_FALSE(state.FindActualRoot(next, MateLen{20}));  // 親に使えないunknownは元証明の無効ではない。
  EXPECT_EQ(state.FindActualRoot(first, MateLen{10}), root);
  EXPECT_TRUE(state.RegisterAttempt(next, MateLen{9}));
  EXPECT_FALSE(state.RegisterAttempt(first, MateLen{11}));
  EXPECT_EQ(state.FindActualRoot(first, MateLen{10}), root);
}

TEST(CertifiedRepairStateTest, LedgerIsBoundedAndIncludesHistoryAndTarget) {
  CertifiedRepairState state;
  PvWitnessContext context{1, 2, Hand{3}, Hand{4}, 5, NodeType::kAndNode};
  ASSERT_TRUE(state.RegisterAttempt(context, MateLen{9}));
  EXPECT_FALSE(state.RegisterAttempt(context, MateLen{9}));
  ASSERT_TRUE(state.RegisterAttempt(context, MateLen{7}));
  ++context.path_key;  // 同盤面でもhistoryの異なる局面は別候補。
  ASSERT_TRUE(state.RegisterAttempt(context, MateLen{9}));
  for (std::size_t i = state.attempts.size(); i < CertifiedRepairState::kCapacity; ++i) {
    context.path_key = 100 + i;
    ASSERT_TRUE(state.RegisterAttempt(context, MateLen{9}));
  }
  ++context.board_key;
  EXPECT_FALSE(state.RegisterAttempt(context, MateLen{9}));
  EXPECT_EQ(state.attempts.size(), CertifiedRepairState::kCapacity);
}

TEST(CertifiedRepairStateTest, PromotionRetainsChildAndRejectsWorseReplacement) {
  CertifiedRepairState state;
  PvProofCertificate child;
  auto child_root = std::make_shared<PvProofCertificateNode>();
  EXPECT_TRUE(TrySetPvContextForTest(*child_root, PvWitnessContext{1, 2, Hand{3}, Hand{4}, 5, NodeType::kAndNode}));
  child.root = child_root;
  child.resolution.update.len = MateLen{10};
  ASSERT_TRUE(state.Retain(child));
  auto parent_root = std::make_shared<PvProofCertificateNode>();
  EXPECT_TRUE(TrySetPvContextForTest(*parent_root, PvWitnessContext{7, 2, Hand{3}, Hand{4}, 5, NodeType::kAndNode}));
  MutatePvProofChildrenForTest(*parent_root, [&](auto& children) { children.emplace_back(MOVE_NONE, child_root); });
  PvProofCertificate parent;
  parent.root = parent_root;
  parent.resolution.update.len = MateLen{11};
  ASSERT_TRUE(state.Retain(parent));
  EXPECT_EQ(state.FindActualRoot(child_root->Context(), MateLen{10}), child_root);
  EXPECT_EQ(state.FindActualRoot(parent_root->Context(), MateLen{11}), parent_root);
  child.resolution.update.len = MateLen{12};
  ASSERT_TRUE(state.Retain(child));
  EXPECT_FALSE(state.FindActualRoot(child_root->Context(), MateLen{9}));
  EXPECT_EQ(state.FindActualRoot(child_root->Context(), MateLen{10}), child_root);
  for (std::size_t i = state.proofs.size(); i < CertifiedRepairState::kCapacity; ++i) {
    auto extra = std::make_shared<PvProofCertificateNode>();
    EXPECT_TRUE(TrySetPvContextForTest(*extra, PvWitnessContext{100 + i, 2, Hand{3}, Hand{4}, 5, NodeType::kAndNode}));
    child.root = extra;
    ASSERT_TRUE(state.Retain(child));
  }
  auto extra = std::make_shared<PvProofCertificateNode>();
  EXPECT_TRUE(TrySetPvContextForTest(*extra, PvWitnessContext{999, 2, Hand{3}, Hand{4}, 5, NodeType::kAndNode}));
  child.root = extra;
  EXPECT_FALSE(state.Retain(child));
  EXPECT_EQ(state.FindActualRoot(child_root->Context(), MateLen{10}), child_root);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, FirstCertificateRejectionKeepsNativeHistoryAndGuide) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto depth = n->GetDepth();
  Move nonmate = MOVE_NONE;
  for (const auto item : MoveList<LEGAL_ALL>{n->Pos()}) {
    if (!n->Pos().gives_check(item.move)) {
      continue;
    }
    const auto scope = n->DoMoveScoped(item.move);
    if (MoveList<LEGAL_ALL>{n->Pos()}.size() > 0) {
      nonmate = item.move;
    }
  }
  ASSERT_NE(nonmate, MOVE_NONE);
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.guided_upper = [](const Node&) { return MateLen{1}; };
  unsigned calls = 0;
  diagnostics.on_first_reject = [&](const Node& failed, MateLen remaining, const char* reason,
                                    const std::vector<PvProofCertificateGuideStep>& steps) {
    ++calls;
    EXPECT_EQ(failed.GetDepth(), depth + 1);
    EXPECT_EQ(remaining, MateLen::Zero());
    EXPECT_STREQ(reason, "upper_cap");
    EXPECT_EQ(failed.GetNodeType(), NodeType::kAndNode);
    EXPECT_TRUE(failed.Pos().in_check());
    EXPECT_GT(MoveList<LEGAL_ALL>{failed.Pos()}.size(), 0U);
    ASSERT_EQ(steps.size(), 1U);
    EXPECT_EQ(steps.front().context[1], path);
    EXPECT_EQ(steps.front().remaining, MateLen{1});
    EXPECT_EQ(steps.front().claimed_upper, MateLen{1});
    EXPECT_EQ(steps.front().move, nonmate);
  };
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{1}, unknown, kAlwaysTrue, nonmate, nullptr, &diagnostics));
  EXPECT_EQ(calls, 1U);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

}  // namespace komori::search

namespace komori::search {
namespace {
// TTや既存PVを使わず、3手以内の物理的な強制詰みを全合法応手で検査する。
TEST(PhysicalThreePlyFixture, EnumeratesAllChecksAndDefensesWithoutTt) {
  ::TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  const auto sfen = n.Pos().sfen();
  const auto path = n->GetPathKey();
  unsigned attacks = 0, defenses = 0, winning_attacks = 0;
  for (const auto item : MoveList<LEGAL_ALL>{n.Pos()}) {
    const Move attack = item.move;
    if (!n.Pos().gives_check(attack) || n->RepetitionStartOrInferiorAfter(attack)) {
      continue;
    }
    ++attacks;
    const auto attack_scope = n->DoMoveScoped(attack);
    bool forced = true;
    std::string first_escape;
    for (const auto reply_item : MoveList<LEGAL_ALL>{n.Pos()}) {
      const Move reply = reply_item.move;
      ++defenses;
      if (n->RepetitionStartOrInferiorAfter(reply)) {
        forced = false;
        if (first_escape.empty()) {
          first_escape = USI::move(reply) + "(repetition)";
        }
        continue;
      }
      const auto reply_scope = n->DoMoveScoped(reply);
      bool mate = false;
      for (const auto next_item : MoveList<LEGAL_ALL>{n.Pos()}) {
        const Move next = next_item.move;
        if (!n.Pos().gives_check(next) || n->RepetitionStartOrInferiorAfter(next)) {
          continue;
        }
        const auto move_scope = n->DoMoveScoped(next);
        if (n.Pos().in_check() && MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
          mate = true;
        }
      }
      if (!mate) {
        forced = false;
        if (first_escape.empty()) {
          first_escape = USI::move(reply);
        }
      }
    }
    winning_attacks += forced;
  }
  EXPECT_EQ(attacks, 1U);
  EXPECT_EQ(defenses, 4U);
  EXPECT_EQ(winning_attacks, 0U);
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_TRUE(n->MovesFromStart().empty());
}

TEST_F(SearchCoreResolveMateAndWitnessTest, LocalRulePathReachesFinalPvOnNonterminalCaptureFixture) {
  ::TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  const Move attack = USI::to_move(n.Pos(), "1h5h");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(attack));
  const auto scope = n->DoMoveScoped(attack);
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  auto core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 4, true);
  core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto result = core->IterativeDeepeningSearch(*n, {});
  core->PopExpansion();
  ASSERT_EQ(result.Pn(), 0U);
  LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{
      output, monitor_, tt_, expansion, option, root_moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core->SetReporter(&reporter);
  const auto pv = core->ConstructPv(
      *n, {result.GetProvenData().len, [&](const MovesFromRoot& line) { return ValidatePvSuffix(*n, line, nullptr); }});
  ASSERT_TRUE(pv);
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(pv->size(), 2U);
  EXPECT_GT(ResolveMateStageCounter(output, "b_fixed_capture_removed").value_or(0), 0U);
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, LocalRulePathReachesAncestorFinalPvOnNonterminalCaptureFixture) {
  ::TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  const Move attack = USI::to_move(n.Pos(), "1h5h");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(attack));
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  auto core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 4, true);
  core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto result = core->IterativeDeepeningSearch(*n, {});
  core->PopExpansion();
  ASSERT_EQ(result.Pn(), 0U);
  LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{
      output, monitor_, tt_, expansion, option, root_moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core->SetReporter(&reporter);
  const auto pv = core->ConstructPv(
      *n, {result.GetProvenData().len, [&](const MovesFromRoot& line) { return ValidatePvSuffix(*n, line, nullptr); }});
  ASSERT_TRUE(pv);
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(pv->size(), 3U);
  EXPECT_EQ(pv->front(), attack);
  EXPECT_GT(ResolveMateStageCounter(output, "b_fixed_capture_removed").value_or(0), 0U);
  // B由来の通常TT値が3手でも、物理証拠は全防御を再生して上界を確認する。
  const auto bound = tt_.Retrieve<LookupMode::kExactLen>(*n, MateLen{3}).result;
  ASSERT_EQ(bound.Pn(), 0U);
  ASSERT_EQ(bound.GetProvenData().len, MateLen{3});
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    const auto entry = tt_.Retrieve<LookupMode::kExactLen>(current).result;
    if (entry.Pn() == 0 && entry.GetProvenData().pv_move != MOVE_NONE) {
      return entry.GetProvenData().pv_move;
    }
    return std::nullopt;
  };
  PvProofCertificateReadStatus physical_status;
  const auto physical =
      ReadBoundedPvProofCertificate(*n, MateLen{3}, guide, kAlwaysTrue, std::nullopt, &physical_status);
  EXPECT_FALSE(physical) << physical_status.reason;
  EXPECT_STREQ(physical_status.reason, "upper_cap");
  EXPECT_FALSE(physical_status.stop_hit);
  EXPECT_FALSE(physical_status.stops.Has(PvStopReason::kCertificateReads));
  EXPECT_FALSE(physical_status.stops.Has(PvStopReason::kCertificateLogical));
  EXPECT_GT(physical_status.reads, 0U);

  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, CompletedPvRemainsValidAndCanBeReconstructedAfterGc) {
  ::TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  n.Pos().set_nodes(&nodes_);
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  const std::vector<Move> history(n->MovesFromStart().begin(), n->MovesFromStart().end());
  auto core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 4, true);
  core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto result = core->IterativeDeepeningSearch(*n, {});
  core->PopExpansion();
  ASSERT_EQ(result.Pn(), 0U);
  const auto validate = [&](const MovesFromRoot& line) { return ValidatePvSuffix(*n, line, nullptr); };
  const auto completed = core->ConstructPv(*n, {result.GetProvenData().len, validate});
  ASSERT_TRUE(completed);
  ASSERT_TRUE(validate(*completed));
  ASSERT_TRUE(IsStrictPvTerminal(*n, *completed));
  ASSERT_FALSE(completed->empty());
  const Move selected = completed->front();
  const auto child_before = tt_.RetrieveAfter<LookupMode::kExactLen>(*n, selected).result;
  ASSERT_EQ(child_before.Pn(), 0U);
  tt_.AdvanceProtectionGeneration();
  const auto gc = tt_.CollectGarbage(0.99, n->OrColor());
  const auto child_after = tt_.RetrieveAfter<LookupMode::kExactLen>(*n, selected).result;
  ASSERT_GT(gc.removed_entries, 0U);
  ASSERT_NE(child_after.Pn(), 0U);
  EXPECT_TRUE(validate(*completed));
  DiagnosticSettings limit_settings;
  limit_settings.pv_work_limits = "pv_nodes=1";
  auto limited_core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 4, true);
  limited_core->SetPvDiagnostics(limit_settings);
  const auto limited_before = monitor_.NodeCount();
  const auto limited = limited_core->ConstructPv(*n, {result.GetProvenData().len, validate});
  const auto limited_nodes = monitor_.NodeCount() - limited_before;
  EXPECT_FALSE(limited);
  EXPECT_GE(limited_nodes, 1U);
  EXPECT_EQ(monitor_.StopReason(), 0U);
  EXPECT_TRUE(validate(*completed));
  auto fresh_core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 4, true);
  const auto reconstructed = fresh_core->ConstructPv(*n, {result.GetProvenData().len, validate});
  ASSERT_TRUE(reconstructed);
  {
    EXPECT_TRUE(validate(*reconstructed));
    EXPECT_TRUE(IsStrictPvTerminal(*n, *reconstructed));
  }
  EXPECT_TRUE(validate(*completed));
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ((std::vector<Move>{n->MovesFromStart().begin(), n->MovesFromStart().end()}), history);
}

TEST_F(SearchCoreResolveMateAndWitnessTest, RedundantInterpositionDisabledKeepsLongPhysicalDefense) {
  ::TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  const Move attack = USI::to_move(n.Pos(), "1h5h");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(attack));
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  auto core = std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, false, 4, false);
  core->PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
  const auto result = core->IterativeDeepeningSearch(*n, {});
  core->PopExpansion();
  ASSERT_EQ(result.Pn(), 0U);
  LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  CapturingOutput output;
  SearchInfoReporter reporter{
      output, monitor_, tt_, expansion, option, root_moves_, ScoreMaker{option.score_calculation, n->GetNodeType()}};
  core->SetReporter(&reporter);
  const auto pv = core->ConstructPv(
      *n, {result.GetProvenData().len, [&](const MovesFromRoot& line) { return ValidatePvSuffix(*n, line, nullptr); }});
  ASSERT_TRUE(pv);
  EXPECT_TRUE(ValidatePvSuffix(*n, *pv, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
  EXPECT_EQ(pv->size(), 5U);
  EXPECT_EQ(pv->front(), attack);
  EXPECT_EQ(ResolveMateStageCounter(output, "b_fixed_capture_removed").value_or(0), 0U);

  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}
TEST_F(SearchCoreResolveMateAndWitnessTest, DisplayRuleRejectsKnownDisproofEvenWhenProofAlsoExists) {
  ::TestNode n{"9/5+B3/1S7/p8/1k7/9/2G6/9/9 b Rrb3g3s4n4l17p 3", NodeType::kOrNode};
  EXPECT_FALSE(detail::HasKnownPvDisplayDisproof(*n, tt_));
  tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{7}, 0));
  EXPECT_FALSE(detail::HasKnownPvDisplayDisproof(*n, tt_));
  Hand more = n->OrHand();
  add_hand(more, PAWN);
  tt_.Store(*n, tt::SearchResult::MakeDisproven(more));
  EXPECT_TRUE(detail::HasKnownPvDisplayDisproof(*n, tt_));
}
}  // namespace
}  // namespace komori::search
