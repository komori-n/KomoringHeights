#include <memory>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "komori/search/pv/budget/memory_budget.hpp"
#include "komori/search/pv/certificate/interposition_certificate.hpp"

namespace komori::search {
namespace {

TEST(PvOwnedCapacityTest, GrowthCountsOldAndNewStorageAndClearKeepsCapacity) {
  const auto budget = std::make_shared<PvMemoryBudget>(4096);
  {
    const PvMemoryBudgetScope scope{budget, 32};
    {
      PvOwnedCapacity<int> values;
      ASSERT_TRUE(values.reserve(8));
      ASSERT_TRUE(values.push_back(7));
      ASSERT_TRUE(values.push_back(values.front()));
      EXPECT_EQ(values.back(), 7);
      EXPECT_EQ(budget->Used(), 32U + 128U);
      values.clear();
      EXPECT_EQ(values.capacity(), 8U);
      EXPECT_EQ(budget->Used(), 32U + 128U);
      ASSERT_TRUE(values.reserve(16));
      EXPECT_EQ(budget->Used(), 32U + 160U);
      EXPECT_EQ(budget->Peak(), 32U + 128U + 160U);
    }
    EXPECT_EQ(budget->Used(), 32U);
  }
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvOwnedCapacityTest, RejectedGrowthAndCopyKeepOriginalEvidenceAndReleaseToZero) {
  const auto budget = std::make_shared<PvMemoryBudget>(255);
  {
    const PvMemoryBudgetScope scope{budget, 0};
    PvOwnedCapacity<int> source;
    ASSERT_TRUE(source.reserve(8));
    ASSERT_TRUE(source.push_back(42));
    const auto* original = source.data();
    {
      const auto copy = source;  // 128Bの領域をもう一つ保持するには1B不足。
      EXPECT_FALSE(copy.Ready());
      EXPECT_TRUE(copy.empty());
      EXPECT_EQ(source.data(), original);
      EXPECT_EQ(source.front(), 42);
      EXPECT_EQ(budget->Used(), 128U);
    }
    EXPECT_FALSE(source.reserve(16));
    EXPECT_EQ(source.data(), original);
    EXPECT_EQ(source.capacity(), 8U);
    EXPECT_EQ(source.front(), 42);
    EXPECT_EQ(budget->Used(), 128U);
  }
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvOwnedCapacityTest, MoveTransfersChargeAndKeepsItAfterBudgetScopeEnds) {
  const auto budget = std::make_shared<PvMemoryBudget>(4096);
  std::unique_ptr<PvOwnedCapacity<int>> retained;
  {
    const PvMemoryBudgetScope scope{budget, 32};
    PvOwnedCapacity<int> source;
    ASSERT_TRUE(source.reserve(8));
    ASSERT_TRUE(source.push_back(42));
    retained = std::make_unique<PvOwnedCapacity<int>>(std::move(source));
    EXPECT_TRUE(source.empty());  // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
    EXPECT_EQ(source.capacity(), 0U);
    EXPECT_EQ(retained->front(), 42);
    EXPECT_EQ(budget->Used(), 160U);
    EXPECT_EQ(budget->Peak(), 160U);  // moveのための新規領域はない。
  }
  EXPECT_EQ(budget->Used(), 128U);
  retained.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvOwnedCapacityTest, AssignmentKeepsDestinationOwnerAfterScopeAndAdoptsUnownedMove) {
  const auto budget = std::make_shared<PvMemoryBudget>(4096);
  std::unique_ptr<PvOwnedCapacity<int>> retained;
  {
    const PvMemoryBudgetScope scope{budget, 0};
    retained = std::make_unique<PvOwnedCapacity<int>>();
    ASSERT_TRUE(retained->reserve(8));
  }
  PvOwnedCapacity<int> input{7, 8};
  *retained = input;
  EXPECT_EQ(retained->front(), 7);
  EXPECT_EQ(budget->Used(), 104U);
  PvOwnedCapacity<int> moved{9, 10, 11};
  *retained = std::move(moved);
  EXPECT_TRUE(moved.empty());  // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
  EXPECT_EQ(retained->front(), 9);
  EXPECT_EQ(budget->Used(), 108U);
  retained.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvOwnedCapacityTest, FailedUnownedMovePreservesBothBuffersAndReleasesToZero) {
  const auto budget = std::make_shared<PvMemoryBudget>(255);
  std::unique_ptr<PvOwnedCapacity<int>> retained;
  {
    const PvMemoryBudgetScope scope{budget, 0};
    retained = std::make_unique<PvOwnedCapacity<int>>();
    ASSERT_TRUE(retained->reserve(8));
    ASSERT_TRUE(retained->push_back(42));
  }
  PvOwnedCapacity<int> input;
  ASSERT_TRUE(input.reserve(8));
  ASSERT_TRUE(input.push_back(7));
  const auto* original = input.data();
  *retained = std::move(input);
  EXPECT_FALSE(retained->Ready());
  EXPECT_EQ(retained->front(), 42);
  EXPECT_EQ(input.data(), original);  // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
  EXPECT_EQ(input.front(), 7);
  EXPECT_EQ(budget->Used(), 128U);
  retained.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvOwnedCapacityTest, EmptySfenStaysTerminatedAfterReserveCopyAndMove) {
  const auto budget = std::make_shared<PvMemoryBudget>(4096);
  {
    const PvMemoryBudgetScope scope{budget, 0};
    PvOwnedSfen text;
    EXPECT_STREQ(text.c_str(), "");
    ASSERT_TRUE(text.reserve(64));
    EXPECT_EQ(text.size(), 0U);
    EXPECT_EQ(text.capacity(), 64U);
    EXPECT_TRUE(text.View().empty());
    EXPECT_STREQ(text.c_str(), "");
    const auto copy = text;
    EXPECT_EQ(copy.capacity(), 64U);
    EXPECT_STREQ(copy.c_str(), "");
    auto moved = std::move(text);
    EXPECT_EQ(moved.capacity(), 64U);
    EXPECT_STREQ(moved.c_str(), "");
    EXPECT_STREQ(text.c_str(), "");  // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
    ASSERT_TRUE(moved.assign("saved evidence"));
    EXPECT_STREQ(moved.c_str(), "saved evidence");
    ASSERT_TRUE(moved.assign(""));
    EXPECT_STREQ(moved.c_str(), "");
  }
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvOwnedCapacityTest, SfenHandlesOverlappingAssignmentAndAppendWithoutLosingText) {
  const auto budget = std::make_shared<PvMemoryBudget>(4096);
  {
    const PvMemoryBudgetScope scope{budget, 0};
    PvOwnedSfen text;
    ASSERT_TRUE(text.assign("0123456789"));
    ASSERT_TRUE(text.assign(text.View().substr(2)));
    EXPECT_EQ(text.View(), "23456789");
    text += text.View();
    EXPECT_EQ(text.View(), "2345678923456789");
    EXPECT_EQ(text.c_str()[text.size()], '\0');
  }
  EXPECT_EQ(budget->Used(), 0U);
}

TEST(PvOwnedCapacityTest, RuleCopyReservesEachPayloadAndFailedCopyIsNotPublished) {
  const auto budget = std::make_shared<PvMemoryBudget>(4096);
  const PvMemoryBudgetScope scope{budget, 0};
  auto rule = MakePvMemoryOwned<PvRuleProofNode>(sizeof(PvRuleProofNode) + 96);
  ASSERT_TRUE(rule);
  rule->batch.emplace();
  ASSERT_TRUE(rule->batch->sfen.assign("saved evidence"));
  ASSERT_TRUE(rule->batch->candidates.reserve(3));
  ASSERT_TRUE(rule->batch->candidates.emplace_back());
  const auto original_bytes = budget->Used();
  {
    const auto copy = MakePvMemoryOwned<const PvRuleProofNode>(sizeof(PvRuleProofNode) + 96, *rule);
    ASSERT_TRUE(copy);
    EXPECT_EQ(budget->Used(), original_bytes * 2);
    EXPECT_NE(copy->batch->candidates.data(), rule->batch->candidates.data());
    EXPECT_EQ(copy->batch->sfen.View(), rule->batch->sfen.View());
  }
  EXPECT_EQ(budget->Used(), original_bytes);
  // 本体の予約後、payloadを全部複製する容量だけ1B不足させる。
  ASSERT_TRUE(budget->Reserve(budget->Remaining() - original_bytes + 1));
  const auto held = budget->Used() - original_bytes;
  EXPECT_FALSE(MakePvMemoryOwned<const PvRuleProofNode>(sizeof(PvRuleProofNode) + 96, *rule));
  EXPECT_EQ(budget->Used(), original_bytes + held);
  EXPECT_EQ(rule->batch->sfen.View(), "saved evidence");
  EXPECT_EQ(rule->batch->candidates.size(), 1U);
  budget->Release(held);
  rule.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

}  // namespace
}  // namespace komori::search
