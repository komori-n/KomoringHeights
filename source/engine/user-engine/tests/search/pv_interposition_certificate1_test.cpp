#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "search/pv_interposition_certificate_fixture.hpp"

namespace komori::search {
TEST_F(PvInterpositionCertificateTest, FixedCaptureBoundUsesTheSameNativeWitnessAndKeepsUnknown) {
  const auto row = VirtualRow();
  ASSERT_NE(row, evidence_.candidates.end());
  ASSERT_TRUE(row->virtual_capture->native_proof);
  const auto bound = detail::FixedCaptureInterpositionBranchUpper(*row);
  ASSERT_TRUE(bound);
  EXPECT_EQ(*bound, row->virtual_capture->native_proof->Update().len + 2);
  EXPECT_LE(*bound, evidence_.valid_len + 3);
  auto missing = *row;
  missing.virtual_capture->native_proof.reset();
  EXPECT_FALSE(detail::FixedCaptureInterpositionBranchUpper(missing));
  missing = *row;
  missing.virtual_capture->capture = MOVE_NONE;
  EXPECT_FALSE(detail::FixedCaptureInterpositionBranchUpper(missing));
}

TEST_F(PvInterpositionCertificateTest, FixedCaptureBoundUsesOnlyNativeRuleRootedAtTheSameNativeWitness) {
  const auto row = VirtualRow();
  ASSERT_NE(row, evidence_.candidates.end());
  ASSERT_TRUE(row->virtual_capture->native_proof);
  // fixtureのnative Hは0なので、数値規則だけを見るためにHを伸ばした写しを使う。
  auto native = std::make_shared<PvProofCertificateNode>(*row->virtual_capture->native_proof);
  MutatePvCompletedUpdateForTest(*native, [](auto& value) { value.len = MateLen{6}; });
  auto shorter = *row;
  shorter.virtual_capture->native_proof = native;
  ASSERT_EQ(detail::FixedCaptureInterpositionBranchUpper(shorter), std::optional{MateLen{8}});
  auto rule = std::make_shared<PvRuleProofNode>();
  rule->actual_root = native;
  rule->rule_upper = native->Update().len - 2;
  shorter.virtual_capture->native_rule_proof = rule;
  EXPECT_EQ(detail::FixedCaptureInterpositionBranchUpper(shorter), std::optional{rule->rule_upper + 2});
  // 別根のRは数値が短くても使わない。
  auto foreign = std::make_shared<PvRuleProofNode>(*rule);
  foreign->actual_root = std::make_shared<PvProofCertificateNode>(*native);
  shorter.virtual_capture->native_rule_proof = foreign;
  EXPECT_EQ(detail::FixedCaptureInterpositionBranchUpper(shorter), std::optional{MateLen{8}});
}

TEST_F(PvInterpositionCertificateTest, NativeRulePassesBatchAndRejectsWrongRule) {
  auto batch = evidence_;
  std::size_t index = batch.candidates.size();
  for (std::size_t i = 0; i < batch.candidates.size(); ++i) {
    auto& capture = batch.candidates[i].virtual_capture;
    if (!capture || !capture->native_proof) {
      continue;
    }
    auto rule = std::make_shared<PvRuleProofNode>();
    rule->actual_root = capture->native_proof;
    rule->rule_upper = capture->native_proof->Update().len;
    capture->native_rule_proof = rule;
    index = std::min(index, i);
  }
  ASSERT_LT(index, batch.candidates.size());
  PvInterpositionVerificationStatus status;
  ASSERT_TRUE(VerifyBatchViaRuleProof(*n_, batch, kAlwaysTrue, &status)) << status.reason;
  const auto reject = [&](const std::shared_ptr<PvRuleProofNode>& damaged, const char* reason) {
    auto rejected_batch = batch;
    rejected_batch.candidates[index].virtual_capture->native_rule_proof = damaged;
    PvInterpositionVerificationStatus rejected;
    EXPECT_FALSE(VerifyBatchViaRuleProof(*n_, rejected_batch, kAlwaysTrue, &rejected));
    EXPECT_STREQ(rejected.reason, reason);
  };
  const auto& valid = batch.candidates[index].virtual_capture->native_rule_proof;
  auto damaged = std::make_shared<PvRuleProofNode>(*valid);
  damaged->rule_upper = damaged->rule_upper + 1;
  reject(damaged, "virtual_native_rule_reference");
  damaged = std::make_shared<PvRuleProofNode>(*valid);
  damaged->actual_root = std::make_shared<PvProofCertificateNode>(*valid->actual_root);
  reject(damaged, "virtual_native_rule_reference");
}

TEST_F(PvInterpositionCertificateTest, TighterActualTieRequiresEqualRuleRankAndMatchingChildren) {
  auto root = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  ASSERT_GE(root->Children().size(), 2U);
  auto first = std::make_shared<PvProofCertificateNode>(*root->Children()[0].second);
  auto second = std::make_shared<PvProofCertificateNode>(*root->Children()[1].second);
  MutatePvCompletedUpdateForTest(*first, [&](auto& value) { value.len = MateLen{3}; });
  MutatePvCompletedUpdateForTest(*second, [&](auto& value) { value.len = MateLen{1}; });
  MutatePvProofChildrenForTest(*root, [&](auto& children) {
    children[0].second = first;
    children[1].second = second;
  });
  std::vector<std::shared_ptr<PvRuleProofNode>> rules;
  for (std::size_t i = 0; i < root->Children().size(); ++i) {
    auto rule = std::make_shared<PvRuleProofNode>();
    rule->actual_root = root->Children()[i].second;
    rule->rule_upper = MateLen{1};
    rule->projection = MateResolution{};
    rule->projection->update.effective_unused = i < 2 ? 0 : 1;
    rules.push_back(std::move(rule));
  }
  const auto choice = SelectTighterActualPvTie(root, rules);
  ASSERT_TRUE(choice);
  EXPECT_EQ(*choice, root->Children()[1].first);
  rules[1]->projection->update.effective_unused = 1;  // 余駒順位を変えてまで実長を優先しない。
  EXPECT_FALSE(SelectTighterActualPvTie(root, rules));
  rules[1]->projection->update.effective_unused = 0;
  rules[1]->rule_upper = MateLen::Zero();  // 規則上界の短い防御は同順位でない。
  EXPECT_FALSE(SelectTighterActualPvTie(root, rules));
  rules[1]->rule_upper = MateLen{1};
  rules[1]->actual_root = rules[0]->actual_root;  // 別の実辺に属する証拠は使わない。
  EXPECT_FALSE(SelectTighterActualPvTie(root, rules));
  rules[1]->actual_root = root->Children()[1].second;
  rules[1]->projection.reset();
  EXPECT_FALSE(SelectTighterActualPvTie(root, rules));
  rules[1]->projection = MateResolution{};
  rules[1]->projection->update.effective_unused = 0;
  MutatePvCompletedUpdateForTest(*second, [&](auto& value) { value.len = MateLen{2}; });
  EXPECT_FALSE(SelectTighterActualPvTie(root, rules));  // 差が小さいだけのsoft候補は優先しない。
  MutatePvCompletedUpdateForTest(*second, [&](auto& value) { value.len = MateLen{1}; });
  ASSERT_GE(rules.size(), 3U);
  rules[2]->projection->update.effective_unused = 0;
  EXPECT_FALSE(SelectTighterActualPvTie(root, rules));  // 実長一致が複数なら既存順を維持する。
}

TEST_F(PvInterpositionCertificateTest, GoalWithinActualKeepsAllResponsesAndVerifiesNonterminalProjection) {
  const auto before = detail::InterpositionProofContext(*n_);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  unsigned virtual_calls = 0;
  const PvVirtualProofProvider no_virtual = [&](Node&, Move, Move, const auto&,
                                                MateLen) -> std::optional<PvVirtualCaptureEvidence> {
    ++virtual_calls;
    return std::nullopt;
  };
  const auto proof = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, status, 128, no_virtual,
                                             {}, evidence_.actual_root->Update().len, {}, kPvProofReadDepthLimit, true);
  ASSERT_TRUE(proof) << status.reason;
  EXPECT_EQ(proof->kind, PvRuleProofKind::kActual);
  EXPECT_EQ(proof->rule_upper, evidence_.actual_root->Update().len);
  EXPECT_EQ(coverage.fallback_actual, evidence_.actual_root->NodeCount());
  EXPECT_EQ(virtual_calls, 0U);
  ASSERT_TRUE(proof->projection);
  EXPECT_EQ(VerifyPvRuleProof(*n_, proof, kAlwaysTrue), std::optional{proof->rule_upper});
  auto damaged = std::make_shared<PvRuleProofNode>(*proof);
  damaged->projection->update.len = damaged->projection->update.len + 1;
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_projection");
  EXPECT_EQ(detail::InterpositionProofContext(*n_), before);
}

TEST_F(PvInterpositionCertificateTest, CompletedOwnerComposesOrAndOrAndReadsOnlyMissingSiblings) {
  CertifiedRepairState state;
  WalkToOwnerLeaf();
  PvCompletedOwnerStatus status;
  auto owner = ReadOwner(state, MateLen::Zero(), status);
  ASSERT_TRUE(owner) << status.reason;
  ASSERT_TRUE(state.RetainCompletedOwner(*n_, owner, kAlwaysTrue));
  const auto original_leaf = owner;
  std::uint64_t missing = 0, hits = 0;
  const auto provider = [&](Node& child, MateLen cap) {
    auto held = state.FindCompletedOwner(child, cap);
    if (held) {
      ++hits;
      return held;
    }
    ++missing;
    PvCompletedOwnerStatus acquired;
    auto fresh = ReadCompletedOwnerProof(
        child, state.receipt_session, cap, [&](const Node& node) { return CompletedOwnerGuide(node); }, kAlwaysTrue,
        acquired, 256);
    if (fresh) {
      EXPECT_TRUE(state.RetainCompletedOwner(child, fresh, kAlwaysTrue));
    }
    return fresh;
  };
  for (unsigned step = 0; step < 3; ++step) {
    n_->UndoMove();
    const auto before = n_->Pos().sfen();
    const auto path = n_->GetPathKey();
    const auto repetitions = n_->RepetitionSnapshot();
    const auto expected_type = step == 1 ? NodeType::kAndNode : NodeType::kOrNode;
    ASSERT_EQ(n_->GetNodeType(), expected_type);
    const auto legal = MoveList<LEGAL_ALL>{n_->Pos()}.size();
    const auto missing_before = missing;
    const auto hits_before = hits;
    owner = ComposeCompletedOwnerOneStep(
        *n_, state.receipt_session, MateLen{8}, [&](const Node& node) { return CompletedOwnerGuide(node); }, provider,
        kAlwaysTrue, status, 256);
    ASSERT_TRUE(owner) << status.reason;
    EXPECT_EQ(status.new_parent_reads, 1U);
    EXPECT_EQ(hits - hits_before, 1U);
    EXPECT_EQ(missing - missing_before, step == 1 ? legal - 1 : 0U);
    EXPECT_EQ(owner->Rule()->kind, step == 1 ? PvRuleProofKind::kAndAll : PvRuleProofKind::kOr);
    EXPECT_EQ(owner->Actual().resolution.update.len, MateLen{step + 1});
    EXPECT_EQ(owner->Rule()->rule_upper, owner->Actual().resolution.update.len);
    EXPECT_EQ(owner->Actual().root->NodeCount(), 1 + status.reused_logical_nodes);
    EXPECT_EQ(n_->Pos().sfen(), before);
    EXPECT_EQ(n_->GetPathKey(), path);
    EXPECT_TRUE(n_->HasRepetitionSnapshot(repetitions));
    ASSERT_TRUE(state.RetainCompletedOwner(*n_, owner, kAlwaysTrue));
    EXPECT_EQ(VerifyActualViaRuleProof(*n_, owner->Actual().root),
              std::optional{owner->Actual().resolution.update.len});
    EXPECT_EQ(VerifyPvRuleProof(*n_, owner->Rule(), kAlwaysTrue), std::optional{owner->Rule()->rule_upper});
  }
  EXPECT_EQ(owner->Actual().root->NodeCount(), parent_actual_->NodeCount());
  EXPECT_EQ(original_leaf->Rule()->rule_upper, MateLen::Zero());
}

