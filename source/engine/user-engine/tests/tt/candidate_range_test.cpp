#include "komori/tt/candidate_range.hpp"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "komori/common/span.hpp"
#include "komori/tt/transposition_table.hpp"

namespace komori::tt {
namespace {
constexpr Key kGolden = 0x9e37'79b9'7f4a'7c15ULL;

Key KeyOf(std::size_t i) {
  return static_cast<Key>(i + 1) * kGolden;
}

/// 盤面キーと持駒だけを決めて entry を置く。
class CandidateRangeTest : public testing::Test {
 protected:
  void SetUp() override { table_.Resize(1024 * RegularTable::kSizePerEntry); }

  Entry* Insert(Key key, std::uint32_t hand) {
    return table_.Candidates().FindOrInsert(
        key, static_cast<Hand>(hand), 0, table_.CurrentProtectionGeneration(), BLACK,
        [&](const Entry& entry) { return entry.GetHand() == static_cast<Hand>(hand); });
  }
  void InsertUnknown(Key key, std::uint32_t hand) {
    Entry* const entry = Insert(key, hand);
    ASSERT_NE(entry, nullptr);
    entry->UpdateUnknown(0, 2, 3);
    entry->unlock();
  }
  void InsertProven(Key key, std::uint32_t hand, bool is_protected) {
    Entry* const entry = Insert(key, hand);
    ASSERT_NE(entry, nullptr);
    entry->UpdateProven(MateLen{7}, 0, MOVE_NONE, is_protected, table_.CurrentProtectionGeneration());
    entry->unlock();
  }
  /// 小さい表ではレベルどうしのバケットが重なるので、同じ slot は 1 回だけ数える。
  static std::multiset<std::uint32_t> Hands(const RegularTable& table, Key key) {
    std::multiset<std::uint32_t> hands;
    std::set<const Entry*> seen;
    table.Candidates().WalkSnapshots(key, [&](const EntrySnapshot& entry, Entry& slot) {
      if (seen.insert(&slot).second) {
        hands.insert(static_cast<std::uint32_t>(entry.GetHand()));
      }
      return true;
    });
    return hands;
  }
  std::multiset<std::uint32_t> Hands(Key key) const { return Hands(table_, key); }
  static Span<const Entry> Slots(const RegularTable& table) {
    return {table.Candidates().First(Key{0}), table.Capacity()};
  }
  /// 引けるかどうかによらず、表にある `key` の entry の持駒。
  std::multiset<std::uint32_t> StoredHands(Key key) const {
    std::multiset<std::uint32_t> hands;
    for (const Entry& slot : Slots(table_)) {
      if (!slot.IsNull() && slot.IsFor(key)) {
        hands.insert(static_cast<std::uint32_t>(slot.GetHand()));
      }
    }
    return hands;
  }
  /// 表にあるのに `Walk()` で届かない entry の数。
  static std::size_t CountUnreachable(const RegularTable& table) {
    std::size_t unreachable = 0;
    for (const Entry& slot : Slots(table)) {
      bool reached = slot.IsNull() || slot.IsFor(kInvalidKey);
      if (!reached) {
        table.Candidates().Walk(slot.BoardKey(), [&](const Entry& entry) {
          reached = &entry == &slot;
          return !reached;
        });
      }
      unreachable += reached ? 0 : 1;
    }
    return unreachable;
  }
  /// 立っているあふれフラグの割合。
  static double SpillFlagRate(const RegularTable& table) {
    const auto slots = Slots(table);
    std::size_t flags = 0;
    for (std::size_t bucket = 0; bucket < slots.size(); bucket += kBucketWays) {
      std::uint32_t bits = 0;
      for (std::size_t way = 0; way < kBucketWays; ++way) {
        bits |= slots[bucket + way].AuxBits() & kSpillFlagMask;
      }
      flags += std::bitset<32>{bits}.count();
    }
    return static_cast<double>(flags) / static_cast<double>(slots.size() / kBucketWays * 16);
  }
  /// 混んだ表でも次のレベルへあふれる、1 つの盤面の持駒の数。
  static constexpr std::uint32_t kSpillingHands = 6;
  static_assert(kSpillingHands > kSpillMin);
  /// `first` 番目から `boards` 個の盤面に、持駒違いを `kSpillingHands` 件ずつ書く。
  static void InsertSpillingBoards(RegularTable& table, std::size_t first, std::size_t boards) {
    for (std::size_t i = first; i < first + boards; ++i) {
      for (std::uint32_t hand = 1; hand <= kSpillingHands; ++hand) {
        Entry* const entry = table.Candidates().FindOrInsert(
            KeyOf(i), static_cast<Hand>(hand), 0, table.CurrentProtectionGeneration(), BLACK,
            [&](const Entry& slot) { return slot.GetHand() == static_cast<Hand>(hand); });
        ASSERT_NE(entry, nullptr);
        entry->UpdateUnknown(0, 2, 3);
        entry->unlock();
      }
    }
  }
  /// `InsertSpillingBoards()` で、あふれフラグの片付けがおよそ 1 周する盤面の数。
  static std::size_t BoardsPerSweep(const RegularTable& table) {
    return table.Capacity() / kBucketWays * kSpillFlagSweepInterval / kSpillingHands;
  }
  static std::multiset<std::uint32_t> Range(std::uint32_t first, std::uint32_t last) {
    std::multiset<std::uint32_t> hands;
    for (std::uint32_t hand = first; hand <= last; ++hand) {
      hands.insert(hand);
    }
    return hands;
  }

