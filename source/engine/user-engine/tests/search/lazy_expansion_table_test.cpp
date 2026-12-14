#include "komori/search/expansion/lazy_expansion_table.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include <gtest/gtest.h>

#include "komori/search/expansion/initial_estimation.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

using NextIndex = std::optional<std::uint32_t>;

template <std::size_t Size>
void ExpectTableState(const LazyExpansionTable& table,
                      const std::array<NextIndex, Size>& expected_next,
                      const std::array<bool, Size>& expected_has_prev) {
  for (std::size_t i = 0; i < Size; ++i) {
    const auto i_raw = static_cast<std::uint32_t>(i);
    EXPECT_EQ(table.Next(i_raw), expected_next[i]) << "i_raw=" << i_raw;
    EXPECT_EQ(table.HasPrev(i_raw), expected_has_prev[i]) << "i_raw=" << i_raw;
  }
}

void ExpectBuilderMatchesConstructor(const Node& n, Span<const ExtMove> moves) {
  const LazyExpansionTable expected{n, moves};
  LazyExpansionTable actual;
  detail::InitialAttackCache attacks{n.Pos()};
  LazyExpansionTable::Builder builder{actual, n};
  for (std::uint32_t i_raw = 0; i_raw < moves.size(); ++i_raw) {
    builder.Add(i_raw, moves[i_raw].move,
                [&](Square to) { return attacks.Get(n.Pos(), to)[static_cast<std::size_t>(n.Us())] != 0; });
  }
  for (std::uint32_t i_raw = 0; i_raw < moves.size(); ++i_raw) {
    EXPECT_EQ(actual.Next(i_raw), expected.Next(i_raw)) << "i_raw=" << i_raw;
    EXPECT_EQ(actual.HasPrev(i_raw), expected.HasPrev(i_raw)) << "i_raw=" << i_raw;
  }
}

void ExpectValidLinksAfterRemovingOddMoves(const Node& n, Span<const ExtMove> moves) {
  ASSERT_GT(moves.size(), 1U);
  LazyExpansionTable table{n, moves};

  std::uint32_t link_count = 0;
  for (std::uint32_t i_raw = 0; i_raw < moves.size(); ++i_raw) {
    if (const auto next = table.Next(i_raw)) {
      EXPECT_GT(*next, i_raw);
      EXPECT_LT(*next, moves.size());
      EXPECT_TRUE(table.HasPrev(*next));
      ++link_count;
    }
  }
  ASSERT_GT(link_count, 0U);

  for (std::uint32_t i_raw = 1; i_raw < moves.size(); i_raw += 2) {
    table.Remove(i_raw);
  }
  for (std::uint32_t i_raw = 0; i_raw < moves.size(); ++i_raw) {
    if (const auto next = table.Next(i_raw)) {
      EXPECT_GT(*next, i_raw);
      EXPECT_LT(*next, moves.size());
      EXPECT_EQ(*next % 2, 0U);
    }
  }
}

TEST(LazyExpansionTableTest, GroupsSupportedDestinationsAndUnsupportedDrops) {
  TestNode n{"4k4/9/9/9/9/9/9/4R4/4K4 w - 1", NodeType::kAndNode};
  std::array<ExtMove, 5> moves{};
  moves[0].move = make_move_drop(PAWN, SQ_53, WHITE);
  moves[1].move = make_move_drop(GOLD, SQ_52, WHITE);
  moves[2].move = make_move_drop(SILVER, SQ_54, WHITE);
  moves[3].move = make_move_drop(ROOK, SQ_52, WHITE);
  moves[4].move = make_move_drop(BISHOP, SQ_53, WHITE);

  const Span<const ExtMove> move_span{moves.data(), moves.size()};
  LazyExpansionTable table{*n, move_span};

  ExpectTableState(table, std::array<NextIndex, 5>{2U, 3U, 4U, std::nullopt, std::nullopt},
                   std::array<bool, 5>{false, false, true, true, true});
}

