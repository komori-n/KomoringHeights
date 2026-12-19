#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "komori/common/defer.hpp"
#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "search/pv_completed_state_test_helper.hpp"
#include "test_lib.hpp"

namespace komori::search {

class SearchCorePvLookupTest : public testing::Test {
 protected:
  SearchCorePvLookupTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*tt_capacity=*/1,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, false, 1, false} {
    tt_.Resize(16);
  }

  std::optional<LookupEntry> Lookup(const Node& n, bool resolved_from_protection = true) const {
    return core_.LookupBestEntry(n, resolved_from_protection);
  }

  std::optional<LookupEntry> LookupComplete(const Node& n, MateLen len, bool exact_len = true) const {
    return core_.LookupCompletePvEntry(n, len, exact_len);
  }

  std::optional<LookupEntry> LookupResolveMateAfter(const Node& n, Move move) const {
    return core_.LookupProtectedEntryAfter(n, move);
  }

  std::optional<LookupEntry> LookupAfter(const Node& n, Move move) const { return core_.LookupBestEntryAfter(n, move); }

  bool HasExactProtectedAfter(const Node& n, Move move) const { return core_.HasExactProtectedProofAfter(n, move); }

  std::optional<PvProofCertificate> CompleteAndRetain(Node& n, PvProofCertificateReadStatus* status = nullptr) {
    core_.PushExpansion(n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto result = core_.IterativeDeepeningSearch(n, {});
    core_.PopExpansion();
    if (result.Pn() != 0) {
      return std::nullopt;
    }
    tt_.Store(n, result);
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
      return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
    };
    const auto proof = ReadBoundedPvProofCertificate(n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, status);
    if (proof) {
      core_.CertifiedRepair().Retain(*proof);
    }
    return proof;
  }

  std::optional<PvProofCertificate> ReadShortenedDefense(Node& n,
                                                         MateLen previous,
                                                         const std::optional<LookupEntry>& hint,
                                                         const std::function<bool()>& consume,
                                                         PvProofCertificateReadStatus* status = nullptr,
                                                         std::uint64_t capacity = kPvProofCertificateNodeLimit) {
    const auto guide = [&](const Node& current) -> std::optional<Move> {
      const auto value = tt_.Retrieve<LookupMode::kExactLen>(current).result;
      return value.Pn() == 0 ? std::optional{value.GetProvenData().pv_move} : std::nullopt;
    };
    return ReadShortenedPvDefenseProof(n, previous, hint, guide, consume, status, nullptr, capacity);
  }

  bool Retain(const PvProofCertificate& proof) { return core_.CertifiedRepair().Retain(proof); }

  bool CommitCompleted(Node& n, const PvProofCertificate& proof, const PvProofCertificateReadStatus& status) {
    return core_.CertifiedRepair().CommitCompletedH(n, proof, status, MateLen{32}, proof.root->NodeCount());
  }

  void ReplaceProof(const PvProofCertificate& proof) { core_.CertifiedRepair().proofs = {proof}; }
  std::shared_ptr<const PvProofCertificate> SearchSeed(const Node& n, MateLen limit) const {
    return core_.CertifiedRepair().FindSearchSeed(n, limit);
  }
  std::optional<MateResolution> DisplaySeed(const Node& n, MateLen limit, bool recompare = false) {
    const auto old = core_.RecompareNonzeroUnusedSeeds();
    core_.RecompareNonzeroUnusedSeeds() = recompare;
    const auto restore = Defer([&] { core_.RecompareNonzeroUnusedSeeds() = old; });
    return core_.LookupCertifiedRepairSeed(n, limit);
  }

  CertifiedRepairProbe Probe(Node& n,
                             MateLen max_len,
                             const std::function<bool()>& consume,
                             std::uint64_t unseeded_nodes = 0) {
    CertifiedRepairProbeContext request;
    request.max_len = max_len;
    request.hash_mb = 1;
    request.node_limit = 100000;
    request.unseeded_node_limit = unseeded_nodes;
    return core_.certified_.ProbeCertifiedRepair(n, request, consume);
  }

  CertifiedRepairProbe ProbeWithTable(Node& n, MateLen max_len, std::unique_ptr<tt::TranspositionTable> table) {
    CertifiedRepairProbeContext request;
    request.max_len = max_len;
    request.hash_mb = 1;
    request.node_limit = 100000;
    request.certificate_node_limit = 65536;
    return core_.certified_.ProbeCertifiedRepair(n, request, kAlwaysTrue, std::move(table));
  }

  CertifiedRepairProbe ProbeExistingGuides(Node& n,
                                           MateLen max_len,
                                           const std::function<bool()>& consume,
                                           std::uint64_t read_limit = 65536) {
    CertifiedRepairProbeContext request;
    request.max_len = max_len;
    request.hash_mb = 1;
    request.node_limit = 100000;
    request.unseeded_node_limit = 0;
    request.certificate_node_limit = read_limit;
    request.actual_cap_override = max_len;
    request.guide_table = &tt_;
    request.guide_actual_cap = max_len;
    request.independent_leaf = true;
    return core_.certified_.ProbeCertifiedRepair(n, request, consume);
  }

  CertifiedRepairProbe ProbeNormalGuides(Node& n, MateLen max_len, const std::function<bool()>& consume) {
    CertifiedRepairProbeContext request;
    request.max_len = max_len;
    request.hash_mb = 1;
    request.node_limit = 100000;
    request.unseeded_node_limit = 0;
    request.certificate_node_limit = 65536;
    request.guide_table = &tt_;
    request.guide_actual_cap = max_len;
    request.independent_leaf = true;
    return core_.certified_.ProbeCertifiedRepair(n, request, consume);
  }

  void KeepDescendantHints(Node& n,
                           const PvNodePtr<const PvProofCertificateNode>& proof,
                           Depth relative_depth = 0,
                           bool keep_long_and = false,
                           const PvWitnessContext* omitted_response = nullptr,
                           Depth hint_depth = 2,
                           MateLen hint_slack = MateLen{4}) {
    // 実際に完成した全AND木から数値ヒントだけを保存する。親OR guideと証明ledgerは除く。
    if (omitted_response && proof->Context() == *omitted_response) {
      return;
    }
    if ((relative_depth >= hint_depth && (!omitted_response || proof->Context() != *omitted_response)) ||
        (keep_long_and && relative_depth == 1)) {
      tt_.StoreProvenForPv(n,
                           tt::SearchResult::MakeProven(proof->Update().hand, proof->Update().len + hint_slack.Len(),
                                                        proof->Update().effective_unused, proof->Selected()),
                           false);
    }
    for (const auto& [move, child] : proof->Children()) {
      const auto scope = n.DoMoveScoped(move);
      KeepDescendantHints(n, child, relative_depth + 1, keep_long_and, omitted_response, hint_depth, hint_slack);
    }
  }

