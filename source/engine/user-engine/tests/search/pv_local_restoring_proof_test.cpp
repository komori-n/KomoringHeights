#include <gtest/gtest.h>

#include "komori/search/pv/repair/local_restoring_proof.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
constexpr char kSfen[] = "2Rnk1l2/3p1Rp2/2B3B2/9/9/9/9/9/9 b G4p 1";

auto LoopGuide() {
  return [](const Node& n) -> std::optional<Move> {
    if (n.Pos().king_square(WHITE) == SQ_51 && n.Pos().piece_on(SQ_33) == B_BISHOP &&
        n.Pos().piece_on(SQ_73) == B_BISHOP && n.Pos().piece_on(SQ_31) == W_LANCE && n.GetDepth() < 8) {
      return n.Pos().piece_on(SQ_62) == B_ROOK ? make_move(SQ_62, SQ_42, B_ROOK) : make_move(SQ_42, SQ_62, B_ROOK);
    }
    return make_move_drop(GOLD, SQ_52, BLACK);
  };
}

TEST(PvLocalRestoringProofTest, KeepsDirectMateChildrenWithoutUnnecessaryReturnPrefixes) {
  TestNode node{kSfen, NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  const auto before = node.Pos().sfen();
  const auto snapshot = node->RepetitionSnapshot();
  PvLocalRestoringStatus status;
  std::size_t guide_calls = 0;
  const auto guide = [&](const Node& n) -> std::optional<Move> {
    ++guide_calls;
    return LoopGuide()(n);
  };
  const auto proof = AcquirePvLocalRestoringRule(*node, 8, guide, kAlwaysTrue, status, 100000);
  ASSERT_TRUE(proof) << status.reason;
  const auto verified = VerifyPvLocalRestoringRule(*node, proof, kAlwaysTrue, status, 100000);
  ASSERT_TRUE(verified);
  EXPECT_EQ(verified->excluded, 0U);
  EXPECT_GT(status.direct_mate_children, 0U);
  EXPECT_EQ(status.prefix_attempts, 0U);
  EXPECT_EQ(guide_calls, 0U);
  EXPECT_EQ(verified->height, 2U);
  const auto display = ReadPvLocalRestoringDisplay(*node, 8, 4, LoopGuide(), kAlwaysTrue, status, 100000);
  EXPECT_FALSE(display);  // 除外なしの物理mateを新規則による短縮として採用しない。
  EXPECT_EQ(node.Pos().sfen(), before);
  EXPECT_TRUE(node->HasRepetitionSnapshot(snapshot));
}

TEST(PvLocalRestoringProofTest, DifferentOwnerAndSkippedHistoryCannotReuseCompletedRule) {
  TestNode node{kSfen, NodeType::kOrNode};
  const auto initial = make_move(SQ_42, SQ_62, B_ROOK);
  node->DoMove(initial);
  PvLocalRestoringStatus status;
  const auto proof = AcquirePvLocalRestoringRule(*node, 8, LoopGuide(), kAlwaysTrue, status, 100000);
  ASSERT_TRUE(proof);
  Node fresh{node.Pos(), node->GetNodeType(), node->GetPathKey(), node->GetDepth()};
  EXPECT_FALSE(VerifyPvLocalRestoringRule(fresh, proof, kAlwaysTrue, status, 100000));
  node->UndoMove();
  node->DoMove<kSkipRepetitionJudge>(initial);
  EXPECT_FALSE(VerifyPvLocalRestoringRule(*node, proof, kAlwaysTrue, status, 100000));
  node->UndoMove<kSkipRepetitionJudge>();
  node->DoMove(initial);
  EXPECT_TRUE(VerifyPvLocalRestoringRule(*node, proof, kAlwaysTrue, status, 100000));
}

TEST(PvLocalRestoringProofTest, OneEscapingDefenseInvalidatesReturnPrefix) {
  TestNode node{"3nk1l2/3p1Rp2/2B3B2/9/9/9/9/9/9 b G4p 1", NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  const auto parent_depth = node->GetDepth();
  node->DoMove(make_move_drop(PAWN, SQ_42, WHITE));
  PvLocalRestoringStatus status;
  const auto guide = LoopGuide();
  const std::function<bool()> consume = kAlwaysTrue;
  local_restoring_detail::Reader reader{*node, guide, consume, status, 100000};
  EXPECT_FALSE(reader.Prefix(parent_depth));
  EXPECT_EQ(status.prefix_completed, 0U);
  EXPECT_EQ(status.history_captures, 0U);
}

TEST(PvLocalRestoringProofTest, IncompleteMandatoryDefenseStopsBeforeReadingReturnPrefixes) {
  TestNode node{"3nk1l2/3p1Rp2/2B3B2/9/9/9/9/9/9 b G4p 1", NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  PvLocalRestoringStatus status;
  EXPECT_FALSE(AcquirePvLocalRestoringRule(*node, 1, LoopGuide(), kAlwaysTrue, status, 100000));
  EXPECT_EQ(status.prefix_attempts, 0U);
  EXPECT_EQ(status.history_captures, 0U);
}

TEST(PvLocalRestoringProofTest, LiveAcquisitionQueryAgreesWithFrozenTargetsAndRestoresHistory) {
  for (bool skip_first : {false, true}) {
    TestNode position{kSfen, NodeType::kOrNode};
    Node actual{position.Pos(), NodeType::kOrNode};
    auto* node = &actual;
    const auto first = make_move(SQ_42, SQ_62, B_ROOK);
    if (skip_first) {
      node->DoMove<kSkipRepetitionJudge>(first);
    } else {
      node->DoMove(first);
    }
    const auto parent = node->GetDepth();
    node->DoMove(make_move_drop(PAWN, SQ_42, WHITE));
    const auto sfen = node->Pos().sfen();
    const auto saved = node->RepetitionSnapshot();
    const auto frozen = CapturePvRestoringLoopHistory(*node);
    ASSERT_TRUE(frozen);
    PvLocalRestoringStatus status;
    const auto guide = LoopGuide();
    const std::function<bool()> consume = kAlwaysTrue;
    local_restoring_detail::Reader reader{*node, guide, consume, status, 100000};
    const auto prefix = reader.Prefix(parent);
    ASSERT_TRUE(prefix) << status.reason;
    std::function<void(const std::shared_ptr<const PvLocalRestoringNode>&)> check;
    check = [&](const auto& proof) {
      EXPECT_EQ(node->RegisteredStrictSuperiorBefore(parent), local_restoring_detail::Returned(*node, *frozen, parent));
      EXPECT_EQ(node->RegisteredStrictSuperiorBefore(0), local_restoring_detail::Returned(*node, *frozen, 0));
      for (const auto& edge : proof->children) {
        const auto moved = node->DoMoveScoped(edge.move);
        check(edge.child);
      }
    };
    check(prefix->root);
    EXPECT_EQ(node->Pos().sfen(), sfen);
    EXPECT_TRUE(node->HasRepetitionSnapshot(saved));
    EXPECT_EQ(status.history_captures, 1U);
  }
}

TEST(PvLocalRestoringProofTest, IndependentVerifierRejectsMissingEdgeAndMissingSelection) {
  TestNode node{kSfen, NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  PvLocalRestoringStatus status;
  const auto proof = AcquirePvLocalRestoringRule(*node, 8, LoopGuide(), kAlwaysTrue, status, 100000);
  ASSERT_TRUE(proof);
  auto broken = std::make_shared<PvLocalRestoringRule>(*proof);
  auto root = std::make_shared<PvLocalRestoringNode>(*proof->root);
  ASSERT_GT(root->children.size(), 0U);
  root->children.pop_back();
  broken->root = root;
  EXPECT_FALSE(VerifyPvLocalRestoringRule(*node, broken, kAlwaysTrue, status, 100000));
  root = std::make_shared<PvLocalRestoringNode>(*proof->root);
  root->selected = MOVE_NONE;
  broken->root = root;
  EXPECT_FALSE(VerifyPvLocalRestoringRule(*node, broken, kAlwaysTrue, status, 100000));
}

TEST(PvLocalRestoringProofTest, AllLegalResponsesExcludedDoesNotCreateZeroPlyMate) {
  TestNode node{"2Rnk4/3p1R3/2B2LB2/9/9/9/9/9/9 b G4p 1", NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  ASSERT_EQ(MoveList<LEGAL_ALL>{node.Pos()}.size(), 1U);
  PvLocalRestoringStatus status;
  const auto guide = LoopGuide();
  const std::function<bool()> consume = kAlwaysTrue;
  local_restoring_detail::Reader reader{*node, guide, consume, status, 100000};
  EXPECT_FALSE(reader.Rule(8));
  EXPECT_GT(status.prefix_completed, 0U);
  EXPECT_STREQ(status.reason, "all_excluded");
}

TEST(PvLocalRestoringProofTest, FrozenTargetsRejectEqualInferiorIncomparableAndNewAncestors) {
  TestNode node{kSfen, NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  const auto maximum = node->GetDepth();
  node->DoMove(make_move_drop(PAWN, SQ_42, WHITE));
  const auto frozen = CapturePvRestoringLoopHistory(*node);
  ASSERT_TRUE(frozen);
  node->DoMove(make_move(SQ_62, SQ_42, B_ROOK));
  node->DoMove(make_move_drop(PAWN, SQ_62, WHITE));
  ASSERT_TRUE(local_restoring_detail::Returned(*node, *frozen, maximum));
  node.Pos().give_hand(PAWN);
  node.Pos().give_hand(PAWN);
  EXPECT_FALSE(local_restoring_detail::Returned(*node, *frozen, maximum));
  node.Pos().give_hand(GOLD);
  EXPECT_FALSE(local_restoring_detail::Returned(*node, *frozen, maximum));
  node.Pos().steal_hand(PAWN);
  EXPECT_FALSE(local_restoring_detail::Returned(*node, *frozen, maximum));
  node.Pos().steal_hand(GOLD);
  node.Pos().steal_hand(PAWN);
  ASSERT_TRUE(local_restoring_detail::Returned(*node, *frozen, maximum));
  auto later = std::make_shared<PvRestoringLoopHistory>(*frozen);
  later->repetitions.clear();
  later->repetitions.push_back({0, node->BoardKey(), 0, static_cast<std::uint64_t>(maximum + 1)});
  EXPECT_FALSE(local_restoring_detail::Returned(*node, *later, maximum));
  EXPECT_TRUE(local_restoring_detail::Returned(*node, *later, maximum + 1));
}

TEST(PvLocalRestoringProofTest, MalformedMovesAndAbsoluteDepthAreRejectedBeforeMove) {
  TestNode node{kSfen, NodeType::kOrNode};
  EXPECT_FALSE(local_restoring_detail::LegalMove(*node, static_cast<Move>(0xffffffffU)));
  EXPECT_FALSE(local_restoring_detail::LegalMove(*node, make_move_drop(KING, SQ_52, BLACK)));
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  PvLocalRestoringStatus status;
  const auto proof = AcquirePvLocalRestoringRule(*node, 8, LoopGuide(), kAlwaysTrue, status, 100000);
  ASSERT_TRUE(proof);
  auto broken = std::make_shared<PvLocalRestoringRule>(*proof);
  auto root = std::make_shared<PvLocalRestoringNode>(*proof->root);
  root->children[0].move = static_cast<Move>(0xffffffffU);
  broken->root = root;
  EXPECT_FALSE(VerifyPvLocalRestoringRule(*node, broken, kAlwaysTrue, status, 100000));
  Node deep{node.Pos(), node->GetNodeType(), node->GetPathKey(), kMaxDepthFromRoot - 1};
  status = {};
  EXPECT_FALSE(AcquirePvLocalRestoringRule(deep, 8, LoopGuide(), kAlwaysTrue, status, 100000));
  EXPECT_EQ(deep.GetDepth(), kMaxDepthFromRoot - 1);
}

TEST(PvLocalRestoringProofTest, MemoryCapDoesNotReturnPartialEvidence) {
  TestNode node{kSfen, NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  auto memory = std::make_shared<PvMemoryBudget>(256);
  const auto before = node.Pos().sfen();
  {
    const PvMemoryBudgetScope scope{memory, 0};
    PvLocalRestoringStatus status;
    EXPECT_FALSE(AcquirePvLocalRestoringRule(*node, 8, LoopGuide(), kAlwaysTrue, status, 100000));
  }
  EXPECT_TRUE(memory->Hit());
  EXPECT_EQ(memory->Used(), 0U);
  EXPECT_EQ(node.Pos().sfen(), before);
}

TEST(PvLocalRestoringProofTest, StopAndReadCapPreserveStateAndNeverAdopt) {
  TestNode node{kSfen, NodeType::kOrNode};
  node->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  const auto sfen = node.Pos().sfen();
  const auto snapshot = node->RepetitionSnapshot();
  PvLocalRestoringStatus status;
  EXPECT_FALSE(ReadPvLocalRestoringDisplay(*node, 8, 4, LoopGuide(), kAlwaysTrue, status, 1));
  status = {};
  EXPECT_FALSE(ReadPvLocalRestoringDisplay(*node, 8, 4, LoopGuide(), kAlwaysFalse, status, 100000));
  EXPECT_EQ(node.Pos().sfen(), sfen);
  EXPECT_TRUE(node->HasRepetitionSnapshot(snapshot));
}
}  // namespace
}  // namespace komori::search
