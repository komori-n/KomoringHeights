// Copyright 2026 komori-n
#include <string>

#include <gtest/gtest.h>
#include <mate/mate.h>
#include <position.h>
#include <thread.h>
#include <usi.h>

namespace komori {
namespace {

std::string MoveText(Move m) {
  return m == MOVE_NONE ? "none" : to_usi_string(m);
}

struct NamedCase {
  const char* name;
  const char* sfen;
  const char* mate_1ply;
  const char* for_pv;
};

}  // namespace

// 打ち歩詰め・pin・両王手など、見落としやすい形を名前付きで固定する。値は高速化前の実装の出力。
TEST(Mate1PlyGoldenTest, NamedPatterns) {
  static const NamedCase kCases[] = {
      {"head_gold", "4k4/9/4P4/9/9/9/9/9/4K4 b G 1", "G*5b", "G*5b"},
      {"head_gold_not_supported", "4k4/9/9/9/9/9/9/9/4K4 b G 1", "none", "none"},
      {"silver_drop_cannot_mate_head", "4k4/9/4P4/9/9/9/9/9/4K4 b S 1", "none", "none"},
      {"uchifuzume_is_not_mate", "k8/1S7/1G7/9/9/9/9/9/8K b P 1", "none", "none"},
      {"uchifuzume_with_two_pawns", "k8/1S7/1G7/9/9/9/9/9/8K b 2P 1", "none", "none"},
      {"defender_gold_can_capture", "4kg3/4g4/4P4/9/9/9/9/9/4K4 b G 1", "none", "none"},
      {"corner_gold_drop", "k8/9/1P7/9/9/9/9/9/8K b G 1", "G*8b", "G*8b"},
      {"edge_gold_drop", "8k/7G1/9/9/9/9/9/9/K8 b G 1", "G*1b", "G*1b"},
      {"capturing_promotion_prefers_knight_in_search", "3k5/3g5/3P5/2N6/9/9/9/9/4K4 b - 1", "7d6b+", "6c6b+"},
      {"no_checking_piece_in_hand", "8k/9/9/9/9/9/9/9/K8 b RBGSNLP 1", "none", "none"},
      // 以下 2 件は、冒頭の「詰みなし」判定が緩みすぎると見落とす形。
      {"drop_covers_square_beyond_king", "4k4/2S6/4G4/9/9/9/9/9/9 b R 1", "R*6a", "R*6a"},
      {"move_opens_line_to_escape", "+P1B2S1nl/3+R2G2/n1p2p1pp/p3k1p2/1p1p3P1/2+s6/PsNGSPP1P/3KG4/L5RNL b L3Pbgp 97",
       "6b6e", "6b6e"},
  };
  Position pos;
  StateInfo si;
  for (const auto& c : kCases) {
    SCOPED_TRACE(c.name);
    pos.set(c.sfen, &si, Threads.main());
    EXPECT_EQ(MoveText(Mate::mate_1ply(pos)), c.mate_1ply);
    EXPECT_EQ(MoveText(Mate::mate_1ply_for_pv(pos)), c.for_pv);
  }
}

}  // namespace komori
