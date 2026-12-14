#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <sstream>
#include <string>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/common/defer.hpp"
#include "komori/shogi/move_picker.hpp"

namespace komori::search {
namespace {

// 古いメモの定義を製品の規則上界と独立に検査する。無駄合除去・TT・指定PVを探索に使わない。
// cap内の全王手と全合法応手を読み、初めて詰むcapを最短値とする。予算切れは不詰と区別する。
class MemoMateReader {
 public:
  bool Within(Node& n, int cap) {
    if (++reads_ > 200000) {
      exhausted_ = true;
      return false;
    }
    if (n.RepetitionStart()) {
      return false;
    }
    const MovePicker moves{n};
    const bool attack = n.GetNodeType() == NodeType::kOrNode;
    if (moves.empty()) {
      return !attack && n.Pos().in_check();
    }
    if (cap == 0) {
      return false;
    }
    for (const auto& entry : moves) {
      const auto scope = n.DoMoveScoped(entry.move);
      const bool mate = Within(n, cap - 1);
      if (exhausted_) {
        return false;
      }
      if (mate == attack) {
        return attack;
      }
    }
    return !attack;
  }

  int Shortest(Node& n) {
    for (int cap = 0; cap <= 8; ++cap) {
      if (Within(n, cap)) {
        return cap;
      }
      if (exhausted_) {
        return -1;
      }
    }
    return -1;  // cap外はunknown。不詰の主張ではない。
  }

