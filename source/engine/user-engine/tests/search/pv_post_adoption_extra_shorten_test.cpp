#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include "komori/search/pv/budget/work_budget.hpp"

namespace komori::search {
namespace {
TEST(PvPostAdoptionExtraShortenTest, ChargesOnlyShortenIntervalsAndNeverRefills) {
  PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
  EXPECT_TRUE(post_adoption_extra_shorten.Arm(10));
  {
    PvWorkBudget::ExtraShorten::Phase shorten{post_adoption_extra_shorten, 100};
    EXPECT_FALSE(PvWorkBudget::ExtraShorten::Stopped(104));
    EXPECT_FALSE(shorten.Finish(104));
  }
  EXPECT_EQ(post_adoption_extra_shorten.Spent(), 4U);
  EXPECT_FALSE(PvWorkBudget::ExtraShorten::Stopped(99999));
  EXPECT_FALSE(post_adoption_extra_shorten.Arm(1000));
  {
    // 間のResolveMate/Audit/取得が何node使っても追加ShortenMateだけを累計する。
    PvWorkBudget::ExtraShorten::Phase shorten{post_adoption_extra_shorten, 10000};
    EXPECT_FALSE(PvWorkBudget::ExtraShorten::Stopped(10005));
    EXPECT_TRUE(PvWorkBudget::ExtraShorten::Stopped(10006));
    EXPECT_TRUE(shorten.Finish(10006));
    EXPECT_TRUE(shorten.Finish(10006));
  }
  EXPECT_EQ(post_adoption_extra_shorten.Spent(), 10U);
  EXPECT_TRUE(post_adoption_extra_shorten.Exhausted());
  EXPECT_FALSE(PvWorkBudget::ExtraShorten::Active());
  EXPECT_FALSE(PvWorkBudget::ExtraShorten::Stopped(100000));
}

TEST(PvPostAdoptionExtraShortenTest, CapNodesScalesFinalizationNodesAndSaturates) {
  constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
  EXPECT_EQ(PvWorkBudget::ExtraShorten::NodeLimitFor(1000000),
            1000000 * PvWorkBudget::ExtraShorten::kFinalizationMultiplier);
  EXPECT_EQ(PvWorkBudget::ExtraShorten::NodeLimitFor(0), 0U);
  EXPECT_EQ(PvWorkBudget::ExtraShorten::NodeLimitFor(kMax), kMax);
  EXPECT_EQ(PvWorkBudget::ExtraShorten::NodeLimitFor(kMax / PvWorkBudget::ExtraShorten::kFinalizationMultiplier + 1),
            kMax);
}

TEST(PvPostAdoptionExtraShortenTest, NestedPrivatePhaseCannotHideOrDoubleChargeParent) {
  PvWorkBudget::ExtraShorten root, nested;
  ASSERT_TRUE(root.Arm(10));
  PvWorkBudget::ExtraShorten::Phase outer{root, 10};
  {
    PvWorkBudget::ExtraShorten::Phase inner{nested, 12};
    EXPECT_TRUE(PvWorkBudget::ExtraShorten::Active());
    EXPECT_FALSE(PvWorkBudget::ExtraShorten::Stopped(19));
    EXPECT_TRUE(PvWorkBudget::ExtraShorten::Stopped(20));
    EXPECT_FALSE(inner.Finish(20));
  }
  EXPECT_TRUE(outer.Finish(20));
  EXPECT_EQ(root.Spent(), 10U);
  EXPECT_EQ(nested.Spent(), 0U);
  EXPECT_FALSE(PvWorkBudget::ExtraShorten::Stopped(20));
}

TEST(PvPostAdoptionExtraShortenTest, NaturalReturnStillDetectsBoundaryAndReleasesFinalization) {
  PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
  ASSERT_TRUE(post_adoption_extra_shorten.Arm(2));
  PvWorkBudget::ExtraShorten::Phase phase{post_adoption_extra_shorten, 10};
  ASSERT_FALSE(PvWorkBudget::ExtraShorten::Stopped(10));
  // 最後の操作後にcheckpointがなくても、呼出し元は結果棄却・再構築を選択できる。
  EXPECT_TRUE(phase.Finish(13));
  EXPECT_TRUE(post_adoption_extra_shorten.Exhausted());
  EXPECT_FALSE(PvWorkBudget::ExtraShorten::Stopped(13));
}

TEST(PvPostAdoptionExtraShortenTest, CompletesOnlyStartedWorkAndChargesTheWholeIntervalOnce) {
  PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
  ASSERT_TRUE(post_adoption_extra_shorten.Arm(10));
  PvWorkBudget::ExtraShorten::Phase phase{post_adoption_extra_shorten, 100};
  {
    PvWorkBudget::ExtraShorten::Completion completion{104};
    EXPECT_TRUE(PvWorkBudget::ExtraShorten::Active());
    EXPECT_FALSE(PvWorkBudget::ExtraShorten::LimitHit(109));
    EXPECT_TRUE(PvWorkBudget::ExtraShorten::LimitHit(110));
    EXPECT_FALSE(PvWorkBudget::ExtraShorten::Stopped(113));
    // 到達後の入れ子は猶予を追加せず、counter巻戻りは完了中でも停止する。
    PvWorkBudget::ExtraShorten::Completion rejected{113};
    EXPECT_TRUE(PvWorkBudget::ExtraShorten::Stopped(99));
  }
  EXPECT_TRUE(PvWorkBudget::ExtraShorten::Stopped(113));
  EXPECT_TRUE(phase.Finish(113));
  EXPECT_TRUE(phase.Finish(999));
  EXPECT_EQ(post_adoption_extra_shorten.Spent(), 13U);
  EXPECT_TRUE(post_adoption_extra_shorten.Exhausted());
  EXPECT_FALSE(post_adoption_extra_shorten.Arm(100));
  EXPECT_FALSE(PvWorkBudget::ExtraShorten::Active());
}

TEST(PvPostAdoptionExtraShortenTest, ReachedLimitCannotOpenACompletionScope) {
  PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
  ASSERT_TRUE(post_adoption_extra_shorten.Arm(1));
  PvWorkBudget::ExtraShorten::Phase phase{post_adoption_extra_shorten, 10};
  PvWorkBudget::ExtraShorten::Completion completion{11};
  EXPECT_TRUE(PvWorkBudget::ExtraShorten::Stopped(11));
  EXPECT_TRUE(phase.Finish(11));
  EXPECT_EQ(post_adoption_extra_shorten.Spent(), 1U);
}

TEST(PvPostAdoptionExtraShortenTest, ZeroMaxAndCounterRollbackFailClosedWithoutWrapping) {
  PvWorkBudget::ExtraShorten zero;
  ASSERT_TRUE(zero.Arm(0));
  {
    PvWorkBudget::ExtraShorten::Phase phase{zero, 7};
    EXPECT_TRUE(PvWorkBudget::ExtraShorten::Stopped(7));
    EXPECT_TRUE(phase.Finish(7));
  }
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  PvWorkBudget::ExtraShorten post_adoption_extra_shorten;
  ASSERT_TRUE(post_adoption_extra_shorten.Arm(max));
  {
    PvWorkBudget::ExtraShorten::Phase phase{post_adoption_extra_shorten, 1};
    EXPECT_TRUE(PvWorkBudget::ExtraShorten::Stopped(0));
    EXPECT_TRUE(phase.Finish(0));
  }
  {
    PvWorkBudget::ExtraShorten::Phase phase{post_adoption_extra_shorten, 0};
    EXPECT_TRUE(phase.Finish(100));
  }
  EXPECT_EQ(post_adoption_extra_shorten.Spent(), max);
  EXPECT_FALSE(PvWorkBudget::ExtraShorten::Active());
}
}  // namespace
}  // namespace komori::search
