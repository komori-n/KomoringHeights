#include "komori/search/expansion/child_results.hpp"

#include <algorithm>
#include <array>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "komori/shogi/typedefs.hpp"

namespace komori::search {
namespace {

template <typename Comparer>
void ExpectMatchesFullRecalculation(const ChildResults<Comparer>& child_results,
                                    const std::array<tt::SearchResult, kMaxMovesPerNode>& expected_results,
                                    const std::array<bool, kMaxMovesPerNode>& active,
                                    NodeType node_type,
                                    const Comparer& comparer) {
  std::vector<std::uint32_t> expected_order;
  for (std::uint32_t i_raw = 0; i_raw < kMaxMovesPerNode; ++i_raw) {
    EXPECT_EQ(child_results.IsActive(i_raw), active[i_raw]);
    if (active[i_raw]) {
      expected_order.push_back(i_raw);
    }
  }
  std::sort(expected_order.begin(), expected_order.end(), comparer);

  ASSERT_EQ(child_results.Size(), expected_order.size());
  PnDn delta_max = 0;
  PnDn valid_child_num = 0;
  for (std::uint32_t order = 0; order < expected_order.size(); ++order) {
    const std::uint32_t i_raw = expected_order[order];
    EXPECT_EQ(child_results.RawIndex(order), i_raw);
    EXPECT_EQ(child_results[i_raw].Pn(), expected_results[i_raw].Pn());
    EXPECT_EQ(child_results[i_raw].Dn(), expected_results[i_raw].Dn());

    const PnDn delta = expected_results[i_raw].Delta(node_type);
    if (delta > 0 && delta < kInfinitePnDn) {
      delta_max = std::max(delta_max, delta);
      ++valid_child_num;
    }
  }

  ASSERT_GT(valid_child_num, 0);
  EXPECT_EQ(child_results.Delta(), delta_max + kPnDnUnit * (valid_child_num - 1));
  EXPECT_EQ(child_results.DeltaExceptMax(), kPnDnUnit * (valid_child_num - 1));
}

void ExpectActivateAllMatchesSequentialActivation(std::uint32_t initially_active) {
  SCOPED_TRACE(initially_active);
  constexpr std::uint32_t kSize = 4;
  std::array<int, kMaxMovesPerNode> sort_keys{};
  sort_keys[0] = 30;
  sort_keys[1] = 10;
  sort_keys[2] = 40;
  sort_keys[3] = 20;
  const auto comparer = [&sort_keys](std::uint32_t lhs, std::uint32_t rhs) { return sort_keys[lhs] < sort_keys[rhs]; };
  ChildResults batch{NodeType::kOrNode, comparer};
  ChildResults sequential{NodeType::kOrNode, comparer};

  for (std::uint32_t i_raw = 0; i_raw < kSize; ++i_raw) {
    const auto result = tt::SearchResult::MakeFirstVisit(1, 2 * i_raw + 3);
    const bool is_active = i_raw < initially_active;
    batch.SetForInit(i_raw, result, is_active);
    sequential.SetForInit(i_raw, result, is_active);
  }
  batch.FinalizeInitialization();
  sequential.FinalizeInitialization();

  batch.ActivateAll(kSize);
  for (std::uint32_t i_raw = 0; i_raw < kSize; ++i_raw) {
    if (!sequential.IsActive(i_raw)) {
      sequential.Activate(i_raw);
    }
  }

  ASSERT_EQ(batch.Size(), sequential.Size());
  for (std::uint32_t order = 0; order < batch.Size(); ++order) {
    EXPECT_EQ(batch.RawIndex(order), sequential.RawIndex(order));
  }
  for (std::uint32_t i_raw = 0; i_raw < kSize; ++i_raw) {
    EXPECT_TRUE(batch.IsActive(i_raw));
  }
  EXPECT_EQ(batch.Delta(), sequential.Delta());
  EXPECT_EQ(batch.DeltaExceptMax(), sequential.DeltaExceptMax());
}

}  // namespace

TEST(ChildResultsTest, MaintainsOrderAndDeltaAcrossMutations) {
  std::array<int, kMaxMovesPerNode> sort_keys{};
  sort_keys[0] = 30;
  sort_keys[1] = 10;
  sort_keys[2] = 20;
  sort_keys[3] = 40;
  const auto comparer = [&sort_keys](std::uint32_t lhs, std::uint32_t rhs) { return sort_keys[lhs] < sort_keys[rhs]; };
  ChildResults child_results{NodeType::kOrNode, comparer};
  using ChildResultsType = std::decay_t<decltype(child_results)>;
  static_assert(std::is_same_v<decltype(std::declval<ChildResultsType&>()[0]), const tt::SearchResult&>);

  std::array<tt::SearchResult, kMaxMovesPerNode> expected_results{};
  std::array<bool, kMaxMovesPerNode> active{};
  const auto set_for_init = [&](std::uint32_t i_raw, const tt::SearchResult& result, bool is_active) {
    expected_results[i_raw] = result;
    active[i_raw] = is_active;
    child_results.SetForInit(i_raw, result, is_active);
  };

  set_for_init(0, tt::SearchResult::MakeFirstVisit(1, 5), true);
  set_for_init(1, tt::SearchResult::MakeFirstVisit(1, 9), false);
  set_for_init(2, tt::SearchResult::MakeFirstVisit(1, 7), true);
  set_for_init(3, tt::SearchResult::MakeFirstVisit(1, 11), false);
  child_results.FinalizeInitialization();
  ExpectMatchesFullRecalculation(child_results, expected_results, active, NodeType::kOrNode, comparer);

  child_results.Activate(1);
  active[1] = true;
  ExpectMatchesFullRecalculation(child_results, expected_results, active, NodeType::kOrNode, comparer);

  sort_keys[0] = 5;
  expected_results[0] = tt::SearchResult::MakeFirstVisit(1, 13);
  child_results.Update(2, expected_results[0]);
  ExpectMatchesFullRecalculation(child_results, expected_results, active, NodeType::kOrNode, comparer);

  sort_keys[0] = 25;
  expected_results[0] = tt::SearchResult::MakeFirstVisit(1, 4);
  child_results.Update(0, expected_results[0]);
  ExpectMatchesFullRecalculation(child_results, expected_results, active, NodeType::kOrNode, comparer);

  child_results.Deactivate(1);
  active[1] = false;
  ExpectMatchesFullRecalculation(child_results, expected_results, active, NodeType::kOrNode, comparer);

  child_results.Activate(3);
  active[3] = true;
  ExpectMatchesFullRecalculation(child_results, expected_results, active, NodeType::kOrNode, comparer);

  EXPECT_TRUE(child_results.IsActive(3));
  EXPECT_FALSE(child_results.IsActive(1));
}

TEST(ChildResultsTest, UsesNodeTypeSpecifiedAtConstruction) {
  ChildResults<std::less<>> child_results{NodeType::kAndNode, std::less<>{}};
  child_results.SetForInit(0, tt::SearchResult::MakeFirstVisit(5, 1), true);
  child_results.SetForInit(1, tt::SearchResult::MakeFirstVisit(7, 1), true);
  child_results.FinalizeInitialization();

  EXPECT_EQ(child_results.Delta(), 7 + kPnDnUnit);
}

TEST(ChildResultsTest, RecalculatesSingleActiveChildForBothNodeTypes) {
  for (const auto node_type : {NodeType::kOrNode, NodeType::kAndNode}) {
    ChildResults<std::less<>> child_results{node_type, std::less<>{}};
    child_results.SetForInit(3, tt::SearchResult::MakeFirstVisit(5, 7), true);
    child_results.SetForInit(0, tt::SearchResult::MakeFirstVisit(11, 13), false);
    child_results.FinalizeInitialization();

    EXPECT_EQ(child_results.Delta(), node_type == NodeType::kOrNode ? 7 : 5);
    EXPECT_EQ(child_results.DeltaExceptMax(), 0);

    for (const auto result :
         {tt::SearchResult::MakeProven(HAND_ZERO, MateLen{1}, 0), tt::SearchResult::MakeDisproven(HAND_ZERO)}) {
      child_results.SetForBatchUpdate(3, result, false);
      child_results.FinalizeBatchUpdate();
      EXPECT_EQ(child_results.Delta(), DeltaCache{}.Delta());
      EXPECT_EQ(child_results.DeltaExceptMax(), DeltaCache{}.DeltaExceptMax());
    }
  }
}

TEST(ChildResultsTest, ActivateAllFromAllActivePreservesOrderAndDelta) {
  ExpectActivateAllMatchesSequentialActivation(4);
}

TEST(ChildResultsTest, ActivateAllFromPartiallyActivePreservesOrderAndDelta) {
  ExpectActivateAllMatchesSequentialActivation(2);
}

TEST(ChildResultsTest, ActivateAllFromAllInactivePreservesOrderAndDelta) {
  ExpectActivateAllMatchesSequentialActivation(0);
}

}  // namespace komori::search
