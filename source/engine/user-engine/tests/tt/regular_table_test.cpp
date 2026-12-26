#include "komori/tt/regular_table.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <numeric>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori::tt {
namespace {
constexpr Key kKey1 = 0x334;
constexpr Key kKey2 = 0x334334;
constexpr Key kKey3 = 0x334334334;
constexpr std::uint32_t kSmallTableEntries = 8;

class RegularTableTest : public testing::Test {
 protected:
  void SetUp() override {
    table_.Resize(kSmallTableEntries * RegularTable::kSizePerEntry);
    num_entries_ = kSmallTableEntries;
  }

  RegularTable table_;
  std::uint32_t num_entries_;
};
}  // namespace

TEST_F(RegularTableTest, Resize) {
  table_.Candidates().First(0)->Init(kKey1, HAND_ZERO, 0);
  EXPECT_FALSE(table_.Candidates().First(0)->IsNull());

  table_.Resize(334);
  auto ptr = table_.Candidates().First(0);
  for (std::size_t i = 0; i < table_.Capacity(); ++i, ++ptr) {
    EXPECT_TRUE(ptr->IsNull());
  }
}

TEST_F(RegularTableTest, Clear) {
  table_.Candidates().First(0)->Init(kKey1, HAND_ZERO, 0);
  EXPECT_FALSE(table_.Candidates().First(0)->IsNull());

  table_.Clear();
  EXPECT_TRUE(table_.Candidates().First(0)->IsNull());
}

TEST_F(RegularTableTest, AdvanceProtectionGenerationBumpsGenerationWithoutScanningEntries) {
  const ProtectionGeneration generation = table_.CurrentProtectionGeneration();
  auto entry = table_.Candidates().First(kKey1);
  entry->Init(kKey1, HAND_ZERO, 0);
  entry->UpdateProven(MateLen{7}, 0, MOVE_NONE, true, generation);

  table_.AdvanceProtectionGeneration();

  EXPECT_EQ(table_.CurrentProtectionGeneration(), generation + 1);
  EXPECT_EQ(entry->StoredProtectionGeneration(), generation);
  EXPECT_FALSE(entry->IsProtected(table_.CurrentProtectionGeneration()));
}

TEST_F(RegularTableTest, AdvanceProtectionGenerationClearsStoredGenerationsBeforeWraparound) {
  auto first = table_.Candidates().First(kKey1);
  first->Init(kKey1, HAND_ZERO, 0);
  first->UpdateProven(MateLen{7}, 0, MOVE_NONE, true, table_.CurrentProtectionGeneration());

  for (ProtectionGeneration generation = kInitialProtectionGeneration; generation < kMaxProtectionGeneration;
       ++generation) {
    table_.AdvanceProtectionGeneration();
  }
  ASSERT_EQ(table_.CurrentProtectionGeneration(), kMaxProtectionGeneration);

  auto last = first;
  ++last;
  last->Init(kKey2, HAND_ZERO, 0);
  last->UpdateProven(MateLen{7}, 0, MOVE_NONE, true, table_.CurrentProtectionGeneration());

  table_.AdvanceProtectionGeneration();

  EXPECT_EQ(table_.CurrentProtectionGeneration(), kInitialProtectionGeneration);
  EXPECT_EQ(first->StoredProtectionGeneration(), 0);
  EXPECT_EQ(last->StoredProtectionGeneration(), 0);
}

TEST_F(RegularTableTest, CalculateHashRateEmpty) {
  EXPECT_EQ(table_.CalculateHashRate(), 0.0);
}

TEST(RegularTableHashRateTest, DefaultIsEmpty) {
  RegularTable table;

  EXPECT_EQ(table.Capacity(), 0U);
  EXPECT_EQ(table.CalculateHashRate(), 0.0);
  table.Clear();
  EXPECT_EQ(table.Capacity(), 0U);
}

TEST(RegularTableHashRateTest, SmallestTable) {
  RegularTable table{1};

  EXPECT_EQ(table.Capacity(), RegularTable::kLevelEntries);
  EXPECT_EQ(table.CalculateHashRate(), 0.0);

  table.Candidates().First(kKey1)->Init(kKey1, HAND_ZERO, 0);
  EXPECT_NEAR(table.CalculateHashRate(), 1.0 / RegularTable::kLevelEntries, 1e-3);
}

