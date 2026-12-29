#include "komori/search/pv/retsq_dfpn.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <random>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/search/pv/retsq_dfpn_table.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"
#include "komori/tt/transposition_table.hpp"
#include "test_lib.hpp"
#include "usi.h"

namespace komori::search {
namespace {

using memo_exact::ExactSolver;
using memo_exact::RetResp;
using memo_exact::RetSqDfpn;
using memo_exact::RetSqDfpnEntry;
using memo_exact::RetSqDfpnTable;
using Order = RetSqDfpn::Order;

constexpr std::uint64_t kBudget = 1'000'000;
constexpr auto kNoDeadline = RetSqDfpn::Clock::time_point::max();

std::vector<Key> RandomKeys(std::size_t count) {
  std::mt19937_64 rng{1};
  std::vector<Key> keys(count);
  std::generate(keys.begin(), keys.end(), rng);
  return keys;
}

TEST(RetSqDfpnTableTest, ChargesBudgetWhileGrowing) {
  const auto memory = std::make_shared<PvMemoryBudget>();
  {
    RetSqDfpnTable table{memory};
    ASSERT_TRUE(table.Ready());
    EXPECT_EQ(memory->Used(), RetSqDfpnTable::kMinBytes);
    const auto keys = RandomKeys(RetSqDfpnTable::kMinBytes / sizeof(RetSqDfpnEntry));
    for (const Key key : keys) {
      table.FindOrCreate(key).no_len = 3;
    }
    EXPECT_GT(table.Bytes(), RetSqDfpnTable::kMinBytes);
    EXPECT_EQ(memory->Used(), table.Bytes());
    const auto kept = std::count_if(keys.begin(), keys.end(), [&](Key key) {
      const RetSqDfpnEntry* const e = table.Find(key);
      return e != nullptr && e->no_len == 3;
    });
    EXPECT_GT(static_cast<std::size_t>(kept), keys.size() * 95 / 100);
  }
  EXPECT_EQ(memory->Used(), 0U);
}

// 予算に入らないことを、手順構築の予算が尽きた扱いにしない。
TEST(RetSqDfpnTableTest, KeepsCostlyEntriesWhenGrowthIsRefused) {
  const auto memory = std::make_shared<PvMemoryBudget>(2 * RetSqDfpnTable::kMinBytes);
  RetSqDfpnTable table{memory};
  const auto keys = RandomKeys(4 * RetSqDfpnTable::kMinBytes / sizeof(RetSqDfpnEntry));
  constexpr std::size_t kCostly = 100;
  for (std::size_t i = 0; i < keys.size(); ++i) {
    table.FindOrCreate(keys[i]).amount = i < kCostly ? 1000 : 1;
  }
  EXPECT_EQ(table.Bytes(), RetSqDfpnTable::kMinBytes);
  EXPECT_EQ(memory->Used(), RetSqDfpnTable::kMinBytes);
  EXPECT_FALSE(memory->Hit());
  EXPECT_TRUE(std::all_of(keys.begin(), keys.begin() + kCostly, [&](Key key) { return table.Find(key) != nullptr; }));
}

TEST(RetSqDfpnTest, AnswersNothingWithoutTable) {
  const auto memory = std::make_shared<PvMemoryBudget>(RetSqDfpnTable::kMinBytes - 1);
  RetSqDfpn solver{memory};
  EXPECT_EQ(memory->Used(), 0U);
  EXPECT_FALSE(memory->Hit());
  ::TestNode n{"8k/4R1g2/7L1/7N1/9/9/9/9/K8 b - 1", NodeType::kOrNode};
  solver.ResetBudget(kBudget, kNoDeadline);
  EXPECT_FALSE(solver.Within(*n, 3).ok);
  EXPECT_FALSE(solver.Settled());
}

TEST(RetSqDfpnTest, FloorIsNextLengthOfNodeType) {
  using Range = RetSqDfpn::LengthRange;
  EXPECT_EQ(Range{}.Floor(NodeType::kOrNode), 1);
  EXPECT_EQ(Range{}.Floor(NodeType::kAndNode), 0);
  EXPECT_EQ((Range{4, 99}.Floor(NodeType::kOrNode)), 5);
  EXPECT_EQ((Range{5, 99}.Floor(NodeType::kOrNode)), 7);
  EXPECT_EQ((Range{4, 99}.Floor(NodeType::kAndNode)), 6);
  EXPECT_EQ((Range{5, 99}.Floor(NodeType::kAndNode)), 6);
}

struct LengthCase {
  const char* name;
  const char* sfen;
  NodeType type;
  int len;
  bool count_drops{false};
};
std::ostream& operator<<(std::ostream& os, const LengthCase& c) {
  return os << c.sfen;
}

class RetSqDfpnLengthTest : public testing::TestWithParam<LengthCase> {};

TEST_P(RetSqDfpnLengthTest, SettlesFromEitherEnd) {
  const auto& c = GetParam();
  const detail::CountDropsScope count_drops_scope{c.count_drops};
  for (const Order order : {Order::kShortestFirst, Order::kLongestFirst}) {
    ::TestNode n{c.sfen, c.type};
    const auto depth = n->GetDepth();
    RetSqDfpn solver;
    solver.ResetBudget(kBudget, kNoDeadline);
    RetSqDfpn::LengthRange range;
    range.yes = c.len + 6;
    EXPECT_TRUE(solver.Settle(*n, range, order));
    EXPECT_EQ(range.yes, c.len);
    EXPECT_EQ(range.Floor(c.type), c.len);
    EXPECT_EQ(n->GetDepth(), depth);
  }
}

INSTANTIATE_TEST_SUITE_P(
    Cases,
    RetSqDfpnLengthTest,
    testing::Values(
        // short1000 rank 284。返却局面の評価中に、同じ返却局面へ戻る循環が起きる。
        LengthCase{"ReturnCycle", "9/9/6R2/9/9/9/9/9/5+RB1k b b4g4s4n4l18p 1", NodeType::kOrNode, 5},
        // v6 unsound rank 2185 の 1b2b の後。取って返すと長くかかる B*1c は無駄合にならない。
        LengthCase{"KeptDrop", "8+R/7G1/4+B4/8k/9/6R2/9/9/9 w Sb3g3s4n4l18p 2", NodeType::kAndNode, 6},
        // v6 unsound rank 1194。深さ優先では、答えを変えない捕獲の問いが 1 億読みを超えることがある。
        LengthCase{"CaptureQuestion", "9/9/4B2+N1/6ng1/7k1/9/8g/5+R3/8L b rb2g4s2n3l18p 1", NodeType::kOrNode, 13},
        // v6 unsound rank 3236。深さ優先では、返却局面の入れ子が深くなる。
        LengthCase{"DeepReturns", "9/9/9/3R5/6+N2/5B3/3B1k3/4+s1N2/3R5 b 4g3s2n4l18p 1", NodeType::kOrNode, 13},
        LengthCase{"Quiet", "9/9/9/9/9/+R8/2B+SgG3/4k4/9 b rb2g3s4n4l18p 1", NodeType::kOrNode, 15},
        // 打合を全て数える区間。返却則では 1 手と 6 手になる。
        LengthCase{"PlainDropOnly", "9/9/9/9/4BB3/5+R3/8k/9/6S2 b r4g3s4n4l18p 5", NodeType::kOrNode, 5, true},
        LengthCase{"PlainKeptDrop", "8+R/7G1/4+B4/8k/9/6R2/9/9/9 w Sb3g3s4n4l18p 2", NodeType::kAndNode, 8, true}),
    [](const auto& info) { return info.param.name; });

TEST(RetSqDfpnTest, ContinuesFromTableAfterBudgetRunsOut) {
  constexpr const char* kSfen = "9/9/9/9/9/+R8/2B+SgG3/4k4/9 b rb2g3s4n4l18p 1";
  const auto settle = [&](RetSqDfpn& solver, RetSqDfpn::LengthRange& range, std::uint64_t reads) {
    ::TestNode n{kSfen, NodeType::kOrNode};
    solver.ResetBudget(reads, kNoDeadline);
    return solver.Settle(*n, range, Order::kShortestFirst);
  };
  RetSqDfpn once;
  RetSqDfpn::LengthRange once_range;
  ASSERT_TRUE(settle(once, once_range, kBudget));

  RetSqDfpn twice;
  RetSqDfpn::LengthRange range;
  EXPECT_FALSE(settle(twice, range, once.TotalReads() * 2 / 3));
  EXPECT_GT(range.no, 0);
  EXPECT_LT(range.no, once_range.yes);
  EXPECT_TRUE(settle(twice, range, kBudget));
  EXPECT_EQ(range.yes, once_range.yes);
  EXPECT_LT(twice.TotalReads(), once.TotalReads() * 3 / 2);
}

TEST(RetSqDfpnTest, StopCheckEndsRead) {
  ::TestNode n{"9/9/9/9/9/+R8/2B+SgG3/4k4/9 b rb2g3s4n4l18p 1", NodeType::kOrNode};
  RetSqDfpn solver;
  solver.SetStopCheck([](std::uint64_t reads) { return reads >= 3000; });
  solver.ResetBudget(kBudget, kNoDeadline);
  RetSqDfpn::LengthRange range;
  EXPECT_FALSE(solver.Settle(*n, range, Order::kShortestFirst));
  EXPECT_EQ(solver.TotalReads(), 3072U);
}

/// `first` を読む途中では、`later` は途中の局面へ戻る手しか無いので詰まない。`later` から始めれば、戻った先で詰む。
struct PathCase {
  const char* name;
  const char* first;
  int first_cap;
  bool first_mates;
  const char* later;
  int later_cap;
};
std::ostream& operator<<(std::ostream& os, const PathCase& c) {
  return os << c.later;
}

class RetSqDfpnPathTest : public testing::TestWithParam<PathCase> {};

TEST_P(RetSqDfpnPathTest, DoesNotReuseNoMateOfOtherPath) {
  const auto& c = GetParam();
  RetSqDfpn solver;
  for (const auto& [sfen, cap, mate] :
       {std::tuple{c.first, c.first_cap, c.first_mates}, {c.later, c.later_cap, true}}) {
    SCOPED_TRACE(sfen);
    ::TestNode n{sfen, NodeType::kAndNode};
    solver.ResetBudget(kBudget, kNoDeadline);
    EXPECT_EQ(solver.Within(*n, cap).ok, mate);
    EXPECT_TRUE(solver.Settled());
    ExactSolver dfs{kBudget, kNoDeadline};
    EXPECT_EQ(dfs.Within(*n, cap).ok, mate);
    EXPECT_TRUE(dfs.Settled());
  }
}

INSTANTIATE_TEST_SUITE_P(
    Cases,
    RetSqDfpnPathTest,
    testing::Values(PathCase{"Repetition", "9/9/8+r/9/9/9/4SBBg1/8k/7S1 w 2GLrg2s4n3l18p 14", 6, true,
                             "9/9/8+r/9/9/8k/4SBBgL/9/7S1 w Gr2g2s4n3l18p 18", 8},
                    // 合を取って駒を返した局面から、途中の局面へ戻る。
                    PathCase{"ReturnedPiece", "9/4s4/3p1p3/4+R4/9/3+R1k3/2BP5/2G6/1N7 w B2SP3gs3n4l14p 12", 6, false,
                             "9/4s4/3p1p3/9/9/3+R+R4/2BP2+B2/2G3k2/1N7 w 2SP3gs3n4l14p 20", 8}),
    [](const auto& info) { return info.param.name; });

struct ReplyCase {
  const char* name;
  const char* sfen;
  int len;
  const char* longest;
};
std::ostream& operator<<(std::ostream& os, const ReplyCase& c) {
  return os << c.sfen;
}

class RetSqDfpnReplyTest : public testing::TestWithParam<ReplyCase> {
 protected:
  /// 深さ優先の探索器で、応手ごとの値と無駄合の印を定義どおりに求める。
  std::vector<RetResp> ReferenceValues() {
    ExactSolver dfs{kBudget, kNoDeadline};
    std::vector<RetResp> rs;
    EXPECT_TRUE(dfs.CollectReturnValues(*n_, moves_, GetParam().len, rs));
    EXPECT_EQ(memo_exact::ReturnRuleValue(rs), GetParam().len);
    return rs;
  }

