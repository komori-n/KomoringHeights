#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "search/pv_interposition_certificate_fixture.hpp"

namespace komori::search {
TEST_F(PvInterpositionCertificateTest, CompletedActualProofRemainsAvailableWithoutUnprovedRuleAdoption) {
  TestNode original{"3pkp3/3p1p3/5G3/9/4r3R/9/9/9/4K4 b g 1", NodeType::kOrNode};
  PvProofCertificate actual{MateResolution{parent_actual_->Update(), parent_actual_->Witness(), true},
                            parent_actual_->NodeCount(), parent_actual_};
  ASSERT_TRUE(
      HasCompletedPvProofRootContract(*original, actual, MateLen{3}, std::nullopt, 2 * kPvProofCertificateNodeLimit));
  EXPECT_FALSE(
      HasCompletedPvProofRootContract(*original, actual, MateLen{1}, std::nullopt, 2 * kPvProofCertificateNodeLimit));
  CertifiedRepairState state;
  ASSERT_TRUE(state.Retain(actual));
  ASSERT_EQ(state.proofs.size(), 1U);
  EXPECT_EQ(state.FindActualRoot(actual.root->Context(), MateLen{3}), actual.root);
  EXPECT_FALSE(state.FindActualRoot(actual.root->Context(), MateLen{1}));
  EXPECT_TRUE(state.FindSearchSeed(*original, MateLen{4}));
  EXPECT_FALSE(state.FindSearchSeed(*original, MateLen{3}));
  EXPECT_TRUE(state.RegisterAttempt(actual.root->Context(), MateLen{1}));
  EXPECT_EQ(state.FindActualRoot(actual.root->Context(), MateLen{3}), actual.root);
}

TEST_F(PvShortInterpositionCertificateTest, OwnedRuleRetentionKeepsActualHistoryAndRejectsSoftOrWorseDisplay) {
  const auto before = n_.Pos().sfen();
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto soft = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, status);
  ASSERT_TRUE(soft);
  ASSERT_TRUE(VerifyPvRuleProof(*n_, soft, kAlwaysTrue, &status));
  CertifiedRepairState state;
  ASSERT_TRUE(state.RetainRule(*n_, soft, kAlwaysTrue));
  ASSERT_EQ(state.rule_proofs.size(), 1U);
  EXPECT_FALSE(state.rule_proofs[0].strict);
  EXPECT_TRUE(state.rule_proofs[0].capture_terminal);
  EXPECT_TRUE(state.rule_proofs[0].quality_admitted);
  EXPECT_EQ(state.rule_proofs[0].root->actual_root->Update().len, MateLen{2});
  auto all = std::make_shared<PvRuleProofNode>();
  all->actual_root = evidence_.actual_root;
  all->kind = PvRuleProofKind::kAndAll;
  std::vector<std::pair<Move, MateResolution>> children;
  for (const auto& row : soft->batch->candidates) {
    all->and_children.push_back(row.child_rule_proof);
    all->rule_upper = std::max(all->rule_upper, row.child_rule_upper + 1);
    children.emplace_back(row.move, *row.child_rule_proof->projection);
  }
  all->projection = ComposePvRuleProjection(*n_, all->rule_upper, children, false);
  ASSERT_TRUE(all->projection);
  ASSERT_TRUE(VerifyPvRuleProof(*n_, all, kAlwaysTrue, &status)) << status.reason;
  ASSERT_TRUE(state.RetainRule(*n_, all, kAlwaysTrue));
  const auto owned = state.FindRule(*n_, MateLen{2}, &*all->projection);
  ASSERT_TRUE(owned);
  EXPECT_EQ(owned->root, all);
  EXPECT_TRUE(owned->line_verified);
  EXPECT_TRUE(owned->strict);
  EXPECT_EQ(owned->display_len, 2U);
  EXPECT_TRUE(CanAdoptOwnedPvRuleProof(*owned, MateLen{2}));
  EXPECT_FALSE(CanAdoptOwnedPvRuleProof(*owned, MateLen{1}));
  auto damaged = *owned;
  ++damaged.actual_unused;
  EXPECT_FALSE(CanAdoptOwnedPvRuleProof(damaged, MateLen{2}));
  damaged = *owned;
  damaged.strict = false;
  EXPECT_FALSE(CanAdoptOwnedPvRuleProof(damaged, MateLen{2}));
  EXPECT_EQ(owned->actual_unused, 1U);
  EXPECT_TRUE(HasStrictPvRuleDisplay(*n_, *all->projection, kAlwaysTrue));
  const auto saved = *owned;
  state.rule_proofs[1].history.clear();
  EXPECT_FALSE(state.FindRule(*n_, MateLen{2}, &*all->projection));
  state.rule_proofs[1] = saved;
  ASSERT_TRUE(state.FindRule(*n_, MateLen{2}, &*all->projection));
  state.rule_proofs[1].sfen += " changed";
  EXPECT_FALSE(state.FindRule(*n_, MateLen{2}, &*all->projection));
  CertifiedRepairState stopped;
  std::uint64_t calls = 0;
  EXPECT_FALSE(stopped.RetainRule(*n_, all, [&] { return ++calls != 3; }));
  EXPECT_TRUE(stopped.rule_proofs.empty());
  calls = 0;
  EXPECT_FALSE(stopped.RetainRule(*n_, soft, [&] { return ++calls != 2; }));
  EXPECT_TRUE(stopped.rule_proofs.empty());  // R0の表示検査直前の一度のstopも成功へ復帰しない。
  CertifiedRepairState full;
  full.rule_proofs.assign(CertifiedRepairState::kCapacity, state.rule_proofs[0]);
  EXPECT_FALSE(full.RetainRule(*n_, all, kAlwaysTrue));
  EXPECT_TRUE(full.RegisterAttempt(evidence_.actual_root->Context(), MateLen{1}));
  EXPECT_EQ(n_.Pos().sfen(), before);
}

TEST_F(PvInterpositionCertificateTest, FullHIndexRollsToParentWithoutLosingChildOrBorrowedSnapshot) {
  CertifiedRepairState state;
  const auto child = evidence_.actual_root;
  PvProofCertificate child_proof{MateResolution{child->Update(), child->Witness(), true, nullptr}, 0, child};
  // fillersは索引容量metadataだけ。これらを全AND証明と主張しない。
  for (std::size_t i = 0; i + 1 < CertifiedRepairState::kCapacity; ++i) {
    auto filler = std::make_shared<PvProofCertificateNode>(*child);
    MutatePvCompletedContextForTest(*filler, [&](auto& value) { value.path_key ^= i + 1; });
    ASSERT_TRUE(state.Retain(PvProofCertificate{child_proof.resolution, 0, filler}));
  }
  ASSERT_TRUE(state.Retain(child_proof));
  const auto lease = state.FindSearchSeed(*n_, child->Update().len + 1);
  ASSERT_TRUE(lease);
  const auto child_context = child->Context();
  const PvProofCertificate parent{MateResolution{parent_actual_->Update(), parent_actual_->Witness(), true, nullptr}, 0,
                                  parent_actual_};
  ASSERT_TRUE(state.Retain(parent));
  EXPECT_EQ(state.proofs.size() + state.rule_proofs.size(), CertifiedRepairState::kCapacity);
  EXPECT_FALSE(state.FindActualRoot(child_context, child->Update().len));
  EXPECT_EQ(state.proofs.back().root->Children().front().second, child);
  EXPECT_EQ(lease->root, child);
  EXPECT_EQ(lease->resolution.update.len, child->Update().len);
  // 消えた索引の代わりに数値を採用しない。同じ元履歴だけを既存readerへ再認証する。
  PvProofCertificateReadDiagnostics diagnostics;
  diagnostics.certified_reuse = [&](const Node&, MateLen) { return lease->root; };
  PvProofCertificateReadStatus status;
  const auto unknown = [](const Node&) -> std::optional<Move> { return std::nullopt; };
  const auto recertified = ReadBoundedPvProofCertificate(*n_, child->Update().len, unknown, kAlwaysTrue, std::nullopt,
                                                         &status, &diagnostics);
  ASSERT_TRUE(recertified) << status.reason;
  EXPECT_EQ(recertified->root, child);
  EXPECT_STREQ(status.reason, "certified");
  Node other{n_.Pos(), NodeType::kAndNode, n_->GetPathKey() ^ 1, n_->GetDepth()};
  EXPECT_NE(other.GetPathKey(), child_context[1]);
  EXPECT_FALSE(ReadBoundedPvProofCertificate(other, child->Update().len, unknown, kAlwaysTrue, std::nullopt, &status,
                                             &diagnostics));
  state.proofs.clear();
  EXPECT_EQ(lease->root->Context(), child_context);  // 索引のerase/reallocation/clear後も所有snapshotは有効。
}

TEST_F(PvInterpositionCertificateTest, FullIndexCannotReplaceSameContextCopyWithoutSharedChildOwnership) {
  CertifiedRepairState state;
  const auto child = evidence_.actual_root;
  for (std::size_t i = 0; i < CertifiedRepairState::kCapacity; ++i) {
    auto root = std::make_shared<PvProofCertificateNode>(*child);
    MutatePvCompletedContextForTest(*root, [&](auto& value) { value.path_key ^= i + 1; });
    ASSERT_TRUE(
        state.Retain(PvProofCertificate{MateResolution{root->Update(), root->Witness(), true, nullptr}, 0, root}));
  }
  auto copied_parent = std::make_shared<PvProofCertificateNode>(*parent_actual_);
  // 同contextのcopyでも、保持索引の実graphを直接所有する親ではない。
  MutatePvProofChildrenForTest(*copied_parent, [&](auto& children) {
    children.front().second = std::make_shared<PvProofCertificateNode>(*child);
  });
  const auto saved_first = state.proofs.front().root;
  EXPECT_FALSE(state.Retain(PvProofCertificate{
      MateResolution{copied_parent->Update(), copied_parent->Witness(), true, nullptr}, 0, copied_parent}));
  EXPECT_EQ(state.proofs.size(), CertifiedRepairState::kCapacity);
  EXPECT_EQ(state.proofs.front().root, saved_first);
  EXPECT_TRUE(state.RegisterAttempt(child->Context(), MateLen{1}));
  EXPECT_FALSE(state.RegisterAttempt(child->Context(), MateLen{1}));
}

