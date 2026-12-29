#include "komori/search/pv/memo_line.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>

#include <gtest/gtest.h>

#include "komori/shogi/hands.hpp"
#include "komori/shogi/move_picker.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

using memo_exact::ExactSolver;
using memo_exact::RetSqDfpn;

constexpr std::uint64_t kBudget = 1'000'000;
constexpr auto kNoDeadline = ExactSolver::Clock::time_point::max();

template <typename Solver>
Solver MakeSolver() {
  if constexpr (std::is_same_v<Solver, ExactSolver>) {
    return Solver{kBudget, kNoDeadline};
  } else {
    return Solver{};
  }
}

/// 最短の手数。`cap` 手以内に詰まなければ -1。
int Shortest(ExactSolver& solver, Node& n, int cap) {
  return solver.Shortest(n, cap);
}
int Shortest(RetSqDfpn& solver, Node& n, int cap) {
  solver.ResetBudget(kBudget, kNoDeadline);
  RetSqDfpn::LengthRange range;
  range.yes = cap + 2;
  solver.Settle(n, range, RetSqDfpn::Order::kShortestFirst);
  return range.yes <= cap ? range.yes : -1;
}

/// 手順の取り出しに使える探索器のどちらでも、同じ性質を確かめる。
template <typename Solver>
class MemoLineTest : public testing::Test {
 protected:
  Solver solver_{MakeSolver<Solver>()};
};

struct SolverName {
  template <typename Solver>
  static std::string GetName(int /*index*/) {
    return std::is_same_v<Solver, ExactSolver> ? "Dfs" : "Dfpn";
  }
};
using Solvers = testing::Types<ExactSolver, RetSqDfpn>;
TYPED_TEST_SUITE(MemoLineTest, Solvers, SolverName);

// 手順をたどり、攻方の手がすべて王手で、終端の玉方に無駄合しか無いか。
bool IsMateLine(Node& n, const MovesFromRoot& line) {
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
  const bool mated = checks && n.GetNodeType() == NodeType::kAndNode && n.Pos().in_check() &&
                     MakeSolver<ExactSolver>().Within(n, 0).ok;
  for (; played > 0; --played) {
    n.UndoMove();
  }
  return mated;
}

// 手順の終端で余る攻方の持駒の数。
int UnusedAfter(Node& n, const MovesFromRoot& line) {
  for (const Move move : line) {
    n.DoMove(move);
  }
  const int unused = static_cast<int>(Count(n.OrHand()));
  for (std::size_t i = 0; i < line.size(); ++i) {
    n.UndoMove();
  }
  return unused;
}

// v6 unsound rank 2861。返却則の最短 15 手を読み切った探索器から、同じ手数の詰み手順を取り出す。
constexpr const char* kMateIn15 = "9/9/9/9/9/+R8/2B+SgG3/4k4/9 b rb2g3s4n4l18p 1";

TYPED_TEST(MemoLineTest, ExtractsShortestLineFromSolvedSolver) {
  auto& solver = this->solver_;
  ::TestNode n{kMateIn15, NodeType::kOrNode};
  ASSERT_EQ(Shortest(solver, *n, 19), 15);

  const auto depth = n->GetDepth();
  const auto line = memo_exact::ExtractRetSqShortestLine(solver, *n, 15, kBudget, kNoDeadline);
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ(line->size(), 15U);
  EXPECT_TRUE(IsMateLine(*n, *line));
  EXPECT_EQ(n->GetDepth(), depth);
}

TYPED_TEST(MemoLineTest, ReturnsNulloptWhenBudgetRunsOut) {
  auto& solver = this->solver_;
  ::TestNode n{kMateIn15, NodeType::kOrNode};
  ASSERT_EQ(Shortest(solver, *n, 19), 15);

  // 読み切った表があっても、玉方の応手を選び直す局面で 1 読みの上限は尽きる。
  const auto depth = n->GetDepth();
  EXPECT_FALSE(memo_exact::ExtractRetSqShortestLine(solver, *n, 15, 1, kNoDeadline).has_value());
  EXPECT_EQ(n->GetDepth(), depth);
}

