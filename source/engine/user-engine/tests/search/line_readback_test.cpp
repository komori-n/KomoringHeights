#include "komori/search/pv/line_readback.hpp"

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>

#include <gtest/gtest.h>

#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"
#include "komori/tt/transposition_table.hpp"
#include "test_lib.hpp"
#include "usi.h"

namespace komori::search {
namespace {

using memo_exact::ExactSolver;
using memo_exact::LineReadback;
using memo_exact::LineReadbackLimits;

class LineReadbackTest : public testing::Test {
 protected:
  LineReadbackTest() { tt_.Resize(1); }

  static MovesFromRoot MakeLine(::TestNode& n, std::initializer_list<const char*> usi) {
    MovesFromRoot line;
    for (const char* move : usi) {
      line.Push(USI::to_move(n.Pos(), move));
      n->DoMove(line.back());
    }
    for (std::size_t i = 0; i < line.size(); ++i) {
      n->UndoMove();
    }
    return line;
  }

  /// `usi` を読み戻した手順。縮まらなければ nullopt。
  std::optional<MovesFromRoot> Shorten(::TestNode& n,
                                       std::initializer_list<const char*> usi,
                                       const LineReadbackLimits& limits = {},
                                       bool stop = false) {
    const MovesFromRoot line = MakeLine(n, usi);
    EXPECT_TRUE(ValidatePvSuffix(*n, line, nullptr));
    const auto sfen = n.Pos().sfen();
    LineReadback readback{*n, tt_, nullptr, [stop] { return stop; }, limits};
    const auto shorter = readback.Shorten(line);
    EXPECT_EQ(n.Pos().sfen(), sfen);
    if (shorter) {
      std::string error;
      EXPECT_TRUE(ValidatePvSuffix(*n, *shorter, &error)) << error;
      EXPECT_TRUE(IsStrictPvTerminal(*n, *shorter));
    }
    reads_ = readback.TotalReads();
    return shorter;
  }

  /// 最短の `len` 手で詰む木の各局面に、最短より 4 手長い証明を置く。
  void StoreLongProofs(Node& n, int len) {
    tt_.Store(n, tt::SearchResult::MakeProven(n.OrHand(), MateLen{static_cast<std::uint32_t>(len + 4)}, 0));
    for (const Move move : memo_exact::LegalMovesOrdered(n)) {
      const bool attack = n.GetNodeType() == NodeType::kOrNode;
      const auto scope = n.DoMoveScoped(move);
      if (const int rest = exact_.Shortest(n, len - 1); rest >= 0) {
        StoreLongProofs(n, rest);
        if (attack) {
          return;
        }
      }
    }
  }