TEST_F(PvInterpositionCertificateTest, FullRIndexKeepsBorrowedRuleAndRequiresRevalidationAfterEviction) {
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto soft = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(soft);
  ASSERT_TRUE(soft->batch);
  auto child = std::make_shared<PvRuleProofNode>();
  child->actual_root = evidence_.actual_root;
  child->kind = PvRuleProofKind::kAndAll;
  std::vector<std::pair<Move, MateResolution>> children;
  for (const auto& row : soft->batch->candidates) {
    child->and_children.push_back(row.child_rule_proof);
    child->rule_upper = std::max(child->rule_upper, row.child_rule_upper + 1);
    children.emplace_back(row.move, *row.child_rule_proof->projection);
  }
  child->projection = ComposePvRuleProjection(*n_, child->rule_upper, children, false);
  ASSERT_TRUE(child->projection);
  ASSERT_TRUE(VerifyPvRuleProof(*n_, child, kAlwaysTrue, &verify));
  CertifiedRepairState state;
  ASSERT_TRUE(state.RetainRule(*n_, child, kAlwaysTrue));
  const auto lease = state.FindRule(*n_, child->rule_upper);
  ASSERT_TRUE(lease);
  EXPECT_TRUE(lease->strict);
  const auto original = state.rule_proofs.front();
  state.rule_proofs.clear();
  for (std::size_t i = 0; i + 1 < CertifiedRepairState::kCapacity; ++i) {
    auto actual = std::make_shared<PvProofCertificateNode>(*child->actual_root);
    MutatePvCompletedContextForTest(*actual, [&](auto& value) { value.path_key ^= i + 1; });
    auto rule = std::make_shared<PvRuleProofNode>(*child);
    rule->actual_root = actual;
    auto filler = original;
    filler.root = rule;
    state.rule_proofs.push_back(std::move(filler));
  }
  state.rule_proofs.push_back(original);
  n_->UndoMove();
  auto parent = std::make_shared<PvRuleProofNode>();
  parent->actual_root = parent_actual_;
  parent->kind = PvRuleProofKind::kOr;
  parent->or_child = child;
  parent->rule_upper = child->rule_upper + 1;
  parent->projection =
      ComposePvRuleProjection(*n_, parent->rule_upper, {{parent_actual_->Selected(), *child->projection}}, false);
  ASSERT_TRUE(parent->projection);
  ASSERT_TRUE(VerifyPvRuleProof(*n_, parent, kAlwaysTrue, &verify));
  unsigned calls = 0;
  EXPECT_FALSE(state.RetainRule(*n_, parent, [&] { return ++calls != 2; }));
  EXPECT_EQ(state.rule_proofs.back().root, child);  // 中断した新規保持では既存索引を消さない。
  ASSERT_TRUE(state.RetainRule(*n_, parent, kAlwaysTrue));
  EXPECT_EQ(state.proofs.size() + state.rule_proofs.size(), CertifiedRepairState::kCapacity);
  const auto parent_lease = state.FindRule(*n_, parent->rule_upper);
  ASSERT_TRUE(parent_lease);
  EXPECT_EQ(parent_lease->root->or_child, lease->root);
  EXPECT_EQ(parent_lease->root->actual_root->Children().front().second, lease->root->actual_root);
  n_->DoMove(parent_actual_->Selected());
  EXPECT_FALSE(state.FindRule(*n_, child->rule_upper));
  EXPECT_TRUE(CanAdoptOwnedPvRuleProof(*lease, child->rule_upper));
  Node other{n_.Pos(), NodeType::kAndNode, n_->GetPathKey() ^ 1, n_->GetDepth()};
  EXPECT_FALSE(state.FindRule(other, child->rule_upper));
  state.rule_proofs.clear();
  EXPECT_TRUE(VerifyPvRuleProof(*n_, lease->root, kAlwaysTrue, &verify));
  CertifiedRepairState recertified;
  ASSERT_TRUE(recertified.RetainRule(*n_, lease->root, kAlwaysTrue));
  ASSERT_TRUE(recertified.FindRule(*n_, child->rule_upper));
}

TEST(CertifiedRepairState, LongCompletedRuleDisplayRetainsStopAndHistoryChecks) {
  // 完成reader入口の表示保持契約だけを検査する。線形fixtureを全AND証明とは主張しない。
  // 2枚の竜で同じ局面を繰り返さずに玉を追って詰ます合法な131手で、旧128手制限による保持拒否を再現する。
  ::TestNode n{"4k4/9/9/9/9/9/9/9/+R3K3+R b - 1", NodeType::kOrNode};
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  const auto depth = n->GetDepth();
  const auto context = detail::InterpositionProofContext(*n);
  std::istringstream text{
      "1i1a 5a4b 1a5a 4b4c 5a4b 4c3d 4b3c 3d4e 3c3f 4e5d 3f5f 5d4c 9i9c 4c4b 5f5b 4b3a 5b2b "
      "3a4a 9c4c 4a5a 2b3a 5a6b 4c7c 6b5b 3a2b 5b5a 2b6b 5a4a 6b5b 4a3a 5b2b 3a4a 2b1a 4a5b "
      "7c8b 5b6c 1a6a 6c5c 6a6b 5c5d 6b6d 5d4c 8b8c 4c5b 6d5c 5b6a 5c5b 6a7a 8c7c 7a8a 5b6a "
      "8a9b 6a7b 9b9a 7b7a 9a9b 7a6b 9b8a 7c8c 8a9a 8c9d 9a8a 6b5a 8a8b 5a4b 8b7c 9d8d 7c6c "
      "8d5d 6c7c 4b6b 7c8c 6b5c 8c8b 5c9c 8b7b 5d6c 7b8a 9c8c 8a9a 8c9d 9a8b 6c7c 8b8a 7c8d "
      "8a7a 8d8a 7a6b 8a7b 6b5c 7b7c 5c4b 7c4c 4b5a 4c4b 5a6a 9d6d 6a7a 4b4a 7a8b 4a4b 8b8c "
      "4b7b 8c9c 6d6c 9c9d 7b9b 9d8d 9b8a 8d9d 6c6d 9d9c 8a8d 9c9b 8d9c 9b8a 6d8d 8a7b 8d7c "
      "7b8a 9c8d 8a9b 8d9e 9b8a 7c8c 8a7a 9e9a 7a6b 9a9b 6b5a 8c8a"};
  std::string token;
  std::vector<PvNodePtr<PvWitnessNode>> nodes;
  while (text >> token) {
    const auto move = USI::to_move(n.Pos(), token);
    ASSERT_NE(move, MOVE_NONE);
    ASSERT_TRUE(n.Pos().legal(move));
    ASSERT_TRUE(n->GetNodeType() != NodeType::kOrNode || n.Pos().gives_check(move));
    auto witness = std::make_shared<PvWitnessNode>();
    witness->SetMove(move);
    EXPECT_TRUE(TrySetPvContextForTest(*witness, detail::InterpositionProofContext(*n)));
    MutatePvCompletedUpdateForTest(*witness, [&](auto& value) { value.hand = n->OrHand(); });
    nodes.push_back(std::move(witness));
    n->DoMove(move);
  }
  ASSERT_EQ(nodes.size(), 131U);
  ASSERT_TRUE(n.Pos().is_mated());
  ASSERT_EQ(Count(n->OrHand()), 0U);
  for (std::size_t i = nodes.size(); i > 0; --i) {
    n->UndoMove();
  }
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    MutatePvCompletedUpdateForTest(
        *nodes[i], [&](auto& value) { value.len = MateLen{static_cast<std::uint32_t>(nodes.size() - i)}; });
    if (i + 1 < nodes.size()) {
      nodes[i]->SetNext(nodes[i + 1]);
    }
  }
  auto actual = std::make_shared<PvProofCertificateNode>();
  EXPECT_TRUE(TrySetPvContextForTest(*actual, context));
  EXPECT_TRUE(TrySetPvUpdateForTest(*actual, nodes.front()->Update()));
  SetPvSelectedForTest(*actual, nodes.front()->GetMove());
  EXPECT_TRUE(TrySetPvWitnessForTest(*actual, nodes.front()));
  SetPvNodeCountForTest(*actual, nodes.size() + 1);
  auto rule = std::make_shared<PvRuleProofNode>();
  rule->actual_root = actual;
  rule->rule_upper = actual->Update().len;
  rule->projection = MateResolution{};
  rule->projection->has_witness = true;
  rule->projection->witness = actual->Witness();
  rule->projection->update = actual->Update();
  CertifiedRepairState state;
  ASSERT_TRUE(state.RetainRule(*n, rule, kAlwaysTrue));
  const auto owned = state.FindRule(*n, MateLen{131});
  ASSERT_NE(owned, nullptr);
  EXPECT_TRUE(owned->strict);
  EXPECT_TRUE(owned->line_verified);
  EXPECT_EQ(owned->display_len, 131U);
  EXPECT_TRUE(CanAdoptOwnedPvRuleProof(*owned, MateLen{131}));
  EXPECT_FALSE(CanAdoptOwnedPvRuleProof(*owned, MateLen{130}));
  CertifiedRepairState stopped;
  unsigned calls = 0;
  EXPECT_FALSE(stopped.RetainRule(*n, rule, [&] { return ++calls < 130; }));
  EXPECT_EQ(calls, 130U);
  EXPECT_TRUE(stopped.rule_proofs.empty());
  n->DoMove(nodes.front()->GetMove());
  EXPECT_EQ(state.FindRule(*n, MateLen{131}), nullptr);
  n->UndoMove();
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(n->GetDepth(), depth);
  // 同じ入口metadataでも、残り深さを超える表示は保持せず、再生にも進まない。
  Node limited{n.Pos(), NodeType::kOrNode, 33, kMaxDepthFromRoot - 130};
  auto limited_actual = std::make_shared<PvProofCertificateNode>(*actual);
  EXPECT_TRUE(TrySetPvContextForTest(*limited_actual, detail::InterpositionProofContext(limited)));
  auto limited_witness = std::make_shared<PvWitnessNode>(*actual->Witness());
  EXPECT_TRUE(TrySetPvContextForTest(*limited_witness, limited_actual->Context()));
  EXPECT_TRUE(TrySetPvWitnessForTest(*limited_actual, limited_witness));
  auto limited_rule = std::make_shared<PvRuleProofNode>(*rule);
  limited_rule->actual_root = limited_actual;
  limited_rule->projection->witness = limited_witness;
  CertifiedRepairState bounded;
  EXPECT_FALSE(bounded.RetainRule(limited, limited_rule, kAlwaysTrue));
  EXPECT_TRUE(bounded.rule_proofs.empty());
  EXPECT_EQ(n.Pos().sfen(), before);
}

