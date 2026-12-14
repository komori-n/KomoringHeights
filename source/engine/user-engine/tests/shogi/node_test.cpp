#include <array>
#include <type_traits>

#include <gtest/gtest.h>

#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori {
static_assert(!std::is_copy_constructible_v<Node>);
static_assert(!std::is_copy_assignable_v<Node>);
static_assert(!std::is_move_constructible_v<Node>);
static_assert(!std::is_move_assignable_v<Node>);

TEST(NodeTest, PositionValues) {
  ::TestNode n{"ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1", NodeType::kOrNode};
  Position& p = n->Pos();

  EXPECT_EQ(&n->Pos(), &p);
  EXPECT_EQ(n->Us(), WHITE);
  EXPECT_EQ(n->OrColor(), WHITE);
  EXPECT_EQ(n->AndColor(), BLACK);
  EXPECT_EQ(n->GetNodeType(), NodeType::kOrNode);
  EXPECT_EQ(n->OrHand(), p.hand_of(WHITE));
  EXPECT_EQ(n->AndHand(), p.hand_of(BLACK));
  EXPECT_EQ(n->RootNodeType(), NodeType::kOrNode);
  EXPECT_EQ(n->AndKingSquare(), SQ_48);
  EXPECT_EQ(n->GetDepth(), 4);
  EXPECT_EQ(n->GetKey(), p.key());
  EXPECT_EQ(n->BoardKey(), p.state()->board_key());
  EXPECT_EQ(n->GetPathKey(), 33);

  const Move m = make_move_drop(BISHOP, SQ_57, WHITE);
  EXPECT_EQ(n->BoardKeyAfter(m), p.board_key_after(m));
  EXPECT_EQ(n->PathKeyAfter(m), komori::PathKeyAfter(33, m, 4));
  EXPECT_EQ(n->OrHandAfter(m), komori::AfterHand(p, m, p.hand_of(WHITE)));
}

TEST(NodeTest, ChildBoardKeyMatchesActualMoveAndRestoresParent) {
  struct Case {
    const char* sfen;
    Color us;
  };
  const std::array cases{Case{"2k6/9/2p6/2R6/9/9/9/9/4K4 b R 1", BLACK},
                         Case{"4k4/9/9/9/9/2r6/2P6/9/2K6 w r 1", WHITE}};
  for (const auto& test : cases) {
    ::TestNode node{test.sfen, NodeType::kOrNode};
    ASSERT_EQ(node->Us(), test.us);
    bool saw_drop = false;
    bool saw_capture = false;
    bool saw_promotion = false;
    for (const auto& ext_move : node.MovePicker()) {
      const Move move = ext_move.move;
      saw_drop |= is_drop(move);
      saw_capture |= !is_drop(move) && node->Pos().piece_on(to_sq(move)) != NO_PIECE;
      saw_promotion |= is_promote(move);
      const auto parent_board_key = node->BoardKey();
      const auto parent_path_key = node->GetPathKey();
      const auto parent_hand = node->OrHand();
      const auto parent_depth = node->GetDepth();
      const auto parent_history = node->RepetitionSnapshot();
      const auto child_board_key = node->BoardKeyAfter(move);
      const auto child_hand = node->OrHandAfter(move);
      const auto child_path_key = node->PathKeyAfter(move);
      {
        const auto scope = node->DoMoveScoped(move);
        EXPECT_EQ(node->BoardKey(), child_board_key);
        EXPECT_EQ(node->OrHand(), child_hand);
        EXPECT_EQ(node->GetPathKey(), child_path_key);
      }
      EXPECT_EQ(node->BoardKey(), parent_board_key);
      EXPECT_EQ(node->GetPathKey(), parent_path_key);
      EXPECT_EQ(node->OrHand(), parent_hand);
      EXPECT_EQ(node->GetDepth(), parent_depth);
      EXPECT_TRUE(node->HasRepetitionSnapshot(parent_history));
      {
        const auto scope = node->DoMoveScoped<kSkipRepetitionJudge>(move);
        EXPECT_EQ(node->BoardKey(), child_board_key);
        EXPECT_EQ(node->OrHand(), child_hand);
      }
      EXPECT_EQ(node->BoardKey(), parent_board_key);
      EXPECT_EQ(node->GetPathKey(), parent_path_key);
      EXPECT_EQ(node->OrHand(), parent_hand);
      EXPECT_EQ(node->GetDepth(), parent_depth);
      EXPECT_TRUE(node->HasRepetitionSnapshot(parent_history));
    }
    EXPECT_TRUE(saw_drop);
    EXPECT_TRUE(saw_capture);
    EXPECT_TRUE(saw_promotion);
  }
}

