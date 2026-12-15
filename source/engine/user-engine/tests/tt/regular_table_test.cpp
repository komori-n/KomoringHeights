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
constexpr Key kKey4 = 0x334334334334;
constexpr Key kKey5 = 0x334334334334334;
constexpr Key kKey6 = 0x3343343343343343;
constexpr Key kKey7 = 0x3343343343343344;
constexpr Key kKey8 = 0x3343343343343345;
constexpr Key kKey9 = 0x3343343343343346;
constexpr Key kKey10 = 0x3343343343343347;
constexpr std::uint32_t kSmallTableEntries = 10;
constexpr std::uint32_t kPressureTableEntries = 12;

bool ContainsKey(const RegularTable& table, Key key, std::uint32_t num_entries) {
  auto ptr = table.PointerOf(key);
  for (std::uint32_t i = 0; i < num_entries && !ptr->IsNull(); ++i, ++ptr) {
    if (ptr->IsFor(key)) {
      return true;
    }
  }

  return false;
}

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
  table_.PointerOf(0)->Init(kKey1, HAND_ZERO, 0);
  EXPECT_FALSE(table_.PointerOf(0)->IsNull());

  table_.Resize(334);
  auto ptr = table_.PointerOf(0);
  for (std::size_t i = 0; i < table_.Capacity(); ++i, ++ptr) {
    EXPECT_TRUE(ptr->IsNull());
  }
}

TEST_F(RegularTableTest, Clear) {
  table_.PointerOf(0)->Init(kKey1, HAND_ZERO, 0);
  EXPECT_FALSE(table_.PointerOf(0)->IsNull());

  table_.Clear();
  EXPECT_TRUE(table_.PointerOf(0)->IsNull());
}

TEST_F(RegularTableTest, AdvanceProtectionGenerationBumpsGenerationWithoutScanningEntries) {
  const ProtectionGeneration generation = table_.CurrentProtectionGeneration();
  auto entry = table_.PointerOf(kKey1);
  entry->Init(kKey1, HAND_ZERO, 0);
  entry->UpdateProven(MateLen{7}, 0, MOVE_NONE, true, generation);

  table_.AdvanceProtectionGeneration();

  EXPECT_EQ(table_.CurrentProtectionGeneration(), generation + 1);
  EXPECT_EQ(entry->StoredProtectionGeneration(), generation);
  EXPECT_FALSE(entry->IsProtected(table_.CurrentProtectionGeneration()));
}