TEST_F(PvInterpositionCertificateTest, CompletedOwnerRequiresExactSessionNodePrefixHandsAndDefaultHistory) {
  CertifiedRepairState state;
  PvCompletedOwnerStatus status;
  const auto owner = ReadOwner(state, MateLen{3}, status);
  ASSERT_TRUE(owner) << status.reason;
  EXPECT_TRUE(owner->Matches(*n_, state.receipt_session));
  CertifiedRepairState other_session;
  EXPECT_FALSE(owner->Matches(*n_, other_session.receipt_session));
  Node other_node{n_->Pos(), n_->GetNodeType(), n_->GetPathKey(), n_->GetDepth()};
  EXPECT_FALSE(owner->Matches(other_node, state.receipt_session));
  const auto before_hand = n_.Pos().sfen();
  n_.Pos().give_hand(GOLD);
  ASSERT_NE(n_.Pos().sfen(), before_hand);
  EXPECT_FALSE(owner->Matches(*n_, state.receipt_session));
  n_.Pos().steal_hand(GOLD);
  EXPECT_TRUE(owner->Matches(*n_, state.receipt_session));
  const auto move = evidence_.actual_root->Selected();
  n_->DoMove<kSkipRepetitionJudge>(move);
  EXPECT_FALSE(n_->HasOnlyDefaultHistory());
  EXPECT_FALSE(owner->Matches(*n_, state.receipt_session));
  EXPECT_FALSE(ReadOwner(state, MateLen{3}, status));
  n_->UndoMove<kSkipRepetitionJudge>();
  EXPECT_TRUE(n_->HasOnlyDefaultHistory());
  EXPECT_TRUE(owner->Matches(*n_, state.receipt_session));
  {
    PvRuleReplayActivity additional_dependency;
    EXPECT_FALSE(owner->Matches(*n_, state.receipt_session));
    EXPECT_FALSE(ReadOwner(state, MateLen{3}, status));
  }
  EXPECT_TRUE(owner->Matches(*n_, state.receipt_session));
}

TEST_F(PvInterpositionCertificateTest, CompletedOwnerDoesNotSealVerifiedMutableProposalsOrMissingAndSibling) {
  CertifiedRepairState state;
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verified;
  const auto produced = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, verified);
  ASSERT_TRUE(produced);
  auto proposal = std::make_shared<PvRuleProofNode>(*produced);
  ASSERT_TRUE(VerifyPvRuleProof(*n_, proposal, kAlwaysTrue));
  ASSERT_TRUE(state.RetainRule(*n_, proposal, kAlwaysTrue));
  EXPECT_FALSE(state.FindCompletedOwner(*n_, MateLen{8}));
  const auto expected = evidence_.actual_root->Selected();
  unsigned provider_calls = 0;
  PvCompletedOwnerStatus status;
  const auto parent = ComposeCompletedOwnerOneStep(
      *n_, state.receipt_session, MateLen{8}, [&](const Node& node) { return CompletedOwnerGuide(node); },
      [&](Node& child, MateLen cap) {
        ++provider_calls;
        if (n_->MovesFromStart().back() != expected) {
          return std::shared_ptr<const PvCompletedOwnerReceipt>{};
        }
        PvCompletedOwnerStatus acquired;
        return ReadCompletedOwnerProof(
            child, state.receipt_session, cap, [&](const Node& node) { return CompletedOwnerGuide(node); }, kAlwaysTrue,
            acquired, 256);
      },
      kAlwaysTrue, status, 256);
  EXPECT_FALSE(parent);
  EXPECT_GT(provider_calls, 0U);
  EXPECT_STREQ(status.reason, "child_owner_history");
}

TEST_F(PvInterpositionCertificateTest, CompletedOwnerHonorsDepthLogicalStopReadLatchAndMemory) {
  CertifiedRepairState state;
  WalkToOwnerLeaf();
  PvCompletedOwnerStatus status;
  const auto leaf = ReadOwner(state, MateLen::Zero(), status);
  ASSERT_TRUE(leaf);
  n_->UndoMove();
  const auto guide = [&](const Node& node) { return CompletedOwnerGuide(node); };
  const auto provider = [&](Node&, MateLen) { return leaf; };
  const auto before = n_->Pos().sfen();
  EXPECT_FALSE(
      ComposeCompletedOwnerOneStep(*n_, state.receipt_session, MateLen{2}, guide, provider, kAlwaysTrue, status, 1));
  EXPECT_STREQ(status.reason, "node_cap");
  EXPECT_FALSE(ComposeCompletedOwnerOneStep(*n_, state.receipt_session, MateLen{2}, guide, provider, kAlwaysTrue,
                                            status, 256, 1));
  EXPECT_STREQ(status.reason, "depth_cap");
  EXPECT_FALSE(
      ComposeCompletedOwnerOneStep(*n_, state.receipt_session, MateLen{2}, guide, provider, kAlwaysFalse, status, 256));
  EXPECT_STREQ(status.reason, "stop");
  unsigned final_calls = 0;
  const auto complete = ComposeCompletedOwnerOneStep(
      *n_, state.receipt_session, MateLen{2}, guide, provider,
      [&] {
        ++final_calls;
        return true;
      },
      status, 256);
  ASSERT_TRUE(complete);
  unsigned calls = 0;
  EXPECT_FALSE(ComposeCompletedOwnerOneStep(
      *n_, state.receipt_session, MateLen{2}, guide, provider, [&] { return ++calls < final_calls; }, status, 256));
  EXPECT_STREQ(status.reason, "stop");
  {
    PvWorkBudget::ReadScope scope{kAlwaysFalse};
    EXPECT_FALSE(PvWorkBudget::ReadScope::Consume());
    EXPECT_FALSE(ComposeCompletedOwnerOneStep(*n_, state.receipt_session, MateLen{2}, guide, provider, kAlwaysTrue,
                                              status, 256));
    EXPECT_STREQ(status.reason, "shared_read_cap");
  }
  {
    auto memory = std::make_shared<PvMemoryBudget>(1);
    PvMemoryBudgetScope scope{memory, 0};
    EXPECT_FALSE(ComposeCompletedOwnerOneStep(*n_, state.receipt_session, MateLen{2}, guide, provider, kAlwaysTrue,
                                              status, 256));
    EXPECT_TRUE(memory->Hit());
    EXPECT_STREQ(status.reason, "memory_cap");
  }
  EXPECT_EQ(n_->Pos().sfen(), before);
  EXPECT_EQ(VerifyPvRuleProof(*n_, complete->Rule(), kAlwaysTrue), std::optional{MateLen{1}});
}

TEST_F(PvInterpositionCertificateTest, CompletedOwnerKeepsTheAbsoluteDepthBoundary) {
  CertifiedRepairState state;
  WalkToOwnerLeaf();
  n_->UndoMove();
  const auto finish = CompletedOwnerGuide(*n_);
  ASSERT_TRUE(finish);
  const auto guide = [&](const Node&) { return finish; };
  PvCompletedOwnerStatus status;
  {
    Node deep{n_->Pos(), NodeType::kOrNode, n_->GetPathKey(), kMaxDepthFromRoot - 2};
    deep.DoMove(*finish);
    const auto leaf =
        ReadCompletedOwnerProof(deep, state.receipt_session, MateLen::Zero(), guide, kAlwaysTrue, status, 256, 2);
    ASSERT_TRUE(leaf) << status.reason;
    EXPECT_EQ(leaf->MaxDepth(), kMaxDepthFromRoot - 1);
    deep.UndoMove();
    const auto parent = ComposeCompletedOwnerOneStep(
        deep, state.receipt_session, MateLen{1}, guide, [&](Node&, MateLen) { return leaf; }, kAlwaysTrue, status, 256,
        2);
    ASSERT_TRUE(parent) << status.reason;
    EXPECT_EQ(parent->MaxDepth(), kMaxDepthFromRoot - 1);
    EXPECT_TRUE(VerifyPvRuleProof(deep, parent->Rule(), kAlwaysTrue));
  }
  {
    Node too_deep{n_->Pos(), NodeType::kOrNode, n_->GetPathKey(), kMaxDepthFromRoot - 1};
    EXPECT_FALSE(
        ReadCompletedOwnerProof(too_deep, state.receipt_session, MateLen{1}, guide, kAlwaysTrue, status, 256, 2));
    EXPECT_STREQ(status.reason, "depth_cap");
  }
}

