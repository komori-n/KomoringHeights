#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "search/pv_interposition_certificate_fixture.hpp"

namespace komori::search {
TEST(PvRuleSupportSelectionTest, RealFixedCapturesAreReevaluatedAsEachComparisonCompletes) {
  const detail::ScopedPvDisplayCaptureRule display_scope;
  TestNode n{"9/9/9/R7k/6NN1/4GNN2/6GG1/6N2/4K4 w Ggs 1", NodeType::kAndNode};
  const auto consume = kAlwaysTrue;
  const auto root_depth = n->GetDepth();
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
  bool allow_silver = false;
  const PvVirtualProofProvider provider = [&](Node& native, Move drop, Move capture, const auto& source,
                                              MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
    const auto piece = move_dropped_piece(drop);
    if ((piece != GOLD && (piece != SILVER || !allow_silver)) || !source) {
      return std::nullopt;
    }
    PvActualHandAdjustedStatus hand_adjusted_status;
    const auto hand_adjusted =
        RecordPvHandAdjustedActualProof(native, source, piece, cap, consume, hand_adjusted_status, 10000);
    if (!hand_adjusted) {
      return std::nullopt;
    }
    PvVirtualCaptureEvidence result{capture, source, nullptr, hand_adjusted->projection.update.len};
    result.hand_adjusted_proof = hand_adjusted;
    return result;
  };
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto partial = ReadComposedPvRuleProof(*n, actual->root, consume, coverage, status, 10000, provider);
  ASSERT_TRUE(partial) << status.reason;
  ASSERT_TRUE(partial->batch);
  const auto get = [](const auto& batch, PieceType piece) {
    return std::find_if(batch.candidates.begin(), batch.candidates.end(),
                        [&](const auto& row) { return row.move == make_move_drop(piece, SQ_24, WHITE); });
  };
  const auto partial_gold = get(*partial->batch, GOLD);
  const auto partial_silver = get(*partial->batch, SILVER);
  ASSERT_NE(partial_gold, partial->batch->candidates.end());
  ASSERT_NE(partial_silver, partial->batch->candidates.end());
  ASSERT_TRUE(partial_gold->virtual_capture);
  EXPECT_TRUE(partial_gold->removed);
  EXPECT_FALSE(partial_silver->virtual_capture);
  EXPECT_FALSE(partial_silver->removed);
  ASSERT_TRUE(VerifyPvRuleProof(*n, partial, consume, &status, 10000)) << status.reason;
  allow_silver = true;
  const auto complete = ReadComposedPvRuleProof(*n, actual->root, consume, coverage, status, 10000, provider);
  ASSERT_TRUE(complete) << status.reason;
  ASSERT_TRUE(complete->batch);
  const auto gold = get(*complete->batch, GOLD);
  const auto silver = get(*complete->batch, SILVER);
  ASSERT_NE(gold, complete->batch->candidates.end());
  ASSERT_NE(silver, complete->batch->candidates.end());
  ASSERT_TRUE(gold->virtual_capture);
  ASSERT_TRUE(silver->virtual_capture);
  ASSERT_TRUE(gold->virtual_capture->native_proof);
  ASSERT_TRUE(silver->virtual_capture->native_proof);
  EXPECT_EQ(to_sq(gold->virtual_capture->capture), SQ_24);
  EXPECT_EQ(to_sq(silver->virtual_capture->capture), SQ_24);
  EXPECT_TRUE(VerifyPvRuleProof(*n, complete, consume, &status, 10000)) << status.reason;
  EXPECT_EQ(partial->batch->valid_len, MateLen{2});
  EXPECT_EQ(complete->batch->valid_len, MateLen{2});
  EXPECT_EQ(partial->rule_upper, MateLen{6});
  // 2dの金銀合が解決した後は、遠合も同じ捕獲後の完成R2を使える。
  EXPECT_EQ(complete->rule_upper, MateLen{2});
  const auto far = std::find_if(complete->batch->candidates.begin(), complete->batch->candidates.end(),
                                [](const auto& row) { return row.move == make_move_drop(SILVER, SQ_34, WHITE); });
  ASSERT_NE(far, complete->batch->candidates.end());
  ASSERT_TRUE(far->child_rule_proof);
  ASSERT_TRUE(far->child_rule_proof->or_child);
  EXPECT_EQ(far->actual_child->Update().len, MateLen{5});
  EXPECT_EQ(far->child_rule_proof->or_child->rule_upper, MateLen{2});
  EXPECT_EQ(detail::FixedCaptureInterpositionBranchUpper(*far), MateLen{4});
  {
    detail::g_pv_display_capture_rule = false;
    const auto restore_display_scope = Defer([] { detail::g_pv_display_capture_rule = true; });
    EXPECT_EQ(detail::FixedCaptureInterpositionBranchUpper(*far), MateLen{6});
  }
  const auto& fixed_post = far->actual_child->Children().front().second;
  ASSERT_TRUE(fixed_post);
  EXPECT_EQ(far->child_rule_proof->actual_root, far->actual_child);
  EXPECT_EQ(far->child_rule_proof->or_child->actual_root, fixed_post);
  EXPECT_EQ(complete->batch->candidates.size(), MoveList<LEGAL_ALL>{n.Pos()}.size());
  {
    const auto scope = n->DoMoveScoped(far->move);
    const Move capture = far->actual_child->Selected();
    EXPECT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(capture));
    EXPECT_TRUE(n.Pos().gives_check(capture));
    EXPECT_EQ(to_sq(capture), to_sq(far->move));
  }
  EXPECT_EQ(detail::FixedCaptureCompletedUpper(*far, MOVE_NONE, fixed_post), MateLen{6});
  EXPECT_TRUE(far->removed);
  EXPECT_EQ(std::count_if(complete->batch->candidates.begin(), complete->batch->candidates.end(),
                          [](const auto& row) { return !row.removed; }),
            2);
  EXPECT_TRUE(gold->removed);
  EXPECT_TRUE(silver->removed);
  auto broken = std::make_shared<PvRuleProofNode>(*complete);
  const auto index = silver - complete->batch->candidates.begin();
  broken->batch->candidates[index].virtual_capture->capture = MOVE_NONE;
  EXPECT_FALSE(VerifyPvRuleProof(*n, broken, consume, &status, 10000));
  broken = std::make_shared<PvRuleProofNode>(*complete);
  const auto far_index = far - complete->batch->candidates.begin();
  auto incomplete = std::make_shared<PvRuleProofNode>(*far->child_rule_proof);
  incomplete->or_child.reset();
  broken->batch->candidates[far_index].child_rule_proof = incomplete;
  EXPECT_FALSE(VerifyPvRuleProof(*n, broken, consume, &status, 10000));
  auto wrong_child = *far;
  wrong_child.child_rule_proof.reset();
  EXPECT_EQ(detail::FixedCaptureInterpositionBranchUpper(wrong_child), MateLen{6});
  Node wrong_path{n.Pos(), n->GetNodeType(), n->GetPathKey() ^ 1, n->GetDepth()};
  EXPECT_FALSE(VerifyPvRuleProof(wrong_path, complete, consume, &status, 10000));
  EXPECT_FALSE(VerifyPvRuleProof(*n, complete, kAlwaysFalse, &status, 10000));
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
}

TEST(PvRuleSupportSelectionTest, SelectedComparisonKeepsSmallMissingBaselineDependencyAndAllMaxTies) {
  auto batch = MakeSupportSelectionDraft();
  batch.candidates[2].child_rule_upper = MateLen{1};
  detail::ComposeInterpositionBatch(batch);
  auto plan = detail::PlanIncompletePvRuleBatch(batch, MateLen{2});
  ASSERT_TRUE(plan.eligible);
  EXPECT_EQ(plan.fixed_baseline, MateLen{2});
  EXPECT_EQ(plan.high_support, (std::vector<std::size_t>{1}));
  EXPECT_EQ(plan.missing, (std::vector<std::size_t>{1, 2}));  // 小さいC2も比較から省かない。
  batch.candidates[2].child_rule_upper = MateLen{3};
  detail::ComposeInterpositionBatch(batch);
  plan = detail::PlanIncompletePvRuleBatch(batch, MateLen{2});
  ASSERT_TRUE(plan.eligible);
  EXPECT_EQ(plan.high_support, (std::vector<std::size_t>{1, 2}));
  EXPECT_EQ(plan.missing.size(), 2U);
}

TEST(PvRuleSupportSelectionTest, FixedHighResponseAndImpossibleBaselineDoNotSelectUnrelatedVirtuals) {
  auto batch = MakeSupportSelectionDraft();
  batch.candidates[0].child_rule_upper = MateLen{3};
  detail::ComposeInterpositionBatch(batch);
  auto plan = detail::PlanIncompletePvRuleBatch(batch, MateLen{2});
  EXPECT_FALSE(plan.eligible);
  EXPECT_STREQ(plan.reason, "retained_high_support");
  batch.candidates.erase(batch.candidates.begin());
  detail::ComposeInterpositionBatch(batch);
  plan = detail::PlanIncompletePvRuleBatch(batch, MateLen{1});
  EXPECT_FALSE(plan.eligible);
  EXPECT_STREQ(plan.reason, "baseline_support_insufficient");
}