TEST_F(PvShortInterpositionCertificateTest, OwnedCaptureTerminalRequiresExactProjectionAndCompleteCertification) {
  const auto context = detail::InterpositionProofContext(*n_);
  const auto sfen = n_.Pos().sfen();
  const std::vector<Move> history{n_->MovesFromStart().begin(), n_->MovesFromStart().end()};
  const auto digest = diagnostic::PvFixture::TableDigest(tt_);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto rule = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(rule);
  ASSERT_TRUE(VerifyPvRuleProof(*n_, rule, kAlwaysTrue, &verify));
  ASSERT_EQ(rule->rule_upper, MateLen::Zero());
  ASSERT_FALSE(IsStrictPvTerminal(*n_, {}));
  ASSERT_TRUE(HasImmediateCaptureMateTerminal(*n_, {}, kAlwaysTrue));
  CertifiedRepairState state;
  unsigned completed_calls = 0;
  ASSERT_TRUE(state.RetainRule(*n_, rule, [&] {
    ++completed_calls;
    return true;
  }));
  const auto owned = state.FindRule(*n_, rule->rule_upper, &*rule->projection);
  ASSERT_TRUE(owned);
  EXPECT_FALSE(owned->strict);
  EXPECT_TRUE(owned->capture_terminal);
  EXPECT_TRUE(owned->quality_admitted);
  EXPECT_TRUE(CanAdoptOwnedPvRuleProof(*owned, rule->rule_upper));
  const MateResolution previous{evidence_.actual_root->Update(), evidence_.actual_root->Witness(), true};
  ASSERT_EQ(previous.update.len, MateLen{2});
  ASSERT_EQ(previous.update.effective_unused, 1);
  unsigned display_calls = 0;
  const auto selected_capture = SelectPvCaptureRuleDisplay(*n_, *owned, previous, [&] {
    ++display_calls;
    return true;
  });
  ASSERT_TRUE(selected_capture);
  EXPECT_EQ(selected_capture->update.len, MateLen::Zero());
  for (unsigned cap = 0; cap < display_calls; ++cap) {
    unsigned calls = 0;
    EXPECT_FALSE(SelectPvCaptureRuleDisplay(*n_, *owned, previous, [&] { return calls++ < cap; })) << cap;
    EXPECT_EQ(n_.Pos().sfen(), sfen);
    EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
  }
  auto no_certificate = *owned;
  no_certificate.capture_terminal = false;
  EXPECT_FALSE(SelectPvCaptureRuleDisplay(*n_, no_certificate, previous, kAlwaysTrue));
  {
    const auto legal = *MoveList<LEGAL_ALL>{n_.Pos()}.begin();
    const auto changed_history = n_->DoMoveScoped(legal.move);
    EXPECT_FALSE(SelectPvCaptureRuleDisplay(*n_, *owned, previous, kAlwaysTrue));
  }

  EXPECT_FALSE(HasStrictPvRuleDisplay(*n_, *rule->projection, kAlwaysTrue));
  EXPECT_TRUE(HasCaptureMatePvRuleDisplay(*n_, *rule->projection, kAlwaysTrue));
  auto different = *rule->projection;
  ++different.update.effective_unused;
  EXPECT_FALSE(state.FindRule(*n_, rule->rule_upper, &different));
  EXPECT_FALSE(HasCaptureMatePvRuleDisplay(*n_, different, kAlwaysTrue));
  auto uncertified = *owned;
  uncertified.capture_terminal = false;
  EXPECT_FALSE(CanAdoptOwnedPvRuleProof(uncertified, rule->rule_upper));
  // 全合駒・捕獲認証の各中断点で部分成功をlookupへ登録せず、実履歴/持駒/TTを復元する。
  for (unsigned cap = 0; cap < completed_calls; ++cap) {
    CertifiedRepairState stopped;
    unsigned calls = 0;
    EXPECT_FALSE(stopped.RetainRule(*n_, rule, [&] { return calls++ < cap; }));
    EXPECT_TRUE(stopped.rule_proofs.empty());
    EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
    EXPECT_EQ(n_.Pos().sfen(), sfen);
    ASSERT_EQ(n_->MovesFromStart().size(), history.size());
    EXPECT_TRUE(std::equal(history.begin(), history.end(), n_->MovesFromStart().begin()));
  }
  EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), digest);
}

TEST_F(PvShortInterpositionCertificateTest, OwnedCaptureProjectionRejectsDifferentWitnessAndHistory) {
  n_->UndoMove();
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto rule = ReadComposedPvRuleProof(*n_, parent_actual_, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(rule);
  ASSERT_TRUE(VerifyPvRuleProof(*n_, rule, kAlwaysTrue, &verify));
  ASSERT_EQ(rule->rule_upper, MateLen{1});
  CertifiedRepairState state;
  ASSERT_TRUE(state.RetainRule(*n_, rule, kAlwaysTrue));
  ASSERT_TRUE(state.FindRule(*n_, MateLen{1}, &*rule->projection));
  ASSERT_TRUE(state.rule_proofs.front().capture_terminal);
  auto changed = *rule->projection;
  auto witness = std::make_shared<PvWitnessNode>(*changed.witness);
  witness->SetNext(changed.witness);  // 別chainを同じ手数でlookupへ持ち込む。
  changed.witness = witness;
  EXPECT_FALSE(state.FindRule(*n_, MateLen{1}, &changed));
  const auto saved = state.rule_proofs.front();
  state.rule_proofs.front().history.push_back(rule->actual_root->Selected());
  EXPECT_FALSE(state.FindRule(*n_, MateLen{1}, &*rule->projection));
  state.rule_proofs.front() = saved;
  state.rule_proofs.front().sfen += " changed";
  EXPECT_FALSE(state.FindRule(*n_, MateLen{1}, &*rule->projection));
  state.rule_proofs.front() = saved;
  n_->DoMove(rule->actual_root->Selected());
  EXPECT_FALSE(state.FindRule(*n_, MateLen{1}, &*rule->projection));
  n_->UndoMove();
  EXPECT_TRUE(state.FindRule(*n_, MateLen{1}, &*rule->projection));
}
TEST_F(PvShortInterpositionCertificateTest, SameLengthOwnedRankingPrefersPhysicalStrictBeforeUnused) {
  // 順位policyだけを検査するmetadataコピー。変更した証拠を認証/solverへ渡さない。
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto rule = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(rule);
  CertifiedRepairState state;
  ASSERT_TRUE(state.RetainRule(*n_, rule, kAlwaysTrue));
  auto capture = state.rule_proofs.front();
  ASSERT_TRUE(capture.capture_terminal);
  auto strict = capture;
  strict.strict = true;
  strict.capture_terminal = false;
  ++strict.actual_unused;
  auto strict_rule = std::make_shared<PvRuleProofNode>(*strict.root);
  ++strict_rule->projection->update.effective_unused;
  strict.root = strict_rule;
  state.rule_proofs = {capture, strict};
  ASSERT_TRUE(state.FindRule(*n_, MateLen::Zero()));
  EXPECT_TRUE(state.FindRule(*n_, MateLen::Zero())->strict);
  state.rule_proofs = {strict, capture};
  EXPECT_TRUE(state.FindRule(*n_, MateLen::Zero())->strict);
}

TEST_F(PvInterpositionCertificateTest, SparePieceCannotEnterRuleLookupOrReplaceZeroUnusedDisplay) {
  auto sfen = n_.Pos().sfen();
  const auto begin = sfen.find(' ', sfen.find(' ') + 1) + 1;
  const auto end = sfen.find(' ', begin);
  const auto hand = sfen.substr(begin, end - begin);
  sfen.replace(begin, end - begin, hand == "-" ? "P" : "P" + hand);
  TestNode spare{sfen, NodeType::kAndNode};  // 攻方の歩1枚を残す別実局面。
  nodes_ = 0;
  spare.Pos().set_nodes(&nodes_);
  CertifiedRepairProbe finite;
  const auto actual =
      core_.Certified().ReadFinitePvVirtualProof(*spare, MateLen{5}, kAlwaysTrue, 250, 50000, 128, finite);
  ASSERT_TRUE(actual) << finite.certificate_reason;
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto rule = ReadComposedPvRuleProof(*spare, actual->root, kAlwaysTrue, coverage, status);
  ASSERT_TRUE(rule);
  ASSERT_TRUE(rule->batch);
  auto all = std::make_shared<PvRuleProofNode>();
  all->actual_root = actual->root;
  all->kind = PvRuleProofKind::kAndAll;
  std::vector<std::pair<Move, MateResolution>> children;
  for (const auto& row : rule->batch->candidates) {
    all->and_children.push_back(row.child_rule_proof);
    all->rule_upper = std::max(all->rule_upper, row.child_rule_upper + 1);
    children.emplace_back(row.move, *row.child_rule_proof->projection);
  }
  all->projection = ComposePvRuleProjection(*spare, all->rule_upper, children, false);
  ASSERT_TRUE(all->projection);
  ASSERT_TRUE(VerifyPvRuleProof(*spare, all, kAlwaysTrue, &status)) << status.reason;
  CertifiedRepairState state;
  ASSERT_TRUE(state.RetainRule(*spare, all, kAlwaysTrue));
  ASSERT_EQ(state.rule_proofs.size(), 1U);
  EXPECT_TRUE(state.rule_proofs[0].strict);
  EXPECT_GT(state.rule_proofs[0].actual_unused, 0U);
  EXPECT_TRUE(state.rule_proofs[0].quality_admitted);
  EXPECT_TRUE(CanAdoptOwnedPvRuleProof(state.rule_proofs[0], MateLen::MaxLen()));
  EXPECT_FALSE(state.FindRule(*spare, MateLen::MaxLen(), nullptr, true));
  EXPECT_TRUE(state.FindRule(*spare, MateLen::MaxLen()));
  EXPECT_TRUE(HasStrictPvRuleDisplay(*spare, *all->projection, kAlwaysTrue));
  EXPECT_FALSE(HasStrictPvRuleDisplay(*spare, *all->projection, kAlwaysFalse));
}

TEST_F(PvShortInterpositionCertificateTest, RuleProjectionRejectsHandSpareAndActualWitnessSubstitution) {
  n_->UndoMove();
  const auto before = n_.Pos().sfen();
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto rule = ReadComposedPvRuleProof(*n_, parent_actual_, kAlwaysTrue, coverage, status);
  ASSERT_TRUE(rule) << status.reason;
  ASSERT_TRUE(rule->projection);
  ASSERT_TRUE(VerifyPvRuleProof(*n_, rule, kAlwaysTrue, &status)) << status.reason;
  EXPECT_EQ(rule->rule_upper, MateLen{1});
  EXPECT_EQ(rule->projection->update.len, MateLen{1});
  EXPECT_EQ(rule->actual_root->Update().len, MateLen{3});
  MovesFromRoot line;
  for (auto w = rule->projection->witness; w; w = w->Next()) {
    line.Push(w->GetMove());
  }
  EXPECT_TRUE(ValidatePvSuffix(*n_, line, nullptr));
  EXPECT_FALSE(IsStrictPvTerminal(*n_, line));  // R0の全除外は実終端ではない。
  auto damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->projection->update.hand = rule->projection->update.hand + Hand{1};
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_projection");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  ++damaged->projection->update.unused;
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_projection");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->projection->witness = parent_actual_->Witness();
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_projection");
  EXPECT_EQ(n_.Pos().sfen(), before);
}

TEST_F(PvInterpositionCertificateTest, OrProjectionPreservesOwnedWitnessAndRejectsIncompleteChild) {
  n_->UndoMove();
  const auto before = detail::InterpositionProofContext(*n_);
  const auto sfen = n_.Pos().sfen();
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto rule = ReadComposedPvRuleProof(*n_, parent_actual_, kAlwaysTrue, coverage, status);
  ASSERT_TRUE(rule) << status.reason;
  ASSERT_TRUE(rule->projection);
  ASSERT_TRUE(rule->or_child);
  ASSERT_TRUE(rule->or_child->projection);
  const Move move = parent_actual_->Selected();
  const auto child = *rule->or_child->projection;
  const auto composed = ComposePvRuleProjection(*n_, rule->rule_upper, {{move, child}}, false);
  ASSERT_TRUE(composed);
  EXPECT_TRUE(SamePvRuleProjection(*composed, *rule->projection));
  ASSERT_TRUE(composed->witness);
  EXPECT_EQ(composed->witness->Next(), child.witness);
  EXPECT_FALSE(ComposePvRuleProjection(*n_, rule->rule_upper, {}, false));
  EXPECT_FALSE(ComposePvRuleProjection(*n_, rule->rule_upper, {{move, child}, {move, child}}, false));
  EXPECT_FALSE(ComposePvRuleProjection(*n_, rule->rule_upper + 2, {{move, child}}, false));
  EXPECT_FALSE(ComposePvRuleProjection(*n_, rule->rule_upper, {{MOVE_NONE, child}}, false));
  for (unsigned field = 0; field < 5; ++field) {
    auto damaged = child;
    if (field == 0) {
      damaged.has_witness = false;
    } else if (field == 1) {
      damaged.update.pn = 1;
    } else if (field == 2) {
      damaged.update.dn = 1;
    } else if (field == 3) {
      damaged.update.repetition_start = 0;
    } else {
      damaged.update.hand = Hand{1};  // 元ORの持駒にない歩の証明要求。
    }
    EXPECT_FALSE(ComposePvRuleProjection(*n_, rule->rule_upper, {{move, damaged}}, false)) << field;
  }
  EXPECT_EQ(detail::InterpositionProofContext(*n_), before);
  EXPECT_EQ(n_.Pos().sfen(), sfen);
}

TEST_F(PvInterpositionCertificateTest, AllResponsesProofRejectsMissingForeignScalarAndCyclicChildren) {
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto complete = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, status);
  ASSERT_TRUE(complete);
  ASSERT_TRUE(complete->batch);
  auto retained = std::make_shared<PvRuleProofNode>();
  retained->actual_root = evidence_.actual_root;
  retained->kind = PvRuleProofKind::kAndAll;
  for (const auto& row : complete->batch->candidates) {
    retained->and_children.push_back(row.child_rule_proof);
    retained->rule_upper = std::max(retained->rule_upper, row.child_rule_proof->rule_upper + 1);
  }
  ASSERT_EQ(retained->and_children.size(), evidence_.actual_root->Children().size());
  const auto before = n_.Pos().sfen();
  const auto path = n_->GetPathKey();
  const auto checked = VerifyPvRuleProof(*n_, retained, kAlwaysTrue, &status);
  ASSERT_TRUE(checked) << status.reason;
  EXPECT_EQ(*checked, MateLen{2});  // 全応手保持。除外したR0と別証拠。
  EXPECT_EQ(complete->rule_upper, MateLen{2});
  auto damaged = std::make_shared<PvRuleProofNode>(*retained);
  damaged->and_children.pop_back();
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_structure");
  damaged = std::make_shared<PvRuleProofNode>(*retained);
  damaged->and_children[0] = retained->and_children[1];
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_child_reference");
  damaged = std::make_shared<PvRuleProofNode>(*retained);
  damaged->rule_upper = MateLen::Zero();
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_upper");
  damaged = std::make_shared<PvRuleProofNode>(*retained);
  damaged->and_children[0] = damaged;
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_cycle");
  damaged->and_children.clear();
  ASSERT_TRUE(VerifyPvRuleProof(*n_, retained, kAlwaysTrue, &status));
  const auto work = status.reads;
  EXPECT_FALSE(VerifyPvRuleProof(*n_, retained, kAlwaysTrue, &status, work - 1));
  EXPECT_STREQ(status.reason, "node_cap");
  std::uint64_t checkpoints = 0;
  ASSERT_TRUE(VerifyPvRuleProof(
      *n_, retained,
      [&] {
        ++checkpoints;
        return true;
      },
      &status));
  for (std::uint64_t stop_at = 1; stop_at <= checkpoints; ++stop_at) {
    std::uint64_t calls = 0;
    EXPECT_FALSE(VerifyPvRuleProof(*n_, retained, [&] { return ++calls != stop_at; }, &status));
    EXPECT_STREQ(status.reason, "stop");
  }
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(n_->GetPathKey(), path);
}