TEST_F(RegularTableTest, AdvanceProtectionGenerationClearsStoredGenerationsBeforeWraparound) {
  auto first = table_.PointerOf(kKey1);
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

TEST_F(RegularTableTest, PointerOf) {
  const auto p1 = table_.PointerOf(kKey1);
  const auto p2 = table_.PointerOf(kKey1);
  EXPECT_EQ(&*p1, &*p2);
}

TEST_F(RegularTableTest, PointerOfConst) {
  const RegularTable& ctable = table_;
  const auto p1 = ctable.PointerOf(kKey1);
  const auto p2 = table_.PointerOf(kKey1);
  EXPECT_EQ(&*p1, &*p2);
}

TEST_F(RegularTableTest, CalculateHashRateEmpty) {
  EXPECT_EQ(table_.CalculateHashRate(), 0.0);
}

TEST(RegularTableHashRateTest, SingleEntryTable) {
  RegularTable table;

  EXPECT_EQ(table.Capacity(), 1);
  EXPECT_EQ(table.CalculateHashRate(), 0.0);

  table.PointerOf(kKey1)->Init(kKey1, HAND_ZERO, 0);
  EXPECT_EQ(table.CalculateHashRate(), 1.0);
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
  auto p1 = table_.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  (++p1)->Init(kKey2, HAND_ZERO, 0);

  EXPECT_NEAR(table_.CalculateHashRate(), 2.0 / num_entries_, 1e-3);
}

TEST_F(RegularTableTest, CollectGarbage) {
  auto p1 = table_.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  p1->UpdateUnknown(334, 334, 334);
  (++p1)->Init(kKey2, HAND_ZERO, 0);
  (++p1)->Init(kKey3, HAND_ZERO, 0);

  const auto stats = table_.CollectGarbage(0.5, BLACK);
  EXPECT_NEAR(table_.CalculateHashRate(), 2.0 / num_entries_, 1e-3);
  EXPECT_EQ(stats.final_entries, 0);
  EXPECT_EQ(stats.proven_entries, 0);
  EXPECT_EQ(stats.disproven_entries, 0);
  EXPECT_EQ(stats.non_final_entries, 3);
  EXPECT_EQ(stats.target_removed_entries, 1);
  EXPECT_EQ(stats.target_non_final_entries, 1);
  EXPECT_EQ(stats.removed_entries, 1);
  EXPECT_EQ(stats.removed_non_final_entries, 1);
  EXPECT_EQ(stats.UsedBefore(), 3);
  EXPECT_EQ(stats.UsedAfter(), 2);
  EXPECT_EQ(stats.FinalAfter(), 0);
  EXPECT_EQ(stats.RemovalDeficit(), 0);
}

TEST_F(RegularTableTest, CollectGarbageReportsProgress) {
  auto p = table_.PointerOf(kKey1);
  p->Init(kKey1, HAND_ZERO, 0);

  int calls = 0;
  table_.CollectGarbage(0.5, BLACK, /*keep_proven=*/false, [&calls] { ++calls; });
  EXPECT_GT(calls, 0);
}

TEST(RegularTableGarbageCollectTest, CompactsAcrossCircularBoundary) {
  constexpr std::size_t kCapacity = 6;
  constexpr Depth kPayloadDepth = 23;
  constexpr Key kRemovedAt0 = 0x0000'0001'0000'0000ULL;  // 本来位置 0
  constexpr Key kKeptAt1 = 0x0000'0002'0000'0000ULL;     // 本来位置 0
  constexpr Key kKeptAt2 = 0x0000'0003'e000'0000ULL;     // 本来位置 5
  constexpr Key kRemovedAt4 = 0x0000'0004'b000'0000ULL;  // 本来位置 4
  constexpr Key kKeptAt5 = 0x0000'0005'b000'0000ULL;     // 本来位置 4
  const Hand payload_hand = MakeHand<PAWN, LANCE>();
  const Move payload_move = make_move(SQ_53, SQ_52, B_PAWN);
  RegularTable table{kCapacity * RegularTable::kSizePerEntry};

  auto p = table.PointerOf(0);
  p->Init(kRemovedAt0, HAND_ZERO, 0);
  (++p)->Init(kKeptAt1, payload_hand, kPayloadDepth);
  p->SetPossibleRepetition();
  p->UpdateProven(MateLen{7}, 3, payload_move, true, table.CurrentProtectionGeneration());
  (++p)->Init(kKeptAt2, HAND_ZERO, 0);
  p->UpdateProven(MateLen{1}, 0);
  ++p;  // 位置 3 は GC 前から Null のまま残す。
  (++p)->Init(kRemovedAt4, HAND_ZERO, 0);
  (++p)->Init(kKeptAt5, HAND_ZERO, 0);
  p->UpdateProven(MateLen{1}, 0);

  const auto stats = table.CollectGarbage(0.4, BLACK);

  EXPECT_EQ(stats.removed_entries, 2);
  EXPECT_TRUE(ContainsKey(table, kKeptAt1, kCapacity));
  EXPECT_TRUE(ContainsKey(table, kKeptAt2, kCapacity));
  EXPECT_TRUE(ContainsKey(table, kKeptAt5, kCapacity));
  EXPECT_FALSE(ContainsKey(table, kRemovedAt0, kCapacity));
  EXPECT_FALSE(ContainsKey(table, kRemovedAt4, kCapacity));

  const auto moved = table.PointerOf(kKeptAt1)->LoadSnapshot();
  EXPECT_EQ(moved.BoardKey(), kKeptAt1);
  EXPECT_EQ(moved.GetHand(), payload_hand);
  EXPECT_EQ(moved.MinDepth(), kPayloadDepth);
  EXPECT_TRUE(moved.IsProven());
  EXPECT_FALSE(moved.IsDisproven());
  EXPECT_EQ(moved.SearchedLen(), MateLen{7});
  EXPECT_EQ(moved.ProvenLen(), MateLen{7});
  EXPECT_EQ(moved.PvMove16(), Move16{payload_move});
  EXPECT_EQ(moved.Pn(), 0);
  EXPECT_EQ(moved.Dn(), kInfinitePnDn);
  EXPECT_EQ(moved.Unused(), 3);
  EXPECT_TRUE(moved.IsPossibleRepetition());
  EXPECT_EQ(moved.StoredProtectionGeneration(), table.CurrentProtectionGeneration());
  EXPECT_TRUE(moved.IsProtected(table.CurrentProtectionGeneration()));
}

TEST(RegularTableGarbageCollectTest, CompactsFullTableAcrossCircularBoundary) {
  constexpr std::size_t kCapacity = 6;
  constexpr Key kRemovedAt0 = 0x0000'0001'0000'0000ULL;  // 本来位置 0
  constexpr Key kKeptAt1 = 0x0000'0002'0000'0000ULL;     // 本来位置 0
  constexpr Key kKeptAt2 = 0x0000'0003'e000'0000ULL;     // 本来位置 5
  constexpr Key kKeptAt3 = 0x0000'0004'6000'0000ULL;     // 本来位置 2
  constexpr Key kRemovedAt4 = 0x0000'0005'b000'0000ULL;  // 本来位置 4
  constexpr Key kKeptAt5 = 0x0000'0006'b000'0000ULL;     // 本来位置 4
  RegularTable table{kCapacity * RegularTable::kSizePerEntry};

  auto p = table.PointerOf(0);
  p->Init(kRemovedAt0, HAND_ZERO, 0);
  (++p)->Init(kKeptAt1, HAND_ZERO, 0);
  p->UpdateProven(MateLen{1}, 0);
  (++p)->Init(kKeptAt2, HAND_ZERO, 0);
  p->UpdateProven(MateLen{1}, 0);
  (++p)->Init(kKeptAt3, HAND_ZERO, 0);
  p->UpdateProven(MateLen{1}, 0);
  (++p)->Init(kRemovedAt4, HAND_ZERO, 0);
  (++p)->Init(kKeptAt5, HAND_ZERO, 0);
  p->UpdateProven(MateLen{1}, 0);

  const auto stats = table.CollectGarbage(1.0 / 3.0, BLACK);

  EXPECT_EQ(stats.removed_entries, 2);
  EXPECT_TRUE(ContainsKey(table, kKeptAt1, kCapacity));
  EXPECT_TRUE(ContainsKey(table, kKeptAt2, kCapacity));
  EXPECT_TRUE(ContainsKey(table, kKeptAt3, kCapacity));
  EXPECT_TRUE(ContainsKey(table, kKeptAt5, kCapacity));
  EXPECT_FALSE(ContainsKey(table, kRemovedAt0, kCapacity));
  EXPECT_FALSE(ContainsKey(table, kRemovedAt4, kCapacity));
}

TEST_F(RegularTableTest, CollectGarbageUsedAfterCountsCompactedTombstones) {
  // tombstone (OR 側) は GC の削除対象選別では後回しになり、compaction で初めて取り除かれる。
  auto p = table_.PointerOf(kKey1);
  for (int i = 0; i < 6; ++i, ++p) {
    const bool tombstone = i < 2;
    p->Init(kKey1 + (tombstone ? 0 : 1) + static_cast<Key>(2 * i), HAND_ZERO, 0);
    p->UpdateUnknown(334, 334, 334);
    if (tombstone) {
      p->InvalidateBoardKey();
    }
  }

  const auto stats = table_.CollectGarbage(0.1, BLACK);

  EXPECT_EQ(stats.UsedBefore(), 6);
  EXPECT_EQ(stats.removed_entries, 3);
  EXPECT_EQ(stats.UsedAfter(), 3);
  EXPECT_NEAR(table_.CalculateHashRate(), 3.0 / num_entries_, 1e-3);
}

TEST_F(RegularTableTest, CollectGarbageKeepsFinalEntries) {
  auto p1 = table_.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  p1->UpdateUnknown(334, 334, 334);
  (++p1)->Init(kKey2, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey3, HAND_ZERO, 0);

  const auto stats = table_.CollectGarbage(0.5, BLACK);

  EXPECT_TRUE(ContainsKey(table_, kKey2, num_entries_));
  EXPECT_EQ(stats.final_entries, 1);
  EXPECT_EQ(stats.proven_entries, 1);
  EXPECT_EQ(stats.disproven_entries, 0);
  EXPECT_EQ(stats.non_final_entries, 2);
  EXPECT_EQ(stats.target_removed_entries, 1);
  EXPECT_EQ(stats.target_non_final_entries, 1);
  EXPECT_EQ(stats.removed_entries, 1);
  EXPECT_EQ(stats.removed_non_final_entries, 1);
  EXPECT_EQ(stats.FinalAfter(), 1);
  EXPECT_EQ(stats.RemovalDeficit(), 0);
}

TEST_F(RegularTableTest, CollectGarbageUsesFinalEntriesToMeetTarget) {
  auto p1 = table_.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey2, HAND_ZERO, 0);
  p1->UpdateDisproven();

  const auto stats = table_.CollectGarbage(0.5, BLACK);

  EXPECT_TRUE(ContainsKey(table_, kKey1, num_entries_));
  EXPECT_FALSE(ContainsKey(table_, kKey2, num_entries_));
  EXPECT_FALSE(stats.removed_none);
  EXPECT_EQ(stats.final_entries, 2);
  EXPECT_EQ(stats.proven_entries, 1);
  EXPECT_EQ(stats.disproven_entries, 1);
  EXPECT_EQ(stats.target_removed_entries, 1);
  EXPECT_EQ(stats.target_non_final_entries, 0);
  EXPECT_EQ(stats.target_disproven_entries, 1);
  EXPECT_EQ(stats.target_proven_entries, 0);
  EXPECT_EQ(stats.removed_non_final_entries, 0);
  EXPECT_EQ(stats.removed_disproven_entries, 1);
  EXPECT_EQ(stats.removed_proven_entries, 0);
  EXPECT_EQ(stats.non_final_entries, 0);
  EXPECT_EQ(stats.removed_entries, 1);
  EXPECT_EQ(stats.UsedBefore(), 2);
  EXPECT_EQ(stats.UsedAfter(), 1);
  EXPECT_EQ(stats.FinalAfter(), 1);
  EXPECT_EQ(stats.RemovalDeficit(), 0);
}