TEST(PvRuleSupportSelectionTest, NativeHandAdjustedUsesIndependentBaselineAndPreservesUnknowns) {
  auto batch = MakeSupportSelectionDraft();
  EXPECT_EQ(detail::PlanPvNativeHandAdjustedRows(batch, MateLen{2}), (std::vector<std::size_t>{1, 2}));
  // 深い確定応手B2がquery1を超える比較では輸送枠を使わない。
  EXPECT_TRUE(detail::PlanPvNativeHandAdjustedRows(batch, MateLen{1}).empty());
  batch.candidates[1].child_rule_upper = MateLen{5};  // C6は独立B2+3を超える。
  EXPECT_EQ(detail::PlanPvNativeHandAdjustedRows(batch, MateLen{2}), (std::vector<std::size_t>{2}));
  batch.candidates.erase(batch.candidates.begin());  // unknown同士の相互支持からBを捏造しない。
  EXPECT_TRUE(detail::PlanPvNativeHandAdjustedRows(batch, MateLen{8}).empty());
  batch.candidates[0].virtual_capture = PvVirtualCaptureEvidence{};
  batch.candidates[0].virtual_capture->comparison_upper = MateLen{10};  // 完成V>Cも独立支持ではない。
  EXPECT_TRUE(detail::PlanPvNativeHandAdjustedRows(batch, MateLen{10}).empty());
  for (const auto& row : batch.candidates) {
    EXPECT_FALSE(row.removed);  // 選択は除外の認証を行わない。
  }
}

TEST_F(PvShortInterpositionCertificateTest, FixedBaselineAcquisitionKeepsLowUnknownAndTargetsHighDropIndividually) {
  auto batch = MakeSupportSelectionDraft();
  const auto completed = VirtualRow();
  ASSERT_NE(completed, evidence_.candidates.end());
  // 合法局面の完成捕獲を選択計算に使う。比較用Cは選択処理の仮値で、認証へ渡さない。
  batch.candidates[1].move = completed->move;
  batch.candidates[1].distance = completed->distance;
  batch.candidates[1].defender_effect = completed->defender_effect;
  batch.candidates[1].cross_point = completed->cross_point;
  batch.rule_version = 2;
  batch.candidates[2].child_rule_upper = MateLen{1};  // 独立B2以下のunknownは保持する。
  EXPECT_EQ(detail::PlanPvFixedBaselineAcquisitionRows(batch, MateLen{2}), (std::vector<std::size_t>{1}));
  detail::ComposeInterpositionBatch(batch);
  EXPECT_EQ(batch.valid_len, MateLen{2});
  EXPECT_EQ(batch.rule_upper, MateLen{4});
  EXPECT_FALSE(batch.candidates[1].removed);
  EXPECT_FALSE(batch.candidates[2].removed);
  EXPECT_TRUE(detail::PlanPvFixedBaselineAcquisitionRows(batch, MateLen{4}).empty());
  batch.candidates[1].virtual_capture = completed->virtual_capture;
  batch.candidates[1].virtual_capture->comparison_upper = MateLen{4};
  detail::ComposeInterpositionBatch(batch);
  EXPECT_EQ(batch.rule_upper, MateLen{4});  // 返却局面の4手が基準2を超える打合は残す。
  EXPECT_FALSE(batch.candidates[1].removed);
  batch.candidates[1].virtual_capture->comparison_upper = MateLen{2};
  detail::ComposeInterpositionBatch(batch);
  EXPECT_EQ(batch.rule_upper, MateLen{2});  // 一つの完成比較で足り、低いunknownは除外しない。
  EXPECT_TRUE(batch.candidates[1].removed);
  EXPECT_FALSE(batch.candidates[2].removed);
  EXPECT_TRUE(detail::PlanPvFixedBaselineAcquisitionRows(batch, MateLen{4}).empty());
  batch.candidates[1].virtual_capture.reset();
  EXPECT_TRUE(detail::PlanPvFixedBaselineAcquisitionRows(batch, MateLen{1}).empty());
  batch.candidates.erase(batch.candidates.begin());
  EXPECT_TRUE(detail::PlanPvFixedBaselineAcquisitionRows(batch, MateLen{4}).empty());
}

TEST(PvRuleSupportSelectionTest, CandidateGoalUsesBaselineMarginOnlyForPotentialInvalidDrops) {
  auto batch = MakeSupportSelectionDraft();
  const auto& drop = batch.candidates[1];
  EXPECT_EQ(detail::SupportChildRuleGoal(drop, MateLen{1}, MateLen{2}), MateLen{4});
  EXPECT_EQ(detail::SupportChildRuleGoal(drop, MateLen{1}, MateLen::Zero()), MateLen{1});
  EXPECT_EQ(detail::SupportChildRuleGoal(batch.candidates[0], MateLen{1}, MateLen{2}), MateLen{1});
  // 玉方の利きがある遠い打合も仮想捕獲で無効合になりうるので、B+2まで許す。
  auto defended_far = drop;
  defended_far.distance = 2;
  defended_far.defender_effect = true;
  defended_far.cross_point = false;
  EXPECT_EQ(detail::SupportChildRuleGoal(defended_far, MateLen{1}, MateLen{2}), MateLen{4});
}

TEST(PvRuleSupportSelectionTest, CompletedChildrenMaximumDoesNotNeedVirtualExclusion) {
  auto batch = MakeSupportSelectionDraft();
  for (auto& row : batch.candidates) {
    row.child_rule_upper = MateLen{1};
  }
  detail::ComposeInterpositionBatch(batch);
  const auto plan = detail::PlanIncompletePvRuleBatch(batch, MateLen{2});
  EXPECT_FALSE(plan.eligible);
  EXPECT_STREQ(plan.reason, "all_responses_within_goal");
  EXPECT_TRUE(plan.high_support.empty());
  EXPECT_EQ(plan.missing.size(), 2U);
  EXPECT_EQ(batch.actual_root->Update().len,
            MateLen{8});  // スカラー提案だけでは証明にならない。全子参照は別に検証する。
}

TEST_F(PvInterpositionCertificateTest, QueryDemandPropagatesOwnedOrEdgeWithoutReplacingCompletedEvidence) {
  n_->UndoMove();
  const auto before = n_.Pos().sfen();
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  std::uint64_t observed = 0;
  const auto rule = ReadComposedPvRuleProof(
      *n_, parent_actual_, kAlwaysTrue, coverage, status, 2 * kPvProofCertificateNodeLimit, {},
      [&](Node& current, const auto& batch, const auto& plan) {
        ++observed;
        EXPECT_EQ(current.GetNodeType(), NodeType::kAndNode);
        EXPECT_EQ(batch.actual_root, parent_actual_->Children().front().second);
        EXPECT_EQ(plan.max_len, MateLen::Zero());
        EXPECT_TRUE(plan.missing.empty());
        return false;
      },
      MateLen{1});
  ASSERT_TRUE(rule) << status.reason;
  EXPECT_EQ(rule->rule_upper, MateLen{3});
  EXPECT_GT(observed, 0U);
  EXPECT_TRUE(VerifyPvRuleProof(*n_, rule, kAlwaysTrue, &status)) << status.reason;
  EXPECT_EQ(n_.Pos().sfen(), before);
}

TEST_F(PvInterpositionCertificateTest, StopInsideSupportSelectionIsStickyAndRestoresRealContext) {
  const auto before = n_.Pos().sfen();
  const auto path = n_->GetPathKey();
  bool running = true;
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto rule = ReadComposedPvRuleProof(
      *n_, evidence_.actual_root, [&] { return running; }, coverage, status, 2 * kPvProofCertificateNodeLimit, {},
      [&](Node&, const auto&, const auto&) {
        running = false;
        return false;
      },
      MateLen::Zero());
  EXPECT_FALSE(rule);
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(n_->GetPathKey(), path);
}

TEST_F(PvInterpositionCertificateTest, FiniteVirtualWithReporterCannotEnterOuterDiagnosticOrDereferenceMissingLedger) {
  LocalExpansion expansion{ExactLenTag{}, {}, tt_, *n_, VisitState::kFirstVisit, MateLen::MaxLen()};
  EngineOption option{};
  option.diag.debug_output = true;  // 内部診断のメッセージを検査する。
  VirtualProofCapturingOutput output;
  const ScoreMaker score{option.score_calculation, n_->GetNodeType()};
  SearchInfoReporter reporter{output, monitor_, tt_, expansion, option, moves_, score};
  core_.SetReporter(&reporter);
  const auto restore_reporter = Defer([&] { core_.SetReporter(nullptr); });
  const auto before = n_.Pos().sfen();
  CertifiedRepairProbe status;
  const auto proof = core_.Certified().ReadFinitePvVirtualProof(*n_, MateLen{3}, kAlwaysTrue, 250, 50000, 128, status);
  ASSERT_TRUE(proof) << status.search_reason << "/" << status.certificate_reason;
  EXPECT_TRUE(status.context_restored);
  EXPECT_FALSE(status.table);
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_TRUE(std::none_of(output.messages.begin(), output.messages.end(), [](const auto& line) {
    return line.find("pv outer rule") != std::string::npos || line.find("pv virtual inventory") != std::string::npos;
  }));
}