  void ClearCompletedProofs() { core_.CertifiedRepair().proofs.clear(); }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

namespace {

TEST_F(SearchCorePvLookupTest, CompletedAndTiePreservesGuideOnlyAfterAllChildrenComplete) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto full = CompleteAndRetain(*n);
  ASSERT_TRUE(full);
  const auto attack = n->DoMoveScoped(full->root->Selected());
  ASSERT_EQ(n->GetNodeType(), NodeType::kAndNode);
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(current).result;
    return value.Pn() == 0 ? std::optional{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto before = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue);
  ASSERT_TRUE(before);
  const auto selected = std::find_if(before->root->Children().begin(), before->root->Children().end(),
                                     [&](const auto& child) { return child.first == before->root->Selected(); });
  ASSERT_NE(selected, before->root->Children().end());
  const auto other =
      std::find_if(before->root->Children().begin(), before->root->Children().end(), [&](const auto& child) {
        return child.first != selected->first && child.second->Update().len == selected->second->Update().len &&
               child.second->Update().effective_unused == selected->second->Update().effective_unused;
      });
  ASSERT_NE(other, before->root->Children().end());
  const auto sfen = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto root_depth = n->GetDepth();
  PvProofCertificateReadDiagnostics diagnostics;
  unsigned hint_reads = 0;
  diagnostics.and_selection_hint = [&](const Node& current) -> std::optional<Move> {
    if (current.GetDepth() != root_depth) {
      return std::nullopt;
    }
    ++hint_reads;
    return other->first;
  };
  const auto chosen =
      ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(chosen);
  EXPECT_EQ(chosen->root->Selected(), other->first);
  EXPECT_EQ(chosen->resolution.update.len, before->resolution.update.len);
  EXPECT_EQ(chosen->resolution.update.effective_unused, before->resolution.update.effective_unused);
  EXPECT_EQ(chosen->root->Children().size(), before->root->Children().size());
  EXPECT_EQ(chosen->root->NodeCount(), before->root->NodeCount());
  EXPECT_GT(chosen->root->Children().size(), 1U);
  EXPECT_EQ(hint_reads, 1U);
  // 完成Hの選択をkActualのRへ渡し、独立した全H再検証後も同じprojectionを保持する。
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus rule_status;
  const auto rule = ReadComposedPvRuleProof(*n, chosen->root, kAlwaysTrue, coverage, rule_status, 65536, {}, {},
                                            chosen->resolution.update.len, {}, kPvProofReadDepthLimit, true);
  ASSERT_TRUE(rule) << rule_status.reason;
  ASSERT_TRUE(rule->projection);
  EXPECT_EQ(rule->kind, PvRuleProofKind::kActual);
  EXPECT_EQ(rule->projection->witness->GetMove(), other->first);
  EXPECT_EQ(rule->rule_upper, chosen->resolution.update.len);
  EXPECT_TRUE(VerifyPvRuleProof(*n, rule, kAlwaysTrue, &rule_status)) << rule_status.reason;
  // 元Hの別pathや全AND応手欠落は、選択保持の理由で通さない。
  auto wrong = std::make_shared<PvRuleProofNode>(*rule);
  auto wrong_actual = std::make_shared<PvProofCertificateNode>(*rule->actual_root);
  MutatePvCompletedContextForTest(*wrong_actual, [&](auto& value) { value.path_key ^= 1; });
  wrong->actual_root = wrong_actual;
  EXPECT_FALSE(VerifyPvRuleProof(*n, wrong, kAlwaysTrue, &rule_status));
  EXPECT_TRUE(TrySetPvContextForTest(*wrong_actual, rule->actual_root->Context()));
  MutatePvProofChildrenForTest(*wrong_actual, [&](auto& children) { children.pop_back(); });
  EXPECT_FALSE(VerifyPvRuleProof(*n, wrong, kAlwaysTrue, &rule_status));
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);

  // 未完成の全AND集合をhintで救済しない。stopも完成済み部分から再開しない。
  hint_reads = 0;
  const auto missing = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  EXPECT_FALSE(
      ReadBoundedPvProofCertificate(*n, MateLen{32}, missing, kAlwaysTrue, std::nullopt, nullptr, &diagnostics));
  EXPECT_EQ(hint_reads, 0U);
  bool stopped = false;
  diagnostics.and_selection_hint = [&](const Node&) -> std::optional<Move> {
    stopped = true;
    return other->first;
  };
  PvProofCertificateReadStatus status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{32}, guide, [&] { return !stopped; }, std::nullopt, &status, &diagnostics));
  EXPECT_TRUE(status.stop_hit);
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCorePvLookupTest, CompletedAndTieRejectsShorterDefenseAndPartialSnapshot) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto full = CompleteAndRetain(*n);
  ASSERT_TRUE(full);
  const auto attack = n->DoMoveScoped(full->root->Selected());
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(current).result;
    return value.Pn() == 0 ? std::optional{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto before = ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue);
  ASSERT_TRUE(before);
  const auto shorter =
      std::find_if(before->root->Children().begin(), before->root->Children().end(),
                   [&](const auto& child) { return child.second->Update().len + 1 < before->resolution.update.len; });
  ASSERT_NE(shorter, before->root->Children().end());
  const auto root_depth = n->GetDepth();
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.and_selection_hint = [&](const Node& current) -> std::optional<Move> {
    return current.GetDepth() == root_depth ? std::optional{shorter->first} : std::nullopt;
  };
  const auto actual =
      ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, nullptr, &diagnostics);
  ASSERT_TRUE(actual);
  EXPECT_EQ(actual->root->Selected(), before->root->Selected());
  std::vector<std::pair<Move, MateResolution>> children;
  for (const auto& child : before->root->Children()) {
    children.emplace_back(child.first, MateResolution{child.second->Update(), child.second->Witness(), true, nullptr});
  }
  const auto projected = ComposePvRuleProjection(*n, before->resolution.update.len, children, false, shorter->first);
  ASSERT_TRUE(projected);
  EXPECT_NE(projected->witness->GetMove(), shorter->first);
  EXPECT_EQ(projected->witness->GetMove(), before->root->Selected());
  const auto sfen = n->Pos().sfen();
  const auto path = n->GetPathKey();
  diagnostics.and_selection_hint = [&](const Node&) -> std::optional<Move> {
    diagnostics.and_response_hint_stopped = true;
    return before->root->Selected();
  };
  PvProofCertificateReadStatus status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, MateLen{32}, guide, kAlwaysTrue, std::nullopt, &status, &diagnostics));
  EXPECT_TRUE(status.stop_hit);
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCorePvLookupTest, ShortenedDefenseHintNeedsActualAllAndCompletion) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto original = CompleteAndRetain(*n);
  ASSERT_TRUE(original);
  ClearCompletedProofs();
  const auto sfen = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto before = Lookup(*n, false);
  ASSERT_TRUE(before);
  auto hint = *before;
  hint.len = MateLen::Zero();  // 数値hintが過小でも、その長さを証明上限に使わない。
  const auto actual = ReadShortenedDefense(*n, original->resolution.update.len + 2, hint, kAlwaysTrue);
  ASSERT_TRUE(actual);
  EXPECT_EQ(actual->resolution.update.len, original->resolution.update.len);
  EXPECT_GT(actual->root->NodeCount(), actual->resolution.update.len.Len());
  EXPECT_TRUE(HasCompletedPvProofRootContract(*n, *actual, original->resolution.update.len + 1, std::nullopt,
                                              kPvProofCertificateNodeLimit));
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
  // 数値根だけでは完成しない。根以外の全応手・続攻めのguideを失えば証明を返さない。
  tt_.Clear();
  const auto root_only = [&](const Node& current) -> std::optional<Move> {
    return current.GetDepth() == n->GetDepth() ? std::optional{original->root->Selected()} : std::nullopt;
  };
  EXPECT_FALSE(ReadShortenedPvDefenseProof(*n, original->resolution.update.len + 2, hint, root_only, kAlwaysTrue));
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCorePvLookupTest, UnhintedDefenseReadStillRequiresCompleteBoundedActualProof) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto original = CompleteAndRetain(*n);
  ASSERT_TRUE(original);
  ClearCompletedProofs();
  const auto sfen = n->Pos().sfen();
  const auto path = n->GetPathKey();
  auto hint = Lookup(*n, false);
  ASSERT_TRUE(hint);
  hint->len = original->resolution.update.len + 4;
  unsigned hinted_reads = 0;
  EXPECT_FALSE(ReadShortenedDefense(*n, original->resolution.update.len + 2, hint, [&] {
    ++hinted_reads;
    return true;
  }));
  EXPECT_EQ(hinted_reads, 0U);
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(current).result;
    return value.Pn() == 0 ? std::optional{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto actual = ReadBoundedPvProofCertificate(*n, original->resolution.update.len + 1, guide, kAlwaysTrue);
  ASSERT_TRUE(actual);
  EXPECT_EQ(actual->resolution.update.len, original->resolution.update.len);
  EXPECT_GT(actual->root->NodeCount(), actual->resolution.update.len.Len());
  PvProofCertificateReadStatus status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, original->resolution.update.len + 1, guide, kAlwaysFalse, std::nullopt,
                                             &status));
  EXPECT_TRUE(status.stop_hit);
  EXPECT_EQ(status.reads, 0U);
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, original->resolution.update.len + 1, guide, kAlwaysTrue, std::nullopt,
                                             &status, nullptr, 1));
  EXPECT_TRUE(status.stops.Has(PvStopReason::kCertificateReads));
  const auto root_depth = n->GetDepth();
  tt_.Clear();
  const auto root_only = [&](const Node& current) -> std::optional<Move> {
    return current.GetDepth() == root_depth ? std::optional{original->root->Selected()} : std::nullopt;
  };
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n, original->resolution.update.len + 1, root_only, kAlwaysTrue));
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCorePvLookupTest, ShortenedDefenseRejectsUnshortenedAndRepetitionHintsBeforeReads) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto original = CompleteAndRetain(*n);
  ASSERT_TRUE(original);
  const auto hint = Lookup(*n, false);
  ASSERT_TRUE(hint);
  for (int variant = 0; variant < 5; ++variant) {
    auto invalid = hint;
    if (variant == 0) {
      invalid.reset();
    } else if (variant == 1) {
      invalid->len = original->resolution.update.len + 2;
    } else if (variant == 2) {
      invalid->pn = 1;
    } else if (variant == 3) {
      invalid->repetition_start = 0;
    }
    int reads = 0;
    EXPECT_FALSE(ReadShortenedDefense(*n, variant == 4 ? MateLen::MaxLen() : original->resolution.update.len + 2,
                                      invalid,
                                      [&] {
                                        ++reads;
                                        return true;
                                      }))
        << variant;
    EXPECT_EQ(reads, 0) << variant;
  }
}