TEST_F(RegularTableTest, CollectGarbageRemovesRequestedDisprovenFraction) {
  auto p1 = table_.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey2, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey3, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey4, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey5, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey6, HAND_ZERO, 0);
  p1->UpdateDisproven();

  const auto stats = table_.CollectGarbage(0.5, BLACK);

  EXPECT_TRUE(ContainsKey(table_, kKey1, num_entries_));
  EXPECT_EQ(stats.final_entries, 6);
  EXPECT_EQ(stats.proven_entries, 1);
  EXPECT_EQ(stats.disproven_entries, 5);
  EXPECT_EQ(stats.non_final_entries, 0);
  EXPECT_EQ(stats.sampled_disproven_entries, 5);
  EXPECT_EQ(stats.target_removed_entries, 3);
  EXPECT_EQ(stats.target_non_final_entries, 0);
  EXPECT_EQ(stats.target_disproven_entries, 3);
  EXPECT_EQ(stats.target_proven_entries, 0);
  EXPECT_EQ(stats.removed_entries, 3);
  EXPECT_EQ(stats.removed_non_final_entries, 0);
  EXPECT_EQ(stats.removed_disproven_entries, 3);
  EXPECT_EQ(stats.removed_proven_entries, 0);
  EXPECT_EQ(stats.disproven_min_depth_threshold, 0);
  EXPECT_EQ(stats.UsedBefore(), 6);
  EXPECT_EQ(stats.UsedAfter(), 3);
  EXPECT_EQ(stats.FinalAfter(), 3);
  EXPECT_EQ(stats.RemovalDeficit(), 0);
  EXPECT_FALSE(stats.removed_none);
}