TEST_F(PvInterpositionCertificateTest, FiniteVirtualStopAndReadCapRestoreRealHistory) {
  const auto before = n_.Pos().sfen();
  const auto path = n_->GetPathKey();
  CertifiedRepairProbe status;
  EXPECT_FALSE(core_.Certified().ReadFinitePvVirtualProof(*n_, MateLen{3}, kAlwaysFalse, 250, 50000, 128, status));
  EXPECT_TRUE(status.context_restored);
  EXPECT_STREQ(status.search_reason, "stage_budget");
  EXPECT_FALSE(core_.Certified().ReadFinitePvVirtualProof(*n_, MateLen{3}, kAlwaysTrue, 250, 1, 128, status));
  EXPECT_TRUE(status.context_restored);
  EXPECT_STREQ(status.search_reason, "node_limit");
  EXPECT_FALSE(core_.Certified().ReadFinitePvVirtualProof(*n_, MateLen{3}, kAlwaysTrue, 250, 50000, 0, status));
  EXPECT_EQ(status.certificate_reads, 0U);
  EXPECT_STREQ(status.certificate_reason, "node_cap");
  EXPECT_TRUE(status.context_restored);
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(n_->GetPathKey(), path);
}

TEST_F(PvInterpositionCertificateTest, CaptureMoveCacheKeepsRealHistoryStopAndBudgetContracts) {
  const Move drop = VirtualRow()->move;
  const auto scope = n_->DoMoveScoped(drop);
  const auto before = n_.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n_);
  PvVirtualProofLedger ledger;
  std::uint64_t calls = 0;
  const auto first = ledger.CaptureMoves(*n_, drop, [&] {
    ++calls;
    return true;
  });
  ASSERT_TRUE(first);
  ASSERT_FALSE(first->empty());
  EXPECT_GT(calls, 1U);
  ASSERT_EQ(ledger.capture_frames.size(), 1U);
  EXPECT_GT(ledger.bytes, 1024U * 1024);
  const auto bytes = ledger.bytes;
  calls = 0;
  const auto repeated = ledger.CaptureMoves(*n_, drop, [&] {
    ++calls;
    return true;
  });
  EXPECT_EQ(repeated, first);
  EXPECT_EQ(calls, 1U);
  EXPECT_EQ(ledger.capture_hits, 1U);
  EXPECT_EQ(ledger.bytes, bytes);
  EXPECT_FALSE(ledger.CaptureMoves(*n_, drop, kAlwaysFalse));
  EXPECT_EQ(ledger.capture_hits, 1U);
  ledger.capture_frames.at(context).history.push_back(MOVE_NONE);
  EXPECT_FALSE(ledger.CaptureMoves(*n_, drop, kAlwaysTrue));
  EXPECT_STREQ(ledger.reason, "capture_context_conflict");
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
}

TEST_F(PvInterpositionCertificateTest, OptionalCaptureCacheDoesNotLatchGlobalCapacityWhenItCannotStoreMetadata) {
  const Move drop = VirtualRow()->move;
  const auto step = n_->DoMoveScoped(drop);
  const auto base = sizeof(PvVirtualProofLedger) + 96;
  const auto budget = std::make_shared<PvMemoryBudget>(base + 1);
  const PvMemoryBudgetScope memory{budget, 0};
  auto ledger = MakePvMemoryOwned<PvVirtualProofLedger>(base);
  ASSERT_TRUE(ledger);
  const auto result = ledger->CaptureMoves(*n_, drop, kAlwaysTrue);
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->empty());
  EXPECT_TRUE(ledger->capture_frames.empty());
  EXPECT_EQ(ledger->LiveMetadataBytes(), 0U);
  EXPECT_EQ(ledger->bytes, 1024U * 1024);
  EXPECT_EQ(budget->Used(), base);
  EXPECT_FALSE(budget->Hit());
  EXPECT_STREQ(ledger->reason, "ready");
  ledger.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST_F(PvInterpositionCertificateTest, CaptureMoveCachePreservesComposedRuleAndRestoresHands) {
  const auto before = n_.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n_);
  PvRuleCompositionCoverage old_coverage, cached_coverage;
  PvInterpositionVerificationStatus old_status, cached_status;
  const auto plain = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, old_coverage, old_status);
  ASSERT_TRUE(plain);
  PvVirtualProofLedger ledger;
  const PvCaptureMovesProvider provider = [&](Node& child, Move drop, const auto& step) {
    return ledger.CaptureMoves(child, drop, step);
  };
  for (int repeat = 0; repeat < 2; ++repeat) {
    const auto cached = ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, cached_coverage, cached_status,
                                                2 * kPvProofCertificateNodeLimit, {}, {}, std::nullopt, provider);
    ASSERT_TRUE(cached);
    EXPECT_EQ(cached->rule_upper, plain->rule_upper);
    ASSERT_TRUE(cached->projection);
    ASSERT_TRUE(plain->projection);
    EXPECT_EQ(cached->projection->update.len, plain->projection->update.len);
    EXPECT_EQ(cached->projection->update.hand, plain->projection->update.hand);
    EXPECT_EQ(cached->projection->update.effective_unused, plain->projection->update.effective_unused);
  }
  EXPECT_GT(ledger.capture_hits, 0U);
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
}

TEST_F(PvInterpositionCertificateTest, CachedCaptureProviderRejectsIllegalMoveAndRestoresPosition) {
  const auto before = n_.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n_);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const PvCaptureMovesProvider broken = [](Node&, Move, const auto&) {
    return std::optional<std::vector<Move>>{std::vector<Move>{MOVE_NONE}};
  };
  EXPECT_FALSE(ReadComposedPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, coverage, status,
                                       2 * kPvProofCertificateNodeLimit, {}, {}, std::nullopt, broken));
  EXPECT_STREQ(status.reason, "capture_move");
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(detail::InterpositionProofContext(*n_), context);
}

TEST(PvVirtualProofLedgerTest, MemoryCapIsCumulativeAndCannotResumeAfterOneFailure) {
  PvVirtualProofLedger ledger;
  const auto before = ledger.bytes;
  EXPECT_FALSE(ledger.Charge(PvVirtualProofLedger::kByteLimit));
  EXPECT_STREQ(ledger.reason, "memory_cap");
  EXPECT_EQ(ledger.bytes, before);
  EXPECT_FALSE(ledger.Charge(1));
  EXPECT_EQ(ledger.bytes, before);
}

TEST_F(PvInterpositionCertificateTest, CompletedObservationStopRejectsAndRestoresSourceProof) {
  std::map<PvWitnessContext, Move> moves;
  const auto index = [&](auto&& self, const auto& item) -> void {
    moves.emplace(item->Context(), item->Selected());
    for (const auto& edge : item->Children()) {
      self(self, edge.second);
    }
  };
  index(index, evidence_.actual_root);
  PvProofCertificateReadDiagnostics diagnostic;
  std::uint64_t callbacks = 0;
  diagnostic.on_completed = [&](Node& current, const auto& proof) {
    EXPECT_EQ(proof->Context(), detail::InterpositionProofContext(current));
    ++callbacks;
    return false;
  };
  const auto before = n_.Pos().sfen();
  PvProofCertificateReadStatus status;
  EXPECT_FALSE(ReadBoundedPvProofCertificate(
      *n_, MateLen{2},
      [&](const Node& current) -> std::optional<Move> {
        const auto found = moves.find(detail::InterpositionProofContext(current));
        return found == moves.end() ? std::nullopt : std::optional{found->second};
      },
      kAlwaysTrue, std::nullopt, &status, &diagnostic));
  EXPECT_EQ(callbacks, 1U);
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_TRUE(status.stop_hit);
  EXPECT_EQ(n_.Pos().sfen(), before);
}

TEST_F(PvInterpositionCertificateTest, RuleConstructionAndFinalVerificationStopRestoreRealHistory) {
  const auto before = n_.Pos().sfen();
  const auto path = n_->GetPathKey();
  const std::vector<Move> moves(n_->MovesFromStart().begin(), n_->MovesFromStart().end());
  PvInterpositionVerificationStatus status;
  EXPECT_FALSE(RecordPvRuleProof(*n_, evidence_.actual_root, kAlwaysFalse, &status));
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_FALSE(RecordPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, &status, 0));
  EXPECT_STREQ(status.reason, "node_cap");
  const auto proof = RecordPvRuleProof(*n_, evidence_.actual_root, kAlwaysTrue, &status);
  ASSERT_TRUE(proof) << status.reason;
  std::uint64_t all_calls = 0;
  ASSERT_TRUE(VerifyPvRuleProof(
      *n_, proof,
      [&] {
        ++all_calls;
        return true;
      },
      &status));
  const auto reads = status.reads;
  EXPECT_TRUE(VerifyPvRuleProof(*n_, proof, kAlwaysTrue, &status, reads));
  EXPECT_FALSE(VerifyPvRuleProof(*n_, proof, kAlwaysTrue, &status, reads - 1));
  EXPECT_STREQ(status.reason, "node_cap");
  std::uint64_t calls = 0;
  EXPECT_FALSE(VerifyPvRuleProof(*n_, proof, [&] { return ++calls < all_calls; }, &status));
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_EQ(n_.Pos().sfen(), before);
  EXPECT_EQ(n_->GetPathKey(), path);
  EXPECT_EQ((std::vector<Move>{n_->MovesFromStart().begin(), n_->MovesFromStart().end()}), moves);
}