TEST_F(SearchCorePvLookupTest, ShortenedDefenseStopAndCapacityKeepHistoryAndNoPartialProof) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto original = CompleteAndRetain(*n);
  ASSERT_TRUE(original);
  const auto hint = Lookup(*n, false);
  const auto sfen = n->Pos().sfen();
  const auto path = n->GetPathKey();
  PvProofCertificateReadStatus status;
  int reads = 0;
  EXPECT_FALSE(
      ReadShortenedDefense(*n, original->resolution.update.len + 2, hint, [&] { return ++reads < 3; }, &status));
  EXPECT_TRUE(status.stop_hit);
  EXPECT_FALSE(ReadShortenedDefense(*n, original->resolution.update.len + 2, hint, kAlwaysTrue, &status, 1));
  EXPECT_TRUE(status.stops.Has(PvStopReason::kCertificateReads) || status.stops.Has(PvStopReason::kCertificateLogical));
  EXPECT_EQ(n->Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST_F(SearchCorePvLookupTest, PrivateTableHintReuseRecertifiesDifferentPathAndLeavesSharedTableUntouched) {
  ::TestNode first{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto completed = CompleteAndRetain(*first);
  ASSERT_TRUE(completed);
  tt_.Clear();
  auto cold = ProbeWithTable(*first, completed->resolution.update.len, nullptr);
  ASSERT_TRUE(cold.certificate);
  ASSERT_TRUE(cold.table);
  const auto cold_context = cold.certificate->root->Context();
  Position position;
  StateInfo state;
  position.set(first->Pos().sfen(), &state, Threads[0]);
  Node other{position, NodeType::kOrNode, first->GetPathKey() + 1, first->GetDepth()};
  const PvWitnessContext before{other.BoardKey(), other.GetPathKey(), other.OrHand(),
                                other.AndHand(),  other.GetDepth(),   other.GetNodeType()};
  ASSERT_NE(before, cold_context);
  auto warm = ProbeWithTable(other, completed->resolution.update.len, std::move(cold.table));
  ASSERT_TRUE(warm.certificate);
  EXPECT_TRUE(warm.context_restored);
  EXPECT_EQ(warm.certificate->root->Context(), before);
  EXPECT_NE(warm.certificate->root->Context(), cold_context);
  const PvWitnessContext after{other.BoardKey(), other.GetPathKey(), other.OrHand(),
                               other.AndHand(),  other.GetDepth(),   other.GetNodeType()};
  EXPECT_EQ(after, before);
  EXPECT_NE(tt_.Retrieve<LookupMode::kExactLen>(other).result.Pn(), 0U);
}

TEST_F(SearchCorePvLookupTest, MissingOrGuideRecertifiesAllDefensesWithLooseDescendantHints) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  ASSERT_EQ(proof->root->Children().size(), 1U);
  ASSERT_GE(proof->root->Children().front().second->Children().size(), 2U);
  ClearCompletedProofs();
  // AND record欠損と、max_len超の正しい上界recordの両方から実長を再認証する。
  for (const bool long_and : {false, true}) {
    tt_.Clear();
    KeepDescendantHints(*n, proof->root, 0, long_and);
    const auto before = n->Pos().sfen();
    const auto path = n->GetPathKey();
    const auto probe = ProbeExistingGuides(*n, proof->resolution.update.len, kAlwaysTrue);
    ASSERT_TRUE(probe.certificate) << probe.certificate_reason;
    EXPECT_EQ(probe.certificate->resolution.update.len, proof->resolution.update.len);
    EXPECT_EQ(probe.certificate->root->Children().front().second->Children().size(),
              proof->root->Children().front().second->Children().size());
    EXPECT_GT(probe.alternative_successes, 0U);
    EXPECT_EQ(probe.search_seed_hits, 0U);
    EXPECT_TRUE(probe.context_restored);
    EXPECT_EQ(n->Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_NE(tt_.Retrieve<LookupMode::kExactLen>(*n).result.Pn(), 0U);
  }
}

TEST_F(SearchCorePvLookupTest, MissingResponseHintCannotProduceCompletedCertificate) {
  ::TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  ClearCompletedProofs();
  tt_.Clear();
  ASSERT_GE(proof->root->Children().front().second->Children().size(), 2U);
  auto omitted_node = proof->root->Children().front().second->Children().front().second;
  for (const auto& response : proof->root->Children().front().second->Children()) {
    if (response.second->Update().len > omitted_node->Update().len) {
      omitted_node = response.second;
    }
  }
  ASSERT_GT(omitted_node->Update().len, MateLen{1});
  const auto omitted = omitted_node->Context();
  KeepDescendantHints(*n, proof->root, 0, false, &omitted);
  const auto before = n->Pos().sfen();
  const auto probe = ProbeExistingGuides(*n, proof->resolution.update.len, kAlwaysTrue);
  EXPECT_FALSE(probe.certificate);
  EXPECT_TRUE(probe.context_restored);
  EXPECT_EQ(n->Pos().sfen(), before);
}

TEST_F(SearchCorePvLookupTest, MissingOrGuideCannotRecoverAfterConsumeOrReadCapStops) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  ClearCompletedProofs();
  tt_.Clear();
  KeepDescendantHints(*n, proof->root);
  const auto before = n->Pos().sfen();
  std::uint64_t calls = 0;
  for (const auto allowed : {0ULL, 12ULL}) {
    calls = 0;
    // 停止後にtrueへ戻るcallbackでもprobe自身の停止を解除しない。
    const auto probe = ProbeExistingGuides(*n, proof->resolution.update.len, [&] { return ++calls != allowed + 1; });
    EXPECT_FALSE(probe.certificate);
    EXPECT_TRUE(probe.context_restored);
    EXPECT_EQ(n->Pos().sfen(), before);
    EXPECT_EQ(monitor_.StopReason(), kNone);
  }
  const auto response_depth = n->GetDepth() + 2;
  bool response_stop = false;
  const auto response_stopped = ProbeExistingGuides(*n, proof->resolution.update.len, [&] {
    if (!response_stop && n->GetDepth() == response_depth) {
      response_stop = true;
      return false;
    }
    return true;
  });
  EXPECT_TRUE(response_stop);
  EXPECT_FALSE(response_stopped.certificate);
  EXPECT_TRUE(response_stopped.context_restored);
  EXPECT_EQ(n->Pos().sfen(), before);
  const auto capped = ProbeExistingGuides(*n, proof->resolution.update.len, kAlwaysTrue, 1);
  EXPECT_FALSE(capped.certificate);
  EXPECT_TRUE(capped.context_restored);
  EXPECT_EQ(n->Pos().sfen(), before);
}

constexpr char kBaseSfen[] = "2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1";

TEST_F(SearchCorePvLookupTest, KnownNumericOrHintRecertifiesOneMissingContinuationWithoutOwnerReplacement) {
  ::TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  ASSERT_GT(proof->resolution.update.len, MateLen{3});
  const auto retained = SearchSeed(*n, proof->resolution.update.len + 1);
  ASSERT_NE(retained, nullptr);
  tt_.Clear();
  // 親は既知の長い数値上界だが実行guideなし。1組先の実証明から数値hintだけ残す。
  KeepDescendantHints(*n, proof->root, 0, false, nullptr, 4);
  const auto upper = proof->resolution.update.len + 8;
  tt_.StoreProvenForPv(
      *n, tt::SearchResult::MakeProven(proof->resolution.update.hand, upper, proof->resolution.update.effective_unused),
      false);
  const auto before = n->Pos().sfen();
  const auto probe = ProbeExistingGuides(*n, proof->resolution.update.len, kAlwaysTrue);
  ASSERT_TRUE(probe.certificate) << probe.certificate_reason;
  EXPECT_LE(probe.certificate->resolution.update.len, proof->resolution.update.len);
  EXPECT_GT(probe.alternative_successes, 0U);
  EXPECT_LE(probe.alternative_attempts, 8U);
  EXPECT_TRUE(probe.context_restored);
  EXPECT_EQ(n->Pos().sfen(), before);
  EXPECT_EQ(SearchSeed(*n, proof->resolution.update.len + 1)->root, retained->root);
  const auto parent = tt_.Retrieve<LookupMode::kExactLen>(*n).result;
  ASSERT_EQ(parent.Pn(), 0U);
  EXPECT_EQ(parent.GetProvenData().len, upper);
  EXPECT_EQ(parent.GetProvenData().pv_move, MOVE_NONE);
}

TEST_F(SearchCorePvLookupTest, WithinQueryShortHintReplacesSelectedGuideOnlyAfterActualCertification) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
  const Move longer = USI::to_move(n->Pos(), "G*2a");
  const Move shorter = USI::to_move(n->Pos(), "G*2b");
  {
    const auto scope = n->DoMoveScoped(longer);
    const auto proof = CompleteAndRetain(*n);
    ASSERT_TRUE(proof);
  }
  const auto root_depth = n->GetDepth();
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    if (node.GetDepth() == root_depth) {
      return longer;
    }
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto original = ReadBoundedPvProofCertificate(*n, MateLen{9}, guide, kAlwaysTrue);
  ASSERT_TRUE(original);
  ASSERT_GT(original->resolution.update.len, MateLen{1});
  ClearCompletedProofs();
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  for (const auto slack : {MateLen::Zero(), MateLen{2}}) {
    tt_.Clear();
    KeepDescendantHints(*n, original->root, 0, false, nullptr, 1, MateLen::Zero());
    tt_.StoreProvenForPv(*n,
                         tt::SearchResult::MakeProven(original->resolution.update.hand, original->resolution.update.len,
                                                      original->resolution.update.effective_unused, longer),
                         false);
    {
      const auto scope = n->DoMoveScoped(shorter);
      ASSERT_TRUE(n->Pos().in_check());
      ASSERT_TRUE(MoveList<LEGAL_ALL>{n->Pos()}.size() == 0);
      // 実際の詰みANDを確認し、正しい0またはloose上界2だけをhintとして渡す。
      tt_.StoreProvenForPv(*n, tt::SearchResult::MakeProven(HAND_ZERO, slack, 0), false);
    }
    const auto probe = ProbeNormalGuides(*n, original->resolution.update.len + 2, kAlwaysTrue);
    ASSERT_TRUE(probe.certificate) << probe.certificate_reason;
    if (slack == MateLen::Zero()) {
      EXPECT_EQ(probe.certificate->resolution.update.len, MateLen{1});
      EXPECT_EQ(probe.certificate->resolution.witness->GetMove(), shorter);
      EXPECT_EQ(probe.short_alternative_attempts, 1U);
      EXPECT_EQ(probe.alternative_successes, 1U);
    } else {
      EXPECT_EQ(probe.certificate->resolution.update.len, original->resolution.update.len);
      EXPECT_EQ(probe.certificate->resolution.witness->GetMove(), longer);
      EXPECT_EQ(probe.short_alternative_attempts, 0U);
    }
    EXPECT_TRUE(probe.context_restored);
    EXPECT_EQ(n->Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ(probe.search_nodes, 0U);
  }
}

TEST_F(SearchCorePvLookupTest, WithinQueryShortHintPriorityKeepsLooseMissingGuideRecovery) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  ASSERT_GT(proof->resolution.update.len, MateLen{1});
  ASSERT_GE(proof->root->Children().front().second->Children().size(), 2U);
  ClearCompletedProofs();
  const auto before = n->Pos().sfen();
  const auto path = n->GetPathKey();
  const auto upper = proof->resolution.update.len + 2;
  for (const auto hint_depth : {Depth{2}}) {
    for (const auto slack : {MateLen::Zero(), MateLen{4}}) {
      tt_.Clear();
      KeepDescendantHints(*n, proof->root, 0, false, nullptr, hint_depth, slack);
      tt_.StoreProvenForPv(
          *n,
          tt::SearchResult::MakeProven(proof->resolution.update.hand, upper, proof->resolution.update.effective_unused),
          false);
      const auto probe = ProbeNormalGuides(*n, upper, kAlwaysTrue);
      ASSERT_TRUE(probe.certificate) << "hint_depth=" << hint_depth << " slack=" << slack
                                     << " reason=" << probe.certificate_reason
                                     << " actual=" << proof->resolution.update.len
                                     << " attempts=" << probe.alternative_attempts
                                     << " short=" << probe.short_alternative_attempts
                                     << " success=" << probe.alternative_successes
                                     << " failed_depth=" << probe.certificate_failed_context[4]
                                     << " reads=" << probe.certificate_reads;
      EXPECT_LE(probe.certificate->resolution.update.len, proof->resolution.update.len);
      EXPECT_EQ(probe.certificate->root->Children().front().second->Children().size(),
                proof->root->Children().front().second->Children().size());
      EXPECT_GT(probe.alternative_successes, 0U);
      EXPECT_LE(probe.alternative_attempts, 8U);
      EXPECT_TRUE(probe.context_restored);
      EXPECT_EQ(n->Pos().sfen(), before);
      EXPECT_EQ(n->GetPathKey(), path);
      EXPECT_EQ(probe.search_nodes, 0U);
      EXPECT_EQ(tt_.Retrieve<LookupMode::kExactLen>(*n).result.GetProvenData().len, upper);
    }
  }
}