TYPED_TEST(MemoLineTest, StopsExtractionAtDeadline) {
  auto& solver = this->solver_;
  ::TestNode n{kMateIn15, NodeType::kOrNode};
  const auto depth = n->GetDepth();
  // 探索器は時計を数千読みごとに見るので、まだ読んでいない根から取り出す。
  EXPECT_FALSE(
      memo_exact::ExtractRetSqShortestLine(solver, *n, 15, kBudget, ExactSolver::Clock::time_point{}).has_value());
  EXPECT_TRUE(solver.Exhausted());
  EXPECT_LT(solver.TotalReads(), 5000U);
  EXPECT_EQ(n->GetDepth(), depth);

  EXPECT_TRUE(memo_exact::ExtractRetSqShortestLine(solver, *n, 15, kBudget, kNoDeadline).has_value());
}

// v6 default の11手詰。5h6i 7g6h で銀を取ると1枚余る。玉方が最後に 5h5g と逃げる手順は、同じ手数で余らない。
TYPED_TEST(MemoLineTest, FindsZeroUnusedLineOfSameLength) {
  auto& solver = this->solver_;
  ::TestNode n{"9/9/9/9/9/9/2+B6/3s2+P2/1g2k1S2 b RSrb3gs4n4l17p 1", NodeType::kOrNode};
  ASSERT_EQ(Shortest(solver, *n, 11), 11);
  const auto depth = n->GetDepth();
  const auto line = memo_exact::FindRetSqZeroUnusedLine(solver, *n, 11, kBudget, kNoDeadline);
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ(line->size(), 11U);
  EXPECT_TRUE(IsMateLine(*n, *line));
  EXPECT_EQ(UnusedAfter(*n, *line), 0);

  EXPECT_FALSE(memo_exact::FindRetSqZeroUnusedLine(solver, *n, 11, 1, kNoDeadline).has_value());
  EXPECT_TRUE(solver.Exhausted());
  EXPECT_EQ(n->GetDepth(), depth);
}

// 5手詰。初手 1i2h からは必ず駒が余り、余らない手順は P*1h から始まる。
TYPED_TEST(MemoLineTest, FindsZeroUnusedLineThroughOtherRootMove) {
  auto& solver = this->solver_;
  ::TestNode n{"9/9/9/9/5R3/9/8k/9/6S1B b BGPr3g3s4n4l17p 1", NodeType::kOrNode};
  ASSERT_EQ(Shortest(solver, *n, 5), 5);
  const auto line = memo_exact::FindRetSqZeroUnusedLine(solver, *n, 5, kBudget, kNoDeadline);
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ((*line)[0], make_move_drop(PAWN, SQ_18, BLACK));
  EXPECT_TRUE(IsMateLine(*n, *line));
  EXPECT_EQ(UnusedAfter(*n, *line), 0);
}

// v6 unsound の7手詰。最短手順はどれも駒が余るので、読み切っても手順を返さない。
TYPED_TEST(MemoLineTest, ReturnsNulloptWhenEveryShortestLineKeepsHand) {
  auto& solver = this->solver_;
  ::TestNode n{"2S1k4/1Rg2p3/3s1P3/4+BB3/9/9/9/9/9 b r3g2s4n4l16p 1", NodeType::kOrNode};
  ASSERT_EQ(Shortest(solver, *n, 7), 7);
  EXPECT_FALSE(memo_exact::FindRetSqZeroUnusedLine(solver, *n, 7, kBudget, kNoDeadline).has_value());
  EXPECT_TRUE(solver.Settled());
}

// 左右対称な根では、根の手の一覧(MovePicker)が対称な応手の片側を除く。一覧に無い応手から始まる手順は採れない。
TYPED_TEST(MemoLineTest, ZeroUnusedLineStartsWithListedReplyAtSymmetricRoot) {
  auto& solver = this->solver_;
  ::TestNode n{"9/4k4/3G1G3/+B3R3+B/9/1L5L1/9/4n4/9 w 2Gr4s3n2l18p 1", NodeType::kAndNode};
  ASSERT_EQ(Shortest(solver, *n, 4), 4);
  const auto line = memo_exact::FindRetSqZeroUnusedLine(solver, *n, 4, kBudget, kNoDeadline);
  ASSERT_TRUE(line.has_value());
  EXPECT_TRUE(IsMateLine(*n, *line));
  EXPECT_EQ(UnusedAfter(*n, *line), 0);
  const MovePicker listed{*n};
  EXPECT_TRUE(std::any_of(listed.begin(), listed.end(), [&](const ExtMove& m) { return m.move == (*line)[0]; }));
}

