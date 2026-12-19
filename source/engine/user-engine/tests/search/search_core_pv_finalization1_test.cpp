#include <string>
#include <vector>

#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "search/search_core_pv_finalization_fixture.hpp"

namespace komori::search {
TEST_F(SearchCorePvFinalizationTest, NativeOrdinaryRuleCanPublishWithoutCreatingHOrACompleteChain) {
  CheckNativeOrdinaryRuleWithoutHCapacity(false);
}

TEST_F(SearchCorePvFinalizationTest, NativeOrdinaryRuleHonorsExternalStopBeforePrivateSearch) {
  CheckNativeOrdinaryRuleWithoutHCapacity(true);
}

TEST_F(SearchCorePvFinalizationTest, NonNativeCaptureDependencyDoesNoPrivateWorkWithoutHCapacity) {
  CheckNativeOrdinaryRuleWithoutHCapacity(false, false);
}

TEST_F(SearchCorePvFinalizationTest, MissingGuideRecoversOnlyThreePliesEvenUnderWideOuterCap) {
  CheckMissingShortGuideRecovery(63, 4096, true);
}

TEST_F(SearchCorePvFinalizationTest, WideOuterCapDoesNotTurnThreePlyRecoveryIntoLongSearch) {
  // 既存の長手数strategy局面。外側cap63でもguide無し回復は3手までに限る。
  CheckMissingShortGuideRecovery(63, 4096, false, "8k/6+P2/8p/9/9/9/9/9/R8 b r 1");
}

TEST_F(SearchCorePvFinalizationTest, MissingGuideRecoveryKeepsOuterLengthAndReadLimits) {
  CheckMissingShortGuideRecovery(2, 4096, false);
  CheckMissingShortGuideRecovery(63, 1, false);
}

TEST_F(SearchCorePvFinalizationTest, SingleThreadReplayFrontRunsSharedGcThroughSearchRoleGate) {
  CheckSharedReplayGcRole(true);
}

TEST_F(SearchCorePvFinalizationTest, OrdinaryNonGcCoreKeepsSharedTableForItsGcWorker) {
  CheckSharedReplayGcRole(false);
}

TEST_F(SearchCorePvFinalizationTest, MainCoreRunsSharedGcOnlyDuringPvConstruction) {
  CheckSharedGcRole(SharedGcRole::kMainPvConstruction);
}

TEST_F(SearchCorePvFinalizationTest, MainCoreKeepsSharedTableForItsGcWorkerDuringOrdinarySearch) {
  CheckSharedGcRole(SharedGcRole::kMainSearch);
}

TEST_F(SearchCorePvFinalizationTest, ReplayGcAssignmentPreservesMonitorCountersAndCheckSchedule) {
  CheckReplayGcRoleKeepsMonitorSchedule();
}

TEST_F(SearchCorePvFinalizationTest, PrivateGcReclaimsAtOwnNodeCadence) {
  CheckPrivateGc(false);
}

TEST_F(SearchCorePvFinalizationTest, PrivateGcPressureStopsOnlyThePrivateCore) {
  CheckPrivateGc(true);
}

TEST_F(SearchCorePvFinalizationTest, ZeroWorkLimitPreservesUserStopReason) {
  CheckZeroWorkLimitPreservesMonitorStop(true);
}

TEST_F(SearchCorePvFinalizationTest, ZeroWorkLimitPreservesExplicitNodeStopReason) {
  CheckZeroWorkLimitPreservesMonitorStop(false);
}

TEST_F(SearchCorePvFinalizationTest, FreshOrdinaryProbeBootstrapsASealedActualOwner) {
  CheckFreshOrdinaryProbeBootstrap();
}

TEST_F(SearchCorePvFinalizationTest, OwnerFreshReservationSurvivesParentQueryFallback) {
  CheckOwnerFailureReservations(0);
}
TEST_F(SearchCorePvFinalizationTest, OwnerFreshReservationSurvivesParentLogicalCapacityFailure) {
  CheckOwnerFailureReservations(1);
}
TEST_F(SearchCorePvFinalizationTest, OwnerFreshReservationSurvivesChildRStop) {
  CheckOwnerFailureReservations(2);
}
TEST_F(SearchCorePvFinalizationTest, MultipleMissingOwnersAndPartialFailureShareFallbackReservation) {
  CheckOwnerFailureReservations(3);
}

TEST_F(SearchCorePvFinalizationTest, CompletedOwnerProbeUsesOnlyTheNewParent) {
  CheckCompletedOwnerProbeUsesOnlyTheNewParent();
}

TEST_F(SearchCorePvFinalizationTest, CompletedDefenseHintRequiresShorterExactHistoryAndBudget) {
  CheckCompletedDefenseRecompare();
}

TEST_F(SearchCorePvFinalizationTest, FailedLongestDefenseReadKeepsCompletedPvInsteadOfShortLegalBranch) {
  RunFailedLongestDefenseRead();
}

TEST_F(SearchCorePvFinalizationTest, SpareWitnessKeepsOrdinaryShortenBudget) {
  RunOrdinaryWitnessFinalization(Interruption::kNone, true);
}

TEST_F(SearchCorePvFinalizationTest, OrdinaryWitnessReservesReconstructWithoutOwnedRule) {
  RunOrdinaryWitnessFinalization(Interruption::kNone);
}

TEST_F(SearchCorePvFinalizationTest, OrdinaryWitnessReconstructWorkLimitKeepsValidatedFallback) {
  RunOrdinaryWitnessFinalization(Interruption::kReconstructWorkLimit);
}

TEST_F(SearchCorePvFinalizationTest, OrdinaryWitnessExternalStopDoesNotReconstruct) {
  RunOrdinaryWitnessFinalization(Interruption::kExternalStop);
}

TEST_F(SearchCorePvFinalizationTest, MemoryCapacityFailureKeepsLastValidPv) {
  RunFinalization(Interruption::kMemoryCap);
}

TEST_F(SearchCorePvFinalizationTest, DeferredFrontierDoesNotYieldToRejectedOwner) {
  CheckDeferredFrontierRequiresValidatedOwner(false);
}

struct CompletedDefenseBoundCase {
  const char* name;
  unsigned scenario;
};

class CompletedDefenseBoundTest : public SearchCorePvFinalizationTest,
                                  public testing::WithParamInterface<CompletedDefenseBoundCase> {};

TEST_P(CompletedDefenseBoundTest, Holds) {
  const auto& c = GetParam();
  CheckCompletedDefenseBound(c.scenario);
}

INSTANTIATE_TEST_SUITE_P(Cases,
                         CompletedDefenseBoundTest,
                         testing::ValuesIn(std::vector<CompletedDefenseBoundCase>{
                             {"CompletedDefenseUpperBoundRestoresWholeProofUpdate", 0},
                             {"CompletedDefenseUpperBoundDoesNotRaiseSmallerLookup", 1},
                             {"CompletedDefenseUpperBoundRejectsSameBoardOtherHistory", 2},
                             {"CompletedDefenseUpperBoundHonorsStop", 3},
                             {"CompletedDefenseUpperBoundMustBeShorterThanChosenDefense", 4},
                             {"CompletedDefenseUpperBoundHonorsStopAfterRootContract", 5}}),
                         [](const testing::TestParamInfo<CompletedDefenseBoundCase>& info) {
                           return std::string{info.param.name};
                         });

struct RejectedLogicalCapacityCase {
  const char* name;
  unsigned scenario;
};

class RejectedLogicalCapacityTest : public SearchCorePvFinalizationTest,
                                    public testing::WithParamInterface<RejectedLogicalCapacityCase> {};

TEST_P(RejectedLogicalCapacityTest, Holds) {
  const auto& c = GetParam();
  CheckRejectedLogicalCapacity(c.scenario);
}

INSTANTIATE_TEST_SUITE_P(Cases,
                         RejectedLogicalCapacityTest,
                         testing::ValuesIn(std::vector<RejectedLogicalCapacityCase>{
                             {"ActualAndProofCannotFitTwoLogicalNodes", 0},
                             {"ActualAndProofCapacityIncludesEveryLegalResponse", 1},
                             {"ActualOrProofCannotFitOneLogicalNode", 2},
                             {"LogicalProofMinimumAlsoHonorsTheSharedReadCapacity", 3},
                             {"LogicalProofMinimumDoesNotOverrideAnEarlierStop", 4}}),
                         [](const testing::TestParamInfo<RejectedLogicalCapacityCase>& info) {
                           return std::string{info.param.name};
                         });

TEST(PvInlineRecovery, ShortenedDefenseRetryRejectsHiddenErrors) {
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  status.reason = "unknown_guide";
  EXPECT_TRUE(CanRetryShortenedDefense(status, diagnostics));
  status.reason = "upper_cap";
  EXPECT_TRUE(CanRetryShortenedDefense(status, diagnostics));
  status.reason = "unknown_guide";
  diagnostics.nonrecoverable_rejection = true;
  EXPECT_FALSE(CanRetryShortenedDefense(status, diagnostics));
  diagnostics.nonrecoverable_rejection = false;
  status.stop_hit = true;
  EXPECT_FALSE(CanRetryShortenedDefense(status, diagnostics));
  status.stop_hit = false;
  status.stops.Set(PvStopReason::kCertificateReads);
  EXPECT_FALSE(CanRetryShortenedDefense(status, diagnostics));
  status.stops.Set(PvStopReason::kCertificateReads, false);
  status.stops.Set(PvStopReason::kCertificateLogical);
  EXPECT_FALSE(CanRetryShortenedDefense(status, diagnostics));
  status.stops.Set(PvStopReason::kCertificateLogical, false);
  status.capacity_reason = "fresh_nodes";
  EXPECT_FALSE(CanRetryShortenedDefense(status, diagnostics));
  status.capacity_reason = "none";
  status.reason = "illegal_or_history";
  EXPECT_FALSE(CanRetryShortenedDefense(status, diagnostics));
}

TEST(PvInlineRecovery, EarlierUnknownDoesNotHideIllegalGuide) {
  TestNode n{"4k4/9/3RPR3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
  const Move quiet = USI::to_move(n.Pos(), "5i4i");
  ASSERT_NE(quiet, MOVE_NONE);
  ASSERT_FALSE(n.Pos().gives_check(quiet));
  PvProofCertificateReadStatus status;
  status.reason = "unknown_guide";
  PvProofCertificateReadDiagnostics diagnostics;
  const auto proof = ReadBoundedPvProofCertificate(
      *n, MateLen{1}, [&](const Node&) -> std::optional<Move> { return quiet; }, kAlwaysTrue, std::nullopt, &status,
      &diagnostics, 128);
  EXPECT_FALSE(proof);
  EXPECT_TRUE(diagnostics.nonrecoverable_rejection);
}

TEST(PvInlineRecovery, StopPreventsRecovery) {
  TestNode n{"4k4/9/3RPR3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
  PvProofCertificateReadStatus status;
  PvProofCertificateReadDiagnostics diagnostics;
  const auto proof = ReadBoundedPvProofCertificate(
      *n, MateLen{1}, [](const Node&) -> std::optional<Move> { return std::nullopt; }, kAlwaysFalse, std::nullopt,
      &status, &diagnostics, 128);
  EXPECT_FALSE(proof);
  EXPECT_TRUE(status.stop_hit);
}

TEST_F(SearchCorePvFinalizationTest, PhysicalMateInOneStillFitsTwoActualProofNodes) {
  CheckMinimalActualCapacity(false);
}

TEST_F(SearchCorePvFinalizationTest, PhysicalTerminalStillFitsOneActualProofNode) {
  CheckMinimalActualCapacity(true);
}

TEST_F(SearchCorePvFinalizationTest, DeferredFrontierYieldsToValidatedOwner) {
  CheckDeferredFrontierRequiresValidatedOwner(true);
}

TEST_F(SearchCorePvFinalizationTest, RetainedTwelveSeedRequiresExactHistoryAtFourteenLimit) {
  CheckRetainedTwelveContext();
}

TEST_F(SearchCorePvFinalizationTest, SharedCompletedPvDeadlineKeepsEarliestConcurrentValue) {
  CheckSharedCompletedPvNodeEndUsesEarliest();
}

TEST_F(SearchCorePvFinalizationTest, OrdinaryStopStateExcludesPvScopeAndLocalState) {
  CheckOrdinaryStopStateExcludesPvState();
}

TEST_F(SearchCorePvFinalizationTest, OrdinaryStopPathFollowsOnlySharedMonitor) {
  CheckOrdinaryStopFollowsOnlySharedMonitor();
}

TEST_F(SearchCorePvFinalizationTest, CompletedPvDeadlineStopsOnlyOptionalShorten) {
  CheckCompletedPvNodeLimitIsConfinedToShorten();
}

TEST_F(SearchCorePvFinalizationTest, ImprovementBeforeWorkReserveFinishesValidatedDisplay) {
  RunFinalization(Interruption::kNone);
}

TEST_F(SearchCorePvFinalizationTest, ExternalStopKeepsLastValidatedDisplay) {
  RunFinalization(Interruption::kExternalStop);
}

TEST_F(SearchCorePvFinalizationTest, WorkLimitDuringReconstructKeepsLastValidatedDisplay) {
  RunFinalization(Interruption::kReconstructWorkLimit);
}

TEST_F(SearchCorePvFinalizationTest, ContinuationWorkLimitKeepsValidatedFallbackWithoutGlobalStop) {
  CheckContinuationKeepsCompletedFallback(0);
}

TEST_F(SearchCorePvFinalizationTest, ContinuationWorkLimitIgnoresPriorSearchTimeWithoutGlobalStop) {
  CheckContinuationKeepsCompletedFallback(20000);
}

TEST_F(SearchCorePvFinalizationTest, ScheduledChildRepairSwitchesToTheOtherLongerDefense) {
  CheckScheduledChildRepairReconstructsAllDefenses(false);
}

TEST_F(SearchCorePvFinalizationTest, ScheduledChildRepairCannotCompleteAParentWithAnUncertifiedDefense) {
  CheckScheduledChildRepairReconstructsAllDefenses(true);
}

TEST(PvGuidedOrScheduleTest, ExhaustsEveryCandidateOnceInCheapHintOrder) {
  std::vector<PvGuidedOrCandidate> candidates{{nullptr, 0, MOVE_NONE, MateLen{91}, true, std::nullopt},
                                              {nullptr, 1, MOVE_NONE, MateLen{3}, true, std::nullopt},
                                              {nullptr, 2, MOVE_NONE, MateLen{17}, true, std::nullopt},
                                              {nullptr, 3, MOVE_NONE, MateLen{3}, true, std::nullopt}};
  std::vector<std::size_t> visited, pending;
  EXPECT_FALSE(RunPvGuidedOrCandidates(candidates, kAlwaysFalse, [&](const auto& item, auto remaining) {
    visited.push_back(item.offset);
    pending.push_back(remaining);
    return false;
  }));
  EXPECT_EQ(visited, (std::vector<std::size_t>{1, 3, 2, 0}));
  EXPECT_EQ(pending, (std::vector<std::size_t>{4, 3, 2, 1}));
}

TEST(PvGuidedOrScheduleTest, BoundedFailedCandidateDoesNotHideTheNextCandidate) {
  std::vector<PvGuidedOrCandidate> candidates{{nullptr, 0, MOVE_NONE, MateLen{3}, true, std::nullopt},
                                              {nullptr, 1, MOVE_NONE, MateLen{5}, true, std::nullopt},
                                              {nullptr, 2, MOVE_NONE, MateLen{7}, true, std::nullopt}};
  std::size_t visited = 0;
  std::uint64_t nodes = 120, calls = 300;
  EXPECT_TRUE(RunPvGuidedOrCandidates(candidates, kAlwaysFalse, [&](const auto& item, auto remaining) {
    ++visited;
    const auto slice = PvWorkBudget::Share::Split(nodes, calls, remaining);
    nodes -= slice.nodes;
    calls -= slice.calls;
    return item.offset == 2;
  }));
  EXPECT_EQ(visited, 3U);
}

TEST(PvGuidedOrScheduleTest, StopsBeforeAnAttemptAndImmediatelyAfterExternalStop) {
  std::vector<PvGuidedOrCandidate> candidates{{nullptr, 0, MOVE_NONE, MateLen{3}, true, std::nullopt},
                                              {nullptr, 1, MOVE_NONE, MateLen{5}, true, std::nullopt}};
  std::size_t visited = 0;
  bool stop = true;
  const auto attempt = [&](const auto&, auto) {
    ++visited;
    stop = true;
    return false;
  };
  EXPECT_FALSE(RunPvGuidedOrCandidates(candidates, [&] { return stop; }, attempt));
  EXPECT_EQ(visited, 0U);
  stop = false;
  EXPECT_FALSE(RunPvGuidedOrCandidates(candidates, [&] { return stop; }, attempt));
  EXPECT_EQ(visited, 1U);
}

TEST_F(SearchCorePvFinalizationTest, GuidedOrPeekRestoresHistoryAndRequiresAKnownSuffix) {
  TestNode n{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/K8 b G 1", NodeType::kOrNode};
  const auto before = n->Pos().sfen();
  const auto modes = n->RepetitionModesFromStart();
  const auto attack = USI::to_move(n->Pos(), "G*5b");
  const auto unknown = [](const Node&) -> std::optional<MateLen> { return std::nullopt; };
  EXPECT_FALSE(PeekPvOrGuide(*n, attack, unknown, kAlwaysTrue));
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(n->RepetitionModesFromStart(), modes);
  const auto direct =
      PeekPvOrGuide(*n, attack, [](const Node&) -> std::optional<MateLen> { return MateLen{4}; }, kAlwaysTrue);
  ASSERT_TRUE(direct);
  EXPECT_EQ(*direct, MateLen{5});
  EXPECT_EQ(n->Pos().sfen(), before);
}

}  // namespace komori::search