TEST_F(PvInterpositionCertificateTest, OneShotStopDuringVirtualCaptureCannotResumeConstruction) {
  PvInterpositionVerificationStatus status;
  std::uint64_t total = 0;
  ASSERT_TRUE(RecordPvRuleProof(
      *n_, evidence_.actual_root,
      [&] {
        ++total;
        return true;
      },
      &status));
  const auto before = n_.Pos().sfen();
  for (std::uint64_t stop_at = 1; stop_at <= total; ++stop_at) {
    std::uint64_t calls = 0;
    EXPECT_FALSE(RecordPvRuleProof(*n_, evidence_.actual_root, [&] { return ++calls != stop_at; }, &status)) << stop_at;
    EXPECT_STREQ(status.reason, "stop") << stop_at;
    EXPECT_EQ(n_.Pos().sfen(), before);
  }
}

// 非図巧0のsoft終端を独立した小局面として検査する。元fixtureの履歴証明には流用しない。
TEST(PvInterpositionCertificateBoundaryTest, OtherProblemSoftTerminalsHaveActualTwoAndRuleZero) {
  const std::vector<std::string> positions{"r1p4k1/sP1l1+L3/p6+RP/9/P3+B4/5p3/6p2/7p1/8+n w b4g3s3n2l10p 62",
                                           "9/9/l+L7/k1+R6/5S3/pS3p3/1P1Pp2P1/P8/9 w r2b4g2s4n2l11p 70"};
  for (const auto& sfen : positions) {
    SCOPED_TRACE(sfen);
    TestNode n{sfen, NodeType::kAndNode};
    const auto before = n.Pos().sfen();
    const auto evasions = MoveList<LEGAL_ALL>{n.Pos()}.size();
    ASSERT_GT(evasions, 0U);
    std::uint64_t checks = 0;
    const auto consume = [&] { return ++checks <= 10000; };
    const auto guide = [&](const Node& node) -> std::optional<Move> {
      for (const Move move : MoveList<LEGAL_ALL>{node.Pos()}) {
        if (!consume()) {
          return std::nullopt;
        }
        if (!node.Pos().gives_check(move) || node.RepetitionStartOrInferiorAfter(move)) {
          continue;
        }
        const auto scope = n->DoMoveScoped(move);
        if (MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
          return move;
        }
      }
      return std::nullopt;
    };
    const auto actual = ReadBoundedPvProofCertificate(*n, MateLen{2}, guide, consume);
    ASSERT_TRUE(actual);
    EXPECT_EQ(actual->root->Update().len, MateLen{2});
    EXPECT_EQ(actual->root->NodeCount(), 1 + 2 * evasions);
    PvInterpositionVerificationStatus status;
    const auto proof = RecordPvRuleProof(*n, actual->root, consume, &status);
    ASSERT_TRUE(proof) << status.reason;
    const auto rule = VerifyPvRuleProof(*n, proof, consume, &status);
    ASSERT_TRUE(rule) << status.reason;
    EXPECT_EQ(*rule, MateLen::Zero());
    PvRuleCompositionCoverage coverage;
    const auto composed = ReadComposedPvRuleProof(*n, actual->root, consume, coverage, status);
    ASSERT_TRUE(composed) << status.reason;
    ASSERT_TRUE(composed->projection);
    EXPECT_EQ(composed->projection->update.effective_unused, 0U);
    EXPECT_FALSE(HasStrictPvRuleDisplay(*n, *composed->projection, kAlwaysTrue));
    EXPECT_EQ(n.Pos().sfen(), before);
  }
}

TEST(PvInterpositionCertificateBoundaryTest, ZeroHeightCannotHideLegalEvasions) {
  TestNode n{"4k4/4R4/9/9/9/9/9/9/4K4 w - 1", NodeType::kAndNode};
  ASSERT_GT(MoveList<LEGAL_ALL>{n.Pos()}.size(), 0U);
  auto root = std::make_shared<PvProofCertificateNode>();
  EXPECT_TRUE(TrySetPvContextForTest(*root, detail::InterpositionProofContext(*n)));
  MutatePvCompletedUpdateForTest(*root, [&](auto& value) { value.hand = n->OrHand(); });
  MutatePvCompletedUpdateForTest(*root, [&](auto& value) { value.len = MateLen::Zero(); });
  PvInterpositionBatchEvidence evidence;
  evidence.context = root->Context();
  evidence.sfen = n.Pos().sfen();
  evidence.moves_from_start.assign(n->MovesFromStart().begin(), n->MovesFromStart().end());
  evidence.actual_root = root;
  PvInterpositionVerificationStatus status;
  auto proof = std::make_shared<PvRuleProofNode>();
  proof->actual_root = evidence.actual_root;
  proof->kind = PvRuleProofKind::kInterpositions;
  proof->rule_upper = evidence.rule_upper;
  proof->batch = evidence;
  EXPECT_FALSE(VerifyPvRuleProof(*n, proof, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "coverage");
}

// 非終端H2の全AND輸送。守方は既に同種を持ち、攻方の余分な歩を戦略が使わない。
TEST(PvActualHandAdjustedTest, NonterminalAllResponsesRecomputeHandsAndRejectDamage) {
  TestNode n{"r1p4k1/sP1l1+L3/p6+RP/9/P3+B4/5p3/6p2/7p1/8+n w Pb4g3s3n2l10p 62", NodeType::kAndNode};
  const std::function<bool()> consume = kAlwaysTrue;
  const auto guide = [&](const Node&) -> std::optional<Move> {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      if (!n.Pos().gives_check(move) || n->RepetitionStartOrInferiorAfter(move)) {
        continue;
      }
      const auto scope = n->DoMoveScoped(move);
      if (MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
        return move;
      }
    }
    return std::nullopt;
  };
  const auto source = ReadBoundedPvProofCertificate(*n, MateLen{2}, guide, consume);
  ASSERT_TRUE(source);
  ASSERT_EQ(source->root->Update().len, MateLen{2});
  const auto before = n.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n);
  PvActualHandAdjustedStatus status;
  const auto hand_adjusted =
      RecordPvHandAdjustedActualProof(*n, source->root, PAWN, MateLen{2}, consume, status, 10000);
  ASSERT_TRUE(hand_adjusted) << status.reason << " " << status.failed_move;
  EXPECT_STREQ(status.reason, "certified");
  EXPECT_EQ(status.reads, source->root->NodeCount());
  EXPECT_EQ(hand_adjusted->source, source->root);
  EXPECT_NE(hand_adjusted->target[2], source->root->Context()[2]);
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(detail::InterpositionProofContext(*n), context);
  PvVirtualCaptureEvidence evidence;
  evidence.native_proof = source->root;
  evidence.hand_adjusted_proof = hand_adjusted;
  evidence.comparison_upper = MateLen{2};
  n.Pos().steal_hand(PAWN);
  const auto restore = Defer([&] { n.Pos().give_hand(PAWN); });
  PvInterpositionVerificationStatus verification;
  detail::InterpositionProofReplay replay{*n, 10000, consume, verification};
  ASSERT_EQ(replay.ReadVirtualAdjusted(evidence, PAWN), std::optional{MateLen{2}}) << verification.reason;
  auto damaged = std::make_shared<PvHandAdjustedActualProof>(*hand_adjusted);
  damaged->projection.update.hand = static_cast<Hand>(damaged->projection.update.hand ^ 1);
  evidence.hand_adjusted_proof = damaged;
  verification = {};
  detail::InterpositionProofReplay projection_replay{*n, 10000, consume, verification};
  EXPECT_FALSE(projection_replay.ReadVirtualAdjusted(evidence, PAWN));
  EXPECT_STREQ(verification.reason, "hand_adjusted_projection");
  damaged = std::make_shared<PvHandAdjustedActualProof>(*hand_adjusted);
  damaged->history.push_back(MOVE_NONE);
  evidence.hand_adjusted_proof = damaged;
  verification = {};
  detail::InterpositionProofReplay history_replay{*n, 10000, consume, verification};
  EXPECT_FALSE(history_replay.ReadVirtualAdjusted(evidence, PAWN));
  EXPECT_STREQ(verification.reason, "hand_adjusted_reference");
}

TEST_F(PvInterpositionCertificateTest, HandAdjustedExtraResponseIsUnknownAndPreservesOriginalProof) {
  // このANDは金合のみ。攻方に歩を与えたnativeを作り、補正で守方の歩合が初めて合法になる。
  // 現在の攻方に歩がないので、同盤面のSFENから独立したnative proofを取得する。
  auto sfen = n_.Pos().sfen();
  const auto hand_begin = sfen.find(" w ") + 3;
  sfen.insert(hand_begin, "P");
  TestNode native{sfen, NodeType::kAndNode};
  const std::function<bool()> consume = kAlwaysTrue;
  const auto guide = [&](const Node&) -> std::optional<Move> {
    for (const Move move : MoveList<LEGAL_ALL>{native.Pos()}) {
      if (!native.Pos().gives_check(move)) {
        continue;
      }
      const auto scope = native->DoMoveScoped(move);
      if (MoveList<LEGAL_ALL>{native.Pos()}.size() == 0) {
        return move;
      }
    }
    return std::nullopt;
  };
  const auto source = ReadBoundedPvProofCertificate(*native, MateLen{2}, guide, consume);
  ASSERT_TRUE(source);
  const auto before = native.Pos().sfen();
  PvActualHandAdjustedStatus status;
  EXPECT_FALSE(RecordPvHandAdjustedActualProof(*native, source->root, PAWN, MateLen{2}, consume, status, 10000));
  EXPECT_STREQ(status.reason, "hand_adjusted_extra_response");
  EXPECT_GT(status.target_responses, status.source_responses);
  EXPECT_NE(status.failed_move, MOVE_NONE);
  EXPECT_EQ(native.Pos().sfen(), before);
  EXPECT_EQ(source->root->Update().len, MateLen{2});
}

