#include "komori/search/pv/memo_exact_solver.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>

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

// S*2c 2e2c の後は T(P)=T(P返却)=6 > L(d)-2=4。地平が無いと S*2c を有効合と誤り6手になる。
TEST(MemoExactSolverTest, CaptureMateHorizonFindsInvalidDropBeyondShortestLine) {
  ::TestNode n{"7k1/9/9/6R2/5LRL1/9/9/9/9 w SSsb 1", NodeType::kAndNode};
  memo_exact::ExactSolver legacy{1000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kMemo};
  EXPECT_EQ(legacy.Shortest(*n, 15), 6);

  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kMemo};
  solver.SetCaptureMateHorizon(15);
  EXPECT_EQ(solver.Shortest(*n, 15), 4);
  EXPECT_FALSE(solver.Exhausted());
}

// airsqv の既定の地平は旧規則へ切り替えると捨てる。残すと旧規則の読みが地平まで捕獲の詰みを探し、
// 予算を使い切る(short1000 rank 856)。
TEST(MemoExactSolverTest, SwitchRuleDropsDefaultCaptureMateHorizon) {
  ::TestNode n{"7k1/9/9/6R2/5LRL1/9/9/9/9 w SSsb 1", NodeType::kAndNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  solver.Shortest(*n, 15);
  solver.SwitchRule(memo_exact::Rule::kMemo);
  EXPECT_EQ(solver.Shortest(*n, 15), 6);
}

// short1000 rank 550 の 7e1e の後。P*1h は無効合で L=8、R*1h は有効合で L=6。airsqv は R*1h を同じ升の
// 無効合の L へそろえるので 8、旧規則は P*1h を無駄合として 6 を返す。
TEST(MemoExactSolverTest, AirSqValidAlignsValidDropToInvalidDropOnSameSquare) {
  ::TestNode n{"9/9/9/9/8+R/3+B2+B2/6+N+N1/9/8k w r4g4s2n4l18p 2", NodeType::kAndNode};
  memo_exact::ExactSolver airsqv{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  EXPECT_EQ(airsqv.Shortest(*n, 15), 8);
  EXPECT_EQ(airsqv.Cutoffs(), 0U);

  memo_exact::ExactSolver memo{1000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kMemo};
  EXPECT_EQ(memo.Shortest(*n, 15), 6);
}

// 旧規則の最短手順(R*1h の 6 手)を airsqv で数え直すと、R*1h は P*1h の L=8 へそろって延びる。
// 根でも、7 手で詰むどの攻方の手を選んでも延びる。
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
    fresh.Shortest(*n, len);  // 根と同じ捕獲の詰みの地平にそろえる。
    const auto scope = n->DoMoveScoped(m);
    const bool mates = fresh.Within(*n, len - 1).ok;
    EXPECT_EQ(std::find(found.begin(), found.end(), m) != found.end(), mates) << USI::move(m);
  }
}

TEST(MemoExactSolverTest, LineLengthensUnderAirSqCountsSameSquareAlignment) {
  ::TestNode n{"9/9/9/9/8+R/3+B2+B2/6+N+N1/9/8k w r4g4s2n4l18p 2", NodeType::kAndNode};
  memo_exact::ExactSolver memo{1000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kMemo};
  EXPECT_EQ(memo.LineLengthensUnderAirSq(*n, 6), std::optional<bool>{true});

  ::TestNode root{"9/9/9/9/2+R6/3+B2+B2/6+N+N1/9/8k b r4g4s2n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver root_memo{1000000, memo_exact::ExactSolver::Clock::time_point::max(),
                                    memo_exact::Rule::kMemo};
  EXPECT_EQ(root_memo.Shortest(*root, 7), 7);
  EXPECT_EQ(root_memo.LineLengthensUnderAirSq(*root, 7), std::optional<bool>{true});
  EXPECT_EQ(root_memo.Cutoffs(), 0U);
}

// short1000 rank 36 の 6h6i S*5i 6i5i の後。合はどれも T(P)=T(P返却)=4 の無効合で、L(d)-2=2 手より先に
// 捕獲の詰みがある。airsqv の既定の地平は最初の上限までなので、合を無駄合と判定して 2 を返す。
TEST(MemoExactSolverTest, AirSqValidSearchesCaptureMateUpToFirstCap) {
  ::TestNode n{"9/9/3B5/9/9/9/7G1/6+P2/4R3k w Srb3g3s4n4l17p 4", NodeType::kAndNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
  EXPECT_EQ(solver.Shortest(*n, 15), 2);
  EXPECT_FALSE(solver.Exhausted());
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

}  // namespace
}  // namespace komori::search
