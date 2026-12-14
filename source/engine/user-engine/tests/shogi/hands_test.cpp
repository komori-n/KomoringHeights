#include "komori/shogi/hands.hpp"

#include <memory>
#include <string>

#include <gtest/gtest.h>
#include <thread.h>

#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori {
namespace {
constexpr Hand kFullHand = static_cast<Hand>(HAND_BIT_MASK);
}  // namespace

TEST(HandsTest, RemoveHand) {
  auto h1 = MakeHand<PAWN, PAWN, PAWN, LANCE, LANCE, LANCE, SILVER>();
  EXPECT_EQ(h1, (MakeHand<PAWN, PAWN, PAWN, LANCE, LANCE, LANCE, SILVER>()));
  komori::RemoveAll(h1, LANCE);
  EXPECT_EQ(h1, (MakeHand<PAWN, PAWN, PAWN, SILVER>()));
}

TEST(HandsTest, MergeHand) {
  const auto h1 = MakeHand<PAWN, PAWN, LANCE, SILVER>();
  const auto h2 = MakeHand<PAWN, SILVER, GOLD, GOLD>();
  const auto hand = komori::Merge(h1, h2);
  EXPECT_EQ(hand, (MakeHand<PAWN, PAWN, PAWN, LANCE, SILVER, SILVER, GOLD, GOLD>()));
}

TEST(HandsTest, MergeWithZeroAndFull) {
  EXPECT_EQ(komori::Merge(HAND_ZERO, HAND_ZERO), HAND_ZERO);
  EXPECT_EQ(komori::Merge(HAND_ZERO, kFullHand), kFullHand);
  EXPECT_EQ(komori::Merge(kFullHand, HAND_ZERO), kFullHand);
}

TEST(HandsTest, Count) {
  const Hand hand = MakeHand<PAWN, LANCE, LANCE, SILVER, SILVER, GOLD, GOLD, BISHOP, ROOK>();
  EXPECT_EQ(komori::Count(hand), 9);
}

TEST(HandsTest, CountZeroAndFull) {
  EXPECT_EQ(komori::Count(HAND_ZERO), 0);
  EXPECT_EQ(komori::Count(kFullHand), 65);
}

TEST(HandsTest, ExtraHandCount) {
  EXPECT_EQ(komori::ExtraHandCount(MakeHand<PAWN, PAWN, LANCE>(), MakeHand<PAWN, SILVER>()), 2);
  EXPECT_EQ(komori::ExtraHandCount(MakeHand<PAWN>(), MakeHand<PAWN, LANCE>()), 0);
}

TEST(HandsTest, AfterHand) {
  ::TestNode n{"4k4/3l5/3PP4/9/9/9/9/9/9 b L2r2b4g4s4n2l16p 1", NodeType::kOrNode};

  Hand orig = n->OrHand();
  Hand orig_minus_lance = orig;
  sub_hand(orig_minus_lance, LANCE);
  Hand orig_plus_lance = orig;
  add_hand(orig_plus_lance, LANCE);
  EXPECT_EQ(komori::AfterHand(n.Pos(), make_move_drop(LANCE, SQ_52, BLACK), orig), orig_minus_lance);
  EXPECT_EQ(komori::AfterHand(n.Pos(), make_move_promote(SQ_63, SQ_62, B_PAWN), orig), orig_plus_lance);
  EXPECT_EQ(komori::AfterHand(n.Pos(), make_move_promote(SQ_53, SQ_52, B_PAWN), orig), orig);
  // overflow
  EXPECT_EQ(komori::AfterHand(n.Pos(), make_move_promote(SQ_63, SQ_62, B_PAWN), kFullHand), kFullHand);
}

TEST(HandsTest, AfterHandWithZeroAndNearOverflow) {
  ::TestNode n{"4k4/3l5/3PP4/9/9/9/9/9/9 b L2r2b4g4s4n2l16p 1", NodeType::kOrNode};

  EXPECT_EQ(komori::AfterHand(n.Pos(), make_move_drop(LANCE, SQ_52, BLACK), HAND_ZERO), HAND_ZERO);

  Hand almost_full = kFullHand;
  sub_hand(almost_full, LANCE);
  EXPECT_EQ(komori::AfterHand(n.Pos(), make_move_promote(SQ_63, SQ_62, B_PAWN), almost_full), kFullHand);
}