TEST_F(PvInterpositionCertificateTest, NativeSkippedRootBoundarySealsOnlyTheExactModePrefix) {
  Position position;
  StateInfo state_info;
  position.set("3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", &state_info, Threads[0]);
  Node live{position, NodeType::kOrNode};
  const auto attack = parent_actual_->Selected();
  live.DoMove<kSkipRepetitionJudge>(attack);
  EXPECT_FALSE(live.HasOnlyDefaultHistory());
  EXPECT_TRUE(live.HasReceiptSupportedHistory());
  EXPECT_EQ(live.RepetitionModesFromStart(), (std::vector<std::uint8_t>{1}));
  const auto physical_guide = [&](const Node& node) -> std::optional<Move> {
    std::vector<PvNodePtr<const PvProofCertificateNode>> pending{parent_actual_};
    while (!pending.empty()) {
      const auto proof = pending.back();
      pending.pop_back();
      if (proof->Context()[0] == node.BoardKey() && proof->Context()[2] == static_cast<std::uint64_t>(node.OrHand()) &&
          proof->Context()[3] == static_cast<std::uint64_t>(node.AndHand()) &&
          proof->Context()[5] == static_cast<std::uint64_t>(node.GetNodeType())) {
        return proof->Selected() == MOVE_NONE ? std::nullopt : std::optional{proof->Selected()};
      }
      for (const auto& edge : proof->Children()) {
        pending.push_back(edge.second);
      }
    }
    return std::nullopt;
  };
  CertifiedRepairState state;
  PvCompletedOwnerStatus status;
  const auto owner =
      ReadCompletedOwnerProof(live, state.receipt_session, MateLen{8}, physical_guide, kAlwaysTrue, status, 256);
  ASSERT_TRUE(owner) << status.reason;
  EXPECT_TRUE(owner->Matches(live, state.receipt_session));
  EXPECT_TRUE(VerifyPvRuleProof(live, owner->Rule(), kAlwaysTrue));
  const auto same_board = live.Pos().sfen();
  live.UndoMove<kSkipRepetitionJudge>();
  live.DoMove(attack);
  EXPECT_EQ(live.Pos().sfen(), same_board);
  EXPECT_TRUE(live.HasReceiptSupportedHistory());
  EXPECT_EQ(live.RepetitionModesFromStart(), (std::vector<std::uint8_t>{0}));
  EXPECT_FALSE(owner->Matches(live, state.receipt_session));
  live.UndoMove();
  live.DoMove<kSkipRepetitionJudge>(attack);
  EXPECT_TRUE(owner->Matches(live, state.receipt_session));
  const auto defense = physical_guide(live);
  ASSERT_TRUE(defense);
  live.DoMove<kSkipRepetitionJudge>(*defense);
  EXPECT_FALSE(live.HasReceiptSupportedHistory());
  EXPECT_FALSE(owner->Matches(live, state.receipt_session));
  EXPECT_FALSE(
      ReadCompletedOwnerProof(live, state.receipt_session, MateLen{8}, physical_guide, kAlwaysTrue, status, 256));
  live.UndoMove<kSkipRepetitionJudge>();
  EXPECT_TRUE(owner->Matches(live, state.receipt_session));
  live.UndoMove<kSkipRepetitionJudge>();
}

TEST_F(PvInterpositionCertificateTest, CompletedParentHSurvivesRStopAndMemoryFailureWithFreshReservation) {
  CertifiedRepairState state;
  WalkToOwnerLeaf();
  PvCompletedOwnerStatus status;
  const auto leaf = ReadOwner(state, MateLen::Zero(), status);
  ASSERT_TRUE(leaf);
  n_->UndoMove();
  const auto guide = [&](const Node& node) { return CompletedOwnerGuide(node); };
  const auto provider = [&](Node&, MateLen) { return leaf; };
  const auto stopped = ComposeCompletedOwnerOneStep(
      *n_, state.receipt_session, MateLen{2}, guide, provider, [&] { return !status.completed_h; }, status, 256);
  EXPECT_FALSE(stopped);
  EXPECT_STREQ(status.reason, "stop");
  ASSERT_TRUE(status.completed_h);
  EXPECT_EQ(status.fresh_h_nodes, 1U);
  EXPECT_TRUE(state.Retain(*status.completed_h));
  const auto verified_before = VerifyActualViaRuleProof(*n_, status.completed_h->root);
  ASSERT_TRUE(verified_before);
  EXPECT_LE(*verified_before, MateLen{2});
  EXPECT_FALSE(state.FindCompletedOwner(*n_, MateLen{2}));
  {
    auto memory = std::make_shared<PvMemoryBudget>(1024 * 1024);
    PvMemoryBudgetScope scope{memory, 0};
    std::uint64_t reserved = 0;
    const auto rejected = ComposeCompletedOwnerOneStep(
        *n_, state.receipt_session, MateLen{2}, guide, provider,
        [&] {
          if (status.completed_h && !reserved) {
            reserved = memory->Remaining();
            EXPECT_TRUE(memory->Reserve(reserved));
          }
          return true;
        },
        status, 256);
    EXPECT_FALSE(rejected);
    EXPECT_STREQ(status.reason, "memory_cap");
    ASSERT_TRUE(status.completed_h);
    EXPECT_EQ(status.fresh_h_nodes, 1U);
    memory->Release(reserved);
  }
  const auto verified_after = VerifyActualViaRuleProof(*n_, status.completed_h->root);
  ASSERT_TRUE(verified_after);
  EXPECT_LE(*verified_after, MateLen{2});
}

TEST_F(PvInterpositionCertificateTest, CompletedParentHRequiresOneSharedFreshReservation) {
  CertifiedRepairState state;
  WalkToOwnerLeaf();
  PvCompletedOwnerStatus status;
  const auto leaf = ReadOwner(state, MateLen::Zero(), status);
  ASSERT_TRUE(leaf);
  n_->UndoMove();
  const auto guide = [&](const Node& node) { return CompletedOwnerGuide(node); };
  const auto provider = [&](Node&, MateLen) { return leaf; };
  for (std::uint64_t limit : {0U, 1U}) {
    std::uint64_t fresh = 0;
    PvWorkBudget::FreshHScope reservation{limit, fresh};
    const auto parent =
        ComposeCompletedOwnerOneStep(*n_, state.receipt_session, MateLen{2}, guide, provider, kAlwaysTrue, status, 256);
    EXPECT_EQ(fresh, limit);
    EXPECT_EQ(status.fresh_h_nodes, limit);
    EXPECT_EQ(PvWorkBudget::FreshHScope::Remaining(), 0U);
    if (!limit) {
      EXPECT_FALSE(parent);
      EXPECT_FALSE(status.completed_h);
      EXPECT_STREQ(status.reason, "fresh_node_cap");
    } else {
      ASSERT_TRUE(parent) << status.reason;
      EXPECT_GT(parent->Actual().root->NodeCount(), fresh);  // 再利用graphの論理容量はfresh枠と分離する。
      EXPECT_TRUE(VerifyPvRuleProof(*n_, parent->Rule(), kAlwaysTrue));
    }
  }
}

