#include <string>
#include <vector>

#include "search/search_core_pv_finalization_fixture.hpp"

namespace komori::search {
TEST_F(SearchCorePvFinalizationTest, GuidedOrWrongNodeContextAndStopRejectEvenAKnownLongUpper) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kAndNode};
  const auto before = n->Pos().sfen();
  const auto attack = USI::to_move(n->Pos(), "G*5b");
  const auto known = [](const Node&) -> std::optional<MateLen> { return MateLen{100}; };
  PvOrGuideStatus status;
  auto hint = PeekPvOrGuide(*n, attack, known, kAlwaysTrue, &status);
  EXPECT_FALSE(hint);
  EXPECT_STREQ(status.reason, "illegal_or_context");
  EXPECT_FALSE(CanAcquirePvOrGuide(status));
  hint = PeekPvOrGuide(*n, attack, known, kAlwaysFalse, &status);
  EXPECT_FALSE(hint);
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_FALSE(CanAcquirePvOrGuide(status));
  EXPECT_EQ(n->Pos().sfen(), before);
  ExpectNoCertifiedOwners();
}

TEST(PvGuidedOrScheduleTest, CoarseAndUnknownCandidatesAreReachedAfterThePromisingOneFails) {
  std::vector<PvGuidedOrCandidate> candidates{{nullptr, 0, MOVE_NONE, MateLen{3}, false, std::nullopt},
                                              {nullptr, 1, MOVE_NONE, MateLen{5}, true, std::nullopt},
                                              {nullptr, 2, MOVE_NONE, MateLen{17}, false, std::nullopt}};
  std::vector<std::size_t> visited;
  EXPECT_FALSE(RunPvGuidedOrCandidates(candidates, kAlwaysFalse, [&](const auto& item, auto) {
    visited.push_back(item.offset);
    return false;
  }));
  EXPECT_EQ(visited, (std::vector<std::size_t>{1, 0, 2}));
}