TEST(HandsTest, BeforeHand) {
  ::TestNode n{"4k4/3l5/3PP4/9/9/9/9/9/9 b L2r2b4g4s4n2l16p 1", NodeType::kOrNode};

  Hand orig = n->OrHand();
  Hand orig_minus_lance = orig;
  sub_hand(orig_minus_lance, LANCE);
  Hand orig_plus_lance = orig;
  add_hand(orig_plus_lance, LANCE);
  EXPECT_EQ(komori::BeforeHand(n.Pos(), make_move_drop(LANCE, SQ_52, BLACK), orig_minus_lance), orig);
  EXPECT_EQ(komori::BeforeHand(n.Pos(), make_move_promote(SQ_63, SQ_62, B_PAWN), orig_plus_lance), orig);
  EXPECT_EQ(komori::BeforeHand(n.Pos(), make_move_promote(SQ_53, SQ_52, B_PAWN), orig), orig);
  // overflow drop
  EXPECT_EQ(komori::BeforeHand(n.Pos(), make_move_drop(LANCE, SQ_52, BLACK), kFullHand), kFullHand);
  // overflow capture
  EXPECT_EQ(komori::BeforeHand(n.Pos(), make_move_promote(SQ_63, SQ_62, B_PAWN), HAND_ZERO), HAND_ZERO);
}

TEST(HandsTest, BeforeHandWithZeroAndNearOverflow) {
  ::TestNode n{"4k4/3l5/3PP4/9/9/9/9/9/9 b L2r2b4g4s4n2l16p 1", NodeType::kOrNode};

  EXPECT_EQ(komori::BeforeHand(n.Pos(), make_move_drop(LANCE, SQ_52, BLACK), HAND_ZERO), MakeHand<LANCE>());

  Hand near_full = kFullHand;
  sub_hand(near_full, LANCE);
  Hand expected = near_full;
  sub_hand(expected, LANCE);
  EXPECT_EQ(komori::BeforeHand(n.Pos(), make_move_promote(SQ_63, SQ_62, B_PAWN), near_full), expected);
}

TEST(HandsTest, RemoveIfHandGivesOtherChecks) {
  ::TestNode n{"8k/9/8P/9/9/9/9/9/9 b NLP2r2b4g4s3n3l16p 1", NodeType::kOrNode};

  const auto hand = komori::RemoveIfHandGivesOtherChecks(n.Pos(), kFullHand);
  EXPECT_TRUE(hand_exists(hand, PAWN));
  EXPECT_TRUE(hand_exists(hand, LANCE));
  EXPECT_TRUE(hand_exists(hand, KNIGHT));
  EXPECT_FALSE(hand_exists(hand, SILVER));
  EXPECT_FALSE(hand_exists(hand, GOLD));
  EXPECT_FALSE(hand_exists(hand, BISHOP));
  EXPECT_FALSE(hand_exists(hand, ROOK));
}

TEST(HandsTest, AddIfHandGivesOtherEvasions) {
  ::TestNode n{"9/9/9/7l1/nsns3pk/rbng3l1/rbng5/gssg3+P1/8L w 16Pl 1", NodeType::kAndNode};

  const auto h1 = komori::AddIfHandGivesOtherEvasions(n.Pos(), HAND_ZERO);
  EXPECT_TRUE(hand_exists(h1, PAWN));
  EXPECT_FALSE(hand_exists(h1, LANCE));

  const auto h1_merged = komori::AddIfHandGivesOtherEvasions(n.Pos(), MakeHand<BISHOP, LANCE>());
  EXPECT_EQ(hand_count(h1_merged, PAWN), 16);
  EXPECT_TRUE(hand_exists(h1_merged, LANCE));
  EXPECT_FALSE(hand_exists(h1_merged, BISHOP));

  // double pawn
  ::TestNode n2{"8p/9/9/7l1/nsns3pk/rbng3l1/rbng5/gssg3+P1/8L w 15Pl 1", NodeType::kAndNode};
  const auto h2 = komori::AddIfHandGivesOtherEvasions(n2.Pos(), HAND_ZERO);
  EXPECT_FALSE(hand_exists(h2, PAWN));
  EXPECT_FALSE(hand_exists(h2, LANCE));

  // double check
  ::TestNode n3("9/9/9/7l1/nsns3pk/rbng3l1/rb1g3N1/gssg3+P1/8L w 16Pl 1", NodeType::kAndNode);
  const auto h3 = komori::AddIfHandGivesOtherEvasions(n3.Pos(), HAND_ZERO);
  EXPECT_FALSE(hand_exists(h3, PAWN));
  EXPECT_FALSE(hand_exists(h3, LANCE));
}