TEST_F(SearchCorePvLookupTest, ForwardHintPeekDoesNotRecurseOrResumeAfterInnerStop) {
  ::TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  ASSERT_GT(proof->resolution.update.len, MateLen{3});
  ClearCompletedProofs();
  tt_.Clear();
  // さらに2組先だけにhintがあっても、有限peekは1組で打ち切る。
  KeepDescendantHints(*n, proof->root, 0, false, nullptr, 8);
  const auto before = n->Pos().sfen();
  const auto missing = ProbeExistingGuides(*n, proof->resolution.update.len, kAlwaysTrue);
  EXPECT_FALSE(missing.certificate);
  EXPECT_TRUE(missing.context_restored);
  EXPECT_EQ(n->Pos().sfen(), before);
  tt_.Clear();
  KeepDescendantHints(*n, proof->root, 0, false, nullptr, 4);
  const auto inner_depth = n->GetDepth() + 4;
  bool stopped = false;
  const auto probe = ProbeExistingGuides(*n, proof->resolution.update.len, [&] {
    if (!stopped && n->GetDepth() == inner_depth) {
      stopped = true;
      return false;
    }
    return true;
  });
  EXPECT_TRUE(stopped);
  EXPECT_FALSE(probe.certificate);
  EXPECT_TRUE(probe.context_restored);
  EXPECT_EQ(n->Pos().sfen(), before);
}