TEST_F(PvInterpositionCertificateTest, CompletedParentAccountsMovedChildrenAndReleasesTheLastOwner) {
  CertifiedRepairState state;
  WalkToOwnerLeaf();
  PvCompletedOwnerStatus leaf_status;
  auto leaf = ReadOwner(state, MateLen::Zero(), leaf_status);
  ASSERT_TRUE(leaf) << leaf_status.reason;
  n_->UndoMove();
  const auto guide = [&](const Node& node) { return CompletedOwnerGuide(node); };
  const auto provider = [&](Node&, MateLen) { return leaf; };
  const auto budget = std::make_shared<PvMemoryBudget>(16384);
  const PvMemoryBudgetScope scope{budget, 0};
  ASSERT_TRUE(leaf->Actual().root->PvMemoryReady());
  const auto child_bytes = budget->Used();
  PvCompletedOwnerStatus status;
  // 完成Hの独立出口で止め、親Hとそのwitnessの所有課金だけを検証する。
  EXPECT_FALSE(ComposeCompletedOwnerOneStep(
      *n_, state.receipt_session, MateLen{2}, guide, provider, [&] { return !status.completed_h; }, status, 256));
  ASSERT_TRUE(status.completed_h) << status.reason;
  const auto& actual = *status.completed_h->root;
  ASSERT_EQ(actual.Children().size(), 1U);
  EXPECT_TRUE(HasPvInlineChildForTest(actual));
  EXPECT_EQ(actual.ChildCapacityBytes(), 0U);
  const auto actual_bytes = actual.RetainedBytes();
  const auto held = budget->Used();
  EXPECT_GE(held, child_bytes + actual_bytes + sizeof(PvWitnessNode) + 96);
  EXPECT_GT(held, child_bytes);  // 親Raw snapshotの子bufferも独立に課金する。
  auto shared = status.completed_h->root;
  EXPECT_EQ(shared.use_count(), 2);
  status.completed_h.reset();
  EXPECT_EQ(shared.use_count(), 1);
  EXPECT_EQ(budget->Used(), held);
  shared.reset();
  EXPECT_EQ(shared.use_count(), 0);
  EXPECT_EQ(budget->Used(), child_bytes);  // 外部が保持する子のsnapshotは残る。
  leaf.reset();
  EXPECT_EQ(budget->Used(), child_bytes);  // 完成statusも同じ子Hを保持している。
  leaf_status.completed_h.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST_F(PvInterpositionCertificateTest, CompletedParentRejectsAnUnreservedMovedChildBuffer) {
  CertifiedRepairState state;
  ASSERT_EQ(n_->GetNodeType(), NodeType::kAndNode);
  const MoveList<LEGAL_ALL> legal{n_.Pos()};
  ASSERT_GT(legal.size(), 1U);
  std::vector<std::shared_ptr<const PvCompletedOwnerReceipt>> children;
  for (const Move move : legal) {
    const auto child_scope = n_->DoMoveScoped(move);
    PvCompletedOwnerStatus child_status;
    auto child = ReadOwner(state, MateLen{1}, child_status);
    ASSERT_TRUE(child) << child_status.reason;
    children.push_back(std::move(child));
  }
  const auto guide = [&](const Node& node) { return CompletedOwnerGuide(node); };
  const auto provider = [&](Node& node, MateLen) -> std::shared_ptr<const PvCompletedOwnerReceipt> {
    for (const auto& child : children) {
      if (child->Matches(node, state.receipt_session)) {
        return child;
      }
    }
    return nullptr;
  };
  const auto witness_bytes = sizeof(PvWitnessNode) + 96;
  const auto actual_bytes = sizeof(PvProofCertificateNode) + 96 + legal.size() * sizeof(PvProofCertificateNode::Edge);
  const auto budget = std::make_shared<PvMemoryBudget>(witness_bytes + actual_bytes - 1);
  const PvMemoryBudgetScope scope{budget, 0};
  PvCompletedOwnerStatus status;
  EXPECT_FALSE(
      ComposeCompletedOwnerOneStep(*n_, state.receipt_session, MateLen{3}, guide, provider, kAlwaysTrue, status, 256));
  EXPECT_STREQ(status.reason, "memory_cap");
  EXPECT_FALSE(status.completed_h);  // 多応手ANDの全bufferを公開前に予約する。
  status.completed_h.reset();
  // このscopeで採用課金した外部入力は、最後の所有者を外した後に返す。
  children.clear();
  EXPECT_EQ(budget->Used(), 0U);
}

// このfixtureはAPIで保持できるcapacityの反例。通常producerでの不足を主張しない。
TEST_F(PvInterpositionCertificateTest, BatchCapacityAccountingIncludesReservedUnusedStorage) {
  const auto budget = std::make_shared<PvMemoryBudget>(1024 * 1024);
  const PvMemoryBudgetScope memory{budget, 0};
  auto rule = MakePvMemoryOwned<PvRuleProofNode>(detail::PvRuleMemoryEstimate(*n_, 1));
  ASSERT_TRUE(rule);
  rule->kind = PvRuleProofKind::kInterpositions;
  rule->batch.emplace();
  auto& batch = *rule->batch;
  batch.sfen.reserve(4096);
  batch.sfen = n_->Pos().sfen();
  batch.moves_from_start.reserve(256);
  batch.candidates.reserve(32);
  batch.candidates.emplace_back();
  const auto owned = sizeof(PvRuleProofNode) + 96 + batch.sfen.capacity() + 1 +
                     batch.moves_from_start.capacity() * sizeof(Move) +
                     batch.candidates.capacity() * sizeof(PvInterpositionCandidateEvidence);
  EXPECT_GE(budget->Used(), owned);
  rule.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST_F(PvInterpositionCertificateTest, BatchCapacityAccountingOwnsDirectRecordAndReleasesAfterScope) {
  const auto budget = std::make_shared<PvMemoryBudget>(1024 * 1024);
  const PvMemoryBudgetScope memory{budget, 0};
  {
    const auto batch = RecordPvInterpositionBatch(
        *n_, evidence_.actual_root, [](Move) -> std::optional<PvVirtualCaptureEvidence> { return std::nullopt; });
    ASSERT_TRUE(batch);
    const auto owned = batch->sfen.capacity() + 1 + batch->moves_from_start.capacity() * sizeof(Move) +
                       batch->candidates.capacity() * sizeof(PvInterpositionCandidateEvidence);
    EXPECT_GE(budget->Used(), owned);
  }
  EXPECT_EQ(budget->Used(), 0U);
}

TEST_F(PvInterpositionCertificateTest, BatchCapacityAccountingRejectsBeforeCallbackAndReleasesLateFailure) {
  const auto before = detail::InterpositionProofContext(*n_);
  {
    const auto budget = std::make_shared<PvMemoryBudget>(1);
    const PvMemoryBudgetScope scope{budget, 0};
    unsigned callbacks = 0;
    EXPECT_FALSE(RecordPvInterpositionBatch(*n_, evidence_.actual_root, [&](Move) {
      ++callbacks;
      return std::optional<PvVirtualCaptureEvidence>{};
    }));
    EXPECT_EQ(callbacks, 0U);
    EXPECT_TRUE(budget->Hit());
    EXPECT_EQ(budget->Used(), 0U);
  }
  auto damaged = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  MutatePvProofChildrenForTest(*damaged, [&](auto& children) { children.back().first = MOVE_NONE; });
  {
    const auto budget = std::make_shared<PvMemoryBudget>(1024 * 1024);
    const PvMemoryBudgetScope scope{budget, 0};
    bool observed_staging = false;
    EXPECT_FALSE(RecordPvInterpositionBatch(*n_, damaged, [&](Move) {
      observed_staging = true;
      EXPECT_GT(budget->Used(), 0U);  // callback中もbatch領域が既に課金されている。
      return std::optional<PvVirtualCaptureEvidence>{};
    }));
    EXPECT_TRUE(observed_staging);
    EXPECT_EQ(budget->Used(), 0U);
  }
  EXPECT_EQ(detail::InterpositionProofContext(*n_), before);
}

TEST_F(PvInterpositionCertificateTest, IncompleteFreshOwnerHStillReportsEveryAllocatedNode) {
  CertifiedRepairState state;
  PvCompletedOwnerStatus status;
  const auto truncated = ReadCompletedOwnerProof(
      *n_, state.receipt_session, MateLen{8}, [&](const Node& node) { return CompletedOwnerGuide(node); }, kAlwaysTrue,
      status, 3);
  EXPECT_FALSE(truncated);
  EXPECT_FALSE(status.completed_h);
  EXPECT_GT(status.fresh_h_nodes, 0U);
  EXPECT_LT(status.fresh_h_nodes, evidence_.actual_root->NodeCount());
}

TEST_F(PvInterpositionCertificateTest, CompletedOwnerRStopKeepsTheFreshCompletedHWithoutSealingR) {
  CertifiedRepairState state;
  PvCompletedOwnerStatus status;
  const auto owner = ReadCompletedOwnerProof(
      *n_, state.receipt_session, MateLen{3}, [&](const Node& node) { return CompletedOwnerGuide(node); },
      [] { return !PvRuleReplayActivity::Active(); }, status, 256);
  EXPECT_FALSE(owner);
  EXPECT_STREQ(status.reason, "stop");
  ASSERT_TRUE(status.completed_h);
  EXPECT_EQ(status.fresh_h_nodes, status.completed_h->root->NodeCount());
  EXPECT_TRUE(state.Retain(*status.completed_h));
  EXPECT_EQ(state.FindActualRoot(status.completed_h->root->Context(), MateLen{3}), status.completed_h->root);
  EXPECT_FALSE(state.FindCompletedOwner(*n_, MateLen{3}));
  const auto verified = VerifyActualViaRuleProof(*n_, status.completed_h->root);
  ASSERT_TRUE(verified);
  EXPECT_LE(*verified, MateLen{3});
}

TEST_F(PvInterpositionCertificateTest, CompletedOwnerKeepsChildRThrough128IndexEviction) {
  CertifiedRepairState state;
  WalkToOwnerLeaf();
  PvCompletedOwnerStatus status;
  const auto child = ReadOwner(state, MateLen::Zero(), status);
  ASSERT_TRUE(child);
  ASSERT_TRUE(state.RetainCompletedOwner(*n_, child, kAlwaysTrue));
  // fillersは容量metadataだけ。完成receipt/全AND証明を装わない。
  for (std::size_t i = 0; i + 2 < CertifiedRepairState::kCapacity; ++i) {
    auto filler = std::make_shared<PvProofCertificateNode>(*child->Actual().root);
    MutatePvCompletedContextForTest(*filler, [&](auto& value) { value.path_key ^= 100 + i; });
    ASSERT_TRUE(state.Retain(PvProofCertificate{child->Actual().resolution, 0, filler}));
  }
  ASSERT_EQ(state.proofs.size() + state.rule_proofs.size(), 128U);
  const auto acquired = state.FindCompletedOwner(*n_, MateLen{8});
  ASSERT_EQ(acquired, child);
  n_->UndoMove();
  const auto parent = ComposeCompletedOwnerOneStep(
      *n_, state.receipt_session, MateLen{2}, [&](const Node& node) { return CompletedOwnerGuide(node); },
      [&](Node&, MateLen) { return acquired; }, kAlwaysTrue, status, 256);
  ASSERT_TRUE(parent);
  ASSERT_TRUE(state.RetainCompletedOwner(*n_, parent, kAlwaysTrue));
  EXPECT_EQ(state.proofs.size() + state.rule_proofs.size(), 128U);
  EXPECT_EQ(parent->Rule()->or_child, acquired->Rule());
  EXPECT_EQ(state.FindCompletedOwner(*n_, MateLen{8}), parent);
  EXPECT_EQ(VerifyPvRuleProof(*n_, parent->Rule(), kAlwaysTrue), std::optional{MateLen{1}});
  n_->DoMove(parent->Actual().root->Selected());
  EXPECT_FALSE(state.FindCompletedOwner(*n_, MateLen{8}));
  EXPECT_TRUE(acquired->Matches(*n_, state.receipt_session));
  EXPECT_EQ(VerifyPvRuleProof(*n_, acquired->Rule(), kAlwaysTrue), std::optional{MateLen::Zero()});
}

TEST_F(PvInterpositionCertificateTest, ShortRayFixedCaptureProducesCertifiedTerminal) {
  TestNode short_node{"3pkp3/3p1p3/5G3/8R/9/9/9/9/4K4 b g 1", NodeType::kOrNode};
  tt_.Clear();
  ASSERT_TRUE(core_.ConstructPv(*short_node, {MateLen{1}}));
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto actual = ReadBoundedPvProofCertificate(*short_node, MateLen{3}, guide, kAlwaysTrue);
  ASSERT_TRUE(actual);
  short_node->DoMove(actual->root->Selected());
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto rule =
      ReadComposedPvRuleProof(*short_node, actual->root->Children().front().second, kAlwaysTrue, coverage, status);
  ASSERT_TRUE(rule) << status.reason;
  EXPECT_EQ(rule->rule_upper, MateLen::Zero());
  EXPECT_TRUE(VerifyPvRuleProof(*short_node, rule, kAlwaysTrue, &status)) << status.reason;
}

TEST_F(PvShortInterpositionCertificateTest, FinerLogicalCapacityRejectsWorkWithoutDenyingAShorterRule) {
  const auto actual = evidence_.actual_root;
  const PvProofCertificate completed{MateResolution{actual->Update(), actual->Witness(), true, nullptr}, 0, actual};
  ASSERT_GT(actual->NodeCount(), 1U);
  const auto insufficient = actual->NodeCount() - 1;
  const auto before = n_->Pos().sfen();
  const auto history = n_->MovesFromStart().size();
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  // 旧readerは容量不足の全Hを実際に読んでunknownになる。completed Hを破棄しない。
  const auto old_attempt = ReadComposedPvRuleProof(*n_, actual, kAlwaysTrue, coverage, status, insufficient, {}, {},
                                                   MateLen{1}, {}, kPvProofReadDepthLimit, true);
  EXPECT_FALSE(old_attempt);
  EXPECT_GT(status.reads, 0U);
  EXPECT_FALSE(coverage.complete);
  std::uint64_t unnecessary_reads = 0;
  if (detail::HasCompletedPvRuleReadCapacity(completed, insufficient)) {
    const auto attempted = ReadComposedPvRuleProof(
        *n_, actual,
        [&] {
          ++unnecessary_reads;
          return true;
        },
        coverage, status, insufficient, {}, {}, MateLen{1}, {}, kPvProofReadDepthLimit, true);
    EXPECT_FALSE(attempted);
  }
  EXPECT_EQ(unnecessary_reads, 0U);
  // 容量拒否は短いRの不存在を意味しない。同じHから広い枠なら完成した短いRを再検証できる。
  ASSERT_TRUE(detail::HasCompletedPvRuleReadCapacity(completed, 128));
  const auto shorter = ReadComposedPvRuleProof(*n_, actual, kAlwaysTrue, coverage, status, 128, {}, {}, MateLen{1}, {},
                                               kPvProofReadDepthLimit, true);
  ASSERT_TRUE(shorter) << status.reason;
  EXPECT_LT(shorter->rule_upper, completed.resolution.update.len);
  EXPECT_TRUE(VerifyPvRuleProof(*n_, shorter, kAlwaysTrue));
  EXPECT_EQ(completed.root, actual);
  EXPECT_EQ(n_->Pos().sfen(), before);
  EXPECT_EQ(n_->MovesFromStart().size(), history);
}

TEST_F(PvInterpositionCertificateTest, FinerLogicalCapacityKeepsTheExactBoundaryAndCompletedDisplay) {
  const auto actual = evidence_.actual_root;
  const PvProofCertificate completed{MateResolution{actual->Update(), actual->Witness(), true, nullptr}, 0, actual};
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  ASSERT_TRUE(detail::HasCompletedPvRuleReadCapacity(completed, actual->NodeCount()));
  const auto rule = ReadComposedPvRuleProof(*n_, actual, kAlwaysTrue, coverage, status, actual->NodeCount(), {}, {},
                                            actual->Update().len, {}, kPvProofReadDepthLimit, true);
  ASSERT_TRUE(rule) << status.reason;
  EXPECT_TRUE(coverage.complete);
  EXPECT_EQ(status.reads, actual->NodeCount());
  EXPECT_EQ(rule->rule_upper, actual->Update().len);
  CertifiedRepairState state;
  ASSERT_TRUE(state.RetainRule(*n_, rule, kAlwaysTrue));
  const auto display = state.FindRule(*n_, rule->rule_upper);
  ASSERT_TRUE(display);
  EXPECT_FALSE(detail::HasCompletedPvRuleReadCapacity(completed, actual->NodeCount() - 1));
  EXPECT_EQ(state.FindRule(*n_, rule->rule_upper)->root, display->root);
  EXPECT_TRUE(VerifyPvRuleProof(*n_, display->root, kAlwaysTrue));
  const auto stopped = ReadComposedPvRuleProof(*n_, actual, kAlwaysFalse, coverage, status, actual->NodeCount(), {}, {},
                                               actual->Update().len, {}, kPvProofReadDepthLimit, true);
  EXPECT_FALSE(stopped);
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_EQ(state.FindRule(*n_, rule->rule_upper)->root, display->root);
}

TEST_F(PvInterpositionCertificateTest, GoalBelowActualStillRequiresCompleteInterpositionComparison) {
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto proof = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, status, 128, {}, {},
                                             MateLen{1}, {}, kPvProofReadDepthLimit, true);
  ASSERT_TRUE(proof) << status.reason;
  EXPECT_EQ(proof->kind, PvRuleProofKind::kInterpositions);
  EXPECT_GT(coverage.removed, 0U);
  EXPECT_EQ(VerifyPvRuleProof(*n_, proof, kAlwaysTrue), std::optional{proof->rule_upper});
}

TEST_F(PvInterpositionCertificateTest, GoalWithinActualStillRejectsMissingResponseHistoryAndStop) {
  const auto before = detail::InterpositionProofContext(*n_);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  auto damaged = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  MutatePvProofChildrenForTest(*damaged, [&](auto& children) { children.pop_back(); });
  EXPECT_FALSE(ReadComposedPvRuleProof(*n_, damaged, kAlwaysTrue, coverage, status, 128, {}, {}, damaged->Update().len,
                                       {}, kPvProofReadDepthLimit, true));
  EXPECT_STREQ(status.reason, "coverage");
  damaged = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  MutatePvCompletedContextForTest(*damaged, [&](auto& value) { value.path_key ^= 1; });
  EXPECT_FALSE(ReadComposedPvRuleProof(*n_, damaged, kAlwaysTrue, coverage, status, 128, {}, {}, damaged->Update().len,
                                       {}, kPvProofReadDepthLimit, true));
  EXPECT_STREQ(status.reason, "proof_context");
  unsigned calls = 0;
  EXPECT_FALSE(ReadComposedPvRuleProof(
      *n_, evidence_.actual_root, [&] { return ++calls < 5; }, coverage, status, 128, {}, {},
      evidence_.actual_root->Update().len, {}, kPvProofReadDepthLimit, true));
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_FALSE(coverage.complete);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), before);
}