TEST(HandsTest, AddIfHandGivesOtherEvasions_BlackDeadRanks) {
  ::TestNode first_rank{"4K3r/9/9/9/9/9/9/9/9 b nlp 1", NodeType::kAndNode};
  const auto first_rank_hand = komori::AddIfHandGivesOtherEvasions(first_rank.Pos(), HAND_ZERO);
  EXPECT_FALSE(hand_exists(first_rank_hand, PAWN));
  EXPECT_FALSE(hand_exists(first_rank_hand, LANCE));
  EXPECT_FALSE(hand_exists(first_rank_hand, KNIGHT));

  ::TestNode second_rank{"9/4K3r/9/9/9/9/9/9/9 b nlp 1", NodeType::kAndNode};
  const auto second_rank_hand = komori::AddIfHandGivesOtherEvasions(second_rank.Pos(), HAND_ZERO);
  EXPECT_TRUE(hand_exists(second_rank_hand, PAWN));
  EXPECT_TRUE(hand_exists(second_rank_hand, LANCE));
  EXPECT_FALSE(hand_exists(second_rank_hand, KNIGHT));

  ::TestNode third_rank{"9/9/4K3r/9/9/9/9/9/9 b nlp 1", NodeType::kAndNode};
  const auto third_rank_hand = komori::AddIfHandGivesOtherEvasions(third_rank.Pos(), HAND_ZERO);
  EXPECT_TRUE(hand_exists(third_rank_hand, PAWN));
  EXPECT_TRUE(hand_exists(third_rank_hand, LANCE));
  EXPECT_TRUE(hand_exists(third_rank_hand, KNIGHT));
}

TEST(HandsTest, AddIfHandGivesOtherEvasions_WhiteDeadRanks) {
  ::TestNode ninth_rank{"9/9/9/9/9/9/9/9/4k3R w NLP 1", NodeType::kAndNode};
  const auto ninth_rank_hand = komori::AddIfHandGivesOtherEvasions(ninth_rank.Pos(), HAND_ZERO);
  EXPECT_FALSE(hand_exists(ninth_rank_hand, PAWN));
  EXPECT_FALSE(hand_exists(ninth_rank_hand, LANCE));
  EXPECT_FALSE(hand_exists(ninth_rank_hand, KNIGHT));

  ::TestNode eighth_rank{"9/9/9/9/9/9/9/4k3R/9 w NLP 1", NodeType::kAndNode};
  const auto eighth_rank_hand = komori::AddIfHandGivesOtherEvasions(eighth_rank.Pos(), HAND_ZERO);
  EXPECT_TRUE(hand_exists(eighth_rank_hand, PAWN));
  EXPECT_TRUE(hand_exists(eighth_rank_hand, LANCE));
  EXPECT_FALSE(hand_exists(eighth_rank_hand, KNIGHT));

  ::TestNode seventh_rank{"9/9/9/9/9/9/4k3R/9/9 w NLP 1", NodeType::kAndNode};
  const auto seventh_rank_hand = komori::AddIfHandGivesOtherEvasions(seventh_rank.Pos(), HAND_ZERO);
  EXPECT_TRUE(hand_exists(seventh_rank_hand, PAWN));
  EXPECT_TRUE(hand_exists(seventh_rank_hand, LANCE));
  EXPECT_TRUE(hand_exists(seventh_rank_hand, KNIGHT));
}
}  // namespace komori