TEST_F(RegularTableTest, CollectGarbageRemovesShortProvenRegardlessOfOrAnd) {
  // 偶数 key が OR、奇数 key が AND。OR/AND を区別せず手数の短い証明から削除する。
  constexpr std::array<int, 6> kLens{1, 2, 3, 4, 9, 10};
  auto p = table_.PointerOf(kKey1);
  for (Key key = 0x100; key < 0x106; ++key, ++p) {
    p->Init(key, HAND_ZERO, 0);
    p->UpdateProven(MateLen{static_cast<std::uint16_t>(kLens[key - 0x100])}, 0);
  }

  const auto stats = table_.CollectGarbage(0.5, BLACK);

  for (Key key = 0x100; key < 0x106; ++key) {
    EXPECT_EQ(ContainsKey(table_, key, num_entries_), key >= 0x103) << key;
  }
  EXPECT_EQ(stats.removed_proven_entries, 3);
  EXPECT_EQ(stats.RemovalDeficit(), 0);
}

TEST_F(RegularTableTest, CollectGarbageRemovesShortRootSideProvenBeforeLongDeepProven) {
  // 手数が同じなら深いものから削除する。深さより手数を優先する。
  struct Spec {
    Key key;
    Depth depth;
    std::uint16_t len;
    bool kept;
  };
  constexpr std::array<Spec, 6> kSpecs{{
      {0x100, 10, 3, false},
      {0x102, 10, 3, true},
      {0x104, 300, 3, false},
      {0x106, 300, 3, false},
      {0x108, 300, 9, true},
      {0x10A, 300, 9, true},
  }};
  auto p = table_.PointerOf(kKey1);
  for (const auto& spec : kSpecs) {
    p->Init(spec.key, HAND_ZERO, spec.depth);
    p->UpdateProven(MateLen{spec.len}, 0);
    ++p;
  }

  const auto stats = table_.CollectGarbage(0.5, BLACK);

  for (const auto& spec : kSpecs) {
    EXPECT_EQ(ContainsKey(table_, spec.key, num_entries_), spec.kept) << spec.key;
  }
  EXPECT_EQ(stats.removed_proven_entries, 3);
}

TEST_F(RegularTableTest, RepeatedFinalOnlyGarbageCollectionRemovesRequestedFraction) {
  for (Key round = 0; round < 5; ++round) {
    auto p = table_.PointerOf(0);
    for (std::uint32_t i = 0; i < num_entries_; ++i, ++p) {
      if (p->IsNull()) {
        const Key key = 0x1000 + round * num_entries_ + i;
        p->Init(key, HAND_ZERO, 0);
        p->UpdateDisproven();
      }
    }

    const auto stats = table_.CollectGarbage(0.4, BLACK);
    EXPECT_EQ(stats.RemovalDeficit(), 0);
    EXPECT_EQ(stats.removed_entries, 4);
    EXPECT_EQ(stats.UsedAfter(), 6);
  }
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
  context.range_begin = table.PointerOf(context.board_key);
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
  auto entry = table.PointerOf(0);
  for (std::size_t i = 0; i < table.Capacity(); ++i, ++entry) {
    const auto snapshot = entry->LoadSnapshot();
    matches += !snapshot.IsNull() && snapshot.IsFor(context.board_key, context.hand);
  }
  EXPECT_EQ(matches, 1);
}