TEST_F(PvInterpositionCertificateTest, ExplicitComparisonDepthRejectsIncompleteAndRestoresNode) {
  const auto before = n_.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n_);
  PvInterpositionVerificationStatus status;
  PvRuleCompositionCoverage coverage;
  const auto incomplete = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, status, 128, {},
                                                  {}, std::nullopt, {}, 2);
  EXPECT_FALSE(incomplete);
  EXPECT_STREQ(status.reason, "depth_cap");
  EXPECT_FALSE(coverage.complete);
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
  const auto completed = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, status, 128, {}, {},
                                                 std::nullopt, {}, 3);
  ASSERT_TRUE(completed) << status.reason;
  EXPECT_EQ(completed->actual_root, evidence_.actual_root);
  EXPECT_EQ(evidence_.actual_root->Update().len, MateLen{2});
  EXPECT_EQ(n_.Pos().sfen(), before);
}

TEST_F(PvShortInterpositionCertificateTest, AdjustedRuleUsesFullyVerifiedShorterUpperAndOriginalActual) {
  const auto context = detail::InterpositionProofContext(*n_);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus compose_status;
  const auto rule = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, compose_status);
  ASSERT_TRUE(rule) << compose_status.reason;
  ASSERT_LT(rule->rule_upper, evidence_.actual_root->Update().len);
  PvVirtualCaptureEvidence candidate;
  candidate.adjusted_proof = evidence_.actual_root;
  candidate.adjusted_rule_proof = rule;
  candidate.comparison_upper = rule->rule_upper;
  PvInterpositionVerificationStatus status;
  const std::function<bool()> consume = kAlwaysTrue;
  detail::InterpositionProofReplay replay{*n_, 128, consume, status};
  EXPECT_EQ(replay.ReadVirtualAdjusted(candidate), std::optional{rule->rule_upper});
  EXPECT_GT(status.reads, evidence_.actual_root->NodeCount());
  EXPECT_EQ(candidate.adjusted_proof->Update().len, MateLen{2});
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
}

TEST_F(PvInterpositionCertificateTest, AdjustedRuleRejectsScalarReferenceHistoryCycleAndBudgetForgery) {
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus compose_status;
  const auto rule = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, compose_status);
  ASSERT_TRUE(rule);
  PvVirtualCaptureEvidence candidate;
  candidate.adjusted_proof = evidence_.actual_root;
  candidate.adjusted_rule_proof = rule;
  const auto context = detail::InterpositionProofContext(*n_);
  const auto reject = [&](std::uint64_t limit, const char* reason, const std::function<bool()>& consume) {
    PvInterpositionVerificationStatus status;
    detail::InterpositionProofReplay replay{*n_, limit, consume, status};
    EXPECT_FALSE(replay.ReadVirtualAdjusted(candidate));
    EXPECT_STREQ(status.reason, reason);
    EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
  };
  auto damaged = std::make_shared<PvRuleProofNode>(*rule);
  // 実H2以内の不正なR1を与え、上界guardより内側の再検証を通す。
  damaged->rule_upper = MateLen{1};
  candidate.adjusted_rule_proof = damaged;
  reject(128, "rule_upper", kAlwaysTrue);
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->actual_root = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  candidate.adjusted_rule_proof = damaged;
  reject(128, "virtual_rule_reference", kAlwaysTrue);
  auto wrong_history = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  MutatePvCompletedContextForTest(*wrong_history, [&](auto& value) { value.path_key ^= 1; });
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->actual_root = wrong_history;
  candidate.adjusted_proof = wrong_history;
  candidate.adjusted_rule_proof = damaged;
  reject(128, "proof_context", kAlwaysTrue);
  EXPECT_TRUE(TrySetPvContextForTest(*wrong_history, evidence_.actual_root->Context()));
  MutatePvCompletedContextForTest(*wrong_history, [&](auto& value) {
    value.or_hand = Hand{static_cast<std::uint32_t>(wrong_history->Context().or_hand) ^ 1U};
  });
  reject(128, "proof_context", kAlwaysTrue);
  candidate.adjusted_proof = evidence_.actual_root;
  damaged = std::make_shared<PvRuleProofNode>();
  damaged->actual_root = evidence_.actual_root;
  damaged->kind = PvRuleProofKind::kOr;
  damaged->or_child = damaged;
  candidate.adjusted_rule_proof = damaged;
  reject(128, "rule_cycle", kAlwaysTrue);
  damaged->or_child.reset();
  candidate.adjusted_rule_proof = rule;
  reject(evidence_.actual_root->NodeCount(), "node_cap", kAlwaysTrue);
  unsigned calls = 0;
  reject(128, "stop", [&] { return ++calls != 5; });
}

TEST_F(PvInterpositionCertificateTest, AdjustedActualRulePassesBatchAndRejectsWrongRule) {
  auto batch = evidence_;
  for (auto& row : batch.candidates) {
    if (!row.virtual_capture) {
      continue;
    }
    auto rule = std::make_shared<PvRuleProofNode>();
    rule->actual_root = row.virtual_capture->adjusted_proof;
    rule->rule_upper = rule->actual_root->Update().len;
    row.virtual_capture->adjusted_rule_proof = rule;
  }
  PvInterpositionVerificationStatus status;
  ASSERT_TRUE(VerifyBatchViaRuleProof(*n_, batch, kAlwaysTrue, &status)) << status.reason;
  for (std::size_t i = 0; i < batch.candidates.size(); ++i) {
    if (!batch.candidates[i].virtual_capture) {
      continue;
    }
    auto damaged = std::make_shared<PvRuleProofNode>(*batch.candidates[i].virtual_capture->adjusted_rule_proof);
    damaged->rule_upper = damaged->rule_upper + 1;
    batch.candidates[i].virtual_capture->adjusted_rule_proof = damaged;
    PvInterpositionVerificationStatus rejected;
    EXPECT_FALSE(VerifyBatchViaRuleProof(*n_, batch, kAlwaysTrue, &rejected));
    EXPECT_STREQ(rejected.reason, "virtual_rule_reference");
    break;
  }
}

TEST_F(PvInterpositionCertificateTest, FiniteAdjustedRuleRetainsActualAndCertifiesShorterComparison) {
  const auto before = detail::InterpositionProofContext(*n_);
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto start_nodes = nodes_.load();
  CertifiedRepairProbe status;
  const auto actual = core_.Certified().ReadFinitePvVirtualProof(*n_, MateLen{5}, kAlwaysTrue, 250, 50000, 512, status,
                                                                 &tt_, nullptr, MateLen::Zero());
  ASSERT_TRUE(actual) << status.certificate_reason;
  EXPECT_EQ(actual->root->Update().len, MateLen{2});
  ASSERT_TRUE(status.rule_certificate) << status.certificate_reason;
  EXPECT_EQ(status.rule_certificate->actual_root, actual->root);
  EXPECT_EQ(status.rule_certificate->rule_upper, MateLen::Zero());
  EXPECT_EQ(VerifyPvRuleProof(*n_, status.rule_certificate, kAlwaysTrue), std::optional{MateLen::Zero()});
  EXPECT_LE(status.certificate_reads, 512U);
  EXPECT_LE(nodes_.load() - start_nodes, 50000U);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), before);
}

