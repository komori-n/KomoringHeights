#include "komori/tt/search_result.hpp"

#include <sstream>

#include <gtest/gtest.h>

#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori::tt {
TEST(SearchResultTest, ConstructFirstVisit) {
  const auto result = SearchResult::MakeFirstVisit(33, 4);

  EXPECT_EQ(result.Pn(), 33);
  EXPECT_EQ(result.Dn(), 4);
  EXPECT_FALSE(result.IsFinal());
  EXPECT_EQ(result.GetUnknownData().visit_state, VisitState::kFirstVisit);
  EXPECT_EQ(result.GetNodeState(), NodeState::kUnknown);
}

TEST(SearchResultTest, ConstructUnknown) {
  const auto result = SearchResult::MakeUnknown(33, 4, MateLen{7});

  EXPECT_EQ(result.Pn(), 33);
  EXPECT_EQ(result.Dn(), 4);
  EXPECT_FALSE(result.IsFinal());
  EXPECT_EQ(result.GetUnknownData().visit_state, VisitState::kRevisited);
  EXPECT_EQ(result.GetUnknownData().searched_len, MateLen{7});
  EXPECT_EQ(result.SearchedLen(), MateLen{7});
  EXPECT_EQ(result.GetNodeState(), NodeState::kUnknown);
}

TEST(SearchResultTest, MakeProven) {
  const auto result = SearchResult::MakeProven(MakeHand<PAWN, SILVER>(), MateLen{334}, 26);

  EXPECT_EQ(result.Pn(), 0);
  EXPECT_EQ(result.Dn(), komori::kInfinitePnDn);
  EXPECT_TRUE(result.IsFinal());
  EXPECT_EQ(result.GetProvenData().proof_hand, (MakeHand<PAWN, SILVER>()));
  EXPECT_EQ(result.GetProvenData().unused, 26);
  EXPECT_EQ(result.GetProvenData().len, MateLen{334});
  EXPECT_EQ(result.GetProvenData().pv_move, MOVE_NONE);
  EXPECT_EQ(result.GetNodeState(), NodeState::kProven);
}

TEST(SearchResultTest, MakeProvenWithPvMove) {
  const Move pv_move = make_move_drop(GOLD, SQ_52, BLACK);
  const auto result = SearchResult::MakeProven(MakeHand<PAWN, SILVER>(), MateLen{334}, 26, pv_move);

  EXPECT_EQ(result.Pn(), 0);
  EXPECT_EQ(result.GetProvenData().pv_move, pv_move);
}

TEST(SearchResultTest, MakeDisproven) {
  const auto result = SearchResult::MakeDisproven(MakeHand<GOLD, GOLD>());

  EXPECT_EQ(result.Pn(), komori::kInfinitePnDn);
  EXPECT_EQ(result.Dn(), 0);
  EXPECT_TRUE(result.IsFinal());
  EXPECT_FALSE(result.GetDisprovenData().RepetitionStart());
  EXPECT_EQ(result.GetDisprovenData().disproof_hand, (MakeHand<GOLD, GOLD>()));
  EXPECT_EQ(result.GetDisprovenData().len, MateLen::MaxLen());
  EXPECT_EQ(result.GetNodeState(), NodeState::kDisproven);
}

TEST(SearchResultTest, MakeDisprovenWithLen) {
  const auto result = SearchResult::MakeDisproven(MakeHand<GOLD, GOLD>(), MateLen{12});

  EXPECT_EQ(result.Pn(), komori::kInfinitePnDn);
  EXPECT_EQ(result.Dn(), 0);
  EXPECT_TRUE(result.IsFinal());
  EXPECT_FALSE(result.GetDisprovenData().RepetitionStart());
  EXPECT_EQ(result.GetDisprovenData().disproof_hand, (MakeHand<GOLD, GOLD>()));
  EXPECT_EQ(result.GetDisprovenData().len, MateLen{12});
  EXPECT_EQ(result.GetNodeState(), NodeState::kDisproven);
}

TEST(SearchResultTest, MakeRepetition) {
  const auto result = SearchResult::MakeRepetition(MakeHand<ROOK, BISHOP>(), 334);

  EXPECT_EQ(result.Pn(), komori::kInfinitePnDn);
  EXPECT_EQ(result.Dn(), 0);
  EXPECT_TRUE(result.IsFinal());
  EXPECT_EQ(result.GetDisprovenData().repetition_start, 334);
  EXPECT_EQ(result.GetDisprovenData().disproof_hand, (MakeHand<ROOK, BISHOP>()));
  EXPECT_EQ(result.GetDisprovenData().len, MateLen::MaxLen());
  EXPECT_EQ(result.GetNodeState(), NodeState::kRepetition);
}

TEST(SearchResultTest, MakeRepetitionWithLen) {
  const auto result = SearchResult::MakeRepetition(MakeHand<ROOK, BISHOP>(), 334, MateLen{10});

  EXPECT_EQ(result.Pn(), komori::kInfinitePnDn);
  EXPECT_EQ(result.Dn(), 0);
  EXPECT_TRUE(result.IsFinal());
  EXPECT_EQ(result.GetDisprovenData().repetition_start, 334);
  EXPECT_EQ(result.GetDisprovenData().disproof_hand, (MakeHand<ROOK, BISHOP>()));
  EXPECT_EQ(result.GetDisprovenData().len, MateLen{10});
  EXPECT_EQ(result.GetNodeState(), NodeState::kRepetition);
}

TEST(SearchResultTest, Phi) {
  const auto result = SearchResult::MakeProven(HAND_ZERO, MateLen{334}, 1);

  EXPECT_EQ(result.Phi(NodeType::kOrNode), 0);
  EXPECT_EQ(result.Phi(NodeType::kAndNode), komori::kInfinitePnDn);
}

TEST(SearchResultTest, Delta) {
  const auto result = SearchResult::MakeProven(HAND_ZERO, MateLen{334}, 1);

  EXPECT_EQ(result.Delta(NodeType::kOrNode), komori::kInfinitePnDn);
  EXPECT_EQ(result.Delta(NodeType::kAndNode), 0);
}

TEST(SearchResultTest, OutputDisprovenIncludesLen) {
  const auto result = SearchResult::MakeDisproven(MakeHand<GOLD>(), MateLen{9});

  std::ostringstream oss;
  oss << result;
  EXPECT_NE(oss.str().find("disproven_hand="), std::string::npos);
  EXPECT_NE(oss.str().find("len=9"), std::string::npos);
}

TEST(SearchResultTest, OutputRepetitionIncludesLen) {
  const auto result = SearchResult::MakeRepetition(MakeHand<GOLD>(), 7, MateLen{11});

  std::ostringstream oss;
  oss << result;
  EXPECT_NE(oss.str().find("repetition start=7"), std::string::npos);
  EXPECT_NE(oss.str().find("len=11"), std::string::npos);
}
}  // namespace komori::tt
