#include "komori/search/expansion/expansion_evaluator.hpp"

#include <gtest/gtest.h>

#include "komori/search/construct/port/pv_construction_session.hpp"
#include "komori/search/expansion/child_results.hpp"
#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
class ExpansionEvaluatorTest : public testing::Test {
 protected:
  ExpansionView<std::greater<>> MakeView() { return {ToSpan(mp_), child_results_}; }

  void Push(std::uint32_t num) {
    for (std::uint32_t i = 0; i < num; ++i) {
      const auto result = komori::tt::SearchResult::MakeFirstVisit(i + 100, i + 200);
      child_results_.SetForInit(i, result, true);
    }
    child_results_.FinalizeInitialization();
  }

  ::TestNode test_node_{"4k4/9/4G4/9/9/9/9/9/9 b P2r2b3g4s4n4l17p 1", NodeType::kOrNode};
  komori::MovePicker mp_{*test_node_};
  komori::search::ChildResults<std::greater<>> child_results_{NodeType::kOrNode, std::greater<>{}};
};
}  // namespace

TEST_F(ExpansionEvaluatorTest, Phi) {
  EXPECT_EQ(Phi(MakeView(), NodeType::kOrNode), komori::kInfinitePnDn);
  Push(3);
  EXPECT_EQ(Phi(MakeView(), NodeType::kOrNode), 102);
}

TEST_F(ExpansionEvaluatorTest, Delta) {
  EXPECT_EQ(Delta(MakeView(), NodeType::kOrNode), 0);
  Push(3);
  EXPECT_EQ(Delta(MakeView(), NodeType::kOrNode), 202 + 2 * kPnDnUnit);
}

TEST_F(ExpansionEvaluatorTest, SecondPhi) {
  EXPECT_EQ(SecondPhi(MakeView(), NodeType::kOrNode), komori::kInfinitePnDn);
  Push(3);
  EXPECT_EQ(SecondPhi(MakeView(), NodeType::kOrNode), 101);
}

TEST_F(ExpansionEvaluatorTest, CalcChildThresholdsUsesSecondPhiPlusStep) {
  Push(3);
  EXPECT_EQ(CalcChildThresholds(MakeView(), NodeType::kOrNode, SearchThresholds{1000, 1000}).thpn, 101 + kPnDnStep);
  // 親のしきい値は超えない。
  EXPECT_EQ(CalcChildThresholds(MakeView(), NodeType::kOrNode, SearchThresholds{100, 1000}).thpn, 100);
}

TEST_F(ExpansionEvaluatorTest, UnknownSearchedLenComesFromBestChild) {
  Push(3);
  child_results_.Update(0, tt::SearchResult::MakeFirstVisit(102, 202, MateLen{7}));

  const auto result = Accumulate(MakeView(), *test_node_);

  ASSERT_FALSE(result.IsFinal());
  EXPECT_EQ(result.Pn(), 102);
  EXPECT_EQ(result.Dn(), 202 + 2 * kPnDnUnit);
  EXPECT_EQ(result.SearchedLen(), MateLen{8});
}

TEST_F(ExpansionEvaluatorTest, AccumulateUnknownAndNodeUsesPhiAndDeltaInNodeOrder) {
  ::TestNode node{"9/+PSSSB+P+P2/r7K/+P+P+P+P+P+P+P+P+P/1NNN5/9/9/9/9 b RBGSNLP3g3l5p 1", NodeType::kAndNode};
  MovePicker mp{*node};
  ASSERT_GE(mp.size(), 2);
  ChildResults<std::less<>> children{NodeType::kAndNode, std::less<>{}};
  children.SetForInit(0, tt::SearchResult::MakeFirstVisit(100, 200, MateLen{7}), true);
  children.SetForInit(1, tt::SearchResult::MakeFirstVisit(110, 210), true);
  children.FinalizeInitialization();

  const auto result = Accumulate(ExpansionView<std::less<>>{ToSpan(mp), children}, *node);
  ASSERT_FALSE(result.IsFinal());
  EXPECT_EQ(result.Pn(), 110 + kPnDnUnit);
  EXPECT_EQ(result.Dn(), 200);
  EXPECT_EQ(result.SearchedLen(), MateLen{8});
}

TEST_F(ExpansionEvaluatorTest, AccumulateEmptyOrNodeIsDisproven) {
  const auto result = Accumulate(MakeView(), *test_node_);
  EXPECT_EQ(result.Pn(), kInfinitePnDn);
  EXPECT_EQ(result.Dn(), 0);
}

TEST_F(ExpansionEvaluatorTest, AndProvenUnusedComesFromDisproofBestChild) {
  ::TestNode node{"9/+PSSSB+P+P2/r7K/+P+P+P+P+P+P+P+P+P/1NNN5/9/9/9/9 b RBGSNLP3g3l5p 1", NodeType::kAndNode};
  MovePicker mp{*node};
  ASSERT_GE(mp.size(), 2);
  ChildResults<std::less<>> child_results{NodeType::kAndNode, std::less<>{}};

  child_results.SetForInit(0, tt::SearchResult::MakeProven(node->OrHand(), MateLen{65}, 3), true);
  child_results.SetForInit(1, tt::SearchResult::MakeProven(node->OrHand(), MateLen{5}, 0), true);
  child_results.FinalizeInitialization();

  const auto result = detail::MakeDisprovenResult(ExpansionView<std::less<>>{ToSpan(mp), child_results}, *node);
  const auto& data = result.GetProvenData();

  EXPECT_EQ(data.len, MateLen{66});
  EXPECT_EQ(data.unused, Count(data.proof_hand - node->OrHand()));
}