TEST(RegularTableConcurrencyTest, StoreSurvivesGarbageCollectionCompactionAndTombstoneReuse) {
  constexpr std::size_t kCapacity = 128;
  constexpr std::size_t kWriterCount = 4;
  RegularTable table{kCapacity * RegularTable::kSizePerEntry};
  const auto repetition_store = [](Key, Depth) {};

  for (Key key = 2; key < 130; key += 2) {
    Context fill_context;
    fill_context.board_key = key << 32;
    fill_context.path_key = fill_context.board_key;
    fill_context.hand = HAND_ZERO;
    fill_context.depth = 10;
    fill_context.protection_generation = table.CurrentProtectionGeneration();
    fill_context.range_begin = table.PointerOf(fill_context.board_key);
    AccessStrategy::Store(fill_context, SearchResult::MakeUnknown(2, 3), repetition_store);
  }

  Context context;
  context.board_key = 0x334334;
  context.path_key = 0x334334334;
  context.hand = MakeHand<PAWN, LANCE, GOLD>();
  context.depth = 42;
  context.protection_generation = table.CurrentProtectionGeneration();
  context.range_begin = table.PointerOf(context.board_key);
  const Hand specific_hand = MakeHand<PAWN, LANCE>();
  const Hand general_hand = MakeHand<PAWN>();
  const auto specific_result = SearchResult::MakeProven(specific_hand, MateLen{7}, 0);
  const auto general_result = SearchResult::MakeProven(general_hand, MateLen{9}, 0);

  std::atomic<std::size_t> ready{0};
  std::atomic<bool> start{false};
  std::vector<std::thread> writers;
  for (std::size_t writer_id = 0; writer_id < kWriterCount; ++writer_id) {
    writers.emplace_back([&, writer_id] {
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (std::size_t repeat = 0; repeat < 300; ++repeat) {
        const auto& result = (repeat + writer_id) % 2 == 0 ? specific_result : general_result;
        AccessStrategy::Store(context, result, repetition_store);
      }
    });
  }
  std::thread collector{[&] {
    ready.fetch_add(1, std::memory_order_release);
    while (!start.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    for (std::size_t repeat = 0; repeat < 50; ++repeat) {
      table.CollectGarbage(0.25, BLACK);
    }
  }};

  while (ready.load(std::memory_order_acquire) != kWriterCount + 1) {
    std::this_thread::yield();
  }
  start.store(true, std::memory_order_release);
  for (auto& writer : writers) {
    writer.join();
  }
  collector.join();

  AccessStrategy::Store(context, specific_result, repetition_store);
  AccessStrategy::Store(context, general_result, repetition_store);
  std::size_t general_matches = 0;
  std::size_t specific_matches = 0;
  auto entry = table.PointerOf(0);
  for (std::size_t i = 0; i < table.Capacity(); ++i, ++entry) {
    const auto snapshot = entry->LoadSnapshot();
    general_matches += !snapshot.IsNull() && snapshot.IsFor(context.board_key, general_hand);
    specific_matches += !snapshot.IsNull() && snapshot.IsFor(context.board_key, specific_hand);
  }
  EXPECT_EQ(general_matches, 1);
  EXPECT_EQ(specific_matches, 1);
}

TEST_F(RegularTableTest, CollectGarbageKeepsProtectedEntriesUnderPressure) {
  auto p1 = table_.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0, MOVE_NONE, true);
  (++p1)->Init(kKey2, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey3, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey4, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey5, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey6, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);

  const auto stats = table_.CollectGarbage(0.5, BLACK);

  EXPECT_TRUE(ContainsKey(table_, kKey1, num_entries_));
  EXPECT_TRUE(table_.PointerOf(kKey1)->IsProtected(table_.CurrentProtectionGeneration()));
  EXPECT_EQ(stats.final_entries, 6);
  EXPECT_EQ(stats.proven_entries, 6);
  EXPECT_EQ(stats.sampled_proven_entries, 5);
  EXPECT_EQ(stats.target_removed_entries, 3);
  EXPECT_EQ(stats.removed_entries, 3);
  EXPECT_EQ(stats.removed_proven_entries, 3);
  EXPECT_EQ(stats.UsedAfter(), 3);
  EXPECT_EQ(stats.RemovalDeficit(), 0);
}

TEST_F(RegularTableTest, CollectGarbageCanRemovePreviousGeneration) {
  auto entry = table_.PointerOf(kKey1);
  entry->Init(kKey1, HAND_ZERO, 0);
  entry->UpdateProven(MateLen{7}, 0, MOVE_NONE, true, table_.CurrentProtectionGeneration());
  table_.AdvanceProtectionGeneration();

  const auto stats = table_.CollectGarbage(0.5, BLACK);

  EXPECT_FALSE(ContainsKey(table_, kKey1, num_entries_));
  EXPECT_EQ(stats.removed_entries, 1);
}

TEST(RegularTableGarbageCollectTest, SamplesAtMostFixedNumberOfEntries) {
  constexpr std::size_t kNumEntries = detail::kGcSamplingEntries + 100;
  constexpr Key kHashRange = Key{1} << 32;
  RegularTable table{kNumEntries * RegularTable::kSizePerEntry};
  for (std::size_t i = 0; i < kNumEntries; ++i) {
    const Key key = static_cast<Key>(i) * kHashRange / kNumEntries + 1;
    table.PointerOf(key)->Init(key, HAND_ZERO, 0);
  }

  const auto stats = table.CollectGarbage(0.4, BLACK);

  EXPECT_EQ(stats.sampled_non_final_entries, detail::kGcSamplingEntries);
  EXPECT_EQ(stats.sampled_disproven_entries, 0);
  EXPECT_EQ(stats.sampled_proven_entries, 0);
  EXPECT_EQ(stats.scanned_entries, kNumEntries);
  EXPECT_GT(stats.removed_entries, stats.target_removed_entries * 95 / 100);
  EXPECT_LT(stats.removed_entries, stats.target_removed_entries * 105 / 100);
}

TEST(GarbageCollectStatsTest, DetectsGcPressure) {
  RegularTable::GarbageCollectStats stats{};
  stats.final_entries = 8;
  stats.non_final_entries = 2;
  stats.target_removed_entries = 5;
  stats.removed_entries = 1;
  stats.removed_none = true;

  EXPECT_TRUE(stats.IsUnderPressure(12));

  stats.removed_entries = 6;
  stats.removed_non_final_entries = 6;
  stats.removed_disproven_entries = 7;
  stats.removed_none = false;

  EXPECT_FALSE(stats.IsUnderPressure(12));
}

