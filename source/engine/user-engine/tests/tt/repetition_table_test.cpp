#include "komori/tt/repetition_table.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace komori::tt {
namespace {
constexpr Key kPathKey1 = 0x334;
constexpr Key kPathKey2 = 0x3344334;
constexpr Depth kDepth1 = 334;
constexpr Depth kDepth2 = 3340;

using TableEntry = RepetitionTable::TableEntry;
constexpr std::size_t kWays = RepetitionTable::kBucketWays;

/// 1 つ目と 2 つ目の候補が、それぞれ `first` 番目と `second` 番目のバケットになるキー。`serial` は 1
/// 以上で、キーごとに変える。
constexpr Key KeyForBuckets(std::size_t num_buckets, std::size_t first, std::size_t second, std::uint32_t serial) {
  const auto half = [num_buckets, serial](std::size_t bucket) {
    return ((std::uint64_t{1} << 32) * bucket + num_buckets - 1) / num_buckets + serial;
  };
  return static_cast<Key>((half(second) << 32) | half(first));
}

/// 偏りのない重複しないキー。
Key RandomKey(std::uint64_t serial) {
  std::uint64_t x = (serial + 1) * 0x9e37'79b9'7f4a'7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58'476d'1ce4'e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d0'49bb'1331'11ebULL;
  return static_cast<Key>(x ^ (x >> 31));
}

std::vector<TableEntry> Entries(const RepetitionTable& table) {
  std::vector<TableEntry> entries(table.Capacity());
  table.ReadEntries(0, entries.size(), entries.data());
  return entries;
}

bool SameEntries(const RepetitionTable& lhs, const std::vector<TableEntry>& rhs) {
  const auto entries = Entries(lhs);
  return std::equal(entries.begin(), entries.end(), rhs.begin(), rhs.end(), [](const auto& a, const auto& b) {
    return a.key == b.key && a.depth == b.depth && a.generation == b.generation && a.epoch == b.epoch;
  });
}

class RepetitionTableTest : public testing::Test {
 public:
  void SetUp() override { ResizeBuckets(5); }
  void ResizeBuckets(std::size_t num_buckets) {
    table_.Resize(num_buckets * kWays * RepetitionTable::kSizePerEntry);
    ASSERT_EQ(table_.Capacity(), num_buckets * kWays);
  }

  RepetitionTable table_;
};
}  // namespace

TEST(RepetitionTableDefaultTest, DefaultIsEmpty) {
  RepetitionTable table;

  EXPECT_EQ(table.Capacity(), 0U);
  EXPECT_EQ(table.CalculateHashRate(), 0.0);
  table.Clear();
  table.NewSearch();
  EXPECT_EQ(table.Capacity(), 0U);
}

TEST_F(RepetitionTableTest, Resize) {
  table_.Insert(kPathKey1, kDepth1);
  EXPECT_TRUE(table_.Contains(kPathKey1));

  table_.Resize(334);
  EXPECT_FALSE(table_.Contains(kPathKey1));
  EXPECT_EQ(table_.Capacity(), 20U);
  table_.Resize(1);
  EXPECT_EQ(table_.Capacity(), kWays);
}

TEST_F(RepetitionTableTest, Clear) {
  table_.Insert(kPathKey1, kDepth1);
  EXPECT_TRUE(table_.Contains(kPathKey1));

  table_.Clear();
  EXPECT_FALSE(table_.Contains(kPathKey1));
  EXPECT_EQ(table_.CalculateHashRate(), 0.0);
}

TEST_F(RepetitionTableTest, NewSearchInvalidatesEntriesWithoutClearingTable) {
  table_.Insert(kPathKey1, kDepth1);
  EXPECT_DOUBLE_EQ(table_.CalculateHashRate(), 1.0 / 20.0);

  table_.NewSearch();
  EXPECT_FALSE(table_.Contains(kPathKey1));
  EXPECT_EQ(table_.CalculateHashRate(), 0.0);

  table_.Insert(kPathKey2, kDepth2);
  EXPECT_EQ(table_.Contains(kPathKey2), kDepth2);
}