TEST(PvActualHandAdjustedTest, ReadStopDepthAndOwnerContextRemainFinite) {
  TestNode n{"r1p4k1/sP1l1+L3/p6+RP/9/P3+B4/5p3/6p2/7p1/8+n w Pb4g3s3n2l10p 62", NodeType::kAndNode};
  const std::function<bool()> consume = kAlwaysTrue;
  const auto guide = [&](const Node&) -> std::optional<Move> {
    for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
      if (!n.Pos().gives_check(move)) {
        continue;
      }
      const auto scope = n->DoMoveScoped(move);
      if (MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
        return move;
      }
    }
    return std::nullopt;
  };
  const auto source = ReadBoundedPvProofCertificate(*n, MateLen{2}, guide, consume);
  ASSERT_TRUE(source);
  const auto before = n.Pos().sfen();
  PvActualHandAdjustedStatus status;
  EXPECT_FALSE(RecordPvHandAdjustedActualProof(*n, source->root, PAWN, MateLen{2}, consume, status, 0));
  EXPECT_STREQ(status.reason, "node_cap");
  EXPECT_FALSE(RecordPvHandAdjustedActualProof(*n, source->root, PAWN, MateLen{2}, consume, status, 10000, 2));
  EXPECT_STREQ(status.reason, "depth_cap");
  unsigned calls = 0;
  const std::function<bool()> one_stop = [&] { return ++calls != 4; };
  EXPECT_FALSE(RecordPvHandAdjustedActualProof(*n, source->root, PAWN, MateLen{2}, one_stop, status, 10000));
  EXPECT_STREQ(status.reason, "stop");
  auto wrong = std::make_shared<PvProofCertificateNode>(*source->root);
  MutatePvCompletedContextForTest(*wrong, [&](auto& value) { value.path_key ^= 1; });
  EXPECT_FALSE(RecordPvHandAdjustedActualProof(*n, wrong, PAWN, MateLen{2}, consume, status, 10000));
  EXPECT_STREQ(status.reason, "hand_adjusted_reference");
  EXPECT_FALSE(RecordPvHandAdjustedActualProof(*n, source->root, PAWN, MateLen{1}, consume, status, 10000));
  EXPECT_STREQ(status.reason, "hand_adjusted_above_comparison");
  EXPECT_EQ(n.Pos().sfen(), before);
}

TEST(PvVirtualProofLedgerTest, RepeatedNonterminalRequestKeepsPayloadHistoryAndRestoresHands) {
  TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  const Depth root_depth = n->GetDepth();
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    const auto depth = current.GetDepth() - root_depth;
    if (depth == 0) {
      return USI::to_move(current.Pos(), "1h5h");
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
    if (depth == 2) {
      for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
        if (!is_drop(move) && current.Pos().capture(move) && current.Pos().gives_check(move)) {
          return move;
        }
      }
    }
    return std::nullopt;
  };
  const auto source = ReadBoundedPvProofCertificate(*n, MateLen{5}, guide, kAlwaysTrue);
  ASSERT_TRUE(source);
  n->DoMove(source->root->Selected());
  const auto actual = source->root->Children().front().second;
  const auto before = n.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n);
  const std::vector<Move> history(n->MovesFromStart().begin(), n->MovesFromStart().end());
  PvVirtualProofLedger ledger;
  std::uint64_t calls = 0;
  ASSERT_TRUE(ledger.Observe(*n, actual, [&] {
    ++calls;
    return true;
  }));
  ASSERT_FALSE(ledger.requests.empty());
  const auto first_requests = ledger.requests;
  const auto first_bytes = ledger.bytes;
  const auto first_live = ledger.LiveMetadataBytes();
  EXPECT_GT(first_live, 0U);
  for (const auto& [key, request] : first_requests) {
    EXPECT_EQ(request.parent_sfen, before);
    const auto drop_scope = n->DoMoveScoped(request.drop);
    const auto capture_scope = n->DoMoveScoped(request.capture);
    EXPECT_EQ(request.native, detail::InterpositionProofContext(*n));
    EXPECT_EQ(request.native_sfen, n.Pos().sfen());
    EXPECT_EQ(request.history, (std::vector<Move>{n->MovesFromStart().begin(), n->MovesFromStart().end()}));
    const auto piece = move_dropped_piece(request.drop);
    n.Pos().steal_hand(piece);
    const auto restore = Defer([&] { n.Pos().give_hand(piece); });
    EXPECT_EQ(key, detail::InterpositionProofContext(*n));
    EXPECT_EQ(request.adjusted_sfen, n.Pos().sfen());
  }
  const auto first_calls = calls;
  calls = 0;
  ASSERT_TRUE(ledger.Observe(*n, actual, [&] {
    ++calls;
    return true;
  }));
  EXPECT_EQ(calls, first_calls);
  EXPECT_EQ(ledger.bytes, first_bytes);
  EXPECT_EQ(ledger.LiveMetadataBytes(), first_live);
  EXPECT_EQ(ledger.requests.size(), first_requests.size());
  for (const auto& [key, request] : ledger.requests) {
    const auto& old = first_requests.at(key);
    EXPECT_EQ(request.references, old.references + 1);
    EXPECT_EQ(request.observed_cap, old.observed_cap);
    EXPECT_EQ(request.native_proof, old.native_proof);
    EXPECT_EQ(request.native_sfen, old.native_sfen);
    EXPECT_EQ(request.adjusted_sfen, old.adjusted_sfen);
    EXPECT_EQ(request.history, old.history);
  }
  // 同長の異なる履歴も長さ違いも、同盤面の依存として流用しない。
  for (bool different_length : {false, true}) {
    PvVirtualProofLedger damaged;
    ASSERT_TRUE(damaged.Observe(*n, actual, kAlwaysTrue));
    for (auto& [key, request] : damaged.requests) {
      if (different_length) {
        request.history.push_back(MOVE_NONE);
      } else {
        request.history.front() = MOVE_NONE;
      }
    }
    EXPECT_FALSE(damaged.Observe(*n, actual, kAlwaysTrue));
    EXPECT_STREQ(damaged.reason, "request_context_conflict");
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(detail::InterpositionProofContext(*n), context);
  }
  // 一度の局所停止は、drop/capture/借り手駒を元の実履歴へ必ず戻す。
  for (std::uint64_t stop_at = 1; stop_at <= first_calls; ++stop_at) {
    PvVirtualProofLedger stopped;
    ASSERT_TRUE(stopped.Observe(*n, actual, kAlwaysTrue));
    calls = 0;
    EXPECT_FALSE(stopped.Observe(*n, actual, [&] { return ++calls != stop_at; })) << stop_at;
    EXPECT_EQ(n.Pos().sfen(), before) << stop_at;
    EXPECT_EQ(detail::InterpositionProofContext(*n), context) << stop_at;
    EXPECT_EQ((std::vector<Move>{n->MovesFromStart().begin(), n->MovesFromStart().end()}), history) << stop_at;
  }
  // 合法手列挙の一括課金（consume_many）は、consumeをk回呼ぶ逐次課金と成否・課金回数・台帳結果が同じ。
  // 任意の位置で停止しても、一括側は停止までの回数だけ課金する。
  for (std::uint64_t stop_at = 1; stop_at <= first_calls + 1; ++stop_at) {
    PvVirtualProofLedger sequential;
    PvVirtualProofLedger batched;
    std::uint64_t sequential_calls = 0;
    std::uint64_t batched_calls = 0;
    std::size_t batch_sizes = 0;
    const std::function<bool()> sequential_consume = [&] { return ++sequential_calls != stop_at; };
    const std::function<bool()> batched_consume = [&] { return ++batched_calls != stop_at; };
    const std::function<bool(std::size_t)> many = [&](std::size_t count) {
      batch_sizes += count;
      for (std::size_t i = 0; i < count; ++i) {
        if (!batched_consume()) {
          return false;
        }
      }
      return true;
    };
    const bool sequential_ok = sequential.Observe(*n, actual, sequential_consume);
    const bool batched_ok = batched.Observe(*n, actual, batched_consume, &many);
    EXPECT_EQ(batched_ok, sequential_ok) << stop_at;
    EXPECT_EQ(batched_calls, sequential_calls) << stop_at;
    EXPECT_EQ(batched.requests.size(), sequential.requests.size()) << stop_at;
    EXPECT_EQ(batched.bytes, sequential.bytes) << stop_at;
    EXPECT_STREQ(batched.reason, sequential.reason) << stop_at;
    if (stop_at > first_calls) {
      EXPECT_GT(batch_sizes, 0U);  // 停止しない場合は少なくとも1回は一括経路を通る。
    }
    EXPECT_EQ(n.Pos().sfen(), before) << stop_at;
  }
}

