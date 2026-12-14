#include "komori/shogi/typedefs.hpp"

#include <memory>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "komori/common/defer.hpp"
#include "test_lib.hpp"

namespace komori {
TEST(PnDnTest, ClampTest) {
  EXPECT_EQ(ClampPnDn(10, 5, 20), 10);
  EXPECT_EQ(ClampPnDn(4, 5, 20), 5);
  EXPECT_EQ(ClampPnDn(334, 5, 20), 20);
}

TEST(PnDnTest, PhiTest) {
  EXPECT_EQ(Phi(33, 4, NodeType::kOrNode), 33);
  EXPECT_EQ(Phi(33, 4, NodeType::kAndNode), 4);
}

TEST(PnDnTest, DeltaTest) {
  EXPECT_EQ(Delta(33, 4, NodeType::kOrNode), 4);
  EXPECT_EQ(Delta(33, 4, NodeType::kAndNode), 33);
}

TEST(DeferTest, All) {
  using komori::Defer;
  testing::MockFunction<void()> mock1;
  testing::MockFunction<void()> mock2;
  testing::MockFunction<void()> mock3;

  {
    testing::InSequence seq;
    EXPECT_CALL(mock3, Call());
    EXPECT_CALL(mock2, Call());
    EXPECT_CALL(mock1, Call());
  }

  {
    Defer d1{mock1.AsStdFunction()};
    Defer d2{mock2.AsStdFunction()};
    Defer d3{mock3.AsStdFunction()};
  }
}

TEST(DoesHaveMatePossibilityTest, NoOurPiece) {
  ::TestNode node{"4k4/9/9/9/9/9/9/9/9 b 4G4S18P2r2b4n4l 1", NodeType::kOrNode};
  EXPECT_FALSE(komori::DoesHaveMatePossibility(node->Pos()));

  // 飛び道具がある
  ::TestNode node2{"4k4/9/9/9/9/9/9/9/9 b 4G4S18PRr2b4n4l 1", NodeType::kOrNode};
  EXPECT_TRUE(komori::DoesHaveMatePossibility(node2->Pos()));
  ::TestNode node3{"4k4/9/9/9/9/9/9/9/9 b 4G4S18PB2rb4n4l 1", NodeType::kOrNode};
  EXPECT_TRUE(komori::DoesHaveMatePossibility(node3->Pos()));
  ::TestNode node4{"4k4/9/9/9/9/9/9/9/9 b 4G4S18PN2rb3n4l 1", NodeType::kOrNode};
  EXPECT_TRUE(komori::DoesHaveMatePossibility(node4->Pos()));
  ::TestNode node5{"4k4/9/9/9/9/9/9/9/9 b 4G4S18PL2rb4n3l 1", NodeType::kOrNode};
  EXPECT_TRUE(komori::DoesHaveMatePossibility(node5->Pos()));

  // 盤上に自分の駒がある
  ::TestNode node6{"4k4/9/9/9/9/9/9/9/8P b 4G4S17P2r2b4n4l 1", NodeType::kOrNode};
  EXPECT_TRUE(komori::DoesHaveMatePossibility(node6->Pos()));
}

TEST(DoesHaveMatePossibilityTest, BoardAndHand) {
  struct Case {
    const char* sfen;
    bool expected;
  };
  for (const Case& c : {Case{"4k4/9/4P4/PPPP1PPPP/9/9/9/9/9 b 2r2b4g4s4n4l9p 1", true},
                        Case{"4k4/9/9/PPPPPPPPP/9/9/9/9/9 b 2r2b4g4s4n4l9p 1", false},
                        Case{"4k4/9/9/9/9/9/9/9/1B7 b - 1", true},  // 角の早期リターン
                        Case{"4k4/9/9/9/9/9/9/9/8P b P2r2b4g4s4n4l16p 1", true},
                        Case{"4k4/9/9/9/9/9/9/9/4P3P b P2r2b4g4s4n4l15p 1", false}}) {  // 二歩
    SCOPED_TRACE(c.sfen);
    ::TestNode node{c.sfen, NodeType::kOrNode};
    EXPECT_EQ(komori::DoesHaveMatePossibility(node->Pos()), c.expected);
  }
}

namespace {
/// 手番側が王手をかける合法手を持つか（`MovePicker::Generate` の OR局面と同じ条件）
bool HasLegalCheck(const Position& pos) {
  ExtMove buf[kMaxMovesPerNode];
  const bool in_check = pos.in_check();
  ExtMove* last = in_check ? generateMoves<EVASIONS_ALL>(pos, buf) : generateMoves<CHECKS_ALL>(pos, buf);
  for (ExtMove* m = buf; m != last; ++m) {
    if ((!in_check || pos.gives_check(m->move)) && pos.legal(m->move)) {
      return true;
    }
  }
  return false;
}

/// 無仕掛け玉で長い利きの持駒もない局面（詰みようがないので、王手があっても false を許す）
bool IsBareAttackerWithoutLongHand(const Position& pos) {
  const auto us = pos.side_to_move();
  constexpr Hand kLongEffectMask = static_cast<Hand>(PIECE_BIT_MASK2[ROOK] | PIECE_BIT_MASK2[BISHOP] |
                                                     PIECE_BIT_MASK2[LANCE] | PIECE_BIT_MASK2[KNIGHT]);
  return pos.pieces(us).pop_count() == 0 && (pos.hand_of(us) & kLongEffectMask) == 0;
}
}  // namespace

/// 健全性: 合法な王手がある局面を「詰まない」と判定してはならない。ランダムな手順で多数の局面を調べる。
TEST(DoesHaveMatePossibilityTest, NeverRejectsPositionWithLegalCheck) {
  const char* kSfens[] = {
      "lnsgkgsnl/1r5b1/ppppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL b - 1",
      "9/9/2l1Sn+B2/2+b1l1l2/6g2/3pkp3/1sR3R2/4+p4/3+p5 b 2NL3g2sn14p 1",
      "8k/6+B2/7Gs/9/9/9/2n6/9/9 b P2rb3g3s3n4l17p 1",
      "+P2+Rb1gnl/7k1/n1p1+Bp1pp/p5p2/1p1pP2P1/2+s6/PsNGSPP1P/3KG4/L5RNL b SL3Pg 83",
      "9/5G3/6ks1/6g2/3+R4+N/9/5+b3/5+R3/9 b Gbg3s3n4l18p 1",
      "l6nl/5+P1gk/2np1S3/p1p4Pp/3P2Sp1/1PPb2P1P/P5GS1/R8/LN4bKL w RGSN5Pgp 1",
  };
  std::uint64_t state = 0x9e3779b97f4a7c15ULL;
  const auto next_rand = [&state]() {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
  };

  std::uint64_t checked = 0;
  for (const char* sfen : kSfens) {
    for (int game = 0; game < 40; ++game) {
      Position pos;
      StateInfo root_si;
      pos.set(sfen, &root_si, Threads[0]);
      std::vector<std::unique_ptr<StateInfo>> states;
      std::vector<Move> played;
      for (int ply = 0; ply < 80; ++ply) {
        if (!IsBareAttackerWithoutLongHand(pos)) {
          ++checked;
          if (HasLegalCheck(pos)) {
            ASSERT_TRUE(komori::DoesHaveMatePossibility(pos)) << pos.sfen();
          }
        }
        const MoveList<LEGAL_ALL> legal{pos};
        if (legal.size() == 0) {
          break;
        }
        const Move m = (legal.begin() + next_rand() % legal.size())->move;
        states.push_back(std::make_unique<StateInfo>());
        pos.do_move(m, *states.back());
        played.push_back(m);
      }
      for (auto it = played.rbegin(); it != played.rend(); ++it) {
        pos.undo_move(*it);
      }
    }
  }
  EXPECT_GT(checked, 10000U);
}
}  // namespace komori