TEST(LazyExpansionTableTest, GroupsAndNodeNonCapturesAndProPawnCaptures) {
  TestNode quiet{"4k4/9/9/9/9/9/2P1G4/2p1p4/4K4 b - 1", NodeType::kAndNode};
  std::array<ExtMove, 5> quiet_moves{};
  quiet_moves[0].move = make_move(SQ_77, SQ_76, B_PAWN);
  quiet_moves[1].move = make_move(SQ_59, SQ_58, B_KING);
  quiet_moves[2].move = make_move(SQ_57, SQ_56, B_GOLD);
  quiet_moves[3].move = make_move(SQ_77, SQ_78, B_PAWN);
  quiet_moves[4].move = make_move_promote(SQ_77, SQ_78, B_PAWN);

  const Span<const ExtMove> quiet_span{quiet_moves.data(), quiet_moves.size()};
  LazyExpansionTable quiet_table{*quiet, quiet_span};
  ExpectTableState(quiet_table, std::array<NextIndex, 5>{2U, std::nullopt, std::nullopt, 4U, std::nullopt},
                   std::array<bool, 5>{false, false, true, false, true});

  TestNode captures{"4k4/9/9/9/9/9/2+P1+P4/2p1p4/4K4 b - 1", NodeType::kAndNode};
  std::array<ExtMove, 2> capture_moves{};
  capture_moves[0].move = make_move(SQ_77, SQ_78, B_PRO_PAWN);
  capture_moves[1].move = make_move(SQ_57, SQ_58, B_PRO_PAWN);

  const Span<const ExtMove> capture_span{capture_moves.data(), capture_moves.size()};
  LazyExpansionTable capture_table{*captures, capture_span};
  ExpectTableState(capture_table, std::array<NextIndex, 2>{1U, std::nullopt}, std::array<bool, 2>{false, true});
}