TEST_F(ExpansionEvaluatorTest, AccumulateWithLenKeepsTrueDisproofAtFiniteLen) {
  const auto size = static_cast<std::uint32_t>(mp_.size());
  ASSERT_GE(size, 2U);
  for (std::uint32_t i = 0; i < size; ++i) {
    child_results_.SetForInit(i, tt::SearchResult::MakeDisproven(HAND_ZERO), true);
  }
  child_results_.FinalizeInitialization();

  const auto result = AccumulateWithLen(MakeView(), *test_node_, MateLen{9});

  ASSERT_EQ(result.Dn(), 0);
  EXPECT_EQ(result.GetDisprovenData().len, MateLen::MaxLen());
}

TEST_F(ExpansionEvaluatorTest, AccumulateWithLenRelabelsWhenAnyChildDisproofIsBounded) {
  const auto size = static_cast<std::uint32_t>(mp_.size());
  ASSERT_GE(size, 2U);
  for (std::uint32_t i = 0; i < size; ++i) {
    const auto child =
        i == 0 ? tt::SearchResult::MakeDisproven(HAND_ZERO, MateLen{8}) : tt::SearchResult::MakeDisproven(HAND_ZERO);
    child_results_.SetForInit(i, child, true);
  }
  child_results_.FinalizeInitialization();

  const auto result = AccumulateWithLen(MakeView(), *test_node_, MateLen{9});

  ASSERT_EQ(result.Dn(), 0);
  EXPECT_EQ(result.GetDisprovenData().len, MateLen{9});
}

TEST_F(ExpansionEvaluatorTest, AccumulateWithLenBoundsRepetitionWithBoundedChild) {
  const auto size = static_cast<std::uint32_t>(mp_.size());
  ASSERT_GE(size, 2U);
  for (std::uint32_t i = 0; i < size; ++i) {
    const auto child = i == 0 ? tt::SearchResult::MakeDisproven(HAND_ZERO, MateLen{8})
                              : tt::SearchResult::MakeRepetition(HAND_ZERO, test_node_->GetDepth() - 2);
    child_results_.SetForInit(i, child, true);
  }
  child_results_.FinalizeInitialization();

  const auto result = AccumulateWithLen(MakeView(), *test_node_, MateLen{9});

  ASSERT_EQ(result.Dn(), 0);
  ASSERT_TRUE(result.GetDisprovenData().RepetitionStart());
  EXPECT_EQ(result.GetDisprovenData().len, MateLen{9});
}

TEST_F(ExpansionEvaluatorTest, AccumulateWithLenKeepsFullLenDisproofUnchanged) {
  const auto size = static_cast<std::uint32_t>(mp_.size());
  for (std::uint32_t i = 0; i < size; ++i) {
    child_results_.SetForInit(i, tt::SearchResult::MakeDisproven(HAND_ZERO, MateLen{8}), true);
  }
  child_results_.FinalizeInitialization();

  const auto result = AccumulateWithLen(MakeView(), *test_node_, MateLen::MaxLen());

  ASSERT_EQ(result.Dn(), 0);
  EXPECT_EQ(result.GetDisprovenData().len, MateLen::MaxLen());
}

namespace {
tt::SearchResult AccumulateAndWithFirstChildDisproof(const tt::SearchResult& disproof, MateLen len) {
  ::TestNode node{"9/+PSSSB+P+P2/r7K/+P+P+P+P+P+P+P+P+P/1NNN5/9/9/9/9 b RBGSNLP3g3l5p 1", NodeType::kAndNode};
  MovePicker mp{*node};
  EXPECT_GE(mp.size(), 2);
  ChildResults<std::less<>> child_results{NodeType::kAndNode, std::less<>{}};
  child_results.SetForInit(0, disproof, true);
  for (std::uint32_t i = 1; i < mp.size(); ++i) {
    child_results.SetForInit(i, tt::SearchResult::MakeFirstVisit(1, 1), true);
  }
  child_results.FinalizeInitialization();
  return AccumulateWithLen(ExpansionView<std::less<>>{ToSpan(mp), child_results}, *node, len);
}
}  // namespace

TEST(ExpansionEvaluatorAndTest, AccumulateWithLenAndNodeKeepsTrueDisproofAtFiniteLen) {
  const auto result = AccumulateAndWithFirstChildDisproof(tt::SearchResult::MakeDisproven(HAND_ZERO), MateLen{9});

  ASSERT_EQ(result.Dn(), 0);
  EXPECT_EQ(result.GetDisprovenData().len, MateLen::MaxLen());
}

TEST(ExpansionEvaluatorAndTest, AccumulateWithLenAndNodeBoundsRepetitionDisproof) {
  const auto result =
      AccumulateAndWithFirstChildDisproof(tt::SearchResult::MakeRepetition(HAND_ZERO, 2, MateLen{8}), MateLen{9});

  ASSERT_EQ(result.Dn(), 0);
  ASSERT_TRUE(result.GetDisprovenData().RepetitionStart());
  EXPECT_EQ(result.GetDisprovenData().len, MateLen{9});
}

TEST(ExpansionEvaluatorAndTest, AccumulateWithLenAndNodeRelabelsBoundedDisproof) {
  const auto result =
      AccumulateAndWithFirstChildDisproof(tt::SearchResult::MakeDisproven(HAND_ZERO, MateLen{8}), MateLen{9});

  ASSERT_EQ(result.Dn(), 0);
  EXPECT_EQ(result.GetDisprovenData().len, MateLen{9});
}
}  // namespace komori::search
