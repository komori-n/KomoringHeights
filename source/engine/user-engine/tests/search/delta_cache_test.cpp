#include "komori/search/expansion/delta_cache.hpp"

#include <gtest/gtest.h>

#include "komori/shogi/typedefs.hpp"

namespace komori::search {
TEST(DeltaCacheTest, AddUpdatesDelta) {
  DeltaCache cache;
  cache.Add(4);
  EXPECT_EQ(cache.Delta(), 4 + kPnDnUnit * 0);
  EXPECT_EQ(cache.DeltaExceptMax(), kPnDnUnit * 0);
}

TEST(DeltaCacheTest, AddMultipleUpdatesDelta) {
  DeltaCache cache;
  cache.Add(33);
  cache.Add(4);
  EXPECT_EQ(cache.Delta(), 33 + kPnDnUnit * 1);
  EXPECT_EQ(cache.DeltaExceptMax(), kPnDnUnit * 1);
}

TEST(DeltaCacheTest, AddUpdatesDeltaWithMax) {
  DeltaCache cache;
  cache.Add(4);
  cache.Add(33);
  EXPECT_EQ(cache.Delta(), 33 + kPnDnUnit * 1);
  EXPECT_EQ(cache.DeltaExceptMax(), kPnDnUnit * 1);
}

TEST(DeltaCacheTest, UpdateDeltaValue) {
  DeltaCache cache;
  cache.Add(4);
  cache.Add(33);
  cache.Update(33, 6);
  EXPECT_EQ(cache.Delta(), 33 + kPnDnUnit * 1);
  EXPECT_EQ(cache.DeltaExceptMax(), kPnDnUnit * 1);
}

TEST(DeltaCacheTest, UpdateDeltaValueToMax) {
  DeltaCache cache;
  cache.Add(4);
  cache.Add(33);
  cache.Update(4, 334);
  EXPECT_EQ(cache.Delta(), 334 + kPnDnUnit * 1);
  EXPECT_EQ(cache.DeltaExceptMax(), kPnDnUnit * 1);
}

TEST(DeltaCacheTest, UpdateDeltaValueToInfinite) {
  DeltaCache cache;
  cache.Add(4);
  cache.Add(33);
  cache.Update(33, kInfinitePnDn);
  EXPECT_EQ(cache.DeltaExceptMax(), kPnDnUnit * 0);
}

TEST(DeltaCacheTest, NeedRecalculationFalse) {
  DeltaCache cache;
  cache.Add(4);
  cache.Add(3);
  cache.Add(33);
  EXPECT_FALSE(cache.NeedRecalculation());
}

TEST(DeltaCacheTest, NeedRecalculationAfterUpdate) {
  DeltaCache cache;
  cache.Add(33);
  cache.Update(33, 6);
  EXPECT_TRUE(cache.NeedRecalculation());
}

TEST(DeltaCacheTest, NeedRecalculationTrue) {
  DeltaCache cache;
  cache.Add(4);
  cache.Add(33);
  cache.Update(33, kInfinitePnDn);
  EXPECT_TRUE(cache.NeedRecalculation());
}

TEST(DeltaCacheTest, NeedRecalculationTrueAfterUpdate) {
  DeltaCache cache;
  cache.Add(4);
  cache.Add(33);
  cache.Update(33, kInfinitePnDn);
  cache.Update(4, 334);
  EXPECT_FALSE(cache.NeedRecalculation());
}

TEST(DeltaCacheTest, NeedRecalculationTrueAfterAdd) {
  DeltaCache cache;
  cache.Add(4);
  cache.Add(33);
  cache.Update(33, kInfinitePnDn);
  cache.Add(334);
  EXPECT_FALSE(cache.NeedRecalculation());
}
}  // namespace komori::search