TEST_F(PvInterpositionCertificateTest, LooseSolverRuleUpperDoesNotRejectExplicitActualHeightCap) {
  std::map<PvWitnessContext, Move> moves;
  const auto index = [&](auto&& self, const auto& proof) -> void {
    moves.emplace(proof->Context(), proof->Selected());
    for (const auto& edge : proof->Children()) {
      self(self, edge.second);
    }
  };
  index(index, evidence_.actual_root);
  const auto guide = [&](const Node& n) -> std::optional<Move> {
    const auto it = moves.find(detail::InterpositionProofContext(n));
    return it == moves.end() ? std::nullopt : std::optional<Move>{it->second};
  };
  const auto loose = tt::SearchResult::MakeProven(n_->OrHand(), MateLen{4}, 0);
  EXPECT_FALSE(CanReadPvActualCertificate(loose, MateLen{2}, std::nullopt));
  ASSERT_TRUE(CanReadPvActualCertificate(loose, MateLen{2}, MateLen{2}));
  const auto actual = ReadBoundedPvProofCertificate(*n_, MateLen{2}, guide, kAlwaysTrue);
  ASSERT_TRUE(actual);
  EXPECT_EQ(actual->root->Update().len, MateLen{2});
  EXPECT_EQ(actual->root->Children().size(), evidence_.actual_root->Children().size());
  ASSERT_TRUE(CanReadPvActualCertificate(loose, MateLen{1}, MateLen{1}));
  EXPECT_FALSE(ReadBoundedPvProofCertificate(*n_, MateLen{1}, guide, kAlwaysTrue));
  EXPECT_FALSE(CanReadPvActualCertificate(tt::SearchResult::MakeUnknown(1, 1), MateLen{2}, MateLen{2}));
}

TEST_F(PvInterpositionCertificateTest, ComposesRuleFromActualThreeWithCompletedChildReferences) {
  n_->UndoMove();
  const auto before = n_.Pos().sfen();
  const std::vector<Move> history(n_->MovesFromStart().begin(), n_->MovesFromStart().end());
  PvInterpositionVerificationStatus recorded, verified;
  const auto proof = RecordPvRuleProof(*n_, parent_actual_, kAlwaysTrue, &recorded);
  ASSERT_TRUE(proof) << recorded.reason;
  EXPECT_STREQ(recorded.reason, "recorded");
  const auto rule = VerifyPvRuleProof(*n_, proof, kAlwaysTrue, &verified);
  ASSERT_TRUE(rule) << verified.reason;
  EXPECT_EQ(*rule, MateLen{3});
  EXPECT_EQ(parent_actual_->Update().len, MateLen{3});
  ASSERT_TRUE(proof->or_child);
  ASSERT_TRUE(proof->or_child->batch);
  EXPECT_EQ(proof->or_child->rule_upper, MateLen{2});
  unsigned removed = 0;
  for (const auto& row : proof->or_child->batch->candidates) {
    ASSERT_TRUE(row.child_rule_proof);
    EXPECT_EQ(row.child_rule_proof->actual_root, row.actual_child);
    removed += row.removed;
  }
  EXPECT_EQ(removed, 2U);
  EXPECT_EQ(proof->or_child->batch->candidates.size(), 3U);
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ((std::vector<Move>{n_->MovesFromStart().begin(), n_->MovesFromStart().end()}), history);
}

TEST_F(PvInterpositionCertificateTest, BottomUpCompositionReusesOnlyCompletedChildrenAndCannotSeedParent) {
  n_->UndoMove();
  const auto before = n_.Pos().sfen();
  const auto path = n_->GetPathKey();
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto rule = ReadComposedPvRuleProof(*n_, parent_actual_, kAlwaysTrue, coverage, status);
  ASSERT_TRUE(rule) << status.reason;
  EXPECT_STREQ(status.reason, "verified");
  EXPECT_EQ(rule->rule_upper, MateLen{3});
  EXPECT_EQ(coverage.actual_nodes, parent_actual_->NodeCount());
  EXPECT_EQ(coverage.fallback_actual, 0U);
  EXPECT_GT(coverage.removed, 0U);
  // 補正V0生成の実読取1だけが加わり、実部分木を規則nodeごとに再読しない。
  EXPECT_EQ(status.reads, parent_actual_->NodeCount() + 1);
  ASSERT_TRUE(VerifyPvRuleProof(*n_, rule, kAlwaysTrue, &status));
  PvProofCertificate actual{MateResolution{parent_actual_->Update(), parent_actual_->Witness(), true},
                            parent_actual_->NodeCount(), parent_actual_};
  EXPECT_TRUE(
      HasCompletedPvProofRootContract(*n_, actual, rule->rule_upper, std::nullopt, 2 * kPvProofCertificateNodeLimit));
  EXPECT_FALSE(
      HasCompletedPvProofRootContract(*n_, actual, MateLen{2}, std::nullopt, 2 * kPvProofCertificateNodeLimit));
  CertifiedRepairState state;
  ASSERT_TRUE(state.Retain(actual));
  EXPECT_FALSE(state.FindSearchSeed(*n_, MateLen{2}));
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(n_->GetPathKey(), path);
}

