#include "komori/shogi/visit_history.hpp"

#include <optional>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <thread.h>

#include "test_lib.hpp"

namespace komori {
namespace {
class VisitHistoryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    hand_p1_ = MakeHand<PAWN>();
    hand_p2_ = MakeHand<PAWN, PAWN>();
  }

  Hand hand_p1_, hand_p2_;
};
}  // namespace

TEST_F(VisitHistoryTest, Visit) {
  VisitHistory visit_history;

  EXPECT_EQ(visit_history.Contains(334, hand_p1_), std::nullopt);
  EXPECT_EQ(visit_history.IsInferior(334, HAND_ZERO), std::nullopt);
  EXPECT_EQ(visit_history.IsSuperior(334, hand_p2_), std::nullopt);

  visit_history.Visit(334, hand_p1_, 2);

  EXPECT_EQ(visit_history.Contains(334, hand_p1_), std::optional<Depth>{2});
  EXPECT_EQ(visit_history.IsInferior(334, HAND_ZERO), std::optional<Depth>{2});
  EXPECT_EQ(visit_history.IsSuperior(334, hand_p2_), std::optional<Depth>{2});
  EXPECT_EQ(visit_history.Contains(334, HAND_ZERO), std::nullopt);
  EXPECT_EQ(visit_history.IsInferior(334, hand_p2_), std::nullopt);
  EXPECT_EQ(visit_history.IsSuperior(334, HAND_ZERO), std::nullopt);
}

// 同じ盤面で持駒の優劣を比べられない局面だけを検出し、同一局面、優等局面、劣等局面、別の盤面は検出しない。
TEST_F(VisitHistoryTest, HasIncomparableDetectsOnlyIncomparableHandOnSameBoard) {
  VisitHistory visit_history;
  const Hand gold_lance = MakeHand<GOLD, LANCE>();
  const Hand two_golds = MakeHand<GOLD, GOLD>();
  visit_history.Visit(334, gold_lance, 7);

  EXPECT_TRUE(visit_history.HasIncomparable(334, two_golds));
  EXPECT_FALSE(visit_history.HasIncomparable(334, gold_lance));
  EXPECT_FALSE(visit_history.HasIncomparable(334, MakeHand<GOLD>()));
  EXPECT_FALSE(visit_history.HasIncomparable(334, MakeHand<GOLD, LANCE, PAWN>()));
  EXPECT_FALSE(visit_history.HasIncomparable(335, two_golds));

  visit_history.Leave(334, gold_lance, 7);
  EXPECT_FALSE(visit_history.HasIncomparable(334, two_golds));
}

TEST_F(VisitHistoryTest, Leave) {
  VisitHistory visit_history;
  visit_history.Visit(334, HAND_ZERO, 0);
  visit_history.Visit(334, hand_p1_, 1);
  visit_history.Visit(334, hand_p2_, 2);

  EXPECT_EQ(visit_history.Contains(334, hand_p1_), std::optional<Depth>{1});

  visit_history.Leave(334, hand_p2_, 2);
  visit_history.Leave(334, hand_p1_, 1);

  EXPECT_EQ(visit_history.Contains(334, hand_p1_), std::nullopt);
  EXPECT_EQ(visit_history.Contains(334, HAND_ZERO), std::optional<Depth>{0});
}
#ifndef NDEBUG
TEST_F(VisitHistoryTest, LeaveOfUnregisteredEntryDiesInsteadOfHanging) {
  VisitHistory visit_history;
  visit_history.Visit(334, hand_p1_, 1);

  EXPECT_DEATH_IF_SUPPORTED(visit_history.Leave(334, hand_p2_, 1), "unregistered");
  EXPECT_DEATH_IF_SUPPORTED(visit_history.Leave(335, hand_p1_, 1), "unregistered");
  EXPECT_DEATH_IF_SUPPORTED(visit_history.Leave(334, hand_p1_, 2), "unregistered");
}
#endif

// 要約値は登録順に依存しないが、エントリの有無・持駒・depth の違いは検出する。
TEST_F(VisitHistoryTest, SnapshotDetectsEntrySetAndDepthButNotInsertionOrder) {
  VisitHistory first, reordered;
  first.Visit(334, hand_p1_, 1);
  first.Visit(335, hand_p2_, 2);
  reordered.Visit(335, hand_p2_, 2);
  reordered.Visit(334, hand_p1_, 1);
  const auto saved = first.CaptureSnapshot();
  EXPECT_TRUE(first.MatchesSnapshot(saved));
  EXPECT_TRUE(reordered.MatchesSnapshot(saved));
  first.Leave(334, hand_p1_, 1);
  EXPECT_FALSE(first.MatchesSnapshot(saved));
  first.Visit(334, hand_p1_, 3);
  EXPECT_FALSE(first.MatchesSnapshot(saved));
  first.Leave(334, hand_p1_, 3);
  first.Visit(334, hand_p2_, 1);
  EXPECT_FALSE(first.MatchesSnapshot(saved));
  first.Leave(334, hand_p2_, 1);
  first.Visit(334, hand_p1_, 1);
  EXPECT_TRUE(first.MatchesSnapshot(saved));
}

