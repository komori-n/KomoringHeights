#include "komori/tt/repetition_table.hpp"

#include <limits>

#include <gtest/gtest.h>

namespace komori::tt {
namespace {
constexpr Key kPathKey1 = 0x334;
constexpr Key kPathKey2 = 0x3344334;
constexpr Depth kDepth1 = 334;
constexpr Depth kDepth2 = 3340;

constexpr Key KeyForIndex(std::size_t index, std::uint32_t offset = 1, std::uint32_t serial = 0) {
  constexpr std::uint64_t kKeyRange = std::uint64_t{1} << 32;
  return static_cast<Key>((static_cast<std::uint64_t>(serial) << 32) | ((kKeyRange * index + 19) / 20 + offset));
}

constexpr Key KeyForTableIndex(std::size_t table_size, std::size_t index, std::uint32_t serial) {
  constexpr std::uint64_t kKeyRange = std::uint64_t{1} << 32;
  const auto key_low = (kKeyRange * index + table_size - 1) / table_size + 1;
  return static_cast<Key>((static_cast<std::uint64_t>(serial) << 32) | key_low);
}

class RepetitionTableTest : public testing::Test {
 public:
  void SetUp() override { table_.Resize(334); }

  RepetitionTable table_;
};
}  // namespace

TEST_F(RepetitionTableTest, Resize) {
  table_.Insert(kPathKey1, kDepth1);
  EXPECT_TRUE(table_.Contains(kPathKey1));

  table_.Resize(334);
  EXPECT_FALSE(table_.Contains(kPathKey1));
}

TEST_F(RepetitionTableTest, Clear) {
  table_.Insert(kPathKey1, kDepth1);
  EXPECT_TRUE(table_.Contains(kPathKey1));

  table_.Clear();
  EXPECT_FALSE(table_.Contains(kPathKey1));
}

TEST_F(RepetitionTableTest, NewSearchInvalidatesEntriesWithoutClearingTable) {
  table_.Insert(kPathKey1, kDepth1);
  EXPECT_NEAR(table_.CalculateHashRate(), 1.0 / 20.0, 1e-6);

  table_.NewSearch();
  EXPECT_FALSE(table_.Contains(kPathKey1));
  EXPECT_NEAR(table_.CalculateHashRate(), 0, 1e-6);

  table_.Insert(kPathKey2, kDepth2);
  EXPECT_EQ(table_.Contains(kPathKey2), kDepth2);
}

TEST_F(RepetitionTableTest, InsertSingle) {
  table_.Insert(kPathKey1, kDepth1);
  table_.Insert(kPathKey2, kDepth2);
  EXPECT_TRUE(table_.Contains(kPathKey1));
  EXPECT_EQ(*table_.Contains(kPathKey1), kDepth1);
}

TEST_F(RepetitionTableTest, InsertGreaterResult) {
  table_.Insert(kPathKey1, kDepth1);
  table_.Insert(kPathKey1, kDepth2);
  EXPECT_TRUE(table_.Contains(kPathKey1));
  EXPECT_EQ(*table_.Contains(kPathKey1), kDepth2);
}

TEST_F(RepetitionTableTest, InsertLesserResult) {
  table_.Insert(kPathKey1, kDepth2);
  table_.Insert(kPathKey1, kDepth1);
  EXPECT_TRUE(table_.Contains(kPathKey1));
  EXPECT_EQ(*table_.Contains(kPathKey1), kDepth2);
}

TEST_F(RepetitionTableTest, CalculateHashRateEmpty) {
  EXPECT_NEAR(table_.CalculateHashRate(), 0, 1e-6);
}

TEST_F(RepetitionTableTest, HashRateIsLessThan30Percent) {
  for (std::uint32_t i = 1; i <= 334; ++i) {
    table_.Insert(i, static_cast<Depth>(i));
    EXPECT_LT(table_.CalculateHashRate(), 0.3);
  }
}

TEST_F(RepetitionTableTest, FullTableBoundsProbeAndReplacesOldestEntry) {
  for (std::size_t table_size = 1; table_size <= 5; ++table_size) {
    SCOPED_TRACE(table_size);
    table_.Resize(table_size * RepetitionTable::kSizePerEntry);

    for (std::uint32_t serial = 1; serial <= table_size; ++serial) {
      table_.Insert(KeyForTableIndex(table_size, 0, serial), static_cast<Depth>(serial));
    }

    const Key new_key = KeyForTableIndex(table_size, 0, static_cast<std::uint32_t>(table_size + 1));
    EXPECT_EQ(table_.Contains(new_key), std::nullopt);

    table_.Insert(new_key, 100);
    EXPECT_EQ(table_.Contains(new_key), 100);
    EXPECT_EQ(table_.Contains(KeyForTableIndex(table_size, 0, 1)), std::nullopt);
  }
}

TEST_F(RepetitionTableTest, FullTableProbeWrapsAcrossTableBoundary) {
  constexpr std::size_t kTableSize = 5;
  constexpr std::size_t kStartIndex = kTableSize - 1;
  table_.Resize(kTableSize * RepetitionTable::kSizePerEntry);

  for (std::uint32_t serial = 1; serial <= kTableSize; ++serial) {
    table_.Insert(KeyForTableIndex(kTableSize, kStartIndex, serial), static_cast<Depth>(serial));
  }

  const Key new_key = KeyForTableIndex(kTableSize, kStartIndex, kTableSize + 1);
  EXPECT_EQ(table_.Contains(new_key), std::nullopt);

  table_.Insert(new_key, 100);
  EXPECT_EQ(table_.Contains(new_key), 100);
  EXPECT_EQ(table_.Contains(KeyForTableIndex(kTableSize, kStartIndex, 1)), std::nullopt);
}

TEST_F(RepetitionTableTest, NewEpochReusesStaleCollisionChainAcrossTableBoundary) {
  constexpr std::size_t kTableSize = 5;
  constexpr std::size_t kStartIndex = kTableSize - 1;
  table_.Resize(kTableSize * RepetitionTable::kSizePerEntry);

  const Key old_key1 = KeyForTableIndex(kTableSize, kStartIndex, 1);
  const Key old_key2 = KeyForTableIndex(kTableSize, kStartIndex, 2);
  const Key old_key3 = KeyForTableIndex(kTableSize, kStartIndex, 3);
  table_.Insert(old_key1, 1);
  table_.Insert(old_key2, 2);
  table_.Insert(old_key3, 3);

  table_.NewSearch();
  const Key current_key1 = KeyForTableIndex(kTableSize, kStartIndex, 4);
  table_.Insert(current_key1, 4);
  EXPECT_EQ(table_.Contains(current_key1), 4);
  EXPECT_FALSE(table_.Contains(old_key1));
  EXPECT_FALSE(table_.Contains(old_key2));
  EXPECT_FALSE(table_.Contains(old_key3));

  table_.Insert(current_key1, 40);
  EXPECT_EQ(table_.Contains(current_key1), 40);

  const Key current_key2 = KeyForTableIndex(kTableSize, kStartIndex, 5);
  table_.Insert(current_key2, 5);
  EXPECT_EQ(table_.Contains(current_key2), 5);
}

TEST_F(RepetitionTableTest, GarbageCollectionKeepsRefreshedEntryAfterFullTableReplacement) {
  constexpr std::size_t kTableSize = 5;
  table_.Resize(kTableSize * RepetitionTable::kSizePerEntry);
  for (std::uint32_t serial = 1; serial <= kTableSize; ++serial) {
    table_.Insert(KeyForTableIndex(kTableSize, 0, serial), static_cast<Depth>(serial));
  }

  const Key refreshed_key = KeyForTableIndex(kTableSize, 0, 1);
  table_.Insert(refreshed_key, 100);
  EXPECT_EQ(table_.Contains(refreshed_key), 100);

  table_.Insert(KeyForTableIndex(kTableSize, 0, kTableSize + 1), 6);
  EXPECT_EQ(table_.Contains(refreshed_key), 100);
}

TEST_F(RepetitionTableTest, CollectGarbageKeepsClusterAcrossTableBoundary) {
  table_.Resize(20 * RepetitionTable::kSizePerEntry);
  const Key old_key = KeyForIndex(18);
  const Key kept_key1 = KeyForIndex(18, 2);
  const Key kept_key2 = KeyForIndex(19);

  table_.Insert(old_key, 1);
  table_.Insert(KeyForIndex(1), 1);
  table_.Insert(KeyForIndex(2), 1);
  table_.Insert(kept_key1, 2);
  table_.Insert(kept_key2, 3);
  table_.Insert(KeyForIndex(3), 1);

  EXPECT_FALSE(table_.Contains(old_key));
  EXPECT_EQ(table_.Contains(kept_key1), 2);
  EXPECT_EQ(table_.Contains(kept_key2), 3);
}

TEST_F(RepetitionTableTest, CollectGarbageKeepsEntriesWhenRemovingEachClusterPosition) {
  for (const std::size_t old_index : {5, 6, 7}) {
    SCOPED_TRACE(old_index);
    table_.Resize(20 * RepetitionTable::kSizePerEntry);
    const Key old_key = KeyForIndex(old_index);
    const Key kept_key1 = KeyForIndex(5, 2);
    const Key kept_key2 = KeyForIndex(5, 3);

    table_.Insert(old_key, 1);
    table_.Insert(KeyForIndex(10), 1);
    table_.Insert(KeyForIndex(11), 1);
    table_.Insert(kept_key1, 2);
    table_.Insert(kept_key2, 3);
    table_.Insert(KeyForIndex(12), 1);

    EXPECT_FALSE(table_.Contains(old_key));
    EXPECT_EQ(table_.Contains(kept_key1), 2);
    EXPECT_EQ(table_.Contains(kept_key2), 3);
  }
}

TEST_F(RepetitionTableTest, CollectGarbageKeepsMultipleClustersWithEmptySlots) {
  table_.Resize(20 * RepetitionTable::kSizePerEntry);
  const Key old_wrapped_key = KeyForIndex(18);
  const Key old_linear_key = KeyForIndex(6);
  const Key kept_wrapped_key1 = KeyForIndex(18, 2);
  const Key kept_linear_key = KeyForIndex(6, 2);
  const Key kept_wrapped_key2 = KeyForIndex(19);

  table_.Insert(old_wrapped_key, 1);
  table_.Insert(old_linear_key, 1);
  table_.Insert(KeyForIndex(12), 1);
  table_.Insert(kept_wrapped_key1, 2);
  table_.Insert(kept_linear_key, 3);
  table_.Insert(kept_wrapped_key2, 4);

  EXPECT_FALSE(table_.Contains(old_wrapped_key));
  EXPECT_FALSE(table_.Contains(old_linear_key));
  EXPECT_EQ(table_.Contains(kept_wrapped_key1), 2);
  EXPECT_EQ(table_.Contains(kept_linear_key), 3);
  EXPECT_EQ(table_.Contains(kept_wrapped_key2), 4);
}

TEST_F(RepetitionTableTest, RepeatedGarbageCollectionKeepsRefreshedEntries) {
  table_.Resize(20 * RepetitionTable::kSizePerEntry);
  const Key kept_key1 = KeyForIndex(18);
  const Key kept_key2 = KeyForIndex(18, 2);
  const Key kept_key3 = KeyForIndex(19);
  table_.Insert(kept_key1, 1);
  table_.Insert(kept_key2, 2);
  table_.Insert(kept_key3, 3);

  for (std::uint32_t round = 1; round <= 16; ++round) {
    table_.Insert(kept_key1, 1);
    table_.Insert(kept_key2, 2);
    table_.Insert(kept_key3, 3);
    table_.Insert(KeyForIndex(1, 1, 3 * round - 2), 1);
    table_.Insert(KeyForIndex(6, 1, 3 * round - 1), 1);
    table_.Insert(KeyForIndex(11, 1, 3 * round), 1);

    EXPECT_EQ(table_.Contains(kept_key1), 1);
    EXPECT_EQ(table_.Contains(kept_key2), 2);
    EXPECT_EQ(table_.Contains(kept_key3), 3);
  }
}

TEST_F(RepetitionTableTest, GenerationWraparoundKeepsRefreshedEntries) {
  table_.Resize(20 * RepetitionTable::kSizePerEntry);
  const Key kept_key1 = KeyForIndex(18);
  const Key kept_key2 = KeyForIndex(18, 2);
  const Key kept_key3 = KeyForIndex(19);
  table_.Insert(kept_key1, 1);
  table_.Insert(kept_key2, 2);
  table_.Insert(kept_key3, 3);

  constexpr std::uint32_t kGenerationWraparound = std::uint32_t{1} << 16;
  for (std::uint32_t i = 1; i <= kGenerationWraparound + 3; ++i) {
    table_.Insert(kept_key1, 1);
    table_.Insert(kept_key2, 2);
    table_.Insert(kept_key3, 3);
    table_.Insert(KeyForIndex(1 + i % 16, 1, i), 1);
  }

  EXPECT_EQ(table_.Contains(kept_key1), 1);
  EXPECT_EQ(table_.Contains(kept_key2), 2);
  EXPECT_EQ(table_.Contains(kept_key3), 3);
}

TEST_F(RepetitionTableTest, EpochWraparoundPhysicallyClearsOldEntries) {
  table_.Insert(kPathKey1, kDepth1);

  for (std::size_t i = 0; i < std::numeric_limits<RepetitionTable::Epoch>::max(); ++i) {
    table_.NewSearch();
  }
  EXPECT_FALSE(table_.Contains(kPathKey1));

  table_.NewSearch();
  EXPECT_FALSE(table_.Contains(kPathKey1));
  table_.Insert(kPathKey2, kDepth2);
  EXPECT_EQ(table_.Contains(kPathKey2), kDepth2);
}

TEST_F(RepetitionTableTest, RollbackUndoRestoresEntriesAndHashRate) {
  table_.Insert(kPathKey1, kDepth1);
  const double hash_rate = table_.CalculateHashRate();

  table_.BeginUndo();
  table_.Insert(kPathKey1, kDepth2);
  table_.Insert(kPathKey2, kDepth2);
  EXPECT_EQ(table_.Contains(kPathKey1), kDepth2);
  table_.RollbackUndo();

  EXPECT_EQ(table_.Contains(kPathKey1), kDepth1);
  EXPECT_FALSE(table_.Contains(kPathKey2));
  EXPECT_NEAR(table_.CalculateHashRate(), hash_rate, 1e-6);
}

// 区間の途中の印まで戻すと、印より前の書込みは残り、区間は開いたままになる。
TEST_F(RepetitionTableTest, RollbackUndoToMarkKeepsEarlierInserts) {
  table_.BeginUndo();
  table_.Insert(kPathKey1, kDepth1);
  const double hash_rate = table_.CalculateHashRate();
  const auto mark = table_.MarkUndo();
  table_.Insert(kPathKey1, kDepth2);
  table_.Insert(kPathKey2, kDepth2);
  table_.RollbackUndoTo(mark);

  EXPECT_EQ(table_.Contains(kPathKey1), kDepth1);
  EXPECT_FALSE(table_.Contains(kPathKey2));
  EXPECT_NEAR(table_.CalculateHashRate(), hash_rate, 1e-6);

  table_.RollbackUndo();  // 区間全体を戻すと、印より前の書込みも消える。
  EXPECT_FALSE(table_.Contains(kPathKey1));
}

TEST_F(RepetitionTableTest, CommitUndoKeepsInsertedEntries) {
  table_.BeginUndo();
  table_.Insert(kPathKey1, kDepth1);
  table_.CommitUndo();

  EXPECT_EQ(table_.Contains(kPathKey1), kDepth1);
}

TEST_F(RepetitionTableTest, UndoDefersGcAndRollbackRestoresReplacedEntries) {
  constexpr std::size_t kTableSize = 20;
  table_.Resize(kTableSize * RepetitionTable::kSizePerEntry);
  const Key old_key = KeyForIndex(18);
  table_.Insert(old_key, 1);
  table_.Insert(KeyForIndex(1), 1);

  table_.BeginUndo();
  // 通常なら GC で old_key が消える回数を挿入し、さらに表を一周させて置換を起こす。
  for (std::uint32_t serial = 1; serial <= 2 * kTableSize; ++serial) {
    table_.Insert(KeyForTableIndex(kTableSize, serial % kTableSize, serial), 2);
  }
  table_.RollbackUndo();

  EXPECT_EQ(table_.Contains(old_key), 1);
  EXPECT_EQ(table_.Contains(KeyForIndex(1)), 1);
  for (std::uint32_t serial = 1; serial <= 2 * kTableSize; ++serial) {
    EXPECT_FALSE(table_.Contains(KeyForTableIndex(kTableSize, serial % kTableSize, serial)));
  }
  EXPECT_NEAR(table_.CalculateHashRate(), 2.0 / kTableSize, 1e-6);
}

TEST_F(RepetitionTableTest, UndoDefersGcWhileActive) {
  table_.Resize(20 * RepetitionTable::kSizePerEntry);
  const Key old_key = KeyForIndex(18);
  table_.Insert(old_key, 1);

  table_.BeginUndo();
  table_.Insert(KeyForIndex(1), 1);
  table_.Insert(KeyForIndex(2), 1);
  table_.Insert(KeyForIndex(18, 2), 2);
  table_.Insert(KeyForIndex(19), 3);
  table_.Insert(KeyForIndex(3), 1);
  EXPECT_EQ(table_.Contains(old_key), 1);
  table_.CommitUndo();
}

}  // namespace komori::tt