TEST_F(PvInterpositionCertificateTest, BottomUpStopCapAndCorruptHeightRemainUnknown) {
  const auto before = n_.Pos().sfen();
  const auto path = n_->GetPathKey();
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  std::uint64_t total = 0;
  ASSERT_TRUE(ReadComposedPvRuleProof(
      *n_, evidence_.actual_root,
      [&] {
        ++total;
        return true;
      },
      coverage, status));
  const auto reads = status.reads;
  EXPECT_TRUE(ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, status, reads));
  EXPECT_FALSE(ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, status, reads - 1));
  EXPECT_STREQ(status.reason, "node_cap");
  for (std::uint64_t stop_at = 1; stop_at <= total; ++stop_at) {
    std::uint64_t calls = 0;
    EXPECT_FALSE(
        ReadComposedPvRuleProof(*n_, evidence_.actual_root, [&] { return ++calls != stop_at; }, coverage, status));
    EXPECT_STREQ(status.reason, "stop");
    EXPECT_FALSE(coverage.complete);
    EXPECT_EQ(n_.Pos().sfen(), before);
    EXPECT_EQ(n_->GetPathKey(), path);
  }
  auto corrupted = std::make_shared<PvProofCertificateNode>(*evidence_.actual_root);
  MutatePvCompletedUpdateForTest(*corrupted, [&](auto& value) { value.len = MateLen{4}; });
  EXPECT_FALSE(ReadComposedPvRuleProof(*n_, corrupted, kAlwaysTrue, coverage, status));
  EXPECT_STREQ(status.reason, "height_or_count");
}

TEST_F(PvInterpositionCertificateTest, RuleVerificationRejectsScalarAndMissingChildOrVirtualReferences) {
  PvInterpositionVerificationStatus status;
  const auto proof = RecordPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, &status);
  ASSERT_TRUE(proof) << status.reason;
  ASSERT_TRUE(VerifyPvRuleProof(*n_, proof, kAlwaysTrue, &status));
  auto damaged = std::make_shared<PvRuleProofNode>(*proof);
  damaged->rule_upper = MateLen{1};
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_upper");
  damaged = std::make_shared<PvRuleProofNode>(*proof);
  auto& row = damaged->batch->candidates.front();
  row.child_rule_proof.reset();
  row.child_rule_upper = MateLen::Zero();
  detail::ComposeInterpositionBatch(*damaged->batch);
  damaged->rule_upper = damaged->batch->rule_upper;
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "unverified_child_rule");
  damaged = std::make_shared<PvRuleProofNode>(*proof);
  const auto virtual_row = std::find_if(damaged->batch->candidates.begin(), damaged->batch->candidates.end(),
                                        [](const auto& item) { return item.virtual_capture.has_value(); });
  ASSERT_NE(virtual_row, damaged->batch->candidates.end());
  virtual_row->virtual_capture.reset();
  EXPECT_FALSE(VerifyPvRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "missing_virtual_proof");
}