// 同じ件数の履歴でも、盤面ハッシュが 1 bit 違えば照合は失敗する。
TEST_F(VisitHistoryTest, SnapshotDetectsSingleBitKeyDifference) {
  VisitHistory a, b;
  a.Visit(0x1234'5678'0000'0001, hand_p1_, 5);
  b.Visit(0x1234'5678'0000'0003, hand_p1_, 5);
  EXPECT_FALSE(b.MatchesSnapshot(a.CaptureSnapshot()));
  VisitHistory empty;
  EXPECT_TRUE(empty.MatchesSnapshot(VisitHistory::Snapshot{}));
}

TEST_F(VisitHistoryTest, StrictSuperiorBeforeUsesOnlyEligibleRegisteredEntries) {
  VisitHistory history;
  // 同じclusterでdepth順に登録しない。途中の大きいdepthで走査を止めない。
  history.Visit(334, hand_p1_, 30);
  history.Visit(335, HAND_ZERO, 1);
  history.Visit(334, HAND_ZERO, 10);
  const auto saved = history.CaptureSnapshot();
  EXPECT_EQ(history.StrictSuperiorBefore(334, hand_p2_, 40), std::optional<Depth>{10});
  EXPECT_EQ(history.StrictSuperiorBefore(334, hand_p2_, 20), std::optional<Depth>{10});
  EXPECT_FALSE(history.StrictSuperiorBefore(334, hand_p2_, 9));
  EXPECT_FALSE(history.StrictSuperiorBefore(334, HAND_ZERO, 40));
  EXPECT_FALSE(history.StrictSuperiorBefore(336, hand_p2_, 40));
  EXPECT_TRUE(history.MatchesSnapshot(saved));
  history.Leave(334, HAND_ZERO, 10);
  EXPECT_EQ(history.StrictSuperiorBefore(334, hand_p2_, 40), std::optional<Depth>{30});
  EXPECT_FALSE(history.StrictSuperiorBefore(334, hand_p1_, 40));
  EXPECT_FALSE(history.StrictSuperiorBefore(334, MakeHand<SILVER>(), 40));
}

// 手順の長さが kMaxDepthFromRoot に達しても、挿入が失敗せず照会・削除が成立すること。
// 全エントリの開始位置を一致させる最悪の衝突でも、linear probing は空きがある限り挿入できる。
TEST_F(VisitHistoryTest, MaxDepthPathWithEveryKeyCollidingStillInsertsAndLeaves) {
  VisitHistory history;
  const auto make_key = [](int i) {
    // StartIndex() が使う bit 32 以降の下位 13bit を固定し、それより上位の bit で区別する。
    return (static_cast<Key>(i + 1) << 45) | (static_cast<Key>(0x155) << 32) | static_cast<Key>(i);
  };

  for (int i = 0; i < kMaxDepthFromRoot; ++i) {
    ASSERT_EQ(history.Contains(make_key(i), hand_p1_), std::nullopt) << i;
    history.Visit(make_key(i), hand_p1_, i);
  }
  for (int i = 0; i < kMaxDepthFromRoot; ++i) {
    ASSERT_EQ(history.Contains(make_key(i), hand_p1_), std::optional<Depth>{i}) << i;
    ASSERT_EQ(history.Contains(make_key(i), hand_p2_), std::nullopt) << i;
    ASSERT_EQ(history.IsInferior(make_key(i), HAND_ZERO), std::optional<Depth>{i}) << i;
  }
  EXPECT_EQ(history.Contains(make_key(kMaxDepthFromRoot), hand_p1_), std::nullopt);

  const auto full = history.CaptureSnapshot();
  EXPECT_EQ(full.count, static_cast<std::uint32_t>(kMaxDepthFromRoot));
  for (int i = kMaxDepthFromRoot - 1; i >= 0; --i) {
    history.Leave(make_key(i), hand_p1_, i);
  }
  EXPECT_TRUE(history.MatchesSnapshot(VisitHistory::Snapshot{}));
  EXPECT_FALSE(history.MatchesSnapshot(full));
}

// 千日手を歩く経路では同じ (board_key, hand) を重ねて登録する。後の登録を抜いても先の登録を見つけ、
// 先の登録を抜くまで連鎖の途中に空きを残さない。古い方から抜くと、先頭 slot の空きで照会が止まっていた。
TEST_F(VisitHistoryTest, DuplicateVisitLeavesNewestFirstAndKeepsOlderVisible) {
  VisitHistory history;
  history.Visit(334, hand_p1_, 4);
  const auto single = history.CaptureSnapshot();
  const auto single_entries = history.CaptureEntries();
  history.Visit(334, hand_p1_, 8);
  EXPECT_EQ(history.Contains(334, hand_p1_), std::optional<Depth>{4});

  history.Leave(334, hand_p1_, 8);
  EXPECT_EQ(history.Contains(334, hand_p1_), std::optional<Depth>{4});
  EXPECT_EQ(history.IsInferior(334, HAND_ZERO), std::optional<Depth>{4});
  EXPECT_EQ(history.IsSuperior(334, hand_p2_), std::optional<Depth>{4});
  EXPECT_EQ(history.HandAt(334, 4), hand_p1_);
  EXPECT_TRUE(history.MatchesSnapshot(single));
  EXPECT_EQ(history.CaptureEntries(), single_entries);

  history.Leave(334, hand_p1_, 4);
  EXPECT_EQ(history.Contains(334, hand_p1_), std::nullopt);
  EXPECT_TRUE(history.MatchesSnapshot(VisitHistory::Snapshot{}));
}

// Node で千日手を2周してから1周分戻ると、根の局面の登録が残り、千日手の判定が根の depth を返す。
TEST_F(VisitHistoryTest, NodeUndoAfterRepetitionLoopKeepsRootEntry) {
  ::TestNode n{"8k/9/9/9/9/9/9/9/8R w B 1", NodeType::kAndNode};
  const std::vector<const char*> loop{"1a2a", "1i2i", "2a1a", "2i1i"};
  const auto play_loop = [&] {
    for (const char* usi : loop) {
      const Move move = USI::to_move(n.Pos(), usi);
      ASSERT_TRUE(n.Pos().pseudo_legal(move) && n.Pos().legal(move)) << usi;
      n->DoMove(move);
    }
  };
  const Depth root_depth = n->GetDepth();
  const auto root_snapshot = n->RepetitionSnapshot();
  play_loop();
  EXPECT_EQ(n->RepetitionStart(), std::optional<Depth>{root_depth});
  const auto looped_snapshot = n->RepetitionSnapshot();
  const auto looped_entries = n->RepetitionEntries();

  // 1周後の局面は根と同じなので、もう1周すると同じ組を重ねて登録する。
  play_loop();
  for (std::size_t i = 0; i < loop.size(); ++i) {
    n->UndoMove();
  }
  EXPECT_EQ(n->GetDepth(), root_depth + static_cast<Depth>(loop.size()));
  EXPECT_EQ(n->RepetitionStart(), std::optional<Depth>{root_depth});
  EXPECT_TRUE(n->HasRepetitionSnapshot(looped_snapshot));
  EXPECT_EQ(n->RepetitionEntries(), looped_entries);

  for (std::size_t i = 0; i < loop.size(); ++i) {
    n->UndoMove();
  }
  EXPECT_TRUE(n->HasRepetitionSnapshot(root_snapshot));
}

// 劣等ループのように、同じ盤面を持駒違いで何度も訪れる手順でも、優等・劣等の判定が総当たりと一致すること。
TEST_F(VisitHistoryTest, ManyHandsOnSameBoardMatchBruteForce) {
  VisitHistory history;
  constexpr Key kBoardKey = 0x1234'5678'9abc'def0;
  std::vector<std::pair<Hand, Depth>> entries;
  Depth depth = 0;
  for (int pawns = 0; pawns <= 18; ++pawns) {
    for (int lances = 0; lances <= 1; ++lances) {
      Hand hand = HAND_ZERO;
      add_hand(hand, PAWN, pawns);
      add_hand(hand, LANCE, lances);
      history.Visit(kBoardKey, hand, depth);
      entries.emplace_back(hand, depth);
      ++depth;
    }
  }

  for (int pawns = 0; pawns <= 18; ++pawns) {
    for (int lances = 0; lances <= 2; ++lances) {
      Hand hand = HAND_ZERO;
      add_hand(hand, PAWN, pawns);
      add_hand(hand, LANCE, lances);

      std::optional<Depth> expected_contains, expected_inferior, expected_superior;
      for (const auto& [entry_hand, entry_depth] : entries) {
        if (!expected_contains && entry_hand == hand) {
          expected_contains = entry_depth;
        }
        if (!expected_inferior && hand_is_equal_or_superior(entry_hand, hand)) {
          expected_inferior = entry_depth;
        }
        if (!expected_superior && hand_is_equal_or_superior(hand, entry_hand)) {
          expected_superior = entry_depth;
        }
      }
      EXPECT_EQ(history.Contains(kBoardKey, hand), expected_contains) << pawns << "," << lances;
      EXPECT_EQ(history.IsInferior(kBoardKey, hand), expected_inferior) << pawns << "," << lances;
      EXPECT_EQ(history.IsSuperior(kBoardKey, hand), expected_superior) << pawns << "," << lances;
    }
  }
  EXPECT_EQ(history.IsInferior(kBoardKey + 1, HAND_ZERO), std::nullopt);

  for (auto itr = entries.rbegin(); itr != entries.rend(); ++itr) {
    history.Leave(kBoardKey, itr->first, itr->second);
  }
  EXPECT_EQ(history.IsInferior(kBoardKey, HAND_ZERO), std::nullopt);
  EXPECT_TRUE(history.MatchesSnapshot(VisitHistory::Snapshot{}));
}

}  // namespace komori