TEST(LazyExpansionTableTest, GroupsPromotionVariants) {
  TestNode pawn{"4k4/9/2P6/9/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  std::array<ExtMove, 3> pawn_moves{};
  pawn_moves[0].move = make_move(SQ_73, SQ_72, B_PAWN);
  pawn_moves[1].move = make_move(SQ_59, SQ_58, B_KING);
  pawn_moves[2].move = make_move_promote(SQ_73, SQ_72, B_PAWN);

  const Span<const ExtMove> pawn_span{pawn_moves.data(), pawn_moves.size()};
  LazyExpansionTable pawn_table{*pawn, pawn_span};
  ExpectTableState(pawn_table, std::array<NextIndex, 3>{2U, std::nullopt, std::nullopt},
                   std::array<bool, 3>{false, false, true});

  TestNode lance{"4k4/9/9/2L6/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  std::array<ExtMove, 2> lance_moves{};
  lance_moves[0].move = make_move(SQ_74, SQ_72, B_LANCE);
  lance_moves[1].move = make_move_promote(SQ_74, SQ_72, B_LANCE);

  const Span<const ExtMove> lance_span{lance_moves.data(), lance_moves.size()};
  LazyExpansionTable lance_table{*lance, lance_span};
  ExpectTableState(lance_table, std::array<NextIndex, 2>{1U, std::nullopt}, std::array<bool, 2>{false, true});
}

TEST(LazyExpansionTableTest, HandlesEmptyAndUnclassifiedMoves) {
  TestNode n{"4k4/9/9/9/9/9/9/9/4K4 b - 1", NodeType::kOrNode};

  (void)LazyExpansionTable{*n, Span<const ExtMove>{}};
  std::array<ExtMove, 1> moves{};
  moves[0].move = make_move(SQ_59, SQ_58, B_KING);
  LazyExpansionTable unclassified_table{*n, Span<const ExtMove>{moves.data(), moves.size()}};

  EXPECT_FALSE(unclassified_table.HasPrev(0));
  EXPECT_EQ(unclassified_table.Next(0), std::nullopt);
}

TEST(LazyExpansionTableTest, KeepsDistinctPromotionClassesWithCollidingSlots) {
  TestNode n{"7RR/k8/9/9/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  std::array<ExtMove, 4> moves{};
  moves[0].move = make_move(SQ_11, SQ_17, B_ROOK);
  moves[1].move = make_move(SQ_21, SQ_61, B_ROOK);
  moves[2].move = make_move_promote(SQ_11, SQ_17, B_ROOK);
  moves[3].move = make_move_promote(SQ_21, SQ_61, B_ROOK);
  ASSERT_NE(from_to(moves[0].move), from_to(moves[1].move));
  ASSERT_EQ(from_to(moves[0].move) % 256, from_to(moves[1].move) % 256);

  LazyExpansionTable table{*n, Span<const ExtMove>{moves.data(), moves.size()}};
  ExpectTableState(table, std::array<NextIndex, 4>{2U, 3U, std::nullopt, std::nullopt},
                   std::array<bool, 4>{false, false, true, true});
}

TEST(LazyExpansionTableTest, UpdatesStateAfterHeadAndMiddleRemoval) {
  TestNode n{"4k4/9/9/9/9/9/9/4R4/4K4 w - 1", NodeType::kAndNode};
  std::array<ExtMove, 3> moves{};
  moves[0].move = make_move_drop(PAWN, SQ_53, WHITE);
  moves[1].move = make_move_drop(GOLD, SQ_54, WHITE);
  moves[2].move = make_move_drop(SILVER, SQ_55, WHITE);
  const Span<const ExtMove> move_span{moves.data(), moves.size()};

  LazyExpansionTable table{*n, move_span};
  ExpectTableState(table, std::array<NextIndex, 3>{1U, 2U, std::nullopt}, std::array<bool, 3>{false, true, true});

  table.Remove(1);
  ExpectTableState(table, std::array<NextIndex, 3>{2U, 2U, std::nullopt}, std::array<bool, 3>{false, true, true});

  table.Remove(0);
  ExpectTableState(table, std::array<NextIndex, 3>{2U, 2U, std::nullopt}, std::array<bool, 3>{false, false, true});
}

TEST(LazyExpansionTableTest, KeepsValidLinksForGeneratedHighMoveCountPositions) {
  TestNode or_node{"+B7+B/7R1/2R6/9/3Sk1G2/6G2/3+PS1+P2/9/4L1N1K b GSNLPgs2n2l15p 1", NodeType::kOrNode};
  ExpectValidLinksAfterRemovingOddMoves(*or_node, ToSpan(or_node.MovePicker()));

  TestNode and_node{"9/+PSSSB+P+P2/r7K/+P+P+P+P+P+P+P+P+P/1NNN5/9/9/9/9 b RBGSNLP3g3l5p 1", NodeType::kAndNode};
  ExpectValidLinksAfterRemovingOddMoves(*and_node, ToSpan(and_node.MovePicker()));
}

TEST(LazyExpansionTableTest, BuilderMatchesConstructor) {
  TestNode supported{"4k4/9/9/9/9/9/9/4R4/4K4 w 2gsp 1", NodeType::kAndNode};
  ExpectBuilderMatchesConstructor(*supported, ToSpan(supported.MovePicker()));

  TestNode or_node{"+B7+B/7R1/2R6/9/3Sk1G2/6G2/3+PS1+P2/9/4L1N1K b GSNLPgs2n2l15p 1", NodeType::kOrNode};
  ExpectBuilderMatchesConstructor(*or_node, ToSpan(or_node.MovePicker()));

  TestNode and_node{"9/+PSSSB+P+P2/r7K/+P+P+P+P+P+P+P+P+P/1NNN5/9/9/9/9 b RBGSNLP3g3l5p 1", NodeType::kAndNode};
  ExpectBuilderMatchesConstructor(*and_node, ToSpan(and_node.MovePicker()));
}

}  // namespace
}  // namespace komori::search
