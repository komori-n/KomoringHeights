#include "komori/search/expansion/search_thresholds.hpp"

#include <gtest/gtest.h>

namespace komori::search {
TEST(SearchThresholdsTest, IsThresholdsExceeded_PnExceeds) {
  SearchThresholds thresholds{334, 334};
  EXPECT_TRUE(IsThresholdsExceeded(33433, 4, thresholds));
}

TEST(SearchThresholdsTest, IsThresholdsExceeded_DnExceeds) {
  SearchThresholds thresholds{334, 334};
  EXPECT_TRUE(IsThresholdsExceeded(4, 33433, thresholds));
}

TEST(SearchThresholdsTest, IsThresholdsExceeded_NotExceeded) {
  SearchThresholds thresholds{334, 334};
  EXPECT_FALSE(IsThresholdsExceeded(33, 4, thresholds));
}

TEST(SearchThresholdsTest, ApplyTCA_PnUpdated) {
  SearchThresholds thresholds{33, 4};
  SearchThresholds updated = ApplyTCA(thresholds, 43, 3);
  EXPECT_EQ(updated.thpn, 43 + 1);
  EXPECT_EQ(updated.thdn, 4);
}

TEST(SearchThresholdsTest, ApplyTCA_DnUpdated) {
  SearchThresholds thresholds{33, 4};
  SearchThresholds updated = ApplyTCA(thresholds, 3, 34);
  EXPECT_EQ(updated.thpn, 33);
  EXPECT_EQ(updated.thdn, 34 + 1);
}

TEST(SearchThresholdsTest, ApplyTCA_NoUpdate) {
  SearchThresholds thresholds{33, 4};
  SearchThresholds updated = ApplyTCA(thresholds, 0, 0);
  EXPECT_EQ(updated.thpn, 33);
  EXPECT_EQ(updated.thdn, 4);
}

TEST(SearchThresholdsTest, ApplyTCA_PnInfinite) {
  SearchThresholds thresholds{33, 4};
  SearchThresholds updated = ApplyTCA(thresholds, kInfinitePnDn, 3);
  EXPECT_EQ(updated.thpn, 33);
  EXPECT_EQ(updated.thdn, 4);
}

TEST(SearchThresholdsTest, ApplyTCA_DnInfinite) {
  SearchThresholds thresholds{33, 4};
  SearchThresholds updated = ApplyTCA(thresholds, 3, kInfinitePnDn);
  EXPECT_EQ(updated.thpn, 33);
  EXPECT_EQ(updated.thdn, 4);
}

TEST(SearchThresholdsTest, NextThresholds_Basic) {
  SearchThresholds curr{5, 6};
  const SearchThresholds next = NextThresholds(curr, 10, 20, 0);
  EXPECT_EQ(next.thpn, 18);
  EXPECT_EQ(next.thdn, 35);
}

TEST(SearchThresholdsTest, NextThresholds_NotDecreasing) {
  SearchThresholds curr{50, 60};
  const SearchThresholds next = NextThresholds(curr, 10, 20, 0);
  EXPECT_EQ(next.thpn, 50);
  EXPECT_EQ(next.thdn, 60);
}

TEST(SearchThresholdsTest, NextThresholds_SaturatesNearInfinite) {
  const SearchThresholds next = NextThresholds({1, 1}, kInfinitePnDn - 1, kInfinitePnDn - 1, 0);
  EXPECT_EQ(next.thpn, kInfinitePnDn);
  EXPECT_EQ(next.thdn, kInfinitePnDn);
}

TEST(SearchThresholdsTest, NextThresholds_SaturatesWithLargeThreadId) {
  const SearchThresholds next = NextThresholds({1, 1}, 10, 20, UINT32_MAX);
  EXPECT_EQ(next.thpn, kInfinitePnDn);
  EXPECT_EQ(next.thdn, kInfinitePnDn);
}

TEST(SearchThresholdsTest, GcRemovalRatioValue) {
  EXPECT_DOUBLE_EQ(kGcRemovalRatio, 0.4);
}
}  // namespace komori::search
