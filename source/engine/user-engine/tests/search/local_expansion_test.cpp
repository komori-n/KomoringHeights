#include "komori/search/expansion/local_expansion.hpp"

#include <array>

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori::search {
namespace {
class LocalExpansionTest : public testing::Test {
 protected:
  LocalExpansionTest() : node_{"4k4/9/4G4/9/9/9/9/9/9 b P2r2b3g4s4n4l17p 1", NodeType::kOrNode} { tt_.Resize(16); }

  ::TestNode node_;
  tt::TranspositionTable tt_;
};
}  // namespace

TEST(LocalExpansionInitializationTest, OverlayCallbackHonorsGenericAndProvenOnlyContracts) {
  TestNode node{"4k4/9/2p6/2R6/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  tt::TranspositionTable tt;
  tt.Resize(16);
  std::array<ExtMove, 3> moves{{
      {make_move(SQ_74, SQ_73, B_ROOK), 0},
      {make_move(SQ_74, SQ_75, B_ROOK), 0},
      {make_move(SQ_74, SQ_76, B_ROOK), 0},
  }};
  tt.StoreAfter(*node, moves[0].move, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{1}, 0));
  tt.StoreAfter(*node, moves[1].move, tt::SearchResult::MakeDisproven(HAND_ZERO));

  struct Counts {
    int proven{};
    int disproven{};
    int unknown{};
  };
  const auto observe =
      +[](const void* context, const Node&, Move, MateLen, const tt::RetrieveResult& retrieved) -> tt::SearchResult {
    auto& counts = *const_cast<Counts*>(static_cast<const Counts*>(context));
    if (retrieved.result.Pn() == 0) {
      ++counts.proven;
    } else if (retrieved.result.Dn() == 0) {
      ++counts.disproven;
    } else {
      ++counts.unknown;
    }
    return retrieved.result;
  };
  Counts generic{};
  LocalExpansion first{ExactLenTag{},          Span<ExtMove>{moves}, tt,       *node,
                       VisitState::kRevisited, MateLen::MaxLen(),    &generic, observe};
  EXPECT_EQ(generic.proven, 1);
  EXPECT_EQ(generic.disproven, 1);
  EXPECT_EQ(generic.unknown, 1);

  Counts proven_only{};
  LocalExpansion second{ExactLenTag{},     Span<ExtMove>{moves}, tt,      *node, VisitState::kRevisited,
                        MateLen::MaxLen(), &proven_only,         observe, true};
  EXPECT_EQ(proven_only.proven, 1);
  EXPECT_EQ(proven_only.disproven, 0);
  EXPECT_EQ(proven_only.unknown, 0);
  for (const auto& move : moves) {
    ASSERT_TRUE(first.GetResult(move.move));
    ASSERT_TRUE(second.GetResult(move.move));
    EXPECT_EQ(first.GetResult(move.move)->Pn(), second.GetResult(move.move)->Pn());
    EXPECT_EQ(first.GetResult(move.move)->Dn(), second.GetResult(move.move)->Dn());
  }

  const auto transform =
      +[](const void*, const Node&, Move, MateLen, const tt::RetrieveResult& retrieved) -> tt::SearchResult {
    return retrieved.result.IsFinal() ? retrieved.result : tt::SearchResult::MakeUnknown(777, 888);
  };
  LocalExpansion transformed{ExactLenTag{},          Span<ExtMove>{moves}, tt,      *node,
                             VisitState::kRevisited, MateLen::MaxLen(),    nullptr, transform};
  ASSERT_TRUE(transformed.GetResult(moves[2].move));
  EXPECT_EQ(transformed.GetResult(moves[2].move)->Pn(), 777);
  EXPECT_EQ(transformed.GetResult(moves[2].move)->Dn(), 888);

  LocalExpansion no_callback{
      ExactLenTag{}, Span<ExtMove>{moves}, tt, *node, VisitState::kRevisited, MateLen::MaxLen(), nullptr, nullptr,
      true};
  ASSERT_TRUE(no_callback.GetResult(moves[2].move));
  EXPECT_EQ(no_callback.GetResult(moves[2].move)->Pn(), first.GetResult(moves[2].move)->Pn());
}

TEST(LocalExpansionInitializationTest, OverlayCallbackDoesNotOverrideRepetition) {
  TestNode node{"4k4/9/9/9/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  node->DoMove(make_move(SQ_59, SQ_49, B_KING));
  node->DoMove(make_move(SQ_51, SQ_41, W_KING));
  node->DoMove(make_move(SQ_49, SQ_59, B_KING));
  const Move repeat = make_move(SQ_41, SQ_51, W_KING);
  ASSERT_TRUE(node->RepetitionStartOrInferiorAfter(repeat));
  tt::TranspositionTable tt;
  tt.Resize(16);
  std::array<ExtMove, 1> moves{{{repeat, 0}}};
  int calls = 0;
  const auto overlay =
      +[](const void* context, const Node&, Move, MateLen, const tt::RetrieveResult& retrieved) -> tt::SearchResult {
    ++*const_cast<int*>(static_cast<const int*>(context));
    return retrieved.result;
  };
  LocalExpansion expansion{ExactLenTag{},          Span<ExtMove>{moves}, tt,     *node,
                           VisitState::kRevisited, MateLen::MaxLen(),    &calls, overlay};
  EXPECT_EQ(calls, 0);
  ASSERT_TRUE(expansion.GetResult(repeat));
  EXPECT_TRUE(expansion.GetResult(repeat)->IsFinal());
}

TEST(LocalExpansionInitializationTest, RelaxedBreakSkipsMoveEvaluationAfterFinalChild) {
  TestNode node{"4k4/9/9/9/9/9/9/9/4K4 w pgs 1", NodeType::kAndNode};
  tt::TranspositionTable tt;
  tt.Resize(16);
  constexpr int kUnevaluated = 123456789;
  std::array<ExtMove, 3> moves{{
      {make_move_drop(PAWN, SQ_53, WHITE), kUnevaluated},
      {make_move_drop(GOLD, SQ_53, WHITE), kUnevaluated},
      {make_move_drop(SILVER, SQ_53, WHITE), kUnevaluated},
  }};
  tt.StoreAfter(*node, moves[0].move, tt::SearchResult::MakeDisproven(HAND_ZERO));

  LocalExpansion expansion{RelaxedTag{}, Span<ExtMove>{moves}, tt, *node, VisitState::kRevisited, MateLen::MaxLen()};

  EXPECT_EQ(moves[0].value, EvaluateRoughly(node->Us(), node->AndKingSquare(), moves[0].move));
  EXPECT_EQ(moves[1].value, kUnevaluated);
  EXPECT_EQ(moves[2].value, kUnevaluated);
  EXPECT_EQ(expansion.GetView().Size(), 1);
  EXPECT_FALSE(expansion.RevealAll());
  EXPECT_EQ(expansion.GetView().Size(), 1);
  expansion.Update(nullptr, *node, 0, tt::SearchResult::MakeUnknown(1, 1, MateLen{1}));
  expansion.Update(nullptr, *node, 0, tt::SearchResult::MakeDisproven(HAND_ZERO));
  EXPECT_EQ(expansion.GetView().Size(), 1);
  expansion.Exclude(moves[0].move);
  EXPECT_TRUE(expansion.Empty());
  EXPECT_FALSE(expansion.RevealAll());
  EXPECT_TRUE(expansion.Empty());
}

TEST(LocalExpansionInitializationTest, UpdateStoresUsingActualChildBoardKey) {
  TestNode node{"4k4/9/9/9/9/9/9/9/4K4 w p 1", NodeType::kAndNode};
  tt::TranspositionTable tt;
  tt.Resize(16);
  const Move move = make_move_drop(PAWN, SQ_53, WHITE);
  std::array<ExtMove, 1> moves{{{move, 0}}};
  LocalExpansion expansion{ExactLenTag{}, Span<ExtMove>{moves}, tt, *node, VisitState::kRevisited, MateLen::MaxLen()};
  const auto parent_key = node->BoardKey();
  const auto expected_key = node->BoardKeyAfter(move);
  Key child_key;
  {
    const auto scope = node->DoMoveScoped(move);
    child_key = node->BoardKey();
  }
  ASSERT_EQ(node->BoardKey(), parent_key);
  ASSERT_EQ(child_key, expected_key);
  expansion.Update(&tt, *node, 0, tt::SearchResult::MakeDisproven(HAND_ZERO), child_key);
  bool found = false;
  tt.ForEachEntryAfter(*node, move, [&](const tt::Context& context, const tt::EntrySnapshot& entry, std::size_t) {
    if (entry.IsFor(child_key, node->OrHandAfter(move))) {
      found = true;
      EXPECT_EQ(context.board_key, expected_key);
      EXPECT_EQ(context.path_key, node->PathKeyAfter(move));
      EXPECT_EQ(context.hand, node->OrHandAfter(move));
      EXPECT_EQ(context.depth, node->GetDepth() + 1);
      EXPECT_TRUE(entry.IsDisproven());
    }
  });
  EXPECT_TRUE(found);
}

TEST(LocalExpansionInitializationTest, RevealAfterRelaxedBreakUsesOnlyInitializedMoves) {
  TestNode node{"4k4/9/9/9/9/9/9/9/4K4 w pgsr 1", NodeType::kAndNode};
  tt::TranspositionTable tt;
  tt.Resize(16);
  std::array<ExtMove, 4> moves{{
      {make_move_drop(PAWN, SQ_53, WHITE), 0},
      {make_move_drop(GOLD, SQ_53, WHITE), 0},
      {make_move_drop(SILVER, SQ_53, WHITE), 0},
      {make_move_drop(ROOK, SQ_53, WHITE), 0},
  }};
  tt.StoreAfter(*node, moves[2].move, tt::SearchResult::MakeDisproven(HAND_ZERO));
  LocalExpansion expansion{RelaxedTag{}, Span<ExtMove>{moves}, tt, *node, VisitState::kRevisited, MateLen::MaxLen()};

  EXPECT_FALSE(expansion.RevealAll());
  const auto view = expansion.GetView();
  EXPECT_EQ(view.Size(), 3);
  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_TRUE(view.GetOrderIndex(moves[i].move).has_value());
  }
  EXPECT_FALSE(view.GetOrderIndex(moves[3].move).has_value());
}

TEST(LocalExpansionInitializationTest, StrictProvenChildrenUseInitializedCaptureTypes) {
  TestNode node{"4k4/9/2p6/2R6/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  tt::TranspositionTable tt;
  tt.Resize(16);
  std::array<ExtMove, 2> moves{{
      {make_move(SQ_74, SQ_73, B_ROOK), 0},
      {make_move(SQ_74, SQ_75, B_ROOK), 0},
  }};
  for (const auto& move : moves) {
    tt.StoreAfter(*node, move.move, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{1}, 0));
  }
  LocalExpansion expansion{ExactLenTag{}, Span<ExtMove>{moves}, tt, *node, VisitState::kRevisited, MateLen::MaxLen()};

  ASSERT_TRUE(expansion.RevealAll());
  const auto view = expansion.GetView();
  ASSERT_EQ(view.Size(), 2);
  ASSERT_EQ(view.GetResult(0).Pn(), 0);
  ASSERT_EQ(view.GetResult(1).Pn(), 0);
  const MoveResultComparer comparer{node->OrHand(), node->GetNodeType()};
  EXPECT_FALSE(comparer(MakeMoveResult(*node, view.GetResult(1), view.GetExtMove(1)),
                        MakeMoveResult(*node, view.GetResult(0), view.GetExtMove(0))));
}

TEST(LocalExpansionInitializationTest, CachedChildStateReadsCapturePromotionAndDropResults) {
  TestNode node{"4k4/9/2p6/2R6/9/9/9/9/4K4 b P 1", NodeType::kOrNode};
  tt::TranspositionTable tt;
  tt.Resize(16);
  std::array<ExtMove, 3> moves{{
      {make_move(SQ_74, SQ_73, B_ROOK), 0},
      {make_move_promote(SQ_74, SQ_73, B_ROOK), 0},
      {make_move_drop(PAWN, SQ_52, BLACK), 0},
  }};
  for (std::size_t i = 0; i < moves.size(); ++i) {
    EXPECT_EQ(node->RepetitionStartOrInferior(node->BoardKeyAfter(moves[i].move), node->OrHandAfter(moves[i].move)),
              node->RepetitionStartOrInferiorAfter(moves[i].move));
    tt.StoreAfter(*node, moves[i].move, tt::SearchResult::MakeProven(HAND_ZERO, MateLen{1}, 0));
  }
  LocalExpansion expansion{ExactLenTag{}, Span<ExtMove>{moves}, tt, *node, VisitState::kRevisited, MateLen{9}};
  ASSERT_TRUE(expansion.RevealAll());
  for (std::size_t i = 0; i < moves.size(); ++i) {
    const auto result = expansion.GetResult(moves[i].move);
    ASSERT_TRUE(result);
    const auto direct = tt.RetrieveAfter<LookupMode::kExactLen>(*node, moves[i].move, MateLen{9},
                                                                MakeInitialEvaluationFunc(*node, moves[i].move));
    EXPECT_EQ(result->Pn(), 0U);
    EXPECT_EQ(result->Pn(), direct.result.Pn());
    EXPECT_EQ(result->GetProvenData().proof_hand, direct.result.GetProvenData().proof_hand);
    EXPECT_EQ(result->GetProvenData().len, direct.result.GetProvenData().len);
  }
}

TEST_F(LocalExpansionTest, ExcludeRemovesExistingMove) {
  const Span<ExtMove> moves = ToSpan(node_.MovePicker());
  LocalExpansion expansion{ExactLenTag{}, moves, tt_, *node_, VisitState::kRevisited, MateLen::MaxLen()};
  EXPECT_TRUE(expansion.RevealAll());
  ASSERT_FALSE(expansion.Empty());
  const Move move = expansion.GetView().GetMove(0);
  const std::uint32_t size = expansion.GetView().Size();

  expansion.Exclude(move);
  expansion.RevealAll();

  EXPECT_EQ(expansion.GetView().Size(), size - 1);
  EXPECT_FALSE(expansion.GetView().GetOrderIndex(move).has_value());
}

TEST_F(LocalExpansionTest, ExcludeInactiveMoveBeforeItsPredecessorIsFinal) {
  TestNode node{"4k4/9/9/9/9/9/9/9/4K4 w pgs 1", NodeType::kAndNode};
  tt::TranspositionTable tt;
  tt.Resize(16);
  std::array<ExtMove, 3> moves{{
      {make_move_drop(PAWN, SQ_53, WHITE), 0},
      {make_move_drop(GOLD, SQ_53, WHITE), 0},
      {make_move_drop(SILVER, SQ_53, WHITE), 0},
  }};
  const Span<ExtMove> move_span{moves.data(), moves.size()};
  LocalExpansion expansion{ExactLenTag{}, move_span, tt, *node, VisitState::kRevisited, MateLen::MaxLen()};

  const auto first_index = expansion.GetView().GetOrderIndex(moves[0].move);
  ASSERT_TRUE(first_index.has_value());
  EXPECT_FALSE(expansion.GetView().GetOrderIndex(moves[1].move).has_value());

  expansion.Exclude(moves[1].move);
  EXPECT_FALSE(expansion.GetView().GetOrderIndex(moves[1].move).has_value());

  expansion.Update(nullptr, *node, *first_index, tt::SearchResult::MakeDisproven(HAND_ZERO));

  EXPECT_FALSE(expansion.GetView().GetOrderIndex(moves[1].move).has_value());
  EXPECT_TRUE(expansion.GetView().GetOrderIndex(moves[2].move).has_value());
}

TEST_F(LocalExpansionTest, ExcludeDoesNothingForAlreadyExcludedMove) {
  const Span<ExtMove> moves = ToSpan(node_.MovePicker());
  LocalExpansion expansion{ExactLenTag{}, moves, tt_, *node_, VisitState::kRevisited, MateLen::MaxLen()};
  expansion.RevealAll();
  ASSERT_FALSE(expansion.Empty());
  const Move move = expansion.GetView().GetMove(0);
  expansion.Exclude(move);
  const std::uint32_t size = expansion.GetView().Size();

  expansion.Exclude(move);

  EXPECT_EQ(expansion.GetView().Size(), size);
}

TEST_F(LocalExpansionTest, ExcludeDoesNothingForUnknownMove) {
  const Span<ExtMove> moves = ToSpan(node_.MovePicker());
  LocalExpansion expansion{ExactLenTag{}, moves, tt_, *node_, VisitState::kRevisited, MateLen::MaxLen()};
  expansion.RevealAll();
  ASSERT_FALSE(expansion.Empty());
  const Move first_move = expansion.GetView().GetMove(0);
  const std::uint32_t size = expansion.GetView().Size();

  expansion.Exclude(MOVE_NONE);

  EXPECT_EQ(expansion.GetView().Size(), size);
  EXPECT_EQ(expansion.GetView().GetMove(0), first_move);
}

TEST_F(LocalExpansionTest, MergeFinalSkipsUnknownMove) {
  const Span<ExtMove> all_moves = ToSpan(node_.MovePicker());
  ASSERT_GE(all_moves.size(), 2U);
  const Span<ExtMove> lhs_moves{all_moves.data(), 1};
  const Span<ExtMove> rhs_moves{all_moves.data(), 2};
  LocalExpansion lhs{ExactLenTag{}, lhs_moves, tt_, *node_, VisitState::kRevisited, MateLen::MaxLen()};
  LocalExpansion rhs{ExactLenTag{}, rhs_moves, tt_, *node_, VisitState::kRevisited, MateLen::MaxLen()};
  lhs.RevealAll();
  rhs.RevealAll();
  const Move rhs_only_move = all_moves[1].move;
  const auto rhs_index = rhs.GetView().GetOrderIndex(rhs_only_move);
  ASSERT_TRUE(rhs_index.has_value());
  rhs.Update(nullptr, *node_, *rhs_index, tt::SearchResult::MakeDisproven(HAND_ZERO));
  ASSERT_FALSE(lhs.GetView().GetResult(0).IsFinal());

  lhs.MergeFinal(rhs, *node_);

  EXPECT_FALSE(lhs.GetView().GetResult(0).IsFinal());
}

class LocalExpansionLazyOpenTest : public testing::Test {
 protected:
  LocalExpansionLazyOpenTest() { tt_.Resize(16); }

  LocalExpansion Expand() {
    return {ExactLenTag{},    Span<ExtMove>{moves_.data(), moves_.size()}, tt_, *node_, VisitState::kRevisited,
            MateLen::MaxLen()};
  }
  void UpdatePromotion(LocalExpansion& expansion, PnDn pn) {
    const auto i = expansion.GetView().GetOrderIndex(promoted_);
    ASSERT_TRUE(i.has_value());
    expansion.Update(&tt_, *node_, *i, tt::SearchResult::MakeUnknown(pn, kPnDnUnit));
  }

  const Move promoted_ = make_move_promote(SQ_73, SQ_72, B_PAWN);
  const Move unpromoted_ = make_move(SQ_73, SQ_72, B_PAWN);
  ::TestNode node_{"4k4/9/2P6/9/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  tt::TranspositionTable tt_;
  std::array<ExtMove, 2> moves_{{{promoted_, 0}, {unpromoted_, 0}}};
};

TEST_F(LocalExpansionLazyOpenTest, OpensNonPromotionWithCostAtThreshold) {
  const EdgeCostScope main_search;
  const PnDn threshold = detail::kNonPromotionOpenPn;
  {
    LocalExpansion expansion = Expand();
    UpdatePromotion(expansion, threshold - 1);
    EXPECT_FALSE(expansion.GetView().GetOrderIndex(unpromoted_).has_value());

    UpdatePromotion(expansion, threshold);
    const auto i = expansion.GetView().GetOrderIndex(unpromoted_);
    ASSERT_TRUE(i.has_value());
    EXPECT_GE(expansion.EdgeCostAt(*i), threshold);
    EXPECT_GT(expansion.GetView().GetResult(*i).Pn(), threshold);

    // 読んだ後の値にもコストを足し、TT には足さない値を書く。
    expansion.Update(&tt_, *node_, *i, tt::SearchResult::MakeUnknown(3 * kPnDnUnit, kPnDnUnit));
    const auto searched = expansion.GetResult(unpromoted_);
    ASSERT_TRUE(searched.has_value());
    EXPECT_GE(searched->Pn(), 3 * kPnDnUnit + threshold);
  }
  EXPECT_EQ(tt_.RetrieveAfter<LookupMode::kExactLen>(*node_, unpromoted_).result.Pn(), 3 * kPnDnUnit);

  // 展開し直しても、TT にある成の pn から同じ手を同じコストで公開する。
  LocalExpansion reexpanded = Expand();
  const auto i = reexpanded.GetView().GetOrderIndex(unpromoted_);
  ASSERT_TRUE(i.has_value());
  EXPECT_GE(reexpanded.EdgeCostAt(*i), threshold);
  EXPECT_GE(reexpanded.GetView().GetResult(*i).Pn(), 3 * kPnDnUnit + threshold);
}

TEST_F(LocalExpansionLazyOpenTest, SettledPromotionOpensNonPromotionWithoutCost) {
  const EdgeCostScope main_search;
  LocalExpansion expansion = Expand();
  expansion.Update(nullptr, *node_, 0, tt::SearchResult::MakeDisproven(HAND_ZERO));
  const auto i = expansion.GetView().GetOrderIndex(unpromoted_);
  ASSERT_TRUE(i.has_value());
  EXPECT_LT(expansion.EdgeCostAt(*i), detail::kNonPromotionOpenPn);
}

TEST_F(LocalExpansionLazyOpenTest, KeepsNonPromotionClosedOutsideMainSearch) {
  LocalExpansion expansion = Expand();
  UpdatePromotion(expansion, 100 * kPnDnUnit);
  EXPECT_FALSE(expansion.GetView().GetOrderIndex(unpromoted_).has_value());
}

TEST_F(LocalExpansionLazyOpenTest, KeepsEvasionsClosedUntilPredecessorIsFinal) {
  const EdgeCostScope main_search;
  TestNode node{"4k4/9/9/9/9/9/9/9/4K4 w pg 1", NodeType::kAndNode};
  std::array<ExtMove, 2> moves{{
      {make_move_drop(PAWN, SQ_53, WHITE), 0},
      {make_move_drop(GOLD, SQ_53, WHITE), 0},
  }};
  const Span<ExtMove> move_span{moves.data(), moves.size()};
  LocalExpansion expansion{ExactLenTag{}, move_span, tt_, *node, VisitState::kRevisited, MateLen::MaxLen()};
  expansion.Update(nullptr, *node, 0, tt::SearchResult::MakeUnknown(kPnDnUnit, 1000 * kPnDnUnit));
  EXPECT_FALSE(expansion.GetView().GetOrderIndex(moves[1].move).has_value());
}

TEST(LocalExpansionMergeFinalTest, DoesNotMergeFinalMoveInactiveOnlyOnLhs) {
  TestNode node{"4k4/9/2P6/9/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  tt::TranspositionTable tt;
  tt.Resize(16);
  const Move unpromoted = make_move(SQ_73, SQ_72, B_PAWN);
  const Move promoted = make_move_promote(SQ_73, SQ_72, B_PAWN);
  std::array<ExtMove, 2> lhs_moves{{{unpromoted, 0}, {promoted, 0}}};
  std::array<ExtMove, 2> rhs_moves{{{promoted, 0}, {unpromoted, 0}}};
  const Span<ExtMove> lhs_span{lhs_moves.data(), lhs_moves.size()};
  const Span<ExtMove> rhs_span{rhs_moves.data(), rhs_moves.size()};
  LocalExpansion lhs{ExactLenTag{}, lhs_span, tt, *node, VisitState::kRevisited, MateLen::MaxLen()};
  LocalExpansion rhs{ExactLenTag{}, rhs_span, tt, *node, VisitState::kRevisited, MateLen::MaxLen()};
  ASSERT_FALSE(lhs.GetView().GetOrderIndex(promoted).has_value());
  const auto rhs_index = rhs.GetView().GetOrderIndex(promoted);
  ASSERT_TRUE(rhs_index.has_value());
  rhs.Update(nullptr, *node, *rhs_index, tt::SearchResult::MakeDisproven(HAND_ZERO));

  lhs.MergeFinal(rhs, *node);

  EXPECT_FALSE(lhs.GetView().GetOrderIndex(promoted).has_value());
}

TEST(LocalExpansionMergeFinalTest, MergesOnlyActiveLhsMoveFromSameLazyList) {
  TestNode node{"4k4/9/9/9/9/9/9/4R4/4K4 w pgs 1", NodeType::kAndNode};
  tt::TranspositionTable tt;
  tt.Resize(16);
  const Move first = make_move_drop(PAWN, SQ_53, WHITE);
  const Move second = make_move_drop(GOLD, SQ_54, WHITE);
  const Move third = make_move_drop(SILVER, SQ_55, WHITE);
  std::array<ExtMove, 3> lhs_moves{{{first, 0}, {second, 0}, {third, 0}}};
  std::array<ExtMove, 3> rhs_moves{{{third, 0}, {second, 0}, {first, 0}}};
  const Span<ExtMove> lhs_span{lhs_moves.data(), lhs_moves.size()};
  const Span<ExtMove> rhs_span{rhs_moves.data(), rhs_moves.size()};
  LocalExpansion lhs{ExactLenTag{}, lhs_span, tt, *node, VisitState::kRevisited, MateLen::MaxLen()};
  LocalExpansion rhs{ExactLenTag{}, rhs_span, tt, *node, VisitState::kRevisited, MateLen::MaxLen()};

  const auto finalize = [&](Move move) {
    const auto i = rhs.GetView().GetOrderIndex(move);
    ASSERT_TRUE(i.has_value());
    rhs.Update(&tt, *node, *i, tt::SearchResult::MakeDisproven(HAND_ZERO));
  };
  finalize(third);
  finalize(second);
  finalize(first);
  ASSERT_EQ(rhs.GetView().GetMove(0), third);
  ASSERT_EQ(rhs.GetView().GetMove(1), second);
  ASSERT_EQ(rhs.GetView().GetMove(2), first);

  lhs.MergeFinal(rhs, *node);

  const auto first_index = lhs.GetView().GetOrderIndex(first);
  ASSERT_TRUE(first_index.has_value());
  EXPECT_TRUE(lhs.GetView().GetResult(*first_index).IsFinal());
  EXPECT_TRUE(lhs.GetView().GetOrderIndex(second).has_value());
  EXPECT_FALSE(lhs.GetView().GetOrderIndex(third).has_value());
}
}  // namespace komori::search
