#include <atomic>
#include <limits>
#include <memory>

#include <gtest/gtest.h>

#include "komori/search/engine/pv_fixture.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/repair/one_level_proof.hpp"
#include "komori/search/pv/types/canonical_pool.hpp"
#include "search/pv_completed_state_test_helper.hpp"
#include "test_lib.hpp"

namespace komori::search {
TEST(PvOneLevelBudgetTest, ReservationSeparatesActualReadsFromCheckpointsAndKeepsStop) {
  std::uint64_t now{}, nodes{};
  bool keep = true;
  PvOneLevelBudget budget{[&] { return keep; }, [&] { return now; }, [&] { return nodes; }, 250, 50000, 16};
  for (unsigned i = 0; i < 100; ++i) {
    ASSERT_TRUE(budget.Checkpoint());
  }
  EXPECT_EQ(budget.Reads(), 0U);
  ASSERT_TRUE(budget.Read());
  ASSERT_TRUE(budget.Reserve(8, 2000, 50));
  budget.SetPhase(PvOneLevelBudget::Phase::kAcquire);
  for (unsigned i = 0; i < 7; ++i) {
    ASSERT_TRUE(budget.Read());
  }
  EXPECT_FALSE(budget.Read());
  EXPECT_EQ(budget.Reads(), 8U);
  budget.SetPhase(PvOneLevelBudget::Phase::kFinalize);
  ASSERT_TRUE(budget.Read());
  keep = false;
  EXPECT_FALSE(budget.Checkpoint());
  keep = true;
  budget.SetPhase(PvOneLevelBudget::Phase::kFinalize);
  EXPECT_FALSE(budget.Read());
  EXPECT_TRUE(budget.Stopped());
}

TEST(PvOneLevelBudgetTest, TimeNodesAndInsufficientReserveDenyWithoutFreshAllowance) {
  for (unsigned failure : {0U, 1U}) {
    std::uint64_t now{}, nodes{};
    PvOneLevelBudget budget{kAlwaysTrue, [&] { return now; }, [&] { return nodes; }, 250, 50000, 16};
    EXPECT_FALSE(budget.Reserve(16, 1, 1));
    EXPECT_FALSE(budget.Reserve(1, 50000, 1));
    EXPECT_FALSE(budget.Reserve(1, 1, 250));
    ASSERT_TRUE(budget.Reserve(8, 2000, 50));
    budget.SetPhase(PvOneLevelBudget::Phase::kAcquire);
    if (failure) {
      nodes = 48000;
    } else {
      now = 200;
    }
    EXPECT_FALSE(budget.Checkpoint());
    budget.SetPhase(PvOneLevelBudget::Phase::kFinalize);
    EXPECT_TRUE(budget.Checkpoint());  // 予約は外側総枠の残りだけ。
    now = 250;
    EXPECT_FALSE(budget.Checkpoint());
    now = 0;
    budget.SetPhase(PvOneLevelBudget::Phase::kFinalize);
    EXPECT_FALSE(budget.Checkpoint());
  }
}

class PvOneLevelProofTest : public testing::Test {
 protected:
  PvOneLevelProofTest()
      : monitor_{Span<std::atomic_uint64_t*>{counters_},    &stop_, 1, 1000, std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(), 1} {
    tt_.Resize(16);
    core_ = std::make_unique<SearchCore>(monitor_, tt_, moves_, 0, false, false, 1, false);
  }
  void SetUp() override {
    n_.Pos().set_nodes(&nodes_);
    owner_ = std::make_shared<PvMemoryBudget>();
    scope_ = std::make_unique<PvMemoryBudgetScope>(owner_, PvMemoryBudget::kOuterAuxiliary);
    ASSERT_TRUE(scope_->Ready());
    CertifiedRepairProbe probe;
    actual_ = core_->Certified().ReadFinitePvVirtualProof(*n_, MateLen{15}, kAlwaysTrue, 250, 50000, 16384, probe);
    ASSERT_TRUE(actual_) << probe.certificate_reason;
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    baseline_ = ReadComposedPvRuleProof(
        *n_, actual_->root, kAlwaysTrue, coverage, status, 16384, {},
        [&](Node& current, const PvInterpositionBatchEvidence& batch, const PvRuleSupportPlan&) {
          if (current.GetDepth() == n_root_depth_) {
            batch_ = batch;
          }
          return false;
        },
        MateLen::Zero());
    ASSERT_TRUE(baseline_) << status.reason;
    ASSERT_TRUE(batch_.actual_root);
    ASSERT_TRUE(VerifyPvRuleProof(*n_, baseline_, kAlwaysTrue, &status, 16384));
  }
  std::shared_ptr<PvOneLevelRequest> Request() {
    for (std::size_t i = 0; i < batch_.candidates.size(); ++i) {
      auto request = SealPvOneLevelRequest(*n_, batch_, i, 0, kAlwaysTrue);
      if (request) {
        return request;
      }
    }
    return nullptr;
  }
  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters counters_{&nodes_};
  std::atomic_bool stop_{};
  tt::TranspositionTable tt_;
  RootMoves moves_;
  SearchMonitor monitor_;
  std::unique_ptr<SearchCore> core_;
  TestNode n_{"9/9/9/R7k/6NN1/5GN1p/6G2/6N2/4K4 w g 1", NodeType::kAndNode};
  const Depth n_root_depth_{4};
  std::shared_ptr<PvMemoryBudget> owner_;
  std::unique_ptr<PvMemoryBudgetScope> scope_;
  std::optional<PvProofCertificate> actual_;
  std::shared_ptr<const PvRuleProofNode> baseline_;
  PvInterpositionBatchEvidence batch_;
};

TEST_F(PvOneLevelProofTest, SealNativeFromOwnedActualEdgeRestoresHistoryAndRejectsMismatch) {
  const auto before = detail::InterpositionProofContext(*n_);
  const auto sfen = n_.Pos().sfen();
  const auto request = Request();
  ASSERT_TRUE(request);
  EXPECT_EQ(request->parent, before);
  EXPECT_EQ(request->native_proof->Context(), request->native);
  EXPECT_NE(request->native[2], request->adjusted[2]);
  EXPECT_NE(request->native[3], request->adjusted[3]);
  EXPECT_EQ(request->history.size(), 2U);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), before);
  EXPECT_EQ(n_.Pos().sfen(), sfen);
  auto corrupt = batch_;
  corrupt.context.and_hand = Hand{static_cast<std::uint32_t>(corrupt.context.and_hand) ^ 1U};
  EXPECT_FALSE(SealPvOneLevelRequest(*n_, corrupt, 0, 0, kAlwaysTrue));
  corrupt = batch_;
  for (auto& row : corrupt.candidates) {
    row.actual_child.reset();
  }
  EXPECT_FALSE(SealPvOneLevelRequest(*n_, corrupt, 0, 0, kAlwaysTrue));
}