TEST_F(RepetitionTableTest, InsertSingle) {
  table_.Insert(kPathKey1, kDepth1);
  table_.Insert(kPathKey2, kDepth2);
  EXPECT_EQ(table_.Contains(kPathKey1), kDepth1);
  EXPECT_EQ(table_.Contains(kPathKey2), kDepth2);
}

TEST_F(RepetitionTableTest, InsertGreaterResult) {
  table_.Insert(kPathKey1, kDepth1);
  table_.Insert(kPathKey1, kDepth2);
  EXPECT_EQ(table_.Contains(kPathKey1), kDepth2);
}

TEST_F(RepetitionTableTest, InsertLesserResult) {
  table_.Insert(kPathKey1, kDepth2);
  table_.Insert(kPathKey1, kDepth1);
  EXPECT_EQ(table_.Contains(kPathKey1), kDepth2);
}

// 未使用の slot は key も epoch も 0 なので、最初の epoch でも 0 のキーを記録済みと誤らないこと。
TEST_F(RepetitionTableTest, EmptySlotDoesNotMatchZeroKey) {
  EXPECT_FALSE(table_.Contains(Key{0}));
}

TEST_F(RepetitionTableTest, InsertChoosesBucketWithMoreFreeSlots) {
  ResizeBuckets(3);
  // バケット 0 と 1 を候補に持つ 8 件は、片方へ寄らず両方を満杯にする。
  for (std::uint32_t serial = 1; serial <= 2 * kWays; ++serial) {
    table_.Insert(KeyForBuckets(3, 0, 1, serial), 1);
    const auto entries = Entries(table_);
    const auto used = [&](std::size_t bucket) {
      return std::count_if(entries.begin() + static_cast<std::ptrdiff_t>(bucket * kWays),
                           entries.begin() + static_cast<std::ptrdiff_t>((bucket + 1) * kWays),
                           [](const auto& entry) { return entry.key != Key{0}; });
    };
    EXPECT_LE(std::abs(used(0) - used(1)), 1) << serial;
    EXPECT_EQ(used(2), 0) << serial;
  }
  for (std::uint32_t serial = 1; serial <= 2 * kWays; ++serial) {
    EXPECT_TRUE(table_.Contains(KeyForBuckets(3, 0, 1, serial))) << serial;
  }
}

// 一様なキーで失う割合は、使用率 4 割で 0、8 割で 1.3% になる。候補が 1 つなら 1.9% と 12% になる。
TEST_F(RepetitionTableTest, LosesFewEntriesBeforeFull) {
  ResizeBuckets(1000);
  const std::size_t capacity = table_.Capacity();
  const auto fill = [&](std::size_t first, std::size_t last) {
    for (std::size_t i = first; i < last; ++i) {
      table_.Insert(RandomKey(i), static_cast<Depth>(i));
    }
  };
  const auto count_lost = [&](std::size_t last) {
    std::size_t lost = 0;
    for (std::size_t i = 0; i < last; ++i) {
      const auto depth = table_.Contains(RandomKey(i));
      EXPECT_EQ(depth.value_or(static_cast<Depth>(i)), static_cast<Depth>(i));
      lost += depth ? 0 : 1;
    }
    return lost;
  };
  fill(0, capacity * 4 / 10);
  EXPECT_EQ(count_lost(capacity * 4 / 10), 0U);
  EXPECT_DOUBLE_EQ(table_.CalculateHashRate(), 0.4);

  fill(capacity * 4 / 10, capacity * 8 / 10);
  EXPECT_LT(count_lost(capacity * 8 / 10), capacity * 8 / 10 / 40);
}

TEST_F(RepetitionTableTest, HashRateApproachesOneAndKeepsRecentEntries) {
  ResizeBuckets(1000);
  const std::size_t capacity = table_.Capacity();
  const std::size_t count = capacity * 10;
  for (std::size_t i = 0; i < count; ++i) {
    table_.Insert(RandomKey(i), 1);
  }
  EXPECT_GT(table_.CalculateHashRate(), 0.999);
  EXPECT_LE(table_.CalculateHashRate(), 1.0);

  // 容量の 3 割までの新しい要素は、入れ替わりの続く表でも失わない。
  for (std::size_t i = count - capacity * 3 / 10; i < count; ++i) {
    ASSERT_TRUE(table_.Contains(RandomKey(i))) << i;
  }
}