TEST_F(PvInterpositionCertificateTest, RuleCyclesAndWrongContextRemainUnknown) {
  n_->UndoMove();
  PvInterpositionVerificationStatus status;
  const auto proof = RecordPvRuleProof(*n_, parent_actual_, kAlwaysTrue, &status);
  ASSERT_TRUE(proof) << status.reason;
  auto cycle = std::make_shared<PvRuleProofNode>(*proof);
  cycle->or_child = cycle;
  EXPECT_FALSE(VerifyPvRuleProof(*n_, cycle, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_cycle");
  cycle->or_child.reset();
  n_.Pos().steal_hand(GOLD);
  {
    const auto restore = Defer([&] { n_.Pos().give_hand(GOLD); });
    EXPECT_FALSE(VerifyPvRuleProof(*n_, proof, kAlwaysTrue, &status));
    EXPECT_STREQ(status.reason, "proof_context");
  }
  EXPECT_TRUE(VerifyPvRuleProof(*n_, proof, kAlwaysTrue, &status));
}

TEST_F(PvInterpositionCertificateTest, AndRuleAndVirtualComparisonDependenciesRejectCyclesByReason) {
  PvInterpositionVerificationStatus status;
  const auto rule = RecordPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, &status);
  ASSERT_TRUE(rule);
  auto cycle = std::make_shared<PvRuleProofNode>(*rule);
  cycle->batch->candidates.front().child_rule_proof = cycle;
  EXPECT_FALSE(VerifyPvRuleProof(*n_, cycle, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_cycle");
  cycle->batch->candidates.front().child_rule_proof.reset();
  const auto index = std::distance(evidence_.candidates.begin(), VirtualRow());
  auto damaged = evidence_;
  damaged.candidates[index].virtual_capture->adjusted_proof = damaged.actual_root;
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "virtual_dependency_cycle");
  damaged = evidence_;
  damaged.candidates[index].virtual_capture->native_proof = damaged.candidates[index].actual_child;
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n_, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "virtual_dependency_cycle");
}

TEST_F(PvInterpositionCertificateTest, IndependentFiniteNativeAndAdjustedProofsValidateNonterminalUpper) {
  // 単純な角の玉・飛車・桂・金。非成のcapture後は1手の玉逃げと金の王手が必要。
  TestNode n{"9/9/9/R7k/6NN1/5GN1p/6G2/6N2/4K4 w g 1", NodeType::kAndNode};
  nodes_ = 0;
  n.Pos().set_nodes(&nodes_);
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  CertifiedRepairProbe root_status;
  const auto actual =
      core_.Certified().ReadFinitePvVirtualProof(*n, MateLen{15}, kAlwaysTrue, 250, 50000, 128, root_status);
  ASSERT_TRUE(actual) << root_status.search_reason << "/" << root_status.certificate_reason
                      << " pn=" << root_status.result.Pn() << " dn=" << root_status.result.Dn()
                      << " len=" << root_status.search_len << " nodes=" << root_status.search_nodes;
  EXPECT_FALSE(root_status.table);
  ASSERT_GE(actual->root->Update().len, MateLen{2});
  std::optional<PvVirtualCaptureEvidence> last;
  const auto batch =
      RecordPvInterpositionBatch(*n, actual->root, [&](Move drop) -> std::optional<PvVirtualCaptureEvidence> {
        const auto edge = std::find_if(actual->root->Children().begin(), actual->root->Children().end(),
                                       [&](const auto& item) { return item.first == drop; });
        if (edge == actual->root->Children().end()) {
          return std::nullopt;
        }
        const auto drop_scope = n->DoMoveScoped(drop);
        const Move capture = USI::to_move(n.Pos(), "9d2d");
        if (!MoveList<LEGAL_ALL>{n.Pos()}.contains(capture) || !n.Pos().gives_check(capture) ||
            to_sq(capture) != to_sq(drop)) {
          return std::nullopt;
        }
        const auto capture_scope = n->DoMoveScoped(capture);
        const auto native_context = detail::InterpositionProofContext(*n);
        CertifiedRepairProbe native_status, adjusted_status;
        const MateLen cap = edge->second->Update().len + 1;  // 完成実子から導いた上界。参照手数は入力にしない。
        const auto native =
            core_.Certified().ReadFinitePvVirtualProof(*n, cap, kAlwaysTrue, 250, 50000, 128, native_status);
        if (!native) {
          return std::nullopt;
        }
        EXPECT_FALSE(native_status.table);
        EXPECT_TRUE(native_status.context_restored);
        EXPECT_GT(native->root->Update().len, MateLen::Zero());
        EXPECT_LE(native->root->Update().len, cap);
        const PieceType piece = move_dropped_piece(drop);
        n.Pos().steal_hand(piece);
        const auto restore = Defer([&] { n.Pos().give_hand(piece); });
        const auto adjusted_context = detail::InterpositionProofContext(*n);
        EXPECT_NE(native_context[2], adjusted_context[2]);
        EXPECT_NE(native_context[3], adjusted_context[3]);
        const auto adjusted =
            core_.Certified().ReadFinitePvVirtualProof(*n, cap, kAlwaysTrue, 250, 50000, 128, adjusted_status);
        if (!adjusted) {
          return std::nullopt;
        }
        EXPECT_FALSE(adjusted_status.table);
        EXPECT_TRUE(adjusted_status.context_restored);
        EXPECT_GT(adjusted->root->Update().len, MateLen::Zero());
        EXPECT_LE(adjusted->root->Update().len, cap);
        last = PvVirtualCaptureEvidence{capture, native->root, adjusted->root, adjusted->root->Update().len};
        return last;
      });
  ASSERT_TRUE(batch);
  ASSERT_TRUE(last);
  PvInterpositionVerificationStatus status;
  ASSERT_TRUE(VerifyBatchViaRuleProof(*n, *batch, kAlwaysTrue, &status)) << status.reason;
  const auto row = std::find_if(batch->candidates.begin(), batch->candidates.end(),
                                [](const auto& item) { return item.virtual_capture.has_value(); });
  ASSERT_NE(row, batch->candidates.end());
  PvRuleCompositionCoverage composed_coverage;
  std::uint64_t provider_calls = 0;
  const auto composed = ReadComposedPvRuleProof(
      *n, actual->root, kAlwaysTrue, composed_coverage, status, 2 * kPvProofCertificateNodeLimit,
      [&](Node& native, Move, Move capture, const auto& completed_native,
          MateLen) -> std::optional<PvVirtualCaptureEvidence> {
        ++provider_calls;
        EXPECT_EQ(detail::InterpositionProofContext(native), last->native_proof->Context());
        return PvVirtualCaptureEvidence{capture, completed_native ? completed_native : last->native_proof,
                                        last->adjusted_proof, last->adjusted_proof->Update().len};
      });
  ASSERT_TRUE(composed) << status.reason;
  EXPECT_GT(provider_calls, 0U);
  EXPECT_GT(composed_coverage.nonterminal_virtual, 0U);
  ASSERT_TRUE(VerifyPvRuleProof(*n, composed, kAlwaysTrue, &status)) << status.reason;
  PvRuleCompositionCoverage incomplete_coverage;
  const auto incomplete_rule = ReadComposedPvRuleProof(
      *n, actual->root, kAlwaysTrue, incomplete_coverage, status, 2 * kPvProofCertificateNodeLimit, {},
      [](Node&, const auto&, const auto& plan) { return !plan.missing.empty(); }, actual->root->Update().len - 1);
  ASSERT_TRUE(incomplete_rule) << status.reason;
  ASSERT_EQ(incomplete_coverage.selected_comparisons.size(), 1U);
  EXPECT_TRUE(incomplete_coverage.selected_comparisons.front().completed);
  EXPECT_GT(incomplete_coverage.selected_comparisons.front().missing_after, 0U);
  ASSERT_EQ(incomplete_rule->kind, PvRuleProofKind::kInterpositions);
  ASSERT_TRUE(incomplete_rule->batch);
  EXPECT_EQ(incomplete_rule->batch->rule_version, 2U);
  EXPECT_TRUE(incomplete_coverage.complete);
  EXPECT_EQ(incomplete_rule->batch->candidates.size(), actual->root->Children().size());
  MateLen retained_upper{MateLen::Zero()};
  for (const auto& child : incomplete_rule->batch->candidates) {
    if (detail::NeedsInterpositionVirtualProof(child) && !child.virtual_capture) {
      EXPECT_FALSE(child.removed);
    }
    if (!child.removed) {
      retained_upper = std::max(retained_upper, child.child_rule_upper + 1);
    }
  }
  EXPECT_EQ(incomplete_rule->rule_upper, retained_upper);
  EXPECT_LE(retained_upper, actual->root->Update().len);
  EXPECT_TRUE(VerifyPvRuleProof(*n, incomplete_rule, kAlwaysTrue, &status)) << status.reason;
  bool acquisition_enabled = false;
  PvRuleCompositionCoverage selected_coverage;
  const auto selected_rule = ReadComposedPvRuleProof(
      *n, actual->root, kAlwaysTrue, selected_coverage, status, 2 * kPvProofCertificateNodeLimit,
      [&](Node& native, Move, Move capture, const auto& completed_native,
          MateLen) -> std::optional<PvVirtualCaptureEvidence> {
        if (!acquisition_enabled) {
          return std::nullopt;
        }
        EXPECT_EQ(detail::InterpositionProofContext(native), last->native_proof->Context());
        return PvVirtualCaptureEvidence{capture, completed_native ? completed_native : last->native_proof,
                                        last->adjusted_proof, last->adjusted_proof->Update().len};
      },
      [&](Node&, const auto&, const auto& plan) {
        acquisition_enabled = !plan.missing.empty();
        return acquisition_enabled;  // 小テストの取得policy。完成比較の検証契約は変更しない。
      },
      actual->root->Update().len - 1);
  ASSERT_TRUE(selected_rule) << status.reason;
  // queryなしでも索引だけの初回providerからselectorを経て、同じ全証明付きVを再取得する。
  acquisition_enabled = false;
  std::uint64_t deferred_missing_calls = 0, deferred_completed_calls = 0, deferred_selector_calls = 0;
  PvRuleCompositionCoverage deferred_coverage;
  const auto deferred_rule = ReadComposedPvRuleProof(
      *n, actual->root, kAlwaysTrue, deferred_coverage, status, 2 * kPvProofCertificateNodeLimit,
      [&](Node&, Move, Move capture, const auto& completed_native, MateLen) -> std::optional<PvVirtualCaptureEvidence> {
        if (!acquisition_enabled) {
          ++deferred_missing_calls;
          return std::nullopt;
        }
        ++deferred_completed_calls;
        return PvVirtualCaptureEvidence{capture, completed_native ? completed_native : last->native_proof,
                                        last->adjusted_proof, last->adjusted_proof->Update().len};
      },
      [&](Node&, const auto& draft, const auto& plan) {
        ++deferred_selector_calls;
        if (!plan.missing.empty()) {
          EXPECT_EQ(draft.rule_version, 1U);  // selector前は未完成draft。version2判定では通常取得へ届かない。
          const auto proposed = detail::PlanPvFixedBaselineAcquisitionRows(draft, plan.max_len);
          for (const auto index : proposed) {
            EXPECT_TRUE(detail::NeedsInterpositionVirtualProof(draft.candidates[index]));
            EXPECT_FALSE(draft.candidates[index].virtual_capture);
          }
        }
        acquisition_enabled = !plan.missing.empty();
        return acquisition_enabled;
      });
  ASSERT_TRUE(deferred_rule) << status.reason;
  EXPECT_GT(deferred_selector_calls, 0U);
  EXPECT_GT(deferred_missing_calls, 0U);
  EXPECT_GT(deferred_completed_calls, 0U);
  EXPECT_GT(deferred_coverage.nonterminal_virtual, 0U);
  EXPECT_TRUE(deferred_coverage.selected_comparisons.empty());
  EXPECT_TRUE(VerifyPvRuleProof(*n, deferred_rule, kAlwaysTrue, &status)) << status.reason;
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  // 次のqueryを局所停止しても、先行の完成Rとその全AND証明を保全する。
  const auto selected_upper = selected_rule->rule_upper;
  const auto selected_projection = selected_rule->projection;
  PvRuleCompositionCoverage stopped_finer_coverage;
  PvInterpositionVerificationStatus stopped_finer_status;
  std::uint64_t finer_checks = 0;
  EXPECT_FALSE(ReadComposedPvRuleProof(
      *n, actual->root, [&] { return ++finer_checks < 3; }, stopped_finer_coverage, stopped_finer_status,
      2 * kPvProofCertificateNodeLimit, {}, {}, MateLen::Zero()));
  EXPECT_STREQ(stopped_finer_status.reason, "stop");
  EXPECT_EQ(selected_rule->rule_upper, selected_upper);
  ASSERT_TRUE(selected_rule->projection);
  EXPECT_EQ(selected_rule->projection->witness, selected_projection->witness);
  EXPECT_EQ(selected_rule->projection->update.len, selected_projection->update.len);
  EXPECT_TRUE(VerifyPvRuleProof(*n, selected_rule, kAlwaysTrue, &status)) << status.reason;
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  ASSERT_EQ(selected_coverage.selected_comparisons.size(), 1U);
  EXPECT_TRUE(selected_coverage.selected_comparisons.front().completed);
  EXPECT_EQ(selected_coverage.selected_comparisons.front().missing_after, 0U);
  EXPECT_TRUE(VerifyPvRuleProof(*n, selected_rule, kAlwaysTrue, &status)) << status.reason;
  EXPECT_GT(row->virtual_capture->comparison_upper, MateLen::Zero());
  const auto fixed_capture_upper = detail::FixedCaptureInterpositionBranchUpper(*row);
  ASSERT_TRUE(fixed_capture_upper);
  EXPECT_EQ(*fixed_capture_upper, row->virtual_capture->native_proof->Update().len + 2);
  auto comparison_only = *row;
  comparison_only.child_rule_upper = MateLen::Zero();
  comparison_only.virtual_capture->comparison_upper = MateLen::Zero();
  EXPECT_EQ(detail::FixedCaptureInterpositionBranchUpper(comparison_only), fixed_capture_upper);
  const auto index = std::distance(batch->candidates.begin(), row);
  auto damaged = *batch;
  damaged.candidates[index].virtual_capture->adjusted_proof = last->native_proof;
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "proof_context");
  ASSERT_TRUE(batch->baseline_proof);
  damaged = *batch;
  damaged.candidates[index].virtual_capture->adjusted_proof = batch->baseline_proof;
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "virtual_dependency_cycle");
  damaged = *batch;
  damaged.candidates[index].virtual_capture->comparison_upper = MateLen::Zero();
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "virtual_upper");
  // Vの実証明に祖先への参照を挿入する。正しい途中contextを経てproof_cycleへ到達する。
  auto proof_cycle = std::make_shared<PvProofCertificateNode>(*last->native_proof);
  ASSERT_EQ(proof_cycle->Children().size(), 1U);
  auto middle = std::make_shared<PvProofCertificateNode>(*proof_cycle->Children().front().second);
  ASSERT_EQ(middle->Children().size(), 1U);
  MutatePvProofChildrenForTest(*proof_cycle, [&](auto& children) { children.front().second = middle; });
  MutatePvProofChildrenForTest(*middle, [&](auto& children) { children.front().second = proof_cycle; });
  damaged = *batch;
  damaged.candidates[index].virtual_capture->native_proof = proof_cycle;
  EXPECT_FALSE(VerifyBatchViaRuleProof(*n, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "proof_cycle");
  MutatePvProofChildrenForTest(*middle, [&](auto& children) { children.front().second.reset(); });
  MutatePvProofChildrenForTest(*proof_cycle, [&](auto& children) { children.clear(); });
  EXPECT_EQ(n.Pos().sfen(), before);
}

TEST_F(PvInterpositionCertificateTest, PartialBatchWithoutIndependentBaselineRetainsEveryCompletedChild) {
  auto partial = evidence_;
  partial.rule_version = 2;
  for (auto& row : partial.candidates) {
    row.virtual_capture.reset();
  }
  detail::ComposeInterpositionBatch(partial);
  EXPECT_EQ(partial.valid_len, MateLen::Zero());
  MateLen all_upper{MateLen::Zero()};
  for (const auto& row : partial.candidates) {
    EXPECT_FALSE(row.removed);
    all_upper = std::max(all_upper, row.child_rule_upper + 1);
  }
  EXPECT_EQ(partial.rule_upper, all_upper);
  PvInterpositionVerificationStatus status;
  const auto verified = VerifyBatchViaRuleProof(*n_, partial, kAlwaysTrue, &status);
  ASSERT_TRUE(verified) << status.reason;
  EXPECT_EQ(*verified, all_upper);
}