TEST(PvGuidedOrScheduleTest, EqualHintAndOffsetPreferPromotionAsFinalTieBreak) {
  const Move promote = make_move_promote(SQ_91, SQ_93, B_ROOK);
  const Move unpromote = make_move(SQ_91, SQ_93, B_ROOK);
  const PvGuidedOrCandidate with_promotion{nullptr, 0, promote, MateLen{5}, true, std::nullopt};
  const PvGuidedOrCandidate without_promotion{nullptr, 0, unpromote, MateLen{5}, true, std::nullopt};
  EXPECT_TRUE(PreferPvGuidedOrCandidate(with_promotion, without_promotion));
  EXPECT_FALSE(PreferPvGuidedOrCandidate(without_promotion, with_promotion));
  // hint の手数が違えば、成・不成より手数を優先する。
  const PvGuidedOrCandidate shorter{nullptr, 0, unpromote, MateLen{3}, true, std::nullopt};
  EXPECT_TRUE(PreferPvGuidedOrCandidate(shorter, with_promotion));
  EXPECT_FALSE(PreferPvGuidedOrCandidate(with_promotion, shorter));
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrBridgeGuideRequiresItsExactContextAndALegalCheck) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kOrNode};
  const auto depth = n->GetDepth();
  const auto attack = USI::to_move(n->Pos(), "G*5b");
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, attack,
      [&](const Node& child) -> std::optional<MateLen> {
        return child.GetDepth() == depth + 3 ? std::optional{MateLen{2}} : std::nullopt;
      },
      kAlwaysTrue, &status);
  ASSERT_TRUE(hint);
  ASSERT_TRUE(status.bridge);
  EXPECT_FALSE(LookupPvOrBridgeGuide(*n, status.bridge));
  const auto attack_scope = n->DoMoveScoped(attack);
  const MoveList<LEGAL_ALL> replies{n->Pos()};
  ASSERT_EQ(replies.size(), 1U);
  const auto reply_scope = n->DoMoveScoped(*replies.begin());
  const auto guide = LookupPvOrBridgeGuide(*n, status.bridge);
  ASSERT_TRUE(guide);
  EXPECT_TRUE(n->Pos().legal(*guide));
  EXPECT_TRUE(n->Pos().gives_check(*guide));
  auto wrong = status.bridge;
  wrong->first.path_key ^= 1;
  EXPECT_FALSE(LookupPvOrBridgeGuide(*n, wrong));
  wrong = status.bridge;
  wrong->second = MOVE_NONE;
  EXPECT_FALSE(LookupPvOrBridgeGuide(*n, wrong));
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrNoTtMateIsOnlyAHintUntilFreshCertification) {
  TestNode mate{"3pkp3/3p1p3/5G3/9/9/9/9/9/K8 b G 1", NodeType::kOrNode};
  const auto move = USI::to_move(mate->Pos(), "G*5b");
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *mate, move, [](const Node&) -> std::optional<MateLen> { return std::nullopt; }, kAlwaysTrue, &status);
  ASSERT_TRUE(hint);
  EXPECT_EQ(*hint, MateLen{1});
  EXPECT_EQ(status.replies, 0U);
  EXPECT_TRUE(CanAcquirePvOrGuide(status));
  ExpectNoCertifiedOwners();
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrUnsupportedHistoryNeverGetsACheapEntry) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kOrNode};
  n->DoMove<komori::detail::DoMoveStrategy::kSkipRepetitionJudge>(USI::to_move(n->Pos(), "G*5b"));
  const MoveList<LEGAL_ALL> replies{n->Pos()};
  ASSERT_EQ(replies.size(), 1U);
  n->DoMove<komori::detail::DoMoveStrategy::kSkipRepetitionJudge>(*replies.begin());
  EXPECT_FALSE(n->HasReceiptSupportedHistory());
  const auto before = n->Pos().sfen();
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      *n, USI::to_move(n->Pos(), "4c5b"), [](const Node&) -> std::optional<MateLen> { return MateLen{100}; },
      kAlwaysTrue, &status);
  EXPECT_FALSE(hint);
  EXPECT_STREQ(status.reason, "history_domain");
  EXPECT_FALSE(CanAcquirePvOrGuide(status));
  EXPECT_EQ(n->Pos().sfen(), before);
  n->UndoMove<komori::detail::DoMoveStrategy::kSkipRepetitionJudge>();
  n->UndoMove<komori::detail::DoMoveStrategy::kSkipRepetitionJudge>();
}

TEST(PvGuidedOrScheduleTest, StopBeforeSortLeavesTheQueueUntouched) {
  std::vector<PvGuidedOrCandidate> candidates{{nullptr, 0, MOVE_NONE, MateLen{9}, true, std::nullopt},
                                              {nullptr, 1, MOVE_NONE, MateLen{3}, true, std::nullopt}};
  EXPECT_FALSE(RunPvGuidedOrCandidates(candidates, kAlwaysTrue, [](const auto&, auto) { return true; }));
  EXPECT_EQ(candidates[0].offset, 0U);
  EXPECT_EQ(candidates[1].offset, 1U);
}