TEST_F(RepetitionTableTest, FullBucketsReplaceOldestGeneration) {
  // 20 件の表では、1 件追加するごとに世代が進む。
  constexpr std::uint32_t kCandidates = 2 * kWays;
  const auto key = [](std::uint32_t serial) { return KeyForBuckets(5, 1, 3, serial); };
  for (std::uint32_t serial = 1; serial <= kCandidates; ++serial) {
    table_.Insert(key(serial), 1);
  }
  table_.Insert(key(1), 2);  // 書き直した要素は新しい世代になる。

  table_.Insert(key(kCandidates + 1), 1);
  EXPECT_EQ(table_.Contains(key(1)), 2);
  EXPECT_FALSE(table_.Contains(key(2)));
  table_.Insert(key(kCandidates + 2), 1);
  EXPECT_FALSE(table_.Contains(key(3)));
  for (std::uint32_t serial = 4; serial <= kCandidates + 2; ++serial) {
    EXPECT_TRUE(table_.Contains(key(serial))) << serial;
  }
}

TEST_F(RepetitionTableTest, ReplacesEntriesOfPreviousSearchFirst) {
  constexpr std::uint32_t kCandidates = 2 * kWays;
  const auto key = [](std::uint32_t serial) { return KeyForBuckets(5, 1, 3, serial); };
  for (std::uint32_t serial = 1; serial <= kCandidates; ++serial) {
    table_.Insert(key(serial), 1);
  }
  table_.NewSearch();

  // 候補の 8 件を全て前の探索の要素が占めていても、今の探索の 8 件は互いに追い出さない。
  for (std::uint32_t serial = 1; serial <= kCandidates; ++serial) {
    table_.Insert(key(100 + serial), 2);
    for (std::uint32_t i = 1; i <= serial; ++i) {
      ASSERT_EQ(table_.Contains(key(100 + i)), 2) << serial << " " << i;
    }
  }
  for (std::uint32_t serial = 1; serial <= kCandidates; ++serial) {
    EXPECT_FALSE(table_.Contains(key(serial))) << serial;
  }
  EXPECT_DOUBLE_EQ(table_.CalculateHashRate(), static_cast<double>(kCandidates) / 20.0);
}

TEST_F(RepetitionTableTest, SingleBucketTableReplacesOldestEntry) {
  ResizeBuckets(1);
  for (std::uint32_t serial = 1; serial <= kWays + 1; ++serial) {
    table_.Insert(KeyForBuckets(1, 0, 0, serial), static_cast<Depth>(serial));
  }
  EXPECT_FALSE(table_.Contains(KeyForBuckets(1, 0, 0, 1)));
  for (std::uint32_t serial = 2; serial <= kWays + 1; ++serial) {
    EXPECT_EQ(table_.Contains(KeyForBuckets(1, 0, 0, serial)), static_cast<Depth>(serial));
  }
}

TEST_F(RepetitionTableTest, GenerationWraparoundReplacesOldestEntry) {
  constexpr std::uint32_t kGenerationWraparound = std::uint32_t{1} << 16;
  const auto key = [](std::uint32_t serial) { return KeyForBuckets(5, 1, 3, serial); };
  const auto other = [](std::uint32_t serial) { return KeyForBuckets(5, 0, 2, serial); };
  // 世代が 65535 から 0 へ戻る前後にまたがって、候補の 8 件を順に入れる。
  for (std::uint32_t i = 0; i < kGenerationWraparound - 4; ++i) {
    table_.Insert(other(i % 1000 + 1 + (i / 1000 % 2) * 1000), 1);
  }
  ASSERT_EQ(table_.ToSnapshot().generation, kGenerationWraparound - 4);
  for (std::uint32_t serial = 1; serial <= 8; ++serial) {
    table_.Insert(key(serial), 1);
  }
  ASSERT_LT(table_.ToSnapshot().generation, 8);

  for (std::uint32_t serial = 9; serial <= 16; ++serial) {
    table_.Insert(key(serial), 1);
    EXPECT_FALSE(table_.Contains(key(serial - 8))) << serial;
    for (std::uint32_t i = serial - 7; i <= serial; ++i) {
      ASSERT_TRUE(table_.Contains(key(i))) << serial << " " << i;
    }
  }
}

