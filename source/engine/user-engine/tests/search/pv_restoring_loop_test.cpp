#include <gtest/gtest.h>

#include "komori/search/engine/pv_fixture.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"
#include "komori/search/pv/certificate/proof_certificate_reader.hpp"
#include "komori/search/pv/certificate/selection_compare.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

// 61桂は71飛にpinされる。玉方のP*42-Rx42-P*62を含む全枝を実際に再生する。
constexpr char kLoopSfen[] = "2Rnk1l2/3p1Rp2/2B3B2/9/9/9/9/9/9 b G4p 1";

std::optional<PvProofCertificate> LoopActual(Node& n, unsigned cycles = 2) {
  const auto root_depth = n.GetDepth() + (n.GetNodeType() == NodeType::kOrNode ? 1 : 0);
  const auto guide = [&](const Node& node) -> std::optional<Move> {
    if (node.GetDepth() < root_depth) {
      return make_move(SQ_42, SQ_62, B_ROOK);
    }
    if (node.GetDepth() - root_depth <= static_cast<Depth>(4 * cycles - 3) && node.Pos().king_square(WHITE) == SQ_51 &&
        node.Pos().piece_on(SQ_33) == B_BISHOP && node.Pos().piece_on(SQ_73) == B_BISHOP &&
        node.Pos().piece_on(SQ_31) == W_LANCE) {
      return node.Pos().piece_on(SQ_62) == B_ROOK ? make_move(SQ_62, SQ_42, B_ROOK) : make_move(SQ_42, SQ_62, B_ROOK);
    }
    return make_move_drop(GOLD, SQ_52, BLACK);
  };
  return ReadBoundedPvProofCertificate(n, MateLen{12}, guide, kAlwaysTrue);
}

std::shared_ptr<const PvRuleProofNode> LoopRule(Node& n, const PvProofCertificate& actual, bool allow = true) {
  PvRuleCompositionCoverage coverage;
  PvInterpositionVerificationStatus status;
  return ReadComposedPvRuleProof(n, actual.root, kAlwaysTrue, coverage, status, 2 * kPvProofCertificateNodeLimit, {},
                                 {}, std::nullopt, {}, kPvProofReadDepthLimit, false, allow);
}