TEST(PvActualHandAdjustedTest, NonterminalCaptureReachesFullBatchAndStrictParentAdoption) {
  TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b g 1", NodeType::kOrNode};
  const std::function<bool()> consume = kAlwaysTrue;
  const Depth root_depth = n->GetDepth();
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    const auto depth = current.GetDepth() - root_depth;
    if (depth == 0) {
      return USI::to_move(current.Pos(), "1h5h");
    }
    // 盤上だけのmate1。長いcaptureは実3手を全証明し、仮想比較も同じcaptureで輸送する。
    for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
      if (!current.Pos().gives_check(move)) {
        continue;
      }
      const auto scope = n->DoMoveScoped(move);
      if (MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
        return move;
      }
    }
    if (depth == 2) {
      for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
        if (!is_drop(move) && current.Pos().capture(move) && current.Pos().gives_check(move)) {
          return move;
        }
      }
    }
    return std::nullopt;
  };
  PvProofCertificateReadStatus source_status;
  const auto source = ReadBoundedPvProofCertificate(*n, MateLen{5}, guide, consume, std::nullopt, &source_status);
  ASSERT_TRUE(source) << source_status.reason;
  ASSERT_EQ(source->root->Update().len, MateLen{5});
  unsigned nonterminal = 0;
  const PvVirtualProofProvider provider = [&](Node& native, Move drop, Move capture, const auto& completed,
                                              MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
    if (!completed) {
      return std::nullopt;
    }
    PvActualHandAdjustedStatus status;
    const auto hand_adjusted =
        RecordPvHandAdjustedActualProof(native, completed, move_dropped_piece(drop), cap, consume, status, 10000);
    if (!hand_adjusted) {
      return std::nullopt;
    }
    ++nonterminal;
    PvVirtualCaptureEvidence evidence{capture, completed, nullptr, hand_adjusted->projection.update.len};
    evidence.hand_adjusted_proof = hand_adjusted;
    return evidence;
  };
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto before = n.Pos().sfen();
  const auto rule = ReadComposedPvRuleProof(*n, source->root, consume, coverage, status, 10000, provider);
  ASSERT_TRUE(rule) << status.reason;
  EXPECT_GT(nonterminal, 0U);
  EXPECT_GT(coverage.nonterminal_virtual, 0U);
  EXPECT_TRUE(coverage.complete);
  ASSERT_TRUE(rule->projection);
  EXPECT_LT(rule->rule_upper, source->root->Update().len);
  EXPECT_TRUE(VerifyPvRuleProof(*n, rule, consume, &status, 10000)) << status.reason;
  CertifiedRepairState retained;
  ASSERT_TRUE(retained.RetainRule(*n, rule, consume));
  ASSERT_EQ(retained.rule_proofs.size(), 1U);
  EXPECT_TRUE(retained.rule_proofs.front().strict);
  EXPECT_TRUE(CanAdoptOwnedPvRuleProof(retained.rule_proofs.front(), rule->rule_upper));
  // 候補なし・停止時も完成Rを同じ実履歴で返し、別履歴には渡さない。
  const auto owned = retained.FindRule(*n, rule->rule_upper);
  ASSERT_TRUE(owned);
  const auto selected = SelectPvRuleRecomparison(*n, *owned, std::nullopt, kAlwaysFalse);
  ASSERT_TRUE(selected);
  MovesFromRoot display;
  for (auto witness = selected->witness; witness; witness = witness->Next()) {
    display.Push(witness->GetMove());
  }
  ASSERT_EQ(display.size(), selected->update.len.Len());
  EXPECT_TRUE(ValidatePvSuffix(*n, display, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, display));
  {
    const auto move = n->DoMoveScoped(display[0]);
    EXPECT_FALSE(retained.FindRule(*n, rule->rule_upper));
    EXPECT_FALSE(SelectPvRuleRecomparison(*n, *owned, std::nullopt, kAlwaysTrue));
  }
  PvRuleCompositionCoverage incomplete_coverage;
  const auto incomplete = ReadComposedPvRuleProof(*n, source->root, consume, incomplete_coverage, status, 10000);
  ASSERT_TRUE(incomplete) << status.reason;
  ASSERT_TRUE(incomplete->or_child);
  EXPECT_GT(incomplete_coverage.missing_virtual, 0U);
  ASSERT_TRUE(incomplete->or_child->batch);
  EXPECT_EQ(incomplete->or_child->batch->rule_version, 2U);
  for (const auto& row : incomplete->or_child->batch->candidates) {
    if (detail::NeedsInterpositionVirtualProof(row) && !row.virtual_capture) {
      EXPECT_FALSE(row.removed);
    }
  }
  EXPECT_TRUE(VerifyPvRuleProof(*n, incomplete, consume, &status, 10000)) << status.reason;
  EXPECT_EQ(n.Pos().sfen(), before);
}

TEST_F(PvInterpositionCertificateTest, PartialVirtualProofRemovesOnlySupportedDefense) {
  const detail::ScopedPvDisplayCaptureRule display_scope;
  TestNode n{"9/9/3p1pp2/3pk1p2/3p1pp2/6G2/5NN2/4r3R/4K4 b gsln 1", NodeType::kOrNode};
  const std::function<bool()> consume = kAlwaysTrue;
  n.Pos().set_nodes(&nodes_);
  core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen{15}, ExactLenTag{});
  const auto searched = core_.IterativeDeepeningSearch(*n, {});
  core_.PopExpansion();
  ASSERT_EQ(searched.Pn(), 0U);
  const Depth root_depth = n->GetDepth();
  const auto guide = [&](const Node& current) -> std::optional<Move> {
    const auto depth = current.GetDepth() - root_depth;
    if (depth == 0) {
      return USI::to_move(current.Pos(), "1h5h");
    }
    const auto tt_result = tt_.Retrieve<LookupMode::kExactLen>(current).result;
    if (tt_result.Pn() == 0 && tt_result.GetProvenData().pv_move != MOVE_NONE) {
      return tt_result.GetProvenData().pv_move;
    }
    // 盤上だけのmate1。長いcaptureは実3手を全証明し、仮想比較も同じcaptureで輸送する。
    for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
      if (!current.Pos().gives_check(move)) {
        continue;
      }
      const auto scope = n->DoMoveScoped(move);
      if (MoveList<LEGAL_ALL>{n.Pos()}.size() == 0) {
        return move;
      }
    }
    if (depth == 2) {
      for (const Move move : MoveList<LEGAL_ALL>{current.Pos()}) {
        if (!is_drop(move) && current.Pos().capture(move) && current.Pos().gives_check(move)) {
          return move;
        }
      }
    }
    return std::nullopt;
  };
  PvProofCertificateReadStatus source_status;
  const auto source = ReadBoundedPvProofCertificate(*n, MateLen{15}, guide, consume, std::nullopt, &source_status);
  ASSERT_TRUE(source) << source_status.reason;
  EXPECT_GT(source->root->Update().len, MateLen{0});
  unsigned nonterminal = 0;
  const PvVirtualProofProvider provider = [&](Node& native, Move drop, Move capture, const auto& completed,
                                              MateLen cap) -> std::optional<PvVirtualCaptureEvidence> {
    if (!completed || move_dropped_piece(drop) != KNIGHT) {
      return std::nullopt;
    }
    PvActualHandAdjustedStatus status;
    const auto hand_adjusted =
        RecordPvHandAdjustedActualProof(native, completed, move_dropped_piece(drop), cap, consume, status, 10000);
    if (!hand_adjusted) {
      return std::nullopt;
    }
    ++nonterminal;
    PvVirtualCaptureEvidence evidence{capture, completed, nullptr, hand_adjusted->projection.update.len};
    evidence.hand_adjusted_proof = hand_adjusted;
    return evidence;
  };
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  const auto before = n.Pos().sfen();
  const auto rule = ReadComposedPvRuleProof(*n, source->root, consume, coverage, status, 10000, provider);
  ASSERT_TRUE(rule) << status.reason;
  EXPECT_GT(nonterminal, 0U);
  EXPECT_GT(coverage.nonterminal_virtual, 0U);
  EXPECT_TRUE(coverage.complete);
  ASSERT_TRUE(rule->or_child && rule->or_child->batch);
  const auto& rows = rule->or_child->batch->candidates;
  for (const char* text : {"N*5e", "L*5e", "S*5e", "G*5e"}) {
    const auto row =
        std::find_if(rows.begin(), rows.end(), [&](const auto& item) { return USI::move(item.move) == text; });
    ASSERT_NE(row, rows.end()) << text;
    if (text[0] == 'N') {
      EXPECT_TRUE(row->virtual_capture);
      EXPECT_TRUE(row->removed);
    } else {
      EXPECT_FALSE(row->virtual_capture);
      EXPECT_FALSE(row->removed);
    }
  }
  ASSERT_TRUE(rule->or_child->projection && rule->or_child->projection->witness);
  const Move selected_defense = rule->or_child->projection->witness->GetMove();
  const auto selected_row =
      std::find_if(rows.begin(), rows.end(), [&](const auto& item) { return item.move == selected_defense; });
  ASSERT_NE(selected_row, rows.end());
  EXPECT_FALSE(selected_row->removed);
  EXPECT_NE(USI::move(selected_defense), "N*5e");
  auto damaged_root = std::make_shared<PvRuleProofNode>(*rule);
  auto damaged_and = std::make_shared<PvRuleProofNode>(*rule->or_child);
  auto missing = std::find_if(damaged_and->batch->candidates.begin(), damaged_and->batch->candidates.end(),
                              [](const auto& item) { return USI::move(item.move) == "G*5e"; });
  ASSERT_NE(missing, damaged_and->batch->candidates.end());
  missing->removed = true;
  damaged_root->or_child = damaged_and;
  EXPECT_FALSE(VerifyPvRuleProof(*n, damaged_root, consume, &status, 10000));
  ASSERT_TRUE(rule->projection);
  EXPECT_EQ(rule->rule_upper, source->root->Update().len);
  EXPECT_GT(rule->rule_upper, MateLen{3});  // 残した防御が短い詰みより長い。
  EXPECT_TRUE(VerifyPvRuleProof(*n, rule, consume, &status, 10000)) << status.reason;
  CertifiedRepairState retained;
  ASSERT_TRUE(retained.RetainRule(*n, rule, consume));
  ASSERT_EQ(retained.rule_proofs.size(), 1U);
  EXPECT_TRUE(retained.rule_proofs.front().strict);
  EXPECT_TRUE(CanAdoptOwnedPvRuleProof(retained.rule_proofs.front(), rule->rule_upper));
  // 候補なし・停止時も完成Rを同じ実履歴で返し、別履歴には渡さない。
  const auto owned = retained.FindRule(*n, rule->rule_upper);
  ASSERT_TRUE(owned);
  const auto selected = SelectPvRuleRecomparison(*n, *owned, std::nullopt, kAlwaysFalse);
  ASSERT_TRUE(selected);
  MovesFromRoot display;
  for (auto witness = selected->witness; witness; witness = witness->Next()) {
    display.Push(witness->GetMove());
  }
  ASSERT_EQ(display.size(), selected->update.len.Len());
  EXPECT_TRUE(ValidatePvSuffix(*n, display, nullptr));
  EXPECT_TRUE(IsStrictPvTerminal(*n, display));
  {
    const auto move = n->DoMoveScoped(display[0]);
    EXPECT_FALSE(retained.FindRule(*n, rule->rule_upper));
    EXPECT_FALSE(SelectPvRuleRecomparison(*n, *owned, std::nullopt, kAlwaysTrue));
  }
  EXPECT_EQ(n.Pos().sfen(), before);
}