TEST_F(PvShortInterpositionCertificateTest, FixedBaselineKeepsUnknownAndRecomputesThresholdAfterChildChange) {
  auto batch = MakeSupportSelectionDraft();
  const auto completed = VirtualRow();
  ASSERT_NE(completed, evidence_.candidates.end());
  // 合法局面の完成捕獲を選択計算に使う。比較用Cは選択処理の仮値で、認証へ渡さない。
  batch.candidates[1].move = completed->move;
  batch.candidates[1].distance = completed->distance;
  batch.candidates[1].defender_effect = completed->defender_effect;
  batch.candidates[1].cross_point = completed->cross_point;
  batch.rule_version = 2;
  batch.candidates[1].virtual_capture = completed->virtual_capture;
  detail::ComposeInterpositionBatch(batch);
  EXPECT_EQ(batch.valid_len, MateLen{2});
  EXPECT_TRUE(batch.candidates[1].removed);
  EXPECT_FALSE(batch.candidates[0].removed);
  EXPECT_FALSE(batch.candidates[2].invalid);
  EXPECT_FALSE(batch.candidates[2].removed);
  EXPECT_EQ(batch.rule_upper, MateLen{4});
  batch.candidates[1].child_rule_upper = MateLen{5};
  detail::ComposeInterpositionBatch(batch);
  EXPECT_TRUE(batch.candidates[1].removed);  // 固定捕獲2手は、子C6でもB2+3以内。
  EXPECT_EQ(batch.rule_upper, MateLen{4});
  const auto capture = batch.candidates[1].virtual_capture->capture;
  batch.candidates[1].virtual_capture->capture = MOVE_NONE;
  detail::ComposeInterpositionBatch(batch);
  EXPECT_FALSE(batch.candidates[1].removed);  // 捕獲不明なら旧除外を持ち越さない。
  EXPECT_EQ(batch.rule_upper, MateLen{6});
  batch.candidates[1].virtual_capture->capture = capture;
  batch.candidates[1].child_rule_upper = MateLen{3};
  batch.candidates[0].child_rule_upper = MateLen::Zero();
  detail::ComposeInterpositionBatch(batch);
  EXPECT_TRUE(batch.candidates[1].removed);  // C4 = B1+3。
  batch.candidates[0].child_rule_upper = MateLen{1};
  batch.candidates.erase(batch.candidates.begin());
  detail::ComposeInterpositionBatch(batch);
  EXPECT_EQ(batch.valid_len, MateLen::Zero());
  EXPECT_FALSE(batch.candidates[0].removed);  // 未比較応手を相互のBにしない。
  EXPECT_FALSE(batch.candidates[1].removed);
  batch.candidates[0].virtual_capture->comparison_upper = MateLen{8};  // 不適格Vの数値対照。
  detail::ComposeInterpositionBatch(batch);
  EXPECT_EQ(batch.valid_len, MateLen::Zero());  // V>Cでも仮想比較依存の支持応手にはしない。
  EXPECT_FALSE(batch.candidates[0].invalid);
  EXPECT_FALSE(batch.candidates[0].removed);
}

// 返却則6手の局面と2手の局面。前者の G*2d は取った駒を返した局面が6手で、基準4手を超える。
TEST_F(PvInterpositionCertificateTest, RuleUpperKeepsDropsWhoseReturnedMateExceedsBaseline) {
  struct Case {
    const char* sfen;
    MateLen actual_cap;
    MateLen rule_upper;
  };
  for (const auto& [sfen, actual_cap, rule_upper] :
       {Case{"7nl/9/5+P1n1/6R1k/7Pp/5RPL1/nns2L1p1/sss6/bb7 w L4g13p 1", MateLen{6}, MateLen{6}},
        Case{"9/7gl/7n1/6R1k/7Pp/7p1/nn1g4N/ssss5/rbbg5 w G3l15p 1", MateLen{4}, MateLen{2}}}) {
    SCOPED_TRACE(sfen);
    TestNode n{sfen, NodeType::kAndNode};
    n.Pos().set_nodes(&nodes_);
    CertifiedRepairProbe actual_probe;
    const auto actual =
        core_.Certified().ReadFinitePvVirtualProof(*n, actual_cap, kAlwaysTrue, 5000, 2000000, 50000, actual_probe);
    ASSERT_TRUE(actual);
    const PvVirtualProofProvider provider = [&](Node& native, Move drop, Move capture, const auto& completed,
                                                MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
      PvNodePtr<const PvProofCertificateNode> native_proof = completed;
      CertifiedRepairProbe native_probe, adjusted_probe;
      if (!native_proof) {
        const auto proof =
            core_.Certified().ReadFinitePvVirtualProof(native, cap, kAlwaysTrue, 2000, 500000, 50000, native_probe);
        if (!proof) {
          return std::nullopt;
        }
        native_proof = proof->root;
      }
      const auto restore_hand = StealHandScoped(native, move_dropped_piece(drop));
      const auto adjusted =
          core_.Certified().ReadFinitePvVirtualProof(native, cap, kAlwaysTrue, 2000, 500000, 50000, adjusted_probe);
      if (!adjusted) {
        return std::nullopt;
      }
      return PvVirtualCaptureEvidence{capture, native_proof, adjusted->root, adjusted->root->Update().len};
    };
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto rule = ReadComposedPvRuleProof(*n, actual->root, kAlwaysTrue, coverage, status, 200000, provider);
    ASSERT_TRUE(rule) << status.reason;
    EXPECT_EQ(coverage.missing_virtual, 0U);
    EXPECT_EQ(rule->rule_upper, rule_upper);
    EXPECT_EQ(VerifyPvRuleProof(*n, rule, kAlwaysTrue), std::optional{rule_upper});
  }
}

// 返却則8手の局面。1d1c は最短4手だが、4c3b を選ばない6手の完成証明もある。6手を基準とみなすと、返却局面が6手の
// L*2d まで除いて6手を認証する。
TEST_F(PvInterpositionCertificateTest, RuleUpperIsNotShortenedByLooseBaselineProof) {
  TestNode n{"8+P/9/5+P1n1/6R1k/7Pp/5RPp1/gn1g1L2N/bsss5/gbsg5 w Ll12p 1", NodeType::kAndNode};
  n.Pos().set_nodes(&nodes_);
  std::string loose_sfen;
  Move loose_move = MOVE_NONE;
  {
    const auto escape = n->DoMoveScoped(USI::to_move(n.Pos(), "1d1c"));
    const auto check = n->DoMoveScoped(USI::to_move(n.Pos(), "L*1d"));
    const auto reply = n->DoMoveScoped(USI::to_move(n.Pos(), "1c2b"));
    loose_sfen = n.Pos().sfen();
    loose_move = USI::to_move(n.Pos(), "1a2a");
  }
  for (const bool loose : {false, true}) {
    SCOPED_TRACE(loose);
    const auto guide = [&](const Node& current) -> std::optional<Move> {
      if (loose && current.Pos().sfen() == loose_sfen) {
        return loose_move;
      }
      TestNode copy{current.Pos().sfen(), NodeType::kOrNode};
      copy.Pos().set_nodes(&nodes_);
      memo_exact::ExactSolver solver{100000, memo_exact::ExactSolver::Clock::time_point::max()};
      const int len = solver.Shortest(*copy, 7);
      return len > 0 ? std::optional{solver.MovesWithin(*copy, len).front()} : std::nullopt;
    };
    const auto read = [&](Node& node) { return ReadBoundedPvProofCertificate(node, MateLen{8}, guide, kAlwaysTrue); };
    const auto actual = read(*n);
    ASSERT_TRUE(actual);
    const PvVirtualProofProvider provider = [&](Node& native, Move drop, Move capture, const auto& completed,
                                                MateLen) -> std::optional<PvVirtualCaptureEvidence> {
      const auto restore_hand = StealHandScoped(native, move_dropped_piece(drop));
      const auto adjusted = read(native);
      return completed && adjusted ? std::optional{PvVirtualCaptureEvidence{capture, completed, adjusted->root,
                                                                            adjusted->root->Update().len}}
                                   : std::nullopt;
    };
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto rule = ReadComposedPvRuleProof(*n, actual->root, kAlwaysTrue, coverage, status, 200000, provider);
    ASSERT_TRUE(rule) << status.reason;
    ASSERT_TRUE(rule->batch);
    EXPECT_EQ(coverage.missing_virtual, 0U);
    EXPECT_EQ(rule->batch->valid_len, loose ? MateLen{6} : MateLen{4});
    EXPECT_EQ(rule->rule_upper, MateLen{8});
    EXPECT_EQ(VerifyPvRuleProof(*n, rule, kAlwaysTrue), std::optional{MateLen{8}});

    // 基準が6手に達すると偽った証拠は、合成の数値がそろっていても検証器が拒否する。
    auto forged = std::make_shared<PvRuleProofNode>(*rule);
    forged->batch->accepted_baseline = MateLen{6};
    detail::ComposeInterpositionBatch(*forged->batch);
    forged->rule_upper = forged->batch->rule_upper;
    EXPECT_EQ(forged->rule_upper, loose ? MateLen{6} : MateLen{8});
    EXPECT_EQ(VerifyPvRuleProof(*n, forged, kAlwaysTrue, &status).has_value(), !loose);
    if (loose) {
      EXPECT_STREQ(status.reason, "unconfirmed_rule_upper");
    }
  }
}

// 返却則が無駄合にするのは打合だけである。応手が移動合だけでも、無駄合の打合が混ざっても、移動合を残した2手を認証する。
TEST_F(PvInterpositionCertificateTest, RuleUpperKeepsMoveInterpositionsWithoutOtherValidReplies) {
  for (const char* sfen : {"4+B4/8k/9/7+R1/6r2/8+R/9/9/9 w N 15",
                           "lnk4+Rl/1rg1GbS2/6n2/p2Sppp1p/8b/P1p1P1P2/1+p1S1P2P/2G1G1S2/LN1K3NL w P5p 78"}) {
    SCOPED_TRACE(sfen);
    TestNode n{sfen, NodeType::kAndNode};
    n.Pos().set_nodes(&nodes_);
    memo_exact::ExactSolver solver{100000, memo_exact::ExactSolver::Clock::time_point::max()};
    EXPECT_FALSE(solver.Within(*n, 0).ok);
    EXPECT_FALSE(solver.Exhausted());

    CertifiedRepairProbe actual_probe;
    const auto actual =
        core_.Certified().ReadFinitePvVirtualProof(*n, MateLen{10}, kAlwaysTrue, 5000, 2000000, 50000, actual_probe);
    ASSERT_TRUE(actual);
    const PvVirtualProofProvider provider = [&](Node& native, Move drop, Move capture, const auto& completed,
                                                MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
      const auto restore_hand = StealHandScoped(native, move_dropped_piece(drop));
      CertifiedRepairProbe adjusted_probe;
      const auto adjusted =
          core_.Certified().ReadFinitePvVirtualProof(native, cap, kAlwaysTrue, 2000, 500000, 50000, adjusted_probe);
      return completed && adjusted ? std::optional{PvVirtualCaptureEvidence{capture, completed, adjusted->root,
                                                                            adjusted->root->Update().len}}
                                   : std::nullopt;
    };
    PvRuleCompositionCoverage coverage;
    PvInterpositionVerificationStatus status;
    const auto rule = ReadComposedPvRuleProof(*n, actual->root, kAlwaysTrue, coverage, status, 200000, provider);
    ASSERT_TRUE(rule) << status.reason;
    ASSERT_TRUE(rule->batch);
    EXPECT_EQ(coverage.missing_virtual, 0U);
    EXPECT_EQ(rule->rule_upper, MateLen{2});
    EXPECT_EQ(VerifyPvRuleProof(*n, rule, kAlwaysTrue), std::optional{MateLen{2}});

    // 移動合を無効とした証拠は、合成の数値がそろっていても検証器が拒否する。
    auto forged = std::make_shared<PvRuleProofNode>(*rule);
    for (auto& row : forged->batch->candidates) {
      row.invalid = row.invalid || !is_drop(row.move);
      row.removed = true;
    }
    forged->batch->valid_len = MateLen::Zero();
    forged->batch->baseline_move = MOVE_NONE;
    forged->batch->baseline_proof.reset();
    forged->batch->rule_upper = MateLen::Zero();
    forged->rule_upper = MateLen::Zero();
    EXPECT_FALSE(VerifyPvRuleProof(*n, forged, kAlwaysTrue, &status));
  }
}