TEST(RegularTableHashRateTest, SamplingVisitsSmallTablesEvenly) {
  constexpr std::array<std::size_t, 8> kCapacities{1, 2, 3, 432, 433, 434, 866, detail::kHashfullCalcEntries - 1};

  for (const std::size_t capacity : kCapacities) {
    const std::size_t stride = detail::SamplingStride(capacity);
    std::vector<std::size_t> sample_counts(capacity);
    std::size_t idx = 0;
    for (std::size_t i = 0; i < detail::kHashfullCalcEntries; ++i) {
      sample_counts[idx]++;
      idx = (idx + stride) % capacity;
    }

    const auto [min_itr, max_itr] = std::minmax_element(sample_counts.begin(), sample_counts.end());
    EXPECT_EQ(std::gcd(stride, capacity), 1) << "capacity=" << capacity;
    EXPECT_GT(*min_itr, 0) << "capacity=" << capacity;
    EXPECT_LE(*max_itr - *min_itr, 1) << "capacity=" << capacity;
  }
}

TEST_F(RegularTableTest, CalculateHashRateNormal) {
  auto p1 = table_.Candidates().First(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  (++p1)->Init(kKey2, HAND_ZERO, 0);

  EXPECT_NEAR(table_.CalculateHashRate(), 2.0 / num_entries_, 1e-3);
}

TEST(RegularTableConcurrencyTest, SameKeyWritersKeepSingleEntry) {
  constexpr std::size_t kCapacity = 64;
  constexpr std::size_t kWriterCount = 8;
  RegularTable table{kCapacity * RegularTable::kSizePerEntry};
  Context context;
  context.board_key = 0x334334;
  context.path_key = 0x334334334;
  context.hand = MakeHand<PAWN, LANCE>();
  context.depth = 42;
  context.protection_generation = table.CurrentProtectionGeneration();
  context.candidates = table.Candidates();
  const auto result = SearchResult::MakeProven(context.hand, MateLen{7}, 0);
  const auto repetition_store = [](Key, Depth) {};

  std::atomic<std::size_t> ready{0};
  std::atomic<bool> start{false};
  std::vector<std::thread> writers;
  for (std::size_t i = 0; i < kWriterCount; ++i) {
    writers.emplace_back([&] {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (std::size_t repeat = 0; repeat < 200; ++repeat) {
        AccessStrategy::Store(context, result, repetition_store);
      }
    });
  }
  while (ready.load(std::memory_order_acquire) != kWriterCount) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);
  for (auto& writer : writers) {
    writer.join();
  }

  std::size_t matches = 0;
  auto entry = table.Candidates().First(0);
  for (std::size_t i = 0; i < table.Capacity(); ++i, ++entry) {
    const auto snapshot = entry->LoadSnapshot();
    matches += !snapshot.IsNull() && snapshot.IsFor(context.board_key, context.hand);
  }
  EXPECT_EQ(matches, 1);
}

TEST_F(RegularTableTest, Capacity) {
  EXPECT_EQ(table_.Capacity(), num_entries_);
}

TEST_F(RegularTableTest, RestoreUndoRevertsRecordedWritesInRange) {
  auto first = table_.Candidates().First(0);
  auto second = first;
  ++second;
  first->Init(kKey1, HAND_ZERO, 0);
  first->UpdateProven(MateLen{7}, 0);
  Entry outside;

  EntryUndoLog log;
  table_.SetUndoRange(log);
  tl_entry_undo_log = &log;
  first->lock();
  first->UpdateProven(MateLen{5}, 0);
  first->unlock();
  second->lock();
  second->Init(kKey2, HAND_ZERO, 0);
  second->unlock();
  // 表の外の entry は記録しない。
  outside.lock();
  outside.Init(kKey3, HAND_ZERO, 0);
  outside.unlock();
  tl_entry_undo_log = nullptr;

  EXPECT_EQ(log.records.size(), 2);
  table_.RestoreUndo(log);
  EXPECT_EQ(first->ProvenLen(), MateLen{7});
  EXPECT_TRUE(second->IsNull());
  EXPECT_TRUE(outside.IsFor(kKey3));
}

TEST_F(RegularTableTest, UndoRecordsEachSlotOnlyOncePerScope) {
  auto first = table_.Candidates().First(0);
  first->Init(kKey1, HAND_ZERO, 0);
  first->UpdateProven(MateLen{7}, 0);

  EntryUndoLog log;
  table_.SetUndoRange(log);
  tl_entry_undo_log = &log;
  for (int i = 0; i < 5; ++i) {
    first->lock();
    first->UpdateProven(MateLen{static_cast<std::uint32_t>(5 - i)}, 0);
    first->unlock();
  }
  tl_entry_undo_log = nullptr;

  EXPECT_EQ(log.records.size(), 1);
  table_.RestoreUndo(log);
  EXPECT_EQ(first->ProvenLen(), MateLen{7});
}

}  // namespace komori::tt