 private:
  std::uint64_t reads_{0};
  bool exhausted_{false};
};

struct MemoExample {
  const char* label;
  const char* sfen;
  const char* drop;
  PieceType piece;
  int native;
  int returned;
  int non_block;
  bool invalid;
  bool redundant;
  const char* selected;
  const char* main_line;
  const char* native_line;
  const char* returned_line;
  const char* non_block_line;
};

// 数値は現ルールの全応手探索で観測した値。原メモの手順は別フィールドにそのまま残す。
// 原メモの手順との差分（Aは提示6手、Bは不合法手）は、原メモの手順を別フィールドに残して示す。
const std::array<MemoExample, 4> kExamples{{
    {"A", "7l1/7l1/7n1/6R1k/7Pp/nn5p1/ssg5N/bss6/rbg6 w 2GP2l14p 1", "L*2d", LANCE, 2, 4, 4, false, false, "1d1c",
     "1d1c P*1d 1c1b G*1c 1b1a G*1b", "1d1c L*1d", "1d1c P*1d 1c1b G*1c 1b1a G*1b", "1d1c P*1d 1c1b G*1c 1b1a G*1b"},
    {"B", "7nl/9/5+P1n1/6R1k/7Pp/5RPL1/nns2L1p1/sss6/bb7 w L4g13p 1", "G*2d", GOLD, 4, 6, 4, false, false, "G*2d",
     "G*2d 3d2d 1d1c L*1d 1c2b G*3b", "1d1c L*1d 1c2b G*3b", "1d1c L*1d 1c2b 4c3b 2b3b R*4b", "1d1c L*1d 1c2b 4c2b"},
    {"C", "9/7gl/7n1/6R1k/7Pp/7p1/nn1g4N/ssss5/rbbg5 w G3l15p 1", "L*2d", LANCE, 2, 2, 2, true, true, "1d1c",
     "1d1c G*1d", "1d1c G*1d", "1d1c G*1d", "1d1c G*1d"},
    {"D", "7nl/9/5+P1n1/6R1k/7Pp/5RPp1/gn1g1L2N/bsss5/gbsg5 w Ll13p 1", "L*2d", LANCE, 6, 6, 4, true, false, "L*2d",
     "L*2d 3d2d 1d1c L*1d 1c2b 4c3b 2b3b 4f4b+", "1d1c L*1d 1c2b 4c3b 2b3b 4f4b+", "1d1c L*1d 1c2b 4c3b 2b3b 4f4b+",
     "1d1c L*1d 1c2b 4c3b"},
}};

Move LegalMemoMove(Node& n, const std::string& text) {
  const MovePicker legal{n};
  const auto found =
      std::find_if(legal.begin(), legal.end(), [&](const auto& entry) { return USI::move(entry.move) == text; });
  return found == legal.end() ? MOVE_NONE : found->move;
}

bool ReplayMemoLine(Node& n, const char* line, std::string* rejected = nullptr) {
  std::istringstream input{line};
  std::string text;
  std::size_t count = 0;
  const auto restore = Defer([&] {
    while (count > 0) {
      --count;
      n.UndoMove();
    }
  });
  while (input >> text) {
    const Move move = LegalMemoMove(n, text);
    if (move == MOVE_NONE) {
      if (rejected) {
        *rejected = text;
      }
      return false;
    }
    n.DoMove(move);
    ++count;
  }
  return n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check() && MovePicker{n}.empty();
}

TEST(InvalidInterpositionMemoTest, ObservedExactLengthsReturnClassificationAndSelectedDefense) {
  for (const auto& example : kExamples) {
    SCOPED_TRACE(example.label);
    Position pos;
    StateInfo state;
    std::atomic_uint64_t nodes{0};
    pos.set(example.sfen, &state, nullptr);
    pos.set_nodes(&nodes);
    Node n{pos, NodeType::kAndNode};
    const auto original = pos.sfen();
    const auto original_path = n.GetPathKey();
    const Move block = LegalMemoMove(n, example.drop);
    const Move escape = LegalMemoMove(n, "1d1c");
    ASSERT_NE(block, MOVE_NONE);
    ASSERT_NE(escape, MOVE_NONE);
    ASSERT_EQ(MovePicker{n}.size(), 2U);

    int non_block = -1;
    {
      const auto scope = n.DoMoveScoped(escape);
      MemoMateReader reader;
      const int child_length = reader.Shortest(n);
      ASSERT_GE(child_length, 0);
      non_block = child_length + 1;
    }
    ASSERT_EQ(non_block, example.non_block);
    int native = -1;
    int returned = -1;
    int block_length = -1;
    {
      const auto drop_scope = n.DoMoveScoped(block);
      MemoMateReader block_reader;
      const int child_length = block_reader.Shortest(n);
      ASSERT_GE(child_length, 0);
      block_length = child_length + 1;
      const Move capture = LegalMemoMove(n, "3d2d");
      ASSERT_NE(capture, MOVE_NONE);
      const auto capture_scope = n.DoMoveScoped(capture);
      MemoMateReader reader;
      native = reader.Shortest(n);
      const auto attack_hand = n.OrHand();
      const auto defense_hand = n.AndHand();
      pos.steal_hand(example.piece);
      const auto restore = Defer([&] { pos.give_hand(example.piece); });
      EXPECT_EQ(hand_count(n.OrHand(), example.piece), hand_count(attack_hand, example.piece) - 1);
      EXPECT_EQ(hand_count(n.AndHand(), example.piece), hand_count(defense_hand, example.piece) + 1);
      MemoMateReader returned_reader;
      returned = returned_reader.Shortest(n);
    }
    ASSERT_EQ(native, example.native);
    ASSERT_EQ(returned, example.returned);
    EXPECT_EQ(block_length, native + 2);  // 提示された捕獲が最短であることも別に読む。
    EXPECT_GE(returned, native);
    const bool invalid = native == returned;
    const bool redundant = invalid && block_length <= non_block + 2;
    EXPECT_EQ(invalid, example.invalid);
    EXPECT_EQ(redundant, example.redundant);
    const Move selected = LegalMemoMove(n, example.selected);
    ASSERT_NE(selected, MOVE_NONE);
    const int selected_length = selected == block ? block_length : non_block;
    EXPECT_EQ(selected_length, redundant ? non_block : std::max(block_length, non_block));
    EXPECT_FALSE(selected == block && redundant);
    EXPECT_EQ(pos.sfen(), original);
    EXPECT_EQ(n.GetPathKey(), original_path);
    EXPECT_TRUE(n.MovesFromStart().empty());
  }
}

TEST(InvalidInterpositionMemoTest, PreservesSuppliedLinesAndReportsCurrentRuleDiscrepancies) {
  for (const auto& example : kExamples) {
    SCOPED_TRACE(example.label);
    Position pos;
    StateInfo state;
    std::atomic_uint64_t nodes{0};
    pos.set(example.sfen, &state, nullptr);
    pos.set_nodes(&nodes);
    Node n{pos, NodeType::kAndNode};
    const auto original = pos.sfen();
    EXPECT_TRUE(ReplayMemoLine(n, example.main_line));
    // Bの4c2bとR*4bは原文のまま保存する。修正手順への置換で成功扱いにしない。
    const bool supplied_legal = std::string{example.label} != "B";
    std::string rejected;
    EXPECT_EQ(ReplayMemoLine(n, example.non_block_line, &rejected), supplied_legal);
    if (!supplied_legal) {
      EXPECT_EQ(rejected, "4c2b");
    }
    if (std::string{example.label} == "A") {
      // Aの提示6手は合法だが最短ではない。短い別手順を原文と分離して検査する。
      EXPECT_TRUE(ReplayMemoLine(n, "1d1c 3d1d 1c1d G*2d"));
    }
    {
      const Move drop = LegalMemoMove(n, example.drop);
      ASSERT_NE(drop, MOVE_NONE);
      const auto drop_scope = n.DoMoveScoped(drop);
      const Move capture = LegalMemoMove(n, "3d2d");
      ASSERT_NE(capture, MOVE_NONE);
      const auto capture_scope = n.DoMoveScoped(capture);
      EXPECT_TRUE(ReplayMemoLine(n, example.native_line));
      pos.steal_hand(example.piece);
      const auto restore = Defer([&] { pos.give_hand(example.piece); });
      rejected.clear();
      EXPECT_EQ(ReplayMemoLine(n, example.returned_line, &rejected), supplied_legal);
      if (!supplied_legal) {
        EXPECT_EQ(rejected, "R*4b");
      }
      if (std::string{example.label} == "A") {
        EXPECT_TRUE(ReplayMemoLine(n, "1d1c 2d1d 1c1d G*2d"));
      }
    }
    EXPECT_EQ(pos.sfen(), original);
    EXPECT_TRUE(n.MovesFromStart().empty());
  }
}

// 同じ継続手で3bの成歩を王手にし、合駒を取った飛車の位置だけで玉の捕獲可否が変わる。
void ExpectCorrectedGoldContinuation(Node& n, bool captured_interposition) {
  const Move escape = LegalMemoMove(n, "1d1c");
  ASSERT_NE(escape, MOVE_NONE);
  const auto escape_scope = n.DoMoveScoped(escape);
  const Move lance = LegalMemoMove(n, "L*1d");
  ASSERT_NE(lance, MOVE_NONE);
  const auto lance_scope = n.DoMoveScoped(lance);
  const Move king = LegalMemoMove(n, "1c2b");
  ASSERT_NE(king, MOVE_NONE);
  const auto king_scope = n.DoMoveScoped(king);
  EXPECT_EQ(n.Pos().piece_on(captured_interposition ? SQ_24 : SQ_34), B_ROOK);
  EXPECT_EQ(n.Pos().piece_on(captured_interposition ? SQ_34 : SQ_24), NO_PIECE);
  const Move pawn = LegalMemoMove(n, "4c3b");
  ASSERT_NE(pawn, MOVE_NONE);
  const auto pawn_scope = n.DoMoveScoped(pawn);
  EXPECT_EQ(n.Pos().piece_on(SQ_32), B_PRO_PAWN);
  EXPECT_TRUE(n.Pos().in_check());
  const Move take_pawn = LegalMemoMove(n, "2b3b");
  if (!captured_interposition) {
    EXPECT_EQ(take_pawn, MOVE_NONE);
    EXPECT_TRUE(MovePicker{n}.empty());
    return;
  }
  ASSERT_NE(take_pawn, MOVE_NONE);
  EXPECT_FALSE(MovePicker{n}.empty());
  const auto take_scope = n.DoMoveScoped(take_pawn);
  const Move rook = LegalMemoMove(n, "4f4b+");
  ASSERT_NE(rook, MOVE_NONE);
  const auto rook_scope = n.DoMoveScoped(rook);
  EXPECT_EQ(n.Pos().piece_on(SQ_42), B_DRAGON);
  EXPECT_TRUE(n.Pos().in_check());
  EXPECT_TRUE(MovePicker{n}.empty());
}

TEST(InvalidInterpositionMemoTest, CorrectedGoldExampleExplainsRookProtectionAndExtraTwoPlies) {
  Position pos;
  StateInfo state;
  std::atomic_uint64_t nodes{0};
  pos.set(kExamples[1].sfen, &state, nullptr);  // SFENと原文の期待手順は変更しない。
  pos.set_nodes(&nodes);
  Node n{pos, NodeType::kAndNode};
  const auto original = pos.sfen();
  const auto original_path = n.GetPathKey();
  EXPECT_TRUE(ReplayMemoLine(n, "1d1c L*1d 1c2b 4c3b"));
  ExpectCorrectedGoldContinuation(n, false);
  {
    const Move drop = LegalMemoMove(n, "G*2d");
    ASSERT_NE(drop, MOVE_NONE);
    const auto drop_scope = n.DoMoveScoped(drop);
    const Move capture = LegalMemoMove(n, "3d2d");
    ASSERT_NE(capture, MOVE_NONE);
    const auto capture_scope = n.DoMoveScoped(capture);
    MemoMateReader native_reader;
    ASSERT_EQ(native_reader.Shortest(n), 4);
    pos.steal_hand(GOLD);
    const auto restore = Defer([&] { pos.give_hand(GOLD); });
    EXPECT_EQ(hand_count(n.OrHand(), GOLD), 0);
    MemoMateReader returned_reader;
    ASSERT_EQ(returned_reader.Shortest(n), 6);  // 捕獲金なしでも詰むが同手数でないため有効合。
    EXPECT_TRUE(ReplayMemoLine(n, "1d1c L*1d 1c2b 4c3b 2b3b 4f4b+"));
    ExpectCorrectedGoldContinuation(n, true);
  }
  EXPECT_EQ(pos.sfen(), original);
  EXPECT_EQ(n.GetPathKey(), original_path);
  EXPECT_TRUE(n.MovesFromStart().empty());
}

}  // namespace
}  // namespace komori::search