TEST_F(PvOneLevelProofTest, ExactLookupRejectsDifferentOwnerHandsHistoryAndRestoresCorrection) {
  auto request = Request();
  ASSERT_TRUE(request);
  const auto drop_scope = n_->DoMoveScoped(request->drop);
  const auto capture_scope = n_->DoMoveScoped(request->capture);
  n_.Pos().steal_hand(move_dropped_piece(request->drop));
  CertifiedRepairProbe probe;
  const auto adjusted = core_->Certified().ReadFinitePvVirtualProof(*n_, MateLen{15}, kAlwaysTrue, 250, 50000, 16384,
                                                                    probe, nullptr, nullptr, std::nullopt, false, true);
  n_.Pos().give_hand(move_dropped_piece(request->drop));
  ASSERT_TRUE(adjusted) << probe.certificate_reason;
  request->cap = MateLen{15};
  PvVirtualCaptureEvidence evidence{request->capture, request->native_proof, adjusted->root,
                                    adjusted->root->Update().len};
  const auto native_sfen = n_.Pos().sfen();
  const auto lookup = [&] {
    return LookupPvOneLevelEvidence(*n_, request->drop, request->capture, request->native_proof, MateLen{15}, *request,
                                    evidence);
  };
  ASSERT_TRUE(lookup());
  EXPECT_EQ(n_.Pos().sfen(), native_sfen);
  evidence.native_proof = actual_->root;  // 完成祖先をnativeとして照合しない。
  EXPECT_FALSE(lookup());
  evidence.native_proof = request->native_proof;
  request->history.clear();
  EXPECT_FALSE(lookup());
  const auto history = n_->MovesFromStart();
  request->history.assign(history.begin(), history.end());
  request->native.and_hand = Hand{static_cast<std::uint32_t>(request->native.and_hand) ^ 1U};
  EXPECT_FALSE(lookup());
  EXPECT_EQ(n_.Pos().sfen(), native_sfen);
}

TEST_F(PvOneLevelProofTest, AdmissionPreservesBetterPreviousLengthSpareAndActualOwner) {
  auto baseline = std::make_shared<PvRuleProofNode>(*baseline_);
  auto candidate = std::make_shared<PvRuleProofNode>(*baseline_);
  auto previous = std::make_shared<PvRuleProofNode>(*baseline_);
  auto& projection = *candidate->projection;
  baseline->rule_upper = MateLen{16};
  candidate->rule_upper = MateLen{14};
  projection.update.len = candidate->rule_upper;
  projection.update.effective_unused = 0;
  previous->rule_upper = MateLen{12};
  EXPECT_FALSE(CanImproveOneLevelPvRule(actual_->root, baseline, candidate, previous));
  previous->rule_upper = MateLen{15};
  auto& old_projection = *previous->projection;
  old_projection.update.effective_unused = 0;
  EXPECT_TRUE(CanImproveOneLevelPvRule(actual_->root, baseline, candidate, previous));
  // 手数優先のため、短ければ駒余りが増えても採る。同手数では駒余りの少ない方だけを採る。
  projection.update.effective_unused = 1;
  EXPECT_TRUE(CanImproveOneLevelPvRule(actual_->root, baseline, candidate, previous));
  candidate->rule_upper = MateLen{15};
  projection.update.len = candidate->rule_upper;
  EXPECT_FALSE(CanImproveOneLevelPvRule(actual_->root, baseline, candidate, previous));
  projection.update.effective_unused = 0;
  old_projection.update.effective_unused = 1;
  EXPECT_TRUE(CanImproveOneLevelPvRule(actual_->root, baseline, candidate, previous));
  candidate->rule_upper = MateLen{14};
  projection.update.len = candidate->rule_upper;
  old_projection.update.effective_unused = 0;
  previous->actual_root.reset();
  EXPECT_FALSE(CanImproveOneLevelPvRule(actual_->root, baseline, candidate, previous));
}

TEST_F(PvOneLevelProofTest, CyclicOwnedActualIsRejectedBeforeAnyAcquisition) {
  auto cyclic = std::make_shared<PvProofCertificateNode>(*actual_->root);
  ASSERT_FALSE(cyclic->Children().empty());
  MutatePvProofChildrenForTest(*cyclic, [&](auto& children) { children.front().second = cyclic; });
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  EXPECT_FALSE(ReadComposedPvRuleProof(*n_, cyclic, kAlwaysTrue, coverage, status, 512));
  const auto first = status.reason;
  EXPECT_NE(std::string{first}, "verified");
  MutatePvProofChildrenForTest(*cyclic,
                               [&](auto& children) { children.clear(); });  // テスト自身のshared_ptr循環を解放する。
  EXPECT_TRUE(VerifyPvRuleProof(*n_, baseline_, kAlwaysTrue));
}

TEST_F(PvOneLevelProofTest, CommonReadCapRejectsPartialReplayAndKeepsOwnedRoot) {
  const auto root = actual_->root;
  const auto context = detail::InterpositionProofContext(*n_);
  unsigned tokens{};
  const std::function<bool()> read = [&] { return ++tokens <= 1; };
  {
    const PvWorkBudget::ReadScope scope{read};
    PvInterpositionVerificationStatus status;
    EXPECT_FALSE(VerifyPvRuleProof(*n_, baseline_, kAlwaysTrue, &status, 16384));
    EXPECT_LE(status.reads, 1U);
  }
  EXPECT_EQ(actual_->root, root);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
  EXPECT_TRUE(VerifyPvRuleProof(*n_, baseline_, kAlwaysTrue));
}

TEST_F(PvOneLevelProofTest, ReservedFailureAndForcedGlobalStopPreserveOldHAndR) {
  for (unsigned failure : {0U, 2U, 1U}) {
    SCOPED_TRACE(failure);
    const auto root = actual_->root;
    const auto context = detail::InterpositionProofContext(*n_);
    if (failure == 1) {
      stop_.store(true);
    }
    std::uint64_t fill{};
    if (failure == 2) {
      fill = owner_->Remaining();
      ASSERT_TRUE(owner_->Reserve(fill));
    }
    PvWorkBudget::Scope work{nodes_.load()};  // 手順構築と同じく決定的work枠の中で読む。
    PvOneLevelStatus status;
    const auto rule = core_->Certified().ReadOneLevelPvRule(*n_, root, baseline_, baseline_->rule_upper - 1,
                                                            kAlwaysTrue, 250, 50000, failure == 0 ? 1 : 16384, status);
    EXPECT_EQ(rule, baseline_);
    EXPECT_EQ(actual_->root, root);
    EXPECT_FALSE(status.improved);
    EXPECT_EQ(status.solver_calls, 0U);
    EXPECT_TRUE(status.context_restored);
    EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
    if (fill) {
      EXPECT_TRUE(owner_->Hit());
      EXPECT_STREQ(status.reason, "memory_cap");
      owner_->Release(fill);
    }
    stop_.store(false);
  }
}

TEST_F(PvOneLevelProofTest, FixedHighSupportDoesNotStartUnhelpfulAcquisition) {
  const auto root = actual_->root;
  const auto context = detail::InterpositionProofContext(*n_);
  std::uint64_t calls{};
  std::uint64_t elapsed{}, nodes{};
  PvOneLevelBudget budget{kAlwaysTrue, [&] { return elapsed; }, [&] { return nodes; }, 250, 50000, 16384};
  PvOneLevelStatus status;
  const PvOneLevelAcquirer unknown = [&](Node& adjusted, const PvOneLevelRequest& request, PvOneLevelBudget&,
                                         PvOneLevelStatus&) -> std::optional<PvVirtualCaptureEvidence> {
    ++calls;
    EXPECT_EQ(detail::InterpositionProofContext(adjusted), request.adjusted);
    EXPECT_NE(request.native_proof, actual_->root);
    return std::nullopt;
  };
  const auto max_len = baseline_->rule_upper - 1;
  EXPECT_EQ(ReadOneLevelOwnedPvRule(*n_, root, baseline_, max_len, budget, status, unknown, sizeof(SearchCore)),
            baseline_);
  EXPECT_EQ(calls, 0U);  // 固定支持自体がmax_len超過。無益なV取得を開始しない。
  EXPECT_EQ(status.requests, 0U);
  EXPECT_STREQ(status.reason, "no_eligible_completed_native");
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
  EXPECT_EQ(actual_->root, root);
}