// 基準の上界6手に対し、玉の隣の金は返却局面が4手、空中の銀は取った後が6手。どちらも上界だけでは除かない。
TEST(PvRuleSupportSelectionTest, ConfirmedCompositionRemovesOnlyWhatTheReadConfirms) {
  const auto native = [](std::uint32_t len) {
    auto proof = std::make_shared<PvProofCertificateNode>();
    MutatePvCompletedUpdateForTest(*proof, [&](auto& value) { value.len = MateLen{len}; });
    return proof;
  };
  auto batch = MakeSupportSelectionDraft();
  batch.candidates[0].child_rule_upper = MateLen{5};
  auto& gold = batch.candidates[1];
  gold.child_rule_upper = MateLen{7};
  gold.virtual_capture = PvVirtualCaptureEvidence{make_move(SQ_51, SQ_52, B_ROOK), native(4), native(4), MateLen{4}};
  auto& silver = batch.candidates[2];
  silver.move = make_move_drop(SILVER, SQ_53, WHITE);
  silver.distance = 2;
  silver.child_rule_upper = MateLen{9};
  silver.far_capture = PvVirtualCaptureEvidence{make_move(SQ_54, SQ_53, B_ROOK), native(6), nullptr, MateLen::Zero()};

  std::vector<MateLen> asked;
  const auto compose = [&](MateLen shortest_confirmed) {
    asked.clear();
    detail::ComposeConfirmedInterpositionBatch(batch, [&](MateLen upper) {
      asked.push_back(upper);
      return upper >= shortest_confirmed;
    });
  };
  compose(MateLen{6});
  EXPECT_TRUE(gold.removed);
  EXPECT_TRUE(silver.removed);
  EXPECT_EQ(batch.rule_upper, MateLen{6});
  EXPECT_EQ(asked, std::vector{MateLen{6}});

  // 銀を残すと上界は10手のままなので、金を除くのに読みは要らない。
  compose(MateLen{8});
  EXPECT_TRUE(gold.removed);
  EXPECT_FALSE(silver.removed);
  EXPECT_EQ(batch.rule_upper, MateLen{10});
  EXPECT_EQ(asked, std::vector{MateLen{6}});

  silver.child_rule_upper = MateLen{5};
  compose(MateLen{8});  // 金だけが上界を決める。
  EXPECT_FALSE(gold.removed);
  EXPECT_FALSE(silver.removed);
  EXPECT_EQ(batch.rule_upper, MateLen{8});
}

TEST(PvRuleSupportSelectionTest, FixedBaselineCountsMoveInterpositions) {
  auto batch = MakeSupportSelectionDraft();
  batch.rule_version = 2;
  auto& row = batch.candidates[1];
  row.distance = 3;
  row.child_rule_upper = MateLen{5};
  detail::ComposeInterpositionBatch(batch);
  EXPECT_TRUE(row.invalid);
  EXPECT_FALSE(row.removed);
  row.move = make_move(SQ_53, SQ_52, W_GOLD);
  detail::ComposeInterpositionBatch(batch);
  EXPECT_FALSE(row.invalid);
  EXPECT_FALSE(row.removed);
  EXPECT_EQ(batch.valid_len, MateLen{6});
}

TEST(PvFixedBaselineProofTest, PartialVirtualComparisonProducesVerifiedRuleWithKeptChildren) {
  // 金Vは完成させ、銀Vはunknownのまま保持する。玉応手が仮想比較非依存の固定支持。
  TestNode n{"9/9/9/R7k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggs 1", NodeType::kAndNode};
  const auto consume = kAlwaysTrue;
  const auto root_depth = n->GetDepth();
  // 選択した王手だけを読む有限H。2d captureを非成で残し、実の玉逃げも全応手に含める。
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    if (current.GetDepth() == root_depth + 1) {
      const auto capture = make_move(SQ_94, SQ_24, B_ROOK);
      if (MoveList<LEGAL_ALL>{current.Pos()}.contains(capture) && current.Pos().gives_check(capture) &&
          current.Pos().capture(capture)) {
        return capture;
      }
    }
    for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
      if (!current.Pos().gives_check(move)) {
        continue;
      }
      const auto scope = n->DoMoveScoped(move);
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
  PvProofCertificateReadStatus read_status;
  const auto actual = ReadBoundedPvProofCertificate(*n, MateLen{8}, guide, consume, std::nullopt, &read_status);
  ASSERT_TRUE(actual) << read_status.reason;
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  unsigned completed = 0;
  const PvVirtualProofProvider provider = [&](Node& native, Move drop, Move capture, const auto& source,
                                              MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
    if (move_dropped_piece(drop) != GOLD || !source) {
      return std::nullopt;
    }
    PvActualHandAdjustedStatus status;
    const auto hand_adjusted = RecordPvHandAdjustedActualProof(native, source, GOLD, cap, consume, status, 10000);
    if (!hand_adjusted) {
      return std::nullopt;
    }
    ++completed;
    PvVirtualCaptureEvidence evidence{capture, source, nullptr, hand_adjusted->projection.update.len};
    evidence.hand_adjusted_proof = hand_adjusted;
    return evidence;
  };
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto rule = ReadComposedPvRuleProof(*n, actual->root, consume, coverage, status, 10000, provider);
  ASSERT_TRUE(rule) << status.reason;
  ASSERT_TRUE(rule->batch);
  EXPECT_EQ(rule->batch->rule_version, 2U);
  ASSERT_GT(completed, 0U);
  EXPECT_GT(coverage.missing_virtual, 0U);
  EXPECT_GT(coverage.removed, 0U);
  EXPECT_GT(rule->batch->valid_len, MateLen::Zero());
  unsigned missing = 0;
  std::size_t missing_index = 0, virtual_index = 0;
  for (const auto& row : rule->batch->candidates) {
    ASSERT_TRUE(row.child_rule_proof);
    if (detail::NeedsInterpositionVirtualProof(row) && !row.virtual_capture) {
      ++missing;
      missing_index = &row - rule->batch->candidates.data();
      EXPECT_FALSE(row.removed);
    }
    if (row.virtual_capture) {
      virtual_index = &row - rule->batch->candidates.data();
    }
  }
  ASSERT_GT(missing, 0U);
  const auto completed_row =
      std::find_if(rule->batch->candidates.begin(), rule->batch->candidates.end(),
                   [](const auto& row) { return row.move == make_move_drop(GOLD, SQ_24, WHITE); });
  ASSERT_NE(completed_row, rule->batch->candidates.end());
  ASSERT_TRUE(completed_row->virtual_capture);
  ASSERT_TRUE(completed_row->virtual_capture->hand_adjusted_proof);
  EXPECT_GT(completed_row->virtual_capture->native_proof->Update().len, MateLen::Zero());
  EXPECT_TRUE(completed_row->removed);
  EXPECT_LE(completed_row->virtual_capture->comparison_upper, completed_row->child_rule_upper + 1);
  EXPECT_TRUE(VerifyPvRuleProof(*n, rule, consume, &status, 10000)) << status.reason;
  CertifiedRepairState retained;
  ASSERT_TRUE(retained.RetainRule(*n, rule, consume));
  ASSERT_EQ(retained.rule_proofs.size(), 1U);
  EXPECT_TRUE(retained.rule_proofs.front().strict);
  EXPECT_TRUE(CanAdoptOwnedPvRuleProof(retained.rule_proofs.front(), rule->rule_upper));
  const auto actual_height = actual->root->Update().len;
  const auto reject = [&](const auto& damaged, const char* reason) {
    EXPECT_FALSE(VerifyPvRuleProof(*n, damaged, consume, &status, 10000));
    EXPECT_STREQ(status.reason, reason);
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ(actual->root->Update().len, actual_height);
  };
  auto damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->batch->candidates[missing_index].removed = true;
  reject(damaged, "comparison_flags");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->batch->baseline_move = damaged->batch->candidates[missing_index].move;
  damaged->batch->baseline_proof = damaged->batch->candidates[missing_index].actual_child;
  reject(damaged, "comparison_upper");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->batch->candidates[missing_index].child_rule_upper =
      damaged->batch->candidates[missing_index].child_rule_upper + 2;
  reject(damaged, "unverified_child_rule");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->batch->candidates.pop_back();
  reject(damaged, "candidate_coverage");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->batch->candidates[missing_index].actual_child.reset();
  reject(damaged, "candidate_reference");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->batch->candidates[virtual_index].virtual_capture->native_proof = actual->root;
  reject(damaged, "virtual_dependency_cycle");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->batch->candidates[missing_index].child_rule_proof = damaged;
  reject(damaged, "rule_cycle");
  damaged->batch->candidates[missing_index].child_rule_proof.reset();
  std::uint64_t checks = 0;
  ASSERT_TRUE(VerifyPvRuleProof(
      *n, rule,
      [&] {
        ++checks;
        return true;
      },
      &status, 10000));
  const auto reads = status.reads;
  EXPECT_FALSE(VerifyPvRuleProof(*n, rule, consume, &status, reads - 1));
  EXPECT_STREQ(status.reason, "node_cap");
  for (const auto stop_at : {std::uint64_t{1}, checks / 2, checks}) {
    std::uint64_t calls = 0;
    EXPECT_FALSE(VerifyPvRuleProof(*n, rule, [&] { return ++calls != stop_at; }, &status, 10000));
    EXPECT_STREQ(status.reason, "stop");
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
  }
  EXPECT_FALSE(ReadComposedPvRuleProof(*n, actual->root, consume, coverage, status, 1, provider));
  EXPECT_STREQ(status.reason, "node_cap");
  EXPECT_FALSE(ReadComposedPvRuleProof(*n, actual->root, kAlwaysFalse, coverage, status, 10000, provider));
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_EQ(actual->root->Update().len, actual_height);
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

}  // namespace komori::search