TEST_F(SearchCorePvLookupTest, ForwardHintPeekStopsBeforeGlobalDepthBoundary) {
  ::TestNode original{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  Position position;
  StateInfo state;
  position.set(original->Pos().sfen(), &state, Threads[0]);
  for (const Depth depth : {kMaxDepthFromRoot - 3, kMaxDepthFromRoot - 2, kMaxDepthFromRoot - 1}) {
    Node bounded{position, NodeType::kOrNode, 33, depth};
    const auto before = bounded.Pos().sfen();
    const auto path = bounded.GetPathKey();
    Depth deepest = depth;
    const auto probe = ProbeExistingGuides(bounded, MateLen{5}, [&] {
      deepest = std::max(deepest, bounded.GetDepth());
      return true;
    });
    EXPECT_FALSE(probe.certificate);
    EXPECT_LT(deepest, kMaxDepthFromRoot);
    EXPECT_TRUE(probe.context_restored);
    EXPECT_EQ(bounded.Pos().sfen(), before);
    EXPECT_EQ(bounded.GetPathKey(), path);
    EXPECT_EQ(bounded.GetDepth(), depth);
  }
}

TEST_F(SearchCorePvLookupTest, PrivateProbeActuallyUsesCompletedSeedAndRecertifiesWithoutSharedTt) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  tt_.Clear();
  const auto probe = Probe(*n, proof->resolution.update.len, kAlwaysTrue);
  EXPECT_EQ(probe.search_seed_hits, 1U);
  ASSERT_TRUE(probe.certificate);
  EXPECT_TRUE(HasCompletedPvProofRootContract(*n, *probe.certificate, proof->resolution.update.len, std::nullopt,
                                              2 * kPvProofCertificateNodeLimit));
  EXPECT_TRUE(probe.context_restored);
  EXPECT_NE(tt_.Retrieve<LookupMode::kExactLen>(*n).result.Pn(), 0U);
}

TEST_F(SearchCorePvLookupTest, CompletedOwnedHRemainsNextPassSeedAfterRepairStopAndTtClear) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  PvProofCertificateReadStatus completed;
  const auto proof = CompleteAndRetain(*n, &completed);
  ASSERT_TRUE(proof);
  ASSERT_EQ(std::string_view{completed.reason}, "certified");
  ASSERT_TRUE(CommitCompleted(*n, *proof, completed));
  tt_.Clear();
  const auto stopped_repair = kAlwaysFalse;
  PvProofCertificateReadStatus stopped;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n, MateLen{32}, [](const Node&) -> std::optional<Move> { return std::nullopt; }, stopped_repair, std::nullopt,
      &stopped));
  ASSERT_TRUE(stopped.stop_hit);
  for (int pass = 0; pass < 2; ++pass) {
    const auto seed = DisplaySeed(*n, proof->resolution.update.len);
    ASSERT_TRUE(seed);
    EXPECT_EQ(seed->witness, proof->resolution.witness);
    EXPECT_EQ(seed->update.len, proof->resolution.update.len);
    const auto search = SearchSeed(*n, proof->resolution.update.len + 1);
    ASSERT_NE(search, nullptr);
    EXPECT_EQ(search->root, proof->root);
    EXPECT_FALSE(SearchSeed(*n, proof->resolution.update.len));  // 境界と等長の上界を有限反証へ使わない。
    EXPECT_FALSE(DisplaySeed(*n, proof->resolution.update.len - 1));
  }
  auto changed = *proof;
  auto root = std::make_shared<PvProofCertificateNode>(*proof->root);
  MutatePvCompletedContextForTest(*root, [&](auto& value) { ++value.path_key; });
  changed.root = root;
  ReplaceProof(changed);
  EXPECT_FALSE(DisplaySeed(*n, MateLen{32}));
  EXPECT_FALSE(SearchSeed(*n, MateLen{32}));
}

TEST_F(SearchCorePvLookupTest, CompletedParentFromOwnedChildSurvivesLaterRepairStop) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto original = CompleteAndRetain(*n);
  ASSERT_TRUE(original);
  ASSERT_EQ(original->root->Children().size(), 1U);
  auto child = *original;
  child.root = original->root->Children().front().second;
  child.resolution.update = child.root->Update();
  child.resolution.witness = child.root->Witness();
  ReplaceProof(child);
  tt_.Clear();
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.certified_reuse = [child](const Node& current, MateLen limit) {
    return HasCompletedPvProofRootContract(current, child, limit, std::nullopt, child.root->NodeCount()) ? child.root
                                                                                                         : nullptr;
  };
  bool repair_stopped = false;
  std::uint64_t calls = 0;
  const auto consume = [&] {
    ++calls;
    return !repair_stopped;
  };
  PvProofCertificateReadStatus status;
  const auto parent = ReadBoundedPvProofCertificate(
      *n, original->resolution.update.len,
      [original](const Node&) -> std::optional<Move> { return original->root->Selected(); }, consume,
      original->root->Selected(), &status, &diagnostics);
  ASSERT_TRUE(parent);
  ASSERT_GT(diagnostics.reused_logical_nodes, 0U);
  ASSERT_EQ(parent->root->Children().front().second, child.root);
  ASSERT_EQ(std::string_view{status.reason}, "certified");
  const auto completed_calls = calls;
  repair_stopped = true;
  ASSERT_TRUE(CommitCompleted(*n, *parent, status));
  EXPECT_EQ(calls, completed_calls);
  const auto next_pass = DisplaySeed(*n, parent->resolution.update.len);
  ASSERT_TRUE(next_pass);
  EXPECT_EQ(next_pass->witness, parent->resolution.witness);
  EXPECT_EQ(next_pass->update.len, parent->resolution.update.len);
  EXPECT_FALSE(consume());
}

TEST_F(SearchCorePvLookupTest, SameLengthTtHintOnlyReopensNonzeroUnusedSeedComparison) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  ASSERT_GT(proof->resolution.update.effective_unused, 0U);
  const auto len = proof->resolution.update.len;
  tt_.Clear();
  ASSERT_TRUE(DisplaySeed(*n, len));
  // 同長のTT候補は駒余りの数値が同じでも通常readerへ再比較を委ねる。
  tt_.StoreProvenForPv(*n, tt::SearchResult::MakeProven(n->OrHand(), len, proof->resolution.update.effective_unused),
                       false);
  ASSERT_TRUE(Lookup(*n, false));
  EXPECT_TRUE(DisplaySeed(*n, len));  // Shorten/探索側の入場条件は変えない。
  EXPECT_FALSE(DisplaySeed(*n, len, true));
  auto false_spare = proof->resolution;
  false_spare.update.effective_unused = 0;
  EXPECT_FALSE(HasStrictPvRuleDisplay(*n, false_spare, kAlwaysTrue));
}

TEST_F(SearchCorePvLookupTest, LongerTtHintKeepsCompletedSeed) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  const auto len = proof->resolution.update.len;
  ASSERT_GT(proof->resolution.update.effective_unused, 0U);
  tt_.Clear();
  tt_.StoreProvenForPv(*n, tt::SearchResult::MakeProven(n->OrHand(), len + 2, 0), false);
  const auto retained = DisplaySeed(*n, len + 2, true);
  ASSERT_TRUE(retained);
  EXPECT_EQ(retained->update.len, len);
  EXPECT_EQ(retained->update.effective_unused, proof->resolution.update.effective_unused);
}

