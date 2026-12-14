#include "komori/search/core/busy_table.hpp"

#include <memory>

#include <gtest/gtest.h>

namespace komori::search {
namespace {
constexpr Key kKey = 0x1234'5678'9abc'def0ULL;
}  // namespace

// スレッドが1つなら無効で、Guard は何も記録しない。
TEST(BusyTableTest, SingleThreadIsDisabledAndGuardRecordsNothing) {
  BusyTable table;
  table.Reset(1);
  EXPECT_FALSE(table.Enabled());
  const BusyTable::Guard guard{&table, kKey};
  EXPECT_FALSE(table.IsBusy(kKey));
}

TEST(BusyTableTest, GuardMarksKeyBusyUntilScopeEnds) {
  BusyTable table;
  table.Reset(2);
  ASSERT_TRUE(table.Enabled());
  EXPECT_FALSE(table.IsBusy(kKey));
  {
    const BusyTable::Guard guard{&table, kKey};
    EXPECT_TRUE(table.IsBusy(kKey));
  }
  EXPECT_FALSE(table.IsBusy(kKey));
}

// 同じ局面を2つの Guard が持つ間は、先に1つ抜けても busy のまま残る。
TEST(BusyTableTest, NestedGuardsCountAndReleaseOneByOne) {
  BusyTable table;
  table.Reset(2);
  auto outer = std::make_unique<BusyTable::Guard>(&table, kKey);
  {
    const BusyTable::Guard inner{&table, kKey};
    outer.reset();
    EXPECT_TRUE(table.IsBusy(kKey));
  }
  EXPECT_FALSE(table.IsBusy(kKey));
}

TEST(BusyTableTest, NullTableGuardIsNoOp) {
  const BusyTable::Guard guard{nullptr, kKey};
  SUCCEED();
}

// Reset は残っている印を消し、有効かどうかをスレッド数で決め直す。
TEST(BusyTableTest, ResetClearsMarksAndRedecidesEnabled) {
  BusyTable table;
  table.Reset(2);
  const BusyTable::Guard guard{&table, kKey};
  ASSERT_TRUE(table.IsBusy(kKey));
  table.Reset(1);
  EXPECT_FALSE(table.Enabled());
  EXPECT_FALSE(table.IsBusy(kKey));
}

}  // namespace komori::search