TEST_F(PvOneLevelProofTest, IndependentLeafUsesPrivateTableAndSharedPhysicalTokens) {
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  std::uint64_t reads{};
  const std::function<bool()> token = [&] { return ++reads <= 1; };
  CertifiedRepairProbe status;
  {
    const PvWorkBudget::ReadScope scope{token};
    const auto proof =
        core_->Certified().ReadFinitePvVirtualProof(*n_, MateLen{15}, kAlwaysTrue, 250, 50000, 16384, status, &tt_,
                                                    nullptr, actual_->root->Update().len, false, true);
    EXPECT_FALSE(proof);
  }
  EXPECT_EQ(status.search_seed_hits, 0U);
  EXPECT_FALSE(status.rule_certificate);
  EXPECT_TRUE(status.context_restored);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_LE(status.certificate_reads, 1U);
  EXPECT_GT(reads, 0U);
}
// 既存固定B証明テストと同じ合法全AND fixture。参照値をsolverへ渡さない。
std::optional<PvProofCertificate> ReadOneLevelFixedFixture(Node& n,
                                                           MateLen cap,
                                                           const std::function<bool()>& checkpoint) {
  const auto root_depth = n.GetDepth();
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    if (current.GetDepth() == root_depth + 1) {
      const auto from = current.Pos().piece_on(SQ_94) == B_ROOK ? SQ_94 : SQ_34;
      const auto capture = make_move(from, SQ_24, B_ROOK);
      if (MoveList<LEGAL_ALL>{current.Pos()}.contains(capture) && current.Pos().gives_check(capture) &&
          current.Pos().capture(capture)) {
        return capture;
      }
    }
    for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
      if (!checkpoint()) {
        return std::nullopt;
      }
      if (!current.Pos().gives_check(move)) {
        continue;
      }
      const auto scope = n.DoMoveScoped(move);
      if (MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
        return move;
      }
    }
    for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
      if (!is_drop(move) && current.Pos().capture(move) && current.Pos().gives_check(move)) {
        return move;
      }
    }
    return std::nullopt;
  };
  return ReadBoundedPvProofCertificate(n, cap, guide, checkpoint);
}