TEST_F(SearchCorePvLookupTest, CompletedHCapacityMatchesSearchAndDisplayAdmission) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto actual = CompleteAndRetain(*n);
  ASSERT_TRUE(actual);
  const auto limit = actual->resolution.update.len;
  // 認証済みledger入口の容量metadata境界。大きな全AND木を認証したテストではない。
  for (const auto count : {16384ULL, 16385ULL, 2097152ULL, 2097153ULL}) {
    auto root = std::make_shared<PvProofCertificateNode>(*actual->root);
    SetPvNodeCountForTest(*root, count);
    auto proof = *actual;
    proof.root = root;
    ReplaceProof(proof);
    for (const bool enabled : {false, true}) {
      const PvWorkBudget::SessionScope repair{{enabled}};
      const bool admitted = count <= (enabled ? 2097152ULL : 16384ULL);
      EXPECT_EQ(SearchSeed(*n, limit + 1) != nullptr, admitted);
      EXPECT_EQ(DisplaySeed(*n, limit).has_value(), admitted);
      EXPECT_EQ(SearchSeed(*n, limit), nullptr);  // Hの厳しい探索境界は維持する。
      EXPECT_FALSE(DisplaySeed(*n, limit - 1));
    }
  }
}

TEST_F(SearchCorePvLookupTest, PrivateSeedCannotBypassConsumeOrGlobalStopInsideSearch) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  tt_.Clear();
  // 初期化前は通し、SearchImplCoreのconsumeで止める。
  std::uint64_t calls = 0;
  const auto budget_stop = Probe(*n, proof->resolution.update.len, [&] { return ++calls < 2; });
  EXPECT_EQ(budget_stop.search_seed_hits, 0U);
  EXPECT_FALSE(budget_stop.certificate);
  EXPECT_TRUE(budget_stop.context_restored);
  EXPECT_EQ(monitor_.StopReason(), kNone);
  // 同じ証明を残したまま、探索入口のconsume中に全体停止を発火する。
  calls = 0;
  const auto global_stop = Probe(*n, proof->resolution.update.len, [&] {
    if (++calls == 2) {
      monitor_.SignalSolutionFound();
    }
    return true;
  });
  EXPECT_EQ(global_stop.search_seed_hits, 0U);
  EXPECT_FALSE(global_stop.certificate);
  EXPECT_TRUE(global_stop.context_restored);
  EXPECT_NE(monitor_.StopReason() & kSolutionFound, 0U);
}

TEST_F(SearchCorePvLookupTest, PrivateProbeResumesWithSeedWithoutClearingGlobalStop) {
  ::TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Pr 1", NodeType::kOrNode};
  const auto proof = CompleteAndRetain(*n);
  ASSERT_TRUE(proof);
  tt_.Clear();
  // phase切替のnode課金をPositionとmonitorで実際に共有する。
  n->Pos().set_nodes(&nodes_);
  const auto rescued = Probe(*n, proof->resolution.update.len, kAlwaysTrue, 1);
  EXPECT_EQ(rescued.search_seed_hits, 1U);
  EXPECT_TRUE(rescued.certificate);
  EXPECT_TRUE(rescued.context_restored);
  // cold部分の局所上限を解除する直前に全体停止する。seedは返却しない。
  std::uint64_t calls = 0;
  const auto stopped = Probe(
      *n, proof->resolution.update.len,
      [&] {
        if (++calls == 3) {
          monitor_.SignalSolutionFound();
        }
        return true;
      },
      1);
  EXPECT_EQ(stopped.search_seed_hits, 0U);
  EXPECT_FALSE(stopped.certificate);
  EXPECT_TRUE(stopped.context_restored);
  EXPECT_NE(monitor_.StopReason() & kSolutionFound, 0U);
}

TEST_F(SearchCorePvLookupTest, PrivateSeedDoesNotOverrideAbsoluteSearchDepthBoundary) {
  for (const Depth depth : {kMaxDepthFromRoot - 2, kMaxDepthFromRoot - 1}) {
    Position pos;
    StateInfo state;
    pos.set("8k/7GR/9/9/9/9/9/9/K8 w - 1", &state, Threads[0]);
    auto n = std::make_unique<Node>(pos, NodeType::kAndNode, 33, depth);
    ASSERT_TRUE(n->Pos().in_check());
    ASSERT_EQ(MoveList<LEGAL_ALL>(n->Pos()).size(), 0U);
    const auto proof = ReadBoundedPvProofCertificate(
        *n, MateLen::Zero(), [](const Node&) -> std::optional<Move> { return MOVE_NONE; }, kAlwaysTrue);
    ASSERT_TRUE(proof);
    ASSERT_TRUE(Retain(*proof));
    tt_.Clear();
    const auto probe = Probe(*n, MateLen::Zero(), kAlwaysTrue);
    EXPECT_TRUE(probe.context_restored);
    if (depth == kMaxDepthFromRoot - 2) {
      EXPECT_EQ(probe.search_seed_hits, 1U);
      EXPECT_TRUE(probe.certificate);
    } else {
      EXPECT_EQ(probe.search_seed_hits, 0U);
      EXPECT_FALSE(probe.certificate);
      EXPECT_EQ(probe.result.Dn(), 0U);
      EXPECT_NE(probe.result.Pn(), 0U);
    }
  }
}

TEST_F(SearchCorePvLookupTest, ReusesDnFromInferiorHandEntryAtSuperiorPosition) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  current.Pos().steal_hand(LANCE);
  ::TestNode inferior{kBaseSfen, NodeType::kOrNode};
  tt_.Store(*inferior, tt::SearchResult::MakeUnknown(101, 102));

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->pn, kPnDnStep);
  EXPECT_EQ(lookup->dn, 102);
  EXPECT_FALSE(lookup->in_tt);
}

TEST_F(SearchCorePvLookupTest, ReusesPnFromSuperiorHandEntryAtInferiorPosition) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  ::TestNode superior{kBaseSfen, NodeType::kOrNode};
  superior.Pos().steal_hand(LANCE);
  tt_.Store(*superior, tt::SearchResult::MakeUnknown(201, 202));

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->pn, 201);
  EXPECT_EQ(lookup->dn, kPnDnStep);
  EXPECT_FALSE(lookup->in_tt);
}

TEST_F(SearchCorePvLookupTest, ReusesPnAndDnFromEqualHandEntry) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  tt_.Store(*current, tt::SearchResult::MakeUnknown(301, 302));

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->pn, 301);
  EXPECT_EQ(lookup->dn, 302);
  EXPECT_TRUE(lookup->in_tt);
}

TEST_F(SearchCorePvLookupTest, IgnoresIncomparableHandEntry) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  current.Pos().steal_hand(LANCE);
  ::TestNode incomparable{kBaseSfen, NodeType::kOrNode};
  incomparable.Pos().steal_hand(GOLD);
  tt_.Store(*incomparable, tt::SearchResult::MakeUnknown(401, 402));

  EXPECT_FALSE(Lookup(*current).has_value());

  // 比較できない持駒のエントリが残っていても、同一持駒のエントリだけから値が決まる。
  tt_.Store(*current, tt::SearchResult::MakeUnknown(501, 502));
  const auto lookup = Lookup(*current);
  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->pn, 501);
  EXPECT_EQ(lookup->dn, 502);
}

class SearchCorePvLookupStorageOrderTest : public SearchCorePvLookupTest, public testing::WithParamInterface<bool> {};

// 格納順に依存せず、劣位・優位の未解決エントリを集約する。
TEST_P(SearchCorePvLookupStorageOrderTest, AggregatesUnknownEntriesIndependentOfStorageOrder) {
  const bool inferior_first = GetParam();
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  current.Pos().steal_hand(LANCE);
  ::TestNode inferior{kBaseSfen, NodeType::kOrNode};
  ::TestNode superior{kBaseSfen, NodeType::kOrNode};
  superior.Pos().steal_hand(LANCE);
  superior.Pos().steal_hand(LANCE);
  if (inferior_first) {
    tt_.Store(*inferior, tt::SearchResult::MakeUnknown(101, 102));
    tt_.Store(*superior, tt::SearchResult::MakeUnknown(201, 202));
  } else {
    tt_.Store(*superior, tt::SearchResult::MakeUnknown(201, 202));
    tt_.Store(*inferior, tt::SearchResult::MakeUnknown(101, 102));
  }

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->pn, 201);
  EXPECT_EQ(lookup->dn, 102);
}

INSTANTIATE_TEST_SUITE_P(StorageOrder,
                         SearchCorePvLookupStorageOrderTest,
                         testing::Bool(),
                         [](const testing::TestParamInfo<bool>& info) {
                           return info.param ? "InferiorFirst" : "SuperiorFirst";
                         });