TEST(PvRestoringLoopTest, ImprovesCompletedEightPlyProofToStrictTwoPlyDisplay) {
  TestNode node{kLoopSfen, NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  const auto actual = LoopActual(*node);
  ASSERT_TRUE(actual);
  EXPECT_EQ(actual->root->Update().len, MateLen{8});
  const auto ordinary = LoopRule(*node, *actual, false);
  ASSERT_TRUE(ordinary);
  EXPECT_EQ(ordinary->rule_upper, MateLen{2});
  EXPECT_FALSE(ordinary->restoring_history);
  const auto rule = LoopRule(*node, *actual);
  ASSERT_TRUE(rule);
  EXPECT_EQ(rule->kind, PvRuleProofKind::kRestoringLoops);
  EXPECT_EQ(rule->rule_upper, MateLen{2});
  EXPECT_LE(rule->rule_upper, rule->or_child->rule_upper);
  ASSERT_TRUE(rule->projection);
  EXPECT_TRUE(HasStrictPvRuleDisplay(*node, *rule->projection, kAlwaysTrue));
  PvInterpositionVerificationStatus status;
  ASSERT_TRUE(VerifyPvRuleProof(*node, rule, kAlwaysTrue, &status)) << status.reason;
  EXPECT_EQ(actual->root->Update().len, MateLen{8});
}

TEST(PvRestoringLoopTest, DifferentHistoryChangesExclusionAndCannotReuseProof) {
  TestNode node{kLoopSfen, NodeType::kOrNode};
  const auto move = make_move(SQ_42, SQ_62, B_ROOK);
  node->DoMove(move);
  const auto actual = LoopActual(*node, 1);
  ASSERT_TRUE(actual);
  const auto rule = LoopRule(*node, *actual);
  ASSERT_TRUE(rule);
  ASSERT_EQ(rule->kind, PvRuleProofKind::kRestoringLoops);
  ASSERT_TRUE(rule->restoring_history);
  Node fresh{node.Pos(), node->GetNodeType(), node->GetPathKey(), node->GetDepth()};
  PvInterpositionVerificationStatus status;
  EXPECT_FALSE(VerifyPvRuleProof(fresh, rule, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "restoring_history");
  const auto fresh_actual = LoopActual(fresh, 1);
  ASSERT_TRUE(fresh_actual);
  const auto fresh_rule = LoopRule(fresh, *fresh_actual);
  ASSERT_TRUE(fresh_rule);
  EXPECT_NE(fresh_rule->kind, PvRuleProofKind::kRestoringLoops);
  EXPECT_FALSE(fresh_rule->restoring_history);
  // 同じNode、同じ着手列、同じSFENでもskip登録は同じ履歴としない。
  const auto before = node.Pos().sfen();
  node->UndoMove();
  node->DoMove<kSkipRepetitionJudge>(move);
  EXPECT_EQ(node.Pos().sfen(), before);
  EXPECT_FALSE(rule->restoring_history->Matches(*node));
  node->UndoMove<kSkipRepetitionJudge>();
  node->DoMove(move);
  EXPECT_TRUE(rule->restoring_history->Matches(*node));
  EXPECT_TRUE(VerifyPvRuleProof(*node, rule, kAlwaysTrue, &status));
}

TEST(PvRestoringLoopTest, OneNonRestoringDefensePreventsRestoringDropExclusion) {
  // 71飛を置かない場合、61桂が73角を取って復元を避けられる。
  TestNode node{"3nk1l2/3p1Rp2/2B3B2/9/9/9/9/9/9 b G4p 1", NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  const auto actual = LoopActual(*node);
  ASSERT_TRUE(actual);
  const auto rule = LoopRule(*node, *actual);
  ASSERT_TRUE(rule);
  EXPECT_NE(rule->kind, PvRuleProofKind::kRestoringLoops);
  // 従来無駄合で除外される場合と、今回の強制復元の不成立を区別する。
  PvInterpositionVerificationStatus status;
  const std::function<bool()> consume = kAlwaysTrue;
  detail::InterpositionProofReplay replay{*node, 2 * kPvProofCertificateNodeLimit, consume, status, {}, {},
                                          {},    kPvProofReadDepthLimit,           false,   true};
  std::vector<Depth> returns;
  ASSERT_TRUE(replay.Read(actual->root, std::nullopt, &returns));
  for (std::size_t i = 0; i < actual->root->Children().size(); ++i) {
    if (actual->root->Children()[i].first == make_move_drop(PAWN, SQ_42, WHITE)) {
      EXPECT_GT(returns[i], node->GetDepth());
    }
  }
}

TEST(PvRestoringLoopTest, ParentPropagationCannotRetainOrTransferRestoringRule) {
  TestNode node{kLoopSfen, NodeType::kOrNode};
  const auto actual = LoopActual(*node);
  ASSERT_TRUE(actual);
  const auto ordinary = LoopRule(*node, *actual, false);
  ASSERT_TRUE(ordinary);
  EXPECT_FALSE(ordinary->restoring_history);
  const auto rule = LoopRule(*node, *actual);
  ASSERT_TRUE(rule);
  ASSERT_EQ(rule->kind, PvRuleProofKind::kOr);
  ASSERT_TRUE(rule->restoring_history);
  EXPECT_EQ(rule->rule_upper, MateLen{3});
  CertifiedRepairState state;
  EXPECT_FALSE(state.RetainRule(*node, rule, kAlwaysTrue));
  EXPECT_TRUE(state.rule_proofs.empty());
  EXPECT_FALSE(state.FindRule(*node, MateLen::MaxLen()));
  // 祖先ORのcontextを合わせても他Nodeへ認証を渡せない。
  Node fresh{node.Pos(), node->GetNodeType(), node->GetPathKey(), node->GetDepth()};
  PvInterpositionVerificationStatus status;
  EXPECT_FALSE(VerifyPvRuleProof(fresh, rule, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "restoring_history");
}

TEST(PvRestoringLoopTest, EqualInferiorAndIncomparableHandsDoNotAuthorizeExclusion) {
  TestNode node{kLoopSfen, NodeType::kOrNode};
  const auto root_depth = node->GetDepth();
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  node->DoMove(make_move_drop(PAWN, SQ_42, WHITE));
  node->DoMove(make_move(SQ_62, SQ_42, B_ROOK));
  node->DoMove(make_move_drop(PAWN, SQ_62, WHITE));
  ASSERT_EQ(detail::PvRestoringLoopReturnDepth(*node), root_depth);
  node.Pos().give_hand(PAWN);
  node.Pos().give_hand(PAWN);
  EXPECT_EQ(detail::PvRestoringLoopReturnDepth(*node), kMaxDepthFromRoot);  // 等値
  node.Pos().give_hand(GOLD);
  EXPECT_EQ(detail::PvRestoringLoopReturnDepth(*node), kMaxDepthFromRoot);  // 劣等
  node.Pos().steal_hand(PAWN);
  EXPECT_EQ(detail::PvRestoringLoopReturnDepth(*node), kMaxDepthFromRoot);  // 歩と金は比較不能
  node.Pos().steal_hand(GOLD);
  node.Pos().steal_hand(PAWN);
  EXPECT_EQ(detail::PvRestoringLoopReturnDepth(*node), root_depth);
}

TEST(PvRestoringLoopTest, DefaultVirtualProviderCannotImportHistoryDependentRule) {
  TestNode node{kLoopSfen, NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  const auto actual = LoopActual(*node);
  ASSERT_TRUE(actual);
  const auto rule = LoopRule(*node, *actual);
  ASSERT_TRUE(rule);
  ASSERT_TRUE(rule->restoring_history);
  PvVirtualCaptureEvidence evidence;
  evidence.adjusted_proof = actual->root;
  evidence.adjusted_rule_proof = rule;
  const std::function<bool()> consume = kAlwaysTrue;
  PvInterpositionVerificationStatus status;
  detail::InterpositionProofReplay ordinary{*node, 2 * kPvProofCertificateNodeLimit, consume, status};
  EXPECT_FALSE(ordinary.ReadVirtualAdjusted(evidence));
  EXPECT_STREQ(status.reason, "restoring_virtual_scope");
  status = {};
  detail::InterpositionProofReplay explicit_scope{*node, 2 * kPvProofCertificateNodeLimit, consume, status, {}, {},
                                                  {},    kPvProofReadDepthLimit,           false,   true};
  EXPECT_EQ(explicit_scope.ReadVirtualAdjusted(evidence), std::optional{MateLen{2}});
}

TEST(PvRestoringLoopTest, RejectsTamperingStopsAndCapsAndRestoresEveryHistoryField) {
  TestNode node{kLoopSfen, NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  const auto actual = LoopActual(*node);
  ASSERT_TRUE(actual);
  const auto rule = LoopRule(*node, *actual);
  ASSERT_TRUE(rule);
  const auto before = node.Pos().sfen();
  const auto path = node->GetPathKey();
  const auto modes = node->RepetitionModesFromStart();
  const auto snapshot = node->RepetitionSnapshot();
  PvInterpositionVerificationStatus status;
  EXPECT_FALSE(VerifyPvRuleProof(*node, rule, kAlwaysFalse, &status));
  EXPECT_STREQ(status.reason, "stop");
  EXPECT_FALSE(VerifyPvRuleProof(*node, rule, kAlwaysTrue, &status, 1));
  auto damaged = std::make_shared<PvRuleProofNode>(*rule);
  auto base = std::make_shared<PvRuleProofNode>();
  base->actual_root = rule->actual_root;
  base->rule_upper = rule->actual_root->Update().len;
  damaged->or_child = base;
  EXPECT_FALSE(VerifyPvRuleProof(*node, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_structure");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->restoring_history.reset();
  EXPECT_FALSE(VerifyPvRuleProof(*node, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "restoring_history");
  damaged = std::make_shared<PvRuleProofNode>(*rule);
  damaged->rule_upper = MateLen::Zero();
  EXPECT_FALSE(VerifyPvRuleProof(*node, damaged, kAlwaysTrue, &status));
  EXPECT_STREQ(status.reason, "rule_upper");
  EXPECT_EQ(node.Pos().sfen(), before);
  EXPECT_EQ(node->GetPathKey(), path);
  EXPECT_EQ(node->RepetitionModesFromStart(), modes);
  EXPECT_TRUE(node->HasRepetitionSnapshot(snapshot));
  EXPECT_TRUE(VerifyPvRuleProof(*node, rule, kAlwaysTrue, &status));
}

}  // namespace
}  // namespace komori::search
