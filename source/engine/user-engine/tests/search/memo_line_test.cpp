#include "komori/search/pv/memo_line.hpp"

#include <cstdint>

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori::search {
namespace {

using memo_exact::ExactSolver;

constexpr std::uint64_t kBudget = 1'000'000;

// 手順をたどり、攻方の手がすべて王手で、終端の玉方に合法手が無いか。
bool IsCheckmateLine(Node& n, const MovesFromRoot& line) {
  std::size_t played = 0;
  bool checks = true;
  for (const Move move : line) {
    if (!n.Pos().pseudo_legal(move) || !n.Pos().legal(move)) {
      checks = false;
      break;
    }
    const bool attacker = n.GetNodeType() == NodeType::kOrNode;
    n.DoMove(move);
    ++played;
    if (attacker && !n.Pos().in_check()) {
      checks = false;
      break;
    }
  }
  const bool mated =
      checks && n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check() && MoveList<LEGAL_ALL>(n.Pos()).size() == 0;
  for (; played > 0; --played) {
    n.UndoMove();
  }
  return mated;
}

// v6 unsound rank 2861。返却則の最短 15 手を読み切った探索器から、同じ手数の詰み手順を取り出す。
TEST(MemoLineTest, ExtractsRetSqShortestLineFromSolvedSolver) {
  ::TestNode n{"9/9/9/9/9/+R8/2B+SgG3/4k4/9 b rb2g3s4n4l18p 1", NodeType::kOrNode};
  ExactSolver solver{kBudget, ExactSolver::Clock::time_point::max(), memo_exact::Rule::kRetSq};
  const int len = solver.Shortest(*n, 19);
  ASSERT_EQ(len, 15);

  const auto depth = n->GetDepth();
  const auto line = memo_exact::ExtractRetSqShortestLine(solver, *n, len, kBudget);
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ(line->size(), 15U);
  EXPECT_TRUE(IsCheckmateLine(*n, *line));
  EXPECT_EQ(n->GetDepth(), depth);
}

TEST(MemoLineTest, ReturnsNulloptWhenBudgetRunsOut) {
  ::TestNode n{"9/9/9/9/9/+R8/2B+SgG3/4k4/9 b rb2g3s4n4l18p 1", NodeType::kOrNode};
  ExactSolver solver{kBudget, ExactSolver::Clock::time_point::max(), memo_exact::Rule::kRetSq};
  ASSERT_EQ(solver.Shortest(*n, 19), 15);

  // 読み切った表があっても、玉方の応手を選び直す局面で 1 読みの上限は尽きる。
  const auto depth = n->GetDepth();
  EXPECT_FALSE(memo_exact::ExtractRetSqShortestLine(solver, *n, 15, 1).has_value());
  EXPECT_EQ(n->GetDepth(), depth);
}

}  // namespace
}  // namespace komori::search