TEST_F(PvInterpositionCertificateTest, FiniteAdjustedRuleStopAndReadExhaustionKeepActualButNoShortProof) {
  const auto context = detail::InterpositionProofContext(*n_);
  std::uint64_t actual_calls = 0;
  const std::function<bool()> count_actual = [&] {
    ++actual_calls;
    return true;
  };
  CertifiedRepairProbe actual_status;
  const auto actual =
      core_.Certified().ReadFinitePvVirtualProof(*n_, MateLen{5}, count_actual, 250, 50000, 512, actual_status, &tt_);
  ASSERT_TRUE(actual);
  std::uint64_t calls = 0;
  const auto fail_at = actual_calls + 8;
  const std::function<bool()> one_shot_stop = [&] { return ++calls != fail_at; };
  CertifiedRepairProbe stopped;
  ASSERT_TRUE(core_.Certified().ReadFinitePvVirtualProof(*n_, MateLen{5}, one_shot_stop, 250, 50000, 512, stopped, &tt_,
                                                         nullptr, MateLen::Zero()));
  EXPECT_FALSE(stopped.rule_certificate);
  EXPECT_TRUE(stopped.certificate_stop_hit);
  EXPECT_STREQ(stopped.certificate_reason, "stop");
  EXPECT_EQ(calls, fail_at);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
  CertifiedRepairProbe capped;
  const auto read_limit = actual_status.certificate_reads * 2;
  ASSERT_TRUE(core_.Certified().ReadFinitePvVirtualProof(*n_, MateLen{5}, kAlwaysTrue, 250, 50000, read_limit, capped,
                                                         &tt_, nullptr, MateLen::Zero()));
  EXPECT_FALSE(capped.rule_certificate);
  EXPECT_TRUE(capped.stops.Has(PvStopReason::kCertificateReads));
  EXPECT_STREQ(capped.certificate_capacity_reason, "virtual_rule_read_limit");
  EXPECT_LE(capped.certificate_reads, read_limit);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
}

TEST_F(PvInterpositionCertificateTest, UnknownCurrentGuideFallsBackWithinOnePrivateProofBudget) {
  TestNode n{"9/9/9/R7k/6NN1/5GN1p/6G2/6N2/4K4 w g 1", NodeType::kAndNode};
  nodes_ = 0;
  n.Pos().set_nodes(&nodes_);
  const auto before = n.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n);
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto start_nodes = nodes_.load();
  std::unique_ptr<tt::TranspositionTable> private_table;
  CertifiedRepairProbe status;
  const auto proof = core_.Certified().ReadFinitePvVirtualProof(*n, MateLen{15}, kAlwaysTrue, 250, 50000, 128, status,
                                                                &tt_, &private_table);
  ASSERT_TRUE(proof) << status.certificate_reason;
  EXPECT_LE(proof->root->Update().len, MateLen{15});
  EXPECT_GT(status.search_nodes, 0U);
  EXPECT_LE(status.certificate_reads, 128U);
  EXPECT_LE(nodes_.load() - start_nodes, 50000U);
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(detail::InterpositionProofContext(*n), context);
  EXPECT_FALSE(status.table);
  ASSERT_TRUE(private_table);
  const auto old_root = proof->root;
  private_table->NewSearch();
  const auto again = core_.Certified().ReadFinitePvVirtualProof(*n, MateLen{15}, kAlwaysTrue, 250, 50000, 128, status,
                                                                &tt_, &private_table);
  ASSERT_TRUE(again) << status.certificate_reason;
  EXPECT_NE(again->root, old_root);
  EXPECT_EQ(again->root->Context(), context);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus replay_status;
  const auto replay = ReadComposedPvRuleProof(*n, again->root, kAlwaysTrue, coverage, replay_status, 128, {}, {},
                                              again->root->Update().len, {}, kPvProofReadDepthLimit, true);
  ASSERT_TRUE(replay) << replay_status.reason;
  EXPECT_TRUE(VerifyPvRuleProof(*n, replay, kAlwaysTrue, &replay_status));
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
  EXPECT_EQ(detail::InterpositionProofContext(*n), context);
  EXPECT_FALSE(status.table);
  EXPECT_TRUE(private_table);
}

TEST_F(PvInterpositionCertificateTest, CurrentGuideSoftZeroDoesNotProveNonterminalOrModifyTable) {
  const auto before = n_.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n_);
  ASSERT_GT(MoveList<LEGAL_ALL>{n_.Pos()}.size(), 0U);
  tt_.StoreProtected(*n_, tt::SearchResult::MakeProven(n_->OrHand(), MateLen::Zero(), 0));
  CertifiedRepairProbe status;
  const auto proof =
      core_.Certified().ReadFinitePvVirtualProof(*n_, MateLen::Zero(), kAlwaysTrue, 250, 50000, 128, status, &tt_);
  EXPECT_FALSE(proof);
  EXPECT_EQ(status.search_nodes, 0U);
  EXPECT_TRUE(status.context_restored);
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
  EXPECT_EQ(tt_.Retrieve<LookupMode::kExactLen>(*n_).result.SearchedLen(), MateLen::Zero());
}

TEST_F(PvInterpositionCertificateTest, CurrentGuideOneShotStopCannotResumeAtAnotherCandidate) {
  const auto before = n_.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n_);
  std::uint64_t calls = 0;
  CertifiedRepairProbe status;
  const auto proof = core_.Certified().ReadFinitePvVirtualProof(
      *n_, MateLen{4}, [&] { return ++calls != 3; }, 250, 50000, 128, status, &tt_);
  EXPECT_FALSE(proof);
  EXPECT_EQ(status.search_nodes, 0U);
  EXPECT_TRUE(status.context_restored);
  EXPECT_TRUE(status.certificate_stop_hit);
  EXPECT_EQ(calls, 3U);
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
}

TEST(PvVirtualProofLedgerTest, ShorterComparisonNeedsFreshSupportAndRetainsLargerProof) {
  PvVirtualProofLedger::Request request;
  auto proof = std::make_shared<PvProofCertificateNode>();
  MutatePvCompletedUpdateForTest(*proof, [&](auto& value) { value.len = MateLen{6}; });
  request.adjusted_proof = proof;
  EXPECT_FALSE(request.NeedsAdjustedProof(MateLen{6}));
  EXPECT_TRUE(request.NeedsAdjustedProof(MateLen{4}));
  EXPECT_TRUE(request.CanAcquireAdjustedProof(MateLen{4}));
  request.tried = true;
  request.attempted_adjusted_cap = MateLen{4};
  EXPECT_FALSE(request.CanAcquireAdjustedProof(MateLen{4}));
  EXPECT_FALSE(request.CanAcquireAdjustedProof(MateLen{5}));
  EXPECT_TRUE(request.CanAcquireAdjustedProof(MateLen{2}));
  EXPECT_EQ(request.adjusted_proof, proof);
  EXPECT_EQ(proof->Update().len, MateLen{6});
}

TEST_F(PvInterpositionCertificateTest, VerifiesBatchAndKeepsUnprovenFixedCaptureDefense) {
  const auto before = n_.Pos().sfen();
  const auto path = n_->GetPathKey();
  PvInterpositionVerificationStatus status;
  const auto checked = VerifyBatchViaRuleProof(*n_, evidence_, kAlwaysTrue, &status);
  ASSERT_TRUE(checked);
  EXPECT_STREQ(status.reason, "verified");
  EXPECT_EQ(*checked, MateLen{2});
  const auto removed_count = static_cast<std::size_t>(std::count_if(
      evidence_.candidates.begin(), evidence_.candidates.end(), [](const auto& row) { return row.removed; }));
  EXPECT_EQ(removed_count, 2U);
  EXPECT_EQ(evidence_.candidates.size(), 3U);
  EXPECT_EQ(parent_actual_->Update().len, MateLen{3});
  EXPECT_EQ(*checked + 1, MateLen{3});  // ORの1手を別に合成。親の採用証明ではない。
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(n_->GetPathKey(), path);
  EXPECT_EQ(evidence_.baseline_move, MOVE_NONE);
  EXPECT_FALSE(evidence_.baseline_proof);
  PvInterpositionVerificationStatus exact;
  EXPECT_TRUE(VerifyBatchViaRuleProof(*n_, evidence_, kAlwaysTrue, &exact, status.reads));
  EXPECT_EQ(exact.reads, status.reads);
  ExpectUnknown(evidence_, "node_cap", status.reads - 1);
}

TEST_F(PvInterpositionCertificateTest, RejectsMissingOrDuplicateCandidatesAndReorderedSnapshot) {
  auto damaged = evidence_;
  damaged.candidates.pop_back();
  ExpectUnknown(damaged, "candidate_coverage");
  damaged = evidence_;
  damaged.candidates[1] = damaged.candidates[0];
  ExpectUnknown(damaged, "candidate_reference");
  damaged = evidence_;
  std::swap(damaged.candidates[0], damaged.candidates[1]);
  ExpectUnknown(damaged, "candidate_reference");
}

TEST_F(PvInterpositionCertificateTest, RejectsUnknownUpdatesBeforeConstructingFullLegalProofs) {
  auto damaged = evidence_;
  auto root = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  // 未完成pnは保持型に入る前に拒否する。固定値として復元して認証を通してはならない。
  auto root_update = static_cast<NodeValue>(root->Update());
  root_update.pn = 1;
  EXPECT_FALSE(PvCompletedUpdate::TryPack(root_update));
  auto child_update = static_cast<NodeValue>(root->Children()[0].second->Update());
  child_update.pn = 1;
  EXPECT_FALSE(PvCompletedUpdate::TryPack(child_update));
  MutatePvProofChildrenForTest(*root, [&](auto& children) { children.pop_back(); });
  damaged.actual_root = root;
  ExpectUnknown(damaged, "coverage");
}

TEST_F(PvInterpositionCertificateTest, RejectsNumericShorteningWithoutChildRuleCertificate) {
  auto damaged = evidence_;
  damaged.candidates[0].child_rule_upper = MateLen::Zero();
  ExpectUnknown(damaged, "unverified_child_rule");
  damaged = evidence_;
  auto root = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  MutatePvCompletedUpdateForTest(*root, [&](auto& value) { value.len = MateLen::Zero(); });
  damaged.actual_root = root;
  ExpectUnknown(damaged, "height_or_count");
}

TEST_F(PvInterpositionCertificateTest, RejectsChangedGeometryBaselineAndComparisonResult) {
  auto damaged = evidence_;
  damaged.candidates[0].defender_effect = !damaged.candidates[0].defender_effect;
  ExpectUnknown(damaged, "geometry");
  damaged = evidence_;
  damaged.valid_len = MateLen{2};
  ExpectUnknown(damaged, "comparison_upper");
  damaged = evidence_;
  damaged.baseline_move = damaged.candidates[0].move;
  damaged.baseline_proof = damaged.candidates[0].actual_child;
  ExpectUnknown(damaged, "comparison_upper");
  damaged = evidence_;
  damaged.rule_upper = MateLen::Zero();
  ExpectUnknown(damaged, "comparison_upper");
  damaged = evidence_;
  damaged.candidates[0].removed = false;
  ExpectUnknown(damaged, "comparison_flags");
}