TEST_F(RegularTableTest, CollectGarbagePrioritizesOrDisprovenBeforeAndDisproven) {
  auto p1 = table_.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey2, HAND_ZERO, 1);
  p1->UpdateDisproven();
  (++p1)->Init(kKey3, HAND_ZERO, 2);
  p1->UpdateDisproven();
  (++p1)->Init(kKey4, HAND_ZERO, 10);
  p1->UpdateDisproven();
  (++p1)->Init(kKey5, HAND_ZERO, 11);
  p1->UpdateDisproven();
  (++p1)->Init(kKey6, HAND_ZERO, 12);
  p1->UpdateDisproven();

  const auto stats = table_.CollectGarbage(0.5, BLACK);

  EXPECT_TRUE(ContainsKey(table_, kKey1, num_entries_));
  EXPECT_TRUE(ContainsKey(table_, kKey2, num_entries_));
  EXPECT_FALSE(ContainsKey(table_, kKey3, num_entries_));
  EXPECT_FALSE(ContainsKey(table_, kKey4, num_entries_));
  EXPECT_FALSE(ContainsKey(table_, kKey5, num_entries_));
  EXPECT_TRUE(ContainsKey(table_, kKey6, num_entries_));
  EXPECT_EQ(stats.final_entries, 6);
  EXPECT_EQ(stats.proven_entries, 1);
  EXPECT_EQ(stats.disproven_entries, 5);
  EXPECT_EQ(stats.non_final_entries, 0);
  EXPECT_EQ(stats.sampled_disproven_entries, 5);
  EXPECT_EQ(stats.target_removed_entries, 3);
  EXPECT_EQ(stats.target_non_final_entries, 0);
  EXPECT_EQ(stats.target_disproven_entries, 3);
  EXPECT_EQ(stats.target_proven_entries, 0);
  EXPECT_EQ(stats.removed_entries, 3);
  EXPECT_EQ(stats.removed_non_final_entries, 0);
  EXPECT_EQ(stats.removed_disproven_entries, 3);
  EXPECT_EQ(stats.removed_proven_entries, 0);
  EXPECT_EQ(stats.disproven_min_depth_threshold, 2);
  EXPECT_EQ(stats.UsedBefore(), 6);
  EXPECT_EQ(stats.UsedAfter(), 3);
  EXPECT_EQ(stats.FinalAfter(), 3);
  EXPECT_EQ(stats.RemovalDeficit(), 0);
  EXPECT_FALSE(stats.removed_none);
}

TEST(RegularTableGarbageCollectTest, RemovesDisprovenAlongWithNonFinal) {
  RegularTable table;
  table.Resize(kPressureTableEntries * RegularTable::kSizePerEntry);
  const std::uint32_t num_entries = kPressureTableEntries;

  auto p1 = table.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey2, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey3, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey4, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey5, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey6, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey7, HAND_ZERO, 0);
  (++p1)->Init(kKey8, HAND_ZERO, 0);
  (++p1)->Init(kKey9, HAND_ZERO, 0);
  (++p1)->Init(kKey10, HAND_ZERO, 0);

  const auto stats = table.CollectGarbage(0.4, BLACK);

  EXPECT_EQ(stats.final_entries, 6);
  EXPECT_EQ(stats.disproven_entries, 6);
  EXPECT_EQ(stats.non_final_entries, 4);
  EXPECT_EQ(stats.target_removed_entries, 4);
  // 重みは non-final:disproven = 10:5。削除可能数との積は 4*10 : 6*5 なので 4 件は 3:1 に配分される。
  EXPECT_EQ(stats.target_non_final_entries, 3);
  EXPECT_EQ(stats.target_disproven_entries, 1);
  EXPECT_EQ(stats.target_proven_entries, 0);
  EXPECT_EQ(stats.removed_entries, 4);
  EXPECT_EQ(stats.removed_non_final_entries, 3);
  EXPECT_EQ(stats.removed_disproven_entries, 1);
  EXPECT_EQ(stats.removed_proven_entries, 0);
  EXPECT_EQ(stats.UsedBefore(), 10);
  EXPECT_EQ(stats.UsedAfter(), 6);
  EXPECT_TRUE(stats.IsUnderPressure(num_entries));
}

TEST(RegularTableGarbageCollectTest, RemovesRequestedNonFinalFraction) {
  RegularTable table;
  table.Resize(kPressureTableEntries * RegularTable::kSizePerEntry);
  const std::uint32_t num_entries = kPressureTableEntries;

  auto p1 = table.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey2, HAND_ZERO, 0);
  p1->UpdateDisproven();
  (++p1)->Init(kKey3, HAND_ZERO, 0);
  p1->UpdateUnknown(0, 1, 1);
  (++p1)->Init(kKey4, HAND_ZERO, 0);
  p1->UpdateUnknown(0, 1, 1);
  (++p1)->Init(kKey5, HAND_ZERO, 0);
  p1->UpdateUnknown(0, 1, 1);
  (++p1)->Init(kKey6, HAND_ZERO, 0);
  p1->UpdateUnknown(0, 1, 1);
  (++p1)->Init(kKey7, HAND_ZERO, 0);
  p1->UpdateUnknown(0, 1, 1);
  (++p1)->Init(kKey8, HAND_ZERO, 0);
  p1->UpdateUnknown(0, 1, 1);
  (++p1)->Init(kKey9, HAND_ZERO, 0);
  p1->UpdateUnknown(0, 1, 1);
  (++p1)->Init(kKey10, HAND_ZERO, 0);
  p1->UpdateUnknown(0, 1, 1);

  const auto stats = table.CollectGarbage(0.4, BLACK);

  EXPECT_TRUE(ContainsKey(table, kKey1, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey2, num_entries));
  EXPECT_FALSE(ContainsKey(table, kKey3, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey4, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey5, num_entries));
  EXPECT_FALSE(ContainsKey(table, kKey6, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey7, num_entries));
  EXPECT_FALSE(ContainsKey(table, kKey8, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey9, num_entries));
  EXPECT_FALSE(ContainsKey(table, kKey10, num_entries));
  EXPECT_EQ(stats.final_entries, 2);
  EXPECT_EQ(stats.non_final_entries, 8);
  EXPECT_EQ(stats.target_removed_entries, 4);
  EXPECT_EQ(stats.target_non_final_entries, 4);
  EXPECT_EQ(stats.target_disproven_entries, 0);
  EXPECT_EQ(stats.target_proven_entries, 0);
  EXPECT_EQ(stats.removed_entries, 4);
  EXPECT_EQ(stats.removed_non_final_entries, 4);
  EXPECT_EQ(stats.removed_disproven_entries, 0);
  EXPECT_EQ(stats.removed_proven_entries, 0);
  EXPECT_EQ(stats.UsedBefore(), 10);
  EXPECT_EQ(stats.UsedAfter(), 6);
}

