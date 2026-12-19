#include "komori/search/pv/memo_exact_solver.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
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

// v6 unsound rank 2185 の 1b2b の後。玉の隣の B*1c に攻方は取らずに S*1e と打つ。取って返すと逃げる手より
// 長くかかるので、返却則では B*1c を残して 6 手になる(airsqv は 4 手)。
TEST(MemoExactSolverTest, RetSqKeepsDropWhoseReturnedPositionIsLonger) {
  ::TestNode n{"8+R/7G1/4+B4/8k/9/6R2/9/9/9 w Sb3g3s4n4l18p 2", NodeType::kAndNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kRetSq};
  EXPECT_EQ(solver.Shortest(*n, 9), 6);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// short1000 rank 284。返却局面の評価中に同じ返却局面と cap へ戻る循環が起きる。循環を「その道では詰まない」と
// して読み切り、5 手を返す。
TEST(MemoExactSolverTest, RetSqTreatsReturnedPositionCycleAsNoMate) {
  ::TestNode n{"9/9/6R2/9/9/9/9/9/5+RB1k b b4g4s4n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kRetSq};
  EXPECT_EQ(solver.Shortest(*n, 9), 5);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// v6 unsound rank 2201。合以外の応手がある cap 0 の玉方の局面で子も読むと、15 手の詰みを見つける前に 100 万読みを
// 超える(約 117 万読み)。子を読まなければ約 75 万読みで読み切る。
TEST(MemoExactSolverTest, RetSqRootReadSkipsChildOfCapZeroNonDropReply) {
  ::TestNode n{"9/9/9/9/9/8R/3Rg4/5k3/5N1G1 b G2bg4s3n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kRetSq};
  EXPECT_EQ(solver.Shortest(*n, 19), 15);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// v6 unsound rank 3733。攻方の cap 1 の局面で王手の子(玉方、cap 0)を 1 つずつ読むと、13 手の詰みを見つける前に
// 100 万読みを超える(約 134 万読み)。合以外の応手がある子を読まなければ約 30 万読みで読み切る。
TEST(MemoExactSolverTest, RetSqRootReadSkipsCapZeroChildrenOfCapOneAttack) {
  ::TestNode n{"9/9/9/9/2+N+N5/3gkg3/4gR3/5B3/6+R2 b bg4s2n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kRetSq};
  EXPECT_EQ(solver.Shortest(*n, 15), 13);
  EXPECT_FALSE(solver.Exhausted());
  EXPECT_EQ(solver.Cutoffs(), 0U);
}

// v6 unsound rank 3236。玉方の局面の値を cap 以下かで問うとき、合の L を cap + 2 まで読むと、合を取った後の返却局面が
// 同じ cap で現れ、攻方が歩を増やしながら入れ子が上限を超える。800 万読みでも尽きたが、空中の合のほかを cap
// までで打ち切れば約 19 万読みで 13 手を読み切る。
TEST(MemoExactSolverTest, RetSqRootReadStopsGroundReplyAtCap) {
  ::TestNode n{"9/9/9/3R5/6+N2/5B3/3B1k3/4+s1N2/3R5 b 4g3s2n4l18p 1", NodeType::kOrNode};
  memo_exact::ExactSolver solver{1000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kRetSq};
  EXPECT_EQ(solver.Shortest(*n, 29), 13);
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

// kNoDrop は合をすべて無駄合とみなすので、airsqv より長くならない。枝刈りに使っても airsqv の手数は変わらない。
TEST(MemoExactSolverTest, NoDropBoundKeepsAirSqValidLength) {
  struct Case {
    const char* sfen;
    NodeType type;
  };
  for (const auto& c : {
           Case{"9/9/9/9/8+R/3+B2+B2/6+N+N1/9/8k w r4g4s2n4l18p 2", NodeType::kAndNode},
           Case{"9/9/9/9/2+R6/3+B2+B2/6+N+N1/9/8k b r4g4s2n4l18p 1", NodeType::kOrNode},
           Case{"7k1/9/9/6R2/5LRL1/9/9/9/9 w SSsb 1", NodeType::kAndNode},
           Case{"9/9/3B5/9/9/9/7G1/6+P2/4R3k w Srb3g3s4n4l17p 4", NodeType::kAndNode},
           Case{"8k/4R1g2/7L1/7N1/9/9/9/9/K8 b - 1", NodeType::kOrNode},
       }) {
    ::TestNode n{c.sfen, c.type};
    memo_exact::ExactSolver airsqv{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
    const int len = airsqv.Shortest(*n, 15);
    ASSERT_GE(len, 0) << c.sfen;

    memo_exact::ExactSolver no_drop{1000000, memo_exact::ExactSolver::Clock::time_point::max(),
                                    memo_exact::Rule::kNoDrop};
    const int lower = no_drop.Shortest(*n, 15);
    EXPECT_GE(lower, 0) << c.sfen;
    EXPECT_LE(lower, len) << c.sfen;

    memo_exact::ExactSolver bound{1000000, memo_exact::ExactSolver::Clock::time_point::max(),
                                  memo_exact::Rule::kNoDrop};
    memo_exact::ExactSolver pruned{1000000, memo_exact::ExactSolver::Clock::time_point::max()};
    pruned.SetNoDropBound(&bound);
    EXPECT_EQ(pruned.Shortest(*n, 15), len) << c.sfen;
    EXPECT_FALSE(pruned.Exhausted()) << c.sfen;
  }
}

// v6-default r541 の根。airsqv だけでは 13 手以内に詰まないことを読み切れない(64 MiB の表は約 230 万読みで尽きる)。
TEST(MemoExactSolverTest, NoDropBoundProvesNoShorterAirSqMate) {
  ::TestNode n{"7nl/4s4/4+B3p/6k2/5N3/5P1P1/9/9/9 b GSP2rb3g2s2n3l14p 1", NodeType::kOrNode};
  memo_exact::ExactSolver plain{100000, memo_exact::ExactSolver::Clock::time_point::max()};
  plain.Within(*n, 13);
  EXPECT_TRUE(plain.Exhausted());

  memo_exact::ExactSolver bound{3000000, memo_exact::ExactSolver::Clock::time_point::max(), memo_exact::Rule::kNoDrop};
  memo_exact::ExactSolver pruned{100000, memo_exact::ExactSolver::Clock::time_point::max()};
  pruned.SetNoDropBound(&bound);
  EXPECT_FALSE(pruned.Within(*n, 13).ok);
  EXPECT_FALSE(pruned.Exhausted());
  EXPECT_FALSE(bound.Exhausted());
  EXPECT_EQ(pruned.Cutoffs(), 0U);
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