TEST_F(PvInterpositionCertificateTest, RejectsUnknownRuleVersion) {
  auto damaged = evidence_;
  damaged.rule_version = 3;
  ExpectUnknown(damaged, "comparison_rule_version");
}

TEST_F(PvInterpositionCertificateTest, RequiresVirtualAndNativeProofsSeparately) {
  const auto index = std::distance(evidence_.candidates.begin(), VirtualRow());
  auto damaged = evidence_;
  damaged.candidates[index].virtual_capture.reset();
  ExpectUnknown(damaged, "missing_virtual_proof");
  damaged = evidence_;
  damaged.candidates[index].virtual_capture->native_proof.reset();
  ExpectUnknown(damaged, "proof_context");
  damaged = evidence_;
  auto& virtual_proof = *damaged.candidates[index].virtual_capture;
  virtual_proof.adjusted_proof = virtual_proof.native_proof;
  ExpectUnknown(damaged, "proof_context");  // 盤面が同じでも双方持駒が違う。
}

TEST_F(PvInterpositionCertificateTest, RejectsVirtualCaptureUpperAndSkippedHistoryMismatch) {
  const auto index = std::distance(evidence_.candidates.begin(), VirtualRow());
  auto damaged = evidence_;
  damaged.candidates[index].virtual_capture->capture = MOVE_NONE;
  ExpectUnknown(damaged, "virtual_capture");
  damaged = evidence_;
  damaged.candidates[index].virtual_capture->comparison_upper = MateLen{6};
  ExpectUnknown(damaged, "virtual_upper");
  damaged = evidence_;
  {
    const auto& row = damaged.candidates[index];
    const auto drop_scope = n_->DoMoveScoped<kSkipRepetitionJudge>(row.move);
    const auto capture_scope = n_->DoMoveScoped<kSkipRepetitionJudge>(row.virtual_capture->capture);
    const PieceType piece = move_dropped_piece(row.move);
    n_.Pos().steal_hand(piece);
    const auto restore = Defer([&] { n_.Pos().give_hand(piece); });
    const auto skipped = ReadBoundedPvProofCertificate(
        *n_, MateLen::Zero(), [](const Node&) -> std::optional<Move> { return std::nullopt; }, kAlwaysTrue);
    ASSERT_TRUE(skipped);
    damaged.candidates[index].virtual_capture->adjusted_proof = skipped->root;
  }
  ExpectUnknown(damaged, "proof_context");
}

TEST_F(PvInterpositionCertificateTest, RejectsSameBoardWithDifferentRealHistoryOrHands) {
  auto damaged = evidence_;
  damaged.sfen += " ";
  ExpectUnknown(damaged, "batch_history_snapshot");
  damaged = evidence_;
  damaged.moves_from_start.pop_back();
  ExpectUnknown(damaged, "batch_history_snapshot");
  Node other{n_.Pos(), NodeType::kAndNode, n_->GetPathKey() ^ 1, n_->GetDepth()};
  EXPECT_FALSE(VerifyBatchViaRuleProof(other, evidence_, kAlwaysTrue));
  n_.Pos().steal_hand(ROOK);
  {
    const auto restore = Defer([&] { n_.Pos().give_hand(ROOK); });
    ExpectUnknown(evidence_, "proof_context");
  }
  EXPECT_TRUE(VerifyBatchViaRuleProof(*n_, evidence_, kAlwaysTrue));
}

TEST_F(PvInterpositionCertificateTest, RejectsSelfAndMutualProofReferences) {
  auto damaged = evidence_;
  auto root = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  MutatePvProofChildrenForTest(*root, [&](auto& children) { children[0].second = root; });
  damaged.actual_root = root;
  ExpectUnknown(damaged, "proof_cycle");
  MutatePvProofChildrenForTest(*root, [&](auto& children) { children.clear(); });
  root = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  auto child = std::make_shared<PvProofCertificateNode>(*root->Children()[0].second);
  MutatePvProofChildrenForTest(*root, [&](auto& children) { children[0].second = child; });
  MutatePvProofChildrenForTest(*child, [&](auto& children) { children[0].second = root; });
  damaged.actual_root = root;
  ExpectUnknown(damaged, "proof_cycle");
  MutatePvProofChildrenForTest(*child, [&](auto& children) { children.clear(); });
}

TEST_F(PvInterpositionCertificateTest, RejectsStopAndBoundedWorkWithoutMutatingEvidence) {
  ExpectUnknown(evidence_, "stop", 2 * kPvProofCertificateNodeLimit, kAlwaysFalse);
  ExpectUnknown(evidence_, "node_cap", 0);
  ExpectUnknown(evidence_, "node_cap", 1);
  EXPECT_TRUE(VerifyBatchViaRuleProof(*n_, evidence_, kAlwaysTrue));
}

TEST_F(PvInterpositionCertificateTest, RejectsStopAfterLastProofReadBeforeReturningVerified) {
  std::uint64_t all_calls = 0;
  PvInterpositionVerificationStatus completed;
  ASSERT_TRUE(VerifyBatchViaRuleProof(
      *n_, evidence_,
      [&] {
        ++all_calls;
        return true;
      },
      &completed));
  ASSERT_EQ(completed.reads, 9U);
  ASSERT_EQ(completed.checks, all_calls);
  ASSERT_GT(all_calls, completed.reads);
  std::uint64_t calls = 0;
  PvInterpositionVerificationStatus stopped;
  const auto before = n_.Pos().sfen();
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n_, evidence_, [&] { return ++calls < all_calls; }, &stopped));
  EXPECT_STREQ(stopped.reason, "stop");
  EXPECT_EQ(stopped.reads, completed.reads);
  EXPECT_EQ(calls, all_calls);
  EXPECT_EQ(n_.Pos().sfen(), before);
}

TEST_F(PvInterpositionCertificateTest, RejectsStopAtFirstCandidateGeometryAfterFullLegalRead) {
  const auto reads = evidence_.actual_root->NodeCount();
  std::uint64_t calls = 0;
  PvInterpositionVerificationStatus status;
  const auto before = n_.Pos().sfen();
  // ReadRule 先頭の Checkpoint 分だけ 1 回多い。
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n_, evidence_, [&] { return ++calls <= reads + 1; }, &status));
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_EQ(status.reads, reads);
  EXPECT_EQ(n_.Pos().sfen(), before);
}

TEST_F(PvInterpositionCertificateTest, PositiveBaselineKeepsLongInvalidResponsesAndRejectsScalarReplacement) {
  TestNode n{"8k/6+P2/8p/9/9/9/9/9/R8 b Prb 1", NodeType::kOrNode};
  nodes_ = 0;
  n.Pos().set_nodes(&nodes_);
  SearchMonitor bounded{Span<std::atomic_uint64_t*>{counters_}, &stop_, 1, 1000, 200, 50000, 1};
  auto solving = std::make_unique<SearchCore>(bounded, tt_, moves_, 0, false, false, 1, false);
  solving->PushExpansion(*n, VisitState::kFirstVisit, MateLen{15}, ExactLenTag{});
  const auto searched = solving->IterativeDeepeningSearch(*n, {});
  solving->PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  const auto attack_scope = n->DoMoveScoped(searched.GetProvenData().pv_move);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    const auto value = tt_.Retrieve<LookupMode::kExactLen>(node).result;
    return value.Pn() == 0 ? std::optional<Move>{value.GetProvenData().pv_move} : std::nullopt;
  };
  const auto actual = ReadBoundedPvProofCertificate(*n, MateLen{15}, guide, kAlwaysTrue);
  ASSERT_TRUE(actual);
  const auto batch =
      RecordPvInterpositionBatch(*n, actual->root, [&](Move drop) -> std::optional<PvVirtualCaptureEvidence> {
        const auto edge = std::find_if(actual->root->Children().begin(), actual->root->Children().end(),
                                       [&](const auto& child) { return child.first == drop; });
        if (edge == actual->root->Children().end() || edge->second->Children().size() != 1) {
          return std::nullopt;
        }
        const auto drop_scope = n->DoMoveScoped(drop);
        const Move capture = edge->second->Selected();
        if (is_drop(capture) || to_sq(capture) != to_sq(drop)) {
          return std::nullopt;
        }
        const auto capture_scope = n->DoMoveScoped(capture);
        const PieceType piece = move_dropped_piece(drop);
        n.Pos().steal_hand(piece);
        const auto restore = Defer([&] { n.Pos().give_hand(piece); });
        const auto adjusted = ReadBoundedPvProofCertificate(
            *n, MateLen::Zero(), [](const Node&) -> std::optional<Move> { return std::nullopt; }, kAlwaysTrue);
        if (!adjusted) {
          return std::nullopt;
        }
        return PvVirtualCaptureEvidence{capture, edge->second->Children().front().second, adjusted->root,
                                        adjusted->resolution.update.len};
      });
  ASSERT_TRUE(batch);
  tt_.Clear();
  ASSERT_GT(batch->valid_len, MateLen::Zero());
  ASSERT_TRUE(batch->baseline_proof);
  const auto long_row = std::find_if(batch->candidates.begin(), batch->candidates.end(), [&](const auto& row) {
    return row.invalid && row.child_rule_upper + 1 > batch->valid_len + 3;
  });
  ASSERT_NE(long_row, batch->candidates.end());
  EXPECT_FALSE(long_row->removed);
  PvInterpositionVerificationStatus status;
  const auto checked = VerifyBatchViaRuleProof(*n, *batch, kAlwaysTrue, &status);
  ASSERT_TRUE(checked) << status.reason;
  EXPECT_GE(*checked, long_row->child_rule_upper + 1);
  auto mixed = *batch;
  const auto index = std::distance(batch->candidates.begin(), long_row);
  mixed.candidates[index].child_rule_upper = MateLen{1};
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n, mixed, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "unverified_child_rule");
  PvRuleCompositionCoverage coverage;
  const auto composed = ReadComposedPvRuleProof(*n, actual->root, kAlwaysTrue, coverage, status);
  ASSERT_TRUE(composed) << status.reason;
  ASSERT_TRUE(VerifyPvRuleProof(*n, composed, kAlwaysTrue, &status));
  ASSERT_TRUE(composed->batch);
  auto retained = std::make_shared<PvRuleProofNode>();
  retained->actual_root = actual->root;
  retained->kind = PvRuleProofKind::kAndAll;
  for (const auto& row : composed->batch->candidates) {
    retained->and_children.push_back(row.child_rule_proof);
    retained->rule_upper = std::max(retained->rule_upper, row.child_rule_proof->rule_upper + 1);
  }
  ASSERT_TRUE(VerifyPvRuleProof(*n, retained, kAlwaysTrue, &status)) << status.reason;
  EXPECT_EQ(actual->root->Update().len, MateLen{6});
  EXPECT_EQ(retained->rule_upper, MateLen{4});  // 全応手を残しても、完成子Rの短縮が親へ伝わる。
  std::vector<std::pair<Move, MateResolution>> retained_projections;
  for (const auto& child : retained->and_children) {
    ASSERT_TRUE(child->projection);
    const auto index = retained_projections.size();
    retained_projections.emplace_back(actual->root->Children()[index].first, *child->projection);
  }
  const auto preferred = SelectTighterActualPvTie(actual->root, retained->and_children);
  retained->projection = ComposePvRuleProjection(*n, retained->rule_upper, retained_projections, false, preferred);
  ASSERT_TRUE(retained->projection);
  ASSERT_TRUE(retained->projection->witness);
  EXPECT_NE(retained->projection->witness->GetMove(), actual->root->Selected());
  EXPECT_EQ(retained->projection->update.len, MateLen{4});
  EXPECT_EQ(actual->root->Update().len, MateLen{6});  // 元Hと最大Hのwitnessは不変。
  ASSERT_TRUE(VerifyPvRuleProof(*n, retained, kAlwaysTrue, &status)) << status.reason;
}

}  // namespace komori::search
namespace komori::search {
namespace {
// 形だけの無効合G*5dの捕獲枝。実子はR*5bを選ぶので、捕獲直後のnative H/Rがなければ除外上界がない。
class PvFarCaptureTest : public PvInterpositionCertificateTest {
 protected:
  void SetUp() override {
    PvInterpositionCertificateTest::SetUp();
    if (HasFatalFailure()) {
      return;
    }
    drop_ = make_move_drop(GOLD, SQ_54, WHITE);
    const auto row = std::find_if(evidence_.candidates.begin(), evidence_.candidates.end(),
                                  [&](const auto& candidate) { return candidate.move == drop_; });
    ASSERT_NE(row, evidence_.candidates.end());
    index_ = static_cast<std::size_t>(row - evidence_.candidates.begin());
    const auto drop_scope = n_->DoMoveScoped(drop_);
    for (const Move move : MoveList<LEGAL_ALL>{n_.Pos()}) {
      if (!is_drop(move) && to_sq(move) == SQ_54) {
        capture_ = move;
      }
    }
    ASSERT_NE(capture_, MOVE_NONE);
    const auto capture_scope = n_->DoMoveScoped(capture_);
    // 捕獲直後は玉方手番で、5aの玉は逃げも合駒もない。native Hは0になる。
    const auto native = ReadBoundedPvProofCertificate(
        *n_, MateLen::Zero(), [](const Node&) -> std::optional<Move> { return std::nullopt; }, kAlwaysTrue);
    ASSERT_TRUE(native);
    ASSERT_EQ(native->root->Update().len, MateLen::Zero());
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto rule = ReadComposedPvRuleProof(*n_, native->root, kAlwaysTrue, coverage, status);
    ASSERT_TRUE(rule) << status.reason;
    far_ = PvVirtualCaptureEvidence{capture_, native->root, nullptr, MateLen::Zero()};
    far_.native_rule_proof = rule;
  }