TEST(RegularTableGarbageCollectTest, RemovesNonFinalThenDeepProven) {
  RegularTable table;
  table.Resize(kPressureTableEntries * RegularTable::kSizePerEntry);
  const std::uint32_t num_entries = kPressureTableEntries;

  auto p1 = table.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 1);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey2, HAND_ZERO, 2);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey3, HAND_ZERO, 3);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey4, HAND_ZERO, 4);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey5, HAND_ZERO, 10);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey6, HAND_ZERO, 11);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey7, HAND_ZERO, 12);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey8, HAND_ZERO, 13);
  p1->UpdateProven(MateLen{7}, 0);
  (++p1)->Init(kKey9, HAND_ZERO, 0);
  (++p1)->Init(kKey10, HAND_ZERO, 0);

  const auto stats = table.CollectGarbage(0.4, BLACK);

  EXPECT_TRUE(ContainsKey(table, kKey1, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey2, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey3, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey4, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey5, num_entries));
  EXPECT_TRUE(ContainsKey(table, kKey6, num_entries));
  EXPECT_FALSE(ContainsKey(table, kKey7, num_entries));
  EXPECT_FALSE(ContainsKey(table, kKey8, num_entries));
  EXPECT_FALSE(ContainsKey(table, kKey9, num_entries));
  EXPECT_FALSE(ContainsKey(table, kKey10, num_entries));
  EXPECT_EQ(stats.final_entries, 8);
  EXPECT_EQ(stats.proven_entries, 8);
  EXPECT_EQ(stats.disproven_entries, 0);
  EXPECT_EQ(stats.non_final_entries, 2);
  EXPECT_EQ(stats.sampled_proven_entries, 8);
  EXPECT_EQ(stats.target_removed_entries, 4);
  EXPECT_EQ(stats.target_non_final_entries, 2);
  EXPECT_EQ(stats.target_disproven_entries, 0);
  EXPECT_EQ(stats.target_proven_entries, 2);
  EXPECT_EQ(stats.removed_entries, 4);
  EXPECT_EQ(stats.removed_non_final_entries, 2);
  EXPECT_EQ(stats.removed_disproven_entries, 0);
  EXPECT_EQ(stats.removed_proven_entries, 2);
  EXPECT_EQ(stats.proven_min_depth_threshold, 12);
  EXPECT_EQ(stats.UsedBefore(), 10);
  EXPECT_EQ(stats.UsedAfter(), 6);
  EXPECT_EQ(stats.FinalAfter(), 6);
  EXPECT_TRUE(stats.IsUnderPressure(num_entries));
}

TEST_F(RegularTableTest, CollectGarbageRemovesShortProvenLenFirst) {
  auto p1 = table_.PointerOf(kKey1);
  p1->Init(kKey1, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{3}, 0);
  (++p1)->Init(kKey2, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{11}, 0);
  (++p1)->Init(kKey3, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{13}, 0);
  (++p1)->Init(kKey4, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{15}, 0);
  (++p1)->Init(kKey5, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{17}, 0);
  (++p1)->Init(kKey6, HAND_ZERO, 0);
  p1->UpdateProven(MateLen{19}, 0);

  const auto stats = table_.CollectGarbage(0.5, WHITE);

  EXPECT_FALSE(ContainsKey(table_, kKey1, num_entries_));
  EXPECT_FALSE(ContainsKey(table_, kKey2, num_entries_));
  EXPECT_FALSE(ContainsKey(table_, kKey3, num_entries_));
  EXPECT_TRUE(ContainsKey(table_, kKey4, num_entries_));
  EXPECT_TRUE(ContainsKey(table_, kKey5, num_entries_));
  EXPECT_TRUE(ContainsKey(table_, kKey6, num_entries_));
  EXPECT_EQ(stats.final_entries, 6);
  EXPECT_EQ(stats.proven_entries, 6);
  EXPECT_EQ(stats.target_proven_entries, 3);
  EXPECT_EQ(stats.removed_proven_entries, 3);
  EXPECT_EQ(stats.UsedAfter(), 3);
}

TEST_F(RegularTableTest, Capacity) {
  EXPECT_EQ(table_.Capacity(), num_entries_);
}