TEST(NodeTest, IsRootOrNode) {
  ::TestNode n{"9/4k4/4S4/4+P4/9/9/9/9/9 w G2r2b3g3s4n4l17p 1", NodeType::kAndNode};

  EXPECT_EQ(n->RootNodeType(), NodeType::kAndNode);

  const Move m = make_move(SQ_52, SQ_61, W_KING);
  n->DoMove(m);
  EXPECT_EQ(n->RootNodeType(), NodeType::kAndNode);
}

TEST(NodeTest, MovesFromStart) {
  ::TestNode n{"ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1", NodeType::kOrNode};

  const auto m1 = make_move(SQ_68, SQ_57, W_SILVER);
  const auto m2 = make_move(SQ_48, SQ_59, B_KING);
  const auto m3 = make_move(SQ_57, SQ_68, W_SILVER);
  n->DoMove(m1);
  n->DoMove(m2);
  n->DoMove(m3);

  const auto& moves_from_start = n->MovesFromStart();
  const auto vec = std::vector<Move>(moves_from_start.begin(), moves_from_start.end());
  EXPECT_EQ(vec, (std::vector<Move>{m1, m2, m3}));
}

TEST(NodeTest, ReplayBasePathIncludesSkippedRepetitionModes) {
  ::TestNode n{"ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1", NodeType::kOrNode};
  const auto base = n->GetPathKey();
  EXPECT_EQ(n->ReplayBasePath(), base);
  n->DoMove<kSkipRepetitionJudge>(make_move(SQ_68, SQ_57, W_SILVER));
  n->DoMove(make_move(SQ_48, SQ_59, B_KING));
  n->DoMove<kSkipRepetitionJudge>(make_move(SQ_57, SQ_68, W_SILVER));
  EXPECT_EQ(n->ReplayBasePath(), base);
  n->UndoMove<kSkipRepetitionJudge>();
  EXPECT_EQ(n->ReplayBasePath(), base);
}

TEST(NodeTest, Repetitions) {
  ::TestNode n{"ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1", NodeType::kOrNode};

  const auto m = make_move(SQ_59, SQ_48, B_KING);

  EXPECT_FALSE(n->RepetitionStart());
  EXPECT_FALSE(n->RepetitionStartAfter(m));

  n->DoMove(make_move(SQ_68, SQ_57, W_SILVER));
  n->DoMove(make_move(SQ_48, SQ_59, B_KING));
  n->DoMove(make_move(SQ_57, SQ_68, W_SILVER));

  EXPECT_EQ(n->RepetitionStartAfter(m), std::optional<Depth>{4});

  n->DoMove(m);

  EXPECT_EQ(n->RepetitionStart(), std::optional<Depth>{4});
}