  // 捕獲直後のnative H/Rを付けて、全行の除外を組み直した記録。
  PvInterpositionBatchEvidence WithFarCapture(const PvVirtualCaptureEvidence& far) const {
    auto batch = evidence_;
    batch.candidates[index_].far_capture = far;
    detail::ComposeInterpositionBatch(batch);
    return batch;
  }

  void ExpectRejected(const PvVirtualCaptureEvidence& far, const char* reason) {
    SCOPED_TRACE(reason);
    const auto batch = WithFarCapture(far);
    ExpectUnknown(batch, reason);
  }

  Move drop_{MOVE_NONE};
  Move capture_{MOVE_NONE};
  std::size_t index_{};
  PvVirtualCaptureEvidence far_;
};
}  // namespace

TEST_F(PvFarCaptureTest, NativeRuleRemovesStaticInvalidRowOnBatch) {
  const auto& row = evidence_.candidates[index_];
  ASSERT_EQ(detail::ClassifyPvInterpositionDrop(row), detail::DropInvalidity::kStatic);
  ASSERT_NE(row.actual_child->Selected(), capture_);  // 実子の選択辺には捕獲がない。
  EXPECT_FALSE(row.removed);
  EXPECT_FALSE(detail::FixedCaptureInterpositionBranchUpper(row));

  const auto batch = WithFarCapture(far_);
  EXPECT_EQ(detail::FarCaptureBranchUpper(drop_, far_), std::optional{MateLen{2}});
  EXPECT_EQ(detail::FixedCaptureInterpositionBranchUpper(batch.candidates[index_]), std::optional{MateLen{2}});
  EXPECT_TRUE(batch.candidates[index_].removed);
  PvInterpositionVerificationStatus status;
  EXPECT_TRUE(VerifyBatchViaRuleProof(*n_, batch, kAlwaysTrue, &status)) << status.reason;
}

TEST_F(PvFarCaptureTest, BatchRejectsBrokenEvidence) {
  auto broken = far_;
  broken.capture = MOVE_NONE;
  ExpectRejected(broken, "far_capture");
  broken = far_;
  broken.adjusted_proof = far_.native_proof;
  ExpectRejected(broken, "far_capture_reference");
  broken = far_;
  broken.comparison_upper = MateLen{1};
  ExpectRejected(broken, "far_capture_reference");
  broken = far_;
  broken.native_proof = evidence_.candidates[index_].actual_child;
  ExpectRejected(broken, "virtual_dependency_cycle");
  auto rule = std::make_shared<PvRuleProofNode>(*far_.native_rule_proof);
  rule->rule_upper = rule->rule_upper + 2;
  broken = far_;
  broken.native_rule_proof = rule;
  ExpectRejected(broken, "virtual_native_rule_reference");
  rule = std::make_shared<PvRuleProofNode>(*far_.native_rule_proof);
  rule->actual_root = std::make_shared<PvProofCertificateNode>(*far_.native_proof);
  broken.native_rule_proof = rule;
  ExpectRejected(broken, "virtual_native_rule_reference");

  // 仮想比較が要る距離1の行には付けられない。
  const auto direct = std::find_if(evidence_.candidates.begin(), evidence_.candidates.end(),
                                   [](const auto& row) { return detail::NeedsInterpositionVirtualProof(row); });
  ASSERT_NE(direct, evidence_.candidates.end());
  auto batch = evidence_;
  const auto direct_index = static_cast<std::size_t>(direct - evidence_.candidates.begin());
  batch.candidates[direct_index].far_capture = far_;
  ExpectUnknown(batch, "unexpected_far_capture");
}

TEST_F(PvFarCaptureTest, AcquireRecertifiesProviderEvidence) {
  const auto before = n_.Pos().sfen();
  const auto acquire = [&](const std::function<std::optional<PvVirtualCaptureEvidence>()>& make,
                           PvInterpositionVerificationStatus& status) {
    std::uint64_t calls = 0;
    const std::function<bool()> consume = kAlwaysTrue;  // replayは参照で保持する。
    detail::InterpositionProofReplay replay{
        *n_,
        2 * kPvProofCertificateNodeLimit,
        consume,
        status,
        {},
        {},
        {},
        kPvProofReadDepthLimit,
        false,
        false,
        [&](Node& native, Move drop, Move capture, MateLen max_len) -> std::optional<PvVirtualCaptureEvidence> {
          ++calls;
          EXPECT_EQ(drop, drop_);
          EXPECT_EQ(capture, capture_);
          EXPECT_EQ(max_len, MateLen{1});
          EXPECT_EQ(native.GetNodeType(), NodeType::kAndNode);
          return make();
        }};
    const auto result = replay.AcquireFarCapture(drop_, MateLen{1});
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(n_.Pos().sfen(), before);
    return result;
  };
  PvInterpositionVerificationStatus status;
  const auto accepted = acquire([&] { return std::optional{far_}; }, status);
  ASSERT_TRUE(accepted) << status.reason;
  EXPECT_EQ(accepted->native_rule_proof, far_.native_rule_proof);

  const auto reject = [&](PvVirtualCaptureEvidence broken, const char* reason) {
    SCOPED_TRACE(reason);
    PvInterpositionVerificationStatus rejected;
    EXPECT_FALSE(acquire([&] { return std::optional{broken}; }, rejected));
    EXPECT_STREQ(rejected.reason, reason);
  };
  auto broken = far_;
  broken.capture = make_move_drop(GOLD, SQ_54, BLACK);
  reject(broken, "far_capture_reference");
  broken = far_;
  broken.adjusted_proof = far_.native_proof;
  reject(broken, "far_capture_reference");
  auto rule = std::make_shared<PvRuleProofNode>(*far_.native_rule_proof);
  rule->rule_upper = rule->rule_upper + 2;
  broken = far_;
  broken.native_rule_proof = rule;
  reject(broken, "virtual_native_rule_reference");
}
// 別の経路(path_key)で組んだnative H/Rを同じ盤面のこの経路へ流用する誤用は、reader再認証で退ける。
// 台帳が共有するのは探索ヒントと失敗記録だけで、証拠はこの再認証を各経路で通す。
TEST_F(PvFarCaptureTest, RejectsEvidenceBuiltOnAnotherPath) {
  Position other_pos;
  StateInfo other_si;
  other_pos.set("3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", &other_si, Threads[0]);
  Node other{other_pos, NodeType::kOrNode, 77, 4};  // 同じ履歴・同じ盤面でpath_keyだけが違う。
  const std::vector<Move> history{n_->MovesFromStart().begin(), n_->MovesFromStart().end()};
  for (const Move move : history) {
    other.DoMove(move);
  }
  ASSERT_EQ(other.BoardKey(), n_->BoardKey());
  ASSERT_NE(other.GetPathKey(), n_->GetPathKey());
  PvVirtualCaptureEvidence foreign{capture_, nullptr, nullptr, MateLen::Zero()};
  {
    const auto drop_scope = other.DoMoveScoped(drop_);
    const auto capture_scope = other.DoMoveScoped(capture_);
    const auto native = ReadBoundedPvProofCertificate(
        other, MateLen::Zero(), [](const Node&) -> std::optional<Move> { return std::nullopt; }, kAlwaysTrue);
    ASSERT_TRUE(native);
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto rule = ReadComposedPvRuleProof(other, native->root, kAlwaysTrue, coverage, status);
    ASSERT_TRUE(rule) << status.reason;
    foreign.native_proof = native->root;
    foreign.native_rule_proof = rule;
  }
  // 別経路の証拠は、その経路自身では通る(証拠自体は正しい)。
  {
    PvInterpositionVerificationStatus own;
    const std::function<bool()> consume = kAlwaysTrue;
    detail::InterpositionProofReplay replay{other, 2 * kPvProofCertificateNodeLimit, consume, own};
    EXPECT_TRUE(replay.ReadFarCapture(drop_, foreign)) << own.reason;
  }
  // この経路(path_keyが違う)では、H/Rのどちらも文脈が合わず退けられる。
  const auto batch = WithFarCapture(foreign);
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n_, batch, kAlwaysTrue));
}
}  // namespace komori::search
