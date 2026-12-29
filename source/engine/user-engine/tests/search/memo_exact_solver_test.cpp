#include "komori/search/pv/memo_exact_solver.hpp"

#include <algorithm>
#include <cstdint>
#include <utility>

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori::search {
namespace {

TEST(MemoExactSolverTest, ReportsProgressOncePerRead) {
  ::TestNode n{"8k/4R1g2/7L1/7N1/9/9/9/9/K8 b - 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  std::uint64_t calls = 0;
  solver.SetProgress([&calls] { ++calls; });
  const int len = solver.Shortest(*n, 5);
  EXPECT_GE(len, 0);
  EXPECT_GT(calls, 0U);
  EXPECT_EQ(calls, solver.TotalReads());
}

// 大きな表の解放は秒単位かかるので、解放中も進捗表示を呼ぶ。
TEST(MemoExactSolverTest, ReportsProgressWhileReleasingTables) {
  ::TestNode n{"8k/4R1g2/7L1/7N1/9/9/9/9/K8 b - 1", NodeType::kOrNode};
  std::uint64_t calls = 0;
  std::uint64_t reads = 0;
  {
    memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
    solver.SetProgress([&calls] { ++calls; });
    solver.Shortest(*n, 5);
    reads = solver.TotalReads();
  }
  EXPECT_GT(calls, reads);
}

TEST(MemoExactSolverTest, StopsAtTableByteLimit) {
  ::TestNode n{"8k/4R1g2/7L1/7N1/9/9/9/9/K8 b - 1", NodeType::kOrNode};
  memo_exact::ExactSolver unlimited{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  const int len = unlimited.Shortest(*n, 5);
  ASSERT_GE(len, 0);
  ASSERT_FALSE(unlimited.Exhausted());
  EXPECT_GT(unlimited.TableBytes(), 0U);

  // 表の領域は 1 読み目と 256 読みごとに見るので、上限が低ければ最初の読みで打ち切る。
  memo_exact::ExactSolver limited{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  limited.SetTableByteLimit(1);
  limited.Shortest(*n, 5);
  EXPECT_EQ(limited.TotalReads(), 1U);
  EXPECT_TRUE(limited.Exhausted());

  // 上限が十分に高ければ打ち切らず、同じ手数を返す。
  memo_exact::ExactSolver roomy{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  roomy.SetTableByteLimit(unlimited.TableBytes() * 2);
  EXPECT_EQ(roomy.Shortest(*n, 5), len);
  EXPECT_FALSE(roomy.Exhausted());
}

TEST(MemoExactSolverTest, MovesWithinListsEveryRootMoveThatMatesWithinCap) {
  ::TestNode n{"8k/4R1g2/7L1/7N1/9/9/9/9/K8 b - 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  const int len = solver.Shortest(*n, 5);
  ASSERT_GT(len, 0);
  const Move best = solver.Within(*n, len).best;
  const auto found = solver.MovesWithin(*n, len);
  ASSERT_FALSE(solver.Exhausted());
  EXPECT_NE(std::find(found.begin(), found.end(), best), found.end());

  for (const Move m : memo_exact::LegalMovesOrdered(*n)) {
    memo_exact::ExactSolver fresh{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
    fresh.Shortest(*n, len);
    const auto scope = n->DoMoveScoped(m);
    const bool mates = fresh.Within(*n, len - 1).ok;
    EXPECT_EQ(std::find(found.begin(), found.end(), m) != found.end(), mates) << USI::move(m);
  }
}

// v6 unsound rank 2185 の 1b2b の後。玉の隣の B*1c に攻方は取らずに S*1e と打つ。取って返すと逃げる手より
// 長くかかるので、返却則では B*1c を残して 6 手になる。
TEST(MemoExactSolverTest, RetSqKeepsDropWhoseReturnedPositionIsLonger) {
  ::TestNode n{"8+R/7G1/4+B4/8k/9/6R2/9/9/9 w Sb3g3s4n4l18p 2", NodeType::kAndNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  EXPECT_EQ(solver.Shortest(*n, 9), 6);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// 初手の後に無駄合だけが残る 1 手詰は、打合を全て数える区間では 5 手になる。
TEST(MemoExactSolverTest, CountsDropsAsRepliesInScope) {
  ::TestNode n{"9/9/9/9/4BB3/5+R3/8k/9/6S2 b r4g3s4n4l18p 5", NodeType::kOrNode};
  const auto shortest = [&] {
    return memo_exact::ExactSolver{1000000, memo_exact::ExactSolver::Clock::time_point::max()}.Shortest(*n, 9);
  };
  EXPECT_EQ(shortest(), 1);
  {
    const detail::CountDropsScope count_drops_scope{true};
    EXPECT_EQ(shortest(), 5);
  }
  EXPECT_EQ(shortest(), 1);
}

// short1000 rank 284。返却局面の評価中に同じ返却局面と cap へ戻る循環が起きる。循環を「その道では詰まない」と
// して読み切り、5 手を返す。
TEST(MemoExactSolverTest, RetSqTreatsReturnedPositionCycleAsNoMate) {
  ::TestNode n{"9/9/6R2/9/9/9/9/9/5+RB1k b b4g4s4n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  EXPECT_EQ(solver.Shortest(*n, 9), 5);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// v6 unsound rank 2201。合以外の応手がある cap 0 の玉方の局面で子も読むと、15 手の詰みを見つける前に 100 万読みを
// 超える(約 117 万読み)。子を読まなければ約 75 万読みで読み切る。
TEST(MemoExactSolverTest, RetSqRootReadSkipsChildOfCapZeroNonDropReply) {
  ::TestNode n{"9/9/9/9/9/8R/3Rg4/5k3/5N1G1 b G2bg4s3n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  EXPECT_EQ(solver.Shortest(*n, 19), 15);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// v6 unsound rank 3733。攻方の cap 1 の局面で王手の子(玉方、cap 0)を 1 つずつ読むと、13 手の詰みを見つける前に
// 100 万読みを超える(約 134 万読み)。合以外の応手がある子を読まなければ約 30 万読みで読み切る。
TEST(MemoExactSolverTest, RetSqRootReadSkipsCapZeroChildrenOfCapOneAttack) {
  ::TestNode n{"9/9/9/9/2+N+N5/3gkg3/4gR3/5B3/6+R2 b bg4s2n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  EXPECT_EQ(solver.Shortest(*n, 15), 13);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// v6 unsound rank 3236。玉方の局面の値を cap 以下かで問うとき、合の L を cap + 2 まで読むと、合を取った後の返却局面が
// 同じ cap で現れ、攻方が歩を増やしながら入れ子が上限を超える。800 万読みでも尽きたが、cap までで打ち切れば
// 約 19 万読みで 13 手を読み切る。
TEST(MemoExactSolverTest, RetSqRootReadStopsGroundReplyAtCap) {
  ::TestNode n{"9/9/9/3R5/6+N2/5B3/3B1k3/4+s1N2/3R5 b 4g3s2n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  EXPECT_EQ(solver.Shortest(*n, 29), 13);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// v6 unsound rank 1194。玉方の局面の値を cap 以下かで問うとき、答えを変えない空中の合の捕獲の問いまで読むと、
// 1 回で 1 億読みを超える。答えが決まった時点で問いをやめれば約 25 万読みで 13 手を読み切る。
TEST(MemoExactSolverTest, RetSqRootReadSkipsCaptureQuestionThatCannotChangeAnswer) {
  ::TestNode n{"9/9/4B2+N1/6ng1/7k1/9/8g/5+R3/8L b rb2g4s2n3l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  EXPECT_EQ(solver.Shortest(*n, 17), 13);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// v6 unsound rank 4834。空中の合の捕獲の問いより先に L == cap + 2 を証明すると、11 手の詰みを見つける前に 100 万読みを
// 超える(約 728 万読み)。捕獲の問いを先に読めば約 12 万読みで読み切る。
TEST(MemoExactSolverTest, RetSqRootReadAsksCaptureMateBeforeProvingAirDropLength) {
  ::TestNode n{"9/5G3/+R5Bgk/8g/8S/9/6N2/9/9 b rbg3s3n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  EXPECT_EQ(solver.Shortest(*n, 13), 11);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// 表に置いた bloom は、番号の並びで持つときも語の並びで持つときも、元の bloom と同じ重なりの判定と和を返す。
TEST(MemoExactSolverTest, BloomStoreKeepsSparseAndDenseBlooms) {
  memo_exact::Bloom sparse;
  sparse.Set(3);
  sparse.Set(4000);
  memo_exact::Bloom dense;
  for (int i = 0; i < memo_exact::Bloom::kBits; i += 7) {
    dense.Set(i);
  }
  memo_exact::BloomStore store;
  const auto hs = store.Add(sparse);
  const auto hd = store.Add(dense);
  EXPECT_LT(hs, hd);
  EXPECT_LT(hd - hs, 8U);
  EXPECT_GT(store.Bytes(), 512U);

  for (const auto& [h, original] : {std::pair{hs, sparse}, std::pair{hd, dense}}) {
    memo_exact::Bloom restored;
    store.OrInto(h, restored);
    EXPECT_EQ(restored.Count(), original.Count());
    EXPECT_FALSE(restored.Intersects(memo_exact::Bloom{}));
    for (const int i : {0, 3, 4, 7, 4000, 4095}) {
      memo_exact::Bloom probe;
      probe.Set(i);
      EXPECT_EQ(store.Intersects(h, probe), original.Test(i)) << i;
      EXPECT_EQ(restored.Test(i), original.Test(i)) << i;
    }
  }
}

// ExactSolver は返却局面を入れ子の深さごとに使い回す。置き換えた返却局面は、作り直したものと同じ局面になる。
TEST(MemoExactSolverTest, ReturnPositionResetMatchesFreshPosition) {
  ::TestNode gold{"4k4/9/9/9/9/9/9/9/4K4 w G 1", NodeType::kAndNode};
  ::TestNode silver{"3k5/9/9/9/9/9/9/9/5K3 w S2P 1", NodeType::kAndNode};
  memo_exact::ReturnPosition ret{*gold, GOLD};
  const Node* const reused = ret.node.get();
  ret.Reset(*silver, SILVER);
  const memo_exact::ReturnPosition fresh{*silver, SILVER};

  EXPECT_EQ(ret.node.get(), reused);
  EXPECT_EQ(ret.node->Pos().sfen(), fresh.node->Pos().sfen());
  EXPECT_EQ(ret.node->Pos().key(), fresh.node->Pos().key());
  EXPECT_EQ(ret.node->OrColor(), fresh.node->OrColor());
  EXPECT_EQ(ret.node->GetDepth(), 0);
  EXPECT_EQ(silver.Pos().sfen(), "3k5/9/9/9/9/9/9/9/5K3 w S2P 1");
}

TEST(MemoExactSolverTest, FastSfenMatchesPositionSfen) {
  for (const char* sfen : {
           "4k4/9/9/9/9/9/9/9/4K4 w G 1",
           "ln1g3+Rl/2k6/1p+Bpp2p1/p1s2s2p/9/P1P1SP2P/1P1PP4/2+r1G4/LN2KG1NL b BGN2Pslp 37",
           "+l+n+s+bk+r+p+p+p/9/9/9/9/9/9/9/+L+N+S+BK+R+P+P+P w 2G10P 100",
           "8k/9/9/9/9/9/9/9/K8 b 2R2B4G4S4N4L18P 1",
           "4k4/9/9/9/9/9/9/9/4K4 b - 1",
       }) {
    ::TestNode n{sfen, NodeType::kOrNode};
    EXPECT_EQ(memo_exact::FastSfen(n.Pos()), n.Pos().sfen()) << sfen;
  }
}

}  // namespace
}  // namespace komori::search