TEST_F(RepetitionTableTest, GenerationWraparoundKeepsRefreshedEntries) {
  const auto key = [](std::uint32_t serial) { return KeyForBuckets(5, 1, 3, serial); };
  constexpr std::uint32_t kGenerationWraparound = std::uint32_t{1} << 16;
  for (std::uint32_t i = 1; i <= kGenerationWraparound + 3; ++i) {
    for (std::uint32_t serial = 1; serial <= 3; ++serial) {
      table_.Insert(key(serial), static_cast<Depth>(serial));
    }
    table_.Insert(key(3 + i), 1);
  }
  for (std::uint32_t serial = 1; serial <= 3; ++serial) {
    EXPECT_EQ(table_.Contains(key(serial)), static_cast<Depth>(serial));
  }
}

TEST_F(RepetitionTableTest, EpochWraparoundPhysicallyClearsOldEntries) {
  table_.Insert(kPathKey1, kDepth1);

  for (std::size_t i = 0; i < std::numeric_limits<RepetitionTable::Epoch>::max(); ++i) {
    table_.NewSearch();
    ASSERT_FALSE(table_.Contains(kPathKey1)) << i;
  }
  table_.Insert(kPathKey2, kDepth2);
  EXPECT_EQ(table_.Contains(kPathKey2), kDepth2);

  // 周回した epoch は最初の探索と同じ値になる。古い要素は消してあるので、今の探索の要素と取り違えない。
  table_.NewSearch();
  EXPECT_FALSE(table_.Contains(kPathKey1));
  EXPECT_FALSE(table_.Contains(kPathKey2));
  EXPECT_EQ(table_.CalculateHashRate(), 0.0);
  const auto entries = Entries(table_);
  EXPECT_TRUE(std::all_of(entries.begin(), entries.end(), [](const auto& entry) { return entry.key == Key{0}; }));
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
  EXPECT_DOUBLE_EQ(table_.CalculateHashRate(), hash_rate);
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
  EXPECT_DOUBLE_EQ(table_.CalculateHashRate(), hash_rate);

  table_.RollbackUndo();  // 区間全体を戻すと、印より前の書込みも消える。
  EXPECT_FALSE(table_.Contains(kPathKey1));
}

TEST_F(RepetitionTableTest, CommitUndoKeepsInsertedEntries) {
  table_.BeginUndo();
  table_.Insert(kPathKey1, kDepth1);
  table_.CommitUndo();

  EXPECT_EQ(table_.Contains(kPathKey1), kDepth1);
}

// 追い出しと世代の更新が何度も起きた区間を戻すと、全 slot と以後の追い出しの順が、区間がなかったときと同じになる。
TEST_F(RepetitionTableTest, RollbackUndoRestoresReplacedEntries) {
  RepetitionTable expected{table_.Capacity() * RepetitionTable::kSizePerEntry};
  for (RepetitionTable* const table : {&table_, &expected}) {
    for (std::uint64_t i = 0; i < 15; ++i) {
      table->Insert(RandomKey(i), 1);
    }
    table->NewSearch();
    for (std::uint64_t i = 100; i < 112; ++i) {
      table->Insert(RandomKey(i), 1);
    }
  }
  const auto before = Entries(table_);

  table_.BeginUndo();
  for (std::uint64_t i = 200; i < 230; ++i) {
    table_.Insert(RandomKey(i), 2);
  }
  const auto mark = table_.MarkUndo();
  const auto at_mark = Entries(table_);
  const double rate_at_mark = table_.CalculateHashRate();
  for (std::uint64_t i = 300; i < 400; ++i) {
    table_.Insert(RandomKey(i), 3);
  }
  ASSERT_FALSE(SameEntries(table_, at_mark));
  table_.RollbackUndoTo(mark);
  EXPECT_TRUE(SameEntries(table_, at_mark));
  EXPECT_DOUBLE_EQ(table_.CalculateHashRate(), rate_at_mark);
  table_.RollbackUndo();
  EXPECT_TRUE(SameEntries(table_, before));
  EXPECT_DOUBLE_EQ(table_.CalculateHashRate(), expected.CalculateHashRate());

  for (std::uint64_t i = 500; i < 560; ++i) {
    table_.Insert(RandomKey(i), 1);
    expected.Insert(RandomKey(i), 1);
  }
  EXPECT_TRUE(SameEntries(table_, Entries(expected)));
}