TEST_F(PvOneLevelProofTest, EligibleRequestUnknownAttemptsOnceAndCannotRetry) {
  TestNode fixed{"9/9/9/R7k/6NN1/4GNN2/6GG1/6N2/4K4 w Gg 1", NodeType::kAndNode};
  const auto actual = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
  ASSERT_TRUE(actual);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto previous = ReadComposedPvRuleProof(*fixed, actual->root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(previous);
  std::uint64_t calls{};
  PvOneLevelStatus status;
  PvOneLevelBudget budget{kAlwaysTrue, [] { return 0U; }, [] { return 0U; }, 250, 50000, 16384};
  const PvOneLevelAcquirer unknown = [&](Node& adjusted, const PvOneLevelRequest& request, PvOneLevelBudget&,
                                         PvOneLevelStatus&) -> std::optional<PvVirtualCaptureEvidence> {
    ++calls;
    EXPECT_EQ(detail::InterpositionProofContext(adjusted), request.adjusted);
    EXPECT_NE(request.native_proof, actual->root);
    return std::nullopt;
  };
  EXPECT_EQ(
      ReadOneLevelOwnedPvRule(*fixed, actual->root, previous, MateLen{2}, budget, status, unknown, sizeof(SearchCore)),
      previous);
  ASSERT_EQ(calls, 1U) << status.reason;
  ASSERT_TRUE(status.attempted);
  ASSERT_EQ(status.requests, 1U);
  EXPECT_TRUE(status.context_restored);
  EXPECT_EQ(
      ReadOneLevelOwnedPvRule(*fixed, actual->root, previous, MateLen{2}, budget, status, unknown, sizeof(SearchCore)),
      previous);
  EXPECT_EQ(calls, 1U);
}

TEST_F(PvOneLevelProofTest, EligibleRequestReservesFinalizationBeforeWorkAndKeepsOldCertificate) {
  TestNode fixed{"9/9/9/R7k/6NN1/4GNN2/6GG1/6N2/4K4 w Gg 1", NodeType::kAndNode};
  const auto actual = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
  ASSERT_TRUE(actual);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto previous = ReadComposedPvRuleProof(*fixed, actual->root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(previous);
  const auto before = detail::InterpositionProofContext(*fixed);
  const auto old_witness = previous->projection->witness;
  std::uint64_t calls{};
  const PvOneLevelAcquirer never = [&](Node&, const PvOneLevelRequest&, PvOneLevelBudget&,
                                       PvOneLevelStatus&) -> std::optional<PvVirtualCaptureEvidence> {
    ++calls;
    return std::nullopt;
  };
  for (unsigned failure : {0U, 1U}) {
    PvOneLevelStatus status;
    PvOneLevelBudget budget{kAlwaysTrue, [] { return 0U; }, [] { return 0U; }, 250, failure ? 50000ULL : 200ULL, 16384};
    std::uint64_t fill{};
    if (failure) {
      fill = owner_->Remaining() - PvMemoryBudget::kNestedAuxiliary;
      ASSERT_TRUE(owner_->Reserve(fill));
    }
    EXPECT_EQ(
        ReadOneLevelOwnedPvRule(*fixed, actual->root, previous, MateLen{2}, budget, status, never, sizeof(SearchCore)),
        previous);
    ASSERT_EQ(status.requests, 1U) << status.reason;
    EXPECT_FALSE(status.attempted);
    EXPECT_EQ(calls, 0U);
    EXPECT_TRUE(status.context_restored);
    if (failure) {
      EXPECT_STREQ(status.reason, "finalization_owner_reserve");
      EXPECT_TRUE(owner_->Hit());
      owner_->Release(fill);
    } else {
      EXPECT_STREQ(status.reason, "finalization_reserve");
    }
    EXPECT_EQ(previous->projection->witness, old_witness);
    EXPECT_EQ(detail::InterpositionProofContext(*fixed), before);
  }
}

TEST_F(PvOneLevelProofTest, CompleteVRecomposesWholeRootAndIndependentlyVerifiesStrictImprovement) {
  TestNode fixed{"9/9/9/R7k/6NN1/4GNN2/6GG1/6N2/4K4 w Gg 1", NodeType::kAndNode};
  const auto actual = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
  ASSERT_TRUE(actual);
  const auto before = detail::InterpositionProofContext(*fixed);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto previous = ReadComposedPvRuleProof(*fixed, actual->root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(previous);
  PvOneLevelStatus status;
  PvOneLevelBudget budget{kAlwaysTrue, [] { return 0U; }, [] { return 0U; }, 250, 50000, 16384};
  const PvOneLevelAcquirer acquire = [&](Node& adjusted, const PvOneLevelRequest& request, PvOneLevelBudget& shared,
                                         PvOneLevelStatus&) -> std::optional<PvVirtualCaptureEvidence> {
    const auto proof = ReadOneLevelFixedFixture(adjusted, request.cap, [&] { return shared.Checkpoint(); });
    if (!proof) {
      return std::nullopt;
    }
    return PvVirtualCaptureEvidence{request.capture, request.native_proof, proof->root, proof->root->Update().len};
  };
  const auto result =
      ReadOneLevelOwnedPvRule(*fixed, actual->root, previous, MateLen{2}, budget, status, acquire, sizeof(SearchCore));
  ASSERT_TRUE(status.evidence_ready) << status.reason;
  ASSERT_GT(status.provider_hits, 0U);
  ASSERT_TRUE(status.verified) << status.reason;
  ASSERT_TRUE(status.improved) << status.reason;
  ASSERT_NE(result, previous);
  EXPECT_LE(result->rule_upper, MateLen{2});
  EXPECT_TRUE(VerifyPvRuleProof(*fixed, result, kAlwaysTrue));
  EXPECT_TRUE(HasStrictPvRuleDisplay(*fixed, *result->projection, kAlwaysTrue));
  EXPECT_EQ(detail::InterpositionProofContext(*fixed), before);
}

TEST_F(PvOneLevelProofTest, CompleteVButRootAboveGoalOrIndependentVerifyStopKeepsPrevious) {
  for (unsigned failure : {0U, 1U}) {
    TestNode fixed{
        failure == 0 ? "9/9/9/R7k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggs 1" : "9/9/9/R7k/6NN1/4GNN2/6GG1/6N2/4K4 w Gg 1",
        NodeType::kAndNode};
    const auto actual = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
    ASSERT_TRUE(actual);
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus verify;
    const auto previous = ReadComposedPvRuleProof(*fixed, actual->root, kAlwaysTrue, coverage, verify);
    ASSERT_TRUE(previous);
    const auto before = detail::InterpositionProofContext(*fixed);
    PvOneLevelStatus status;
    std::uint64_t verify_checks{};
    PvOneLevelBudget budget{[&] {
                              if (failure == 1 && status.candidate) {
                                return ++verify_checks < 2;
                              }
                              return true;
                            },
                            [] { return 0U; },
                            [] { return 0U; },
                            250,
                            50000,
                            16384};
    const PvOneLevelAcquirer acquire = [&](Node& adjusted, const PvOneLevelRequest& request, PvOneLevelBudget& shared,
                                           PvOneLevelStatus&) -> std::optional<PvVirtualCaptureEvidence> {
      const auto proof = ReadOneLevelFixedFixture(adjusted, request.cap, [&] { return shared.Checkpoint(); });
      if (!proof) {
        return std::nullopt;
      }
      return PvVirtualCaptureEvidence{request.capture, request.native_proof, proof->root, proof->root->Update().len};
    };
    EXPECT_EQ(ReadOneLevelOwnedPvRule(*fixed, actual->root, previous, MateLen{2}, budget, status, acquire,
                                      sizeof(SearchCore)),
              previous);
    ASSERT_TRUE(status.evidence_ready) << status.reason;
    EXPECT_GT(status.provider_hits, 0U);
    EXPECT_FALSE(status.improved);
    EXPECT_TRUE(status.context_restored);
    if (failure) {
      EXPECT_GE(verify_checks, 2U);
      EXPECT_FALSE(status.verified);
      EXPECT_TRUE(budget.Stopped());
    } else {
      ASSERT_TRUE(status.candidate);
      EXPECT_GT(status.candidate->rule_upper, MateLen{2});
    }
    EXPECT_EQ(detail::InterpositionProofContext(*fixed), before);
    EXPECT_TRUE(VerifyPvRuleProof(*fixed, previous, kAlwaysTrue));
  }
}
TEST(PvOneLevelBudgetTest, SiblingSlicesKeepLaterAllowanceAndFinalReservation) {
  std::uint64_t now{}, nodes{};
  PvOneLevelBudget budget{kAlwaysTrue, [&] { return now; }, [&] { return nodes; }, 250, 50000, 100};
  ASSERT_TRUE(budget.Reserve(40, 20000, 100));
  budget.SetPhase(PvOneLevelBudget::Phase::kAcquire);
  ASSERT_TRUE(budget.SetAcquireSlice(15, 5000, 30));
  for (unsigned i = 0; i < 15; ++i) {
    ASSERT_TRUE(budget.Read());
  }
  EXPECT_FALSE(budget.Read());
  EXPECT_FALSE(budget.Checkpoint());
  budget.SetPhase(PvOneLevelBudget::Phase::kAcquire);
  ASSERT_TRUE(budget.SetAcquireSlice(15, 5000, 30));
  EXPECT_EQ(budget.AcquireReads(), 15U);
  ASSERT_TRUE(budget.Read());
  nodes = 5000;
  EXPECT_FALSE(budget.Checkpoint());
  budget.SetPhase(PvOneLevelBudget::Phase::kFinalize);
  ASSERT_TRUE(budget.Checkpoint());
  EXPECT_EQ(budget.RemainingReads(), 84U);
  budget.SetPhase(PvOneLevelBudget::Phase::kAcquire);
  ASSERT_TRUE(budget.SetAcquireSlice(10, 5000, 30));
  now = 30;
  EXPECT_FALSE(budget.Checkpoint());
  budget.SetPhase(PvOneLevelBudget::Phase::kFinalize);
  EXPECT_TRUE(budget.Checkpoint());
  EXPECT_GE(budget.RemainingMs(), 100U);
  nodes = 50000;
  EXPECT_FALSE(budget.Checkpoint());
  nodes = 0;
  budget.SetPhase(PvOneLevelBudget::Phase::kAcquire);
  EXPECT_FALSE(budget.SetAcquireSlice(1, 1, 1));
}

TEST_F(PvOneLevelProofTest, TiedMaxMultipleRequestsCompleteBeforeWholeRootCertification) {
  TestNode fixed{"9/9/9/6R1k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggsln 1", NodeType::kAndNode};
  const auto actual = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
  ASSERT_TRUE(actual);

  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto previous = ReadComposedPvRuleProof(*fixed, actual->root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(previous);
  const auto before = detail::InterpositionProofContext(*fixed);
  PvOneLevelStatus status;
  PvOneLevelBudget budget{kAlwaysTrue, [] { return 0U; }, [] { return 0U; }, 250, 50000, 16384};
  std::uint64_t calls{};
  const PvOneLevelAcquirer acquire = [&](Node& adjusted, const PvOneLevelRequest& request, PvOneLevelBudget& shared,
                                         PvOneLevelStatus&) -> std::optional<PvVirtualCaptureEvidence> {
    ++calls;
    EXPECT_FALSE(status.candidate);
    EXPECT_EQ(status.provider_hits, 0U);
    EXPECT_EQ(status.requests, 4U);
    EXPECT_EQ(request.actual_parent, status.sealed[0]->actual_parent);
    EXPECT_EQ(request.fixed_baseline, status.sealed[0]->fixed_baseline);
    const auto proof = ReadOneLevelFixedFixture(adjusted, request.cap, [&] { return shared.Checkpoint(); });
    if (!proof) {
      return std::nullopt;
    }
    return PvVirtualCaptureEvidence{request.capture, request.native_proof, proof->root, proof->root->Update().len};
  };
  const auto result = ReadOneLevelOwnedPvRule(*fixed, actual->root, previous, MateLen{2}, budget, status, acquire,
                                              sizeof(SearchCore), 4);
  ASSERT_EQ(calls, 4U) << status.reason;
  ASSERT_TRUE(status.improved) << status.reason;
  EXPECT_EQ(status.max_ties, 4U);
  EXPECT_EQ(status.completed_count, 4U);
  EXPECT_TRUE(status.verified);
  EXPECT_LE(result->rule_upper, MateLen{2});
  EXPECT_NE(status.completed[0]->adjusted_proof, status.completed[1]->adjusted_proof);
  EXPECT_NE(status.sealed[0]->native_proof, status.sealed[1]->native_proof);
  EXPECT_EQ(detail::InterpositionProofContext(*fixed), before);
  EXPECT_TRUE(VerifyPvRuleProof(*fixed, result, kAlwaysTrue));
}

TEST_F(PvOneLevelProofTest, TiedMaxPartialFailureStopOwnershipAndFinalVerifyKeepPrevious) {
  for (unsigned failure : {0U, 1U, 2U, 3U, 4U}) {
    SCOPED_TRACE(failure);
    TestNode fixed{"9/9/9/6R1k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggs 1", NodeType::kAndNode};
    const auto actual = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
    ASSERT_TRUE(actual);
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus verify;
    const auto previous = ReadComposedPvRuleProof(*fixed, actual->root, kAlwaysTrue, coverage, verify);
    ASSERT_TRUE(previous);
    const auto before = detail::InterpositionProofContext(*fixed);
    const auto old_witness = previous->projection->witness;
    PvOneLevelStatus status;
    bool keep = true;
    PvOneLevelBudget budget{[&] { return keep && !(failure == 4 && status.candidate); },
                            [] { return 0U; },
                            [] { return 0U; },
                            250,
                            50000,
                            16384};
    std::uint64_t calls{};
    const PvOneLevelAcquirer acquire = [&](Node& adjusted, const PvOneLevelRequest& request, PvOneLevelBudget& shared,
                                           PvOneLevelStatus&) -> std::optional<PvVirtualCaptureEvidence> {
      ++calls;
      if (calls == 2 && failure == 0) {
        return std::nullopt;
      }
      if (calls == 2 && failure == 1) {
        keep = false;
        return std::nullopt;
      }
      if (calls == 2 && failure == 2) {
        while (shared.Read()) {
        }
        return std::nullopt;
      }
      const auto proof = ReadOneLevelFixedFixture(adjusted, request.cap, [&] { return shared.Checkpoint(); });
      if (!proof) {
        return std::nullopt;
      }
      return PvVirtualCaptureEvidence{request.capture, failure == 3 ? actual->root : request.native_proof, proof->root,
                                      proof->root->Update().len};
    };
    EXPECT_EQ(ReadOneLevelOwnedPvRule(*fixed, actual->root, previous, MateLen{2}, budget, status, acquire,
                                      sizeof(SearchCore), 4),
              previous);
    ASSERT_EQ(calls, 2U) << status.reason;
    EXPECT_FALSE(status.improved);
    EXPECT_TRUE(status.context_restored);
    EXPECT_EQ(previous->projection->witness, old_witness);
    EXPECT_EQ(detail::InterpositionProofContext(*fixed), before);
    if (failure <= 2) {
      EXPECT_EQ(status.completed_count, 1U);
      EXPECT_FALSE(status.evidence_ready);
      EXPECT_FALSE(status.candidate);
      EXPECT_EQ(status.provider_hits, 0U);
    }
    if (failure == 4) {
      EXPECT_FALSE(status.verified);
    }
    EXPECT_TRUE(VerifyPvRuleProof(*fixed, previous, kAlwaysTrue));
  }
}

TEST_F(PvOneLevelProofTest, TiedMaxReserveRefusalInvalidLimitAndTooManyTiesNeverAcquire) {
  TestNode fixed{"9/9/9/6R1k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggsl 1", NodeType::kAndNode};
  const auto actual = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
  ASSERT_TRUE(actual);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto previous = ReadComposedPvRuleProof(*fixed, actual->root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(previous);
  std::uint64_t calls{};
  const PvOneLevelAcquirer never = [&](Node&, const PvOneLevelRequest&, PvOneLevelBudget&,
                                       PvOneLevelStatus&) -> std::optional<PvVirtualCaptureEvidence> {
    ++calls;
    return std::nullopt;
  };
  for (unsigned failure : {0U, 1U, 2U, 3U}) {
    PvOneLevelStatus status;
    PvOneLevelBudget budget{kAlwaysTrue, [] { return 0U; }, [] { return 0U; }, 250, failure == 2 ? 200ULL : 50000ULL,
                            16384};
    const auto limit = failure == 0 ? 0U : failure == 1 ? 5U : failure == 3 ? 2U : 4U;
    EXPECT_EQ(ReadOneLevelOwnedPvRule(*fixed, actual->root, previous, MateLen{2}, budget, status, never,
                                      sizeof(SearchCore), limit),
              previous);
    EXPECT_EQ(calls, 0U);
    EXPECT_FALSE(status.improved);
  }
}
TEST_F(PvOneLevelProofTest, AtomicFiveTiesNativeFailureAndIneligibleMaxLatchBeforeFallback) {
  const auto draft = [&](Node& node, const PvNodePtr<const PvProofCertificateNode>& actual) {
    PvInterpositionBatchEvidence batch;
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus verify;
    const auto rule = ReadComposedPvRuleProof(
        node, actual, kAlwaysTrue, coverage, verify, 16384, {},
        [&](Node&, const PvInterpositionBatchEvidence& candidate, const PvRuleSupportPlan&) {
          if (candidate.actual_root == actual) {
            batch = candidate;
          }
          return false;
        },
        MateLen{2}, {}, kPvProofReadDepthLimit, true);
    EXPECT_TRUE(rule);
    return batch;
  };
  TestNode four{"9/9/9/6R1k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggsln 1", NodeType::kAndNode};
  TestNode five{"9/9/9/6R1k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggslpn 1", NodeType::kAndNode};
  const auto h4 = ReadOneLevelFixedFixture(*four, MateLen{8}, kAlwaysTrue);
  const auto h5 = ReadOneLevelFixedFixture(*five, MateLen{8}, kAlwaysTrue);
  ASSERT_TRUE(h4);
  ASSERT_TRUE(h5);
  const auto b4 = draft(*four, h4->root);
  const auto b5 = draft(*five, h5->root);
  ASSERT_TRUE(b4.actual_root);
  ASSERT_TRUE(b5.actual_root);
  PvOneLevelRequestSelection success;
  success.Observe(*four, b4, MateLen{2}, 0, 4, kAlwaysTrue);
  ASSERT_EQ(success.requests.size(), 4U);
  success.Observe(*four, b4, MateLen{2}, 0, 4, kAlwaysTrue);
  ASSERT_EQ(success.requests.size(), 4U);  // 完全再訪は新しい取得を追加しない。
  EXPECT_EQ(success.max_ties, 4U);
  for (const auto& request : success.requests) {
    EXPECT_EQ(request->actual_parent, h4->root);
    EXPECT_EQ(request->fixed_baseline, success.requests[0]->fixed_baseline);
  }
  for (unsigned failure : {0U, 1U, 2U}) {
    PvOneLevelRequestSelection selection;
    selection.Observe(*four, b4, MateLen{2}, 0, 4, kAlwaysTrue);
    ASSERT_EQ(selection.requests.size(), 4U);
    auto bad = failure == 0 ? b5 : b4;
    if (failure == 1) {
      const auto index = detail::PlanPvFixedBaselineAcquisitionRows(bad, MateLen{2}).back();
      bad.candidates[index].child_rule_proof.reset();  // 封印できない行。
    } else if (failure == 2) {
      const auto index = detail::PlanPvFixedBaselineAcquisitionRows(bad, MateLen{2}).back();
      bad.candidates[index].child_rule_upper = MateLen{5};  // 未信頼draftの非eligible C6。証明には使わない。
    }
    Node& node = failure == 0 ? *five : *four;
    const auto before = detail::InterpositionProofContext(node);
    selection.Observe(node, bad, MateLen{2}, 0, 4, kAlwaysTrue);
    EXPECT_TRUE(selection.selection_decided);
    EXPECT_TRUE(selection.requests.empty());
    EXPECT_EQ(detail::InterpositionProofContext(node), before);
    // 拒否後に別の正しいeligible batchが来ても取得集合を再選択しない。
    selection.Observe(*four, b4, MateLen{2}, 0, 4, kAlwaysTrue);
    EXPECT_TRUE(selection.requests.empty());
    if (failure == 0) {
      EXPECT_EQ(selection.max_ties, 5U);
      EXPECT_STREQ(selection.selection_rejection, "tied_max_count");
    } else if (failure == 1) {
      EXPECT_STREQ(selection.selection_rejection, "tied_max_native_unavailable");
    } else {
      EXPECT_STREQ(selection.selection_rejection, "tied_max_not_eligible");
    }
  }
}

// 集約policyだけを封印済みrequestのコピーで検査する。変更metadataを証明/solverへ渡さない。
TEST_F(PvOneLevelProofTest, IndependentBatchPoolDeduplicatesExactEdgesAndRejectsConflicts) {
  const auto first = Request();
  ASSERT_TRUE(first);
  first->prefix = {first->drop};
  auto second = std::make_shared<PvOneLevelRequest>(*first);
  second->actual_parent = first->actual_child;
  second->prefix = {first->capture};
  PvOneLevelRequestSelection selection;
  ASSERT_TRUE(selection.AppendSealed({first}, 4));
  ASSERT_TRUE(selection.AppendSealed({std::make_shared<PvOneLevelRequest>(*first)}, 4));
  EXPECT_EQ(selection.requests.size(), 1U);
  ASSERT_TRUE(selection.AppendSealed({second}, 4));
  EXPECT_EQ(selection.requests.size(), 2U);  // 同じdropでも元owner/経路が違う。
  for (unsigned field = 0; field < 5; ++field) {
    PvOneLevelRequestSelection conflict;
    ASSERT_TRUE(conflict.AppendSealed({first, second}, 4));
    auto changed = std::make_shared<PvOneLevelRequest>(*first);
    if (field == 0) {
      changed->cap = changed->cap + 2;
    } else if (field == 1) {
      changed->fixed_baseline = changed->fixed_baseline + 2;
    } else if (field == 2) {
      changed->native_proof = changed->actual_child;
    } else if (field == 3) {
      changed->history.push_back(changed->drop);
    } else {
      changed->adjusted_sfen += " ";
    }
    EXPECT_FALSE(conflict.AppendSealed({changed}, 4));
    EXPECT_TRUE(conflict.requests.empty());
    EXPECT_TRUE(conflict.selection_decided);
    EXPECT_STREQ(conflict.selection_rejection, field == 1 ? "batch_identity_conflict" : "request_identity_conflict");
    EXPECT_FALSE(conflict.AppendSealed({first}, 4));
    EXPECT_TRUE(conflict.requests.empty());
  }
}
TEST_F(PvOneLevelProofTest, SameParentDifferentEdgeRejectsChangedFixedBaseline) {
  auto first = Request();
  ASSERT_TRUE(first);
  auto different_edge = std::make_shared<PvOneLevelRequest>(*first);
  different_edge->drop = first->capture;
  different_edge->fixed_baseline = first->fixed_baseline + 2;
  PvOneLevelRequestSelection selection;
  ASSERT_TRUE(selection.AppendSealed({first}, 4));
  EXPECT_FALSE(selection.AppendSealed({different_edge}, 4));
  EXPECT_TRUE(selection.requests.empty());
  EXPECT_STREQ(selection.selection_rejection, "batch_identity_conflict");
}

TEST_F(PvOneLevelProofTest, IndependentBatchPoolRejectsAncestorAndGlobalExcessAtomically) {
  auto first = Request();
  ASSERT_TRUE(first);
  first->prefix = {first->drop};
  auto second = std::make_shared<PvOneLevelRequest>(*first);
  second->actual_parent = first->actual_child;
  second->prefix = {first->capture};
  auto descendant = std::make_shared<PvOneLevelRequest>(*second);
  descendant->prefix = {first->drop, first->drop, first->capture};
  for (bool reverse : {false, true}) {
    PvOneLevelRequestSelection dependent;
    ASSERT_TRUE(dependent.AppendSealed({reverse ? descendant : first}, 4));
    EXPECT_FALSE(dependent.AppendSealed({reverse ? first : descendant}, 4));
    EXPECT_TRUE(dependent.requests.empty());
    EXPECT_STREQ(dependent.selection_rejection, "dependent_batch_prefix");
  }
  PvOneLevelRequestSelection capacity;
  ASSERT_TRUE(capacity.AppendSealed({first, second}, 2));
  auto third = std::make_shared<PvOneLevelRequest>(*second);
  third->drop = first->capture;  // 同batchの別辺。
  EXPECT_FALSE(capacity.AppendSealed({third}, 2));
  EXPECT_TRUE(capacity.requests.empty());
  EXPECT_STREQ(capacity.selection_rejection, "tied_max_count");
}

// 親の祖先関係だけでは依存にならない。取得する実drop枝が重なる場合は両順で拒否する。
TEST_F(PvOneLevelProofTest, IndependentBatchPoolDistinguishesSiblingBranchFromAcquiredDropBranch) {
  auto ancestor = Request();
  ASSERT_TRUE(ancestor);
  ancestor->prefix = {ancestor->capture};
  auto descendant = std::make_shared<PvOneLevelRequest>(*ancestor);
  descendant->actual_parent = ancestor->actual_child;
  ASSERT_NE(ancestor->drop, ancestor->capture);
  for (bool reverse : {false, true}) {
    descendant->prefix = {ancestor->capture, ancestor->capture, ancestor->drop};
    PvOneLevelRequestSelection independent;
    ASSERT_TRUE(independent.AppendSealed({reverse ? descendant : ancestor}, 4));
    ASSERT_TRUE(independent.AppendSealed({reverse ? ancestor : descendant}, 4));
    EXPECT_EQ(independent.requests.size(), 2U);
    for (bool after_capture : {false, true}) {
      descendant->prefix = {ancestor->capture, ancestor->drop};
      if (after_capture) {
        descendant->prefix.push_back(ancestor->capture);
      }
      PvOneLevelRequestSelection dependent;
      ASSERT_TRUE(dependent.AppendSealed({reverse ? descendant : ancestor}, 4));
      EXPECT_FALSE(dependent.AppendSealed({reverse ? ancestor : descendant}, 4));
      EXPECT_TRUE(dependent.requests.empty());
      EXPECT_TRUE(dependent.rejected);
      EXPECT_STREQ(dependent.selection_rejection, "dependent_batch_prefix");
    }
  }
}

TEST_F(PvOneLevelProofTest, FourFreshPrivateLeafApiUsesSharedLimitsAndNoSiblingSeed) {
  TestNode fixed{"9/9/9/6R1k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggsln 1", NodeType::kAndNode};
  fixed.Pos().set_nodes(&nodes_);
  const auto actual = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
  ASSERT_TRUE(actual);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto previous = ReadComposedPvRuleProof(*fixed, actual->root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(previous);
  const auto before = detail::InterpositionProofContext(*fixed);
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto initial_nodes = nodes_.load();
  PvWorkBudget::Scope work{initial_nodes};  // 手順構築と同じく決定的work枠の中で読む。
  PvOneLevelStatus status;
  const auto result = core_->Certified().ReadOneLevelPvRule(*fixed, actual->root, previous, MateLen{2}, kAlwaysTrue,
                                                            250, 50000, 16384, status, 4);
  ASSERT_EQ(status.requests, 4U) << status.reason;
  ASSERT_EQ(status.solver_calls, 4U) << status.reason;
  ASSERT_EQ(status.completed_count, 4U) << status.reason;
  ASSERT_TRUE(status.verified) << status.reason;
  ASSERT_TRUE(status.improved) << status.reason;
  for (std::size_t i = 0; i < 4; ++i) {
    ASSERT_TRUE(status.completed[i]);
    EXPECT_EQ(status.completed[i]->native_proof, status.sealed[i]->native_proof);
    EXPECT_EQ(status.completed[i]->adjusted_proof->Context(), status.sealed[i]->adjusted);
    for (std::size_t j = 0; j < i; ++j) {
      EXPECT_NE(status.completed[i]->adjusted_proof, status.completed[j]->adjusted_proof);
    }
  }
  EXPECT_EQ(status.leaf.search_seed_hits, 0U);
  EXPECT_LE(nodes_.load() - initial_nodes, 50000U);
  EXPECT_LE(status.reads, 16384U);
  EXPECT_EQ(detail::InterpositionProofContext(*fixed), before);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_TRUE(VerifyPvRuleProof(*fixed, result, kAlwaysTrue));
}

TEST_F(PvOneLevelProofTest, FourRequestsOwnerReservationRefusalPreservesOldOwnedRule) {
  TestNode fixed{"9/9/9/6R1k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggsln 1", NodeType::kAndNode};
  const auto actual = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
  ASSERT_TRUE(actual);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto previous = ReadComposedPvRuleProof(*fixed, actual->root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(previous);
  const auto before = detail::InterpositionProofContext(*fixed);
  const auto fill = owner_->Remaining() - PvMemoryBudget::kNestedAuxiliary;
  ASSERT_TRUE(owner_->Reserve(fill));
  PvOneLevelStatus status;
  PvOneLevelBudget budget{kAlwaysTrue, [] { return 0U; }, [] { return 0U; }, 250, 50000, 16384};
  std::uint64_t calls{};
  const PvOneLevelAcquirer never = [&](Node&, const PvOneLevelRequest&, PvOneLevelBudget&,
                                       PvOneLevelStatus&) -> std::optional<PvVirtualCaptureEvidence> {
    ++calls;
    return std::nullopt;
  };
  EXPECT_EQ(
      ReadOneLevelOwnedPvRule(*fixed, actual->root, previous, MateLen{2}, budget, status, never, sizeof(SearchCore), 4),
      previous);
  EXPECT_EQ(status.requests, 4U);
  EXPECT_FALSE(status.attempted);
  EXPECT_EQ(calls, 0U);
  EXPECT_STREQ(status.reason, "finalization_owner_reserve");
  owner_->Release(fill);
  EXPECT_EQ(detail::InterpositionProofContext(*fixed), before);
  scope_.reset();  // 失敗したglobal owner scopeを終了してから別ownerで旧証拠を再認証する。
  const auto verification_owner = std::make_shared<PvMemoryBudget>();
  const PvMemoryBudgetScope fresh{verification_owner, PvMemoryBudget::kOuterAuxiliary};
  EXPECT_TRUE(VerifyPvRuleProof(*fixed, previous, kAlwaysTrue));
}
TEST_F(PvOneLevelProofTest, NormalFiniteVirtualPathAdmitsCompleteSiblingRule) {
  TestNode fixed{"9/9/9/6R1k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggsln 1", NodeType::kAndNode};
  fixed.Pos().set_nodes(&nodes_);
  // テスト入力だけの全合法Hを通常TT guideへ置く。V leafへguideは渡さない。
  const auto input = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
  ASSERT_TRUE(input);
  const std::function<void(const PvNodePtr<const PvProofCertificateNode>&)> store = [&](const auto& proof) {
    ASSERT_EQ(detail::InterpositionProofContext(*fixed), proof->Context());
    tt_.StoreProtected(*fixed, tt::SearchResult::MakeProven(fixed->OrHand(), proof->Update().len,
                                                            proof->Update().effective_unused, proof->Selected()));
    for (const auto& [move, child] : proof->Children()) {
      const auto scope = fixed->DoMoveScoped(move);
      store(child);
    }
  };
  store(input->root);
  const auto before = detail::InterpositionProofContext(*fixed);
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto start_nodes = nodes_.load();
  PvWorkBudget::Scope work{start_nodes};  // 手順構築と同じく決定的work枠の中で読む。
  CertifiedRepairProbe probe;
  const auto actual = core_->Certified().ReadFinitePvVirtualProof(*fixed, MateLen{8}, kAlwaysTrue, 250, 50000, 16384,
                                                                  probe, &tt_, nullptr, MateLen{2});
  ASSERT_TRUE(actual) << probe.certificate_reason;
  ASSERT_TRUE(probe.rule_certificate) << probe.certificate_reason << ":" << probe.one_level_reason
                                      << ":calls=" << probe.one_level_calls;
  EXPECT_STREQ(probe.certificate_reason, "one_level_verified_improvement");
  EXPECT_EQ(probe.one_level_calls, 4U);
  EXPECT_EQ(probe.rule_certificate->actual_root, actual->root);
  EXPECT_EQ(probe.rule_certificate->rule_upper, MateLen{2});
  EXPECT_TRUE(VerifyPvRuleProof(*fixed, probe.rule_certificate, kAlwaysTrue));
  EXPECT_LE(probe.certificate_reads, 16384U);
  EXPECT_LE(nodes_.load() - start_nodes, 50000U);
  EXPECT_EQ(detail::InterpositionProofContext(*fixed), before);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
}

TEST(PvProofReadBudgetScopeTest, NestedScopesChargeParentAndLatchOneShotRefusal) {
  std::uint64_t outer{}, inner{};
  {
    const PvWorkBudget::ReadScope parent{[&] { return ++outer != 3; }};
    {
      const PvWorkBudget::ReadScope child{[&] {
        ++inner;
        return true;
      }};
      EXPECT_TRUE(PvWorkBudget::ReadScope::Consume());
      EXPECT_TRUE(PvWorkBudget::ReadScope::Consume());
      EXPECT_FALSE(PvWorkBudget::ReadScope::Consume());
      EXPECT_FALSE(PvWorkBudget::ReadScope::Consume());
    }
    EXPECT_FALSE(PvWorkBudget::ReadScope::Consume());
  }
  EXPECT_EQ(outer, 3U);
  EXPECT_EQ(inner, 2U);
  EXPECT_TRUE(PvWorkBudget::ReadScope::Consume());
}

TEST_F(PvOneLevelProofTest, FiniteNormalEntryHonorsUpstreamReadStopAndZeroRemainingLimits) {
  const auto before = detail::InterpositionProofContext(*n_);
  const auto old_root = actual_->root;
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  PvWorkBudget::Scope work{nodes_.load()};  // 手順構築と同じく決定的work枠の中で読む。
  std::uint64_t upstream{};
  {
    const PvWorkBudget::ReadScope parent{[&] { return ++upstream != 2; }};
    CertifiedRepairProbe status;
    EXPECT_FALSE(core_->Certified().ReadFinitePvVirtualProof(*n_, MateLen{15}, kAlwaysTrue, 250, 50000, 16384, status,
                                                             &tt_, nullptr, MateLen{2}));
    EXPECT_FALSE(status.rule_certificate);
    EXPECT_EQ(status.one_level_calls, 0U);
    EXPECT_LE(status.certificate_reads, 1U);
    EXPECT_EQ(status.search_nodes, 0U);  // guide拒否後private準備へ進まない。
  }
  EXPECT_EQ(upstream, 2U);
  // 時間枠は持たない。nodeとreadの残枠0だけを確認する。
  for (unsigned zero : {1U, 2U}) {
    CertifiedRepairProbe status;
    EXPECT_FALSE(core_->Certified().ReadFinitePvVirtualProof(*n_, MateLen{15}, kAlwaysTrue, 250, zero == 1 ? 0 : 50000,
                                                             zero == 2 ? 0 : 16384, status, &tt_, nullptr, MateLen{2}));
    EXPECT_FALSE(status.rule_certificate);
    EXPECT_EQ(status.one_level_calls, 0U);
  }
  EXPECT_EQ(actual_->root, old_root);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), before);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
}

TEST_F(PvOneLevelProofTest, CompactHChildrenAreStableAndCopyChangesNeverMutateSharedWitness) {
  PvNodePtr<const PvWitnessNode> independent;
  PvTestWeakNodePtr<const PvProofCertificateNode> weak_root;
  PvWitnessContext witness_context{};
  NodeValue witness_update{};
  Move witness_move{MOVE_NONE};
  {
    const PvMemoryBudgetScope memory{std::make_shared<PvMemoryBudget>(), 0};
    const PvCanonicalPoolScope pool;
    ASSERT_TRUE(pool.Ready());
    TestNode fixed{"9/9/9/R7k/6NN1/4GNN2/6GG1/6N2/4K4 w Gg 1", NodeType::kAndNode};
    auto proof = ReadOneLevelFixedFixture(*fixed, MateLen{8}, kAlwaysTrue);
    ASSERT_TRUE(proof);
    ASSERT_TRUE(proof->root);
    auto root = proof->root;
    weak_root = root;
    independent = root->Witness();
    ASSERT_TRUE(independent);
    witness_context = independent->Context();
    witness_update = independent->Update();
    witness_move = independent->GetMove();
    std::vector<PvNodePtr<const PvProofCertificateNode>> pending{root};
    std::size_t terminal_count{}, or_count{}, single_and_count{};
    while (!pending.empty()) {
      auto current = pending.back();
      pending.pop_back();
      ASSERT_TRUE(IsPvCompactForTest(*current));
      ASSERT_TRUE(current.IsPooled());
      const auto view = current->Children();
      EXPECT_EQ(view.data(), current->Children().data());
      if (current->Update().len == MateLen::Zero()) {
        ++terminal_count;
        EXPECT_EQ(current->Context().type, NodeType::kAndNode);
        EXPECT_EQ(current->Selected(), MOVE_NONE);
        EXPECT_FALSE(current->Witness());
        EXPECT_TRUE(view.empty());
        EXPECT_EQ(current->NodeCount(), 1U);
      } else {
        ASSERT_TRUE(current->Witness());
        if (current->Context().type == NodeType::kOrNode) {
          ++or_count;
          EXPECT_EQ(view.size(), 1U);
        } else if (view.size() == 1) {
          ++single_and_count;
        }
        EXPECT_EQ(HasPvInlineChildForTest(*current), view.size() == 1);
        if (view.size() == 1) {
          EXPECT_EQ(current->ChildCapacityBytes(), 0U);
          EXPECT_EQ(view.front().first, current->Children().front().first);
          EXPECT_EQ(view.front().second.get(), current->Children().front().second.get());
        } else {
          EXPECT_GE(current->ChildCapacityBytes(), view.size() * (sizeof(Move) + sizeof(std::uint32_t)));
        }
      }
      for (const auto& edge : view) {
        pending.push_back(edge.second);
      }
    }
    EXPECT_GT(terminal_count, 0U);
    EXPECT_GT(or_count, 0U);
    EXPECT_GT(single_and_count, 0U);
    auto changed = *root;
    auto context = changed.Context();
    context.path_key ^= 1;
    ASSERT_TRUE(TrySetPvContextForTest(changed, context));
    auto update = static_cast<NodeValue>(changed.Update());
    ++update.effective_unused;
    ASSERT_TRUE(TrySetPvUpdateForTest(changed, update));
    ASSERT_TRUE(SetPvSelectedForTest(changed, MOVE_NONE));
    EXPECT_EQ(root->Context(), witness_context);
    EXPECT_EQ(independent->Context(), witness_context);
    EXPECT_EQ(independent->Update().effective_unused, witness_update.effective_unused);
    EXPECT_EQ(independent->GetMove(), witness_move);
  }
  EXPECT_TRUE(weak_root.expired());
  ASSERT_TRUE(independent);
  EXPECT_EQ(independent->Context(), witness_context);
  EXPECT_EQ(independent->Update().len, witness_update.len);
  EXPECT_EQ(independent->GetMove(), witness_move);
  EXPECT_EQ(sizeof(PvProofCertificateNode), sizeof(std::uintptr_t));
}

TEST_F(PvOneLevelProofTest, ContradictoryTerminalInputsArePreservedAndRejected) {
  TestNode fixed{"4k4/4G4/3RPR3/9/9/9/9/9/4K4 w - 1", NodeType::kAndNode};
  const auto proof = ReadBoundedPvProofCertificate(
      *fixed, MateLen::Zero(), [](const Node&) -> std::optional<Move> { return std::nullopt; }, kAlwaysTrue);
  ASSERT_TRUE(proof);
  ASSERT_TRUE(proof->root);
  const auto state = PvCompletedState::TryPack(proof->root->Context(), proof->root->Update(), MOVE_NONE);
  ASSERT_TRUE(state);
  auto foreign_witness = std::make_shared<PvWitnessNode>();
  foreign_witness->state = *state;
  for (unsigned variant = 0; variant < 5; ++variant) {
    auto value = *state;
    std::vector<PvProofCertificateNode::Edge> edges;
    PvNodePtr<const PvWitnessNode> witness;
    auto count = std::uint64_t{1};
    if (variant == 0) {
      auto context = value.Context();
      context.type = NodeType::kOrNode;
      ASSERT_TRUE(TrySetPvContextForTest(value, context));
    }
    if (variant == 1) {
      value.SetMove(static_cast<Move>(3));
    }
    if (variant == 2) {
      witness = foreign_witness;
    }
    if (variant == 3) {
      edges.emplace_back(MOVE_NONE, proof->root);
    }
    if (variant == 4) {
      count = 2;
    }
    auto root = std::make_shared<PvProofCertificateNode>(value, edges, witness, count);
    EXPECT_EQ(root->Context(), value.Context());
    EXPECT_EQ(root->Selected(), value.GetMove());
    EXPECT_EQ(root->Witness(), witness);
    EXPECT_EQ(root->Children().size(), edges.size());
    EXPECT_EQ(root->NodeCount(), count);
    auto malformed = *proof;
    malformed.root = root;
    EXPECT_FALSE(HasCompletedPvProofRootContract(*fixed, malformed, MateLen::Zero(), std::nullopt, 16)) << variant;
  }
}
}  // namespace komori::search
