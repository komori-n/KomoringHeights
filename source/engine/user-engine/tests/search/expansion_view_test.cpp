#include "komori/search/expansion/expansion_view.hpp"

#include <bitset>

#include <gtest/gtest.h>

#include "komori/search/expansion/child_results.hpp"
#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
class ExpansionViewTest : public testing::Test {
 protected:
  ExpansionView<std::greater<>> MakeView() { return ExpansionView<std::greater<>>{ToSpan(mp_), child_results_}; }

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

TEST_F(ExpansionViewTest, Operator) {
  Push(3);
  mp_[1].value = 42;
  ExpansionView view = MakeView();
  EXPECT_EQ(view[1].first, mp_[1].move);
  EXPECT_EQ(view.GetMove(1), mp_[1].move);
  EXPECT_EQ(view.GetExtMove(1).move, mp_[1].move);
  EXPECT_EQ(view.GetExtMove(1).value, mp_[1].value);
  EXPECT_EQ(view[1].second.Pn(), 101);
  EXPECT_EQ(view.GetResult(1).Pn(), 101);
}

TEST_F(ExpansionViewTest, IteratesInOrder) {
  Push(3);
  std::uint32_t i = 0;
  for (const auto& [move, result] : MakeView()) {
    EXPECT_EQ(move, mp_[2 - i].move);
    EXPECT_EQ(result.Pn(), 102 - i);
    ++i;
  }
}

TEST_F(ExpansionViewTest, GetOrderIndex) {
  Push(3);
  const ExpansionView view = MakeView();
  const auto first = view.GetOrderIndex(mp_[2].move);
  const auto middle = view.GetOrderIndex(mp_[1].move);
  const auto last = view.GetOrderIndex(mp_[0].move);

  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, 0U);
  ASSERT_TRUE(middle.has_value());
  EXPECT_EQ(*middle, 1U);
  ASSERT_TRUE(last.has_value());
  EXPECT_EQ(*last, 2U);
  EXPECT_FALSE(view.GetOrderIndex(MOVE_NONE).has_value());
}

TEST_F(ExpansionViewTest, ExpandedChildIdentitySurvivesReorderingAndReactivation) {
  Push(3);
  const auto view = MakeView();
  const Move expanded_move = view.GetMove(0);
  const auto expanded_raw = view.Results().RawIndex(0);
  std::bitset<kMaxMovesPerNode> expanded;
  expanded[expanded_raw] = true;
  child_results_.Deactivate(expanded_raw);
  EXPECT_NE(view.GetMove(0), expanded_move);
  for (std::uint32_t i = 0; i < view.Size(); ++i) {
    EXPECT_FALSE(expanded[view.Results().RawIndex(i)]);
  }
  child_results_.Activate(expanded_raw);
  const auto index = view.GetOrderIndex(expanded_move);
  ASSERT_TRUE(index);
  EXPECT_TRUE(expanded[view.Results().RawIndex(*index)]);
  EXPECT_EQ(view.Results().RawIndex(*index), expanded_raw);
}

TEST_F(ExpansionViewTest, GetOrderIndexFromEmptyView) {
  EXPECT_FALSE(MakeView().GetOrderIndex(MOVE_NONE).has_value());
}

TEST_F(ExpansionViewTest, Size) {
  Push(3);
  EXPECT_EQ(MakeView().Size(), 3);
}

}  // namespace komori::search
