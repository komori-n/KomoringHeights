#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "test_lib.hpp"

namespace komori::search {

// 書込みの取消し区間では通常TTのGCを延ばし、GCが要る量に達したら区間の探索を止めることを確かめる。
class SearchCoreUndoGcTest : public testing::Test {
 protected:
  SearchCoreUndoGcTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*tt_capacity=*/1,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, false, 1, false} {
    tt_.Resize(1);
  }

  /// 通常TTの全slotを埋め、GCが要る使用率にする。
  void FillRegularTable() {
    auto& regular = tt_.GetRegularTable();
    auto p = regular.PointerOf(0);
    for (std::size_t i = 0; i < regular.Capacity(); ++i, ++p) {
      p->Init(static_cast<Key>(i + 1) * 0x9e37'79b9'7f4a'7c15ULL, HAND_ZERO, 0);
    }
  }

  void MaybeCollectGarbage() { core_.MaybeCollectGarbage(BLACK); }
  /// 使用率の確認は間引かれるので、確認の時期が来るまで GC 判定を繰り返す。
  void MaybeCollectGarbageUntilChecked() {
    for (int i = 0; i < 10000 && !core_.ShouldStop(); ++i) {
      MaybeCollectGarbage();
    }
  }
  double RegularHashRate() { return tt_.GetRegularTable().CalculateHashRate(); }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

TEST_F(SearchCoreUndoGcTest, StopsUndoRangeInsteadOfCollecting) {
  FillRegularTable();
  const double full_rate = RegularHashRate();
  ASSERT_GE(full_rate, kExecuteGcHashRate);
  ASSERT_FALSE(core_.ShouldStop());

  core_.BeginTtWriteUndo();
  MaybeCollectGarbageUntilChecked();
  // 区間ではGCせず記録も積まない。区間の探索は止める。
  EXPECT_EQ(core_.TtWriteUndoRecords(), 0U);
  EXPECT_EQ(RegularHashRate(), full_rate);
  EXPECT_TRUE(core_.ShouldStop());
  core_.RollbackTtWriteUndo();

  // 区間を閉じると止まらず、次の判定で確認の時期を待たずにGCする。
  EXPECT_FALSE(core_.ShouldStop());
  MaybeCollectGarbage();
  EXPECT_LT(RegularHashRate(), full_rate);
}

TEST_F(SearchCoreUndoGcTest, CollectsPendingGarbageBeforeNextUndoRange) {
  FillRegularTable();
  const double full_rate = RegularHashRate();
  core_.BeginTtWriteUndo();
  MaybeCollectGarbageUntilChecked();
  ASSERT_TRUE(core_.ShouldStop());
  core_.CommitTtWriteUndo();

  // 延ばしたGCを済ませてから次の区間を開くので、次の区間は止まっていない。
  core_.BeginTtWriteUndo();
  EXPECT_LT(RegularHashRate(), full_rate);
  EXPECT_FALSE(core_.ShouldStop());
  EXPECT_EQ(core_.TtWriteUndoRecords(), 0U);
  core_.CommitTtWriteUndo();
}

// 区間内の書込みで使用率がしきい値を超えて止まり、rollbackでしきい値未満へ戻っても、次の判定ではGCする。
// GCしないと、TT・node数・失敗記録が試行前と同じ状態で同じ候補が同じ所で止まる。
TEST_F(SearchCoreUndoGcTest, CollectsAfterStopEvenWhenRollbackLowersRateBelowThreshold) {
  auto& regular = tt_.GetRegularTable();
  const std::size_t capacity = regular.Capacity();
  const std::size_t prefilled = capacity / 5;
  {
    auto p = regular.PointerOf(0);
    for (std::size_t i = 0; i < prefilled; ++i, ++p) {
      p->Init(static_cast<Key>(i + 1) * 0x9e37'79b9'7f4a'7c15ULL, HAND_ZERO, 0);
    }
  }
  const double before_rate = RegularHashRate();
  ASSERT_LT(before_rate, kExecuteGcHashRate);

  core_.BeginTtWriteUndo();
  {
    auto p = regular.PointerOf(prefilled);
    for (std::size_t i = prefilled; i < capacity; ++i, ++p) {
      std::lock_guard lock(*p);
      p->Init(static_cast<Key>(i + 1) * 0x9e37'79b9'7f4a'7c15ULL, HAND_ZERO, 0);
    }
  }
  ASSERT_GE(RegularHashRate(), kExecuteGcHashRate);
  MaybeCollectGarbageUntilChecked();
  ASSERT_TRUE(core_.ShouldStop());
  core_.RollbackTtWriteUndo();
  ASSERT_DOUBLE_EQ(RegularHashRate(), before_rate);

  EXPECT_FALSE(core_.ShouldStop());
  MaybeCollectGarbage();
  EXPECT_LT(RegularHashRate(), before_rate);
}

}  // namespace komori::search