TEST(PvGuidedOrScheduleTest, QueueLimitKeepsPromisingCandidatesAndDoesNotClaimExhaustion) {
  std::vector<PvGuidedOrCandidate> queue;
  EXPECT_TRUE(PushBoundedPvGuidedOrCandidate(queue, {nullptr, 0, MOVE_NONE, MateLen{9}, false, std::nullopt}, 2));
  EXPECT_TRUE(PushBoundedPvGuidedOrCandidate(queue, {nullptr, 1, MOVE_NONE, MateLen{7}, false, std::nullopt}, 2));
  EXPECT_TRUE(PushBoundedPvGuidedOrCandidate(queue, {nullptr, 2, MOVE_NONE, MateLen{11}, true, std::nullopt}, 2));
  EXPECT_FALSE(PushBoundedPvGuidedOrCandidate(queue, {nullptr, 3, MOVE_NONE, MateLen{99}, false, std::nullopt}, 2));
  EXPECT_EQ(queue.size(), 2U);
  std::vector<std::size_t> reached;
  EXPECT_FALSE(RunPvGuidedOrCandidates(queue, kAlwaysFalse, [&](const auto& item, auto) {
    reached.push_back(item.offset);
    return false;
  }));
  EXPECT_EQ(reached, (std::vector<std::size_t>{2, 1}));
  EXPECT_FALSE(PushBoundedPvGuidedOrCandidate(queue, {nullptr, 4, MOVE_NONE, MateLen{1}, true, std::nullopt}, 0));
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrDepthLimitRejectsUnboundedContinuationAndRestoresNode) {
  Position position;
  StateInfo state_info;
  position.set("3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", &state_info, Threads[0]);
  Node n{position, NodeType::kOrNode, 33, kMaxDepthFromRoot - 1};
  const auto before = n.Pos().sfen();
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      n, USI::to_move(n.Pos(), "G*5b"), [](const Node&) -> std::optional<MateLen> { return std::nullopt; }, kAlwaysTrue,
      &status);
  EXPECT_FALSE(hint);
  EXPECT_STREQ(status.reason, "depth");
  EXPECT_FALSE(CanAcquirePvOrGuide(status));
  EXPECT_EQ(n.GetDepth(), kMaxDepthFromRoot - 1);
  EXPECT_EQ(n.Pos().sfen(), before);
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrTerminalHintAtTheLastAllowedPlyDoesNotNeedMoreDepth) {
  Position position;
  StateInfo state_info;
  position.set("3pkp3/3p1p3/5G3/9/9/9/9/9/K8 b G 1", &state_info, Threads[0]);
  Node n{position, NodeType::kOrNode, 33, kMaxDepthFromRoot - 1};
  const auto before = n.Pos().sfen();
  PvOrGuideStatus status;
  const auto hint = PeekPvOrGuide(
      n, USI::to_move(n.Pos(), "G*5b"), [](const Node&) -> std::optional<MateLen> { return std::nullopt; }, kAlwaysTrue,
      &status);
  ASSERT_TRUE(hint);
  EXPECT_EQ(*hint, MateLen{1});
  EXPECT_TRUE(CanAcquirePvOrGuide(status));
  EXPECT_EQ(n.GetDepth(), kMaxDepthFromRoot - 1);
  EXPECT_EQ(n.Pos().sfen(), before);
}

TEST(PvGuidedOrScheduleTest, FailedAcquisitionReservationLeavesLargeLegacyAndParentCapacity) {
  constexpr std::uint64_t kProofBytes = 768ULL * 1024 * 1024;
  const auto budget = PvWorkBudget::Share::FromRemaining(6000000, 32000000, kProofBytes);
  EXPECT_EQ(budget.nodes, 750000U);
  EXPECT_EQ(budget.calls, 4000000U);
  EXPECT_EQ(budget.proof_bytes, 128ULL * 1024 * 1024);
  const auto bytes = PvWorkBudget::kBytesPerActualNode;
  const auto requested = PvWorkBudget::Default(PvLimit::kProofNodes);
  const auto legacy_nodes = kProofBytes / bytes * 2 / 5;
  const auto capacity =
      PvWorkBudget::ProofCapacity(10, budget.proof_bytes, requested, kPvProofReadDepthLimit, kProofBytes / 4);
  EXPECT_GE(capacity, legacy_nodes);
  const auto after_legacy = budget.proof_bytes + legacy_nodes * bytes;
  EXPECT_GE(PvWorkBudget::ProofCapacity(9, after_legacy, requested), legacy_nodes + 1);
  EXPECT_FALSE(budget.HasRoom(0, 0, budget.proof_bytes));
  EXPECT_EQ(budget.ProofCapacity(budget.proof_bytes, bytes), 0U);
  EXPECT_EQ(budget.ProofCapacity(budget.proof_bytes + bytes, bytes), 0U);
}