TEST(AllocateGcTargetsTest, SplitsByWeightTimesDeletableCount) {
  // 重み 10:5:1 × 削除可能数 100 は 1000:500:100。10 件のうち 6:3:0 を割り当て、端数 1 件は non-final へ回す。
  const auto targets = detail::AllocateGcTargets(10, {100, 100, 100});
  EXPECT_EQ(targets, (std::array<std::size_t, 3>{7, 3, 0}));
}

TEST(AllocateGcTargetsTest, RedistributesWhenKindIsExhausted) {
  // 目標が削除可能数の総和を超えるときは、全種別を使い切る。
  const auto targets = detail::AllocateGcTargets(300, {2, 100, 100});
  EXPECT_EQ(targets, (std::array<std::size_t, 3>{2, 100, 100}));
}

TEST(AllocateGcTargetsTest, ExhaustedKindLeavesRemainderToOtherKinds) {
  // non-final が 2 件しかないので、残りは disproven/proven へ重み比で再配分する。
  const auto targets = detail::AllocateGcTargets(60, {2, 100, 100});
  EXPECT_LE(targets[0], 2);
  EXPECT_EQ(targets[0] + targets[1] + targets[2], 60);
  EXPECT_GT(targets[1], targets[2]);
}

TEST(AllocateGcTargetsTest, UsesOnlyKindsWithDeletableEntries) {
  EXPECT_EQ(detail::AllocateGcTargets(5, {0, 0, 9}), (std::array<std::size_t, 3>{0, 0, 5}));
  EXPECT_EQ(detail::AllocateGcTargets(5, {0, 0, 0}), (std::array<std::size_t, 3>{0, 0, 0}));
}

TEST(AllocateGcTargetsTest, KeepProvenWeightsNeverAllocateProvenWhileOthersRemain) {
  EXPECT_EQ(detail::kGcKeepProvenKindWeights, (std::array<std::size_t, 3>{10, 5, 0}));
  // proven の重みは 0 なので、non-final と disproven で目標をまかなえる間は proven へ配分しない。
  const auto targets = detail::AllocateGcTargets(60, {2, 100, 100}, detail::kGcKeepProvenKindWeights);
  EXPECT_EQ(targets[0], 2);
  EXPECT_EQ(targets[1], 58);
  EXPECT_EQ(targets[2], 0);
  // 通常の重みでは同じ入力で proven にも配分する。
  EXPECT_GT(detail::AllocateGcTargets(60, {2, 100, 100})[2], 0);
}

TEST(AllocateGcTargetsTest, KeepProvenWeightsFallBackToProvenWhenOthersExhausted) {
  const auto targets = detail::AllocateGcTargets(10, {2, 3, 100}, detail::kGcKeepProvenKindWeights);
  EXPECT_EQ(targets, (std::array<std::size_t, 3>{2, 3, 5}));
}

namespace {
// proven 8 件 + non-final 2 件の表を作る。
void FillProvenAndNonFinal(RegularTable& table) {
  const std::array<Key, 10> keys{kKey1, kKey2, kKey3, kKey4, kKey5, kKey6, kKey7, kKey8, kKey9, kKey10};
  auto p = table.PointerOf(kKey1);
  for (std::size_t i = 0; i < keys.size(); ++i, ++p) {
    p->Init(keys[i], HAND_ZERO, 0);
    if (i < 8) {
      p->UpdateProven(MateLen{7}, 0);
    }
  }
}
}  // namespace

TEST_F(RegularTableTest, CollectGarbageKeepProvenRemovesOnlyNonFinal) {
  FillProvenAndNonFinal(table_);

  const auto stats = table_.CollectGarbage(0.2, BLACK, /*keep_proven=*/true);

  EXPECT_EQ(stats.target_removed_entries, 2);
  EXPECT_EQ(stats.target_proven_entries, 0);
  EXPECT_EQ(stats.removed_proven_entries, 0);
  EXPECT_EQ(stats.removed_non_final_entries, 2);
  EXPECT_FALSE(ContainsKey(table_, kKey9, num_entries_));
  EXPECT_FALSE(ContainsKey(table_, kKey10, num_entries_));
  EXPECT_EQ(stats.UsedAfter(), 8);
  EXPECT_EQ(stats.FinalAfter(), 8);
}

TEST_F(RegularTableTest, CollectGarbageWithoutKeepProvenRemovesProven) {
  FillProvenAndNonFinal(table_);

  const auto stats = table_.CollectGarbage(0.4, BLACK, /*keep_proven=*/false);

  EXPECT_EQ(stats.target_removed_entries, 4);
  EXPECT_GT(stats.target_proven_entries, 0);
  EXPECT_GT(stats.removed_proven_entries, 0);
  EXPECT_EQ(stats.removed_entries, 4);
}

TEST_F(RegularTableTest, CollectGarbageKeepProvenRemovesProvenOnlyWhenNothingElseRemains) {
  FillProvenAndNonFinal(table_);

  const auto stats = table_.CollectGarbage(0.4, BLACK, /*keep_proven=*/true);

  EXPECT_EQ(stats.removed_non_final_entries, 2);
  EXPECT_EQ(stats.removed_proven_entries, 2);
  EXPECT_EQ(stats.removed_entries, 4);
}

TEST_F(RegularTableTest, RestoreUndoRevertsRecordedWritesInRange) {
  auto first = table_.PointerOf(0);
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
  auto first = table_.PointerOf(0);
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