TEST_F(RepetitionTableTest, RestoreReproducesTableState) {
  for (std::uint64_t i = 0; i < 30; ++i) {
    table_.Insert(RandomKey(i), 1);
  }
  table_.NewSearch();
  for (std::uint64_t i = 100; i < 113; ++i) {
    table_.Insert(RandomKey(i), 2);
  }

  const std::size_t size_byte = table_.Capacity() * RepetitionTable::kSizePerEntry;
  RepetitionTable restored{size_byte};
  const auto entries = Entries(table_);
  restored.WriteEntries(0, entries.data(), entries.size());
  restored.Restore(table_.ToSnapshot());
  restored.AdoptRestoredEntries(size_byte);  // 同じ規則で保存した表は動かさない。
  EXPECT_TRUE(SameEntries(restored, entries));
  EXPECT_DOUBLE_EQ(restored.CalculateHashRate(), table_.CalculateHashRate());

  for (std::uint64_t i = 200; i < 260; ++i) {
    table_.Insert(RandomKey(i), 3);
    restored.Insert(RandomKey(i), 3);
  }
  EXPECT_TRUE(SameEntries(restored, Entries(table_)));
}

// 旧版は、キーの下位 32 bit の位置から後ろの最初の空きへ置き、表の大きさも違った。
TEST_F(RepetitionTableTest, AdoptRestoredEntriesMovesLinearProbingLayout) {
  constexpr std::size_t kOldCapacity = 2000;
  constexpr std::size_t kOldPerGeneration = kOldCapacity / 20;
  constexpr RepetitionTable::Epoch kEpoch = 3;
  constexpr RepetitionTable::Generation kGeneration = 1;
  constexpr std::size_t kLive = 550;
  RepetitionTable restored{kOldCapacity * RepetitionTable::kSizePerEntry};
  std::vector<TableEntry> entries(kOldCapacity);
  // 世代は 65532 から周回して 1 まで進んでいる。前の探索の要素も 50 件残っている。
  const auto generation = [](std::size_t i) {
    return static_cast<RepetitionTable::Generation>(kGeneration - (kLive - 1 - i) / kOldPerGeneration);
  };
  for (std::size_t i = 0; i < kLive + 50; ++i) {
    std::size_t slot = ((RandomKey(i) & 0xffff'ffffULL) * kOldCapacity) >> 32;
    while (entries[slot].key != Key{0}) {
      slot = (slot + 1) % kOldCapacity;
    }
    entries[slot] = i < kLive ? TableEntry{RandomKey(i), static_cast<Depth>(i), generation(i), kEpoch}
                              : TableEntry{RandomKey(i), 1, 0, kEpoch - 1};
  }
  restored.WriteEntries(0, entries.data(), entries.size());
  restored.Restore({kEpoch, kGeneration, 65537 * kOldPerGeneration, 65538 * kOldPerGeneration, kOldPerGeneration});

  // 今の探索の要素が余裕を持って入る大きさなら、全件を引ける。
  constexpr std::size_t kNewCapacity = 1200;
  restored.AdoptRestoredEntries(kNewCapacity * RepetitionTable::kSizePerEntry);
  EXPECT_EQ(restored.Capacity(), kNewCapacity);
  for (std::size_t i = 0; i < kLive; ++i) {
    ASSERT_EQ(restored.Contains(RandomKey(i)), static_cast<Depth>(i)) << i;
  }
  for (std::size_t i = kLive; i < kLive + 50; ++i) {
    ASSERT_FALSE(restored.Contains(RandomKey(i))) << i;
  }
  EXPECT_DOUBLE_EQ(restored.CalculateHashRate(), static_cast<double>(kLive) / kNewCapacity);

  // 入りきらない大きさへ移すと、新しい要素を残す。
  constexpr std::size_t kSmallCapacity = 200;
  restored.AdoptRestoredEntries(kSmallCapacity * RepetitionTable::kSizePerEntry);
  for (std::size_t i = kLive - kSmallCapacity * 3 / 10; i < kLive; ++i) {
    ASSERT_EQ(restored.Contains(RandomKey(i)), static_cast<Depth>(i)) << i;
  }
  EXPECT_FALSE(restored.Contains(RandomKey(0)));
}

TEST_F(RepetitionTableTest, AdoptRestoredEntriesKeepsFirstEpoch) {
  // 旧版は、物理使用数が多いと epoch を 0 に戻して全消去していた。epoch 0 の要素も今の探索の要素として移す。
  RepetitionTable restored{40 * RepetitionTable::kSizePerEntry};
  std::vector<TableEntry> entries(40);
  entries[7] = TableEntry{RandomKey(1), 5, 0, 0};
  restored.WriteEntries(0, entries.data(), entries.size());
  restored.Restore({0, 0, 1, 2, 2});
  restored.AdoptRestoredEntries(20 * RepetitionTable::kSizePerEntry);
  EXPECT_EQ(restored.Contains(RandomKey(1)), 5);
  EXPECT_DOUBLE_EQ(restored.CalculateHashRate(), 1.0 / 20.0);
}

// 書込みと読取りを同時に行っても、引けた値はそのキーに書いた値のどれかである。追い出しが続く小さい表で確かめる。
TEST_F(RepetitionTableTest, ConcurrentInsertAndContainsReturnWrittenDepths) {
  constexpr std::size_t kThreads = 4;
  constexpr std::size_t kKeys = 200;
  constexpr std::size_t kOperations = 20000;
  ResizeBuckets(16);
  std::atomic<std::size_t> ready{0};
  std::atomic<std::size_t> hits{0};
  std::atomic<std::size_t> errors{0};
  std::vector<std::thread> threads;
  for (std::size_t id = 0; id < kThreads; ++id) {
    threads.emplace_back([&, id] {
      ready.fetch_add(1);
      while (ready.load() != kThreads) {
        std::this_thread::yield();
      }
      for (std::size_t i = 0; i < kOperations; ++i) {
        const auto random = static_cast<std::uint64_t>(RandomKey(i * kThreads + id));
        const std::size_t serial = random % kKeys;
        // キーごとに 10 通りの深さだけを書く。
        const auto base = static_cast<Depth>(serial * 10);
        if ((random >> 32) % 2 == 0) {
          table_.Insert(RandomKey(serial), base + static_cast<Depth>((random >> 40) % 10));
        } else if (const auto depth = table_.Contains(RandomKey(serial))) {
          hits.fetch_add(1);
          errors.fetch_add(*depth < base || *depth >= base + 10 ? 1 : 0);
        }
        if (i % 1000 == 0) {
          const double rate = table_.CalculateHashRate();
          errors.fetch_add(rate < 0.0 || rate > 1.0 ? 1 : 0);
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_GT(hits.load(), 0U);
  EXPECT_EQ(errors.load(), 0U);

  // 同じキーの要素が 2 つできず、使用率が実際の要素数と一致する。
  auto entries = Entries(table_);
  std::sort(entries.begin(), entries.end(), [](const auto& lhs, const auto& rhs) { return lhs.key < rhs.key; });
  const auto live = std::find_if(entries.begin(), entries.end(), [](const auto& entry) { return entry.key != Key{0}; });
  EXPECT_EQ(
      std::adjacent_find(live, entries.end(), [](const auto& lhs, const auto& rhs) { return lhs.key == rhs.key; }),
      entries.end());
  EXPECT_DOUBLE_EQ(table_.CalculateHashRate(),
                   static_cast<double>(entries.end() - live) / static_cast<double>(entries.size()));
}

}  // namespace komori::tt