TEST(PvActualHandAdjustedTest, ThreeMovePositionEnumeratesActualInterpositionsAndCaptures) {
  TestNode n{"6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pr2b4g4s4n3l15p 1", NodeType::kOrNode};
  for (const char* text : {"P*1b", "1a2a", "7i2i"}) {
    const Move move = USI::to_move(n.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move)) << text;
    ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(move)) << text;
    n->DoMove(move);
  }
  ASSERT_EQ(n->GetNodeType(), NodeType::kAndNode);
  std::vector<std::string> actual;
  for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
    actual.push_back(USI::move(move));
  }
  std::vector<std::string> expected;
  for (const char rank : std::string{"hgfedcb"}) {
    for (const char piece : std::string{"PLSGBRN"}) {
      if (rank == 'h' && piece == 'N') {
        continue;
      }
      expected.push_back(std::string(1, piece) + "*2" + rank);
    }
  }
  std::sort(actual.begin(), actual.end());
  std::sort(expected.begin(), expected.end());
  ASSERT_EQ(actual, expected);
  ASSERT_EQ(actual.size(), 48U);
  const auto history = n.Pos().sfen();
  for (const auto& text : expected) {
    const Move drop = USI::to_move(n.Pos(), text);
    ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(drop)) << text;
    const auto drop_scope = n->DoMoveScoped(drop);
    const Move capture = USI::to_move(n.Pos(), "2i2" + text.substr(3));
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(capture)) << text;
    EXPECT_TRUE(n.Pos().gives_check(capture)) << text;
    EXPECT_FALSE(n->RepetitionStartOrInferiorAfter(capture)) << text;
  }
  EXPECT_EQ(n.Pos().sfen(), history);
}

// 通常go mateの出力を、探索結果に依存せず元局面から合法再生する。
TEST(PvActualHandAdjustedTest, NormalGoLinesHaveCertifiedCaptureTerminalAndNoUnusedPieces) {
  {
    SCOPED_TRACE("threeply");
    TestNode n{"6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pr2b4g4s4n3l15p 1", NodeType::kOrNode};
    const auto before = n.Pos().sfen();
    const auto path = n->GetPathKey();
    const std::vector<std::string> moves{"P*1b", "1a2a", "7i2i"};
    for (const auto& text : moves) {
      const Move move = USI::to_move(n.Pos(), text);
      ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move)) << text;
      ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(move)) << text;
      if (n->GetNodeType() == NodeType::kOrNode) {
        ASSERT_TRUE(n.Pos().gives_check(move)) << text;
      }
      n->DoMove(move);
    }
    PvCaptureTerminalStatus status;
    EXPECT_TRUE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue, &status));
    EXPECT_NE(status.kind, PvCaptureTerminalKind::kNone);
    EXPECT_EQ(Count(n->OrHand()), 0U);
    for (std::size_t i = 0; i < moves.size(); ++i) {
      n->UndoMove();
    }
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_TRUE(n->MovesFromStart().empty());
  }
  {
    SCOPED_TRACE("zukou72");
    TestNode n{"9/9/2ls5/9/2p6/l2+Pg4/6+b1+r/+pp+Bg2+p+p1/2P+skS2+R b 2GS4n2l11p 1", NodeType::kOrNode};
    const auto before = n.Pos().sfen();
    const auto path = n->GetPathKey();
    const std::vector<std::string> moves{"G*5h", "6h5h", "S*4h", "5h4h", "4i5h", "5i5h", "G*5g", "5h5g", "7h5f",
                                         "5g5h", "G*5g", "5h6h", "5g6g", "6h7i", "5f5g", "7i7h", "1i6i", "7h8g",
                                         "6g7g", "8g7g", "6i6g", "7g8f", "5g6h", "8f8e", "6g8g", "8e9d", "6h9e",
                                         "9d9e", "S*8d", "9e9d", "8g9f", "9d8d", "L*8e", "8d7d", "9f9d"};
    for (const auto& text : moves) {
      const Move move = USI::to_move(n.Pos(), text);
      ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move)) << text;
      ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(move)) << text;
      if (n->GetNodeType() == NodeType::kOrNode) {
        ASSERT_TRUE(n.Pos().gives_check(move)) << text;
      }
      n->DoMove(move);
    }
    PvCaptureTerminalStatus status;
    EXPECT_TRUE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue, &status));
    EXPECT_NE(status.kind, PvCaptureTerminalKind::kNone);
    EXPECT_EQ(Count(n->OrHand()), 0U);
    for (std::size_t i = 0; i < moves.size(); ++i) {
      n->UndoMove();
    }
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_TRUE(n->MovesFromStart().empty());
  }
}

TEST(PvActualHandAdjustedTest, ThreeMoveFixedCaptureLeavesCertifiedDescendingTerminal) {
  TestNode n{"6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pr2b4g4s4n3l15p 1", NodeType::kOrNode};
  for (const char* text : {"P*1b", "1a2a", "7i2i"}) {
    const Move move = USI::to_move(n.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move));
    ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(move));
    n->DoMove(move);
  }
  const auto root_sfen = n.Pos().sfen();
  const auto root_path = n->GetPathKey();
  for (const char* text : {"P*2h", "P*2g", "P*2c"}) {
    const Move drop = USI::to_move(n.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(drop));
    ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(drop));
    const auto drop_scope = n->DoMoveScoped(drop);
    const Move capture = USI::to_move(n.Pos(), std::string{"2i2"} + text[3]);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(capture));
    ASSERT_TRUE(n.Pos().gives_check(capture));
    ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(capture));
    const auto capture_scope = n->DoMoveScoped(capture);
    ASSERT_FALSE(n.Pos().is_mated());
    const auto before = n.Pos().sfen();
    const auto path = n->GetPathKey();
    PvCaptureTerminalStatus status;
    EXPECT_TRUE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue, &status)) << text;
    EXPECT_NE(status.kind, PvCaptureTerminalKind::kNone) << text;
    EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysFalse)) << text;
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(n->GetPathKey(), path);
  }
  EXPECT_EQ(n.Pos().sfen(), root_sfen);
  EXPECT_EQ(n->GetPathKey(), root_path);
}