  ::TestNode n_{GetParam().sfen, NodeType::kAndNode};
  std::vector<Move> moves_{memo_exact::LegalMovesOrdered(*n_)};
  RetSqDfpn solver_;
};

TEST_P(RetSqDfpnReplyTest, ReturnValuesMatchReference) {
  const int len = GetParam().len;
  const auto expected = ReferenceValues();
  solver_.ResetBudget(kBudget, kNoDeadline);
  std::vector<RetResp> rs;
  ASSERT_TRUE(solver_.CollectReturnValues(*n_, moves_, len, rs));
  EXPECT_EQ(memo_exact::ReturnRuleValue(rs), len);
  ASSERT_EQ(rs.size(), expected.size());
  for (std::size_t i = 0; i < rs.size(); ++i) {
    SCOPED_TRACE(USI::move(rs[i].move));
    EXPECT_EQ(rs[i].move, expected[i].move);
    EXPECT_EQ(std::min(rs[i].L, len + 2), std::min(expected[i].L, len + 2));
    EXPECT_EQ(std::min(rs[i].r, len + 2), std::min(expected[i].r, len + 2));
    if (rs[i].L == len) {
      EXPECT_EQ(rs[i].futile, expected[i].futile);
    }
  }
}

// 最長の応手は、値の証明に使った問いから選ぶ。ほかの応手の正確な手数を求めると、証明より多く読むことがある。
TEST_P(RetSqDfpnReplyTest, ProvesLongestReplyWithoutOtherLengths) {
  const auto& c = GetParam();
  solver_.ResetBudget(kBudget, kNoDeadline);
  ASSERT_TRUE(solver_.Within(*n_, c.len).ok);
  ASSERT_FALSE(solver_.Within(*n_, c.len - 2).ok);
  const auto before = solver_.TotalReads();
  const Move reply = solver_.ProvenLongestReply(*n_, moves_, c.len);
  EXPECT_LT(solver_.TotalReads() - before, 100U);
  EXPECT_EQ(USI::move(reply), c.longest);
  const auto rs = ReferenceValues();
  const auto x = std::find_if(rs.begin(), rs.end(), [reply](const RetResp& r) { return r.move == reply; });
  ASSERT_NE(x, rs.end());
  EXPECT_EQ(x->L, c.len);
  EXPECT_FALSE(x->futile);
}

TEST_P(RetSqDfpnReplyTest, ProvesNoReplyOfUnreadPosition) {
  solver_.ResetBudget(kBudget, kNoDeadline);
  EXPECT_EQ(solver_.ProvenLongestReply(*n_, moves_, GetParam().len), MOVE_NONE);
  EXPECT_EQ(solver_.TotalReads(), 0U);
}

INSTANTIATE_TEST_SUITE_P(
    Cases,
    RetSqDfpnReplyTest,
    testing::Values(ReplyCase{"KingMove", "9/9/9/3B5/2R4k1/5+B3/9/2N3G2/9 w Gr2g4s3n4l18p 12", 8, "2e3d"},
                    ReplyCase{"AdjacentDrop", "6l1l/3+l4S/1p3+P3/k3p2g1/6r1n/+R4B2B/9/2N6/9 w GS2g2s2nl15p 28", 10,
                              "N*9e"},
                    ReplyCase{"AirDrop", "7k1/9/9/6R2/5LRL1/9/9/9/9 w 2Sbs 1", 6, "S*2c"},
                    // 玉方の持駒は歩だけなので、合を取って返さなければ詰み、返せばまた合を打てる。
                    ReplyCase{"OnlyPieceReturned", "8k/6G2/9/9/9/9/9/9/8R w Gp 1", 2, "P*1b"}),
    [](const auto& info) { return info.param.name; });

/// 3 手目の攻方の局面に置いた 1 手詰めの証明の有無で、根の 3 手詰めの有無が変わる局面。▲1二歩には△2一玉しか無い。
class RetSqDfpnKnowledgeTest : public testing::Test {
 protected:
  RetSqDfpnKnowledgeTest() { tt_.Resize(1); }