TEST(PvGuidedOrScheduleTest, PromisingEntryCanUseTheFiniteOpportunityWithoutDividingItAcrossUnknowns) {
  const auto budget = PvWorkBudget::Share::FromRemaining(800, 3200, 768000);
  const auto promising = PvWorkBudget::Share::Split(budget.nodes, budget.calls, 1);
  const auto unknown = PvWorkBudget::Share::Split(budget.nodes, budget.calls, 100);
  EXPECT_TRUE(promising.HasRoom(budget.nodes / 2, budget.calls / 2));
  EXPECT_FALSE(unknown.HasRoom(budget.nodes / 2, budget.calls / 2));
  EXPECT_TRUE(budget.HasRoom(budget.nodes - 1, budget.calls - 1, budget.proof_bytes - 1));
  EXPECT_FALSE(budget.HasRoom(budget.nodes, 0, 0));
  EXPECT_FALSE(budget.HasRoom(0, budget.calls, 0));
  EXPECT_FALSE(PvWorkBudget::Share::FromRemaining(0, 0, 0).HasRoom(0, 0, 0));
}

TEST(PvDeferredOrProposalTest, ReservesWorkForUntriedCandidatesAndHonorsBothLimits) {
  const auto budget = PvWorkBudget::Share::Split(6000000, 32000000, 13);
  EXPECT_EQ(budget.nodes, 1500000U);
  EXPECT_EQ(budget.calls, 8000000U);
  EXPECT_TRUE(budget.HasRoom(1499999, 7999999));
  EXPECT_FALSE(budget.HasRoom(1500000, 0));
  EXPECT_FALSE(budget.HasRoom(0, 8000000));
  const auto final = PvWorkBudget::Share::Split(700, 900, 1);
  EXPECT_EQ(final.nodes, 700U);
  EXPECT_EQ(final.calls, 900U);
  EXPECT_FALSE(PvWorkBudget::Share::Split(0, 0, 0).HasRoom(0, 0));
}

TEST(PvDeferredOrProposalTest, RequiresAdoptedOwnerAndTheSameRealHistory) {
  PvSelectedRepairFrontier frontier;
  auto ordinary = std::make_shared<PvWitnessNode>();
  MutatePvCompletedUpdateForTest(*ordinary, [&](auto& value) { value.len = MateLen{21}; });
  EXPECT_TRUE(TrySetPvContextForTest(*ordinary, PvWitnessContext{1, 2, Hand{3}, Hand{4}, 2, NodeType::kAndNode}));
  const MovesFromRoot history{static_cast<Move>(31), static_cast<Move>(32)};
  const Move attack = static_cast<Move>(33);
  frontier.RememberOrProposal(*ordinary, history, attack, MateLen{17});
  ASSERT_EQ(frontier.or_proposals.size(), 1U);
  EXPECT_TRUE(frontier.deferred);
  EXPECT_FALSE(frontier.MatchesOrProposal(frontier.or_proposals.front(), ordinary.get(), history));

  // 通常比較が同局面の新ownerを採用した場合だけ延期提案を利用できる。
  auto adopted = std::make_shared<PvWitnessNode>(*ordinary);
  frontier.Begin(adopted);
  EXPECT_TRUE(frontier.MatchesOrProposal(frontier.or_proposals.front(), adopted.get(), history));
  EXPECT_FALSE(frontier.MatchesOrProposal(frontier.or_proposals.front(), ordinary.get(), history));
  EXPECT_FALSE(frontier.MatchesOrProposal(frontier.or_proposals.front(), adopted.get(), MovesFromRoot{history[0]}));
  MutatePvCompletedContextForTest(*adopted, [&](auto& value) { value.and_hand = Hand{5}; });
  frontier.Begin(adopted);  // Findの索引は選択時に作る。nodeの書き換え後は選び直す。
  EXPECT_FALSE(frontier.MatchesOrProposal(frontier.or_proposals.front(), adopted.get(), history));
}