TEST(PvActualHandAdjustedTest, RemovedAttackDropAndAncestorHistoryAreUnknown) {
  TestNode native{"3pkp3/3p1p3/5G3/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};
  const std::function<bool()> consume = kAlwaysTrue;
  const auto source = ReadBoundedPvProofCertificate(
      *native, MateLen{1}, [](const Node& n) -> std::optional<Move> { return USI::to_move(n.Pos(), "G*5b"); }, consume);
  ASSERT_TRUE(source);
  TestNode adjusted{"3pkp3/3p1p3/5G3/9/9/9/9/9/4K4 b g 1", NodeType::kOrNode};
  const auto before = adjusted.Pos().sfen();
  PvActualHandAdjustedStatus status;
  EXPECT_FALSE(ReplayPvHandAdjustedActualProof(*adjusted, source->root, GOLD, consume, status, 10000));
  EXPECT_STREQ(status.reason, "legal_or_history");
  const std::vector<std::pair<Key, Hand>> ancestors{{adjusted->BoardKey(), adjusted->OrHand()}};
  EXPECT_FALSE(ReplayPvHandAdjustedActualProof(*adjusted, source->root, GOLD, consume, status, 10000,
                                               kPvProofReadDepthLimit, ancestors));
  EXPECT_STREQ(status.reason, "history");
  const std::vector<const PvProofCertificateNode*> owners{source->root.get()};
  EXPECT_FALSE(ReplayPvHandAdjustedActualProof(*adjusted, source->root, GOLD, consume, status, 10000,
                                               kPvProofReadDepthLimit, {}, owners));
  EXPECT_STREQ(status.reason, "proof_cycle");
  EXPECT_EQ(adjusted.Pos().sfen(), before);
  // Recordは実capture直後AND専用。手駒転送の向きが違うORから開始しない。
  EXPECT_FALSE(RecordPvHandAdjustedActualProof(*native, source->root, GOLD, MateLen{1}, consume, status, 10000));
  EXPECT_STREQ(status.reason, "hand_adjusted_reference");
}

TEST(PvRuleSupportSelectionTest, CompletedFixedRuleBaselineCanGuideSameActualChildAcquisition) {
  auto batch = MakeSupportSelectionDraft();
  auto fixed = std::make_shared<PvProofCertificateNode>();
  MutatePvCompletedUpdateForTest(*fixed, [&](auto& value) { value.len = MateLen{15}; });
  batch.candidates[0].actual_child = fixed;
  batch.candidates[0].child_rule_upper = MateLen{11};
  for (std::size_t i = 1; i < batch.candidates.size(); ++i) {
    batch.candidates[i].actual_child = fixed;
    batch.candidates[i].child_rule_upper = MateLen{15};
  }
  const auto plan = detail::PlanPvCompletedSupportChildGoals(batch, MateLen{13});
  EXPECT_EQ(plan, (std::vector<std::pair<std::size_t, MateLen>>{{1, MateLen{14}}, {2, MateLen{14}}}));
  // 取得hintだけで、C16>B12+3や未取得Vによる保持条件は変わらない。
  detail::ComposeInterpositionBatch(batch);
  for (std::size_t i = 1; i < batch.candidates.size(); ++i) {
    EXPECT_FALSE(batch.candidates[i].removed);
  }
  EXPECT_TRUE(detail::PlanPvNativeHandAdjustedRows(batch, MateLen{13}).empty());
}

TEST(PvRuleSupportSelectionTest, CompletedSupportDoesNotInventBaselineOrRetryPriorHint) {
  auto batch = MakeSupportSelectionDraft();
  auto fixed = std::make_shared<PvProofCertificateNode>();
  MutatePvCompletedUpdateForTest(*fixed, [&](auto& value) { value.len = MateLen{11}; });
  for (auto& row : batch.candidates) {
    row.actual_child = fixed;
    row.child_rule_upper = MateLen{15};
  }
  batch.candidates[0].child_rule_upper = MateLen{11};
  EXPECT_TRUE(detail::PlanPvCompletedSupportChildGoals(batch, MateLen{13}).empty());
  MutatePvCompletedUpdateForTest(*fixed, [&](auto& value) { value.len = MateLen{15}; });
  EXPECT_TRUE(detail::PlanPvCompletedSupportChildGoals(batch, MateLen{11}).empty());
  EXPECT_TRUE(detail::PlanPvCompletedSupportChildGoals(batch, MateLen::Zero()).empty());
  batch.candidates.erase(batch.candidates.begin());
  EXPECT_TRUE(detail::PlanPvCompletedSupportChildGoals(batch, MateLen{13}).empty());
}

TEST_F(PvInterpositionCertificateTest, StrictDisplayPortfolioKeepsLongerCompletedHeightAndRestoresState) {
  TestNode n{"9/9/2ls5/1k7/2p6/+R2+P5/6+b1+r/+pp3g+p+p1/9 b Lb3g3s4n2l12p 33", NodeType::kOrNode};
  nodes_ = 0;
  n.Pos().set_nodes(&nodes_);
  CertifiedRepairProbe probe;
  const auto original =
      core_.Certified().ReadFinitePvVirtualProof(*n, MateLen{5}, kAlwaysTrue, 250, 100000, 50000, probe);
  ASSERT_TRUE(original) << probe.certificate_reason;
  ASSERT_EQ(original->resolution.update.len, MateLen{5});
  ASSERT_GT(original->resolution.update.effective_unused, 0U);
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus verify;
  const auto soft = ReadComposedPvRuleProof(*n, original->root, kAlwaysTrue, coverage, verify);
  ASSERT_TRUE(soft) << verify.reason;
  ASSERT_TRUE(soft->projection);
  ASSERT_TRUE(VerifyPvRuleProof(*n, soft, kAlwaysTrue, &verify)) << verify.reason;
  MovesFromRoot selected;
  for (auto w = soft->projection->witness; w; w = w->Next()) {
    selected.Push(w->GetMove());
  }
  ASSERT_FALSE(IsStrictPvTerminal(*n, selected));
  const auto before = n.Pos().sfen();
  const auto context = detail::InterpositionProofContext(*n);
  const auto history = n->MovesFromStart();
  const auto repetitions = n->RepetitionSnapshot();
  const auto tt_digest = diagnostic::PvFixture::TableDigest(tt_);
  const auto restored = [&] {
    EXPECT_EQ(n.Pos().sfen(), before);
    EXPECT_EQ(detail::InterpositionProofContext(*n), context);
    EXPECT_TRUE(n->HasRepetitionSnapshot(repetitions));
    EXPECT_TRUE(std::equal(history.begin(), history.end(), n->MovesFromStart().begin(), n->MovesFromStart().end()));
    EXPECT_EQ(diagnostic::PvFixture::TableDigest(tt_), tt_digest);
  };
  std::uint64_t calls = 0;
  PvProofCertificateReadStatus status;
  const auto completed = ReadStrictPvDisplayRepair(
      *n, original->root, selected, MateLen{9},
      [&] {
        ++calls;
        return true;
      },
      status, 1000000);
  ASSERT_TRUE(completed) << status.reason;
  EXPECT_GT(completed->resolution.update.len, soft->rule_upper);
  EXPECT_EQ(completed->resolution.update.effective_unused, 0U);
  EXPECT_TRUE(HasStrictPvRuleDisplay(*n, completed->resolution, kAlwaysTrue));
  auto rule = std::make_shared<PvRuleProofNode>();
  rule->actual_root = completed->root;
  rule->rule_upper = completed->resolution.update.len;
  rule->projection = completed->resolution;
  EXPECT_TRUE(VerifyPvRuleProof(*n, rule, kAlwaysTrue, &verify)) << verify.reason;
  CertifiedRepairState lookup;
  ASSERT_TRUE(lookup.RetainRule(*n, soft, kAlwaysTrue));
  ASSERT_TRUE(lookup.RetainRule(*n, rule, kAlwaysTrue));
  const auto soft_owned = lookup.rule_proofs[0];
  const auto strict_owned = lookup.rule_proofs[1];
  ASSERT_TRUE(soft_owned.quality_admitted);
  ASSERT_FALSE(soft_owned.strict);
  ASSERT_TRUE(soft_owned.capture_terminal);
  ASSERT_TRUE(strict_owned.quality_admitted);
  ASSERT_TRUE(strict_owned.strict);
  ASSERT_EQ(strict_owned.actual_unused, 0U);
  ASSERT_LT(soft_owned.root->rule_upper, strict_owned.root->rule_upper);
  for (const bool reverse : {false, true}) {
    lookup.rule_proofs = reverse ? std::vector<OwnedPvRuleProof>{strict_owned, soft_owned}
                                 : std::vector<OwnedPvRuleProof>{soft_owned, strict_owned};
    const auto strict_result = lookup.FindRule(*n, strict_owned.root->rule_upper, nullptr, true);
    ASSERT_TRUE(strict_result);
    EXPECT_EQ(strict_result->root, rule);
    EXPECT_FALSE(lookup.FindRule(*n, soft_owned.root->rule_upper, nullptr, true));
    const auto default_result = lookup.FindRule(*n, strict_owned.root->rule_upper);
    ASSERT_TRUE(default_result);
    EXPECT_EQ(default_result->root, soft);
  }
  Node wrong_history{n.Pos(), n->GetNodeType(), n->GetPathKey() ^ 1, n->GetDepth()};
  EXPECT_FALSE(lookup.FindRule(wrong_history, strict_owned.root->rule_upper, nullptr, true));
  EXPECT_EQ(original->resolution.update.len, MateLen{5});
  restored();
  for (const auto point : {std::uint64_t{1}, std::uint64_t{2}, calls / 4, calls / 2, calls - 1, calls}) {
    std::uint64_t step_calls = 0;
    EXPECT_FALSE(ReadStrictPvDisplayRepair(
        *n, original->root, selected, MateLen{9}, [&] { return ++step_calls != point; }, status, 1000000))
        << point;
    EXPECT_TRUE(status.stop_hit);
    restored();
  }
  EXPECT_FALSE(ReadStrictPvDisplayRepair(*n, original->root, selected, MateLen{9}, kAlwaysTrue, status, 1));
  restored();
  std::uint64_t fresh = 0;
  {
    PvWorkBudget::FreshHScope no_fresh{0, fresh};
    EXPECT_FALSE(ReadStrictPvDisplayRepair(*n, original->root, selected, MateLen{9}, kAlwaysTrue, status, 1000000));
  }
  EXPECT_EQ(fresh, 0U);
  restored();
}

}  // namespace komori::search