TEST_F(SearchCorePvLookupTest, PrefersSuperiorProvenOverInferiorDisprovenAndEqualUnknown) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  current.Pos().steal_hand(LANCE);
  ::TestNode inferior{kBaseSfen, NodeType::kOrNode};
  ::TestNode superior{kBaseSfen, NodeType::kOrNode};
  superior.Pos().steal_hand(LANCE);
  superior.Pos().steal_hand(LANCE);
  tt_.Store(*inferior, tt::SearchResult::MakeProven(inferior->OrHand(), MateLen{7}, 0));
  tt_.Store(*superior, tt::SearchResult::MakeDisproven(superior->OrHand(), MateLen{9}));
  tt_.Store(*current, tt::SearchResult::MakeUnknown(301, 302));

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->pn, 0);
  EXPECT_EQ(lookup->len, MateLen{7});
  EXPECT_EQ(lookup->hand, inferior->OrHand());
}

TEST_F(SearchCorePvLookupTest, EqualProvenUsesUnusedAsEffectiveUnused) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  tt_.Store(*current, tt::SearchResult::MakeProven(current->OrHand(), MateLen{7}, 1));

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->effective_unused, 1);
}

TEST_F(SearchCorePvLookupTest, GeneralResolveMateRecordAddsExtraHandToEffectiveUnused) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  const Hand proof_hand = current->OrHand();
  current.Pos().steal_hand(PAWN);
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(proof_hand, MateLen{7}, 0), false);

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->effective_unused, 1);
}

TEST_F(SearchCorePvLookupTest, PrefersShorterUnprotectedRecord) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  current.Pos().steal_hand(PAWN);
  const Hand current_hand = current->OrHand();
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{7}, 0), false);
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(current_hand, MateLen{9}, 0), true);

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->hand, HAND_ZERO);
  EXPECT_EQ(lookup->len, MateLen{7});
  EXPECT_FALSE(lookup->resolved);
}

TEST_F(SearchCorePvLookupTest, PrefersShorterProtectedRecord) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  current.Pos().steal_hand(PAWN);
  const Hand current_hand = current->OrHand();
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{7}, 0), true);
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(current_hand, MateLen{9}, 0), false);

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->hand, HAND_ZERO);
  EXPECT_EQ(lookup->len, MateLen{7});
  EXPECT_TRUE(lookup->resolved);
}

TEST_F(SearchCorePvLookupTest, PrefersSmallerEffectiveUnusedOverProtectedRecord) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  current.Pos().steal_hand(PAWN);
  const Hand current_hand = current->OrHand();
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{7}, 0), true);
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(current_hand, MateLen{7}, 1), false);

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->hand, current_hand);
  EXPECT_EQ(lookup->effective_unused, 1);
  EXPECT_FALSE(lookup->resolved);
}

TEST_F(SearchCorePvLookupTest, UsesProtectedAsFinalTieBreaker) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  current.Pos().steal_hand(PAWN);
  const Hand pawn_hand = MakeHand<PAWN>();
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{7}, 0), true);
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(pawn_hand, MateLen{7}, 1), false);

  const auto lookup = Lookup(*current);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->hand, HAND_ZERO);
  EXPECT_EQ(lookup->effective_unused, 2);
  EXPECT_TRUE(lookup->resolved);
}

TEST_F(SearchCorePvLookupTest, ProtectionBreaksEqualAndSuperTieEvenWhenNotReflected) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  const Hand current_hand = current->OrHand();
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{7}, 0), false);
  tt_.StoreProvenForPv(*current, tt::SearchResult::MakeProven(current_hand, MateLen{7}, 1), true);

  const auto lookup = Lookup(*current, false);

  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->hand, current_hand);
  EXPECT_EQ(lookup->len, MateLen{7});
  EXPECT_EQ(lookup->effective_unused, 1);
  EXPECT_FALSE(lookup->resolved);
}

TEST_F(SearchCorePvLookupTest, ResolveMateLookupKeepsNormalRecordOrder) {
  ::TestNode parent{kBaseSfen, NodeType::kOrNode};
  ASSERT_FALSE(parent.MovePicker().empty());
  const Move move = parent.MovePicker()[0];
  const Hand current_hand = parent->OrHandAfter(move);
  Hand superior_proof_hand = current_hand;
  sub_hand(superior_proof_hand, LANCE);

  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProvenForPv(*parent, tt::SearchResult::MakeProven(superior_proof_hand, MateLen{9}, 0), true);
    tt_.StoreProvenForPv(*parent, tt::SearchResult::MakeProven(current_hand, MateLen{7}, 0), false);
  }

  const auto lookup = LookupResolveMateAfter(*parent, move);
  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->hand, current_hand);
  EXPECT_EQ(lookup->len, MateLen{7});
  EXPECT_FALSE(lookup->resolved);
}

TEST_F(SearchCorePvLookupTest, ResolveMateLookupReflectsOnlyEqualHandProtection) {
  ::TestNode parent{kBaseSfen, NodeType::kOrNode};
  ASSERT_FALSE(parent.MovePicker().empty());
  const Move move = parent.MovePicker()[0];
  const Hand current_hand = parent->OrHandAfter(move);
  Hand superior_proof_hand = current_hand;
  sub_hand(superior_proof_hand, LANCE);

  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(superior_proof_hand, MateLen{7}, 0),
                       /*pv_chain_complete=*/false);
  }
  const auto super_lookup = LookupResolveMateAfter(*parent, move);
  ASSERT_TRUE(super_lookup.has_value());
  EXPECT_FALSE(super_lookup->resolved);

  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(current_hand, MateLen{7}, 0), false);
  }
  const auto incomplete_lookup = LookupResolveMateAfter(*parent, move);
  ASSERT_TRUE(incomplete_lookup.has_value());
  EXPECT_TRUE(incomplete_lookup->resolved);

  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(current_hand, MateLen{7}, 0), true);
  }
  const auto equal_lookup = LookupResolveMateAfter(*parent, move);
  ASSERT_TRUE(equal_lookup.has_value());
  EXPECT_EQ(equal_lookup->hand, current_hand);
  EXPECT_TRUE(equal_lookup->resolved);
}

// ShortenMateOr は劣等持駒の証明の保護を、同じ持駒の局面を縮めた印とみなさない(short1000 #729)。
TEST_F(SearchCorePvLookupTest, ExactProtectedProofAfterIgnoresInferiorHandProtection) {
  ::TestNode parent{kBaseSfen, NodeType::kOrNode};
  ASSERT_FALSE(parent.MovePicker().empty());
  const Move move = parent.MovePicker()[0];
  const Hand current_hand = parent->OrHandAfter(move);
  Hand inferior_proof_hand = current_hand;
  sub_hand(inferior_proof_hand, LANCE);

  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProvenForPv(*parent, tt::SearchResult::MakeProven(inferior_proof_hand, MateLen{7}, 0), true);
  }
  const auto lookup = LookupAfter(*parent, move);
  ASSERT_TRUE(lookup.has_value());
  EXPECT_TRUE(lookup->resolved);
  EXPECT_FALSE(HasExactProtectedAfter(*parent, move));

  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProvenForPv(*parent, tt::SearchResult::MakeProven(current_hand, MateLen{9}, 0), false);
  }
  EXPECT_FALSE(HasExactProtectedAfter(*parent, move));

  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProvenForPv(*parent, tt::SearchResult::MakeProven(current_hand, MateLen{9}, 0), true);
  }
  EXPECT_TRUE(HasExactProtectedAfter(*parent, move));

  tt_.AdvanceProtectionGeneration();
  EXPECT_FALSE(HasExactProtectedAfter(*parent, move));
}