TEST(NodeTest, RepetitionScopeReturnsAncestorsAboveScope) {
  ::TestNode n{"ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1", NodeType::kOrNode};

  const auto m = make_move(SQ_59, SQ_48, B_KING);
  const Key root_key = n->BoardKey();
  const Hand root_hand = n->OrHand();
  const std::size_t outer = n->BeginRepetitionScope();
  n->DoMove(make_move(SQ_68, SQ_57, W_SILVER));
  n->DoMove(make_move(SQ_48, SQ_59, B_KING));

  const std::size_t no_repetition = n->BeginRepetitionScope();
  EXPECT_FALSE(n->RepetitionStartAfter(make_move(SQ_57, SQ_46, W_SILVER)));
  EXPECT_TRUE(n->EndRepetitionScope(no_repetition).empty());

  n->DoMove(make_move(SQ_57, SQ_68, W_SILVER));
  const std::size_t inner = n->BeginRepetitionScope();
  EXPECT_EQ(n->RepetitionStartAfter(m), std::optional<Depth>{4});
  const auto ancestors = n->EndRepetitionScope(inner);
  ASSERT_EQ(ancestors.size(), 1U);
  EXPECT_EQ(ancestors[0].board_key, root_key);
  EXPECT_EQ(ancestors[0].hand, root_hand);
  EXPECT_TRUE(n->HasRepetitionAncestors(ancestors));
  EXPECT_FALSE(n->HasRepetitionAncestors({{root_key ^ 1, root_hand}}));

  n->UndoMove();
  n->UndoMove();
  n->UndoMove();
  // 区間を始めた局面自身との千日手は、その区間の祖先に数えない。
  EXPECT_TRUE(n->EndRepetitionScope(outer).empty());
}

TEST(NodeTest, InferiorLoop) {
  ::TestNode n{"ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1", NodeType::kOrNode};

  const auto m = make_move(SQ_39, SQ_48, B_KING);

  EXPECT_FALSE(n->RepetitionStartOrInferior());
  EXPECT_FALSE(n->RepetitionStartOrInferiorAfter(m));
  EXPECT_FALSE(n->RepetitionStartOrInferior(n->BoardKeyAfter(m), n->OrHandAfter(m)));

  n->DoMove(make_move_drop(BISHOP, SQ_39, WHITE));
  n->DoMove(make_move(SQ_48, SQ_39, B_KING));
  n->DoMove(make_move_drop(GOLD, SQ_48, WHITE));

  EXPECT_EQ(n->RepetitionStartOrInferiorAfter(m), std::optional<Depth>{4});
  EXPECT_EQ(n->RepetitionStartOrInferior(n->BoardKeyAfter(m), n->OrHandAfter(m)), std::optional<Depth>{4});

  n->DoMove(m);

  EXPECT_EQ(n->RepetitionStartOrInferior(), std::optional<Depth>{4});
}

TEST(NodeTest, SuperiorLoop) {
  ::TestNode n{"4k4/3p1R3/2B3B2/9/9/9/9/9/9 b r4g4s4n4l17p 1", NodeType::kOrNode};

  const auto m = make_move_drop(PAWN, SQ_62, WHITE);

  EXPECT_FALSE(n->RepetitionStartOrSuperior());

  n->DoMove(make_move(SQ_42, SQ_62, B_ROOK));
  n->DoMove(make_move_drop(PAWN, SQ_42, WHITE));
  n->DoMove(make_move(SQ_62, SQ_42, B_ROOK));

  n->DoMove(m);

  EXPECT_EQ(n->RepetitionStartOrSuperior(), std::optional<Depth>{4});
}

TEST(NodeTest, RollForward) {
  ::TestNode n{"ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1", NodeType::kOrNode};

  const auto board_key = n->BoardKey();

  const std::vector<Move> seq{make_move_drop(BISHOP, SQ_39, WHITE), make_move(SQ_48, SQ_39, B_KING),
                              make_move_drop(GOLD, SQ_48, WHITE), make_move(SQ_39, SQ_48, B_KING)};

  RollForward(*n, Span<const Move>{seq});

  EXPECT_EQ(n->BoardKey(), board_key);

  RollBack(*n, Span<const Move>{seq});

  EXPECT_EQ(n->BoardKey(), board_key);

  {
    auto scope = RollForwardScoped(*n, Span<const Move>{seq});
    EXPECT_EQ(n->BoardKey(), board_key);
  }

  EXPECT_EQ(n->BoardKey(), board_key);
}

}  // namespace komori