// 取り出しで足した経路の局面を残すと、経路に依る詰みの記録を使えず、同じ問いを読み直す。
TEST(MemoLineDfsTest, ExtractionLeavesNoPathInSolver) {
  auto solver = MakeSolver<ExactSolver>();
  ::TestNode n{kMateIn15, NodeType::kOrNode};
  ASSERT_EQ(solver.Shortest(*n, 15), 15);
  ASSERT_TRUE(memo_exact::ExtractRetSqShortestLine(solver, *n, 15, kBudget, kNoDeadline).has_value());
  const auto reads = solver.TotalReads();
  EXPECT_TRUE(solver.Within(*n, 15).ok);
  EXPECT_EQ(solver.TotalReads(), reads + 1);
}

/// 最短手数を決めずに、ある手数以内に詰むとだけ示した根から手順を取り出す。
class BoundLineTest : public testing::Test {
 protected:
  // 最短 13 手。19 手に届く手順のうち見つかるのは、玉方が合を打つものだけである。
  static constexpr const char* kMateIn13 = "3+R5/5kgp1/5psP+B/7R1/3N5/9/9/9/9 b b3g3s3n4l15p 1";
  /// 短く詰むことをほとんど問わない上限。示した手数の手順になる。
  static constexpr memo_exact::BoundLineLimits kKeepsLength{20'000, 200, 1};

  /// `cap` 手以内の詰みを示し、その手数を返す。詰まなければ -1。
  int Show(Node& n, int cap) {
    solver_.ResetBudget(kBudget, kNoDeadline);
    const auto r = solver_.Within(n, cap);
    return r.ok ? r.len : -1;
  }

  RetSqDfpn solver_;
};

TEST_F(BoundLineTest, ExtractsLineOfShownLength) {
  ::TestNode n{kMateIn13, NodeType::kOrNode};
  ASSERT_EQ(Show(*n, 19), 19);
  const auto line = memo_exact::ExtractRetSqBoundLine(solver_, *n, 19, kNoDeadline, kKeepsLength);
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ(line->size(), 19U);
  EXPECT_TRUE(IsMateLine(*n, *line));
}

TEST_F(BoundLineTest, ReachesShortestLineIfReadsSuffice) {
  ::TestNode n{kMateIn13, NodeType::kOrNode};
  ASSERT_EQ(Show(*n, 19), 19);
  const auto line = memo_exact::ExtractRetSqBoundLine(solver_, *n, 19, kNoDeadline);
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ(line->size(), 13U);
  EXPECT_TRUE(IsMateLine(*n, *line));
}

// 7 手詰。どの応手も 13 手に届かない局面で短く詰むかを問い直さなければ、手順は見つからない。
TEST_F(BoundLineTest, FollowsShorterLengthShownWhileExtracting) {
  ::TestNode n{"3R5/5gk2/5p1P1/9/1R4N2/9/9/9/9 b BGb2g4s3n4l16p 1", NodeType::kOrNode};
  ASSERT_EQ(Show(*n, 13), 13);
  const auto line = memo_exact::ExtractRetSqBoundLine(solver_, *n, 13, kNoDeadline, kKeepsLength);
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ(line->size(), 7U);
  EXPECT_TRUE(IsMateLine(*n, *line));
}

// 読みの合計の上限と期限のどちらで止まっても、局面を戻して終わる。期限で止まった後に、残りの応手を読み続けない。
TEST_F(BoundLineTest, GivesUpAtReadLimitAndDeadline) {
  ::TestNode n{kMateIn13, NodeType::kOrNode};
  ASSERT_EQ(Show(*n, 19), 19);
  const auto depth = n->GetDepth();
  EXPECT_FALSE(memo_exact::ExtractRetSqBoundLine(solver_, *n, 19, kNoDeadline, {50, 200, 1}).has_value());
  EXPECT_EQ(n->GetDepth(), depth);

  const auto reads = solver_.TotalReads();
  EXPECT_FALSE(memo_exact::ExtractRetSqBoundLine(solver_, *n, 19, RetSqDfpn::Clock::time_point{}).has_value());
  EXPECT_EQ(n->GetDepth(), depth);
  EXPECT_LE(solver_.TotalReads() - reads, 1'024U);
}

}  // namespace
}  // namespace komori::search