TEST(PvDeferredOrProposalTest, DeduplicatesOnlyTheSameMoveHistoryAndKeepsTheTighterHint) {
  PvSelectedRepairFrontier frontier;
  PvWitnessNode ordinary{};
  MutatePvCompletedUpdateForTest(ordinary, [&](auto& value) { value.len = MateLen{21}; });
  const MovesFromRoot history{static_cast<Move>(31)};
  frontier.RememberOrProposal(ordinary, history, static_cast<Move>(33), MateLen{19});
  frontier.RememberOrProposal(ordinary, history, static_cast<Move>(33), MateLen{17});
  frontier.RememberOrProposal(ordinary, history, static_cast<Move>(33), MateLen{19});
  ASSERT_EQ(frontier.or_proposals.size(), 1U);
  EXPECT_EQ(frontier.or_proposals.front().max_len, MateLen{17});
  frontier.RememberOrProposal(ordinary, history, static_cast<Move>(34), MateLen{17});
  EXPECT_EQ(frontier.or_proposals.size(), 2U);
  frontier.RememberOrProposal(ordinary, history, static_cast<Move>(35), MateLen{21});
  EXPECT_EQ(frontier.or_proposals.size(), 2U);
}

TEST_F(SearchCorePvFinalizationTest, ForcedOrProofUsesTheRequestedMove) {
  CheckForcedOrProofUsesTheRequestedMove();
}

TEST_F(SearchCorePvFinalizationTest, ForcedOrProofPreservesHistoryAndRejectsDifferentHands) {
  CheckForcedOrProofPreservesHistoryAndRejectsDifferentHands();
}

TEST_F(SearchCorePvFinalizationTest, ForcedOrProofRejectsAnAndRoot) {
  CheckForcedOrProofRejectsAnAndRoot();
}

TEST(CertifiedRepairState, ForcedMovesHaveSeparateCumulativeAttempts) {
  CertifiedRepairState state;
  PvWitnessContext context{1, 2, Hand{3}, Hand{4}, 5, NodeType::kAndNode};
  const Move first = make_move_drop(GOLD, SQ_42, BLACK);
  const Move second = make_move_drop(GOLD, SQ_62, BLACK);
  EXPECT_TRUE(state.RegisterAttempt(context, MateLen{3}, first));
  EXPECT_FALSE(state.RegisterAttempt(context, MateLen{3}, first));
  EXPECT_TRUE(state.RegisterAttempt(context, MateLen{3}, second));
  EXPECT_TRUE(state.RegisterAttempt(context, MateLen{3}));
  EXPECT_FALSE(state.RegisterAttempt(context, MateLen{3}));
  EXPECT_EQ(state.attempts.size(), 3U);
}

TEST_F(SearchCorePvFinalizationTest, NamedBudgetLivesThroughRuleReplay) {
  CheckNamedBudgetLivesThroughRuleReplay();
}

TEST_F(SearchCorePvFinalizationTest, ReturnedCapturedBishopRecertifiesAllDefensesWithRealHistory) {
  CheckReturnedBishopProofWithRealHistory();
}

TEST_F(SearchCorePvFinalizationTest, RefinementGoalLeavesTheWholeAndProofToTheReader) {
  CheckRefinementGoalKeepsTimeForTheActualReader(false);
}

TEST_F(SearchCorePvFinalizationTest, RefinementGoalDoesNotBypassTheValidator) {
  CheckRefinementGoalKeepsTimeForTheActualReader(true);
}

TEST_F(SearchCorePvFinalizationTest, PostAdoptionExtraShortenStopsPrivateWorkWithoutPersistingMonitorStop) {
  CheckPostAdoptionExtraShortenIsLocalToTheShortenPhase();
}

TEST_F(SearchCorePvFinalizationTest, PostAdoptionExtraShortenTakesPriorityOverANewDeferredFrontierYield) {
  CheckDeferredFrontierRequiresValidatedOwner(true, true);
}
struct PostAdoptionExtraShortenCompletionKeepsOtherStopsCase {
  const char* name;
  unsigned scenario;
};

class PostAdoptionExtraShortenCompletionKeepsOtherStopsTest
    : public SearchCorePvFinalizationTest,
      public testing::WithParamInterface<PostAdoptionExtraShortenCompletionKeepsOtherStopsCase> {};