  RegularTable table_;
};
}  // namespace

TEST_F(CandidateRangeTest, SpillsWhenOneBoardFillsItsCandidates) {
  const Key key = KeyOf(0);
  for (std::uint32_t hand = 1; hand <= 40; ++hand) {
    InsertUnknown(key, hand);
  }
  EXPECT_EQ(Hands(key), Range(1, 40));
}

// 合駒を取り続ける問題では、1 つの盤面に数百種の持駒が付く。途中のレベルがほかの盤面で満杯でも、
// 表に空きがある間は何も失わない。
TEST_F(CandidateRangeTest, KeepsEveryHandOfOneBoardWhileTableIsSparse) {
  constexpr std::uint32_t kHands = 2000;
  table_.Resize(65536 * RegularTable::kSizePerEntry);
  const std::size_t boards = table_.Capacity() / 2;
  for (std::size_t i = 1; i <= boards; ++i) {
    InsertUnknown(KeyOf(i), 1);
  }
  const Key key = KeyOf(0);
  for (std::uint32_t hand = 1; hand <= kHands; ++hand) {
    InsertUnknown(key, hand);
  }
  EXPECT_EQ(Hands(key), Range(1, kHands));
  for (std::size_t i = 1; i <= boards; ++i) {
    ASSERT_EQ(Hands(KeyOf(i)), Range(1, 1)) << i;
  }
}

TEST_F(CandidateRangeTest, SpreadsManyHandsOfOneBoardInCrowdedTable) {
  constexpr std::uint32_t kHands = 400;
  table_.Resize(16384 * RegularTable::kSizePerEntry);
  for (std::size_t i = 1; i <= 8 * table_.Capacity(); ++i) {
    InsertUnknown(KeyOf(i), 1);
  }
  ASSERT_EQ(table_.CalculateHashRate(), 1.0);
  const Key key = KeyOf(0);
  for (std::uint32_t hand = 1; hand <= kHands; ++hand) {
    InsertUnknown(key, hand);
  }
  EXPECT_EQ(Hands(key), Range(1, kHands));
}

// あふれフラグは、1 つ目のバケットと分類が同じ盤面で共有する。片方の盤面から見て続きが無くても、もう片方の続きは
// 引けなくならない。
TEST_F(CandidateRangeTest, InsertKeepsEntriesBehindSharedSpillFlag) {
  constexpr std::uint32_t kHands = 12;
  for (std::size_t i = 1; i <= 8 * table_.Capacity(); ++i) {
    InsertUnknown(KeyOf(i), 1);
  }
  const Key spilled = KeyOf(0);
  // 下位 32 bit が 1 つ目のバケット、続く 4 bit が分類を決める。
  const Key sharing = spilled ^ (Key{1} << 40);
  for (std::uint32_t hand = 1; hand <= kHands; ++hand) {
    InsertUnknown(spilled, hand);
  }
  ASSERT_EQ(Hands(spilled), Range(1, kHands));

  InsertUnknown(sharing, 1);
  EXPECT_EQ(Hands(sharing), Range(1, 1));
  EXPECT_EQ(Hands(spilled), StoredHands(spilled));
  EXPECT_GE(Hands(spilled).size(), kHands - 1);  // 共有するバケットの 1 件だけは、追い出されることがある。
}

TEST_F(CandidateRangeTest, SweepDropsOnlyUnusedSpillFlags) {
  InsertSpillingBoards(table_, 0, 20000);
  EXPECT_EQ(CountUnreachable(table_), 0U);
  // 消さなければ、あふれた盤面の数がフラグの数を大きく超えるので、ほぼ全てのフラグが立つ。
  EXPECT_LT(SpillFlagRate(table_), 0.5);
}

// 巻き戻す書込みで片付けを進めると、位置だけが進んで立て直したフラグは戻る。残す書込みと合わせて 1 周になるように
// 書くと、残す書込みは同じ場所を続けて片付けるので、間に立て直さないまま全ての組が消える。
TEST_F(CandidateRangeTest, SweepSkipsWritesToBeRolledBack) {
  TranspositionTable tt;
  tt.Resize(1);
  auto& table = tt.GetRegularTable();
  const std::size_t boards = BoardsPerSweep(table);
  std::size_t next = 0;
  const auto insert = [&](std::size_t count) {
    InsertSpillingBoards(table, next, count);
    next += count;
  };
  insert(2 * boards);
  ASSERT_GT(SpillFlagRate(table), 0.0);
  for (std::size_t i = 0; i < 2 * kSpillFlagSets; ++i) {
    tt.BeginWriteUndo();
    insert(boards * 3 / 4);
    tt.RollbackWriteUndo();
    insert(boards / 4);
    EXPECT_EQ(CountUnreachable(table), 0U) << i;
  }
}

TEST_F(CandidateRangeTest, KeepsEveryEntryWhileTableIsSparse) {
  // 使用率 1/4 でも、一部のレベルは満杯になる。
  table_.Resize(65536 * RegularTable::kSizePerEntry);
  const std::size_t boards = table_.Capacity() / 4;
  for (std::size_t i = 0; i < boards; ++i) {
    InsertUnknown(KeyOf(i), 1);
  }
  for (std::size_t i = 0; i < boards; ++i) {
    ASSERT_EQ(Hands(KeyOf(i)), Range(1, 1)) << i;
  }
}

TEST_F(CandidateRangeTest, EvictsInPlaceWhenBoardsAreMixed) {
  // 1 レベルしかない表。盤面ごとに 1 件ならあふれ先のレベルへ続けない。
  table_.Resize(RegularTable::kLevelEntries * RegularTable::kSizePerEntry);
  for (std::size_t i = 0; i < 100; ++i) {
    InsertUnknown(KeyOf(i), 1);
    EXPECT_EQ(Hands(KeyOf(i)), Range(1, 1)) << i;
  }
  std::size_t remaining = 0;
  for (std::size_t i = 0; i < 100; ++i) {
    remaining += Hands(KeyOf(i)).size();
  }
  EXPECT_EQ(remaining, RegularTable::kLevelEntries);
}

TEST_F(CandidateRangeTest, NeverEvictsProtectedEntries) {
  std::size_t kept = 0;
  while (kept < table_.Capacity() / 2) {
    InsertProven(KeyOf(kept++), 1, /*is_protected=*/true);
  }
  for (std::size_t i = 0; i < 4 * table_.Capacity(); ++i) {
    InsertUnknown(KeyOf(kept + i), 1);
  }
  for (std::size_t i = 0; i < kept; ++i) {
    ASSERT_EQ(Hands(KeyOf(i)), Range(1, 1)) << i;
  }
}

TEST_F(CandidateRangeTest, ReturnsNullWhenEveryLevelIsProtected) {
  table_.Resize(RegularTable::kLevelEntries * RegularTable::kSizePerEntry);
  for (std::uint32_t hand = 1; hand <= RegularTable::kLevelEntries; ++hand) {
    InsertProven(KeyOf(0), hand, /*is_protected=*/true);
  }
  EXPECT_EQ(Insert(KeyOf(1), 1), nullptr);

  // 保護の世代が進めば、また書ける。
  table_.AdvanceProtectionGeneration();
  InsertUnknown(KeyOf(1), 1);
}

TEST_F(CandidateRangeTest, KeepProvenEvictsOtherKindsFirst) {
  table_.Resize(RegularTable::kLevelEntries * RegularTable::kSizePerEntry);
  table_.SetKeepProven(true);
  for (std::size_t i = 0; i + 1 < RegularTable::kLevelEntries; ++i) {
    InsertProven(KeyOf(i), 1, /*is_protected=*/false);
  }
  for (std::size_t i = 0; i < 1000; ++i) {
    InsertUnknown(KeyOf(100 + i), 1);
  }
  // 同じ盤面の持駒違いも、ほかの盤面の証明より先に追い出す。
  InsertUnknown(KeyOf(1099), 2);
  EXPECT_EQ(Hands(KeyOf(1099)), Range(2, 2));
  for (std::size_t i = 0; i + 1 < RegularTable::kLevelEntries; ++i) {
    EXPECT_EQ(Hands(KeyOf(i)), Range(1, 1)) << i;
  }

  // 証明しかなければ証明を追い出す。
  InsertProven(KeyOf(5000), 1, false);
  InsertUnknown(KeyOf(5001), 1);
  EXPECT_EQ(Hands(KeyOf(5001)), Range(1, 1));
}

TEST_F(CandidateRangeTest, ReplacingAndInvalidatingEntriesKeepSpilledEntriesReachable) {
  const Key key = KeyOf(0);
  for (std::uint32_t hand = 1; hand <= 12; ++hand) {
    InsertProven(key, hand, /*is_protected=*/true);
  }
  ASSERT_EQ(Hands(key), Range(1, 12));
  for (ProtectionGeneration i = 0; i < kMaxProtectionGeneration; ++i) {
    table_.AdvanceProtectionGeneration();  // 周回で全 entry の世代を消す。
  }
  EXPECT_EQ(Hands(key), Range(1, 12));

  // レベルの先頭を無効にして別の盤面が使っても、あふれフラグは残る。
  Entry* const first = table_.Candidates().First(key);
  first->lock();
  first->InvalidateBoardKey();
  first->Init(key + 2, HAND_ZERO, 0);
  first->unlock();
  EXPECT_EQ(Hands(key), Range(2, 12));
}

TEST_F(CandidateRangeTest, RollbackRemovesSpilledEntriesAndSpillFlags) {
  TranspositionTable tt;
  tt.Resize(1);
  auto& table = tt.GetRegularTable();
  const auto insert = [&](Key key, std::uint32_t hand, bool proven) {
    Entry* const entry =
        table.Candidates().FindOrInsert(key, static_cast<Hand>(hand), 0, 1, BLACK,
                                        [&](const Entry& slot) { return slot.GetHand() == static_cast<Hand>(hand); });
    ASSERT_NE(entry, nullptr);
    if (proven) {
      entry->UpdateProven(MateLen{7}, 0);
    } else {
      entry->UpdateUnknown(0, 2, 3);
    }
    entry->unlock();
  };
  const Key key = KeyOf(0);
  Entry* const owner = table.Candidates().First(key);
  for (std::uint32_t hand = 1; hand <= 6; ++hand) {
    insert(key, hand, false);
  }

  tt.BeginWriteUndo();
  insert(key, 7, false);
  const auto mark = tt.MarkWriteUndo();
  for (std::uint32_t hand = 8; hand <= 20; ++hand) {
    insert(key, hand, false);
  }
  ASSERT_EQ(Hands(table, key), Range(1, 20));
  ASSERT_NE(owner->AuxBits() & kSpillFlagMask, 0U);
  tt.RollbackWriteUndoTo(mark);
  EXPECT_EQ(Hands(table, key), Range(1, 7));
  EXPECT_EQ(owner->AuxBits() & kSpillFlagMask, 0U);
  tt.RollbackWriteUndo();
  EXPECT_EQ(Hands(table, key), Range(1, 6));

  // 確定した entry だけ残す巻戻しでは、あふれ先のレベルに残した entry まで引ける。
  tt.BeginWriteUndo();
  for (std::uint32_t hand = 7; hand <= 20; ++hand) {
    insert(key, hand, /*proven=*/hand >= 18);
  }
  tt.RollbackWriteUndoUnlessFinal();
  auto expected = Range(1, 6);
  expected.merge(Range(18, 20));
  EXPECT_EQ(Hands(table, key), expected);
}

namespace {
void CopyEntries(const RegularTable& from, RegularTable& to) {
  std::vector<EntrySnapshot> entries(from.Capacity());
  from.ReadEntries(0, entries.size(), entries.data());
  for (auto& entry : entries) {
    entry = EntrySnapshot::FromFields(entry.ToFields());  // 保存形式と同じく、あふれフラグを落とす。
  }
  to.WriteEntries(0, entries.data(), entries.size());
}
}  // namespace

// 読み込んだ直後の満杯の表では、混んでいることがまだ分からない。ほかの盤面のレベルをたどり続けると、あふれフラグが
// 表に広がり、関係のない盤面の参照も長くなる。
TEST_F(CandidateRangeTest, StopsAfterForeignLevelsInRestoredFullTable) {
  for (std::size_t i = 1; i <= 16 * table_.Capacity(); ++i) {
    InsertUnknown(KeyOf(i), 1);
  }
  ASSERT_EQ(table_.CalculateHashRate(), 1.0);
  const std::size_t size_byte = table_.Capacity() * RegularTable::kSizePerEntry;
  RegularTable saved{size_byte};
  CopyEntries(table_, saved);
  table_.Resize(size_byte);
  CopyEntries(saved, table_);

  InsertUnknown(KeyOf(0), 1);
  EXPECT_EQ(Hands(KeyOf(0)), Range(1, 1));
  const auto slots = Slots(table_);
  const auto flagged = std::count_if(slots.begin(), slots.end(),
                                     [](const Entry& slot) { return (slot.AuxBits() & kSpillFlagMask) != 0; });
  EXPECT_EQ(flagged, static_cast<std::ptrdiff_t>((kMaxForeignLevels - 1) * kSpillFlagSets));
}

TEST_F(CandidateRangeTest, AdoptRestoredEntriesRebuildsSpillFlags) {
  for (std::size_t i = 0; i < 20; ++i) {
    for (std::uint32_t hand = 1; hand <= 15; ++hand) {
      InsertUnknown(KeyOf(i), hand);
    }
  }
  RegularTable restored{table_.Capacity() * RegularTable::kSizePerEntry};
  CopyEntries(table_, restored);
  std::vector<EntrySnapshot> before(restored.Capacity());
  restored.ReadEntries(0, before.size(), before.data());
  restored.AdoptRestoredEntries(restored.Capacity() * RegularTable::kSizePerEntry);

  std::vector<EntrySnapshot> after(restored.Capacity());
  restored.ReadEntries(0, after.size(), after.data());
  for (std::size_t i = 0; i < before.size(); ++i) {
    ASSERT_EQ(before[i].BoardKey(), after[i].BoardKey()) << i;  // 置き場所は変えない。
  }
  for (std::size_t i = 0; i < 20; ++i) {
    EXPECT_EQ(Hands(restored, KeyOf(i)), Hands(KeyOf(i))) << i;
  }
}

// 付け直したフラグでは全て引ける。保存した時点のフラグに戻すと、その時点で引けた entry だけを引ける。
TEST_F(CandidateRangeTest, RestoreSpillStateReproducesUnreachableEntries) {
  constexpr std::size_t kBoards = 20;
  for (std::size_t i = 0; i < kBoards; ++i) {
    for (std::uint32_t hand = 1; hand <= 15; ++hand) {
      InsertUnknown(KeyOf(i), hand);
    }
  }
  RegularTable restored{table_.Capacity() * RegularTable::kSizePerEntry};
  CopyEntries(table_, restored);
  ASSERT_TRUE(restored.AdoptRestoredEntries(restored.Capacity() * RegularTable::kSizePerEntry));
  ASSERT_EQ(CountUnreachable(restored), 0U);

  std::vector<std::uint16_t> flags(restored.Capacity() / kBucketWays);
  restored.RestoreSpillState(0, flags);
  EXPECT_GT(CountUnreachable(restored), 0U);

  const auto slots = Slots(table_);
  for (std::size_t bucket = 0; bucket < flags.size(); ++bucket) {
    flags[bucket] = static_cast<std::uint16_t>(slots[bucket * kBucketWays].AuxBits() >> 16);
  }
  restored.RestoreSpillState(0, flags);
  EXPECT_EQ(CountUnreachable(restored), CountUnreachable(table_));
  for (std::size_t i = 0; i < kBoards; ++i) {
    EXPECT_EQ(Hands(restored, KeyOf(i)), Hands(KeyOf(i))) << i;
  }
}

// 旧版は、盤面キーの位置から後ろの最初の空きへ置いた。配分を変える前の版は、表の大きさも違う。
TEST_F(CandidateRangeTest, AdoptRestoredEntriesMovesLinearProbingLayout) {
  const std::size_t size_byte = table_.Capacity() * RegularTable::kSizePerEntry;
  table_.Resize(size_byte * 5 / 6);
  ASSERT_LT(table_.Capacity() * RegularTable::kSizePerEntry, size_byte);
  std::vector<EntrySnapshot> entries(table_.Capacity());
  constexpr std::size_t kBoards = 150;
  constexpr std::uint32_t kHands = 4;
  for (std::size_t i = 0; i < kBoards; ++i) {
    for (std::uint32_t hand = 1; hand <= kHands; ++hand) {
      std::size_t slot = ((KeyOf(i) & 0xffff'ffffULL) * entries.size()) >> 32;
      while (!entries[slot].IsNull()) {
        slot = (slot + 1) % entries.size();
      }
      entries[slot].Init(KeyOf(i), static_cast<Hand>(hand), 0);
      entries[slot].UpdateProven(MateLen{hand}, 0, MOVE_NONE, hand == 1, 1);
    }
  }
  table_.WriteEntries(0, entries.data(), entries.size());
  EXPECT_FALSE(table_.AdoptRestoredEntries(size_byte));
  EXPECT_EQ(table_.Capacity() * RegularTable::kSizePerEntry, size_byte);

  for (std::size_t i = 0; i < kBoards; ++i) {
    EXPECT_EQ(Hands(KeyOf(i)), Range(1, kHands)) << i;
    table_.Candidates().WalkSnapshots(KeyOf(i), [&](const EntrySnapshot& entry, Entry&) {
      const auto hand = static_cast<std::uint32_t>(entry.GetHand());
      EXPECT_EQ(entry.ProvenLen(), MateLen{hand});
      EXPECT_EQ(entry.IsProtected(1), hand == 1);
      return true;
    });
  }
}

// 片付けは、ほかの thread が追加している間も進む。追加の途中で 1 周より長く止まった thread の entry は、次の周で
// 引けるようになるので、合流した後に 2 周進めてから確かめる。
TEST_F(CandidateRangeTest, ConcurrentSweepsKeepEntriesReachable) {
  constexpr std::size_t kThreads = 4;
  constexpr std::size_t kBoards = 5000;
  std::vector<std::thread> threads;
  for (std::size_t id = 0; id < kThreads; ++id) {
    threads.emplace_back([&, id] { InsertSpillingBoards(table_, id * kBoards, kBoards); });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  InsertSpillingBoards(table_, kThreads * kBoards, 2 * BoardsPerSweep(table_));
  EXPECT_EQ(CountUnreachable(table_), 0U);
  EXPECT_LT(SpillFlagRate(table_), 0.5);
}

// 複数の thread が同じ盤面をあふれ先のレベルまで広げても、保護した entry は 1 件ずつ残り、全て引ける。
TEST_F(CandidateRangeTest, ConcurrentSpillsKeepEveryProtectedEntryOnce) {
  constexpr std::size_t kThreads = 4;
  constexpr std::size_t kBoards = 6;
  constexpr std::uint32_t kHands = 24;
  constexpr int kRounds = 30;
  for (int round = 0; round < kRounds; ++round) {
    table_.Clear();
    std::atomic<std::size_t> ready{0};
    std::vector<std::thread> threads;
    for (std::size_t id = 0; id < kThreads; ++id) {
      threads.emplace_back([&, id] {
        ready.fetch_add(1);
        while (ready.load() != kThreads) {
          std::this_thread::yield();
        }
        for (std::uint32_t hand = 1; hand <= kHands; ++hand) {
          for (std::size_t i = 0; i < kBoards; ++i) {
            // 半分の thread は逆の盤面順で書き、同じ盤面と別の盤面の競合を両方起こす。
            InsertProven(KeyOf(id % 2 == 0 ? i : kBoards - 1 - i), hand, /*is_protected=*/true);
            InsertUnknown(KeyOf(1000 + (hand * kBoards + i) * kThreads + id), 1);
          }
        }
      });
    }
    for (auto& thread : threads) {
      thread.join();
    }
    for (std::size_t i = 0; i < kBoards; ++i) {
      ASSERT_EQ(Hands(KeyOf(i)), Range(1, kHands)) << "round=" << round << " board=" << i;
    }
  }
}
}  // namespace komori::tt