  // 最短 9 手。1c2c+ の後は 2a3a が最善で、2a1a なら次の B*3c で詰む。
  ::TestNode bare_king_{"7k1/9/8R/9/9/9/9/9/K8 b B 1", NodeType::kOrNode};
  // 最短 15 手。6g5g の後は 5h4i が最善で、5h6i なら 5 手で詰む。
  ::TestNode mate_in_15_{"9/9/9/9/9/+R8/2B+SgG3/4k4/9 b rb2g3s4n4l18p 1", NodeType::kOrNode};
  tt::TranspositionTable tt_;
  ExactSolver exact_{1'000'000, ExactSolver::Clock::time_point::max()};
  std::uint64_t reads_{0};
};

TEST_F(LineReadbackTest, RemovesDetour) {
  const auto shorter =
      Shorten(bare_king_, {"1c2c+", "2a3a", "2c3c", "3a4a", "B*6c", "4a5a", "3c5c", "5a6a", "5c5b", "6a7a", "6c7b+"});
  ASSERT_TRUE(shorter.has_value());
  EXPECT_EQ(shorter->size(), 9U);
}

TEST_F(LineReadbackTest, RemovesFutileInterposition) {
  const auto shorter = Shorten(mate_in_15_, {"6g5g", "5h4i", "G*4h", "4i3i", "9f3f", "3i2h", "4h3h", "2h1i", "7g5e",
                                             "P*3g", "5e3g", "P*2h", "3g2h", "1i1h", "3f2g", "1h2i", "2h7c+"});
  ASSERT_TRUE(shorter.has_value());
  EXPECT_EQ(shorter->size(), 15U);
}

TEST_F(LineReadbackTest, KeepsShortestLine) {
  EXPECT_FALSE(
      Shorten(bare_king_, {"1c2c+", "2a3a", "B*5c", "3a4a", "2c4c", "4a5a", "4c4b", "5a6a", "5c6b+"}).has_value());
}

// 2a1a の後は 1 手で詰むので、そこから先だけを縮めると、全体が真の最短より短い 3 手になる。
TEST_F(LineReadbackTest, ReturnsNothingShorterThanShortestAfterDefenderErrs) {
  EXPECT_FALSE(Shorten(bare_king_, {"1c2c+", "2a1a", "B*2b", "1a2a", "2b1c+", "2a1a", "1c1b"}).has_value());

  const auto shorter = Shorten(bare_king_, {"1c2c+", "2a1a", "2c1c", "1a2a", "B*5d", "2a3a", "1c3c", "3a4a", "5d6c+",
                                            "4a5a", "3c5c", "5a6a", "5c6b"});
  ASSERT_TRUE(shorter.has_value());
  EXPECT_EQ(shorter->size(), 9U);
  EXPECT_EQ(USI::move((*shorter)[1]), "2a3a");
}

// 1 つの問いに使える読みでは 5h4i の詰みを読み切れなくても、TT の証明をたどれば、短い問いに分けて示せる。
TEST_F(LineReadbackTest, SplitsLongQuestionAlongProofs) {
  const auto line = {"6g5g", "5h6i", "G*5i", "6i7h", "5i6h", "7h7i", "9f9i", "G*8i", "6h6i", "7i6i",
                     "9i8i", "R*7i", "G*6h", "6i5i", "8i7i", "B*6i", "R*5h", "5i4i", "7i6i"};
  LineReadbackLimits limits;
  limits.detour = limits.near_detour = limits.whole = limits.attack = limits.replies = 200;
  EXPECT_FALSE(Shorten(mate_in_15_, line, limits).has_value());

  StoreLongProofs(*mate_in_15_, 15);
  const auto shorter = Shorten(mate_in_15_, line, limits);
  ASSERT_TRUE(shorter.has_value());
  EXPECT_EQ(shorter->size(), 15U);
}

// 打合の先が長くかかっても、返却則で無駄合なら応手に数えない。
TEST_F(LineReadbackTest, AsksWholePositionWhenInterpositionLastsLonger) {
  ::TestNode n{"8+R/7sG/4+B4/8k/9/6R2/9/9/9 b b3g3s4n4l18p 1", NodeType::kOrNode};
  LineReadbackLimits limits;
  limits.whole = limits.detour = 1;  // 終わりの 3 手より手前は、応手ごとに分けないと決まらない。
  limits.near_len = 3;
  const auto line = {"1b2b", "G*1c", "S*2c", "1d2e", "5c2f", "2e2d", "1a1c", "2d1c", "G*1d"};
  const auto shorter = Shorten(n, line, limits);
  ASSERT_TRUE(shorter.has_value());
  EXPECT_EQ(shorter->size(), 7U);

  // 打合を全て数えれば、この 9 手が最短である。
  const detail::CountDropsScope count_drops_scope{true};
  EXPECT_FALSE(Shorten(n, line, limits).has_value());
}

// 読みが尽きて上界が緩いと、初めに替えた手順は真の最短より短いことがある(この例では 7 手)。
TEST_F(LineReadbackTest, ReadsBackReplacedLineAgain) {
  ::TestNode n{"9/9/9/6+B2/2R3S2/5g3/6k2/6B2/4+Rg3 b 2g3s4n4l18p 1", NodeType::kOrNode};
  const auto line = {"3e4f", "3g3h", "7e7h", "3h2i", "5i4i", "S*3i", "4i3i",
                     "2i3i", "G*4i", "3i4i", "3d1f", "4i3i", "1f3h"};
  // 玉方の局面の証明は、最短より 2 手長い。
  std::size_t played = 0;
  for (const char* move : line) {
    n->DoMove(USI::to_move(n.Pos(), move));
    ++played;
    if (n->GetNodeType() == NodeType::kAndNode) {
      const auto len = static_cast<std::uint32_t>(exact_.Shortest(*n, 15));
      tt_.Store(*n, tt::SearchResult::MakeProven(n->OrHand(), MateLen{len + 2}, 0));
    }
  }
  for (; played > 0; --played) {
    n->UndoMove();
  }
  LineReadbackLimits limits;
  limits.near_len = 0;
  limits.detour = limits.whole = limits.attack = limits.replies = 1;
  const auto shorter = Shorten(n, line, limits);
  ASSERT_TRUE(shorter.has_value());
  EXPECT_EQ(shorter->size(), 9U);
}

// 替えた手順の手数が根の上界と同じなら、読み戻し直す途中で読みが尽きても、その手順を返す。
TEST_F(LineReadbackTest, KeepsReplacedLineWhenReadsRunOut) {
  const auto line = {"1c2c+", "2a3a", "2c3c", "3a4a", "B*6c", "4a5a", "3c5c", "5a6a", "5c5b", "6a7a", "6c7b+"};
  ASSERT_TRUE(Shorten(bare_king_, line).has_value());
  LineReadbackLimits limits;
  limits.total = reads_ - 1;
  const auto shorter = Shorten(bare_king_, line, limits);
  ASSERT_TRUE(shorter.has_value());
  EXPECT_EQ(shorter->size(), 9U);
}

TEST_F(LineReadbackTest, StopsAtReadLimitOrRequest) {
  const auto line = {"6g5g", "5h4i", "G*4h", "4i3i", "9f3f", "3i2h", "4h3h", "2h1i", "7g5e",
                     "P*3g", "5e3g", "P*2h", "3g2h", "1i1h", "3f2g", "1h2i", "2h7c+"};
  LineReadbackLimits limits;
  limits.total = 100;
  EXPECT_FALSE(Shorten(mate_in_15_, line, limits).has_value());
  EXPECT_LE(reads_, limits.total + 1);
  EXPECT_FALSE(Shorten(mate_in_15_, line, {}, true).has_value());
  EXPECT_EQ(reads_, 1024U);

  // 遠い局面の上限は、1 つの上界を問う途中でも守る。
  limits = {};
  limits.far_len = 9;
  EXPECT_TRUE(Shorten(mate_in_15_, line, limits).has_value());
  limits.far_bound = 1;
  EXPECT_FALSE(Shorten(mate_in_15_, line, limits).has_value());
}

}  // namespace
}  // namespace komori::search
