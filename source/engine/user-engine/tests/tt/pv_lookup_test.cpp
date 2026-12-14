#include "komori/tt/pv_lookup.hpp"

#include <gtest/gtest.h>

#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori::tt {
namespace {

constexpr Depth kDepth = 4;
constexpr ProtectionGeneration kGeneration = kInitialProtectionGeneration;

class PvLookupTest : public ::testing::Test {
 protected:
  const Hand current_hand_{MakeHand<PAWN, PAWN, LANCE>()};
  const Hand superior_hand_{MakeHand<PAWN>()};                          // 現局面が優等
  const Hand inferior_hand_{MakeHand<PAWN, PAWN, LANCE, LANCE>()};      // 現局面が劣等
  const Hand incomparable_hand_{MakeHand<PAWN, PAWN, PAWN, KNIGHT>()};  // 包含関係なし
  PvLookup lookup_{current_hand_, kDepth};

  EntrySnapshot Proven(Hand hand, MateLen len, PieceCount unused, bool is_protected = false) const {
    EntrySnapshot entry;
    entry.Init(0x334334, hand, kDepth);
    entry.UpdateProven(len, unused, MOVE_NONE, is_protected, kGeneration);
    return entry;
  }

  EntrySnapshot Disproven(Hand hand) const {
    EntrySnapshot entry;
    entry.Init(0x334334, hand, kDepth);
    entry.UpdateDisproven();
    return entry;
  }

  EntrySnapshot Unknown(Hand hand, PnDn pn, PnDn dn, Depth depth = kDepth) const {
    EntrySnapshot entry;
    entry.Init(0x334334, hand, depth);
    entry.UpdateUnknown(depth, pn, dn, MateLen{7});
    return entry;
  }

  void Visit(const EntrySnapshot& entry) { lookup_.Visit(entry, kGeneration); }
};

TEST_F(PvLookupTest, EmptyLookupPicksNothing) {
  EXPECT_FALSE(lookup_.Pick());
  EXPECT_FALSE(lookup_.HasDisproof());
}

TEST_F(PvLookupTest, NullAndUnusableEntriesAreSkipped) {
  EntrySnapshot null_entry;
  null_entry.SetNull();
  Visit(null_entry);
  Visit(Proven(inferior_hand_, MateLen{3}, 0));      // 劣等持駒の詰みは使えない
  Visit(Proven(incomparable_hand_, MateLen{3}, 0));  // 包含関係なし
  Visit(Disproven(superior_hand_));                  // 優等持駒の不詰は使えない
  Visit(Unknown(incomparable_hand_, 10, 10));
  EXPECT_FALSE(lookup_.Pick());
  EXPECT_FALSE(lookup_.HasDisproof());
}

TEST_F(PvLookupTest, ShorterProofWins) {
  Visit(Proven(current_hand_, MateLen{7}, 0));
  Visit(Proven(superior_hand_, MateLen{5}, 0));
  const auto picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_EQ(picked->result.GetProvenData().len, MateLen{5});
  EXPECT_FALSE(picked->exact_hand);
}

TEST_F(PvLookupTest, TieOnLengthAndEffectiveUnusedPicksSuperiorHand) {
  // 実効余り: 優等 = 0 + 2 (現局面との差)、同一 = 2。
  Visit(Proven(current_hand_, MateLen{5}, 2));
  Visit(Proven(superior_hand_, MateLen{5}, 0));
  auto picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_FALSE(picked->exact_hand);
  EXPECT_EQ(picked->result.GetProvenData().proof_hand, superior_hand_);

  // 見る順序を逆にしても同じ。
  PvLookup reversed{current_hand_, kDepth};
  reversed.Visit(Proven(superior_hand_, MateLen{5}, 0), kGeneration);
  reversed.Visit(Proven(current_hand_, MateLen{5}, 2), kGeneration);
  picked = reversed.Pick();
  ASSERT_TRUE(picked);
  EXPECT_EQ(picked->result.GetProvenData().proof_hand, superior_hand_);
}

TEST_F(PvLookupTest, StrictlyBetterEqualHandBeatsSuperiorHand) {
  Visit(Proven(superior_hand_, MateLen{5}, 0));  // 実効余り 2
  Visit(Proven(current_hand_, MateLen{5}, 1));   // 実効余り 1
  const auto picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_TRUE(picked->exact_hand);
  EXPECT_EQ(picked->result.GetProvenData().unused, 1);
}

TEST_F(PvLookupTest, ProtectBreaksTieAndFirstSeenKeepsOtherTies) {
  Visit(Proven(current_hand_, MateLen{5}, 0));
  Visit(Proven(current_hand_, MateLen{5}, 0, /*is_protected=*/true));
  auto picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_TRUE(picked->is_protected);

  PvLookup unprotected_later{current_hand_, kDepth};
  unprotected_later.Visit(Proven(current_hand_, MateLen{5}, 0, /*is_protected=*/true), kGeneration);
  unprotected_later.Visit(Proven(current_hand_, MateLen{5}, 0), kGeneration);
  picked = unprotected_later.Pick();
  ASSERT_TRUE(picked);
  EXPECT_TRUE(picked->is_protected);
}

TEST_F(PvLookupTest, InferiorDisprovenBeatsEqualProvenOnlyWithoutSuperiorProven) {
  Visit(Proven(current_hand_, MateLen{5}, 0));
  Visit(Disproven(inferior_hand_));
  EXPECT_TRUE(lookup_.HasDisproof());
  auto picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_EQ(picked->result.Dn(), 0);

  Visit(Proven(superior_hand_, MateLen{9}, 0));
  picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_EQ(picked->result.Pn(), 0);
}

TEST_F(PvLookupTest, EqualProvenBeatsEqualDisproven) {
  Visit(Disproven(current_hand_));
  Visit(Proven(current_hand_, MateLen{5}, 0));
  const auto picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_EQ(picked->result.Pn(), 0);
  EXPECT_TRUE(lookup_.HasDisproof());
}

TEST_F(PvLookupTest, EqualUnknownAtCurrentDepthIsSearchedValue) {
  Visit(Unknown(current_hand_, 6, 8, kDepth));
  Visit(Unknown(current_hand_, 12, 14, kDepth));  // 先に見たものを残す
  const auto picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_TRUE(picked->in_tt);
  EXPECT_EQ(picked->result.Pn(), 6);
  EXPECT_EQ(picked->result.Dn(), 8);
  EXPECT_EQ(picked->result.GetUnknownData().searched_len, MateLen{7});
}

TEST_F(PvLookupTest, UnknownEntriesOfOtherDepthOrHandAreAggregated) {
  Visit(Unknown(current_hand_, 6, 8, kDepth - 1));  // 深さが違う同一持駒: pn/dn の両方
  Visit(Unknown(superior_hand_, 20, 30));           // 優等持駒: dn だけ
  Visit(Unknown(inferior_hand_, 40, 50));           // 劣等持駒: pn だけ
  const auto picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_FALSE(picked->in_tt);
  EXPECT_EQ(picked->result.Pn(), 40);
  EXPECT_EQ(picked->result.Dn(), 30);
  EXPECT_EQ(picked->result.GetUnknownData().searched_len, MateLen::Zero());
}

TEST_F(PvLookupTest, ProvenEntryWinsOverUnknownEntries) {
  Visit(Unknown(current_hand_, 6, 8));
  Visit(Proven(superior_hand_, MateLen{5}, 0));
  const auto picked = lookup_.Pick();
  ASSERT_TRUE(picked);
  EXPECT_EQ(picked->result.Pn(), 0);
}

}  // namespace
}  // namespace komori::tt