  void StoreAfterForcedReply(MateLen len) {
    const auto after_drop = n_->DoMoveScoped(make_move_drop(PAWN, SQ_12, BLACK));
    const MovePicker replies{*n_};
    ASSERT_EQ(replies.size(), 1U);
    const auto after_reply = n_->DoMoveScoped(replies.begin()->move);
    tt_.Store(*n_, tt::SearchResult::MakeProven(n_->OrHand(), len, 0));
  }
  bool MatesIn3(bool use_knowledge) {
    RetSqDfpn solver;
    if (use_knowledge) {
      solver.UseKnowledge(tt_, nullptr);
    }
    solver.ResetBudget(kBudget, kNoDeadline);
    const bool mate = solver.Within(*n_, 3).ok;
    EXPECT_TRUE(solver.Settled());
    return mate;
  }

  tt::TranspositionTable tt_;
  ::TestNode n_{"8k/9/7G1/9/9/9/9/9/9 b P2r2b3g4s4n4l17p 1", NodeType::kOrNode};
};

TEST_F(RetSqDfpnKnowledgeTest, UsesProofOfShortEnoughMate) {
  StoreAfterForcedReply(MateLen{3});
  EXPECT_FALSE(MatesIn3(true));
  StoreAfterForcedReply(MateLen{1});
  EXPECT_FALSE(MatesIn3(false));
  EXPECT_TRUE(MatesIn3(true));
  // メモ定義で縮めた証明が混ざると、証明の手数は実際に指す手数より短いことがある。
  tt_.MarkMemoDefinitionProofs();
  EXPECT_FALSE(MatesIn3(true));
}

TEST(RetSqDfpnTest, UsesDisproof) {
  ::TestNode n{"8k/4R1g2/7L1/7N1/9/9/9/9/K8 b - 1", NodeType::kOrNode};
  tt::TranspositionTable tt;
  tt.Resize(1);
  RetSqDfpn solver;
  solver.UseKnowledge(tt, nullptr);
  solver.ResetBudget(kBudget, kNoDeadline);
  EXPECT_TRUE(solver.Within(*n, 3).ok);

  for (const Move m : memo_exact::LegalMovesOrdered(*n)) {
    const auto scope = n->DoMoveScoped(m);
    tt.Store(*n, tt::SearchResult::MakeDisproven(n->OrHand()));
  }
  RetSqDfpn told;
  told.UseKnowledge(tt, nullptr);
  told.ResetBudget(kBudget, kNoDeadline);
  EXPECT_FALSE(told.Within(*n, 3).ok);
  EXPECT_TRUE(told.Settled());
}

}  // namespace
}  // namespace komori::search