TEST_F(SearchCorePvLookupTest, ResolveMateLookupReconstructsShorterProposalBeforeLongerCompleteEntry) {
  ::TestNode parent{kBaseSfen, NodeType::kOrNode};
  ASSERT_FALSE(parent.MovePicker().empty());
  const Move move = parent.MovePicker()[0];
  const Hand current_hand = parent->OrHandAfter(move);

  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(current_hand, MateLen{5}, 0),
                       /*pv_chain_complete=*/false);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{9}, 1),
                       /*pv_chain_complete=*/true);
  }

  const auto lookup = LookupResolveMateAfter(*parent, move);
  ASSERT_TRUE(lookup.has_value());
  EXPECT_EQ(lookup->hand, current_hand);
  EXPECT_EQ(lookup->len, MateLen{5});
  EXPECT_EQ(lookup->unused, 0);
  EXPECT_FALSE(lookup->resolved);

  const auto move_scope = parent->DoMoveScoped(move);
  EXPECT_FALSE(LookupComplete(*parent, MateLen{5}).has_value());
  const auto completed_fallback = LookupComplete(*parent, MateLen{9});
  ASSERT_TRUE(completed_fallback);
  EXPECT_TRUE(completed_fallback->resolved);
}

TEST_F(SearchCorePvLookupTest, EqualLengthIncompleteProposalWithFewerUnusedReconstructsBeforeCompleteEntry) {
  ::TestNode parent{kBaseSfen, NodeType::kOrNode};
  ASSERT_FALSE(parent.MovePicker().empty());
  const Move move = parent.MovePicker()[0];
  const Hand current_hand = parent->OrHandAfter(move);
  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(current_hand, MateLen{5}, 0), false);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{5}, 1), true);
  }
  // 同手数でも駒余りが少ない未完成候補を ComparePvCandidate で優先し、全再構築へ渡す。
  const auto lookup = LookupResolveMateAfter(*parent, move);
  ASSERT_TRUE(lookup);
  EXPECT_EQ(lookup->len, MateLen{5});
  EXPECT_EQ(lookup->hand, current_hand);
  EXPECT_EQ(lookup->unused, 0);
  EXPECT_FALSE(lookup->resolved);
}

TEST_F(SearchCorePvLookupTest, EqualLengthIncompleteProposalWithMoreUnusedKeepsCompletedFallback) {
  ::TestNode parent{kBaseSfen, NodeType::kOrNode};
  ASSERT_FALSE(parent.MovePicker().empty());
  const Move move = parent.MovePicker()[0];
  const Hand current_hand = parent->OrHandAfter(move);
  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(current_hand, MateLen{5}, 1), false);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{5}, 0), true);
  }
  const auto lookup = LookupResolveMateAfter(*parent, move);
  ASSERT_TRUE(lookup);
  EXPECT_EQ(lookup->len, MateLen{5});
  EXPECT_EQ(lookup->hand, HAND_ZERO);
  EXPECT_TRUE(lookup->resolved);
}

TEST_F(SearchCorePvLookupTest, StoppedReconstructDoesNotCompleteShorterProposal) {
  ::TestNode parent{kBaseSfen, NodeType::kOrNode};
  ASSERT_FALSE(parent.MovePicker().empty());
  const Move move = parent.MovePicker()[0];
  const Hand current_hand = parent->OrHandAfter(move);
  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(current_hand, MateLen{5}, 0), false);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{9}, 1), true);
  }
  const auto proposal = LookupResolveMateAfter(*parent, move);
  ASSERT_TRUE(proposal);
  ASSERT_EQ(proposal->len, MateLen{5});
  ASSERT_FALSE(proposal->resolved);
  stop_.store(true);
  ASSERT_TRUE(monitor_.ShouldStop(0, /*force_check=*/true));
  EXPECT_FALSE(core_.ConstructPv(*parent, {MateLen{10}}));
  const auto move_scope = parent->DoMoveScoped(move);
  EXPECT_FALSE(LookupComplete(*parent, MateLen{5}));
  const auto completed_fallback = LookupComplete(*parent, MateLen{9});
  ASSERT_TRUE(completed_fallback);
  EXPECT_TRUE(completed_fallback->resolved);
}

TEST_F(SearchCorePvLookupTest, IncompatibleShorterProposalDoesNotHideCompletedFallback) {
  ::TestNode parent{kBaseSfen, NodeType::kOrNode};
  ASSERT_FALSE(parent.MovePicker().empty());
  const Move move = parent.MovePicker()[0];
  const Hand current_hand = parent->OrHandAfter(move);
  ASSERT_EQ(hand_count(current_hand, ROOK), 0);
  Hand unavailable = current_hand;
  add_hand(unavailable, ROOK);
  {
    const auto move_scope = parent->DoMoveScoped(move);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(unavailable, MateLen{3}, 0), false);
    tt_.StoreProtected(*parent, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{9}, 1), true);
  }
  const auto lookup = LookupResolveMateAfter(*parent, move);
  ASSERT_TRUE(lookup);
  EXPECT_EQ(lookup->len, MateLen{9});
  EXPECT_EQ(lookup->hand, HAND_ZERO);
  EXPECT_TRUE(lookup->resolved);
}

TEST_F(SearchCorePvLookupTest, CompleteLookupSupportsExactAndWithinLength) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  const Hand exact_hand = current->OrHand();
  Hand superior_proof_hand = exact_hand;
  sub_hand(superior_proof_hand, LANCE);

  tt_.StoreProtected(*current, tt::SearchResult::MakeProven(superior_proof_hand, MateLen{5}, 0), true);
  tt_.StoreProtected(*current, tt::SearchResult::MakeProven(exact_hand, MateLen{3}, 0), false);

  const auto regular = Lookup(*current);
  ASSERT_TRUE(regular.has_value());
  EXPECT_EQ(regular->len, MateLen{3});

  tt_.AdvanceProtectionGeneration();
  const auto complete = LookupComplete(*current, MateLen{5});
  ASSERT_TRUE(complete.has_value());
  EXPECT_EQ(complete->hand, superior_proof_hand);
  EXPECT_EQ(complete->len, MateLen{5});
  EXPECT_TRUE(complete->resolved);
  EXPECT_FALSE(LookupComplete(*current, MateLen{7}).has_value());
  const auto within = LookupComplete(*current, MateLen{7}, false);
  ASSERT_TRUE(within.has_value());
  EXPECT_EQ(within->len, MateLen{5});
  EXPECT_FALSE(LookupComplete(*current, MateLen{3}).has_value());
}

TEST_F(SearchCorePvLookupTest, ClearPvChainCompleteClearsOnlyExactMatchingEntry) {
  ::TestNode current{kBaseSfen, NodeType::kOrNode};
  const Hand exact_hand = current->OrHand();
  Hand superior_proof_hand = exact_hand;
  sub_hand(superior_proof_hand, LANCE);

  tt_.StoreProtected(*current, tt::SearchResult::MakeProven(superior_proof_hand, MateLen{5}, 0), true);
  tt_.StoreProtected(*current, tt::SearchResult::MakeProven(exact_hand, MateLen{7}, 1), true);

  EXPECT_FALSE(tt_.ClearPvChainComplete(*current, superior_proof_hand, MateLen{7}, 0));
  EXPECT_FALSE(tt_.ClearPvChainComplete(*current, superior_proof_hand, MateLen{5}, 1));
  EXPECT_TRUE(tt_.ClearPvChainComplete(*current, superior_proof_hand, MateLen{5}, 0));
  EXPECT_FALSE(tt_.ClearPvChainComplete(*current, superior_proof_hand, MateLen{5}, 0));

  // クリア対象のエントリは完成印だけ落ち、詰み証明の値と別持駒の完成鎖は残る。
  const auto regular = Lookup(*current);
  ASSERT_TRUE(regular.has_value());
  EXPECT_EQ(regular->hand, superior_proof_hand);
  EXPECT_EQ(regular->len, MateLen{5});

  const auto remaining_complete = LookupComplete(*current, MateLen{9}, false);
  ASSERT_TRUE(remaining_complete.has_value());
  EXPECT_EQ(remaining_complete->hand, exact_hand);
  EXPECT_EQ(remaining_complete->len, MateLen{7});
  EXPECT_EQ(remaining_complete->unused, 1);
}

}  // namespace
}  // namespace komori::search