TEST_P(PostAdoptionExtraShortenCompletionKeepsOtherStopsTest, Holds) {
  const auto& c = GetParam();
  CheckPostAdoptionExtraShortenCompletionKeepsOtherStops(c.scenario);
}

INSTANTIATE_TEST_SUITE_P(Cases,
                         PostAdoptionExtraShortenCompletionKeepsOtherStopsTest,
                         testing::ValuesIn(std::vector<PostAdoptionExtraShortenCompletionKeepsOtherStopsCase>{
                             {"PostAdoptionExtraShortenCompletionKeepsUserStop", 0},
                             {"PostAdoptionExtraShortenCompletionKeepsPrivateNodeLimit", 1},
                             {"PostAdoptionExtraShortenCompletionKeepsGlobalPvNodeLimit", 2}}),
                         [](const testing::TestParamInfo<PostAdoptionExtraShortenCompletionKeepsOtherStopsCase>& info) {
                           return std::string{info.param.name};
                         });

TEST_F(SearchCorePvFinalizationTest, ReachedPostAdoptionExtraShortenRejectsNewProbeAndKeepsPrivateTable) {
  CheckReachedPostAdoptionExtraShortenRejectsNewProbeAndKeepsPrivateTable();
}

TEST_F(SearchCorePvFinalizationTest, StartedProbeCompletesHAndRWithinItsExistingBudget) {
  CheckStartedProbeCompletesOrHonorsConsumeStop(true);
}
TEST_F(SearchCorePvFinalizationTest, StartedProbeComposesRWithoutReporter) {
  CheckStartedProbeCompletesOrHonorsConsumeStop(true, false, false);
}
TEST_F(SearchCorePvFinalizationTest, StartedProbeComposesRWithReporterAndDiagnosticOutputDisabled) {
  CheckStartedProbeCompletesOrHonorsConsumeStop(true, true, false);
}
TEST_F(SearchCorePvFinalizationTest, DiagnosticOutputDoesNotChangeProbeConsumption) {
  EXPECT_EQ(CountProbeConsumption(false), CountProbeConsumption(true));
}
TEST_F(SearchCorePvFinalizationTest, StartedProbeStillRejectsPartialCertificateAfterConsumeStop) {
  CheckStartedProbeCompletesOrHonorsConsumeStop(false);
}

TEST_F(SearchCorePvFinalizationTest, RuleProofRejectsSamePathWithDifferentRepetitionHistory) {
  CheckRuleRejectsSamePathDifferentRepetitionHistory();
}

TEST_F(SearchCorePvFinalizationTest, RuleRecomparisonPreservesCertifiedFallbackAndRejectsDifferentHistory) {
  CheckRuleRecomparisonFallback();
}

TEST_F(SearchCorePvFinalizationTest, PartialRuleProducerStopKeepsCompletedPv) {
  CheckPartialRuleProducerKeepsContext(true);
}

TEST_F(SearchCorePvFinalizationTest, HistoryFailureStopKeepsCompletedPvAndClearsTtNextSearch) {
  CheckPartialRuleProducerKeepsContext(false, true);
}

TEST_F(SearchCorePvFinalizationTest, PartialRuleProducerSuccessKeepsNormalTable) {
  CheckPartialRuleProducerKeepsContext(false);
}
TEST_F(SearchCorePvFinalizationTest, ProducerLongDefenseAndVirtualAcquisition) {
  CheckProducerLongDefenseAndVirtualAcquisition(ProducerInterruption::kNone);
}

TEST_F(SearchCorePvFinalizationTest, ProducerVirtualStopKeepsCompletedPv) {
  CheckProducerLongDefenseAndVirtualAcquisition(ProducerInterruption::kVirtualStop);
}

TEST_F(SearchCorePvFinalizationTest, ProducerMemoryLimitKeepsCompletedPv) {
  CheckProducerLongDefenseAndVirtualAcquisition(ProducerInterruption::kMemory);
}

}  // namespace komori::search
